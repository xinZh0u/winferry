/*
 * WinFerry configuration API.
 *
 * All functions returning char* transfer ownership to the caller (g_free). WfSettings owns
 * its strings; call wf_settings_clear() when finished.
 */
#ifndef WF_CONFIG_H
#define WF_CONFIG_H

#include <glib.h>

typedef struct {
    char *domain;              /* libvirt domain name */
    char *repo_dir;            /* WinFerry checkout directory */
    gboolean use_winferry;     /* launch apps as forwarded windows */
    gboolean windows_titlebar; /* borderless forwarding showing Windows titlebar */
    gboolean forward_all_windows; /* ignore title/class match terms and forward every window */
    gboolean minimize_on_launch;
    gboolean hotkey_enabled;  /* GNOME global shortcut launches hotkey_app_lnk */
    char *hotkey_accel;       /* GTK/GNOME accelerator, e.g. "<Control><Alt>k" */
    char *hotkey_app_name;    /* display name stored for match terms */
    char *hotkey_app_lnk;     /* Windows .lnk shortcut path */
    char *hotkey_app_target;  /* resolved executable target for match terms */
} WfSettings;

char *wf_config_dir(void);        /* ~/.config/WinFerry */
char *wf_settings_path(void);     /* ~/.config/WinFerry/winferry.conf */
char *wf_match_file_path(void);   /* ~/.config/winferry-appcenter/match_terms.txt (kept for compatibility) */
char *wf_state_dir(void);         /* ~/.local/state/winferry-appcenter */
char *wf_client_pid_path(void);
char *wf_client_log_path(void);
char *wf_client_socket_path(void); /* Unix IPC socket for control-center launch requests */
void wf_settings_defaults(WfSettings *s);
void wf_settings_load(WfSettings *s);
gboolean wf_settings_save(const WfSettings *s);
void wf_settings_clear(WfSettings *s);

/* Legacy base64 JSON auto-forward rules from the old Qt USB tool, or NULL. Caller frees. */
char *wf_legacy_usb_rules_base64(void);
char *wf_config_keyfile_string(const char *group, const char *key);
gboolean wf_config_set_keyfile_string(const char *group, const char *key, const char *value);

#endif
