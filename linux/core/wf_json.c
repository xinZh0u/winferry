/*
 * Small strict RFC 8259 JSON reader plus lightweight typed accessors/quoting helpers.
 * The parser is recursive-descent over an in-memory buffer; depth is bounded by the
 * document structure and the intentional input sizes (QGA replies and app lists).
 */
#include "wf_json.h"
#include <gio/gio.h>
#include <errno.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    const char *s;
    gssize len;
    gssize pos;
    GError **error;
} Parser;

static void set_error(Parser *p, const char *msg) {
    if (p->error && !*p->error)
        g_set_error(p->error, G_IO_ERROR, G_IO_ERROR_INVALID_DATA, "%s at offset %" G_GSSIZE_FORMAT, msg, p->pos);
}

static void skip_ws(Parser *p) {
    while (p->pos < p->len) {
        char c = p->s[p->pos];
        if (c == ' ' || c == '\n' || c == '\r' || c == '\t') p->pos++;
        else break;
    }
}

static WfJson *parse_value(Parser *p);

static int hex4(Parser *p) {
    if (p->pos + 4 > p->len) return -1;
    int v = 0;
    for (int i = 0; i < 4; i++) {
        char c = p->s[p->pos++];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= c - '0';
        else if (c >= 'a' && c <= 'f') v |= c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') v |= c - 'A' + 10;
        else return -1;
    }
    return v;
}

static char *parse_string_raw(Parser *p) {
    if (p->pos >= p->len || p->s[p->pos] != '"') { set_error(p, "expected string"); return NULL; }
    p->pos++;
    GString *sb = g_string_new(NULL);
    while (p->pos < p->len) {
        unsigned char c = (unsigned char)p->s[p->pos++];
        if (c == '"') return g_string_free(sb, FALSE);
        if (c != '\\') { g_string_append_c(sb, (char)c); continue; }
        if (p->pos >= p->len) break;
        char e = p->s[p->pos++];
        switch (e) {
        case '"': g_string_append_c(sb, '"'); break;
        case '\\': g_string_append_c(sb, '\\'); break;
        case '/': g_string_append_c(sb, '/'); break;
        case 'b': g_string_append_c(sb, '\b'); break;
        case 'f': g_string_append_c(sb, '\f'); break;
        case 'n': g_string_append_c(sb, '\n'); break;
        case 'r': g_string_append_c(sb, '\r'); break;
        case 't': g_string_append_c(sb, '\t'); break;
        case 'u': {
            int cp = hex4(p);
            if (cp < 0) { set_error(p, "bad unicode escape"); g_string_free(sb, TRUE); return NULL; }
            if (cp >= 0xD800 && cp <= 0xDBFF && p->pos + 6 <= p->len &&
                p->s[p->pos] == '\\' && p->s[p->pos + 1] == 'u') {
                p->pos += 2;
                int lo = hex4(p);
                if (lo >= 0xDC00 && lo <= 0xDFFF)
                    cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                else
                    p->pos -= 6;
            }
            char buf[8];
            int n = g_unichar_to_utf8((gunichar)cp, buf);
            g_string_append_len(sb, buf, n);
            break;
        }
        default: set_error(p, "bad escape"); g_string_free(sb, TRUE); return NULL;
        }
    }
    set_error(p, "unterminated string");
    g_string_free(sb, TRUE);
    return NULL;
}

static WfJson *new_node(WfJsonType t) {
    WfJson *n = g_new0(WfJson, 1);
    n->type = t;
    return n;
}

static WfJson *parse_array(Parser *p) {
    p->pos++; /* [ */
    WfJson *n = new_node(WF_JSON_ARRAY);
    n->u.arr = g_ptr_array_new_with_free_func((GDestroyNotify)wf_json_free);
    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == ']') { p->pos++; return n; }
    for (;;) {
        skip_ws(p);
        WfJson *v = parse_value(p);
        if (!v) { wf_json_free(n); return NULL; }
        g_ptr_array_add(n->u.arr, v);
        skip_ws(p);
        if (p->pos >= p->len) { set_error(p, "unterminated array"); wf_json_free(n); return NULL; }
        char c = p->s[p->pos++];
        if (c == ']') return n;
        if (c != ',') { set_error(p, "expected , or ]"); wf_json_free(n); return NULL; }
    }
}

static WfJson *parse_object(Parser *p) {
    p->pos++; /* { */
    WfJson *n = new_node(WF_JSON_OBJECT);
    n->u.obj = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, (GDestroyNotify)wf_json_free);
    skip_ws(p);
    if (p->pos < p->len && p->s[p->pos] == '}') { p->pos++; return n; }
    for (;;) {
        skip_ws(p);
        char *key = parse_string_raw(p);
        if (!key) { wf_json_free(n); return NULL; }
        skip_ws(p);
        if (p->pos >= p->len || p->s[p->pos] != ':') {
            set_error(p, "expected :"); g_free(key); wf_json_free(n); return NULL;
        }
        p->pos++;
        WfJson *v = parse_value(p);
        if (!v) { g_free(key); wf_json_free(n); return NULL; }
        g_hash_table_replace(n->u.obj, key, v);
        skip_ws(p);
        if (p->pos >= p->len) { set_error(p, "unterminated object"); wf_json_free(n); return NULL; }
        char c = p->s[p->pos++];
        if (c == '}') return n;
        if (c != ',') { set_error(p, "expected , or }"); wf_json_free(n); return NULL; }
    }
}

