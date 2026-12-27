/*
 * WinFerry configuration and XDG path helpers.
 *
 * Settings live in ~/.config/WinFerry/winferry.conf (GKeyFile). The legacy Qt tools stored
 * some values in other formats/locations; wf_settings_load() migrates those best-effort so
 * upgrading does not reset the user's VM name, launch mode, or USB auto-forward rules.
 */
#include "wf_config.h"
#include "wf_util.h"

#include <string.h>

char *wf_config_dir(void) {
    return wf_home_subpath(".config/WinFerry");
}

char *wf_settings_path(void) {
    char *d = wf_config_dir();
    char *p = g_build_filename(d, "winferry.conf", NULL);
    g_free(d);
    return p;
}

char *wf_match_file_path(void) {
    return wf_home_subpath(".config/winferry-appcenter/match_terms.txt");
}

char *wf_state_dir(void) {
    char *d = wf_home_subpath(".local/state/winferry-appcenter");
    g_mkdir_with_parents(d, 0700);
    return d;
}

char *wf_client_pid_path(void) {
    char *d = wf_state_dir();
    char *p = g_build_filename(d, "client.pid", NULL);
    g_free(d);
    return p;
}

char *wf_client_log_path(void) {
    char *d = wf_state_dir();
    char *p = g_build_filename(d, "client.log", NULL);
    g_free(d);
    return p;
}

char *wf_client_socket_path(void) {
    char *d = wf_state_dir();
    char *p = g_build_filename(d, "client.sock", NULL);
    g_free(d);
    return p;
}

void wf_settings_defaults(WfSettings *s) {
    memset(s, 0, sizeof(*s));
    s->domain = g_strdup("win10-phys");
    s->repo_dir = g_strdup("/home/gzx/Project/winferry");
    s->use_winferry = TRUE;
    s->windows_titlebar = FALSE;
    s->forward_all_windows = FALSE;
    s->minimize_on_launch = FALSE;
}

/* Tiny INI reader that accepts the QSettings legacy layout ([launch], [%General], quoted values). */
static char *legacy_ini_get(const char *path, const char *want_group, const char *want_key) {
    char *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL)) return NULL;
    char *group = g_strdup("");
    char *result = NULL;
    char **lines = g_strsplit(contents, "\n", -1);
    for (int i = 0; lines[i] && !result; i++) {
        char *line = g_strstrip(g_strdup(lines[i]));
        if (line[0] == '[' && line[strlen(line) - 1] == ']') {
            g_free(group);
            group = g_strndup(line + 1, strlen(line) - 2);
        } else if (strchr(line, '=')) {
            char *eq = strchr(line, '=');
            *eq = 0;
            char *k = g_strstrip(line);
            char *v = g_strstrip(eq + 1);
            gboolean group_ok = (g_strcmp0(group, want_group) == 0) ||
                                (g_strcmp0(want_group, "General") == 0 && g_str_has_suffix(group, "General"));
            if (group_ok && g_strcmp0(k, want_key) == 0) {
                if (v[0] == '"' && v[strlen(v) - 1] == '"' && strlen(v) >= 2) {
                    v[strlen(v) - 1] = 0;
                    result = g_strdup(v + 1);
                } else {
                    result = g_strdup(v);
                }
            }
        }
        g_free(line);
    }
    g_strfreev(lines);
    g_free(group);
    g_free(contents);
    return result;
}

char *wf_config_keyfile_string(const char *group, const char *key) {
    char *path = wf_settings_path();
    GKeyFile *kf = g_key_file_new();
    char *val = NULL;
    if (g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL))
        val = g_key_file_get_string(kf, group, key, NULL);
    g_key_file_free(kf);
    g_free(path);
    return val;
}

gboolean wf_config_set_keyfile_string(const char *group, const char *key, const char *value) {
    char *path = wf_settings_path();
    GKeyFile *kf = g_key_file_new();
    g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
    if (value) g_key_file_set_string(kf, group, key, value);
    else g_key_file_remove_key(kf, group, key, NULL);
    gsize len = 0;
    char *data = g_key_file_to_data(kf, &len, NULL);
    gboolean ok = wf_write_file_atomic(path, data, len);
    g_free(data);
    g_key_file_free(kf);
    g_free(path);
    return ok;
}

static gboolean parse_bool_str(const char *v, gboolean fallback) {
    if (!v) return fallback;
    if (!g_ascii_strcasecmp(v, "true") || !strcmp(v, "1") || !g_ascii_strcasecmp(v, "yes")) return TRUE;
    if (!g_ascii_strcasecmp(v, "false") || !strcmp(v, "0") || !g_ascii_strcasecmp(v, "no")) return FALSE;
    return fallback;
}

/* Load WinFerry settings, falling back to legacy locations/keys when the new GKeyFile does not
 * yet exist or lacks fields. Unknown/boolean values are parsed defensively. */
