#include "dormer.h"
#include <fcntl.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include <webkit2/webkit2.h>

#define TAB_LIMIT 32
#define MAX_EVENTS 200

typedef struct {
    char *path;
    WebKitDownload *download;
} Transfer;

typedef struct Tab Tab;
struct Tab {
    char *key;
    int dead, refs;
    GtkWidget *window;
    WebKitWebView *web;
    WebKitWebContext *context;
    WebKitUserContentManager *ucm;
    char *origin;
    int local, persistent, offscreen, handoff, popups, shown;
    char *upload_root, *download_dir, *profile;
    int asset_root;
    GPtrArray *console, *messages, *network, *events;
    GHashTable *downloads;
    GPtrArray *uploads;
    char *upload_path;
    Reply *upload_reply;
    // 1 while a requested load has not started yet, 2 once its load-changed STARTED arrived.
    int nav_pending;
    Reply *nav_reply;
    char *history_uri;
    int width, height;
};

static GHashTable *tabs;
static int gtk_ready;

static JVal *OkResult(void) {
    JVal *ok = jobj();
    jsetbool(ok, "value", 1);
    jsetstr(ok, "dispatch", "responder");
    return ok;
}

// Async contexts hold a reference so a closed tab stays readable as dead.
static Tab *TabRef(Tab *tab) {
    tab->refs++;
    return tab;
}

static void TabUnref(Tab *tab) {
    if (--tab->refs == 0) g_free(tab);
}

static Tab *FindTab(const char *key) {
    if (!tabs) tabs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    return tabs ? g_hash_table_lookup(tabs, key) : NULL;
}

static void Append(GPtrArray *list, JVal *entry) {
    if (list->len >= MAX_EVENTS) g_ptr_array_remove_index(list, 0);
    g_ptr_array_add(list, entry);
}

static JVal *ArrayToJson(GPtrArray *list) {
    JVal *arr = jarr();
    for (guint i = 0; i < list->len; i++) jpush(arr, jclone(list->pdata[i]));
    return arr;
}

static void TabEvent(Tab *tab, const char *type, JVal *data) {
    JVal *entry = jobj();
    jsetstr(entry, "type", type);
    jsetstr(entry, "tabId", tab->key);
    jset(entry, "data", data ? data : jobj());
    jsetnum(entry, "v", 2);
    Append(tab->events, entry);
}

// ---- URL policy ----

static int LocalURL(const char *uri) {
    if (!uri) return 0;
    GUri *u = g_uri_parse(uri, G_URI_FLAGS_NONE, NULL);
    if (!u) return 0;
    int ok = g_strcmp0(g_uri_get_scheme(u), "kit") == 0 && g_strcmp0(g_uri_get_host(u), "app") == 0 &&
             g_uri_get_port(u) == -1 && !g_uri_get_userinfo(u);
    g_uri_unref(u);
    return ok;
}

static int EffectivePort(GUri *u) {
    int port = g_uri_get_port(u);
    if (port >= 0) return port;
    const char *scheme = g_uri_get_scheme(u);
    if (scheme && g_ascii_strcasecmp(scheme, "https") == 0) return 443;
    return 80;
}

static int Permitted(const char *uri, const char *origin, int local) {
    if (!uri) return 0;
    if (local) return LocalURL(uri);
    if (!origin && strcmp(uri, "about:blank") == 0) return 1;
    GUri *u = g_uri_parse(uri, G_URI_FLAGS_NONE, NULL);
    if (!u) return 0;
    const char *scheme = g_uri_get_scheme(u);
    const char *host = g_uri_get_host(u);
    int ok = 0;
    if (scheme && host && host[0] && !g_uri_get_userinfo(u) &&
        (g_ascii_strcasecmp(scheme, "http") == 0 || g_ascii_strcasecmp(scheme, "https") == 0)) {
        if (!origin) ok = 1;
        else {
            GUri *o = g_uri_parse(origin, G_URI_FLAGS_NONE, NULL);
            if (o) {
                const char *oh = g_uri_get_host(o);
                ok = g_strcmp0(g_uri_get_scheme(o), scheme) == 0 &&
                     oh && g_ascii_strcasecmp(oh, host) == 0 && EffectivePort(o) == EffectivePort(u);
                g_uri_unref(o);
            }
        }
    }
    g_uri_unref(u);
    return ok;
}

// ---- status / windows ----

static JVal *TabStatus(Tab *tab) {
    JVal *status = jobj();
    const char *uri = webkit_web_view_get_uri(tab->web);
    const char *title = webkit_web_view_get_title(tab->web);
    jsetstr(status, "tabId", tab->key);
    jsetstr(status, "url", uri ? uri : "");
    jsetstr(status, "title", title ? title : "");
    jsetbool(status, "loading", webkit_web_view_is_loading(tab->web));
    JVal *viewport = jobj();
    jsetnum(viewport, "width", tab->width);
    jsetnum(viewport, "height", tab->height);
    jset(status, "viewport", viewport);
    jsetbool(status, "visible", tab->shown);
    jsetbool(status, "offscreen", tab->offscreen);
    jsetbool(status, "handoff", tab->handoff);
    jsetstr(status, "backend", "wk");
    jsetstr(status, "clockMode", "live");
    return status;
}

// Hidden tabs live in a GtkOffscreenWindow: no compositor surface, no focus.
// Visible tabs live in a real GtkWindow.
static void BuildWindow(Tab *tab, int visible) {
    GtkWidget *web = tab->web ? GTK_WIDGET(tab->web) : NULL;
    int held = 0;
    if (tab->window) {
        if (web) {
            g_object_ref(web);
            held = 1;
            gtk_container_remove(GTK_CONTAINER(tab->window), web);
        }
        gtk_widget_destroy(tab->window);
        tab->window = NULL;
    }
    GtkWidget *holder;
    if (visible) {
        holder = gtk_window_new(GTK_WINDOW_TOPLEVEL);
        gtk_window_set_title(GTK_WINDOW(holder), "Dormer");
        gtk_window_set_default_size(GTK_WINDOW(holder), tab->width, tab->height);
    } else {
        holder = gtk_offscreen_window_new();
    }
    tab->window = holder;
    if (web) {
        gtk_container_add(GTK_CONTAINER(holder), web);
        gtk_widget_set_size_request(web, tab->width, tab->height);
        if (held) g_object_unref(web);
    }
    gtk_widget_show_all(holder);
    if (visible) gtk_window_present(GTK_WINDOW(holder));
    tab->shown = visible;
}

static void Present(Tab *tab, int mode) {
    int visible = mode == 2;
    if (!tab->window || tab->shown != visible) BuildWindow(tab, visible);
}

static JVal *Handoff(Tab *tab, int show) {
    if (!tab->persistent) return Problem("policy", "Handoff requires a persistent profile");
    if (tab->handoff != show || tab->shown != show) {
        Present(tab, show ? 2 : 0);
        tab->handoff = show;
        TabEvent(tab, show ? "handoff.shown" : "handoff.hidden", jobj());
    }
    return TabStatus(tab);
}

GtkWidget *TabView(const char *key) {
    Tab *tab = FindTab(key);
    return tab && tab->web ? GTK_WIDGET(tab->web) : NULL;
}

// ---- script messaging ----

static void AppendJsonEntry(GPtrArray *list, JSCValue *value) {
    char *text = jsc_value_to_json(value, 0);
    JVal *parsed = text ? jparse(text, strlen(text)) : NULL;
    g_free(text);
    if (!parsed) return;
    char *encoded = jencode(parsed, NULL);
    if (encoded && strlen(encoded) <= 65536) Append(list, parsed);
    else jfree(parsed);
    g_free(encoded);
}

static void OnDiagnostics(WebKitUserContentManager *ucm, WebKitJavascriptResult *result, gpointer data) {
    (void)ucm;
    Tab *tab = data;
    if (tab->dead) return;
    AppendJsonEntry(tab->console, webkit_javascript_result_get_js_value(result));
}

static void OnNativeMessage(WebKitUserContentManager *ucm, WebKitJavascriptResult *result, gpointer data) {
    (void)ucm;
    Tab *tab = data;
    if (tab->dead || !tab->local) return;
    if (!LocalURL(webkit_web_view_get_uri(tab->web))) return;
    AppendJsonEntry(tab->messages, webkit_javascript_result_get_js_value(result));
}

// ---- page script ----

typedef struct { Reply *reply; } JsCtx;

static void OnJsDone(GObject *source, GAsyncResult *res, gpointer data) {
    JsCtx *ctx = data;
    GError *error = NULL;
    JSCValue *value = webkit_web_view_call_async_javascript_function_finish(WEBKIT_WEB_VIEW(source), res, &error);
    if (!value) {
        const char *message = error ? error->message : "JavaScript failed";
        const char *prefix = "Script execution failed: ";
        const char *at = strstr(message, prefix);
        Reply_Send(ctx->reply, Problem("javascript", at ? at + strlen(prefix) : message));
        if (error) g_error_free(error);
        g_free(ctx);
        return;
    }
    char *text = jsc_value_to_json(value, 0);
    g_object_unref(value);
    JVal *parsed = text ? jparse(text, strlen(text)) : NULL;
    g_free(text);
    JVal *result = jobj();
    jset(result, "value", parsed ? parsed : jnull());
    size_t length = 0;
    char *encoded = jencode(result, &length);
    g_free(encoded);
    if (length > 1048576) {
        jfree(result);
        Reply_Send(ctx->reply, Failure("Expected a JSON result up to 1 MiB"));
    } else {
        Reply_Send(ctx->reply, result);
    }
    g_free(ctx);
}

static void PageScript(Tab *tab, const char *body, JVal *args, int isolated, Reply *reply) {
    if (tab->dead || !tab->web) { Reply_Send(reply, Failure("Unknown tab")); return; }
    char *json = args ? jencode(args, NULL) : g_strdup("{}");
    GVariantBuilder builder;
    g_variant_builder_init(&builder, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&builder, "{sv}", "__dormer", g_variant_new_string(json));
    GVariant *params = g_variant_ref_sink(g_variant_builder_end(&builder));
    char *wrapped = g_strdup_printf(
        "const options = __dormer && __dormer.length ? JSON.parse(__dormer) : {};\n%s", body);
    JsCtx *ctx = g_new0(JsCtx, 1);
    ctx->reply = reply;
    webkit_web_view_call_async_javascript_function(tab->web, wrapped, -1, params,
        isolated ? "dormer-automation" : NULL, NULL, NULL, OnJsDone, ctx);
    g_variant_unref(params);
    g_free(wrapped);
    g_free(json);
}

