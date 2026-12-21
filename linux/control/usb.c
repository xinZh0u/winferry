/* USB page: host device enumeration, live usb-host attach/detach through virsh, stale hostdev
 * cleanup and persistent auto-forward rules (serial first, else VID:PID + product).
 *
 * Device state is read from /sys/bus/usb/devices. libvirt domain XML is edited only through
 * temporary XML snippets consumed by virsh attach-device/detach-device; auto-forward rules are
 * persisted in winferry.conf [usb] autoRules and must tolerate unplugged devices so a user can
 * cancel a rule before the device is inserted again. UI updates are idempotent: refresh rebuilds
 * rows from the current host devices plus persisted rules and keeps checkboxes consistent.
 */
#include "control.h"

#include <string.h>
#include <unistd.h>

static const char *CFG_GROUP = "usb";
static const char *CFG_KEY = "autoRules";

/* ---------------- small data helpers ---------------- */

static char *norm_hex_dup(const char *s) {
    if (!s) return g_strdup("");
    char *t = g_ascii_strdown(g_strstrip(g_strdup(s)), -1);
    if (g_str_has_prefix(t, "0x")) memmove(t, t + 2, strlen(t + 2) + 1);
    size_t len = strlen(t);
    if (len > 4) { g_free(t); return g_strdup(""); }
    if (len < 4) {
        char *padded = g_malloc0(5);
        memset(padded, '0', 4);
        memcpy(padded + (4 - len), t, len);
        padded[4] = 0;
        g_free(t);
        return padded;
    }
    return t;
}

static char *read_sys_attr(const char *dir, const char *name) {
    char *path = g_build_filename(dir, name, NULL);
    char *contents = NULL;
    if (!g_file_get_contents(path, &contents, NULL, NULL)) {
        g_free(path);
        return g_strdup("");
    }
    g_free(path);
    g_strstrip(contents);
    return contents;
}

static void usb_device_clear(UsbDevice *d) {
    g_clear_pointer(&d->sysname, g_free);
    g_clear_pointer(&d->vid, g_free);
    g_clear_pointer(&d->pid, g_free);
    g_clear_pointer(&d->manufacturer, g_free);
    g_clear_pointer(&d->product, g_free);
    g_clear_pointer(&d->serial, g_free);
}

static void auto_rule_clear(AutoRule *r) {
    g_clear_pointer(&r->vid, g_free);
    g_clear_pointer(&r->pid, g_free);
    g_clear_pointer(&r->serial, g_free);
    g_clear_pointer(&r->product, g_free);
    g_clear_pointer(&r->manufacturer, g_free);
}

static void usb_row_free(gpointer p) {
    UsbRow *r = p;
    if (!r) return;
    if (r->present) usb_device_clear(&r->dev);
    else auto_rule_clear(&r->rule);
    g_free(r);
}

static void auto_rule_free(gpointer p) {
    AutoRule *r = p;
    if (!r) return;
    auto_rule_clear(r);
    g_free(r);
}

static void hostdev_clear(HostdevInfo *h) {
    g_clear_pointer(&h->vid, g_free);
    g_clear_pointer(&h->pid, g_free);
    g_clear_pointer(&h->bus, g_free);
    g_clear_pointer(&h->dev, g_free);
    g_clear_pointer(&h->port, g_free);
}

static void hostdev_free(gpointer p) {
    HostdevInfo *h = p;
    if (!h) return;
    hostdev_clear(h);
    g_free(h);
}

static int cmp_usb_devices(gconstpointer pa, gconstpointer pb) {
    const UsbDevice *a = *(UsbDevice * const *)pa;
    const UsbDevice *b = *(UsbDevice * const *)pb;
    if (a->bus != b->bus) return a->bus - b->bus;
    int r = g_strcmp0(a->sysname, b->sysname);
    if (r) return r;
    return a->dev - b->dev;
}

static void list_host_usb_devices(GPtrArray *out) {
    GDir *dir = g_dir_open("/sys/bus/usb/devices", 0, NULL);
    if (!dir) return;
    const char *name;
    while ((name = g_dir_read_name(dir)) != NULL) {
        if (strchr(name, ':')) continue; /* interface, not device */
        char *path = g_build_filename("/sys/bus/usb/devices", name, NULL);
        char *vid_raw = read_sys_attr(path, "idVendor");
        char *pid_raw = read_sys_attr(path, "idProduct");
        char *vid = norm_hex_dup(vid_raw);
        char *pid = norm_hex_dup(pid_raw);
        g_free(vid_raw); g_free(pid_raw);
        if (strlen(vid) != 4 || strlen(pid) != 4) { g_free(vid); g_free(pid); g_free(path); continue; }
        char *dev_class = read_sys_attr(path, "bDeviceClass");
        if (!strcmp(dev_class, "09")) { g_free(dev_class); g_free(vid); g_free(pid); g_free(path); continue; }
        g_free(dev_class);
        char *bus_s = read_sys_attr(path, "busnum");
        char *dev_s = read_sys_attr(path, "devnum");
        int bus = (int)g_ascii_strtoll(bus_s, NULL, 10);
        int dev = (int)g_ascii_strtoll(dev_s, NULL, 10);
        g_free(bus_s); g_free(dev_s);
        if (bus <= 0 || dev <= 0) { g_free(vid); g_free(pid); g_free(path); continue; }
        UsbDevice *d = g_new0(UsbDevice, 1);
        d->sysname = g_strdup(name);
        d->bus = bus; d->dev = dev;
        d->vid = vid; d->pid = pid;
        d->manufacturer = read_sys_attr(path, "manufacturer");
        d->product = read_sys_attr(path, "product");
        d->serial = read_sys_attr(path, "serial");
        if (!*d->product) { g_free(d->product); d->product = g_strdup_printf("USB %s:%s", vid, pid); }
        g_free(path);
        g_ptr_array_add(out, d);
    }
    g_dir_close(dir);
    g_ptr_array_sort(out, cmp_usb_devices);
}

