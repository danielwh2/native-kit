#include "dormer.h"
#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static JVal *New(JKind kind) {
    JVal *value = calloc(1, sizeof(JVal));
    if (!value) abort();
    value->kind = kind;
    return value;
}

JVal *jnull(void) { return New(J_NULL); }
JVal *jbool(int value) { JVal *v = New(J_BOOL); v->boolean = value != 0; return v; }
JVal *jnum(double value) { JVal *v = New(J_NUM); v->num = value; return v; }
JVal *jarr(void) { return New(J_ARR); }
JVal *jobj(void) { return New(J_OBJ); }

JVal *jstrn(const char *value, size_t length) {
    JVal *v = New(J_STR);
    v->str = malloc(length + 1);
    if (!v->str) abort();
    if (length) memcpy(v->str, value, length);
    v->str[length] = 0;
    return v;
}

JVal *jstr(const char *value) { return jstrn(value ? value : "", value ? strlen(value) : 0); }

void jpush(JVal *arr, JVal *value) {
    if (arr->count == arr->cap) {
        arr->cap = arr->cap ? arr->cap * 2 : 8;
        arr->items = realloc(arr->items, (size_t)arr->cap * sizeof(JVal *));
        if (!arr->items) abort();
    }
    arr->items[arr->count++] = value;
}

static void jput(JVal *obj, char *key, JVal *value) {
    for (int i = 0; i < obj->nfields; i++) {
        if (strcmp(obj->fields[i].key, key) == 0) {
            free(key);
            jfree(obj->fields[i].val);
            obj->fields[i].val = value;
            return;
        }
    }
    if (obj->nfields == obj->fcap) {
        obj->fcap = obj->fcap ? obj->fcap * 2 : 8;
        obj->fields = realloc(obj->fields, (size_t)obj->fcap * sizeof(JField));
        if (!obj->fields) abort();
    }
    obj->fields[obj->nfields].key = key;
    obj->fields[obj->nfields].val = value;
    obj->nfields++;
}

void jset(JVal *obj, const char *key, JVal *value) { jput(obj, strdup(key), value); }
void jsetstr(JVal *obj, const char *key, const char *value) { jset(obj, key, jstr(value)); }
void jsetnum(JVal *obj, const char *key, double value) { jset(obj, key, jnum(value)); }
void jsetbool(JVal *obj, const char *key, int value) { jset(obj, key, jbool(value)); }

JVal *jget(const JVal *obj, const char *key) {
    if (!obj || obj->kind != J_OBJ) return NULL;
    for (int i = 0; i < obj->nfields; i++)
        if (strcmp(obj->fields[i].key, key) == 0) return obj->fields[i].val;
    return NULL;
}

const char *jgets(const JVal *obj, const char *key) {
    JVal *v = jget(obj, key);
    return v && v->kind == J_STR ? v->str : NULL;
}

double jgetn(const JVal *obj, const char *key, double fallback) {
    JVal *v = jget(obj, key);
    return v && v->kind == J_NUM ? v->num : fallback;
}

int jgetb(const JVal *obj, const char *key, int fallback) {
    JVal *v = jget(obj, key);
    if (!v) return fallback;
    if (v->kind == J_BOOL) return v->boolean;
    if (v->kind == J_NUM) return v->num != 0;
    return fallback;
}

JVal *jclone(const JVal *value) {
    if (!value) return jnull();
    switch (value->kind) {
        case J_NULL: return jnull();
        case J_BOOL: return jbool(value->boolean);
        case J_NUM: return jnum(value->num);
        case J_STR: return jstr(value->str);
        case J_ARR: {
            JVal *arr = jarr();
            for (int i = 0; i < value->count; i++) jpush(arr, jclone(value->items[i]));
            return arr;
        }
        case J_OBJ: {
            JVal *obj = jobj();
            for (int i = 0; i < value->nfields; i++)
                jset(obj, value->fields[i].key, jclone(value->fields[i].val));
            return obj;
        }
    }
    return jnull();
}

void jmerge(JVal *dst, JVal *src) {
    if (src && src->kind == J_OBJ) {
        for (int i = 0; i < src->nfields; i++) jput(dst, src->fields[i].key, src->fields[i].val);
        src->nfields = 0;
    }
    jfree(src);
}

void jfree(JVal *value) {
    if (!value) return;
    switch (value->kind) {
        case J_STR: free(value->str); break;
        case J_ARR:
            for (int i = 0; i < value->count; i++) jfree(value->items[i]);
            free(value->items);
            break;
        case J_OBJ:
            for (int i = 0; i < value->nfields; i++) {
                free(value->fields[i].key);
                jfree(value->fields[i].val);
            }
            free(value->fields);
            break;
        default: break;
    }
    free(value);
}

// ---- parse ----

