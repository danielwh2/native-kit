#include "dormer.h"
#include <errno.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// One lane per tab. Only the main run loop touches command queues or WebKit.
// Keep the legacy untagged protocol in order, including validation failures.

typedef struct { char *data; size_t len; } Line;

typedef struct {
    char *domain, *name, *script;
    JVal *args;
    char *token;
    size_t toklen;
} Job;

typedef struct { char *token; size_t toklen; char *json; size_t len; } Ready;

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t space_cv = PTHREAD_COND_INITIALIZER;
static GQueue incoming = G_QUEUE_INIT;
static int slots = 32;
static int eof;
static int started;
static char *request_id;
static size_t request_id_len;
static int legacy = 0;
static guint outstanding;
static GHashTable *lanes;
static GQueue ready = G_QUEUE_INIT;
static char *ticket;
static size_t ticket_len;

int Streaming(void) { return started; }

static gboolean Wake(gpointer data) { (void)data; return G_SOURCE_REMOVE; }

static gboolean SetEof(gpointer data) {
    (void)data;
    pthread_mutex_lock(&lock);
    eof = 1;
    pthread_mutex_unlock(&lock);
    return G_SOURCE_REMOVE;
}

static void PushLine(Line *line) {
    pthread_mutex_lock(&lock);
    while (slots == 0) pthread_cond_wait(&space_cv, &lock);
    slots--;
    g_queue_push_tail(&incoming, line);
    pthread_mutex_unlock(&lock);
    g_idle_add_full(G_PRIORITY_DEFAULT, Wake, NULL, NULL);
}

static gpointer Reader(gpointer data) {
    (void)data;
    unsigned char bytes[16384];
    GString *line = g_string_new("");
    int overflow = 0;
    for (;;) {
        ssize_t count = read(STDIN_FILENO, bytes, sizeof bytes);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        for (ssize_t offset = 0; offset < count;) {
            unsigned char *start = bytes + offset;
            unsigned char *end = memchr(start, '\n', (size_t)(count - offset));
            size_t size = end ? (size_t)(end - start) : (size_t)(count - offset);
            if (line->len + size > 1048576) overflow = 1;
            if (!overflow) g_string_append_len(line, (char *)start, (ssize_t)size);
            offset += (ssize_t)size;
            if (end) {
                Line *entry = g_new0(Line, 1);
                if (overflow || line->len == 0) {
                    entry->data = g_strdup("!");
                    entry->len = 1;
                    g_string_truncate(line, 0);
                } else {
                    entry->data = g_string_free(line, FALSE);
                    line = g_string_new("");
                    entry->len = strlen(entry->data);
                }
                PushLine(entry);
                overflow = 0;
                offset++;
            }
        }
    }
    if (overflow || (line && line->len)) {
        Line *entry = g_new0(Line, 1);
        if (overflow) { entry->data = g_strdup("!"); entry->len = 1; }
        else { entry->data = g_string_free(line, FALSE); entry->len = strlen(entry->data); line = NULL; }
        PushLine(entry);
    }
    if (line) g_string_free(line, TRUE);
    g_idle_add_full(G_PRIORITY_DEFAULT, SetEof, NULL, NULL);
    return NULL;
}

static void Start(void) {
    lanes = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    started = 1;
    g_thread_unref(g_thread_new("dormer.reader", Reader, NULL));
}

uint64_t dormer_host_begin(const void *bytes, size_t size) {
    free(request_id);
    if (size) {
        request_id = g_malloc(size);
        memcpy(request_id, bytes, size);
        request_id_len = size;
    } else {
        request_id = g_strdup("-");
        request_id_len = 1;
    }
    return 1;
}

static void LaneDone(void *ud, JVal *result);

typedef struct {
    Job *job;
    char *key;
} Running;

static void RunLane(const char *key);

