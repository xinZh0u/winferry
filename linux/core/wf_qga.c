/*
 * QEMU Guest Agent transport helpers.
 *
 * QGA is reached through the local libvirt virsh client. This file owns the request/reply
 * JSON framing, UTF-16LE base64 encoding for PowerShell -EncodedCommand, PowerShell output
 * cleanup (CLIXML stderr extraction / GB18030 fallback), and guest-file streaming used for
 * PFN tables and per-application icons.
 */
#include "wf_qga.h"
#include "wf_util.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

char *wf_utf16le_base64(const char *utf8) {
    glong n_chars = 0;
    gunichar2 *u16 = g_utf8_to_utf16(utf8, -1, NULL, &n_chars, NULL);
    if (!u16) return g_strdup("");
    GByteArray *bytes = g_byte_array_sized_new((guint)n_chars * 2);
    for (glong i = 0; i < n_chars; i++) {
        guint16 cu = (guint16)u16[i];
        guint8 lo = cu & 0xff, hi = (cu >> 8) & 0xff;
        g_byte_array_append(bytes, &lo, 1);
        g_byte_array_append(bytes, &hi, 1);
    }
    g_free(u16);
    char *b64 = g_base64_encode(bytes->data, bytes->len);
    g_byte_array_free(bytes, TRUE);
    return b64;
}

WfJson *wf_qga_call(const char *domain, const char *request_json, char **error) {
    const char *argv[] = { "virsh", "qemu-agent-command", domain, request_json, NULL };
    WfCmdResult r = wf_run_command(argv, 10000);
    if (!r.ok) {
        if (error) *error = wf_cmd_result_error_text(&r);
        wf_cmd_result_clear(&r);
        return NULL;
    }
    GError *perr = NULL;
    WfJson *root = wf_json_parse(r.out, -1, &perr);
    wf_cmd_result_clear(&r);
    if (!root || root->type != WF_JSON_OBJECT) {
        if (error) *error = g_strdup_printf("QGA reply is not a JSON object: %s",
                                            perr ? perr->message : "parse error");
        g_clear_error(&perr);
        wf_json_free(root);
        return NULL;
    }
    WfJson *errnode = wf_json_obj_get(root, "error");
    if (errnode) {
        const char *desc = wf_json_get_string(errnode, "desc", "QGA error");
        if (error) *error = g_strdup(desc);
        wf_json_free(root);
        return NULL;
    }
    WfJson *ret = wf_json_obj_get(root, "return");
    if (!ret) {
        if (error) *error = g_strdup("QGA reply has no return field");
        wf_json_free(root);
        return NULL;
    }
    /* Detach the return node from its parent so callers can own just that subtree. */
    g_hash_table_steal(root->u.obj, "return");
    wf_json_free(root);
    return ret;
}

static gint64 monotonic_ms(void) {
    return g_get_monotonic_time() / 1000;
}

/* Windows PowerShell serializes progress/error streams as CLIXML when stderr is redirected.
 * Extract human-readable <S S="Error"> records; return NULL when stderr only contains noise. */
