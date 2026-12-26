#include "dormer.h"
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// Exactly one pending buffer per calling thread. A short read never repeats a command.
static __thread char *slot;
static __thread size_t slot_len;

uint64_t StoreBytes(const void *bytes, size_t length) {
    free(slot);
    slot = malloc(length ? length : 1);
    if (!slot) abort();
    if (length && bytes) memcpy(slot, bytes, length);
    slot_len = length;
    return length;
}

uint64_t dormer_host_save(const void *bytes, size_t length) { return StoreBytes(bytes, length); }

uint64_t dormer_host_read(void *out, size_t capacity) {
    size_t length = slot_len;
    if (capacity >= length) {
        if (length && slot) memcpy(out, slot, length);
        free(slot);
        slot = NULL;
        slot_len = 0;
    }
    return length;
}

static pthread_t main_thread;
static int main_known;

static void KnowMain(void) {
    if (!main_known) { main_thread = pthread_self(); main_known = 1; }
}

static int MainThread(void) { return main_known && pthread_equal(pthread_self(), main_thread); }

uint64_t dormer_host_view(const void *tab, size_t length) {
    if (!MainThread()) return 0;
    char *key = malloc(length + 1);
    if (!key) return 0;
    memcpy(key, tab, length);
    key[length] = 0;
    GtkWidget *view = TabView(key);
    free(key);
    return (uintptr_t)view;
}

// Linux links no Scene engine, so there is never a Scene view to lend.
uint64_t dormer_host_scene_view(const void *tab, size_t length) { (void)tab; (void)length; return 0; }

// Pump events even when the stdio peer has no work. A GUI embedder supplies its own
// outer loop. Native callbacks never call back into the Blood runtime.
void Pump(void) {
    GMainContext *context = g_main_context_default();
    for (int n = 0; n < 64 && g_main_context_pending(context); n++)
        g_main_context_iteration(context, FALSE);
    g_usleep(1000);
}

// ---- replies ----

Reply *Reply_New(ReplyFn fn, void *ud) {
    Reply *reply = g_new0(Reply, 1);
    reply->fn = fn;
    reply->ud = ud;
    reply->refs = 1;
    return reply;
}

static void Reply_Unref(gpointer data) {
    Reply *reply = data;
    if (--reply->refs == 0) g_free(reply);
}

// The caller holds a reference for the whole call, so fn may release others.
static void Reply_Deliver(Reply *reply, JVal *result) {
    if (reply->closed) { jfree(result); return; }
    reply->closed = 1;
    if (reply->timer) {
        guint timer = reply->timer;
        reply->timer = 0;
        g_source_remove(timer);
    }
    reply->fn(reply->ud, result);
}

void Reply_Send(Reply *reply, JVal *result) {
    Reply_Deliver(reply, result);
    Reply_Unref(reply);
}

void Reply_Fail(Reply *reply, const char *code, const char *reason) {
    Reply_Send(reply, reply->closed ? NULL : Problem(code, reason));
}

static gboolean Reply_Expire(gpointer data) {
    Reply *reply = data;
    reply->timer = 0;
    Reply_Deliver(reply, Problem(reply->tcode, reply->treason));
    return G_SOURCE_REMOVE;
}

void Reply_DeadlineMsg(Reply *reply, double seconds, const char *code, const char *reason) {
    if (reply->closed || reply->timer) return;
    double ms = ceil(seconds * 1000.0);
    reply->tcode = code;
    reply->treason = reason;
    reply->refs++;
    // The timer holds a reference until it fires or Reply_Deliver removes it.
    reply->timer = g_timeout_add_full(G_PRIORITY_DEFAULT, ms > 0 ? (ms < G_MAXUINT ? (guint)ms : G_MAXUINT) : 0,
                                      Reply_Expire, reply, Reply_Unref);
}

void Reply_Deadline(Reply *reply, double seconds) {
    Reply_DeadlineMsg(reply, seconds, "timeout", "Operation timed out");
}

// ---- dispatch ----

typedef struct {
    Reply *reply;
    char *name;
    JVal *args;
    JVal *result;
} MediaJob;

static gboolean MediaDeliver(gpointer data) {
    MediaJob *job = data;
    Reply_Send(job->reply, job->result);
    jfree(job->args);
    g_free(job->name);
    g_free(job);
    return G_SOURCE_REMOVE;
}

static gpointer MediaWorker(gpointer data) {
    MediaJob *job = data;
    JVal *result = MediaCall(job->name, job->args);
    job->result = result ? result : Failure("Missing media result");
    // Always queue: g_main_context_invoke can run inline on this thread, without waking the main loop.
    g_idle_add_full(G_PRIORITY_DEFAULT, MediaDeliver, job, NULL);
    return NULL;
}

void Invoke(const char *domain, const char *name, JVal *args, const char *script, Reply *done) {
    if (strcmp(domain, "web") == 0) { WebCall(name, args, script, done); return; }
    if (strcmp(domain, "media") != 0) { Reply_Send(done, Failure("Unknown capability")); return; }
    if (!Streaming()) { Reply_Send(done, MediaCall(name, args)); return; }
    MediaJob *job = g_new0(MediaJob, 1);
    job->reply = done;
    job->name = g_strdup(name);
    job->args = jclone(args);
    g_thread_unref(g_thread_new("dormer.media", MediaWorker, job));
}

// ---- C boundary ----

typedef struct {
    JVal *result;
    int done;
    int tag;
} Sync;

static void SyncDone(void *ud, JVal *result) {
    Sync *sync = ud;
    sync->result = result;
    sync->done = 1;
}

uint64_t dormer_host_perform(const void *cap, size_t capLen, const void *cmd, size_t n,
                          const void *json, size_t length, const void *script, size_t len) {
    KnowMain();
    static int busy;
    if (!MainThread() || busy) {
        char *text = jencode(Failure("Call on an idle main thread"), NULL);
        uint64_t size = StoreBytes(text, strlen(text));
        free(text);
        return size;
    }
    char *domain = g_strndup(cap, capLen);
    char *name = g_strndup(cmd, n);
    char *body = g_strndup(script, len);
    JVal *args = jparse(json, length);
    if (!args || args->kind != J_OBJ) {
        if (args) jfree(args);
        char *text = jencode(Failure("Expected arguments object"), NULL);
        uint64_t size = StoreBytes(text, strlen(text));
        free(text);
        g_free(domain); g_free(name); g_free(body);
        return size;
    }
    if (Streaming()) {
        DMREnqueue(domain, name, args, body);
        g_free(domain); g_free(name); g_free(body);
        return 0;
    }
    busy = 1;
    Sync sync = {0};
    Invoke(domain, name, args, body, Reply_New(SyncDone, &sync));
    while (!sync.done) Pump();
    busy = 0;
    free(domain); free(name); free(body);
    jfree(args);
    char *text = jencode(sync.result, NULL);
    jfree(sync.result);
    uint64_t size = StoreBytes(text, strlen(text));
    free(text);
    return size;
}