// ---- snapshot capture ----

typedef struct {
    Tab *tab;
    char *output;
    JVal *marks;
    Reply *reply, *command;
} CaptureCtx;

static void OnSnapshot(GObject *source, GAsyncResult *res, gpointer data) {
    CaptureCtx *ctx = data;
    GError *error = NULL;
    cairo_surface_t *surface = webkit_web_view_get_snapshot_finish(WEBKIT_WEB_VIEW(source), res, &error);
    // After the command times out or the tab closes, never write the PNG or read the tab.
    if (surface && (ctx->command->closed || ctx->tab->dead)) {
        cairo_surface_destroy(surface);
        surface = NULL;
    }
    if (!surface) {
        Reply_Send(ctx->reply, Failure(error ? error->message : "Cannot capture viewport"));
        if (error) g_error_free(error);
    } else {
        const char *title = webkit_web_view_get_title(ctx->tab->web);
        int viewport = ctx->tab->width;
        int width = cairo_image_surface_get_width(surface);
        double scale = viewport > 0 && width > 0 ? (double)width / viewport : 1.0;
        int height = cairo_image_surface_get_height(surface);
        // WebKit's snapshot surface is read-only; copy it so marks can draw.
        cairo_surface_t *copy = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
        if (cairo_surface_status(copy) == CAIRO_STATUS_SUCCESS) {
            cairo_t *cr = cairo_create(copy);
            cairo_set_source_surface(cr, surface, 0, 0);
            cairo_paint(cr);
            cairo_destroy(cr);
            cairo_surface_destroy(surface);
            surface = copy;
        } else {
            cairo_surface_destroy(copy);
        }
        Reply_Send(ctx->reply, SnapshotDeliver(surface, ctx->output, title ? title : "Viewport", ctx->marks, scale));
    }
    TabUnref(ctx->tab);
    g_free(ctx->output);
    g_free(ctx);
}

// command is the client's reply. It stays valid until reply completes and may be the same one.
static void Capture(Tab *tab, const char *output, JVal *marks, Reply *reply, Reply *command) {
    CaptureCtx *ctx = g_new0(CaptureCtx, 1);
    ctx->tab = TabRef(tab);
    ctx->output = output ? g_strdup(output) : NULL;
    ctx->marks = marks;
    ctx->reply = reply;
    ctx->command = command;
    webkit_web_view_get_snapshot(tab->web, WEBKIT_SNAPSHOT_REGION_VISIBLE, WEBKIT_SNAPSHOT_OPTIONS_NONE,
                                 NULL, OnSnapshot, ctx);
}

// ---- perception: trace, snapshot, wait_for ----

typedef struct {
    Tab *tab;
    JVal *args;
    const char *name;
    Reply *reply;
} PerceiveCtx;

typedef struct {
    Tab *tab;
    char *output;
    Reply *outer;
    JVal *snapshot;
} SnapshotCtx;

static void SnapshotImageDone(void *ud, JVal *image) {
    SnapshotCtx *ctx = ud;
    if (jget(image, "error")) {
        jfree(ctx->snapshot);
        Reply_Send(ctx->outer, image);
    } else {
        jmerge(ctx->snapshot, image);
        Reply_Send(ctx->outer, ctx->snapshot);
    }
    g_free(ctx->output);
    g_free(ctx);
}

static void PerceiveFinish(PerceiveCtx *ctx, JVal *result) {
    Reply_Send(ctx->reply, result);
    jfree(ctx->args);
    TabUnref(ctx->tab);
    g_free(ctx);
}

static void PerceiveJsDone(void *ud, JVal *js) {
    PerceiveCtx *ctx = ud;
    Tab *tab = ctx->tab;
    // name belongs to the Job, which is freed once the reply completes.
    if (ctx->reply->closed || tab->dead) {
        jfree(js);
        PerceiveFinish(ctx, Failure("Unknown tab"));
        return;
    }
    const char *name = ctx->name;
    if (jget(js, "error")) {
        PerceiveFinish(ctx, js);
        return;
    }
    if (name && strcmp(name, "preview_trace") == 0) {
        JVal *value = jget(js, "value");
        JVal *trace = jobj();
        jset(trace, "consoleEntries", ArrayToJson(tab->console));
        JVal *events = jarr();
        for (guint i = 0; i < tab->network->len; i++) jpush(events, jclone(tab->network->pdata[i]));
        if (value && value->kind == J_ARR)
            for (int i = 0; i < value->count; i++) jpush(events, jclone(value->items[i]));
        jset(trace, "networkEntries", events);
        if (jgetb(ctx->args, "clear", 0)) {
            g_ptr_array_set_size(tab->console, 0);
            g_ptr_array_set_size(tab->network, 0);
        }
        jfree(js);
        PerceiveFinish(ctx, trace);
        return;
    }
    JVal *args = ctx->args;
    JVal *snapshot = TabStatus(tab);
    JVal *value = jget(js, "value");
    if (value && value->kind == J_OBJ) jmerge(snapshot, jclone(value));
    jset(snapshot, "consoleEntries", ArrayToJson(tab->console));
    jset(snapshot, "networkEntries", ArrayToJson(tab->network));
    char *output = g_strdup(jgets(args, "output"));
    if (!output && jgetb(args, "save", 0)) {
        char *uuid = g_uuid_string_random();
        output = g_strdup_printf("%s/%s.png", g_get_tmp_dir(), uuid);
        g_free(uuid);
    }
    int marks = jgetb(args, "marks", 0);
    jfree(js);
    if (!output && !jgetb(args, "includeImage", 0) && !marks) {
        PerceiveFinish(ctx, snapshot);
        return;
    }
    JVal *nodes = marks ? jget(snapshot, "interactiveElements") : NULL;
    SnapshotCtx *shot = g_new0(SnapshotCtx, 1);
    shot->tab = tab;
    shot->output = output;
    shot->outer = ctx->reply;
    shot->snapshot = snapshot;
    Capture(tab, output, nodes, Reply_New(SnapshotImageDone, shot), ctx->reply);
    jfree(ctx->args);
    TabUnref(tab);
    g_free(ctx);
}

static void Perceive(Tab *tab, const char *name, JVal *args, const char *script, Reply *reply) {
    PerceiveCtx *ctx = g_new0(PerceiveCtx, 1);
    ctx->tab = TabRef(tab);
    ctx->args = jclone(args);
    ctx->name = name;
    ctx->reply = reply;
    PageScript(tab, script, ctx->args, 1, Reply_New(PerceiveJsDone, ctx));
}

typedef struct {
    Tab *tab;
    JVal *args;
    const char *script;
    Reply *reply;
    double expiry;
} WaitCtx;

static gboolean WaitTick(gpointer data);

static void WaitFinish(WaitCtx *ctx, JVal *result) {
    Reply_Send(ctx->reply, result);
    jfree(ctx->args);
    TabUnref(ctx->tab);
    g_free(ctx);
}

static void WaitResult(void *ud, JVal *result) {
    WaitCtx *ctx = ud;
    if (jget(result, "error") || ctx->reply->closed) {
        WaitFinish(ctx, result);
        return;
    }
    JVal *value = jget(result, "value");
    int truthy = 0;
    if (value) {
        if (value->kind == J_BOOL) truthy = value->boolean;
        else if (value->kind == J_NUM) truthy = value->num != 0;
        else if (value->kind == J_STR) truthy = value->str[0] != 0;
        else if (value->kind != J_NULL) truthy = 1;
    }
    jfree(result);
    if (truthy) {
        JVal *out = jobj();
        jsetbool(out, "value", 1);
        WaitFinish(ctx, out);
        return;
    }
    double now = g_get_monotonic_time() / 1e6;
    if (now >= ctx->expiry) {
        WaitFinish(ctx, Problem("timeout", "Condition timed out"));
        return;
    }
    g_timeout_add(40, WaitTick, ctx);
}

static gboolean WaitTick(gpointer data) {
    WaitCtx *ctx = data;
    // script belongs to the Job, which is freed once the reply completes.
    if (ctx->reply->closed) WaitFinish(ctx, Problem("timeout", "Condition timed out"));
    else PageScript(ctx->tab, ctx->script, ctx->args, 0, Reply_New(WaitResult, ctx));
    return G_SOURCE_REMOVE;
}

static void WaitFor(Tab *tab, JVal *args, const char *script, double expiry, Reply *reply) {
    WaitCtx *ctx = g_new0(WaitCtx, 1);
    ctx->tab = TabRef(tab);
    ctx->args = jclone(args);
    ctx->script = script;
    ctx->reply = reply;
    ctx->expiry = expiry;
    PageScript(tab, script, ctx->args, 0, Reply_New(WaitResult, ctx));
}

// ---- input synthesis ----

static GdkDevice *PointerDevice(GdkWindow *window) {
    GdkSeat *seat = gdk_display_get_default_seat(gdk_window_get_display(window));
    return seat ? gdk_seat_get_pointer(seat) : NULL;
}

static GdkDevice *KeyboardDevice(GdkWindow *window) {
    GdkSeat *seat = gdk_display_get_default_seat(gdk_window_get_display(window));
    return seat ? gdk_seat_get_keyboard(seat) : NULL;
}

static void Dispatch(Tab *tab, GdkEvent *event, GdkDevice *device) {
    GtkWidget *widget = GTK_WIDGET(tab->web);
    if (device) gdk_event_set_device(event, device);
    gtk_widget_event(widget, event);
    gdk_event_free(event);
}