/* ---------------- identity keys ---------------- */

static char *auto_rule_key_parts(const char *vid, const char *pid, const char *serial, const char *product) {
    char *v = norm_hex_dup(vid), *p = norm_hex_dup(pid);
    char *ser_trim = g_strstrip(g_strdup(serial ? serial : ""));
    char *key;
    if (*ser_trim) {
        key = g_strdup_printf("%s:%s:s:%s", v, p, ser_trim);
    } else {
        char *prod_trim = g_strstrip(g_strdup(product ? product : ""));
        key = g_strdup_printf("%s:%s:p:%s", v, p, prod_trim);
        g_free(prod_trim);
    }
    g_free(ser_trim); g_free(v); g_free(p);
    return key;
}

static char *auto_rule_key(const AutoRule *r) {
    return auto_rule_key_parts(r->vid, r->pid, r->serial, r->product);
}
static char *device_rule_key(const UsbDevice *d) {
    return auto_rule_key_parts(d->vid, d->pid, d->serial, d->product);
}
static char *device_key(const char *vid, const char *pid, int bus, int dev) {
    char *v = norm_hex_dup(vid), *p = norm_hex_dup(pid);
    char *k = g_strdup_printf("%s:%s:%d:%d", v, p, bus, dev);
    g_free(v); g_free(p);
    return k;
}
static char *hostdev_key(const HostdevInfo *h) {
    char *v = norm_hex_dup(h->vid), *p = norm_hex_dup(h->pid);
    char *k = g_strdup_printf("%s:%s:%s:%s", v, p, h->bus ? h->bus : "", h->dev ? h->dev : "");
    g_free(v); g_free(p);
    return k;
}
static char *present_binding_key(const UsbDevice *d) {
    char *rk = device_rule_key(d);
    char *k = g_strdup_printf("%s@%d/%d", rk, d->bus, d->dev);
    g_free(rk);
    return k;
}

/* ---------------- virsh / libvirt helpers ---------------- */

static WfCmdResult virsh_xml(Control *c, const char *domain, const char *action,
                             const char *live, const char *xml) {
    (void)c;
    char *tmpl = g_build_filename(g_get_tmp_dir(), "winferry-usbhost-XXXXXX.xml", NULL);
    int fd = g_mkstemp(tmpl);
    WfCmdResult res = {0};
    res.exit_code = -1;
    if (fd < 0) {
        res.out = g_strdup("");
        res.err = g_strdup("无法创建临时 XML 文件");
        g_free(tmpl);
        return res;
    }
    if (write(fd, xml, strlen(xml)) < 0) { /* error surfaced by virsh failing to parse */ }
    close(fd);
    const char *argv[6];
    int n = 0;
    argv[n++] = "virsh";
    argv[n++] = action;
    if (live) argv[n++] = live;
    argv[n++] = domain;
    argv[n++] = tmpl;
    argv[n] = NULL;
    res = wf_run_command(argv, 15000);
    unlink(tmpl);
    g_free(tmpl);
    return res;
}

typedef struct {
    GPtrArray *out;
    gboolean in_hostdev;
    gboolean in_source;
    gboolean valid;
    HostdevInfo cur;
} XmlCtx;

static const char *attr_get(const char **names, const char **vals, const char *key) {
    for (int i = 0; names && names[i]; i++)
        if (!strcmp(names[i], key)) return vals[i];
    return NULL;
}

static void xml_start(GMarkupParseContext *ctx, const char *element, const char **names,
                      const char **vals, gpointer data, GError **error) {
    (void)ctx; (void)error;
    XmlCtx *x = data;
    if (!strcmp(element, "hostdev")) {
        const char *type = attr_get(names, vals, "type");
        x->in_hostdev = type && !strcmp(type, "usb");
        x->in_source = FALSE;
        x->valid = x->in_hostdev;
        hostdev_clear(&x->cur);
    } else if (x->in_hostdev) {
        if (!strcmp(element, "source")) {
            x->in_source = TRUE;
        } else if (x->in_source && !strcmp(element, "vendor")) {
            const char *id = attr_get(names, vals, "id");
            g_free(x->cur.vid);
            x->cur.vid = norm_hex_dup(id ? id : "");
        } else if (x->in_source && !strcmp(element, "product")) {
            const char *id = attr_get(names, vals, "id");
            g_free(x->cur.pid);
            x->cur.pid = norm_hex_dup(id ? id : "");
        } else if (!strcmp(element, "address")) {
            const char *bus = attr_get(names, vals, "bus");
            const char *dev = attr_get(names, vals, "device");
            const char *type = attr_get(names, vals, "type");
            const char *port = attr_get(names, vals, "port");
            if (x->in_source) {
                g_free(x->cur.bus); x->cur.bus = g_strdup(bus ? bus : "");
                g_free(x->cur.dev); x->cur.dev = g_strdup(dev ? dev : "");
            } else if (type && !strcmp(type, "usb")) {
                g_free(x->cur.port); x->cur.port = g_strdup(port ? port : "");
            }
        }
    }
}

