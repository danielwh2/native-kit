#pragma once

// Linux backend for Dormer: WebKitGTK browser, GTK windows,
// libavformat/libavcodec media and cairo PNG encoding behind the same
// dormer_host_* C boundary the Blood core already calls.

#include <gtk/gtk.h>
#include <stddef.h>
#include <stdint.h>

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } JKind;
typedef struct JVal JVal;
typedef struct { char *key; JVal *val; } JField;

struct JVal {
    JKind kind;
    double num;
    int boolean;
    char *str;
    JVal **items;
    int count, cap;
    JField *fields;
    int nfields, fcap;
};

JVal *jnull(void);
JVal *jbool(int value);
JVal *jnum(double value);
JVal *jstr(const char *value);
JVal *jstrn(const char *value, size_t length);
JVal *jarr(void);
JVal *jobj(void);
void jpush(JVal *arr, JVal *value);
void jset(JVal *obj, const char *key, JVal *value);
void jsetstr(JVal *obj, const char *key, const char *value);
void jsetnum(JVal *obj, const char *key, double value);
void jsetbool(JVal *obj, const char *key, int value);
JVal *jget(const JVal *obj, const char *key);
const char *jgets(const JVal *obj, const char *key);
double jgetn(const JVal *obj, const char *key, double fallback);
int jgetb(const JVal *obj, const char *key, int fallback);
JVal *jclone(const JVal *value);
// Move every field of src into dst and free src.
void jmerge(JVal *dst, JVal *src);
JVal *jparse(const char *text, size_t length);
char *jencode(const JVal *value, size_t *out_length);
void jfree(JVal *value);

JVal *Problem(const char *code, const char *reason);
JVal *Failure(const char *reason);

typedef struct Reply Reply;
typedef void (*ReplyFn)(void *ud, JVal *result);
struct Reply { ReplyFn fn; void *ud; int closed, refs; guint timer; const char *tcode, *treason; };

// The producer calls Reply_Send or Reply_Fail exactly once, even after a deadline
// fired: that final call releases the reply, so its holder may read closed until then.
Reply *Reply_New(ReplyFn fn, void *ud);
// Send once. The reply owns the result afterwards and drops it if already completed.
void Reply_Send(Reply *reply, JVal *result);
// Fail the reply with Problem(code, reason) unless it already completed.
void Reply_Fail(Reply *reply, const char *code, const char *reason);
// Deliver a timeout Problem after seconds, rounded up to whole milliseconds, unless the reply completed.
void Reply_Deadline(Reply *reply, double seconds);
void Reply_DeadlineMsg(Reply *reply, double seconds, const char *code, const char *reason);
uint64_t StoreBytes(const void *bytes, size_t length);

JVal *Call(const char *domain, const char *name, JVal *args, const char *script);
void Invoke(const char *domain, const char *name, JVal *args, const char *script, Reply *done);
void Pump(void);
int Streaming(void);
void DMREnqueue(const char *domain, const char *name, JVal *args, const char *script);

void WebCall(const char *name, JVal *args, const char *script, Reply *done);
GtkWidget *TabView(const char *key);
JVal *MediaCall(const char *name, JVal *args);
JVal *WriteNew(const char *path, const void *data, size_t length);
JVal *DeliverPNG(GByteArray *bytes, int width, int height, const char *path, const char *caption);
JVal *SnapshotDeliver(cairo_surface_t *surface, const char *path, const char *caption, JVal *marks, double scale);