static WfJson *parse_value(Parser *p) {
    skip_ws(p);
    if (p->pos >= p->len) { set_error(p, "unexpected end"); return NULL; }
    char c = p->s[p->pos];
    if (c == '{') return parse_object(p);
    if (c == '[') return parse_array(p);
    if (c == '"') {
        char *s = parse_string_raw(p);
        if (!s) return NULL;
        WfJson *n = new_node(WF_JSON_STRING);
        n->u.str = s;
        return n;
    }
    if (p->len - p->pos >= 4 && !strncmp(p->s + p->pos, "true", 4)) {
        p->pos += 4; WfJson *n = new_node(WF_JSON_BOOL); n->u.b = TRUE; return n;
    }
    if (p->len - p->pos >= 5 && !strncmp(p->s + p->pos, "false", 5)) {
        p->pos += 5; WfJson *n = new_node(WF_JSON_BOOL); n->u.b = FALSE; return n;
    }
    if (p->len - p->pos >= 4 && !strncmp(p->s + p->pos, "null", 4)) {
        p->pos += 4; return new_node(WF_JSON_NULL);
    }
    if (c == '-' || (c >= '0' && c <= '9')) {
        char *end = NULL;
        errno = 0;
        double v = g_ascii_strtod(p->s + p->pos, &end);
        if (end == p->s + p->pos || errno) { set_error(p, "bad number"); return NULL; }
        p->pos = end - p->s;
        WfJson *n = new_node(WF_JSON_NUMBER);
        n->u.num = v;
        return n;
    }
    set_error(p, "unexpected token");
    return NULL;
}

WfJson *wf_json_parse(const char *text, gssize len, GError **error) {
    Parser p = { text, len < 0 ? (gssize)strlen(text) : len, 0, error };
    WfJson *n = parse_value(&p);
    if (!n) return NULL;
    skip_ws(&p);
    if (p.pos != p.len) {
        set_error(&p, "trailing data");
        wf_json_free(n);
        return NULL;
    }
    return n;
}

void wf_json_free(WfJson *node) {
    if (!node) return;
    switch (node->type) {
    case WF_JSON_STRING: g_free(node->u.str); break;
    case WF_JSON_ARRAY: if (node->u.arr) g_ptr_array_free(node->u.arr, TRUE); break;
    case WF_JSON_OBJECT: if (node->u.obj) g_hash_table_destroy(node->u.obj); break;
    default: break;
    }
    g_free(node);
}

WfJson *wf_json_obj_get(WfJson *obj, const char *key) {
    if (!obj || obj->type != WF_JSON_OBJECT || !obj->u.obj) return NULL;
    return g_hash_table_lookup(obj->u.obj, key);
}

guint wf_json_array_len(WfJson *arr) {
    return (arr && arr->type == WF_JSON_ARRAY && arr->u.arr) ? arr->u.arr->len : 0;
}

WfJson *wf_json_array_get(WfJson *arr, guint index) {
    if (!arr || arr->type != WF_JSON_ARRAY || !arr->u.arr || index >= arr->u.arr->len) return NULL;
    return g_ptr_array_index(arr->u.arr, index);
}

const char *wf_json_string(WfJson *node) {
    return (node && node->type == WF_JSON_STRING) ? node->u.str : NULL;
}

gint64 wf_json_int(WfJson *node, gint64 fallback) {
    if (!node) return fallback;
    if (node->type == WF_JSON_NUMBER) return (gint64)node->u.num;
    if (node->type == WF_JSON_BOOL) return node->u.b ? 1 : 0;
    return fallback;
}

gboolean wf_json_bool(WfJson *node, gboolean fallback) {
    if (!node) return fallback;
    if (node->type == WF_JSON_BOOL) return node->u.b;
    if (node->type == WF_JSON_NUMBER) return node->u.num != 0;
    return fallback;
}

const char *wf_json_get_string(WfJson *obj, const char *key, const char *fallback) {
    const char *s = wf_json_string(wf_json_obj_get(obj, key));
    return s ? s : fallback;
}

gint64 wf_json_get_int(WfJson *obj, const char *key, gint64 fallback) {
    return wf_json_int(wf_json_obj_get(obj, key), fallback);
}

gboolean wf_json_get_bool(WfJson *obj, const char *key, gboolean fallback) {
    return wf_json_bool(wf_json_obj_get(obj, key), fallback);
}

char *wf_json_quote(const char *s) {
    GString *sb = g_string_new("\"");
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            switch (*p) {
            case '"': g_string_append(sb, "\\\""); break;
            case '\\': g_string_append(sb, "\\\\"); break;
            case '\b': g_string_append(sb, "\\b"); break;
            case '\f': g_string_append(sb, "\\f"); break;
            case '\n': g_string_append(sb, "\\n"); break;
            case '\r': g_string_append(sb, "\\r"); break;
            case '\t': g_string_append(sb, "\\t"); break;
            default:
                if (*p < 0x20) g_string_append_printf(sb, "\\u%04x", *p);
                else g_string_append_c(sb, (char)*p);
            }
        }
    }
    g_string_append_c(sb, '"');
    return g_string_free(sb, FALSE);
}