void wf_settings_load(WfSettings *s) {
    wf_settings_defaults(s);
    char *path = wf_settings_path();
    GKeyFile *kf = g_key_file_new();
    gboolean have_new = g_key_file_load_from_file(kf, path, G_KEY_FILE_NONE, NULL);
    if (have_new) {
        char *v;
        if ((v = g_key_file_get_string(kf, "general", "domain", NULL))) { g_free(s->domain); s->domain = v; }
        if ((v = g_key_file_get_string(kf, "general", "repoDir", NULL))) { g_free(s->repo_dir); s->repo_dir = v; }
        if (g_key_file_has_key(kf, "launch", "useWinferry", NULL))
            s->use_winferry = g_key_file_get_boolean(kf, "launch", "useWinferry", NULL);
        if (g_key_file_has_key(kf, "launch", "windowsTitlebar", NULL))
            s->windows_titlebar = g_key_file_get_boolean(kf, "launch", "windowsTitlebar", NULL);
        if (g_key_file_has_key(kf, "launch", "forwardAllWindows", NULL))
            s->forward_all_windows = g_key_file_get_boolean(kf, "launch", "forwardAllWindows", NULL);
        if (g_key_file_has_key(kf, "launch", "minimizeOnLaunch", NULL))
            s->minimize_on_launch = g_key_file_get_boolean(kf, "launch", "minimizeOnLaunch", NULL);
        if (g_key_file_has_key(kf, "hotkey", "enabled", NULL))
            s->hotkey_enabled = g_key_file_get_boolean(kf, "hotkey", "enabled", NULL);
        if ((v = g_key_file_get_string(kf, "hotkey", "accelerator", NULL))) { g_free(s->hotkey_accel); s->hotkey_accel = v; }
        if ((v = g_key_file_get_string(kf, "hotkey", "appName", NULL))) { g_free(s->hotkey_app_name); s->hotkey_app_name = v; }
        if ((v = g_key_file_get_string(kf, "hotkey", "appLnk", NULL))) { g_free(s->hotkey_app_lnk); s->hotkey_app_lnk = v; }
        if ((v = g_key_file_get_string(kf, "hotkey", "appTarget", NULL))) { g_free(s->hotkey_app_target); s->hotkey_app_target = v; }
    } else {
        /* One-time migration from the old Qt appcenter QSettings file. */
        char *old = wf_home_subpath(".config/WinFerry/winferry-appcenter.conf");
        char *v;
        if ((v = legacy_ini_get(old, "General", "domain"))) { g_free(s->domain); s->domain = v; }
        if ((v = legacy_ini_get(old, "General", "repoDir"))) { g_free(s->repo_dir); s->repo_dir = v; }
        if ((v = legacy_ini_get(old, "launch", "useWinferry"))) { s->use_winferry = parse_bool_str(v, s->use_winferry); g_free(v); }
        if ((v = legacy_ini_get(old, "launch", "windowsTitlebar"))) { s->windows_titlebar = parse_bool_str(v, s->windows_titlebar); g_free(v); }
        if ((v = legacy_ini_get(old, "launch", "forwardAllWindows"))) { s->forward_all_windows = parse_bool_str(v, s->forward_all_windows); g_free(v); }
        if ((v = legacy_ini_get(old, "launch", "minimizeOnLaunch"))) { s->minimize_on_launch = parse_bool_str(v, s->minimize_on_launch); g_free(v); }
        g_free(old);
    }
    g_key_file_free(kf);
    g_free(path);
}

gboolean wf_settings_save(const WfSettings *s) {
    char *path = wf_settings_path();
    GKeyFile *kf = g_key_file_new();
    g_key_file_load_from_file(kf, path, G_KEY_FILE_KEEP_COMMENTS, NULL);
    g_key_file_set_string(kf, "general", "domain", s->domain ? s->domain : "win10-phys");
    g_key_file_set_string(kf, "general", "repoDir", s->repo_dir ? s->repo_dir : "");
    g_key_file_set_boolean(kf, "launch", "useWinferry", s->use_winferry);
    g_key_file_set_boolean(kf, "launch", "windowsTitlebar", s->windows_titlebar);
    g_key_file_set_boolean(kf, "launch", "forwardAllWindows", s->forward_all_windows);
    g_key_file_set_boolean(kf, "launch", "minimizeOnLaunch", s->minimize_on_launch);
    g_key_file_set_boolean(kf, "hotkey", "enabled", s->hotkey_enabled);
    g_key_file_set_string(kf, "hotkey", "accelerator", s->hotkey_accel ? s->hotkey_accel : "");
    g_key_file_set_string(kf, "hotkey", "appName", s->hotkey_app_name ? s->hotkey_app_name : "");
    g_key_file_set_string(kf, "hotkey", "appLnk", s->hotkey_app_lnk ? s->hotkey_app_lnk : "");
    g_key_file_set_string(kf, "hotkey", "appTarget", s->hotkey_app_target ? s->hotkey_app_target : "");
    gsize len = 0;
    char *data = g_key_file_to_data(kf, &len, NULL);
    gboolean ok = wf_write_file_atomic(path, data, len);
    g_free(data);
    g_key_file_free(kf);
    g_free(path);
    return ok;
}

void wf_settings_clear(WfSettings *s) {
    g_clear_pointer(&s->domain, g_free);
    g_clear_pointer(&s->repo_dir, g_free);
    g_clear_pointer(&s->hotkey_accel, g_free);
    g_clear_pointer(&s->hotkey_app_name, g_free);
    g_clear_pointer(&s->hotkey_app_lnk, g_free);
    g_clear_pointer(&s->hotkey_app_target, g_free);
}

char *wf_legacy_usb_rules_base64(void) {
    /* Prefer the old Qt USB config; fall back to the unified config's legacy key. */
    char *old = wf_home_subpath(".config/WinFerry/winferry-usbhost-gui.conf");
    char *v = legacy_ini_get(old, "usbhost", "autoRules");
    g_free(old);
    return v;
}