static void xml_end(GMarkupParseContext *ctx, const char *element, gpointer data, GError **error) {
    (void)ctx; (void)error;
    XmlCtx *x = data;
    if (!strcmp(element, "source")) {
        x->in_source = FALSE;
    } else if (!strcmp(element, "hostdev") && x->in_hostdev) {
        if (x->valid && x->cur.vid && *x->cur.vid && x->cur.pid && *x->cur.pid) {
            HostdevInfo *h = g_new0(HostdevInfo, 1);
            *h = x->cur;
            memset(&x->cur, 0, sizeof(x->cur));
            g_ptr_array_add(x->out, h);
        }
        hostdev_clear(&x->cur);
        x->in_hostdev = FALSE;
        x->in_source = FALSE;
        x->valid = FALSE;
    }
}

static void list_live_usb_hostdevs(Control *c, const char *domain, GPtrArray *out, gboolean *ok) {
    (void)c;
    const char *argv[] = { "virsh", "dumpxml", domain, NULL };
    WfCmdResult r = wf_run_command(argv, 8000);
    if (ok) *ok = r.ok;
    if (!r.ok) { wf_cmd_result_clear(&r); return; }
    XmlCtx x;
    memset(&x, 0, sizeof(x));
    x.out = out;
    GMarkupParser parser = { .start_element = xml_start, .end_element = xml_end };
    GMarkupParseContext *mp = g_markup_parse_context_new(&parser, 0, &x, NULL);
    g_markup_parse_context_parse(mp, r.out, (gssize)strlen(r.out), NULL);
    g_markup_parse_context_end_parse(mp, NULL);
    g_markup_parse_context_free(mp);
    hostdev_clear(&x.cur);
    wf_cmd_result_clear(&r);
}

static char *hostdev_xml(const char *vid, const char *pid, const char *bus, const char *dev) {
    char *v = norm_hex_dup(vid), *p = norm_hex_dup(pid);
    char *xml;
    if (bus && *bus && dev && *dev)
        xml = g_strdup_printf(
            "<hostdev mode='subsystem' type='usb' managed='yes'>\n"
            "  <source>\n"
            "    <vendor id='0x%s'/>\n"
            "    <product id='0x%s'/>\n"
            "    <address bus='%s' device='%s'/>\n"
            "  </source>\n"
            "</hostdev>\n", v, p, bus, dev);
    else
        xml = g_strdup_printf(
            "<hostdev mode='subsystem' type='usb' managed='yes'>\n"
            "  <source>\n"
            "    <vendor id='0x%s'/>\n"
            "    <product id='0x%s'/>\n"
            "  </source>\n"
            "</hostdev>\n", v, p);
    g_free(v); g_free(p);
    return xml;
}

static char *entry_domain(Control *c) {
    if (c->usb_domain) {
        const char *raw = gtk_editable_get_text(GTK_EDITABLE(c->usb_domain));
        char *t = g_strstrip(g_strdup(raw ? raw : ""));
        if (*t) return t;
        g_free(t);
    }
    return g_strdup(c->settings.domain ? c->settings.domain : "win10-phys");
}

static void update_usb_status(Control *c, guint total, guint forwarded) {
    if (!c->usb_status) return;
    char *s = g_strdup_printf("共 %u 个 USB 设备，已转发 %u 个，自动直通规则 %u 条",
                              total, forwarded, c->usb_rules->len);
    gtk_label_set_text(GTK_LABEL(c->usb_status), s);
    g_free(s);
}

/* ---------------- auto-forward rules persistence ---------------- */

static void add_rule_to_list(Control *c, AutoRule *r, gboolean dedup) {
    char *rk = auto_rule_key(r);
    if (dedup) {
        for (guint i = 0; i < c->usb_rules->len; i++) {
            AutoRule *e = g_ptr_array_index(c->usb_rules, i);
            char *ek = auto_rule_key(e);
            gboolean same = !strcmp(rk, ek);
            g_free(ek);
            if (same) { auto_rule_clear(r); g_free(r); g_free(rk); return; }
        }
    }
    g_free(rk);
    g_ptr_array_add(c->usb_rules, r);
}

static void load_auto_rules(Control *c) {
    char *raw = wf_config_keyfile_string(CFG_GROUP, CFG_KEY);
    if (!raw || !*raw) {
        g_free(raw);
        raw = wf_legacy_usb_rules_base64();
    }
    if (!raw || !*raw) { g_free(raw); return; }
    gsize jlen = 0;
    guchar *json = g_base64_decode(g_strstrip(raw), &jlen);
    g_free(raw);
    WfJson *root = wf_json_parse((const char *)json, (gssize)jlen, NULL);
    g_free(json);
    if (!root || root->type != WF_JSON_ARRAY) { wf_json_free(root); return; }
    for (guint i = 0; i < wf_json_array_len(root); i++) {
        WfJson *o = wf_json_array_get(root, i);
        if (!o || o->type != WF_JSON_OBJECT) continue;
        AutoRule *r = g_new0(AutoRule, 1);
        r->vid = norm_hex_dup(wf_json_get_string(o, "vid", ""));
        r->pid = norm_hex_dup(wf_json_get_string(o, "pid", ""));
        r->serial = g_strdup(wf_json_get_string(o, "serial", ""));
        r->product = g_strdup(wf_json_get_string(o, "product", ""));
        r->manufacturer = g_strdup(wf_json_get_string(o, "manufacturer", ""));
        if (strlen(r->vid) != 4 || strlen(r->pid) != 4) { auto_rule_free(r); continue; }
        add_rule_to_list(c, r, TRUE);
    }
    wf_json_free(root);
}

