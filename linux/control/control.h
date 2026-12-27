/*
 * WinFerry control center shared declarations.
 *
 * A single GtkApplication hosts three pages (Apps, USB passthrough, Settings). Each page owns
 * its widgets and state in Control; asynchronous refresh/launch work must marshal results back
 * to the GTK main loop via g_idle_add()/g_main_context_invoke() before touching widgets.
 * The forwarding client (winferry-client) is a separate process managed via PID/log files and
 * spawned with command-line options derived from WfSettings.
 */
#ifndef WF_CONTROL_H
#define WF_CONTROL_H

#include "../core/wf_config.h"
#include "../core/wf_json.h"
#include "../core/wf_qga.h"
#include "../core/wf_util.h"
#include <gtk/gtk.h>

typedef struct Control Control;

typedef struct {
    char *name;
    char *lnk;
    char *target;
    char *args;
    char *workdir;
    char *description;
    char *folder;
} AppInfo;

typedef struct {
    char *vid, *pid, *serial, *product, *manufacturer;
} AutoRule;

typedef struct {
    char *sysname;
    int bus, dev;
    char *vid, *pid, *manufacturer, *product, *serial;
} UsbDevice;

typedef struct {
    char *vid, *pid, *bus, *dev, *port;
} HostdevInfo;

typedef struct {
    gboolean present;
    UsbDevice dev;
    AutoRule rule;
} UsbRow;

struct Control {
    GtkApplication *gtk_app;
    GtkWindow *window;
    WfSettings settings;
    char *cli_search;
    char *cli_domain;

    /* shared chrome */
    GtkWidget *notebook;
    GtkWidget *log_view;
    GtkTextBuffer *log_buffer;
    GtkWidget *status_label;
    GtkWidget *forward_switch; /* main "Window forwarding: on/off" toggle */
    gboolean updating_ui;

    /* apps page */
    GtkWidget *apps_page;
    GtkWidget *app_search;
    GtkWidget *app_list;
    GtkWidget *app_count_label;
    GtkWidget *app_hint_label;
    GtkWidget *app_launch_btn;
    GtkWidget *app_refresh_btn;
    GPtrArray *apps;       /* AppInfo* all */
    AppInfo *selected_app;
    gboolean busy;

    /* settings page */
    GtkWidget *set_domain;
    GtkWidget *set_repo;
    GtkWidget *set_use_winferry;
    GtkWidget *set_titlebar;
    GtkWidget *set_forward_all;
    GtkWidget *set_minimize;
    GtkWidget *set_hotkey_enable;
    GtkWidget *set_hotkey_app;
    GtkWidget *set_hotkey_entry;
    GtkWidget *set_hotkey_record;
    gboolean hotkey_capturing;

    /* USB page (owned by usb.c) */
    GtkWidget *usb_page;
    GtkWidget *usb_domain;
    GtkWidget *usb_list;
    GtkWidget *usb_status;
    GtkWidget *usb_log_btn;
    GtkWidget *usb_refresh_btn;
    GPtrArray *usb_rows;      /* UsbRow* */
    GPtrArray *usb_rules;     /* AutoRule* */
    GHashTable *usb_prev_bindings; /* char* -> GINT_TO_POINTER */
    GHashTable *usb_attempted;     /* char* -> GINT_TO_POINTER */
    char *usb_signature;
    gboolean usb_updating;
    gboolean usb_busy;
    guint usb_timer;
};

/* main.c / shared helpers */
void control_append_log(Control *c, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
void control_set_status(Control *c, const char *fmt, ...) G_GNUC_PRINTF(2, 3);
void control_update_hints(Control *c);
void control_set_forwarding(Control *c, gboolean enabled);
gboolean control_ensure_client_running(Control *c);
void control_stop_managed_client(Control *c);
gboolean control_is_managed_client_running(Control *c, char **out_cmdline);

/* apps.c */
GtkWidget *control_apps_page_new(Control *c);
void control_apps_refresh(Control *c);
gboolean control_launch_windows_shortcut(const char *domain, const char *lnk,
                                         gboolean prefer_agent_client,
                                         char **window_title, char **error);
void control_add_app_match_terms(Control *c, const char *name, const char *lnk,
                                 const char *target, const char *title);
void control_apps_update_hotkey_choices(Control *c);

/* usb.c */
GtkWidget *control_usb_page_new(Control *c);
void control_usb_refresh(Control *c, gboolean manual);
void control_usb_domain_changed(Control *c);

#endif