static JVal *DoScroll(Tab *tab, JVal *args, double x, double y) {
    GtkWidget *widget = GTK_WIDGET(tab->web);
    GdkWindow *window = gtk_widget_get_window(widget);
    if (!window) return Failure("Missing window");
    double scale = gtk_widget_get_scale_factor(widget);
    if (scale <= 0) scale = 1;
    double deltaX = jgetn(args, "deltaX", 0), deltaY = jgetn(args, "deltaY", 0);
    GdkEvent *event = gdk_event_new(GDK_SCROLL);
    event->scroll.window = g_object_ref(window);
    event->scroll.time = GDK_CURRENT_TIME;
    event->scroll.x = x / scale;
    event->scroll.y = y / scale;
    event->scroll.direction = GDK_SCROLL_SMOOTH;
    // WebKitGTK converts smooth scroll units separately on each viewport axis.
    event->scroll.delta_x = deltaX / floor(pow(MAX(1, gtk_widget_get_allocated_width(widget)), 2.0 / 3.0));
    event->scroll.delta_y = deltaY / floor(pow(MAX(1, gtk_widget_get_allocated_height(widget)), 2.0 / 3.0));
    Dispatch(tab, event, PointerDevice(window));
    return NULL;
}

static JVal *DoPointer(Tab *tab, JVal *args, double x, double y) {
    const char *action = jgets(args, "action");
    if (!action) action = "click";
    int width = tab->width, height = tab->height;
    double scale = gtk_widget_get_scale_factor(GTK_WIDGET(tab->web));
    if (scale <= 0) scale = 1;
    GtkWidget *widget = GTK_WIDGET(tab->web);
    GdkWindow *window = gtk_widget_get_window(widget);
    if (!window) return Failure("Missing window");
    if (strcmp(action, "scroll") == 0) return DoScroll(tab, args, x, y);
    if (x < 0 || y < 0 || x > width || y > height) return Failure("Target outside viewport");
    int hover = strcmp(action, "hover") == 0;
    int count = strcmp(action, "double_click") == 0 ? 2 : 1;
    for (int i = 1; i <= count; i++) {
        for (int up = 0; up < 2; up++) {
            if (hover) {
                GdkEvent *motion = gdk_event_new(GDK_MOTION_NOTIFY);
                motion->motion.window = g_object_ref(window);
                motion->motion.time = GDK_CURRENT_TIME;
                motion->motion.x = x / scale;
                motion->motion.y = y / scale;
                motion->motion.x_root = x / scale;
                motion->motion.y_root = y / scale;
                Dispatch(tab, motion, PointerDevice(window));
                break;
            }
            GdkEventType type = up ? GDK_BUTTON_RELEASE : GDK_BUTTON_PRESS;
            GdkEvent *event = gdk_event_new(type);
            event->button.window = g_object_ref(window);
            event->button.time = GDK_CURRENT_TIME;
            event->button.x = x / scale;
            event->button.y = y / scale;
            event->button.x_root = x / scale;
            event->button.y_root = y / scale;
            event->button.button = 1;
            event->button.state = 0;
            Dispatch(tab, event, PointerDevice(window));
        }
    }
    return NULL;
}

static guint KeyCode(GdkKeymap *keymap, guint keyval) {
    GdkKeymapKey *keys = NULL;
    int count = 0;
    guint code = 0;
    if (gdk_keymap_get_entries_for_keyval(keymap, keyval, &keys, &count) && count > 0) code = keys[0].keycode;
    if (keys) g_free(keys);
    return code;
}

static JVal *DoKey(Tab *tab, JVal *args) {
    const char *name = jgets(args, "key");
    if (!name) return Failure("Unknown key");
    guint keyval = 0;
    if (strcmp(name, "Enter") == 0) keyval = GDK_KEY_Return;
    else if (strcmp(name, "Tab") == 0) keyval = GDK_KEY_Tab;
    else if (strcmp(name, "Escape") == 0) keyval = GDK_KEY_Escape;
    else if (strcmp(name, "ArrowLeft") == 0) keyval = GDK_KEY_Left;
    else if (strcmp(name, "ArrowRight") == 0) keyval = GDK_KEY_Right;
    else if (strcmp(name, "ArrowUp") == 0) keyval = GDK_KEY_Up;
    else if (strcmp(name, "ArrowDown") == 0) keyval = GDK_KEY_Down;
    else if (strcmp(name, "Space") == 0) keyval = GDK_KEY_space;
    else return Failure("Unknown key");
    GdkModifierType state = 0;
    const char *modifiers = jgets(args, "modifiers");
    if (modifiers && modifiers[0]) {
        char **parts = g_strsplit(modifiers, "+", -1);
        for (char **p = parts; *p; p++) {
            if (strcmp(*p, "Shift") == 0) state |= GDK_SHIFT_MASK;
            else if (strcmp(*p, "Control") == 0) state |= GDK_CONTROL_MASK;
            else if (strcmp(*p, "Option") == 0) state |= GDK_MOD1_MASK;
            else if (strcmp(*p, "Command") == 0) state |= GDK_SUPER_MASK;
            else { g_strfreev(parts); return Failure("Unknown modifier"); }
        }
        g_strfreev(parts);
    }
    GtkWidget *widget = GTK_WIDGET(tab->web);
    GdkWindow *window = gtk_widget_get_window(widget);
    if (!window) return Failure("Missing window");
    GdkKeymap *keymap = gdk_keymap_get_for_display(gdk_window_get_display(window));
    guint keycode = KeyCode(keymap, keyval);
    for (int i = 0; i < 2; i++) {
        GdkEvent *event = gdk_event_new(i ? GDK_KEY_RELEASE : GDK_KEY_PRESS);
        event->key.window = g_object_ref(window);
        event->key.time = GDK_CURRENT_TIME;
        event->key.state = state;
        event->key.keyval = keyval;
        event->key.hardware_keycode = keycode;
        event->key.group = 0;
        Dispatch(tab, event, KeyboardDevice(window));
    }
    return NULL;
}