static char *clean_ps_stderr(const char *raw) {
    if (!raw || !*raw) return NULL;
    const char *clixml = strstr(raw, "#< CLIXML");
    if (!clixml) return wf_text_to_utf8(raw, strlen(raw));
    GString *out = g_string_new(NULL);
    const char *p = clixml;
    const char *open = "<S S=\"Error\">", *close = "</S>";
    while ((p = strstr(p, open)) != NULL) {
        p += strlen(open);
        const char *q = strstr(p, close);
        if (!q) break;
        char *seg = g_strndup(p, (gsize)(q - p));
        /* CLIXML escapes CR/LF and XML entities inside string values. */
        GString *decoded = g_string_new(NULL);
        for (const char *s = seg; *s; ) {
            if (!strncmp(s, "_x000D_", 7)) { s += 7; continue; }
            if (!strncmp(s, "_x000A_", 7)) { g_string_append_c(decoded, '\n'); s += 7; continue; }
            if (!strncmp(s, "&lt;", 4)) { g_string_append_c(decoded, '<'); s += 4; continue; }
            if (!strncmp(s, "&gt;", 4)) { g_string_append_c(decoded, '>'); s += 4; continue; }
            if (!strncmp(s, "&quot;", 6)) { g_string_append_c(decoded, '"'); s += 6; continue; }
            if (!strncmp(s, "&apos;", 6)) { g_string_append_c(decoded, '\''); s += 6; continue; }
            if (!strncmp(s, "&amp;", 5)) { g_string_append_c(decoded, '&'); s += 5; continue; }
            g_string_append_c(decoded, *s++);
        }
        g_free(seg);
        char *utf = wf_text_to_utf8(decoded->str, decoded->len);
        g_string_free(decoded, TRUE);
        if (*utf) {
            if (out->len) g_string_append_c(out, '\n');
            g_string_append(out, utf);
        }
        g_free(utf);
        p = q + strlen(close);
    }
    if (out->len == 0) { g_string_free(out, TRUE); return NULL; }
    char *res = g_strdup(out->str);
    g_string_free(out, TRUE);
    g_strstrip(res);
    return res;
}

gboolean wf_qga_exec_powershell(const char *domain, const char *ps_script,
                                char **out_text, char **err_text, int timeout_ms) {
    if (out_text) *out_text = NULL;
    if (err_text) *err_text = NULL;
    char *enc = wf_utf16le_base64(ps_script);
    char *req = g_strdup_printf(
        "{\"execute\":\"guest-exec\",\"arguments\":{\"path\":\"powershell.exe\","
        "\"arg\":[\"-NoProfile\",\"-ExecutionPolicy\",\"Bypass\",\"-EncodedCommand\",\"%s\"],"
        "\"capture-output\":true}}", enc);
    g_free(enc);
    char *err = NULL;
    WfJson *ret = wf_qga_call(domain, req, &err);
    g_free(req);
    if (!ret) {
        /* Ownership of err moves to the caller; freeing it here would leave a dangling
         * pointer that corrupts the heap when the dialog/log path reads and frees it. */
        if (err_text) *err_text = err ? err : g_strdup("guest-exec failed");
        else g_free(err);
        return FALSE;
    }
    gint64 pid = wf_json_get_int(ret, "pid", -1);
    wf_json_free(ret);
    if (pid <= 0) {
        if (err_text) *err_text = g_strdup("guest-exec did not return a pid");
        return FALSE;
    }

    gint64 deadline = monotonic_ms() + (timeout_ms > 0 ? timeout_ms : 18000);
    while (monotonic_ms() < deadline) {
        char *sreq = g_strdup_printf(
            "{\"execute\":\"guest-exec-status\",\"arguments\":{\"pid\":%" G_GINT64_FORMAT "}}", pid);
        char *serr = NULL;
        WfJson *st = wf_qga_call(domain, sreq, &serr);
        g_free(sreq);
        if (!st) {
            if (err_text) *err_text = serr ? serr : g_strdup("guest-exec-status failed");
            else g_free(serr);
            return FALSE;
        }
        gboolean exited = wf_json_get_bool(st, "exited", FALSE);
        if (!exited) {
            wf_json_free(st);
            g_usleep(150 * 1000);
            continue;
        }
        const char *out_b64 = wf_json_get_string(st, "out-data", "");
        const char *err_b64 = wf_json_get_string(st, "err-data", "");
        gint64 code = wf_json_get_int(st, "exitcode", 0);
        gsize olen = 0, elen = 0;
        guchar *obytes = out_b64 && *out_b64 ? g_base64_decode(out_b64, &olen) : NULL;
        guchar *ebytes = err_b64 && *err_b64 ? g_base64_decode(err_b64, &elen) : NULL;
        char *otext = wf_text_to_utf8(obytes ? (const char *)obytes : "", olen);
        char *etext_raw = g_strndup(ebytes ? (const char *)ebytes : "", elen);
        g_free(obytes); g_free(ebytes);
        wf_json_free(st);
        if (out_text) { *out_text = g_strstrip(otext); otext = NULL; }
        g_free(otext);
        if (code != 0) {
            char *clean = clean_ps_stderr(etext_raw);
            g_free(etext_raw);
            if (err_text) {
                if (clean && *clean) *err_text = clean;
                else {
                    g_free(clean);
                    *err_text = g_strdup_printf("PowerShell exit code %" G_GINT64_FORMAT, code);
                }
            } else g_free(clean);
            return FALSE;
        }
        g_free(etext_raw);
        return TRUE;
    }
    if (err_text) *err_text = g_strdup("timed out waiting for Windows PowerShell");
    return FALSE;
}