static void save_auto_rules(Control *c) {
    GString *json = g_string_new("[");
    for (guint i = 0; i < c->usb_rules->len; i++) {
        AutoRule *r = g_ptr_array_index(c->usb_rules, i);
        if (i) g_string_append_c(json, ',');
        g_string_append_c(json, '{');
        char *q;
        q = wf_json_quote(r->vid ? r->vid : ""); g_string_append_printf(json, "\"vid\":%s,", q); g_free(q);
        q = wf_json_quote(r->pid ? r->pid : ""); g_string_append_printf(json, "\"pid\":%s,", q); g_free(q);
        q = wf_json_quote(r->serial ? r->serial : ""); g_string_append_printf(json, "\"serial\":%s,", q); g_free(q);
        q = wf_json_quote(r->product ? r->product : ""); g_string_append_printf(json, "\"product\":%s,", q); g_free(q);
        q = wf_json_quote(r->manufacturer ? r->manufacturer : ""); g_string_append_printf(json, "\"manufacturer\":%s", q); g_free(q);
        g_string_append_c(json, '}');
    }
    g_string_append_c(json, ']');
    char *b64 = g_base64_encode((const guchar *)json->str, json->len);
    wf_config_set_keyfile_string(CFG_GROUP, CFG_KEY, b64);
    g_free(b64);
    g_string_free(json, TRUE);
}

static gboolean has_auto_rule(Control *c, const UsbDevice *d) {
    char *dk = device_rule_key(d);
    gboolean found = FALSE;
    for (guint i = 0; i < c->usb_rules->len; i++) {
        char *rk = auto_rule_key(g_ptr_array_index(c->usb_rules, i));
        if (!strcmp(dk, rk)) found = TRUE;
        g_free(rk);
        if (found) break;
    }
    g_free(dk);
    return found;
}

static void add_auto_rule(Control *c, const UsbDevice *d) {
    if (has_auto_rule(c, d)) return;
    AutoRule *r = g_new0(AutoRule, 1);
    char *vid = norm_hex_dup(d->vid), *pid = norm_hex_dup(d->pid);
    r->vid = vid; r->pid = pid;
    r->serial = g_strdup(d->serial ? d->serial : "");
    r->product = g_strdup(d->product ? d->product : "");
    r->manufacturer = g_strdup(d->manufacturer ? d->manufacturer : "");
    g_ptr_array_add(c->usb_rules, r);
    save_auto_rules(c);
}

static void remove_auto_rule_key(Control *c, const char *key) {
    for (guint i = 0; i < c->usb_rules->len; i++) {
        AutoRule *r = g_ptr_array_index(c->usb_rules, i);
        char *rk = auto_rule_key(r);
        gboolean match = !strcmp(rk, key);
        g_free(rk);
        if (match) {
            g_ptr_array_remove_index(c->usb_rules, i);
            save_auto_rules(c);
            return;
        }
    }
}

/* ---------------- attach / detach ---------------- */

/* Attach a host USB device live to the running libvirt domain using a minimal <hostdev>
 * XML snippet. Returns TRUE when virsh accepted the device; UI/auto-forward callers decide how
 * to update rules/error dialogs. */
static gboolean attach_device(Control *c, const char *domain, const UsbDevice *d, gboolean automatic) {
    char *addr = g_strdup_printf("%d", d->bus), *devs = g_strdup_printf("%d", d->dev);
    char *xml = hostdev_xml(d->vid, d->pid, addr, devs);
    g_free(addr); g_free(devs);
    WfCmdResult r = virsh_xml(c, domain, "attach-device", "--live", xml);
    g_free(xml);
    const char *prefix = automatic ? "自动直通" : "转发";
    if (r.ok) {
        control_append_log(c, "已%s %s (%s:%s, bus %d dev %d)", prefix, d->product, d->vid, d->pid, d->bus, d->dev);
    } else {
        char *msg = wf_cmd_result_error_text(&r);
        control_append_log(c, "%s %s 失败：%s", prefix, d->product, msg);
        if (!automatic) {
            control_set_status(c, "usb-host 转发失败: %s", msg);
            GtkAlertDialog *dlg = gtk_alert_dialog_new("usb-host 转发失败");
            gtk_alert_dialog_set_detail(dlg, msg);
            gtk_alert_dialog_show(dlg, c->window);
            g_object_unref(dlg);
        }
        g_free(msg);
    }
    wf_cmd_result_clear(&r);
    return r.ok;
}

/* Detach a previously attached host USB device from the live domain. Missing/stale hostdev
 * entries are treated as an error to the caller, which may then offer cleanup. */
static gboolean detach_device(Control *c, const char *domain, const UsbDevice *d) {
    char *addr = g_strdup_printf("%d", d->bus), *devs = g_strdup_printf("%d", d->dev);
    char *xml = hostdev_xml(d->vid, d->pid, addr, devs);
    g_free(addr); g_free(devs);
    WfCmdResult r = virsh_xml(c, domain, "detach-device", "--live", xml);
    g_free(xml);
    if (r.ok) {
        control_append_log(c, "已断开 %s (%s:%s, bus %d dev %d)", d->product, d->vid, d->pid, d->bus, d->dev);
    } else {
        char *msg = wf_cmd_result_error_text(&r);
        control_append_log(c, "断开 %s 失败：%s", d->product, msg);
        control_set_status(c, "usb-host 断开失败: %s", msg);
        GtkAlertDialog *dlg = gtk_alert_dialog_new("usb-host 断开失败");
        gtk_alert_dialog_set_detail(dlg, msg);
        gtk_alert_dialog_show(dlg, c->window);
        g_object_unref(dlg);
        g_free(msg);
    }
    wf_cmd_result_clear(&r);
    return r.ok;
}

/* ---------------- row rebuild / callbacks ---------------- */