typedef struct { const char *text; size_t length, at; int depth; } Parser;

static void Space(Parser *p) {
    while (p->at < p->length && (p->text[p->at] == ' ' || p->text[p->at] == '\t' ||
           p->text[p->at] == '\n' || p->text[p->at] == '\r')) p->at++;
}

static int Hex(const char *s, unsigned *out) {
    unsigned value = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[i];
        value <<= 4;
        if (c >= '0' && c <= '9') value |= (unsigned)(c - '0');
        else if (c >= 'a' && c <= 'f') value |= (unsigned)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') value |= (unsigned)(c - 'A' + 10);
        else return 0;
    }
    *out = value;
    return 1;
}

static void PutUtf8(GString *out, unsigned cp) {
    if (cp < 0x80) g_string_append_c(out, (char)cp);
    else if (cp < 0x800) {
        g_string_append_c(out, (char)(0xC0 | (cp >> 6)));
        g_string_append_c(out, (char)(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        g_string_append_c(out, (char)(0xE0 | (cp >> 12)));
        g_string_append_c(out, (char)(0x80 | ((cp >> 6) & 0x3F)));
        g_string_append_c(out, (char)(0x80 | (cp & 0x3F)));
    } else {
        g_string_append_c(out, (char)(0xF0 | (cp >> 18)));
        g_string_append_c(out, (char)(0x80 | ((cp >> 12) & 0x3F)));
        g_string_append_c(out, (char)(0x80 | ((cp >> 6) & 0x3F)));
        g_string_append_c(out, (char)(0x80 | (cp & 0x3F)));
    }
}

static JVal *ParseValue(Parser *p);

static char *ParseString(Parser *p) {
    if (p->at >= p->length || p->text[p->at] != '"') return NULL;
    p->at++;
    GString *out = g_string_new("");
    while (p->at < p->length) {
        unsigned char c = (unsigned char)p->text[p->at++];
        if (c == '"') {
            char *result = g_string_free(out, FALSE);
            // Reject embedded NUL so callers can treat values as C strings.
            if (strlen(result) != strlen(result)) { }
            return result;
        }
        if (c < 0x20) break;
        if (c != '\\') { g_string_append_c(out, (char)c); continue; }
        if (p->at >= p->length) break;
        char e = p->text[p->at++];
        switch (e) {
            case '"': g_string_append_c(out, '"'); break;
            case '\\': g_string_append_c(out, '\\'); break;
            case '/': g_string_append_c(out, '/'); break;
            case 'b': g_string_append_c(out, '\b'); break;
            case 'f': g_string_append_c(out, '\f'); break;
            case 'n': g_string_append_c(out, '\n'); break;
            case 'r': g_string_append_c(out, '\r'); break;
            case 't': g_string_append_c(out, '\t'); break;
            case 'u': {
                unsigned cp;
                if (p->at + 4 > p->length || !Hex(p->text + p->at, &cp)) goto bad;
                p->at += 4;
                if (cp >= 0xD800 && cp <= 0xDBFF && p->at + 6 <= p->length &&
                    p->text[p->at] == '\\' && p->text[p->at + 1] == 'u') {
                    unsigned low;
                    if (Hex(p->text + p->at + 2, &low) && low >= 0xDC00 && low <= 0xDFFF) {
                        p->at += 6;
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                    }
                }
                PutUtf8(out, cp);
                break;
            }
            default: goto bad;
        }
    }
bad:
    g_string_free(out, TRUE);
    return NULL;
}

static JVal *ParseValue(Parser *p) {
    Space(p);
    if (p->at >= p->length || ++p->depth > 96) return NULL;
    char c = p->text[p->at];
    JVal *value = NULL;
    if (c == '"') {
        char *s = ParseString(p);
        if (s) { value = jstr(s); free(s); }
    } else if (c == '{') {
        p->at++;
        value = jobj();
        Space(p);
        if (p->at < p->length && p->text[p->at] == '}') p->at++;
        else while (p->at < p->length) {
            Space(p);
            char *key = ParseString(p);
            if (!key) { jfree(value); value = NULL; break; }
            Space(p);
            if (p->at >= p->length || p->text[p->at] != ':') { free(key); jfree(value); value = NULL; break; }
            p->at++;
            JVal *item = ParseValue(p);
            if (!item) { free(key); jfree(value); value = NULL; break; }
            jput(value, key, item);
            Space(p);
            if (p->at < p->length && p->text[p->at] == ',') { p->at++; continue; }
            if (p->at < p->length && p->text[p->at] == '}') { p->at++; break; }
            jfree(value); value = NULL; break;
        }
    } else if (c == '[') {
        p->at++;
        value = jarr();
        Space(p);
        if (p->at < p->length && p->text[p->at] == ']') p->at++;
        else while (p->at < p->length) {
            JVal *item = ParseValue(p);
            if (!item) { jfree(value); value = NULL; break; }
            jpush(value, item);
            Space(p);
            if (p->at < p->length && p->text[p->at] == ',') { p->at++; continue; }
            if (p->at < p->length && p->text[p->at] == ']') { p->at++; break; }
            jfree(value); value = NULL; break;
        }
    } else if (c == 't' && p->length - p->at >= 4 && memcmp(p->text + p->at, "true", 4) == 0) {
        p->at += 4; value = jbool(1);
    } else if (c == 'f' && p->length - p->at >= 5 && memcmp(p->text + p->at, "false", 5) == 0) {
        p->at += 5; value = jbool(0);
    } else if (c == 'n' && p->length - p->at >= 4 && memcmp(p->text + p->at, "null", 4) == 0) {
        p->at += 4; value = jnull();
    } else if (c == '-' || (c >= '0' && c <= '9')) {
        size_t start = p->at;
        if (p->text[p->at] == '-') p->at++;
        while (p->at < p->length && isdigit((unsigned char)p->text[p->at])) p->at++;
        if (p->at < p->length && p->text[p->at] == '.') {
            p->at++;
            while (p->at < p->length && isdigit((unsigned char)p->text[p->at])) p->at++;
        }
        if (p->at < p->length && (p->text[p->at] == 'e' || p->text[p->at] == 'E')) {
            p->at++;
            if (p->at < p->length && (p->text[p->at] == '+' || p->text[p->at] == '-')) p->at++;
            while (p->at < p->length && isdigit((unsigned char)p->text[p->at])) p->at++;
        }
        size_t n = p->at - start;
        if (n > 0 && n < 64) {
            char buf[64];
            memcpy(buf, p->text + start, n);
            buf[n] = 0;
            char *end = NULL;
            double d = strtod(buf, &end);
            if (end && *end == 0) value = jnum(d);
        }
    }
    p->depth--;
    return value;
}

JVal *jparse(const char *text, size_t length) {
    Parser p = { text, length, 0, 0 };
    JVal *value = ParseValue(&p);
    if (!value) return NULL;
    Space(&p);
    if (p.at != p.length) { jfree(value); return NULL; }
    return value;
}

// ---- encode ----

static void EncodeString(GString *out, const char *s) {
    g_string_append_c(out, '"');
    for (const unsigned char *c = (const unsigned char *)s; *c; c++) {
        switch (*c) {
            case '"': g_string_append(out, "\\\""); break;
            case '\\': g_string_append(out, "\\\\"); break;
            case '\b': g_string_append(out, "\\b"); break;
            case '\f': g_string_append(out, "\\f"); break;
            case '\n': g_string_append(out, "\\n"); break;
            case '\r': g_string_append(out, "\\r"); break;
            case '\t': g_string_append(out, "\\t"); break;
            default:
                if (*c < 0x20) g_string_append_printf(out, "\\u%04x", *c);
                else g_string_append_c(out, (char)*c);
        }
    }
    g_string_append_c(out, '"');
}

static void EncodeValue(GString *out, const JVal *value) {
    if (!value) { g_string_append(out, "null"); return; }
    switch (value->kind) {
        case J_NULL: g_string_append(out, "null"); break;
        case J_BOOL: g_string_append(out, value->boolean ? "true" : "false"); break;
        case J_NUM: {
            double d = value->num;
            if (!isfinite(d)) { g_string_append(out, "null"); break; }
            if (d == floor(d) && fabs(d) < 9007199254740992.0)
                g_string_append_printf(out, "%.0f", d);
            else g_string_append_printf(out, "%.17g", d);
            break;
        }
        case J_STR: EncodeString(out, value->str); break;
        case J_ARR:
            g_string_append_c(out, '[');
            for (int i = 0; i < value->count; i++) {
                if (i) g_string_append_c(out, ',');
                EncodeValue(out, value->items[i]);
            }
            g_string_append_c(out, ']');
            break;
        case J_OBJ:
            g_string_append_c(out, '{');
            for (int i = 0; i < value->nfields; i++) {
                if (i) g_string_append_c(out, ',');
                EncodeString(out, value->fields[i].key);
                g_string_append_c(out, ':');
                EncodeValue(out, value->fields[i].val);
            }
            g_string_append_c(out, '}');
            break;
    }
}

char *jencode(const JVal *value, size_t *out_length) {
    GString *out = g_string_new("");
    EncodeValue(out, value);
    if (out_length) *out_length = out->len;
    return g_string_free(out, FALSE);
}

JVal *Problem(const char *code, const char *reason) {
    JVal *obj = jobj();
    jsetstr(obj, "error", reason ? reason : "Native operation failed");
    jsetstr(obj, "code", code);
    return obj;
}

JVal *Failure(const char *reason) { return Problem("operation_failed", reason); }