gboolean wf_qga_read_guest_file(const char *domain, const char *guest_path,
                                char **out_data, gsize *out_len, char **error) {
    if (out_data) *out_data = NULL;
    if (out_len) *out_len = 0;
    if (error) *error = NULL;
    char *qpath = wf_json_quote(guest_path);
    char *req = g_strdup_printf(
        "{\"execute\":\"guest-file-open\",\"arguments\":{\"path\":%s,\"mode\":\"r\"}}", qpath);
    g_free(qpath);
    char *err = NULL;
    WfJson *r = wf_qga_call(domain, req, &err);
    g_free(req);
    if (!r) {
        /* Transfer the detailed error to the caller (or free it locally). Never assign and
         * then free the same pointer: callers will g_free(*error). */
        if (error) *error = err ? err : g_strdup("guest-file-open failed");
        else g_free(err);
        return FALSE;
    }
    gint64 handle = (r->type == WF_JSON_NUMBER) ? (gint64)r->u.num : wf_json_get_int(r, "handle", -1);
    wf_json_free(r);
    if (handle < 0) {
        if (error) *error = g_strdup("guest-file-open returned no handle");
        return FALSE;
    }

    GByteArray *all = g_byte_array_new();
    gboolean ok = FALSE;
    for (;;) {
        char *rreq = g_strdup_printf(
            "{\"execute\":\"guest-file-read\",\"arguments\":{\"handle\":%" G_GINT64_FORMAT ",\"count\":65536}}",
            handle);
        char *rerr = NULL;
        WfJson *rd = wf_qga_call(domain, rreq, &rerr);
        g_free(rreq);
        if (!rd) {
            if (error) *error = rerr ? rerr : g_strdup("guest-file-read failed");
            else g_free(rerr);
            break;
        }
        const char *b64 = wf_json_get_string(rd, "buf-b64", NULL);
        if (!b64) b64 = wf_json_get_string(rd, "buf", "");
        gsize n = 0;
        guchar *chunk = g_base64_decode(b64, &n);
        if (chunk && n) {
            /* guard against malformed huge reads */
            if (all->len + n > 16u * 1024u * 1024u) {
                g_free(chunk);
                wf_json_free(rd);
                if (error) *error = g_strdup("guest file is too large");
                break;
            }
            g_byte_array_append(all, chunk, (guint)n);
        }
        g_free(chunk);
        gboolean eof = wf_json_get_bool(rd, "eof", FALSE);
        wf_json_free(rd);
        if (eof) { ok = TRUE; break; }
    }
    char *creq = g_strdup_printf(
        "{\"execute\":\"guest-file-close\",\"arguments\":{\"handle\":%" G_GINT64_FORMAT "}}", handle);
    char *cerr = NULL;
    WfJson *cr = wf_qga_call(domain, creq, &cerr);
    g_free(creq);
    g_free(cerr);
    wf_json_free(cr);

    if (ok) {
        gsize total = all->len;
        g_byte_array_append(all, (const guint8 *)"", 1);
        guint8 *data = g_byte_array_free(all, FALSE);
        if (out_len) *out_len = total;
        if (out_data) *out_data = (char *)data;
        else g_free(data);
    } else {
        g_byte_array_free(all, TRUE);
    }
    return ok;
}