static void on_forward_toggled(GtkCheckButton *btn, gpointer data) {
    Control *c = data;
    if (c->usb_updating) return;
    UsbRow *row = g_object_get_data(G_OBJECT(btn), "row");
    if (!row) return;
    if (!row->present) {
        c->usb_updating = TRUE;
        gtk_check_button_set_active(btn, FALSE);
        c->usb_updating = FALSE;
        return;
    }
    gboolean want = gtk_check_button_get_active(btn);
    char *domain = entry_domain(c);
    c->usb_busy = TRUE;
    if (want) attach_device(c, domain, &row->dev, FALSE);
    else detach_device(c, domain, &row->dev);
    c->usb_busy = FALSE;
    g_free(domain);
    control_usb_refresh(c, TRUE);
}

static void on_auto_toggled(GtkCheckButton *btn, gpointer data) {
    Control *c = data;
    if (c->usb_updating) return;
    UsbRow *row = g_object_get_data(G_OBJECT(btn), "row");
    if (!row) return;
    gboolean want = gtk_check_button_get_active(btn);
    char *domain = entry_domain(c);
    c->usb_busy = TRUE;
    if (row->present) {
        if (want) {
            add_auto_rule(c, &row->dev);
            control_append_log(c, "已启用自动直通：%s (%s:%s)", row->dev.product, row->dev.vid, row->dev.pid);
            GPtrArray *hds = g_ptr_array_new_with_free_func(hostdev_free);
            gboolean ok = FALSE;
            list_live_usb_hostdevs(c, domain, hds, &ok);
            char *dk = device_key(row->dev.vid, row->dev.pid, row->dev.bus, row->dev.dev);
            gboolean forwarded = FALSE;
            if (ok) {
                for (guint i = 0; i < hds->len; i++) {
                    char *hk = hostdev_key(g_ptr_array_index(hds, i));
                    if (!strcmp(hk, dk)) forwarded = TRUE;
                    g_free(hk);
                }
            }
            g_free(dk);
            g_ptr_array_free(hds, TRUE);
            if (ok && !forwarded) attach_device(c, domain, &row->dev, TRUE);
        } else {
            char *rk = device_rule_key(&row->dev);
            remove_auto_rule_key(c, rk);
            g_free(rk);
            control_append_log(c, "已取消自动直通：%s (%s:%s)", row->dev.product, row->dev.vid, row->dev.pid);
        }
    } else if (!want) {
        char *rk = auto_rule_key(&row->rule);
        remove_auto_rule_key(c, rk);
        g_free(rk);
        control_append_log(c, "已删除未插入设备的自动直通规则：%s (%s:%s)",
                           row->rule.product, row->rule.vid, row->rule.pid);
    }
    c->usb_busy = FALSE;
    g_free(domain);
    control_usb_refresh(c, TRUE);
}

static GtkWidget *make_col_label(const char *text, int width_chars, gboolean expand) {
    GtkWidget *l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_label_set_ellipsize(GTK_LABEL(l), PANGO_ELLIPSIZE_END);
    if (width_chars > 0) {
        gtk_label_set_width_chars(GTK_LABEL(l), width_chars);
        gtk_label_set_max_width_chars(GTK_LABEL(l), width_chars);
    }
    if (expand) gtk_widget_set_hexpand(l, TRUE);
    gtk_widget_set_tooltip_text(l, text);
    return l;
}

static char *usb_row_signature(Control *c, GPtrArray *rows, GHashTable *fwd) {
    GString *sig = g_string_new(NULL);
    for (guint i = 0; i < rows->len; i++) {
        UsbRow *r = g_ptr_array_index(rows, i);
        if (r->present) {
            UsbDevice *d = &r->dev;
            char *dk = device_key(d->vid, d->pid, d->bus, d->dev);
            HostdevInfo *h = g_hash_table_lookup(fwd, dk);
            g_string_append_printf(sig, "P|%s|%d|%d|%s|%s|%s|%s|%s|%d|%d|%s;",
                                   d->sysname, d->bus, d->dev, d->vid, d->pid,
                                   d->manufacturer, d->product, d->serial,
                                   h ? 1 : 0, has_auto_rule(c, d) ? 1 : 0,
                                   h && h->port ? h->port : "");
            g_free(dk);
        } else {
            AutoRule *r2 = &r->rule;
            g_string_append_printf(sig, "O|%s|%s|%s|%s|%s;",
                                   r2->vid, r2->pid, r2->serial, r2->product, r2->manufacturer);
        }
    }
    return g_string_free(sig, FALSE);
}