static void LaneDone(void *ud, JVal *result) {
    Running *run = ud;
    Job *job = run->job;
    char *key = run->key;
    Ready *reply = g_new0(Ready, 1);
    reply->token = job->token;
    reply->toklen = job->toklen;
    job->token = NULL;
    reply->json = jencode(result, &reply->len);
    jfree(result);
    g_queue_push_tail(&ready, reply);
    GQueue *lane = g_hash_table_lookup(lanes, key);
    if (lane) {
        g_queue_pop_head(lane);
        if (lane->length) RunLane(key);
        else {
            g_hash_table_remove(lanes, key);
            g_queue_free(lane);
        }
    }
    jfree(job->args);
    g_free(job->domain);
    g_free(job->name);
    g_free(job->script);
    g_free(job->token);
    g_free(job);
    g_free(key);
    g_free(run);
}

static void RunLane(const char *key) {
    GQueue *lane = g_hash_table_lookup(lanes, key);
    if (!lane || !lane->length) return;
    Job *job = lane->head->data;
    Running *run = g_new0(Running, 1);
    run->job = job;
    run->key = g_strdup(key);
    Reply *reply = Reply_New(LaneDone, run);
    // Invoke may complete synchronously, freeing run and job inside LaneDone.
    Invoke(job->domain, job->name, job->args, job->script, reply);
}

void DMREnqueue(const char *domain, const char *name, JVal *args, const char *script) {
    Job *job = g_new0(Job, 1);
    job->domain = g_strdup(domain);
    job->name = g_strdup(name);
    job->script = g_strdup(script ? script : "");
    job->args = args;
    job->token = g_malloc(request_id_len ? request_id_len : 1);
    memcpy(job->token, request_id ? request_id : "-", request_id_len);
    job->toklen = request_id_len ? request_id_len : 1;
    if (job->toklen == 0) job->token[0] = '-';
    legacy = (job->toklen == 1 && job->token[0] == '-');
    outstanding++;
    char *key;
    if (strcmp(domain, "web") == 0) {
        const char *tab = jgets(args, "tabId");
        key = g_strdup_printf("web:%s", tab ? tab : "default");
    } else {
        key = g_strdup(domain);
    }
    GQueue *lane = g_hash_table_lookup(lanes, key);
    if (lane) {
        g_queue_push_tail(lane, job);
        g_free(key);
        return;
    }
    lane = g_queue_new();
    g_hash_table_insert(lanes, key, lane);
    g_queue_push_tail(lane, job);
    RunLane(key);
}

uint64_t dormer_host_ticket(void) {
    if (!ticket) return 0;
    uint64_t size = StoreBytes(ticket, ticket_len);
    free(ticket);
    ticket = NULL;
    ticket_len = 0;
    return size;
}

uint64_t dormer_host_line(void) {
    if (!started) Start();
    ticket = NULL;
    ticket_len = 0;
    for (;;) {
        if (ready.length) {
            Ready *reply = g_queue_pop_head(&ready);
            free(ticket);
            ticket = reply->token;
            ticket_len = reply->toklen;
            if (ticket_len == 1 && ticket[0] == '-') legacy = 0;
            outstanding--;
            uint64_t size = StoreBytes(reply->json, reply->len);
            g_free(reply->json);
            g_free(reply);
            return size;
        }
        pthread_mutex_lock(&lock);
        int have_input = !g_queue_is_empty(&incoming) && !legacy && outstanding < 32;
        Line *line = have_input ? g_queue_pop_head(&incoming) : NULL;
        if (have_input) {
            slots++;
            pthread_cond_signal(&space_cv);
        }
        int finished = eof && g_queue_is_empty(&incoming) && outstanding == 0;
        pthread_mutex_unlock(&lock);
        if (line) {
            uint64_t size = StoreBytes(line->data, line->len);
            g_free(line->data);
            g_free(line);
            return size;
        }
        if (finished) return 0;
        g_main_context_iteration(NULL, TRUE);
    }
}
