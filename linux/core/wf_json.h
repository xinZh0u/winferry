/*
 * Minimal JSON DOM parser/writer helpers for QGA and app-list traffic.
 *
 * Kept small on purpose: the Linux UI only needs objects/arrays/strings/numbers/bools.
 * The parser is strict enough for diagnostic errors (offset in GError) but deliberately
 * does not implement JSON Pointer or schema validation. Nodes own their children/strings;
 * free the root with wf_json_free() and never keep pointers into a freed tree.
 */
#ifndef WF_JSON_H
#define WF_JSON_H

#include <glib.h>

typedef enum {
    WF_JSON_NULL,
    WF_JSON_BOOL,
    WF_JSON_NUMBER,
    WF_JSON_STRING,
    WF_JSON_ARRAY,
    WF_JSON_OBJECT
} WfJsonType;

typedef struct WfJson WfJson;

struct WfJson {
    WfJsonType type;
    union {
        gboolean b;
        double num;
        char *str;
        GPtrArray *arr;
        GHashTable *obj;
    } u;
};

WfJson *wf_json_parse(const char *text, gssize len, GError **error);
void wf_json_free(WfJson *node);

WfJson *wf_json_obj_get(WfJson *obj, const char *key);
guint wf_json_array_len(WfJson *arr);
WfJson *wf_json_array_get(WfJson *arr, guint index);
const char *wf_json_string(WfJson *node);
gint64 wf_json_int(WfJson *node, gint64 fallback);
gboolean wf_json_bool(WfJson *node, gboolean fallback);

/* Convenience extractors for an object node. */
const char *wf_json_get_string(WfJson *obj, const char *key, const char *fallback);
gint64 wf_json_get_int(WfJson *obj, const char *key, gint64 fallback);
gboolean wf_json_get_bool(WfJson *obj, const char *key, gboolean fallback);

/* Returns a newly allocated JSON string literal, e.g. "a\"b". */
char *wf_json_quote(const char *s);

#endif