static void rebuild_usb_list(Control *c, GPtrArray *rows, GHashTable *fwd) {
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(c->usb_list)))
        gtk_list_box_remove(GTK_LIST_BOX(c->usb_list), child);
    for (guint i = 0; i < c->usb_rows->len; i++) usb_row_free(g_ptr_array_index(c->usb_rows, i));
    g_ptr_array_set_size(c->usb_rows, 0);

    c->usb_updating = TRUE;
    for (guint i = 0; i < rows->len; i++) {
        UsbRow *src = g_ptr_array_index(rows, i);
        UsbRow *row = g_new0(UsbRow, 1);
        *row = *src;
        if (row->present) {
            /* move dev ownership */
            src->dev = (UsbDevice){0};
        } else {
            src->rule = (AutoRule){0};
        }
        g_ptr_array_add(c->usb_rows, row);

        GtkWidget *lrow = gtk_list_box_row_new();
        GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_widget_set_margin_start(box, 8);
        gtk_widget_set_margin_end(box, 8);
        gtk_widget_set_margin_top(box, 4);
        gtk_widget_set_margin_bottom(box, 4);

        GtkWidget *fwd_cb = gtk_check_button_new();
        gtk_widget_set_tooltip_text(fwd_cb, row->present ? "勾选：立即 usb-host 直通到虚拟机；取消勾选：断开" : "设备当前未插入");
        gboolean forwarded = FALSE;
        const char *guest_port = NULL;
        if (row->present) {
            char *dk = device_key(row->dev.vid, row->dev.pid, row->dev.bus, row->dev.dev);
            HostdevInfo *h = g_hash_table_lookup(fwd, dk);
            forwarded = h != NULL;
            guest_port = h ? h->port : NULL;
            g_free(dk);
            gtk_check_button_set_active(GTK_CHECK_BUTTON(fwd_cb), forwarded);
            g_object_set_data(G_OBJECT(fwd_cb), "row", row);
            g_signal_connect(fwd_cb, "toggled", G_CALLBACK(on_forward_toggled), c);
        } else {
            gtk_widget_set_sensitive(fwd_cb, FALSE);
        }
        gtk_widget_set_size_request(fwd_cb, 48, -1);
        gtk_box_append(GTK_BOX(box), fwd_cb);

        gboolean auto_checked = row->present ? has_auto_rule(c, &row->dev) : TRUE;
        GtkWidget *auto_cb = gtk_check_button_new();
        gtk_widget_set_tooltip_text(auto_cb, "勾选后：插入该设备时自动 usb-host 直通到虚拟机（需保持本控制中心运行）");
        gtk_check_button_set_active(GTK_CHECK_BUTTON(auto_cb), auto_checked);
        g_object_set_data(G_OBJECT(auto_cb), "row", row);
        g_signal_connect(auto_cb, "toggled", G_CALLBACK(on_auto_toggled), c);
        gtk_widget_set_size_request(auto_cb, 68, -1);
        gtk_box_append(GTK_BOX(box), auto_cb);

        char *name, *vidpid, *path, *serial, *state;
        gboolean offline = !row->present;
        if (row->present) {
            UsbDevice *d = &row->dev;
            name = *d->manufacturer ? g_strdup_printf("%s — %s", d->manufacturer, d->product) : g_strdup(d->product);
            vidpid = g_strdup_printf("%s:%s", d->vid, d->pid);
            path = g_strdup_printf("%s  (bus %d, dev %d)", d->sysname, d->bus, d->dev);
            serial = g_strdup(*d->serial ? d->serial : "-");
            if (forwarded)
                state = (guest_port && *guest_port)
                    ? g_strdup_printf("已转发 → guest USB 端口 %s", guest_port)
                    : g_strdup("已转发到 guest");
            else
                state = g_strdup("未转发");
        } else {
            AutoRule *r = &row->rule;
            name = *r->manufacturer ? g_strdup_printf("%s — %s", r->manufacturer, r->product) : g_strdup(r->product);
            vidpid = g_strdup_printf("%s:%s", r->vid, r->pid);
            path = g_strdup("未插入");
            serial = g_strdup(*r->serial ? r->serial : "-");
            state = g_strdup("未插入（等待自动直通）");
        }
        GtkWidget *name_l = make_col_label(name, -1, TRUE);
        GtkWidget *vid_l = make_col_label(vidpid, 9, FALSE);
        GtkWidget *path_l = make_col_label(path, 22, FALSE);
        GtkWidget *ser_l = make_col_label(serial, 18, FALSE);
        GtkWidget *state_l = make_col_label(state, 26, FALSE);
        if (offline) gtk_widget_add_css_class(state_l, "warning");
        else if (forwarded) gtk_widget_add_css_class(state_l, "success");
        else gtk_widget_add_css_class(state_l, "dim-label");
        gtk_box_append(GTK_BOX(box), name_l);
        gtk_box_append(GTK_BOX(box), vid_l);
        gtk_box_append(GTK_BOX(box), path_l);
        gtk_box_append(GTK_BOX(box), ser_l);
        gtk_box_append(GTK_BOX(box), state_l);
        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(lrow), box);
        gtk_list_box_append(GTK_LIST_BOX(c->usb_list), lrow);
        g_free(name); g_free(vidpid); g_free(path); g_free(serial); g_free(state);
    }
    c->usb_updating = FALSE;
}

