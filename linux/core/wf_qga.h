/*
 * QEMU Guest Agent (QGA) client helpers.
 *
 * Every call shells out to `virsh qemu-agent-command` and parses the JSON reply. These calls
 * are synchronous and may block for the virsh timeout; callers on the GTK main thread should
 * only use them for short metadata reads and move long guest operations to a worker thread.
 */
#ifndef WF_QGA_H
#define WF_QGA_H

#include "wf_json.h"
#include <glib.h>

/* Execute one QGA command through `virsh qemu-agent-command`. On success returns the parsed
 * "return" JSON value (caller frees with wf_json_free). On failure returns NULL and sets *error. */
WfJson *wf_qga_call(const char *domain, const char *request_json, char **error);

/* Run PowerShell in the guest. Output is decoded as UTF-8 and stripped by the caller. */
gboolean wf_qga_exec_powershell(const char *domain, const char *ps_script,
                                char **out_text, char **err_text, int timeout_ms);

/* Read a text file inside the guest via guest-file-* (used for the PFN table). */
gboolean wf_qga_read_guest_file(const char *domain, const char *guest_path,
                                char **out_data, gsize *out_len, char **error);

/* UTF-16LE -> base64, helper used for PowerShell -EncodedCommand and JSON scripts. */
char *wf_utf16le_base64(const char *utf8);

#endif