static JVal *PrepareUpload(Tab *tab, const char *name) {
    if (!tab->upload_root || !name || !name[0] || strchr(name, '/') || strcmp(name, ".") == 0 ||
        strcmp(name, "..") == 0 || tab->uploads->len >= 32)
        return Problem("policy", "Choose a single file within uploadRoot");
    int root = open(tab->upload_root, O_DIRECTORY | O_NOFOLLOW | O_RDONLY | O_CLOEXEC);
    if (root < 0) return Failure("Cannot open upload root");
    int fd = openat(root, name, O_NOFOLLOW | O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    close(root);
    if (fd < 0) return Failure("Cannot open upload file");
    struct stat info;
    if (fstat(fd, &info) || !S_ISREG(info.st_mode) || info.st_size > 16777216) {
        close(fd);
        return Failure("Expected a regular file up to 16 MiB");
    }
    size_t size = (size_t)info.st_size;
    char *bytes = malloc(size ? size : 1);
    size_t done = 0;
    while (done < size) {
        ssize_t n = read(fd, bytes + done, size - done);
        if (n <= 0) break;
        done += (size_t)n;
    }
    close(fd);
    if (done != size) { free(bytes); return Failure("Cannot read upload file"); }
    char *uuid = g_uuid_string_random();
    char *dir = g_build_filename(g_get_tmp_dir(), uuid, NULL);
    g_free(uuid);
    if (g_mkdir_with_parents(dir, 0700) != 0) { free(bytes); g_free(dir); return Failure("Cannot stage file"); }
    g_ptr_array_add(tab->uploads, g_strdup(dir));
    char *target = g_build_filename(dir, name, NULL);
    g_free(dir);
    int out = open(target, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (out < 0 || write(out, bytes, size) != (ssize_t)size) {
        if (out >= 0) close(out);
        free(bytes);
        g_free(target);
        return Failure("Cannot stage file");
    }
    close(out);
    free(bytes);
    g_free(tab->upload_path);
    tab->upload_path = target;
    return NULL;
}

static gboolean OnFileChooser(WebKitWebView *view, WebKitFileChooserRequest *request, gpointer data) {
    Tab *tab = data;
    Reply *reply = tab->upload_reply;
    if (tab->dead || !reply || !tab->upload_path || webkit_file_chooser_request_get_select_multiple(request) ||
        !Permitted(webkit_web_view_get_uri(view), tab->origin, tab->local)) {
        webkit_file_chooser_request_cancel(request);
        return TRUE;
    }
    const char *files[] = { tab->upload_path, NULL };
    webkit_file_chooser_request_select_files(request, files);
    tab->upload_reply = NULL;
    Reply_Send(reply, OkResult());
    return TRUE;
}

typedef struct {
    Tab *tab;
    Reply *outer, *reply;
} UploadWait;

static void UploadFinished(void *ud, JVal *result) {
    UploadWait *wait = ud;
    Tab *tab = wait->tab;
    if (!tab->dead && (!tab->upload_reply || tab->upload_reply == wait->reply)) {
        // Still in the slot only when the deadline fired: release the tab's hold.
        if (tab->upload_reply) {
            tab->upload_reply = NULL;
            Reply_Fail(wait->reply, "timeout", "Upload timed out");
        }
        g_free(tab->upload_path);
        tab->upload_path = NULL;
    }
    Reply_Send(wait->outer, result);
    TabUnref(tab);
    g_free(wait);
}

typedef struct {
    Tab *tab;
    JVal *args;
    Reply *reply;
    int native, key, upload;
    double expiry;
} InputCtx;

static void InputFinish(InputCtx *ctx, JVal *result) {
    Reply_Send(ctx->reply, result);
    jfree(ctx->args);
    TabUnref(ctx->tab);
    g_free(ctx);
}

static void InputMouseAck(void *ud, JVal *ack) {
    jfree(ack);
    InputFinish(ud, OkResult());
}

static void InputJsDone(void *ud, JVal *js) {
    InputCtx *ctx = ud;
    Tab *tab = ctx->tab;
    // A timed out or closed command must not click, type or stage files.
    if (ctx->reply->closed || tab->dead) {
        jfree(js);
        InputFinish(ctx, Failure("Unknown tab"));
        return;
    }
    if (jget(js, "error") || !ctx->native) {
        InputFinish(ctx, js);
        return;
    }
    if (g_get_monotonic_time() / 1e6 >= ctx->expiry) {
        jfree(js);
        InputFinish(ctx, Problem("timeout", "Input timed out"));
        return;
    }
    JVal *point = jget(js, "value");
    if (ctx->key) {
        JVal *issue = DoKey(tab, ctx->args);
        jfree(js);
        InputFinish(ctx, issue ? issue : OkResult());
        return;
    }
    double x = jgetn(point, "x", 0), y = jgetn(point, "y", 0);
    int waitForMouseUp = jgetb(point, "waitForMouseUp", 0);
    if (ctx->upload) {
        if (tab->upload_reply) {
            Reply *old = tab->upload_reply;
            tab->upload_reply = NULL;
            Reply_Fail(old, "timeout", "Upload timed out");
        }
        JVal *issue = PrepareUpload(tab, jgets(ctx->args, "path"));
        if (issue) {
            jfree(js);
            InputFinish(ctx, issue);
            return;
        }
        double remaining = ctx->expiry - g_get_monotonic_time() / 1e6;
        if (remaining <= 0) {
            jfree(js);
            InputFinish(ctx, Problem("timeout", "Upload timed out"));
            return;
        }
        UploadWait *wait = g_new0(UploadWait, 1);
        wait->tab = TabRef(tab);
        wait->outer = ctx->reply;
        Reply *upload = Reply_New(UploadFinished, wait);
        wait->reply = upload;
        tab->upload_reply = upload;
        Reply_DeadlineMsg(upload, remaining < 2 ? remaining : 2, "timeout", "Upload timed out");
        JVal *clickArgs = jobj();
        jsetstr(clickArgs, "action", "click");
        JVal *clickIssue = DoPointer(tab, clickArgs, x, y);
        jfree(clickArgs);
        if (clickIssue) {
            tab->upload_reply = NULL;
            Reply_Send(upload, clickIssue);
        }
        jfree(js);
        jfree(ctx->args);
        TabUnref(tab);
        g_free(ctx);
        return;
    }
    JVal *issue = DoPointer(tab, ctx->args, x, y);
    jfree(js);
    if (issue) {
        InputFinish(ctx, issue);
        return;
    }
    if (!waitForMouseUp) {
        InputFinish(ctx, OkResult());
        return;
    }
    PageScript(tab, "return await globalThis.dormerMouseUp", NULL, 1, Reply_New(InputMouseAck, ctx));
}

static void Input(Tab *tab, JVal *args, const char *script, Reply *reply) {
    const char *action = jgets(args, "action");
    if (!action) action = "none";
    int key = strcmp(action, "press_key") == 0;
    int upload = strcmp(action, "upload_file") == 0;
    int native = key || upload || jgetb(args, "native", tab->offscreen);
    if (strcmp(action, "right_click") == 0 || strcmp(action, "select_option") == 0 ||
        strcmp(action, "type") == 0) native = 0;
    if (strcmp(action, "hover") == 0 && !jgetb(args, "native", 0)) native = 0;
    if (native && !tab->window) { Reply_Send(reply, Failure("Missing window")); return; }
    JVal *options = jclone(args);
    jsetbool(options, "native", native);
    InputCtx *ctx = g_new0(InputCtx, 1);
    ctx->tab = TabRef(tab);
    ctx->args = jclone(args);
    ctx->reply = reply;
    ctx->native = native;
    ctx->key = key;
    ctx->upload = upload;
    ctx->expiry = g_get_monotonic_time() / 1e6 + jgetn(args, "timeoutMs", 15000) / 1000.0;
    PageScript(tab, script, options, 1, Reply_New(InputJsDone, ctx));
    jfree(options);
}

// ---- cookies ----

typedef struct {
    Tab *tab;
    Reply *reply;
    int count, pending;
} CookieCtx;

static void OnAllCookies(GObject *source, GAsyncResult *res, gpointer data) {
    CookieCtx *ctx = data;
    GError *error = NULL;
    GList *list = webkit_cookie_manager_get_all_cookies_finish(WEBKIT_COOKIE_MANAGER(source), res, &error);
    if (error) {
        Reply_Send(ctx->reply, Failure(error->message));
        g_error_free(error);
        g_list_free(list);
        g_free(ctx);
        return;
    }
    JVal *out = jarr();
    for (GList *l = list; l; l = l->next) {
        SoupCookie *cookie = l->data;
        JVal *item = jobj();
        jsetstr(item, "name", soup_cookie_get_name(cookie));
        jsetstr(item, "value", soup_cookie_get_value(cookie));
        jsetstr(item, "domain", soup_cookie_get_domain(cookie));
        jsetstr(item, "path", soup_cookie_get_path(cookie));
        jsetbool(item, "secure", soup_cookie_get_secure(cookie));
        jsetbool(item, "httpOnly", soup_cookie_get_http_only(cookie));
        jpush(out, item);
    }
    g_list_free_full(list, (GDestroyNotify)soup_cookie_free);
    JVal *result = jobj();
    jset(result, "cookies", out);
    Reply_Send(ctx->reply, result);
    g_free(ctx);
}

static void OnCookieAdded(GObject *source, GAsyncResult *res, gpointer data) {
    CookieCtx *ctx = data;
    GError *error = NULL;
    webkit_cookie_manager_add_cookie_finish(WEBKIT_COOKIE_MANAGER(source), res, &error);
    if (error) {
        g_error_free(error);
        ctx->count = -1;
    }
    // Every write holds ctx, so reply once the last one lands.
    if (--ctx->pending) return;
    if (ctx->count < 0) {
        Reply_Send(ctx->reply, Failure("Cannot write cookie"));
    } else {
        JVal *result = jobj();
        jsetnum(result, "written", ctx->count);
        Reply_Send(ctx->reply, result);
    }
    g_free(ctx);
}

typedef struct {
    WebKitWebsiteDataManager *manager;
    CookieCtx *ctx;
} CookieRead;

static gboolean CookieReadLater(gpointer data) {
    CookieRead *read = data;
    // The data manager owns the cookie manager and outlives a closed tab here.
    webkit_cookie_manager_get_all_cookies(webkit_website_data_manager_get_cookie_manager(read->manager),
                                          NULL, OnAllCookies, read->ctx);
    g_object_unref(read->manager);
    g_free(read);
    return G_SOURCE_REMOVE;
}

static void Cookies(Tab *tab, JVal *values, Reply *reply) {
    WebKitWebsiteDataManager *manager = webkit_web_context_get_website_data_manager(tab->context);
    WebKitCookieManager *cm = webkit_website_data_manager_get_cookie_manager(manager);
    CookieCtx *ctx = g_new0(CookieCtx, 1);
    ctx->tab = tab;
    ctx->reply = reply;
    if (!values) {
        // Let cookie writes started by the page reach the network process first.
        CookieRead *read = g_new0(CookieRead, 1);
        read->manager = g_object_ref(manager);
        read->ctx = ctx;
        g_timeout_add(20, CookieReadLater, read);
        return;
    }
    const char *uri = webkit_web_view_get_uri(tab->web);
    GUri *u = uri ? g_uri_parse(uri, G_URI_FLAGS_NONE, NULL) : NULL;
    const char *host = u ? g_uri_get_host(u) : NULL;
    if (tab->persistent || !host || strcmp(host, "127.0.0.1") != 0 || values->kind != J_OBJ ||
        values->nfields == 0 || values->nfields > 32) {
        if (u) g_uri_unref(u);
        g_free(ctx);
        Reply_Send(reply, Problem("policy", "Expected ephemeral loopback fixture preferences"));
        return;
    }
    GList *batch = NULL;
    for (int i = 0; i < values->nfields; i++) {
        const char *name = values->fields[i].key;
        JVal *value = values->fields[i].val;
        int valid = g_str_has_prefix(name, "dormer_test_") && strlen(name) <= 64 &&
                    value->kind == J_STR && strlen(value->str) <= 64;
        for (const char *c = name; valid && *c; c++)
            if (!((*c >= 'a' && *c <= 'z') || (*c >= '0' && *c <= '9') || *c == '_')) valid = 0;
        for (const char *c = value->str; valid && *c; c++)
            if (!g_ascii_isalnum(*c)) valid = 0;
        if (!valid) {
            if (u) g_uri_unref(u);
            g_list_free_full(batch, (GDestroyNotify)soup_cookie_free);
            g_free(ctx);
            Reply_Send(reply, Problem("policy", "Use dormer_test_ keys and short alphanumeric values"));
            return;
        }
        SoupCookie *cookie = soup_cookie_new(name, value->str, host, "/", -1);
        if (!cookie) {
            if (u) g_uri_unref(u);
            g_list_free_full(batch, (GDestroyNotify)soup_cookie_free);
            g_free(ctx);
            Reply_Send(reply, Failure("Invalid preference"));
            return;
        }
        batch = g_list_prepend(batch, cookie);
    }
    if (u) g_uri_unref(u);
    ctx->count = values->nfields;
    for (GList *l = batch; l; l = l->next) {
        ctx->pending++;
        webkit_cookie_manager_add_cookie(cm, l->data, NULL, OnCookieAdded, ctx);
    }
    g_list_free_full(batch, (GDestroyNotify)soup_cookie_free);
}

// ---- network policy, navigation, downloads ----

static void FinishNavigation(Tab *tab) {
    Reply *reply = tab->nav_reply;
    tab->nav_pending = 0;
    tab->nav_reply = NULL;
    Reply_Send(reply, TabStatus(tab));
}

// Fragment changes and same-document history traversal do not start a load.
// Never complete a provisional network navigation just because its URI changed.
static void OnUriChanged(WebKitWebView *view, GParamSpec *spec, gpointer data) {
    (void)spec;
    Tab *tab = data;
    if (tab->dead || tab->nav_pending != 1 || !tab->history_uri || webkit_web_view_is_loading(view)) return;
    if (g_strcmp0(webkit_web_view_get_uri(view), tab->history_uri) != 0) return;
    TabEvent(tab, "navigation.finished", TabStatus(tab));
    FinishNavigation(tab);
}

static void OnLoadChanged(WebKitWebView *view, WebKitLoadEvent event, gpointer data) {
    (void)view;
    Tab *tab = data;
    if (tab->dead) return;
    // Ignore a stopped or superseded load until ours starts. If a stale one starts late and
    // claims the reply, its cancellation in OnLoadFailed hands the claim back.
    if (event == WEBKIT_LOAD_STARTED && tab->nav_pending == 1) tab->nav_pending = 2;
    if (event == WEBKIT_LOAD_FINISHED) {
        TabEvent(tab, "navigation.finished", TabStatus(tab));
        if (tab->nav_pending == 2 && tab->nav_reply) FinishNavigation(tab);
    }
}

static gboolean OnLoadFailed(WebKitWebView *view, WebKitLoadEvent event, gchar *uri, GError *error, gpointer data) {
    (void)view;
    (void)event;
    (void)uri;
    Tab *tab = data;
    if (tab->dead) return FALSE;
    if (tab->nav_pending == 2 && g_error_matches(error, WEBKIT_NETWORK_ERROR, WEBKIT_NETWORK_ERROR_CANCELLED)) {
        tab->nav_pending = 1;
        return TRUE;
    }
    if (tab->nav_reply && (tab->nav_pending == 2 ||
        g_error_matches(error, WEBKIT_POLICY_ERROR, WEBKIT_POLICY_ERROR_CANNOT_USE_RESTRICTED_PORT))) {
        Reply *reply = tab->nav_reply;
        tab->nav_pending = 0;
        tab->nav_reply = NULL;
        Reply_Send(reply, Problem("navigation_failed", error ? error->message : "Navigation failed"));
        return TRUE;
    }
    // WebKit's own error page would replace the load we are still waiting for.
    return tab->nav_pending != 0;
}

static void OnProcessTerminated(WebKitWebView *view, WebKitWebProcessTerminationReason reason, gpointer data) {
    (void)view;
    (void)reason;
    Tab *tab = data;
    if (tab->dead) return;
    TabEvent(tab, "process.terminated", jobj());
    if (tab->nav_pending && tab->nav_reply) {
        Reply *reply = tab->nav_reply;
        tab->nav_pending = 0;
        tab->nav_reply = NULL;
        Reply_Send(reply, Failure("Web content process terminated"));
    }
}

static void Popup(Tab *parent, const char *url);

static GtkWidget *OnCreate(WebKitWebView *view, WebKitNavigationAction *action, gpointer data) {
    (void)view;
    (void)action;
    (void)data;
    return NULL;
}

static gboolean OnDecidePolicy(WebKitWebView *view, WebKitPolicyDecision *decision,
                               WebKitPolicyDecisionType type, gpointer data) {
    (void)view;
    Tab *tab = data;
    if (tab->dead) return FALSE;
    if (type == WEBKIT_POLICY_DECISION_TYPE_NAVIGATION_ACTION) {
        WebKitNavigationAction *action =
            webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
        WebKitURIRequest *request = action ? webkit_navigation_action_get_request(action) : NULL;
        const char *uri = request ? webkit_uri_request_get_uri(request) : NULL;
        if (Permitted(uri, tab->origin, tab->local)) webkit_policy_decision_use(decision);
        else webkit_policy_decision_ignore(decision);
        return TRUE;
    }
    if (type == WEBKIT_POLICY_DECISION_TYPE_NEW_WINDOW_ACTION) {
        WebKitNavigationAction *action =
            webkit_navigation_policy_decision_get_navigation_action(WEBKIT_NAVIGATION_POLICY_DECISION(decision));
        WebKitURIRequest *request = action ? webkit_navigation_action_get_request(action) : NULL;
        const char *uri = request ? webkit_uri_request_get_uri(request) : NULL;
        if (uri && Permitted(uri, tab->origin, tab->local)) Popup(tab, uri);
        webkit_policy_decision_ignore(decision);
        return TRUE;
    }
    if (type == WEBKIT_POLICY_DECISION_TYPE_RESPONSE) {
        WebKitResponsePolicyDecision *rpd = WEBKIT_RESPONSE_POLICY_DECISION(decision);
        WebKitURIResponse *response = webkit_response_policy_decision_get_response(rpd);
        const char *uri = response ? webkit_uri_response_get_uri(response) : NULL;
        guint status = response ? webkit_uri_response_get_status_code(response) : 0;
        const char *mime = response ? webkit_uri_response_get_mime_type(response) : NULL;
        JVal *entry = jobj();
        jsetstr(entry, "url", uri ? uri : "");
        jsetnum(entry, "status", status);
        jsetstr(entry, "type", "navigation");
        Append(tab->network, entry);
        int attachment = 0;
        SoupMessageHeaders *headers = response ? webkit_uri_response_get_http_headers(response) : NULL;
        if (headers) {
            const char *disposition = soup_message_headers_get_one(headers, "Content-Disposition");
            if (disposition && g_ascii_strncasecmp(disposition, "attachment", 10) == 0) attachment = 1;
        }
        int safe = Permitted(uri, tab->origin, tab->local);
        int supported = webkit_response_policy_decision_is_mime_type_supported(rpd);
        (void)mime;
        if (safe && tab->download_dir && (attachment || !supported)) {
            webkit_policy_decision_download(decision);
            return TRUE;
        }
        if (supported && !attachment && safe) webkit_policy_decision_use(decision);
        else webkit_policy_decision_ignore(decision);
        return TRUE;
    }
    return FALSE;
}

typedef struct {
    Tab *tab;
    char *path;
    WebKitDownload *download;
} DownloadWatch;

static void OnDownloadFinished(WebKitDownload *download, gpointer data) {
    DownloadWatch *watch = data;
    Tab *tab = watch->tab;
    if (!tab->dead) {
        JVal *payload = jobj();
        jsetstr(payload, "path", watch->path);
        TabEvent(tab, "download.finished", payload);
        g_hash_table_remove(tab->downloads, watch->path);
    }
    g_signal_handlers_disconnect_by_data(download, watch);
    watch->download = NULL;
    g_free(watch->path);
    g_free(watch);
}

static void OnDownloadFailed(WebKitDownload *download, GError *error, gpointer data) {
    DownloadWatch *watch = data;
    Tab *tab = watch->tab;
    unlink(watch->path);
    if (!tab->dead) {
        JVal *payload = Failure(error ? error->message : "Download failed");
        TabEvent(tab, "download.failed", payload);
        g_hash_table_remove(tab->downloads, watch->path);
    }
    g_signal_handlers_disconnect_by_data(download, watch);
    watch->download = NULL;
    g_free(watch->path);
    g_free(watch);
}

static void OnDownloadStarted(WebKitWebView *view, WebKitDownload *download, gpointer data) {
    (void)view;
    Tab *tab = data;
    if (tab->dead) return;
    const char *uri = webkit_uri_request_get_uri(webkit_download_get_request(download));
    if (!tab->download_dir || !Permitted(uri, tab->origin, tab->local)) {
        webkit_download_cancel(download);
        return;
    }
    char *uuid = g_uuid_string_random();
    char *name = g_strdup_printf("%s.download", uuid);
    g_free(uuid);
    char *path = g_build_filename(tab->download_dir, name, NULL);
    g_free(name);
    webkit_download_set_allow_overwrite(download, FALSE);
    webkit_download_set_destination(download, path);
    WebKitURIResponse *response = webkit_download_get_response(download);
    const char *suggested = response ? webkit_uri_response_get_suggested_filename(response) : NULL;
    DownloadWatch *watch = g_new0(DownloadWatch, 1);
    watch->tab = tab;
    watch->path = g_strdup(path);
    watch->download = download;
    g_hash_table_insert(tab->downloads, g_strdup(path), watch);
    g_signal_connect(download, "finished", G_CALLBACK(OnDownloadFinished), watch);
    g_signal_connect(download, "failed", G_CALLBACK(OnDownloadFailed), watch);
    JVal *payload = jobj();
    jsetstr(payload, "path", path);
    jsetstr(payload, "suggestedName", suggested ? suggested : "");
    TabEvent(tab, "download.started", payload);
    g_free(path);
}

static void Navigate(Tab *tab, const char *name, const char *url, double timeout, Reply *reply);

// ---- kit://app/ scheme ----

static int OpenAsset(Tab *tab, const char *uri) {
    GUri *u = g_uri_parse(uri, G_URI_FLAGS_NONE, NULL);
    if (!u) return -1;
    int fd = -1;
    if (g_strcmp0(g_uri_get_scheme(u), "kit") == 0 && g_strcmp0(g_uri_get_host(u), "app") == 0 &&
        g_uri_get_port(u) == -1 && !g_uri_get_userinfo(u)) {
        char *rawpath = g_strdup(g_uri_get_path(u) ? g_uri_get_path(u) : "/");
        char *path = g_uri_unescape_string(rawpath, NULL);
        g_free(rawpath);
        if (!path) { g_uri_unref(u); return -1; }
        if (path[0] == 0 || strcmp(path, "/") == 0) {
            g_free(path);
            path = g_strdup("/index.html");
        }
        fd = dup(tab->asset_root);
        char **parts = g_strsplit(path, "/", -1);
        for (char **p = parts; *p && fd >= 0; p++) {
            if (p[0][0] == 0) continue;
            if (strcmp(*p, "..") == 0 || strcmp(*p, ".") == 0) { close(fd); fd = -1; break; }
            int next = openat(fd, *p, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            close(fd);
            fd = next;
        }
        g_strfreev(parts);
        g_free(path);
    }
    g_uri_unref(u);
    return fd;
}

static int Decimal(const char *s, size_t n, uint64_t *value) {
    if (n == 0 || n > 19) return 0;
    *value = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') return 0;
        *value = *value * 10 + (uint64_t)(s[i] - '0');
    }
    return 1;
}

static int ParseRange(const char *header, uint64_t size, uint64_t *start, uint64_t *end) {
    if (!header || g_ascii_strncasecmp(header, "bytes=", 6) != 0 || !size) return 0;
    const char *pair = header + 6;
    const char *dash = strchr(pair, '-');
    if (!dash || strchr(dash + 1, '-') || strchr(pair, ',')) return 0;
    uint64_t value = 0;
    if (dash == pair) {
        if (!Decimal(dash + 1, strlen(dash + 1), &value) || !value) return 0;
        *start = size - (value < size ? value : size);
        *end = size;
        return 1;
    }
    if (!Decimal(pair, (size_t)(dash - pair), start) || *start >= size) return 0;
    if (dash[1]) {
        if (!Decimal(dash + 1, strlen(dash + 1), &value) || value < *start) return 0;
        *end = value + 1 < size ? value + 1 : size;
    }
    return 1;
}

static const char *MimeFor(const char *path) {
    if (g_str_has_suffix(path, ".js") || g_str_has_suffix(path, ".mjs")) return "text/javascript";
    if (g_str_has_suffix(path, ".html") || g_str_has_suffix(path, ".htm")) return "text/html";
    if (g_str_has_suffix(path, ".css")) return "text/css";
    if (g_str_has_suffix(path, ".json")) return "application/json";
    if (g_str_has_suffix(path, ".png")) return "image/png";
    if (g_str_has_suffix(path, ".jpg") || g_str_has_suffix(path, ".jpeg")) return "image/jpeg";
    if (g_str_has_suffix(path, ".svg")) return "image/svg+xml";
    if (g_str_has_suffix(path, ".mp4")) return "video/mp4";
    if (g_str_has_suffix(path, ".bin")) return "application/octet-stream";
    gboolean certain = FALSE;
    char *type = g_content_type_guess(path, NULL, 0, &certain);
    const char *mime = g_content_type_get_mime_type(type);
    g_free(type);
    // g_content_type_get_mime_type returns a newly allocated string.
    static char buffer[128];
    g_strlcpy(buffer, mime ? mime : "application/octet-stream", sizeof buffer);
    g_free((char *)mime);
    return buffer;
}

static void KitRequest(WebKitURISchemeRequest *request, gpointer data) {
    Tab *tab = data;
    const char *uri = webkit_uri_scheme_request_get_uri(request);
    const char *method = webkit_uri_scheme_request_get_http_method(request);
    int head = method && g_ascii_strcasecmp(method, "HEAD") == 0;
    int get = method && g_ascii_strcasecmp(method, "GET") == 0;
    int fd = OpenAsset(tab, uri);
    struct stat info;
    int found = fd >= 0 && fstat(fd, &info) == 0 && S_ISREG(info.st_mode);
    uint64_t size = found ? (uint64_t)info.st_size : 0, start = 0, end = size;
    const char *range = NULL;
    SoupMessageHeaders *requestHeaders = webkit_uri_scheme_request_get_http_headers(request);
    if (requestHeaders) range = soup_message_headers_get_one(requestHeaders, "Range");
    int status = 200;
    if (!head && !get) status = 405;
    else if (!found) status = 404;
    else if (range) {
        if (ParseRange(range, size, &start, &end)) status = 206;
        else status = 416;
    }
    if (status >= 400) start = end = 0;
    if (status == 200 || status == 206 || status == 404 || status == 416) {
    }
    size_t length = head ? 0 : (size_t)(end - start);
    unsigned char *bytes = NULL;
    if (length) {
        bytes = malloc(length);
        size_t got = 0;
        while (got < length) {
            ssize_t n = pread(fd, bytes + got, length - got, (off_t)(start + got));
            if (n <= 0) break;
            got += (size_t)n;
        }
        if (got != length) { free(bytes); bytes = NULL; length = 0; status = 500; }
    }
    if (fd >= 0) close(fd);
    GInputStream *stream;
    if (bytes && length) stream = g_memory_input_stream_new_from_data(bytes, length, free);
    else { free(bytes); stream = g_memory_input_stream_new(); }
    WebKitURISchemeResponse *response = webkit_uri_scheme_response_new(stream, (gint64)length);
    g_object_unref(stream);
    webkit_uri_scheme_response_set_status(response, (guint)status, status == 206 ? "Partial Content" :
        status == 404 ? "Not Found" : status == 416 ? "Range Not Satisfiable" : status == 405 ? "Method Not Allowed" :
        status == 500 ? "Internal Server Error" : "OK");
    GUri *parsed = g_uri_parse(uri, G_URI_FLAGS_NONE, NULL);
    char *unescaped = parsed && g_uri_get_path(parsed) ? g_uri_unescape_string(g_uri_get_path(parsed), NULL) : NULL;
    if (parsed) g_uri_unref(parsed);
    if (unescaped && (!unescaped[0] || strcmp(unescaped, "/") == 0)) {
        g_free(unescaped);
        unescaped = g_strdup("/index.html");
    }
    const char *mime = unescaped ? MimeFor(unescaped) : "application/octet-stream";
    webkit_uri_scheme_response_set_content_type(response, mime);
    g_free(unescaped);
    SoupMessageHeaders *headers = soup_message_headers_new(SOUP_MESSAGE_HEADERS_RESPONSE);
    soup_message_headers_append(headers, "Accept-Ranges", "bytes");
    soup_message_headers_append(headers, "X-Content-Type-Options", "nosniff");
    soup_message_headers_append(headers, "Cache-Control", "no-store");
    char lengthText[32];
    g_snprintf(lengthText, sizeof lengthText, "%" G_GUINT64_FORMAT, (uint64_t)(end - start));
    soup_message_headers_append(headers, "Content-Length", lengthText);
    if (status == 206) {
        char rangeText[96];
        g_snprintf(rangeText, sizeof rangeText, "bytes %" G_GUINT64_FORMAT "-%" G_GUINT64_FORMAT "/%" G_GUINT64_FORMAT,
                   start, end - 1, size);
        soup_message_headers_append(headers, "Content-Range", rangeText);
    } else if (status == 416) {
        char rangeText[64];
        g_snprintf(rangeText, sizeof rangeText, "bytes */%" G_GUINT64_FORMAT, size);
        soup_message_headers_append(headers, "Content-Range", rangeText);
    }
    // WebKit takes ownership of the response headers.
    webkit_uri_scheme_response_set_http_headers(response, headers);
    webkit_uri_scheme_request_finish_with_response(request, response);
    g_object_unref(response);
}

// ---- tabs ----

static void ClearUploads(Tab *tab) {
    for (guint i = 0; i < tab->uploads->len; i++) {
        const char *dir = tab->uploads->pdata[i];
        GDir *d = g_dir_open(dir, 0, NULL);
        if (d) {
            const char *name;
            while ((name = g_dir_read_name(d))) {
                char *path = g_build_filename(dir, name, NULL);
                unlink(path);
                g_free(path);
            }
            g_dir_close(d);
        }
        rmdir(dir);
    }
    g_ptr_array_set_size(tab->uploads, 0);
}

static gboolean DropView(gpointer web) {
    g_object_unref(web);
    return G_SOURCE_REMOVE;
}

static void TabDispose(Tab *tab) {
    if (!tab || tab->dead) return;
    tab->dead = 1;
    if (tabs) g_hash_table_remove(tabs, tab->key);
    if (tab->downloads) {
        GHashTableIter iter;
        gpointer value;
        g_hash_table_iter_init(&iter, tab->downloads);
        while (g_hash_table_iter_next(&iter, NULL, &value)) {
            DownloadWatch *watch = value;
            if (watch->download) {
                g_signal_handlers_disconnect_by_data(watch->download, watch);
                webkit_download_cancel(watch->download);
            }
            unlink(watch->path);
            g_free(watch->path);
            g_free(watch);
        }
        g_hash_table_destroy(tab->downloads);
        tab->downloads = NULL;
    }
    ClearUploads(tab);
    if (tab->upload_reply) {
        Reply *reply = tab->upload_reply;
        tab->upload_reply = NULL;
        Reply_Send(reply, Failure("Tab closed"));
    }
    g_free(tab->upload_path);
    tab->upload_path = NULL;
    if (tab->nav_reply) {
        Reply *reply = tab->nav_reply;
        tab->nav_reply = NULL;
        tab->nav_pending = 0;
        Reply_Send(reply, Failure("Tab closed"));
    }
    if (tab->web) {
        webkit_web_view_stop_loading(tab->web);
        g_signal_handlers_disconnect_by_data(tab->web, tab);
    }
    if (tab->ucm) {
        g_signal_handlers_disconnect_by_data(tab->ucm, tab);
        webkit_user_content_manager_unregister_script_message_handler(tab->ucm, "diagnostics");
        webkit_user_content_manager_unregister_script_message_handler(tab->ucm, "native");
        g_clear_object(&tab->ucm);
    }
    if (tab->window) {
        // This may run inside a signal of the view, which WebKit keeps using after we return.
        if (tab->web) g_idle_add(DropView, g_object_ref(tab->web));
        gtk_widget_destroy(tab->window);
        tab->window = NULL;
        tab->web = NULL;
    }
    if (tab->context) {
        g_signal_handlers_disconnect_by_data(tab->context, tab);
        g_clear_object(&tab->context);
    }
    if (tab->asset_root >= 0) close(tab->asset_root);
    g_ptr_array_free(tab->console, TRUE);
    g_ptr_array_free(tab->messages, TRUE);
    g_ptr_array_free(tab->network, TRUE);
    g_ptr_array_free(tab->events, TRUE);
    g_ptr_array_free(tab->uploads, TRUE);
    g_free(tab->key);
    g_free(tab->origin);
    g_free(tab->upload_root);
    g_free(tab->download_dir);
    g_free(tab->profile);
    TabUnref(tab);
}

static guint TabCount(void) {
    return tabs ? g_hash_table_size(tabs) : 0;
}

static void Open(const char *key, JVal *args, const char *hook, double timeout, Reply *reply);

typedef struct { Tab *parent; char *key; } PopupCtx;

static void PopupDone(void *ud, JVal *result) {
    PopupCtx *ctx = ud;
    Tab *parent = ctx->parent;
    if (!parent->dead && FindTab(parent->key) == parent) {
        Tab *child = FindTab(ctx->key);
        if (jget(result, "error")) {
            TabEvent(parent, "popup.failed", result);
            if (child) TabDispose(child);
        } else {
            TabEvent(parent, "popup.opened", result);
        }
    } else {
        // Nobody knows this key any more, so nobody could close the tab.
        TabDispose(FindTab(ctx->key));
        jfree(result);
    }
    TabUnref(parent);
    g_free(ctx->key);
    g_free(ctx);
}

static void Popup(Tab *parent, const char *url) {
    if (!parent->popups || parent->local || TabCount() >= TAB_LIMIT) return;
    if (!Permitted(url, parent->origin, parent->local)) return;
    char *uuid = g_uuid_string_random();
    JVal *args = jobj();
    jsetstr(args, "url", url);
    jsetbool(args, "offscreen", 1);
    jsetbool(args, "lockOrigin", parent->origin != NULL);
    jsetnum(args, "width", parent->width);
    jsetnum(args, "height", parent->height);
    jsetbool(args, "popups", 0);
    if (parent->profile) jsetstr(args, "profile", parent->profile);
    PopupCtx *ctx = g_new0(PopupCtx, 1);
    ctx->parent = TabRef(parent);
    ctx->key = g_strdup(uuid);
    Open(uuid, args, "", 15, Reply_New(PopupDone, ctx));
    jfree(args);
    g_free(uuid);
}

// ---- open ----

typedef struct {
    Tab *tab;
    Reply *reply;
    char *url;
    double timeout;
    int open;
    WebKitUserContentFilterStore *store;
} OpenCtx;

static void OpenDone(void *ud, JVal *result) {
    OpenCtx *ctx = ud;
    Tab *tab = ctx->tab;
    Reply *reply = ctx->reply;
    if (!jget(result, "error") && strcmp(ctx->url, "about:blank") &&
        g_strcmp0(jgets(result, "url"), "about:blank") == 0) {
        jfree(result);
        result = Problem("navigation_failed", "WebKit refused the initial URL");
    }
    int failed = jget(result, "error") != NULL;
    // After a deadline the nav slot still holds this reply; TabDispose releases it.
    if (failed && tab && !tab->dead) TabDispose(tab);
    Reply_Send(reply, result);
    if (ctx->store) g_object_unref(ctx->store);
    g_free(ctx->url);
    g_free(ctx);
}

static void OpenStart(OpenCtx *ctx) {
    Tab *tab = ctx->tab;
    if (!tab || tab->dead) {
        Reply_Send(ctx->reply, Failure("Cannot open tab"));
        if (ctx->store) g_object_unref(ctx->store);
        g_free(ctx->url);
        g_free(ctx);
        return;
    }
    Present(tab, ctx->open ? 2 : 0);
    tab->shown = ctx->open;
    Reply *timed = Reply_New(OpenDone, ctx);
    Reply_Deadline(timed, ctx->timeout);
    tab->nav_pending = 1;
    tab->nav_reply = timed;
    webkit_web_view_load_uri(tab->web, ctx->url);
}

static void OpenFilterDone(GObject *source, GAsyncResult *res, gpointer data) {
    OpenCtx *ctx = data;
    GError *error = NULL;
    WebKitUserContentFilter *filter =
        webkit_user_content_filter_store_save_finish(WEBKIT_USER_CONTENT_FILTER_STORE(source), res, &error);
    if (!filter) {
        const char *message = error ? error->message : "Cannot compile content filter";
        Tab *tab = ctx->tab;
        Reply *reply = ctx->reply;
        if (tab && !tab->dead) TabDispose(tab);
        Reply_Send(reply, Failure(message));
        if (error) g_error_free(error);
        if (ctx->store) g_object_unref(ctx->store);
        g_free(ctx->url);
        g_free(ctx);
        return;
    }
    webkit_user_content_manager_add_filter(ctx->tab->ucm, filter);
    webkit_user_content_filter_unref(filter);
    OpenStart(ctx);
}

static void Open(const char *key, JVal *args, const char *hook, double timeout, Reply *reply) {
    if (!gtk_ready) {
        int argc = 0;
        char **argv = NULL;
        if (!gtk_init_check(&argc, &argv)) {
            Reply_Send(reply, Failure("Cannot open display"));
            return;
        }
        gtk_ready = 1;
    }
    if (FindTab(key) || TabCount() >= TAB_LIMIT) {
        Reply_Send(reply, Failure("Duplicate tab or tab limit reached"));
        return;
    }
    const char *url = jgets(args, "url");
    const char *root = jgets(args, "root");
    const char *profile = jgets(args, "profile");
    const char *uploadRoot = jgets(args, "uploadRoot");
    const char *downloadDir = jgets(args, "downloadDirectory");
    if (!url || !Permitted(url, NULL, root != NULL)) {
        Reply_Send(reply, Failure("Expected HTTP(S), about:blank or kit://app/ with root"));
        return;
    }
    if (jgetb(args, "lockOrigin", 0) && strcmp(url, "about:blank") == 0) {
        Reply_Send(reply, Failure("An origin lock requires a concrete origin"));
        return;
    }
    if (root && (!g_path_is_absolute(root) || profile)) {
        Reply_Send(reply, Failure("Local tabs need an absolute root and ephemeral profile"));
        return;
    }
    if (profile && !g_uuid_string_is_valid(profile)) {
        Reply_Send(reply, Failure("Expected UUID profile"));
        return;
    }
    for (int i = 0; i < 2; i++) {
        const char *path = i ? downloadDir : uploadRoot;
        if (path && (!g_path_is_absolute(path) || !g_file_test(path, G_FILE_TEST_IS_DIR))) {
            Reply_Send(reply, Failure("Expected an absolute directory"));
            return;
        }
    }
    if (jgetb(args, "open", 0) && jgetb(args, "offscreen", 0)) {
        Reply_Send(reply, Failure("Choose open or offscreen"));
        return;
    }
    int local = root != NULL;
    int locked = jgetb(args, "lockOrigin", 0);
    if (uploadRoot && !(locked || local)) {
        Reply_Send(reply, Problem("policy", "Uploads require an origin lock or local root"));
        return;
    }
    Tab *tab = g_new0(Tab, 1);
    tab->key = g_strdup(key);
    tab->asset_root = -1;
    tab->local = local;
    tab->persistent = profile != NULL;
    tab->popups = jgetb(args, "popups", 0);
    tab->upload_root = uploadRoot ? g_strdup(uploadRoot) : NULL;
    tab->download_dir = downloadDir ? g_strdup(downloadDir) : NULL;
    tab->profile = profile ? g_strdup(profile) : NULL;
    tab->origin = locked ? g_strdup(url) : NULL;
    tab->width = (int)jgetn(args, "width", 1024);
    tab->height = (int)jgetn(args, "height", 768);
    tab->console = g_ptr_array_new_with_free_func((GDestroyNotify)jfree);
    tab->messages = g_ptr_array_new_with_free_func((GDestroyNotify)jfree);
    tab->network = g_ptr_array_new_with_free_func((GDestroyNotify)jfree);
    tab->events = g_ptr_array_new_with_free_func((GDestroyNotify)jfree);
    tab->uploads = g_ptr_array_new_with_free_func(g_free);
    tab->downloads = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    tab->offscreen = jgetb(args, "offscreen", 0);
    tab->refs = 1;
    if (root) {
        tab->asset_root = open(root, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (tab->asset_root < 0) {
            TabDispose(tab);
            Reply_Send(reply, Failure("Cannot open asset directory"));
            return;
        }
    }
    if (!tabs) tabs = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    g_hash_table_insert(tabs, g_strdup(key), tab);
    if (g_strcmp0(jgets(args, "backend"), "auto") == 0) {
        GUri *u = g_uri_parse(url, G_URI_FLAGS_NONE, NULL);
        const char *host = u ? g_uri_get_host(u) : NULL;
        char *port = u && g_uri_get_port(u) >= 0 ? g_strdup_printf(":%d", g_uri_get_port(u)) : g_strdup("");
        char *origin = host && host[0] ? g_strdup_printf("%s://%s%s", g_uri_get_scheme(u), host, port) : g_strdup("about:blank");
        JVal *data = jobj();
        jsetstr(data, "reason", "unsupported_feature");
        jsetstr(data, "detail", "The Scene engine is macOS only");
        jsetstr(data, "origin", origin);
        TabEvent(tab, "backend.fallback", data);
        jsetnum(tab->events->pdata[tab->events->len - 1], "v", 3);
        g_free(origin);
        g_free(port);
        if (u) g_uri_unref(u);
    }

    WebKitWebsiteDataManager *manager;
    if (profile) {
        char *data = g_build_filename(g_get_user_data_dir(), "dormer", "profiles", profile, "data", NULL);
        char *cache = g_build_filename(g_get_user_data_dir(), "dormer", "profiles", profile, "cache", NULL);
        g_mkdir_with_parents(data, 0700);
        g_mkdir_with_parents(cache, 0700);
        manager = webkit_website_data_manager_new("base-data-directory", data, "base-cache-directory", cache, NULL);
        WebKitCookieManager *cookies = webkit_website_data_manager_get_cookie_manager(manager);
        char *storage = g_build_filename(data, "cookies.sqlite", NULL);
        webkit_cookie_manager_set_persistent_storage(cookies, storage, WEBKIT_COOKIE_PERSISTENT_STORAGE_SQLITE);
        g_free(storage);
        g_free(data);
        g_free(cache);
    } else {
        manager = webkit_website_data_manager_new_ephemeral();
    }
    tab->context = webkit_web_context_new_with_website_data_manager(manager);
    g_object_unref(manager);
    webkit_web_context_set_sandbox_enabled(tab->context, TRUE);
    if (!webkit_web_context_get_sandbox_enabled(tab->context)) {
        TabDispose(tab);
        Reply_Send(reply, Failure("WebKit process sandbox unavailable"));
        return;
    }
    g_signal_connect(tab->context, "download-started", G_CALLBACK(OnDownloadStarted), tab);
    if (local) webkit_web_context_register_uri_scheme(tab->context, "kit", KitRequest, tab, NULL);

    WebKitUserContentManager *ucm = webkit_user_content_manager_new();
    tab->ucm = ucm;
    g_signal_connect(ucm, "script-message-received::diagnostics", G_CALLBACK(OnDiagnostics), tab);
    webkit_user_content_manager_register_script_message_handler(ucm, "diagnostics");
    if (local) {
        g_signal_connect(ucm, "script-message-received::native", G_CALLBACK(OnNativeMessage), tab);
        webkit_user_content_manager_register_script_message_handler(ucm, "native");
    }
    if (hook && hook[0]) {
        WebKitUserScript *script = webkit_user_script_new(hook, WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
            WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, NULL, NULL);
        webkit_user_content_manager_add_script(ucm, script);
        webkit_user_script_unref(script);
    }
    // Materialize the isolated automation world so its globals survive between calls.
    {
        WebKitUserScript *seed = webkit_user_script_new_for_world("0;", WEBKIT_USER_CONTENT_INJECT_TOP_FRAME,
            WEBKIT_USER_SCRIPT_INJECT_AT_DOCUMENT_START, "dormer-automation", NULL, NULL);
        webkit_user_content_manager_add_script(ucm, seed);
        webkit_user_script_unref(seed);
    }

    WebKitSettings *settings = webkit_settings_new();
    webkit_settings_set_javascript_can_open_windows_automatically(settings, FALSE);
    if (jgetb(args, "safari", 0))
        webkit_settings_set_user_agent(settings,
            "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/605.1.15 (KHTML, like Gecko) Version/18.0 Safari/605.1.15");
    WebKitWebView *web = g_object_new(WEBKIT_TYPE_WEB_VIEW, "web-context", tab->context,
        "user-content-manager", ucm, "settings", settings, NULL);
    g_object_unref(settings);
    tab->web = web;
    g_signal_connect(web, "decide-policy", G_CALLBACK(OnDecidePolicy), tab);
    g_signal_connect(web, "notify::uri", G_CALLBACK(OnUriChanged), tab);
    g_signal_connect(web, "load-changed", G_CALLBACK(OnLoadChanged), tab);
    g_signal_connect(web, "load-failed", G_CALLBACK(OnLoadFailed), tab);
    g_signal_connect(web, "web-process-terminated", G_CALLBACK(OnProcessTerminated), tab);
    g_signal_connect(web, "run-file-chooser", G_CALLBACK(OnFileChooser), tab);
    g_signal_connect(web, "create", G_CALLBACK(OnCreate), tab);
    gtk_widget_set_size_request(GTK_WIDGET(web), tab->width, tab->height);

    int open = jgetb(args, "open", 0);
    tab->shown = open;
    BuildWindow(tab, open);

    OpenCtx *ctx = g_new0(OpenCtx, 1);
    ctx->tab = tab;
    ctx->reply = reply;
    ctx->url = g_strdup(url);
    ctx->timeout = timeout;
    ctx->open = open;
    if (jgetb(args, "blockAssets", 0)) {
        static const char *rules =
            "[{\"trigger\":{\"url-filter\":\".*\",\"resource-type\":[\"media\",\"font\",\"image\"]},\"action\":{\"type\":\"block\"}},"
            "{\"trigger\":{\"url-filter\":\"doubleclick\"},\"action\":{\"type\":\"block\"}},"
            "{\"trigger\":{\"url-filter\":\"google-analytics\"},\"action\":{\"type\":\"block\"}},"
            "{\"trigger\":{\"url-filter\":\"/ads/\"},\"action\":{\"type\":\"block\"}},"
            "{\"trigger\":{\"url-filter\":\"/tracker/\"},\"action\":{\"type\":\"block\"}}]";
        char *uuid = g_uuid_string_random();
        char *dir = g_build_filename(g_get_tmp_dir(), "dormer-filters", uuid, NULL);
        g_free(uuid);
        g_mkdir_with_parents(dir, 0700);
        WebKitUserContentFilterStore *store = webkit_user_content_filter_store_new(dir);
        g_free(dir);
        ctx->store = g_object_ref(store);
        GBytes *source = g_bytes_new(rules, strlen(rules));
        webkit_user_content_filter_store_save(store, "dormer.assets.v2", source, NULL, OpenFilterDone, ctx);
        g_bytes_unref(source);
        g_object_unref(store);
        return;
    }
    OpenStart(ctx);
}

// ---- navigation ----

typedef struct {
    Tab *tab;
    Reply *timed, *outer;
} NavCtx;

static void NavDone(void *ud, JVal *result) {
    NavCtx *ctx = ud;
    Tab *tab = ctx->tab;
    g_clear_pointer(&tab->history_uri, g_free);
    // Only the deadline leaves this reply in the slot: release it and stop the load, as macOS does.
    if (!tab->dead && tab->nav_reply == ctx->timed) {
        tab->nav_pending = 0;
        tab->nav_reply = NULL;
        webkit_web_view_stop_loading(tab->web);
        Reply_Fail(ctx->timed, "timeout", "Operation timed out");
    }
    Reply_Send(ctx->outer, result);
    g_free(ctx);
}

static void Navigate(Tab *tab, const char *name, const char *url, double timeout, Reply *reply) {
    if (strcmp(name, "preview_back") == 0) {
        if (!webkit_web_view_can_go_back(tab->web)) { Reply_Send(reply, Failure("Cannot start navigation")); return; }
    } else if (strcmp(name, "preview_forward") == 0) {
        if (!webkit_web_view_can_go_forward(tab->web)) { Reply_Send(reply, Failure("Cannot start navigation")); return; }
    } else if (strcmp(name, "preview_navigate") == 0) {
        if (!url || !Permitted(url, tab->origin, tab->local)) {
            Reply_Send(reply, Problem("policy", "Navigation denied"));
            return;
        }
    }
    if (tab->nav_pending && tab->nav_reply) {
        Reply *old = tab->nav_reply;
        tab->nav_pending = 0;
        tab->nav_reply = NULL;
        Reply_Send(old, Problem("operation_failed", "Navigation superseded"));
    }
    WebKitBackForwardList *list = webkit_web_view_get_back_forward_list(tab->web);
    WebKitBackForwardListItem *item = NULL;
    if (strcmp(name, "preview_back") == 0) item = webkit_back_forward_list_get_back_item(list);
    if (strcmp(name, "preview_forward") == 0) item = webkit_back_forward_list_get_forward_item(list);
    if (item) tab->history_uri = g_strdup(webkit_back_forward_list_item_get_uri(item));
    else if (url && strcmp(name, "preview_navigate") == 0) {
        const char *current = webkit_web_view_get_uri(tab->web);
        if (current && strcspn(current, "#") == strcspn(url, "#") &&
            !strncmp(current, url, strcspn(url, "#")) && strcmp(current, url))
            tab->history_uri = g_strdup(url);
    }
    // The tab finishes the slot reply on every path, so ctx needs no tab reference.
    NavCtx *ctx = g_new0(NavCtx, 1);
    ctx->tab = tab;
    ctx->outer = reply;
    ctx->timed = Reply_New(NavDone, ctx);
    Reply_Deadline(ctx->timed, timeout);
    tab->nav_pending = 1;
    tab->nav_reply = ctx->timed;
    if (strcmp(name, "preview_back") == 0) webkit_web_view_go_back(tab->web);
    else if (strcmp(name, "preview_forward") == 0) webkit_web_view_go_forward(tab->web);
    else if (strcmp(name, "preview_reload") == 0) webkit_web_view_reload(tab->web);
    else webkit_web_view_load_uri(tab->web, url);
}

// ---- WebCall ----

void WebCall(const char *name, JVal *args, const char *script, Reply *done) {
    const char *key = jgets(args, "tabId");
    if (!key) key = "default";
    if (!key[0] || strlen(key) > 128) { Reply_Send(done, Failure("Invalid tab ID")); return; }
    double timeout = jgetn(args, "timeoutMs", 15000) / 1000.0;
    if (strcmp(name, "preview_open") == 0) {
        Open(key, args, script, timeout, done);
        return;
    }
    Tab *tab = FindTab(key);
    if (!tab) { Reply_Send(done, Problem("unknown_tab", "Unknown tab")); return; }
    if (strcmp(name, "preview_status") == 0) { Reply_Send(done, TabStatus(tab)); return; }
    if (strcmp(name, "preview_close") == 0) {
        TabDispose(tab);
        JVal *result = jobj();
        jsetstr(result, "closed", key);
        Reply_Send(done, result);
        return;
    }
    if (strcmp(name, "preview_handoff") == 0) {
        Reply_Send(done, Handoff(tab, jgetb(args, "show", 0)));
        return;
    }
    if (strcmp(name, "preview_events") == 0) {
        JVal *result = jobj();
        jset(result, "events", ArrayToJson(tab->events));
        g_ptr_array_set_size(tab->events, 0);
        Reply_Send(done, result);
        return;
    }
    if (strcmp(name, "preview_navigate") == 0 || strcmp(name, "preview_back") == 0 ||
        strcmp(name, "preview_forward") == 0 || strcmp(name, "preview_reload") == 0) {
        Navigate(tab, name, jgets(args, "url"), timeout, done);
        return;
    }
    if (strcmp(name, "preview_resize") == 0) {
        int width = (int)jgetn(args, "width", 0), height = (int)jgetn(args, "height", 0);
        tab->width = width;
        tab->height = height;
        if (tab->window) {
            gtk_widget_set_size_request(GTK_WIDGET(tab->web), width, height);
            if (tab->shown) gtk_window_resize(GTK_WINDOW(tab->window), width, height);
            else gtk_widget_set_size_request(tab->window, width, height);
            // Give the toolkit one turn to apply the new allocation before capturing.
            for (int i = 0; i < 120; i++) {
                while (g_main_context_pending(NULL)) g_main_context_iteration(NULL, FALSE);
                if (gtk_widget_get_allocated_width(GTK_WIDGET(tab->web)) == width &&
                    gtk_widget_get_allocated_height(GTK_WIDGET(tab->web)) == height) break;
                g_usleep(3000);
            }
        }
        Reply_Send(done, TabStatus(tab));
        return;
    }
    if (strcmp(name, "preview_act") == 0) {
        Reply_Deadline(done, timeout);
        Input(tab, args, script, done);
        return;
    }
    Reply_Deadline(done, timeout);
    if (strcmp(name, "preview_evaluate") == 0) {
        const char *expression = jgets(args, "expression");
        char *body = g_strdup_printf("return await (\n%s\n);", expression ? expression : "undefined");
        PageScript(tab, body, NULL, 0, done);
        g_free(body);
        return;
    }
    if (strcmp(name, "preview_cookies") == 0 || strcmp(name, "preview_set_cookies") == 0) {
        Cookies(tab, jget(args, "cookies"), done);
        return;
    }
    if (strcmp(name, "preview_send") == 0 || strcmp(name, "preview_receive") == 0) {
        if (!tab->local || !LocalURL(webkit_web_view_get_uri(tab->web))) {
            Reply_Send(done, Failure("IPC requires a local page"));
            return;
        }
        if (strcmp(name, "preview_send") == 0) { PageScript(tab, script, args, 0, done); return; }
        JVal *result = jobj();
        jset(result, "messages", ArrayToJson(tab->messages));
        g_ptr_array_set_size(tab->messages, 0);
        Reply_Send(done, result);
        return;
    }
    if (strcmp(name, "preview_capture") == 0) {
        Capture(tab, jgets(args, "output"), NULL, done, done);
        return;
    }
    if (strcmp(name, "preview_wait_for") == 0) {
        double expiry = g_get_monotonic_time() / 1e6 + jgetn(args, "timeoutMs", 15000) / 1000.0;
        WaitFor(tab, args, script, expiry, done);
        return;
    }
    if (strcmp(name, "preview_trace") == 0 || strcmp(name, "preview_snapshot") == 0) {
        Perceive(tab, name, args, script, done);
        return;
    }
    Reply_Send(done, Failure("Unsupported operation"));
}