void control_usb_refresh(Control *c, gboolean manual) {
    if (c->usb_busy || c->usb_updating) return;
    char *domain = entry_domain(c);
    if (!*domain) { g_free(domain); return; }

    GPtrArray *devices = g_ptr_array_new_with_free_func((GDestroyNotify)usb_device_clear);
    list_host_usb_devices(devices);
    GPtrArray *hostdevs = g_ptr_array_new_with_free_func(hostdev_free);
    gboolean ok = FALSE;
    list_live_usb_hostdevs(c, domain, hostdevs, &ok);
    if (!ok) {
        gtk_label_set_text(GTK_LABEL(c->usb_status),
                           "无法读取虚拟机配置（虚拟机是否在运行？）");
        if (manual) control_append_log(c, "刷新失败：无法读取虚拟机 %s 的配置", domain);
        g_ptr_array_free(devices, TRUE);
        g_ptr_array_free(hostdevs, TRUE);
        g_free(domain);
        return;
    }

    /* 1. Clean up stale live hostdev entries whose host bus/dev disappeared. */
    GHashTable *current = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < devices->len; i++) {
        UsbDevice *d = g_ptr_array_index(devices, i);
        char *k = device_key(d->vid, d->pid, d->bus, d->dev);
        g_hash_table_add(current, k);
    }
    GPtrArray *stale = g_ptr_array_new();
    for (guint i = 0; i < hostdevs->len; i++) {
        HostdevInfo *h = g_ptr_array_index(hostdevs, i);
        char *k = hostdev_key(h);
        if (!g_hash_table_contains(current, k)) g_ptr_array_add(stale, h);
        g_free(k);
    }
    g_hash_table_destroy(current);
    if (stale->len > 0) {
        c->usb_busy = TRUE;
        gboolean changed = FALSE;
        for (guint i = 0; i < stale->len; i++) {
            HostdevInfo *h = g_ptr_array_index(stale, i);
            char *xml = hostdev_xml(h->vid, h->pid, h->bus, h->dev);
            WfCmdResult r = virsh_xml(c, domain, "detach-device", "--live", xml);
            g_free(xml);
            if (r.ok) {
                control_append_log(c, "已清理失效转发 %s:%s (bus %s dev %s)", h->vid, h->pid,
                                   h->bus ? h->bus : "?", h->dev ? h->dev : "?");
                changed = TRUE;
            } else {
                char *msg = wf_cmd_result_error_text(&r);
                control_append_log(c, "清理失效转发 %s:%s 失败：%s", h->vid, h->pid, msg);
                g_free(msg);
            }
            wf_cmd_result_clear(&r);
        }
        g_ptr_array_free(stale, TRUE);
        if (changed) {
            g_ptr_array_set_size(hostdevs, 0);
            list_live_usb_hostdevs(c, domain, hostdevs, &ok);
        }
        c->usb_busy = FALSE;
    } else {
        g_ptr_array_free(stale, TRUE);
    }

    /* 2. Detect newly inserted devices with auto-forward rules. */
    GHashTable *present_bindings = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    GPtrArray *auto_candidates = g_ptr_array_new();
    for (guint i = 0; i < devices->len; i++) {
        UsbDevice *d = g_ptr_array_index(devices, i);
        char *bind = present_binding_key(d);
        g_hash_table_add(present_bindings, g_strdup(bind));
        if (!g_hash_table_contains(c->usb_prev_bindings, bind) &&
            has_auto_rule(c, d) && !g_hash_table_contains(c->usb_attempted, bind))
            g_ptr_array_add(auto_candidates, d);
        g_free(bind);
    }
    /* Keep attempted bindings only for devices still present. */
    GHashTableIter it;
    gpointer k, v;
    g_hash_table_iter_init(&it, c->usb_attempted);
    while (g_hash_table_iter_next(&it, &k, &v)) {
        if (!g_hash_table_contains(present_bindings, k)) g_hash_table_iter_remove(&it);
    }
    if (auto_candidates->len > 0) {
        GHashTable *fwd_keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
        for (guint i = 0; i < hostdevs->len; i++) {
            char *k2 = hostdev_key(g_ptr_array_index(hostdevs, i));
            g_hash_table_add(fwd_keys, k2);
        }
        c->usb_busy = TRUE;
        gboolean attached = FALSE;
        for (guint i = 0; i < auto_candidates->len; i++) {
            UsbDevice *d = g_ptr_array_index(auto_candidates, i);
            char *bind = present_binding_key(d);
            char *dk = device_key(d->vid, d->pid, d->bus, d->dev);
            g_hash_table_add(c->usb_attempted, bind);
            if (!g_hash_table_contains(fwd_keys, dk)) {
                if (attach_device(c, domain, d, TRUE)) {
                    attached = TRUE;
                    g_hash_table_add(fwd_keys, g_strdup(dk));
                }
            }
            g_free(dk);
        }
        g_hash_table_destroy(fwd_keys);
        c->usb_busy = FALSE;
        if (attached) {
            g_ptr_array_set_size(hostdevs, 0);
            list_live_usb_hostdevs(c, domain, hostdevs, &ok);
        }
    }
    g_ptr_array_free(auto_candidates, TRUE);
    g_hash_table_destroy(c->usb_prev_bindings);
    c->usb_prev_bindings = present_bindings;

    /* 3. Forwarded hostdev map. */
    GHashTable *fwd = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < hostdevs->len; i++) {
        HostdevInfo *h = g_ptr_array_index(hostdevs, i);
        char *hk = hostdev_key(h);
        g_hash_table_insert(fwd, hk, h);
    }

    /* 4. Rows = present devices + unplugged saved rules. */
    GPtrArray *rows = g_ptr_array_new_with_free_func(usb_row_free);
    GHashTable *present_rule_keys = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    for (guint i = 0; i < devices->len; i++) {
        UsbDevice *d = g_ptr_array_index(devices, i);
        UsbRow *r = g_new0(UsbRow, 1);
        r->present = TRUE;
        r->dev = *d;
        memset(d, 0, sizeof(*d));
        g_ptr_array_add(rows, r);
        char *rk = device_rule_key(&r->dev);
        g_hash_table_add(present_rule_keys, rk);
    }
    for (guint i = 0; i < c->usb_rules->len; i++) {
        AutoRule *rule = g_ptr_array_index(c->usb_rules, i);
        char *rk = auto_rule_key(rule);
        if (!g_hash_table_contains(present_rule_keys, rk)) {
            UsbRow *r = g_new0(UsbRow, 1);
            r->present = FALSE;
            r->rule.vid = g_strdup(rule->vid);
            r->rule.pid = g_strdup(rule->pid);
            r->rule.serial = g_strdup(rule->serial);
            r->rule.product = g_strdup(rule->product);
            r->rule.manufacturer = g_strdup(rule->manufacturer);
            g_ptr_array_add(rows, r);
        }
        g_free(rk);
    }
    g_hash_table_destroy(present_rule_keys);

    char *sig = usb_row_signature(c, rows, fwd);
    if (manual || g_strcmp0(sig, c->usb_signature) != 0) {
        g_free(c->usb_signature);
        c->usb_signature = g_strdup(sig);
        rebuild_usb_list(c, rows, fwd);
    }
    g_free(sig);
    update_usb_status(c, devices->len, hostdevs->len);
    if (manual) {
        control_append_log(c, "刷新完成：发现 %u 个 USB 设备，%u 个已转发，%u 条自动直通规则",
                           devices->len, hostdevs->len, c->usb_rules->len);
    }
    g_ptr_array_free(rows, TRUE);
    g_hash_table_destroy(fwd);
    g_ptr_array_free(devices, TRUE);
    g_ptr_array_free(hostdevs, TRUE);
    g_free(domain);
}

void control_usb_domain_changed(Control *c) {
    if (c->usb_page) control_usb_refresh(c, TRUE);
}

/* ---------------- page construction ---------------- */

static gboolean usb_timer_cb(gpointer data) {
    control_usb_refresh(data, FALSE);
    return G_SOURCE_CONTINUE;
}

static gboolean initial_usb_refresh_cb(gpointer data) {
    control_usb_refresh(data, TRUE);
    return G_SOURCE_REMOVE;
}

static void on_usb_refresh_clicked(GtkButton *btn, gpointer data) {
    (void)btn;
    control_usb_refresh(data, TRUE);
}

static void on_usb_domain_activate(GtkEntry *entry, gpointer data) {
    (void)entry;
    control_usb_refresh(data, TRUE);
}

GtkWidget *control_usb_page_new(Control *c) {
    c->usb_rows = g_ptr_array_new_with_free_func(usb_row_free);
    c->usb_rules = g_ptr_array_new_with_free_func(auto_rule_free);
    c->usb_prev_bindings = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    c->usb_attempted = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    load_auto_rules(c);

    /* Persist any rules migrated from the old Qt config into the unified config. */
    save_auto_rules(c);

    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(page, 12);
    gtk_widget_set_margin_start(page, 12);
    gtk_widget_set_margin_end(page, 12);
    gtk_widget_set_margin_bottom(page, 10);

    GtkWidget *top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *dlab = gtk_label_new("虚拟机:");
    gtk_box_append(GTK_BOX(top), dlab);
    c->usb_domain = gtk_entry_new();
    gtk_editable_set_text(GTK_EDITABLE(c->usb_domain), c->settings.domain ? c->settings.domain : "win10-phys");
    gtk_editable_set_max_width_chars(GTK_EDITABLE(c->usb_domain), 18);
    gtk_widget_set_size_request(c->usb_domain, 150, -1);
    g_signal_connect(c->usb_domain, "activate", G_CALLBACK(on_usb_domain_activate), c);
    gtk_box_append(GTK_BOX(top), c->usb_domain);
    GtkWidget *hint = gtk_label_new("“转发”=立即 usb-host 直通；“自动直通”=插入该设备时自动转发");
    gtk_widget_set_halign(hint, GTK_ALIGN_START);
    gtk_widget_set_hexpand(hint, TRUE);
    gtk_widget_add_css_class(hint, "dim-label");
    gtk_box_append(GTK_BOX(top), hint);
    c->usb_refresh_btn = gtk_button_new_with_label("刷新");
    g_signal_connect(c->usb_refresh_btn, "clicked", G_CALLBACK(on_usb_refresh_clicked), c);
    gtk_box_append(GTK_BOX(top), c->usb_refresh_btn);
    gtk_box_append(GTK_BOX(page), top);

    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_start(hdr, 8);
    gtk_widget_set_margin_end(hdr, 8);
    const char *cols[] = { "转发", "自动直通", "设备", "VID:PID", "宿主 USB 路径", "序列号", "状态 / Guest USB 端口" };
    int widths[] = { 48, 68, -1, 9, 22, 18, 26 };
    for (int i = 0; i < 7; i++) {
        GtkWidget *l = gtk_label_new(NULL);
        char *mu = g_markup_printf_escaped("<b>%s</b>", cols[i]);
        gtk_label_set_markup(GTK_LABEL(l), mu);
        g_free(mu);
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        if (widths[i] > 0) gtk_widget_set_size_request(l, widths[i], -1);
        else gtk_widget_set_hexpand(l, TRUE);
        gtk_box_append(GTK_BOX(hdr), l);
    }
    gtk_box_append(GTK_BOX(page), hdr);

    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_vexpand(scroll, TRUE);
    c->usb_list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(c->usb_list), GTK_SELECTION_NONE);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), c->usb_list);
    gtk_box_append(GTK_BOX(page), scroll);

    c->usb_status = gtk_label_new("就绪");
    gtk_widget_set_halign(c->usb_status, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(page), c->usb_status);

    GtkWidget *note = gtk_label_new(
        "提示：自动直通需要保持本控制中心运行，规则会记住设备（优先按序列号识别，无序列号则按 VID:PID + 产品名）；"
        "未插入的自动直通设备也会显示在列表中，可取消勾选删除规则。请勿同时启用 winferry-*-host-attach 自动服务，避免冲突。");
    gtk_label_set_wrap(GTK_LABEL(note), TRUE);
    gtk_widget_set_halign(note, GTK_ALIGN_START);
    gtk_widget_add_css_class(note, "dim-label");
    gtk_box_append(GTK_BOX(page), note);

    control_append_log(c, "USB 页面已启动，虚拟机: %s；已加载 %u 条自动直通规则",
                       c->settings.domain ? c->settings.domain : "?", c->usb_rules->len);
    g_timeout_add(250, initial_usb_refresh_cb, c);
    c->usb_timer = g_timeout_add(2000, usb_timer_cb, c);
    return page;
}
