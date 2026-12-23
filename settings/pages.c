#include "settings.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <sys/utsname.h>
#include <glob.h>
#include <dirent.h>
#include <sys/stat.h>
#include <gio/gdesktopappinfo.h>
#include <json-c/json.h>

const action_item_t GESTURE_ACTIONS[] = {
    { ACTION_MISSION_CONTROL, "mission_control", "Mission Control" },
    { ACTION_APP_EXPOSE,     "app_expose",      "App Exposé" },
    { ACTION_WORKSPACE_NEXT,  "workspace_next",  "Next Workspace" },
    { ACTION_WORKSPACE_PREV,  "workspace_prev",  "Previous Workspace" },
    { ACTION_LAUNCHPAD,       "launchpad",       "Launchpad" },
    { ACTION_SHOW_DESKTOP,    "show_desktop",    "Show Desktop" },
    { ACTION_CONTROL_CENTER,  "control_center",  "Control Center" },
    { ACTION_NONE,            "none",            "Disabled" },
};
const int GESTURE_ACTIONS_COUNT = sizeof(GESTURE_ACTIONS) / sizeof(GESTURE_ACTIONS[0]);

static const char *const ACTION_LABELS[] = {
    "Mission Control",
    "App Exposé",
    "Next Workspace",
    "Previous Workspace",
    "Launchpad",
    "Show Desktop",
    "Control Center",
    "Disabled",
    NULL
};

static int action_to_dropdown_index(gesture_action_type_t act) {
    for (int i = 0; i < GESTURE_ACTIONS_COUNT; i++) {
        if (GESTURE_ACTIONS[i].type == act) return i;
    }
    return GESTURE_ACTIONS_COUNT - 1; // Disabled
}

static gesture_action_type_t dropdown_index_to_action(int idx) {
    if (idx >= 0 && idx < GESTURE_ACTIONS_COUNT) {
        return GESTURE_ACTIONS[idx].type;
    }
    return ACTION_NONE;
}

// -------------------------------------------------------------
// SHARED PAGE HELPERS (WI-FI & BLUETOOTH)
// -------------------------------------------------------------

static void ui_clear_box(GtkWidget *box) {
    if (!box) return;
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(box)) != NULL) {
        gtk_box_remove(GTK_BOX(box), child);
    }
}

static GtkWidget *ui_section_header_with_actions(GtkWidget *parent, const char *title,
                                                 GtkWidget **out_right_box) {
    GtkWidget *bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(bar, "section-bar");

    GtkWidget *lbl = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
    gtk_widget_set_hexpand(lbl, TRUE);
    gtk_widget_set_valign(lbl, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(lbl, "section");
    gtk_box_append(GTK_BOX(bar), lbl);

    GtkWidget *right = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_valign(right, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(bar), right);
    gtk_box_append(GTK_BOX(parent), bar);
    if (out_right_box) *out_right_box = right;
    return bar;
}

static GtkWidget *ui_make_banner(GtkWidget *parent, GtkWidget **out_lbl) {
    GtkWidget *banner = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(banner, "status-banner");
    gtk_widget_set_visible(banner, FALSE);

    GtkWidget *lbl = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(lbl), PANGO_WRAP_WORD_CHAR);
    gtk_widget_set_hexpand(lbl, TRUE);
    gtk_box_append(GTK_BOX(banner), lbl);
    gtk_box_append(GTK_BOX(parent), banner);
    if (out_lbl) *out_lbl = lbl;
    return banner;
}

static void ui_set_banner_text(GtkWidget *banner, GtkWidget *lbl, guint *timer_id,
                               const char *msg, bool is_err,
                               GSourceFunc timeout_cb, gpointer ud) {
    if (!banner || !lbl) return;
    if (timer_id && *timer_id > 0) {
        g_source_remove(*timer_id);
        *timer_id = 0;
    }
    gtk_label_set_text(GTK_LABEL(lbl), msg ? msg : "");
    gtk_widget_remove_css_class(banner, "status-banner-ok");
    gtk_widget_remove_css_class(banner, "status-banner-err");
    gtk_widget_add_css_class(banner, is_err ? "status-banner-err" : "status-banner-ok");
    gtk_widget_set_visible(banner, (msg && *msg));
    if (timer_id && msg && *msg && timeout_cb) {
        *timer_id = g_timeout_add(6000, timeout_cb, ud);
    }
}

// -------------------------------------------------------------
// PAGE: WI-FI
// -------------------------------------------------------------

#define MAX_WIFI_NETS 24
#define MAX_WIFI_SAVED 64

typedef struct {
    char ssid[128];
    int signal;
    char security[64];
    char freq[32];
    bool is_saved;
} wifi_net_info_t;

typedef struct {
    bool wifi_enabled;
    bool connected;
    char ifname[64];
    char active_ssid[128];
    int active_signal;
    char active_security[64];
    char active_freq[32];
    char ip4[64];
    char gateway[64];
    char dns[128];
    wifi_net_info_t avail[MAX_WIFI_NETS];
    int avail_count;
    char saved[MAX_WIFI_SAVED][128];
    int saved_count;
} wifi_snapshot_t;

typedef struct {
    gint refcnt;
    bool alive;
    bool syncing;
    bool scanning;
    char busy_ssid[128];
    char active_ifname[64];
    char active_ssid[128];
    wifi_snapshot_t *last_snap;

    GtkWidget *page;
    GtkWidget *banner;
    GtkWidget *banner_lbl;
    guint banner_timer_id;

    GtkWidget *sw_power;
    GtkWidget *state_pill;
    GtkWidget *scan_btn;
    GtkWidget *scan_spinner;
    GtkWidget *current_sec;
    GtkWidget *current_card;
    GtkWidget *avail_card;
    GtkWidget *known_expander;
    GtkWidget *known_card;
} wifi_page_t;

static wifi_page_t *wifi_page_ref(wifi_page_t *st) {
    if (st) g_atomic_int_inc(&st->refcnt);
    return st;
}

static void wifi_page_unref(wifi_page_t *st) {
    if (!st) return;
    if (g_atomic_int_dec_and_test(&st->refcnt)) {
        g_free(st->last_snap);
        g_free(st);
    }
}

static gboolean on_wifi_banner_timeout(gpointer ud) {
    wifi_page_t *st = (wifi_page_t *)ud;
    if (!st) return G_SOURCE_REMOVE;
    st->banner_timer_id = 0;
    if (st->alive && st->banner) {
        gtk_widget_set_visible(st->banner, FALSE);
    }
    return G_SOURCE_REMOVE;
}

static void wifi_show_banner(wifi_page_t *st, const char *msg, bool is_err) {
    if (!st || !st->alive) return;
    ui_set_banner_text(st->banner, st->banner_lbl, &st->banner_timer_id,
                       msg, is_err, on_wifi_banner_timeout, st);
}

static int nmcli_split_escaped(const char *line, char fields[][128], int max_fields) {
    int f = 0, pos = 0;
    memset(fields, 0, (size_t)max_fields * 128);
    if (!line) return 0;
    for (const char *p = line; *p && f < max_fields; p++) {
        if (*p == '\\' && *(p + 1) != '\0') {
            p++;
            if (pos < 127) fields[f][pos++] = *p;
        } else if (*p == ':') {
            fields[f][pos] = '\0';
            f++;
            pos = 0;
        } else {
            if (pos < 127) fields[f][pos++] = *p;
        }
    }
    if (f < max_fields) {
        fields[f][pos] = '\0';
        f++;
    }
    return f;
}

static void format_freq_band(const char *freq_raw, char *out, size_t out_sz) {
    out[0] = '\0';
    if (!freq_raw || !*freq_raw) return;
    int mhz = atoi(freq_raw);
    if (mhz >= 5925) snprintf(out, out_sz, "6 GHz");
    else if (mhz >= 4900) snprintf(out, out_sz, "5 GHz");
    else if (mhz > 0) snprintf(out, out_sz, "2.4 GHz");
}

static const char *wifi_signal_icon(int sig) {
    if (sig >= 75) return "network-wireless-signal-excellent-symbolic";
    if (sig >= 50) return "network-wireless-signal-good-symbolic";
    if (sig >= 25) return "network-wireless-signal-ok-symbolic";
    return "network-wireless-signal-weak-symbolic";
}

static bool wifi_is_ssid_saved(const wifi_snapshot_t *snap, const char *ssid) {
    if (!snap || !ssid || !*ssid) return false;
    for (int i = 0; i < snap->saved_count; i++) {
        if (strcmp(snap->saved[i], ssid) == 0) return true;
    }
    return false;
}

static int cmp_wifi_net_desc(const void *a, const void *b) {
    const wifi_net_info_t *na = (const wifi_net_info_t *)a;
    const wifi_net_info_t *nb = (const wifi_net_info_t *)b;
    if (na->is_saved != nb->is_saved) return nb->is_saved - na->is_saved;
    return nb->signal - na->signal;
}

static wifi_snapshot_t *wifi_fetch_snapshot(bool do_rescan) {
    wifi_snapshot_t *snap = g_new0(wifi_snapshot_t, 1);

    if (do_rescan) {
        const char *rescan_argv[] = { "nmcli", "dev", "wifi", "rescan", NULL };
        run_argv_capture(rescan_argv, NULL, 0, NULL, 0);
    }

    char out[8192] = "";
    const char *radio_argv[] = { "nmcli", "radio", "wifi", NULL };
    if (run_argv_capture(radio_argv, out, sizeof(out), NULL, 0)) {
        snap->wifi_enabled = (strstr(out, "enabled") != NULL);
    } else {
        snap->wifi_enabled = false;
    }

    const char *dev_argv[] = { "nmcli", "-t", "-f", "DEVICE,TYPE,STATE,CONNECTION", "dev", NULL };
    if (run_argv_capture(dev_argv, out, sizeof(out), NULL, 0)) {
        char *saveptr = NULL;
        for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            char f[4][128];
            if (nmcli_split_escaped(line, f, 4) >= 3 && strcmp(f[1], "wifi") == 0) {
                snprintf(snap->ifname, sizeof(snap->ifname), "%.63s", f[0]);
                if (strcmp(f[2], "connected") == 0 && f[3][0]) {
                    snap->connected = true;
                    snprintf(snap->active_ssid, sizeof(snap->active_ssid), "%s", f[3]);
                }
                break;
            }
        }
    }

    if (snap->connected && snap->ifname[0]) {
        const char *show_argv[] = {
            "nmcli", "-t", "-f", "IP4.ADDRESS,IP4.GATEWAY,IP4.DNS", "dev", "show", snap->ifname, NULL
        };
        if (run_argv_capture(show_argv, out, sizeof(out), NULL, 0)) {
            char *saveptr = NULL;
            for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
                char *sep = strchr(line, ':');
                if (!sep) continue;
                *sep = '\0';
                const char *val = sep + 1;
                if (strncmp(line, "IP4.ADDRESS", 11) == 0 && !snap->ip4[0]) {
                    snprintf(snap->ip4, sizeof(snap->ip4), "%s", val);
                } else if (strncmp(line, "IP4.GATEWAY", 11) == 0 && !snap->gateway[0]) {
                    snprintf(snap->gateway, sizeof(snap->gateway), "%s", val);
                } else if (strncmp(line, "IP4.DNS", 7) == 0) {
                    if (!snap->dns[0]) {
                        snprintf(snap->dns, sizeof(snap->dns), "%s", val);
                    } else if (strlen(snap->dns) + strlen(val) + 3 < sizeof(snap->dns)) {
                        strcat(snap->dns, ", ");
                        strcat(snap->dns, val);
                    }
                }
            }
        }
    }

    const char *con_argv[] = { "nmcli", "-t", "-f", "NAME,TYPE", "con", "show", NULL };
    if (run_argv_capture(con_argv, out, sizeof(out), NULL, 0)) {
        char *saveptr = NULL;
        for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            char f[2][128];
            if (nmcli_split_escaped(line, f, 2) >= 2 && strcmp(f[1], "802-11-wireless") == 0) {
                if (f[0][0] && snap->saved_count < MAX_WIFI_SAVED) {
                    snprintf(snap->saved[snap->saved_count++], 128, "%s", f[0]);
                }
            }
        }
    }

    if (snap->wifi_enabled) {
        const char *list_argv[] = {
            "nmcli", "-t", "-f", "IN-USE,SSID,SIGNAL,SECURITY,FREQ",
            "dev", "wifi", "list", "--rescan", "no", NULL
        };
        if (run_argv_capture(list_argv, out, sizeof(out), NULL, 0)) {
            char *saveptr = NULL;
            for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
                char f[5][128];
                if (nmcli_split_escaped(line, f, 5) < 4) continue;
                const char *in_use = f[0];
                const char *ssid = f[1];
                int sig = atoi(f[2]);
                const char *sec = f[3];
                char band[32] = "";
                format_freq_band(f[4], band, sizeof(band));

                if (!ssid[0]) continue;

                bool is_cur = (strchr(in_use, '*') != NULL) ||
                              (snap->connected && strcmp(ssid, snap->active_ssid) == 0);
                if (is_cur) {
                    if (sig >= snap->active_signal) {
                        snap->active_signal = sig;
                        snprintf(snap->active_security, sizeof(snap->active_security), "%.63s",
                                 (sec[0] && strcmp(sec, "--") != 0) ? sec : "Open");
                        snprintf(snap->active_freq, sizeof(snap->active_freq), "%s", band);
                    }
                    continue;
                }

                int existing = -1;
                for (int k = 0; k < snap->avail_count; k++) {
                    if (strcmp(snap->avail[k].ssid, ssid) == 0) {
                        existing = k;
                        break;
                    }
                }
                if (existing >= 0) {
                    if (sig > snap->avail[existing].signal) {
                        snap->avail[existing].signal = sig;
                        snprintf(snap->avail[existing].security, 64, "%.63s",
                                 (sec[0] && strcmp(sec, "--") != 0) ? sec : "Open");
                        snprintf(snap->avail[existing].freq, 32, "%s", band);
                    }
                } else if (snap->avail_count < MAX_WIFI_NETS) {
                    wifi_net_info_t *n = &snap->avail[snap->avail_count++];
                    snprintf(n->ssid, sizeof(n->ssid), "%s", ssid);
                    n->signal = sig;
                    snprintf(n->security, sizeof(n->security), "%.63s",
                             (sec[0] && strcmp(sec, "--") != 0) ? sec : "Open");
                    snprintf(n->freq, sizeof(n->freq), "%s", band);
                    n->is_saved = wifi_is_ssid_saved(snap, ssid);
                }
            }
            if (snap->avail_count > 1) {
                qsort(snap->avail, (size_t)snap->avail_count, sizeof(wifi_net_info_t), cmp_wifi_net_desc);
            }
        }
    }

    return snap;
}

static void wifi_apply_snapshot(wifi_page_t *st, wifi_snapshot_t *snap);
static void wifi_refresh_async(wifi_page_t *st, bool do_rescan);

typedef struct {
    wifi_page_t *st;
    bool do_rescan;
    wifi_snapshot_t *snap;
} wifi_refresh_task_t;

static gboolean wifi_refresh_idle(gpointer ud) {
    wifi_refresh_task_t *t = (wifi_refresh_task_t *)ud;
    if (t->st && t->st->alive) {
        if (t->do_rescan) t->st->scanning = false;
        wifi_apply_snapshot(t->st, t->snap);
    } else {
        g_free(t->snap);
    }
    wifi_page_unref(t->st);
    g_free(t);
    return G_SOURCE_REMOVE;
}

static gpointer wifi_refresh_worker(gpointer ud) {
    wifi_refresh_task_t *t = (wifi_refresh_task_t *)ud;
    t->snap = wifi_fetch_snapshot(t->do_rescan);
    g_idle_add(wifi_refresh_idle, t);
    return NULL;
}

static void wifi_refresh_async(wifi_page_t *st, bool do_rescan) {
    if (!st || !st->alive) return;
    if (do_rescan) {
        st->scanning = true;
        if (st->scan_btn) gtk_widget_set_sensitive(st->scan_btn, FALSE);
        if (st->scan_spinner) {
            gtk_widget_set_visible(st->scan_spinner, TRUE);
            gtk_spinner_start(GTK_SPINNER(st->scan_spinner));
        }
    }
    wifi_refresh_task_t *t = g_new0(wifi_refresh_task_t, 1);
    t->st = wifi_page_ref(st);
    t->do_rescan = do_rescan;
    g_thread_new("wifi-scan", wifi_refresh_worker, t);
}

typedef enum {
    WIFI_ACT_POWER = 0,
    WIFI_ACT_DISCONNECT,
    WIFI_ACT_CONNECT,
    WIFI_ACT_FORGET,
    WIFI_ACT_JOIN_HIDDEN
} wifi_act_kind_t;

typedef struct {
    wifi_page_t *st;
    wifi_act_kind_t kind;
    bool power_on;
    char ssid[128];
    char ifname[64];
    char password[128];
    bool use_saved_up;
    bool ok;
    char err[256];
    wifi_snapshot_t *snap;
} wifi_act_task_t;

static gboolean wifi_act_idle(gpointer ud) {
    wifi_act_task_t *t = (wifi_act_task_t *)ud;
    wifi_page_t *st = t->st;
    if (st && st->alive) {
        st->busy_ssid[0] = '\0';
        if (t->snap) {
            wifi_apply_snapshot(st, t->snap);
            t->snap = NULL;
        }
        if (!t->ok) {
            wifi_show_banner(st, t->err[0] ? t->err : "Wi-Fi operation failed.", true);
        } else if (t->kind == WIFI_ACT_CONNECT || t->kind == WIFI_ACT_JOIN_HIDDEN) {
            char msg[192];
            snprintf(msg, sizeof(msg), "Connected to \"%s\"", t->ssid);
            wifi_show_banner(st, msg, false);
        } else if (t->kind == WIFI_ACT_FORGET) {
            char msg[192];
            snprintf(msg, sizeof(msg), "Forgot network \"%s\"", t->ssid);
            wifi_show_banner(st, msg, false);
        } else if (t->kind == WIFI_ACT_DISCONNECT) {
            wifi_show_banner(st, "Disconnected from Wi-Fi", false);
        }
        if (t->kind == WIFI_ACT_POWER && t->power_on && t->ok) {
            wifi_refresh_async(st, true);
        }
    }
    g_free(t->snap);
    wifi_page_unref(st);
    g_free(t);
    return G_SOURCE_REMOVE;
}

static gpointer wifi_act_worker(gpointer ud) {
    wifi_act_task_t *t = (wifi_act_task_t *)ud;
    char out[1024] = "";

    switch (t->kind) {
    case WIFI_ACT_POWER: {
        const char *argv[] = { "nmcli", "radio", "wifi", t->power_on ? "on" : "off", NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        if (t->power_on && t->ok) g_usleep(350000);
        break;
    }
    case WIFI_ACT_DISCONNECT: {
        const char *argv[] = { "nmcli", "dev", "disconnect", t->ifname, NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    case WIFI_ACT_CONNECT: {
        if (t->use_saved_up && !t->password[0]) {
            const char *argv[] = { "nmcli", "con", "up", t->ssid, NULL };
            t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        } else if (t->password[0]) {
            const char *argv[] = { "nmcli", "dev", "wifi", "connect", t->ssid, "password", t->password, NULL };
            t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        } else {
            const char *argv[] = { "nmcli", "dev", "wifi", "connect", t->ssid, NULL };
            t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        }
        break;
    }
    case WIFI_ACT_JOIN_HIDDEN: {
        if (t->password[0]) {
            const char *argv[] = {
                "nmcli", "dev", "wifi", "connect", t->ssid, "password", t->password, "hidden", "yes", NULL
            };
            t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        } else {
            const char *argv[] = {
                "nmcli", "dev", "wifi", "connect", t->ssid, "hidden", "yes", NULL
            };
            t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        }
        break;
    }
    case WIFI_ACT_FORGET: {
        const char *argv[] = { "nmcli", "con", "delete", t->ssid, NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    }

    t->snap = wifi_fetch_snapshot(false);
    g_idle_add(wifi_act_idle, t);
    return NULL;
}

static void wifi_start_action(wifi_page_t *st, wifi_act_task_t *t) {
    t->st = wifi_page_ref(st);
    if (st->last_snap) {
        // Re-render current snapshot immediately so the row shows Connecting...
        wifi_snapshot_t *dup = g_memdup2(st->last_snap, sizeof(wifi_snapshot_t));
        wifi_apply_snapshot(st, dup);
    }
    g_thread_new("wifi-act", wifi_act_worker, t);
}

typedef struct {
    wifi_page_t *st;
    char ssid[128];
    bool is_hidden;
    GtkWidget *ssid_entry;
    GtkWidget *pw_entry;
    GtkWidget *popover;
} wifi_pw_dialog_t;

static void free_wifi_pw_dialog(gpointer ud) {
    wifi_pw_dialog_t *d = (wifi_pw_dialog_t *)ud;
    if (!d) return;
    wifi_page_unref(d->st);
    g_free(d);
}

static void on_wifi_pw_submit(GtkWidget *w, gpointer ud) {
    (void)w;
    wifi_pw_dialog_t *d = (wifi_pw_dialog_t *)ud;
    if (!d || !d->st || !d->st->alive) return;

    char target_ssid[128] = "";
    if (d->is_hidden && d->ssid_entry) {
        snprintf(target_ssid, sizeof(target_ssid), "%s",
                 gtk_editable_get_text(GTK_EDITABLE(d->ssid_entry)));
        if (!target_ssid[0]) return;
    } else {
        snprintf(target_ssid, sizeof(target_ssid), "%s", d->ssid);
    }

    const char *pw = d->pw_entry ? gtk_editable_get_text(GTK_EDITABLE(d->pw_entry)) : "";
    if (d->popover) gtk_popover_popdown(GTK_POPOVER(d->popover));

    snprintf(d->st->busy_ssid, sizeof(d->st->busy_ssid), "%s", target_ssid);
    wifi_act_task_t *t = g_new0(wifi_act_task_t, 1);
    t->kind = d->is_hidden ? WIFI_ACT_JOIN_HIDDEN : WIFI_ACT_CONNECT;
    snprintf(t->ssid, sizeof(t->ssid), "%s", target_ssid);
    if (pw && *pw) snprintf(t->password, sizeof(t->password), "%s", pw);
    wifi_start_action(d->st, t);
}

static void on_wifi_pw_cancel(GtkButton *btn, gpointer ud) {
    (void)btn;
    GtkWidget *pop = GTK_WIDGET(ud);
    if (pop) gtk_popover_popdown(GTK_POPOVER(pop));
}

static void wifi_open_connect_popover(wifi_page_t *st, GtkWidget *anchor,
                                      const char *ssid, bool is_hidden, bool ask_password) {
    GtkWidget *pop = gtk_popover_new();
    g_signal_connect_swapped(anchor, "destroy", G_CALLBACK(gtk_widget_unparent), pop);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_start(box, 10);
    gtk_widget_set_margin_end(box, 10);
    gtk_widget_set_margin_top(box, 10);
    gtk_widget_set_margin_bottom(box, 10);
    gtk_widget_set_size_request(box, 250, -1);

    char title_buf[196];
    if (is_hidden) snprintf(title_buf, sizeof(title_buf), "Join Hidden Network");
    else snprintf(title_buf, sizeof(title_buf), "Connect to \"%s\"", ssid);
    GtkWidget *lbl = gtk_label_new(title_buf);
    gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(lbl), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(lbl, "title");
    gtk_box_append(GTK_BOX(box), lbl);

    wifi_pw_dialog_t *d = g_new0(wifi_pw_dialog_t, 1);
    d->st = wifi_page_ref(st);
    d->is_hidden = is_hidden;
    if (ssid) snprintf(d->ssid, sizeof(d->ssid), "%s", ssid);
    d->popover = pop;

    if (is_hidden) {
        GtkWidget *se = gtk_entry_new();
        gtk_entry_set_placeholder_text(GTK_ENTRY(se), "Network name (SSID)");
        gtk_box_append(GTK_BOX(box), se);
        d->ssid_entry = se;
    }

    if (ask_password || is_hidden) {
        GtkWidget *pe = gtk_password_entry_new();
        gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(pe), TRUE);
        g_object_set(pe, "placeholder-text", is_hidden ? "Password (optional)" : "Wi-Fi Password", NULL);
        g_signal_connect(pe, "activate", G_CALLBACK(on_wifi_pw_submit), d);
        gtk_box_append(GTK_BOX(box), pe);
        d->pw_entry = pe;
    }

    GtkWidget *btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btn_row, GTK_ALIGN_END);
    GtkWidget *btn_cancel = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(btn_cancel, "btn-subtle");
    g_signal_connect(btn_cancel, "clicked", G_CALLBACK(on_wifi_pw_cancel), pop);
    gtk_box_append(GTK_BOX(btn_row), btn_cancel);

    GtkWidget *btn_conn = gtk_button_new_with_label("Connect");
    gtk_widget_add_css_class(btn_conn, "btn-primary");
    g_signal_connect(btn_conn, "clicked", G_CALLBACK(on_wifi_pw_submit), d);
    gtk_box_append(GTK_BOX(btn_row), btn_conn);
    gtk_box_append(GTK_BOX(box), btn_row);

    g_signal_connect_swapped(pop, "destroy", G_CALLBACK(free_wifi_pw_dialog), d);
    gtk_popover_set_child(GTK_POPOVER(pop), box);
    gtk_widget_set_parent(pop, anchor);
    gtk_popover_popup(GTK_POPOVER(pop));
}

typedef struct {
    wifi_page_t *st;
    char ssid[128];
    bool is_saved;
    bool is_open;
} wifi_row_act_t;

static void free_wifi_row_act(gpointer ud, GClosure *closure) {
    (void)closure;
    wifi_row_act_t *d = (wifi_row_act_t *)ud;
    if (!d) return;
    wifi_page_unref(d->st);
    g_free(d);
}

static void on_wifi_row_connect(GtkButton *btn, gpointer ud) {
    wifi_row_act_t *d = (wifi_row_act_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_ssid[0]) return;

    if (d->is_saved || d->is_open) {
        snprintf(d->st->busy_ssid, sizeof(d->st->busy_ssid), "%s", d->ssid);
        wifi_act_task_t *t = g_new0(wifi_act_task_t, 1);
        t->kind = WIFI_ACT_CONNECT;
        t->use_saved_up = d->is_saved;
        snprintf(t->ssid, sizeof(t->ssid), "%s", d->ssid);
        wifi_start_action(d->st, t);
    } else {
        wifi_open_connect_popover(d->st, GTK_WIDGET(btn), d->ssid, false, true);
    }
}

static void on_wifi_row_password(GtkButton *btn, gpointer ud) {
    wifi_row_act_t *d = (wifi_row_act_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_ssid[0]) return;
    wifi_open_connect_popover(d->st, GTK_WIDGET(btn), d->ssid, false, true);
}

static void on_wifi_row_forget(GtkButton *btn, gpointer ud) {
    (void)btn;
    wifi_row_act_t *d = (wifi_row_act_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_ssid[0]) return;
    snprintf(d->st->busy_ssid, sizeof(d->st->busy_ssid), "%s", d->ssid);
    wifi_act_task_t *t = g_new0(wifi_act_task_t, 1);
    t->kind = WIFI_ACT_FORGET;
    snprintf(t->ssid, sizeof(t->ssid), "%s", d->ssid);
    wifi_start_action(d->st, t);
}

static void on_wifi_power_notify(GObject *obj, GParamSpec *pspec, gpointer ud) {
    (void)pspec;
    wifi_page_t *st = (wifi_page_t *)ud;
    if (!st || !st->alive || st->syncing) return;
    bool active = gtk_switch_get_active(GTK_SWITCH(obj));
    wifi_act_task_t *t = g_new0(wifi_act_task_t, 1);
    t->kind = WIFI_ACT_POWER;
    t->power_on = active;
    wifi_start_action(st, t);
}

static void on_wifi_rescan_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    wifi_page_t *st = (wifi_page_t *)ud;
    if (!st || !st->alive || st->scanning) return;
    wifi_refresh_async(st, true);
}

static void on_wifi_join_hidden_clicked(GtkButton *btn, gpointer ud) {
    wifi_page_t *st = (wifi_page_t *)ud;
    if (!st || !st->alive) return;
    wifi_open_connect_popover(st, GTK_WIDGET(btn), "", true, true);
}

static void on_wifi_disconnect_clicked(GtkButton *btn, gpointer ud) {
    (void)btn;
    wifi_page_t *st = (wifi_page_t *)ud;
    if (!st || !st->alive || !st->active_ifname[0]) return;
    wifi_act_task_t *t = g_new0(wifi_act_task_t, 1);
    t->kind = WIFI_ACT_DISCONNECT;
    snprintf(t->ifname, sizeof(t->ifname), "%s", st->active_ifname);
    wifi_start_action(st, t);
}

static void on_wifi_details_clicked(GtkButton *btn, gpointer ud) {
    wifi_page_t *st = (wifi_page_t *)ud;
    if (!st || !st->alive || !st->last_snap) return;
    wifi_snapshot_t *snap = st->last_snap;

    GtkWidget *pop = gtk_popover_new();
    g_signal_connect_swapped(btn, "destroy", G_CALLBACK(gtk_widget_unparent), pop);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_top(box, 10);
    gtk_widget_set_margin_bottom(box, 10);
    gtk_widget_set_size_request(box, 260, -1);

    GtkWidget *hdr = gtk_label_new(snap->active_ssid);
    gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
    gtk_widget_add_css_class(hdr, "title");
    gtk_box_append(GTK_BOX(box), hdr);

    GtkWidget *grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(grid), 5);
    gtk_grid_set_column_spacing(GTK_GRID(grid), 14);

    char sig_s[32];
    snprintf(sig_s, sizeof(sig_s), "%d%%", snap->active_signal);
    const char *keys[] = { "Interface", "IPv4 Address", "Router / Gateway", "DNS", "Security", "Signal", "Band" };
    const char *vals[] = {
        snap->ifname[0] ? snap->ifname : "—",
        snap->ip4[0] ? snap->ip4 : "—",
        snap->gateway[0] ? snap->gateway : "—",
        snap->dns[0] ? snap->dns : "—",
        snap->active_security[0] ? snap->active_security : "—",
        snap->active_signal > 0 ? sig_s : "—",
        snap->active_freq[0] ? snap->active_freq : "—"
    };
    for (int r = 0; r < 7; r++) {
        GtkWidget *kl = gtk_label_new(keys[r]);
        gtk_label_set_xalign(GTK_LABEL(kl), 0.0f);
        gtk_widget_add_css_class(kl, "subtitle");
        GtkWidget *vl = gtk_label_new(vals[r]);
        gtk_label_set_xalign(GTK_LABEL(vl), 1.0f);
        gtk_widget_set_hexpand(vl, TRUE);
        gtk_label_set_selectable(GTK_LABEL(vl), TRUE);
        gtk_widget_add_css_class(vl, "title");
        gtk_grid_attach(GTK_GRID(grid), kl, 0, r, 1, 1);
        gtk_grid_attach(GTK_GRID(grid), vl, 1, r, 1, 1);
    }
    gtk_box_append(GTK_BOX(box), grid);

    wifi_row_act_t *fd = g_new0(wifi_row_act_t, 1);
    fd->st = wifi_page_ref(st);
    snprintf(fd->ssid, sizeof(fd->ssid), "%s", snap->active_ssid);
    GtkWidget *btn_fgt = gtk_button_new_with_label("Forget This Network");
    gtk_widget_add_css_class(btn_fgt, "btn-destructive");
    g_signal_connect_data(btn_fgt, "clicked", G_CALLBACK(on_wifi_row_forget), fd, free_wifi_row_act, 0);
    g_signal_connect(btn_fgt, "clicked", G_CALLBACK(on_wifi_pw_cancel), pop);
    gtk_box_append(GTK_BOX(box), btn_fgt);

    gtk_popover_set_child(GTK_POPOVER(pop), box);
    gtk_widget_set_parent(pop, GTK_WIDGET(btn));
    gtk_popover_popup(GTK_POPOVER(pop));
}

static void wifi_apply_snapshot(wifi_page_t *st, wifi_snapshot_t *snap) {
    if (!st || !st->alive || !snap) {
        g_free(snap);
        return;
    }

    g_free(st->last_snap);
    st->last_snap = snap;

    snprintf(st->active_ifname, sizeof(st->active_ifname), "%s", snap->ifname);
    snprintf(st->active_ssid, sizeof(st->active_ssid), "%s", snap->active_ssid);

    st->syncing = true;
    gtk_switch_set_active(GTK_SWITCH(st->sw_power), snap->wifi_enabled);
    st->syncing = false;

    if (st->state_pill) {
        gtk_widget_remove_css_class(st->state_pill, "connected-pill");
        gtk_widget_remove_css_class(st->state_pill, "disconnected-pill");
        if (!snap->wifi_enabled) {
            gtk_label_set_text(GTK_LABEL(st->state_pill), "Off");
            gtk_widget_add_css_class(st->state_pill, "disconnected-pill");
        } else if (snap->connected) {
            gtk_label_set_text(GTK_LABEL(st->state_pill), "Connected");
            gtk_widget_add_css_class(st->state_pill, "connected-pill");
        } else {
            gtk_label_set_text(GTK_LABEL(st->state_pill), "Not Connected");
            gtk_widget_add_css_class(st->state_pill, "disconnected-pill");
        }
    }

    if (st->scan_btn) {
        gtk_widget_set_sensitive(st->scan_btn, snap->wifi_enabled && !st->scanning);
    }
    if (st->scan_spinner) {
        if (!st->scanning) gtk_spinner_stop(GTK_SPINNER(st->scan_spinner));
        gtk_widget_set_visible(st->scan_spinner, st->scanning);
    }

    // Current Network card
    ui_clear_box(st->current_card);
    if (snap->wifi_enabled && snap->connected && snap->active_ssid[0]) {
        gtk_widget_set_visible(st->current_sec, TRUE);
        char sub[256] = "Connected";
        if (snap->active_signal > 0) {
            snprintf(sub, sizeof(sub), "Connected • %d%%", snap->active_signal);
        }
        if (snap->active_freq[0]) {
            strncat(sub, " • ", sizeof(sub) - strlen(sub) - 1);
            strncat(sub, snap->active_freq, sizeof(sub) - strlen(sub) - 1);
        }
        if (snap->active_security[0]) {
            strncat(sub, " • ", sizeof(sub) - strlen(sub) - 1);
            strncat(sub, snap->active_security, sizeof(sub) - strlen(sub) - 1);
        }
        if (snap->ip4[0]) {
            strncat(sub, " • ", sizeof(sub) - strlen(sub) - 1);
            strncat(sub, snap->ip4, sizeof(sub) - strlen(sub) - 1);
        }

        GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *btn_det = gtk_button_new_with_label("Details");
        gtk_widget_add_css_class(btn_det, "btn-subtle");
        g_signal_connect(btn_det, "clicked", G_CALLBACK(on_wifi_details_clicked), st);
        gtk_box_append(GTK_BOX(ctrl), btn_det);

        GtkWidget *btn_disc = gtk_button_new_with_label("Disconnect");
        gtk_widget_add_css_class(btn_disc, "btn-destructive");
        g_signal_connect(btn_disc, "clicked", G_CALLBACK(on_wifi_disconnect_clicked), st);
        gtk_box_append(GTK_BOX(ctrl), btn_disc);

        ui_add_row(st->current_card, snap->active_ssid, sub, ctrl,
                   snap->active_signal > 0 ? wifi_signal_icon(snap->active_signal) : "network-wireless-symbolic",
                   "badge-wifi");
    } else {
        gtk_widget_set_visible(st->current_sec, FALSE);
    }

    // Available Networks card
    ui_clear_box(st->avail_card);
    if (!snap->wifi_enabled) {
        ui_add_row(st->avail_card, "Wi-Fi is Turned Off",
                   "Turn on Wi-Fi to view and connect to nearby networks",
                   NULL, "network-wireless-offline-symbolic", "badge-wifi");
    } else if (snap->avail_count == 0) {
        ui_add_row(st->avail_card,
                   st->scanning ? "Scanning for Networks…" : "No Other Wi-Fi Networks Found",
                   st->scanning ? "Searching nearby access points" : "Click Rescan to search again",
                   NULL, "network-wireless-symbolic", "badge-wifi");
    } else {
        for (int i = 0; i < snap->avail_count; i++) {
            const wifi_net_info_t *n = &snap->avail[i];
            bool is_open = (strcmp(n->security, "Open") == 0);
            bool is_busy = (st->busy_ssid[0] && strcmp(st->busy_ssid, n->ssid) == 0);

            char sub[192];
            snprintf(sub, sizeof(sub), "%d%%", n->signal);
            if (n->freq[0]) {
                strncat(sub, " • ", sizeof(sub) - strlen(sub) - 1);
                strncat(sub, n->freq, sizeof(sub) - strlen(sub) - 1);
            }
            strncat(sub, " • ", sizeof(sub) - strlen(sub) - 1);
            strncat(sub, n->security, sizeof(sub) - strlen(sub) - 1);

            GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            if (n->is_saved) {
                GtkWidget *pill = gtk_label_new("Saved");
                gtk_widget_add_css_class(pill, "tag-pill");
                gtk_widget_set_valign(pill, GTK_ALIGN_CENTER);
                gtk_box_append(GTK_BOX(ctrl), pill);

                wifi_row_act_t *pd = g_new0(wifi_row_act_t, 1);
                pd->st = wifi_page_ref(st);
                snprintf(pd->ssid, sizeof(pd->ssid), "%s", n->ssid);
                GtkWidget *btn_pw = gtk_button_new_from_icon_name("dialog-password-symbolic");
                gtk_widget_add_css_class(btn_pw, "btn-subtle");
                gtk_widget_set_tooltip_text(btn_pw, "Connect with New Password");
                gtk_widget_set_sensitive(btn_pw, st->busy_ssid[0] == '\0');
                g_signal_connect_data(btn_pw, "clicked", G_CALLBACK(on_wifi_row_password), pd, free_wifi_row_act, 0);
                gtk_box_append(GTK_BOX(ctrl), btn_pw);
            }

            if (is_busy) {
                GtkWidget *sp = gtk_spinner_new();
                gtk_spinner_start(GTK_SPINNER(sp));
                gtk_box_append(GTK_BOX(ctrl), sp);
            }

            GtkWidget *btn_conn = gtk_button_new_with_label(is_busy ? "Connecting…" : "Connect");
            gtk_widget_add_css_class(btn_conn, n->is_saved ? "btn-subtle" : "btn-primary");
            gtk_widget_set_sensitive(btn_conn, st->busy_ssid[0] == '\0');

            wifi_row_act_t *cd = g_new0(wifi_row_act_t, 1);
            cd->st = wifi_page_ref(st);
            snprintf(cd->ssid, sizeof(cd->ssid), "%s", n->ssid);
            cd->is_saved = n->is_saved;
            cd->is_open = is_open;
            g_signal_connect_data(btn_conn, "clicked", G_CALLBACK(on_wifi_row_connect), cd, free_wifi_row_act, 0);
            gtk_box_append(GTK_BOX(ctrl), btn_conn);

            ui_add_row(st->avail_card, n->ssid, sub, ctrl, wifi_signal_icon(n->signal), "badge-wifi");
        }
    }

    // Saved / Known Networks
    if (st->known_expander && st->known_card) {
        char exp_lbl[64];
        snprintf(exp_lbl, sizeof(exp_lbl), "Saved Networks (%d)", snap->saved_count);
        gtk_expander_set_label(GTK_EXPANDER(st->known_expander), exp_lbl);

        ui_clear_box(st->known_card);
        if (snap->saved_count == 0) {
            ui_add_row(st->known_card, "No Saved Networks", "Connected Wi-Fi profiles appear here",
                       NULL, "network-wireless-symbolic", "badge-wifi");
        } else {
            for (int i = 0; i < snap->saved_count; i++) {
                const char *sname = snap->saved[i];
                bool is_active = snap->connected && strcmp(sname, snap->active_ssid) == 0;

                GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
                if (is_active) {
                    GtkWidget *pill = gtk_label_new("Active");
                    gtk_widget_add_css_class(pill, "connected-pill");
                    gtk_box_append(GTK_BOX(ctrl), pill);
                }
                GtkWidget *btn_del = gtk_button_new_from_icon_name("user-trash-symbolic");
                gtk_widget_add_css_class(btn_del, "btn-icon-destructive");
                gtk_widget_set_tooltip_text(btn_del, "Forget Network");
                gtk_widget_set_sensitive(btn_del, st->busy_ssid[0] == '\0');
                wifi_row_act_t *fd = g_new0(wifi_row_act_t, 1);
                fd->st = wifi_page_ref(st);
                snprintf(fd->ssid, sizeof(fd->ssid), "%s", sname);
                g_signal_connect_data(btn_del, "clicked", G_CALLBACK(on_wifi_row_forget), fd, free_wifi_row_act, 0);
                gtk_box_append(GTK_BOX(ctrl), btn_del);

                ui_add_row(st->known_card, sname, is_active ? "Currently connected" : "Saved Wi-Fi profile",
                           ctrl, "network-wireless-encrypted-symbolic", "badge-wifi");
            }
        }
    }
}

static void on_wifi_page_destroy(GtkWidget *w, gpointer ud) {
    (void)w;
    wifi_page_t *st = (wifi_page_t *)ud;
    if (!st) return;
    st->alive = false;
    if (st->banner_timer_id > 0) {
        g_source_remove(st->banner_timer_id);
        st->banner_timer_id = 0;
    }
    wifi_page_unref(st);
}

GtkWidget *build_page_wifi(void) {
    GtkWidget *page = ui_page_container("Wi-Fi", "Connect to wireless networks, view connection details, and manage saved networks.");

    wifi_page_t *st = g_new0(wifi_page_t, 1);
    st->refcnt = 1;
    st->alive = true;
    st->page = page;
    g_signal_connect(page, "destroy", G_CALLBACK(on_wifi_page_destroy), st);

    st->banner = ui_make_banner(page, &st->banner_lbl);

    // 1. Power Card
    GtkWidget *c_pwr = ui_card(page, NULL);
    GtkWidget *pwr_ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    st->state_pill = gtk_label_new("Checking…");
    gtk_widget_add_css_class(st->state_pill, "disconnected-pill");
    gtk_widget_set_valign(st->state_pill, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(pwr_ctrl), st->state_pill);

    st->sw_power = gtk_switch_new();
    g_signal_connect(st->sw_power, "notify::active", G_CALLBACK(on_wifi_power_notify), st);
    gtk_box_append(GTK_BOX(pwr_ctrl), st->sw_power);
    ui_add_row(c_pwr, "Wi-Fi", "Enable or disable wireless networking", pwr_ctrl, "network-wireless-symbolic", "badge-wifi");

    GtkWidget *btn_hidden = gtk_button_new_with_label("Join Other…");
    gtk_widget_add_css_class(btn_hidden, "btn-subtle");
    g_signal_connect(btn_hidden, "clicked", G_CALLBACK(on_wifi_join_hidden_clicked), st);
    ui_add_row(c_pwr, "Other Network", "Connect to a hidden SSID or custom network", btn_hidden,
               "network-wireless-encrypted-symbolic", "badge-wifi");

    // 2. Current Network Section
    st->current_sec = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(page), st->current_sec);
    st->current_card = ui_card(st->current_sec, "CURRENT NETWORK");
    gtk_widget_set_visible(st->current_sec, FALSE);

    // 3. Available Networks Section
    GtkWidget *avail_hdr_actions = NULL;
    ui_section_header_with_actions(page, "AVAILABLE NETWORKS", &avail_hdr_actions);

    st->scan_spinner = gtk_spinner_new();
    gtk_widget_set_visible(st->scan_spinner, FALSE);
    gtk_box_append(GTK_BOX(avail_hdr_actions), st->scan_spinner);

    st->scan_btn = gtk_button_new_with_label("Rescan");
    gtk_widget_add_css_class(st->scan_btn, "btn-subtle");
    g_signal_connect(st->scan_btn, "clicked", G_CALLBACK(on_wifi_rescan_clicked), st);
    gtk_box_append(GTK_BOX(avail_hdr_actions), st->scan_btn);

    st->avail_card = ui_card(page, NULL);
    ui_add_row(st->avail_card, "Loading Wi-Fi Networks…", "Reading nearby access points",
               NULL, "network-wireless-symbolic", "badge-wifi");

    // 4. Saved Networks Collapsible Section
    st->known_expander = gtk_expander_new("Saved Networks");
    gtk_widget_set_margin_top(st->known_expander, 8);
    st->known_card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(st->known_card, "card");
    gtk_expander_set_child(GTK_EXPANDER(st->known_expander), st->known_card);
    gtk_box_append(GTK_BOX(page), st->known_expander);

    // Immediate cached list + background rescan
    wifi_refresh_async(st, false);
    wifi_refresh_async(st, true);

    return page;
}

// -------------------------------------------------------------
// PAGE: BLUETOOTH
// -------------------------------------------------------------

#define MAX_BT_DEVS 24

typedef struct {
    char mac[32];
    char name[128];
    char icon[64];
    bool paired;
    bool connected;
    bool trusted;
    int battery; // -1 if unknown
} bt_dev_info_t;

typedef struct {
    bool powered;
    bool discoverable;
    char alias[128];
    char ctrl_mac[32];
    bt_dev_info_t paired[MAX_BT_DEVS];
    int paired_count;
    bt_dev_info_t nearby[MAX_BT_DEVS];
    int nearby_count;
    char cards_json[32768];
} bt_snapshot_t;

typedef struct {
    gint refcnt;
    bool alive;
    bool syncing;
    bool scanning;
    char busy_mac[32];
    char busy_action[24];
    bt_snapshot_t *last_snap;

    GSubprocess *scan_proc;
    guint scan_poll_id;
    guint scan_stop_id;
    guint banner_timer_id;

    GtkWidget *page;
    GtkWidget *banner;
    GtkWidget *banner_lbl;
    GtkWidget *sw_power;
    GtkWidget *sw_disc;
    GtkWidget *adapter_sub_lbl;
    GtkWidget *power_pill;
    GtkWidget *my_card;
    GtkWidget *nearby_sec;
    GtkWidget *nearby_card;
    GtkWidget *scan_btn;
    GtkWidget *scan_spinner;
    GtkWidget *codecs_card;
} bt_page_t;

static bt_page_t *bt_page_ref(bt_page_t *st) {
    if (st) g_atomic_int_inc(&st->refcnt);
    return st;
}

static void bt_page_unref(bt_page_t *st) {
    if (!st) return;
    if (g_atomic_int_dec_and_test(&st->refcnt)) {
        g_free(st->last_snap);
        g_free(st);
    }
}

static gboolean on_bt_banner_timeout(gpointer ud) {
    bt_page_t *st = (bt_page_t *)ud;
    if (!st) return G_SOURCE_REMOVE;
    st->banner_timer_id = 0;
    if (st->alive && st->banner) {
        gtk_widget_set_visible(st->banner, FALSE);
    }
    return G_SOURCE_REMOVE;
}

static void bt_show_banner(bt_page_t *st, const char *msg, bool is_err) {
    if (!st || !st->alive) return;
    ui_set_banner_text(st->banner, st->banner_lbl, &st->banner_timer_id,
                       msg, is_err, on_bt_banner_timeout, st);
}

static void bt_strip_ansi(char *s) {
    if (!s) return;
    char *dst = s;
    for (const char *src = s; *src; src++) {
        if ((unsigned char)*src == 0x1b && *(src + 1) == '[') {
            src += 2;
            while (*src && !((*src >= '@' && *src <= '~'))) src++;
            if (!*src) break;
            continue;
        }
        *dst++ = *src;
    }
    *dst = '\0';
}

static bool bt_is_raw_mac_name(const char *name, const char *mac) {
    if (!name || !*name || !mac || !*mac) return true;
    char a[32] = "", b[32] = "";
    int ai = 0, bi = 0;
    for (const char *p = name; *p && ai < 31; p++) {
        if (*p != ':' && *p != '-' && *p != ' ') a[ai++] = (char)g_ascii_toupper(*p);
    }
    for (const char *p = mac; *p && bi < 31; p++) {
        if (*p != ':' && *p != '-' && *p != ' ') b[bi++] = (char)g_ascii_toupper(*p);
    }
    return ai > 0 && strcmp(a, b) == 0;
}

static const char *bt_device_icon(const char *icon_prop) {
    if (!icon_prop || !*icon_prop) return "bluetooth-symbolic";
    if (strstr(icon_prop, "headset") || strstr(icon_prop, "headphone")) return "audio-headphones-symbolic";
    if (strstr(icon_prop, "audio") || strstr(icon_prop, "speaker")) return "audio-speakers-symbolic";
    if (strstr(icon_prop, "mouse")) return "input-mouse-symbolic";
    if (strstr(icon_prop, "keyboard")) return "input-keyboard-symbolic";
    if (strstr(icon_prop, "gaming")) return "input-gaming-symbolic";
    if (strstr(icon_prop, "phone")) return "phone-symbolic";
    if (strstr(icon_prop, "computer")) return "computer-symbolic";
    return "bluetooth-symbolic";
}

static void bt_parse_device_info(bt_dev_info_t *d) {
    if (!d || !d->mac[0]) return;
    d->battery = -1;
    char info[4096] = "";
    const char *argv[] = { "bluetoothctl", "info", d->mac, NULL };
    if (!run_argv_capture(argv, info, sizeof(info), NULL, 0)) return;
    bt_strip_ansi(info);

    d->connected = (strstr(info, "Connected: yes") != NULL);
    d->trusted = (strstr(info, "Trusted: yes") != NULL);
    if (strstr(info, "Paired: yes") != NULL) d->paired = true;

    const char *ic = strstr(info, "Icon:");
    if (ic) {
        ic += 5;
        while (*ic == ' ' || *ic == '\t') ic++;
        int k = 0;
        while (ic[k] && ic[k] != '\n' && ic[k] != '\r' && k < (int)sizeof(d->icon) - 1) {
            d->icon[k] = ic[k];
            k++;
        }
        d->icon[k] = '\0';
    }

    const char *bat = strstr(info, "Battery Percentage:");
    if (bat) {
        const char *lp = strchr(bat, '(');
        if (lp) {
            int pct = atoi(lp + 1);
            if (pct >= 0 && pct <= 100) d->battery = pct;
        }
    }
}

static int cmp_bt_paired(const void *a, const void *b) {
    const bt_dev_info_t *da = (const bt_dev_info_t *)a;
    const bt_dev_info_t *db = (const bt_dev_info_t *)b;
    if (da->connected != db->connected) return db->connected - da->connected;
    return g_ascii_strcasecmp(da->name, db->name);
}

static bt_snapshot_t *bt_fetch_snapshot(void) {
    bt_snapshot_t *snap = g_new0(bt_snapshot_t, 1);

    char out[8192] = "";
    const char *show_argv[] = { "bluetoothctl", "show", NULL };
    if (run_argv_capture(show_argv, out, sizeof(out), NULL, 0)) {
        bt_strip_ansi(out);
        snap->powered = (strstr(out, "Powered: yes") != NULL);
        snap->discoverable = (strstr(out, "Discoverable: yes") != NULL);

        const char *cp = strstr(out, "Controller ");
        if (cp) {
            sscanf(cp + 11, "%31s", snap->ctrl_mac);
        }
        const char *ap = strstr(out, "Alias:");
        if (!ap) ap = strstr(out, "Name:");
        if (ap) {
            ap = strchr(ap, ':') + 1;
            while (*ap == ' ' || *ap == '\t') ap++;
            int k = 0;
            while (ap[k] && ap[k] != '\n' && ap[k] != '\r' && k < (int)sizeof(snap->alias) - 1) {
                snap->alias[k] = ap[k];
                k++;
            }
            snap->alias[k] = '\0';
        }
    }

    // 1. Paired devices
    const char *paired_argv[] = { "bluetoothctl", "devices", "Paired", NULL };
    if (run_argv_capture(paired_argv, out, sizeof(out), NULL, 0)) {
        bt_strip_ansi(out);
        char *saveptr = NULL;
        for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            if (strncmp(line, "Device ", 7) != 0) continue;
            if (snap->paired_count >= MAX_BT_DEVS) break;
            char mac[32] = "", name[128] = "";
            if (sscanf(line + 7, "%31s %127[^\n]", mac, name) >= 1 && mac[0]) {
                bt_dev_info_t *d = &snap->paired[snap->paired_count];
                snprintf(d->mac, sizeof(d->mac), "%s", mac);
                snprintf(d->name, sizeof(d->name), "%s", name[0] ? name : mac);
                d->paired = true;
                bt_parse_device_info(d);
                snap->paired_count++;
            }
        }
        if (snap->paired_count > 1) {
            qsort(snap->paired, (size_t)snap->paired_count, sizeof(bt_dev_info_t), cmp_bt_paired);
        }
    }

    // 2. Nearby unpaired devices
    if (snap->powered) {
        const char *all_argv[] = { "bluetoothctl", "devices", NULL };
        if (run_argv_capture(all_argv, out, sizeof(out), NULL, 0)) {
            bt_strip_ansi(out);
            char *saveptr = NULL;
            for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
                if (strncmp(line, "Device ", 7) != 0) continue;
                char mac[32] = "", name[128] = "";
                if (sscanf(line + 7, "%31s %127[^\n]", mac, name) < 1 || !mac[0]) continue;

                bool already = false;
                for (int i = 0; i < snap->paired_count; i++) {
                    if (strcasecmp(snap->paired[i].mac, mac) == 0) {
                        already = true;
                        break;
                    }
                }
                if (already || bt_is_raw_mac_name(name, mac)) continue;

                if (snap->nearby_count < MAX_BT_DEVS) {
                    bt_dev_info_t *d = &snap->nearby[snap->nearby_count++];
                    snprintf(d->mac, sizeof(d->mac), "%s", mac);
                    snprintf(d->name, sizeof(d->name), "%s", name);
                    d->battery = -1;
                    if (snap->nearby_count <= 12) bt_parse_device_info(d);
                }
            }
        }
    }

    // 3. PipeWire/PulseAudio BlueZ cards JSON for codec switching
    const char *pactl_argv[] = { "pactl", "-f", "json", "list", "cards", NULL };
    run_argv_capture(pactl_argv, snap->cards_json, sizeof(snap->cards_json), NULL, 0);

    return snap;
}

static void bt_apply_snapshot(bt_page_t *st, bt_snapshot_t *snap);
static void bt_refresh_async(bt_page_t *st);

typedef struct {
    bt_page_t *st;
    bt_snapshot_t *snap;
} bt_refresh_task_t;

static gboolean bt_refresh_idle(gpointer ud) {
    bt_refresh_task_t *t = (bt_refresh_task_t *)ud;
    if (t->st && t->st->alive) {
        bt_apply_snapshot(t->st, t->snap);
    } else {
        g_free(t->snap);
    }
    bt_page_unref(t->st);
    g_free(t);
    return G_SOURCE_REMOVE;
}

static gpointer bt_refresh_worker(gpointer ud) {
    bt_refresh_task_t *t = (bt_refresh_task_t *)ud;
    t->snap = bt_fetch_snapshot();
    g_idle_add(bt_refresh_idle, t);
    return NULL;
}

static void bt_refresh_async(bt_page_t *st) {
    if (!st || !st->alive) return;
    bt_refresh_task_t *t = g_new0(bt_refresh_task_t, 1);
    t->st = bt_page_ref(st);
    g_thread_new("bt-refresh", bt_refresh_worker, t);
}

static void bt_stop_scan_internal(bt_page_t *st, bool run_scan_off) {
    if (!st) return;
    st->scanning = false;
    if (st->scan_poll_id > 0) {
        g_source_remove(st->scan_poll_id);
        st->scan_poll_id = 0;
    }
    if (st->scan_stop_id > 0) {
        g_source_remove(st->scan_stop_id);
        st->scan_stop_id = 0;
    }
    if (st->scan_proc) {
        g_subprocess_force_exit(st->scan_proc);
        g_clear_object(&st->scan_proc);
    }
    if (run_scan_off) {
        run_cmd_async("bluetoothctl scan off >/dev/null 2>&1");
    }
    if (st->alive) {
        if (st->scan_btn) gtk_button_set_label(GTK_BUTTON(st->scan_btn), "Scan");
        if (st->scan_spinner) {
            gtk_spinner_stop(GTK_SPINNER(st->scan_spinner));
            gtk_widget_set_visible(st->scan_spinner, FALSE);
        }
    }
}

static gboolean on_bt_scan_poll(gpointer ud) {
    bt_page_t *st = (bt_page_t *)ud;
    if (!st || !st->alive || !st->scanning) return G_SOURCE_REMOVE;
    bt_refresh_async(st);
    return G_SOURCE_CONTINUE;
}

static gboolean on_bt_scan_timeout(gpointer ud) {
    bt_page_t *st = (bt_page_t *)ud;
    if (!st) return G_SOURCE_REMOVE;
    st->scan_stop_id = 0;
    bt_stop_scan_internal(st, false);
    if (st->alive) bt_refresh_async(st);
    return G_SOURCE_REMOVE;
}

static void bt_start_scan(bt_page_t *st) {
    if (!st || !st->alive || st->scanning) return;
    run_cmd_async("bluetoothctl pairable on >/dev/null 2>&1");

    GError *err = NULL;
    st->scan_proc = g_subprocess_new(
        G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE,
        &err, "bluetoothctl", "--timeout", "15", "scan", "on", NULL);
    if (err) {
        bt_show_banner(st, err->message, true);
        g_error_free(err);
        return;
    }

    st->scanning = true;
    if (st->scan_btn) gtk_button_set_label(GTK_BUTTON(st->scan_btn), "Stop");
    if (st->scan_spinner) {
        gtk_widget_set_visible(st->scan_spinner, TRUE);
        gtk_spinner_start(GTK_SPINNER(st->scan_spinner));
    }
    st->scan_poll_id = g_timeout_add(1800, on_bt_scan_poll, st);
    st->scan_stop_id = g_timeout_add(15500, on_bt_scan_timeout, st);
    bt_refresh_async(st);
}

typedef enum {
    BT_ACT_POWER = 0,
    BT_ACT_DISC,
    BT_ACT_CONNECT,
    BT_ACT_DISCONNECT,
    BT_ACT_PAIR,
    BT_ACT_REMOVE
} bt_act_kind_t;

typedef struct {
    bt_page_t *st;
    bt_act_kind_t kind;
    bool flag;
    char mac[32];
    char name[128];
    bool ok;
    char err[256];
    bt_snapshot_t *snap;
} bt_act_task_t;

static gboolean bt_act_idle(gpointer ud) {
    bt_act_task_t *t = (bt_act_task_t *)ud;
    bt_page_t *st = t->st;
    if (st && st->alive) {
        st->busy_mac[0] = '\0';
        st->busy_action[0] = '\0';
        if (t->snap) {
            bt_apply_snapshot(st, t->snap);
            t->snap = NULL;
        }
        if (!t->ok) {
            bt_show_banner(st, t->err[0] ? t->err : "Bluetooth operation failed.", true);
        } else if (t->kind == BT_ACT_CONNECT) {
            char msg[192];
            snprintf(msg, sizeof(msg), "Connected to %s", t->name[0] ? t->name : t->mac);
            bt_show_banner(st, msg, false);
        } else if (t->kind == BT_ACT_PAIR) {
            char msg[192];
            snprintf(msg, sizeof(msg), "Paired %s", t->name[0] ? t->name : t->mac);
            bt_show_banner(st, msg, false);
        } else if (t->kind == BT_ACT_REMOVE) {
            char msg[192];
            snprintf(msg, sizeof(msg), "Removed %s", t->name[0] ? t->name : t->mac);
            bt_show_banner(st, msg, false);
        }
    }
    g_free(t->snap);
    bt_page_unref(st);
    g_free(t);
    return G_SOURCE_REMOVE;
}

static gpointer bt_act_worker(gpointer ud) {
    bt_act_task_t *t = (bt_act_task_t *)ud;
    char out[2048] = "";

    switch (t->kind) {
    case BT_ACT_POWER: {
        if (t->flag) {
            const char *rf_argv[] = { "rfkill", "unblock", "bluetooth", NULL };
            if (run_argv_capture(rf_argv, NULL, 0, NULL, 0)) {
                g_usleep(250000);
            }
        }
        const char *argv[] = { "bluetoothctl", "power", t->flag ? "on" : "off", NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        if (t->flag && !t->ok) {
            g_usleep(450000);
            out[0] = '\0';
            t->err[0] = '\0';
            t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        }
        if (!t->ok && !t->err[0] && out[0]) {
            bt_strip_ansi(out);
            snprintf(t->err, sizeof(t->err), "%s", out);
        }
        if (t->flag && t->ok) g_usleep(300000);
        break;
    }
    case BT_ACT_DISC: {
        if (t->flag) {
            const char *p_argv[] = { "bluetoothctl", "pairable", "on", NULL };
            run_argv_capture(p_argv, NULL, 0, NULL, 0);
        }
        const char *argv[] = { "bluetoothctl", "discoverable", t->flag ? "on" : "off", NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    case BT_ACT_CONNECT: {
        const char *argv[] = { "bluetoothctl", "--timeout", "12", "connect", t->mac, NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        if (!t->ok && !t->err[0] && out[0]) {
            bt_strip_ansi(out);
            snprintf(t->err, sizeof(t->err), "%s", out);
        }
        if (t->ok) g_usleep(350000); // Give PipeWire a moment to bring up bluez_card
        break;
    }
    case BT_ACT_DISCONNECT: {
        const char *argv[] = { "bluetoothctl", "--timeout", "8", "disconnect", t->mac, NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    case BT_ACT_PAIR: {
        const char *pon_argv[] = { "bluetoothctl", "pairable", "on", NULL };
        run_argv_capture(pon_argv, NULL, 0, NULL, 0);
        const char *pair_argv[] = {
            "bluetoothctl", "--agent", "NoInputNoOutput", "--timeout", "15", "pair", t->mac, NULL
        };
        t->ok = run_argv_capture(pair_argv, out, sizeof(out), t->err, sizeof(t->err));
        if (!t->ok && !t->err[0] && out[0]) {
            bt_strip_ansi(out);
            snprintf(t->err, sizeof(t->err), "%s", out);
        }
        if (t->ok) {
            const char *trust_argv[] = { "bluetoothctl", "trust", t->mac, NULL };
            run_argv_capture(trust_argv, NULL, 0, NULL, 0);
            const char *conn_argv[] = { "bluetoothctl", "--timeout", "12", "connect", t->mac, NULL };
            run_argv_capture(conn_argv, NULL, 0, NULL, 0);
            g_usleep(350000);
        }
        break;
    }
    case BT_ACT_REMOVE: {
        const char *argv[] = { "bluetoothctl", "--timeout", "8", "remove", t->mac, NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    }

    t->snap = bt_fetch_snapshot();
    g_idle_add(bt_act_idle, t);
    return NULL;
}

static void bt_start_action(bt_page_t *st, bt_act_task_t *t, const char *action_lbl) {
    t->st = bt_page_ref(st);
    if (t->mac[0]) {
        snprintf(st->busy_mac, sizeof(st->busy_mac), "%s", t->mac);
        snprintf(st->busy_action, sizeof(st->busy_action), "%s", action_lbl ? action_lbl : "Working…");
    }
    if (st->last_snap) {
        bt_snapshot_t *dup = g_memdup2(st->last_snap, sizeof(bt_snapshot_t));
        bt_apply_snapshot(st, dup);
    }
    g_thread_new("bt-act", bt_act_worker, t);
}

typedef struct {
    bt_page_t *st;
    char mac[32];
    char name[128];
} bt_dev_cb_t;

static void free_bt_dev_cb(gpointer ud, GClosure *closure) {
    (void)closure;
    bt_dev_cb_t *d = (bt_dev_cb_t *)ud;
    if (!d) return;
    bt_page_unref(d->st);
    g_free(d);
}

static void on_bt_power_notify(GObject *obj, GParamSpec *pspec, gpointer ud) {
    (void)pspec;
    bt_page_t *st = (bt_page_t *)ud;
    if (!st || !st->alive || st->syncing) return;
    bool active = gtk_switch_get_active(GTK_SWITCH(obj));
    if (!active && st->scanning) bt_stop_scan_internal(st, false);

    bt_act_task_t *t = g_new0(bt_act_task_t, 1);
    t->kind = BT_ACT_POWER;
    t->flag = active;
    bt_start_action(st, t, NULL);
}

static void on_bt_disc_notify(GObject *obj, GParamSpec *pspec, gpointer ud) {
    (void)pspec;
    bt_page_t *st = (bt_page_t *)ud;
    if (!st || !st->alive || st->syncing) return;
    bool active = gtk_switch_get_active(GTK_SWITCH(obj));

    bt_act_task_t *t = g_new0(bt_act_task_t, 1);
    t->kind = BT_ACT_DISC;
    t->flag = active;
    bt_start_action(st, t, NULL);
}

static void on_bt_scan_btn(GtkButton *btn, gpointer ud) {
    (void)btn;
    bt_page_t *st = (bt_page_t *)ud;
    if (!st || !st->alive) return;
    if (st->scanning) {
        bt_stop_scan_internal(st, true);
        bt_refresh_async(st);
    } else {
        bt_start_scan(st);
    }
}

static void on_bt_dev_connect(GtkButton *btn, gpointer ud) {
    (void)btn;
    bt_dev_cb_t *d = (bt_dev_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_mac[0]) return;
    bt_act_task_t *t = g_new0(bt_act_task_t, 1);
    t->kind = BT_ACT_CONNECT;
    snprintf(t->mac, sizeof(t->mac), "%s", d->mac);
    snprintf(t->name, sizeof(t->name), "%s", d->name);
    bt_start_action(d->st, t, "Connecting…");
}

static void on_bt_dev_disconnect(GtkButton *btn, gpointer ud) {
    (void)btn;
    bt_dev_cb_t *d = (bt_dev_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_mac[0]) return;
    bt_act_task_t *t = g_new0(bt_act_task_t, 1);
    t->kind = BT_ACT_DISCONNECT;
    snprintf(t->mac, sizeof(t->mac), "%s", d->mac);
    snprintf(t->name, sizeof(t->name), "%s", d->name);
    bt_start_action(d->st, t, "Disconnecting…");
}

static void on_bt_dev_remove(GtkButton *btn, gpointer ud) {
    (void)btn;
    bt_dev_cb_t *d = (bt_dev_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_mac[0]) return;
    bt_act_task_t *t = g_new0(bt_act_task_t, 1);
    t->kind = BT_ACT_REMOVE;
    snprintf(t->mac, sizeof(t->mac), "%s", d->mac);
    snprintf(t->name, sizeof(t->name), "%s", d->name);
    bt_start_action(d->st, t, "Removing…");
}

static void on_bt_dev_pair(GtkButton *btn, gpointer ud) {
    (void)btn;
    bt_dev_cb_t *d = (bt_dev_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_mac[0]) return;
    bt_act_task_t *t = g_new0(bt_act_task_t, 1);
    t->kind = BT_ACT_PAIR;
    snprintf(t->mac, sizeof(t->mac), "%s", d->mac);
    snprintf(t->name, sizeof(t->name), "%s", d->name);
    bt_start_action(d->st, t, "Pairing…");
}

static bt_dev_cb_t *make_bt_dev_cb(bt_page_t *st, const bt_dev_info_t *dev) {
    bt_dev_cb_t *d = g_new0(bt_dev_cb_t, 1);
    d->st = bt_page_ref(st);
    snprintf(d->mac, sizeof(d->mac), "%s", dev->mac);
    snprintf(d->name, sizeof(d->name), "%s", dev->name);
    return d;
}

typedef struct {
    char *card;
    char *dev_name;
    char **profiles;
    char **labels;
    int count;
} bt_codec_ui_t;

static void free_bt_codec_ui(gpointer data) {
    bt_codec_ui_t *s = (bt_codec_ui_t *)data;
    if (!s) return;
    g_free(s->card);
    g_free(s->dev_name);
    for (int i = 0; i < s->count; i++) {
        g_free(s->profiles[i]);
        g_free(s->labels[i]);
    }
    g_free(s->profiles);
    g_free(s->labels);
    g_free(s);
}

static void on_bt_codec_selected(int idx, gpointer ud) {
    bt_codec_ui_t *s = (bt_codec_ui_t *)ud;
    if (!s || idx < 0 || idx >= s->count) return;
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "pactl set-card-profile \"%s\" \"%s\" 2>/dev/null",
             s->card, s->profiles[idx]);
    run_cmd_async(cmd);
    if (g_status_label) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Codec for %s set to %s", s->dev_name, s->labels[idx]);
        gtk_label_set_text(GTK_LABEL(g_status_label), msg);
    }
}

static void bt_populate_codecs(GtkWidget *card_box, const char *cards_buf) {
    ui_clear_box(card_box);
    int codec_dev_count = 0;
    if (cards_buf && cards_buf[0]) {
        struct json_object *root = json_tokener_parse(cards_buf);
        if (root && json_object_is_type(root, json_type_array)) {
            int len = json_object_array_length(root);
            for (int i = 0; i < len; i++) {
                struct json_object *card = json_object_array_get_idx(root, i);
                struct json_object *jname = NULL, *jactive = NULL, *jprofiles = NULL, *jprops = NULL;
                if (!json_object_object_get_ex(card, "name", &jname)) continue;
                const char *cname = json_object_get_string(jname);
                if (!cname || strncmp(cname, "bluez_card.", 11) != 0) continue;
                if (!json_object_object_get_ex(card, "profiles", &jprofiles) ||
                    !json_object_is_type(jprofiles, json_type_object)) continue;

                const char *active_prof = json_object_object_get_ex(card, "active_profile", &jactive)
                                          ? json_object_get_string(jactive) : "";

                const char *prof_names[16];
                const char *prof_labels[16];
                char label_bufs[16][48];
                int pcnt = 0;
                int sel = 0;

                json_object_object_foreach(jprofiles, key, val) {
                    if (!key || strcmp(key, "off") == 0) continue;
                    struct json_object *javail = NULL;
                    if (json_object_is_type(val, json_type_object) &&
                        json_object_object_get_ex(val, "available", &javail)) {
                        const char *av = json_object_get_string(javail);
                        if (av && strcmp(av, "no") == 0) continue;
                    }
                    if (pcnt < 15) {
                        prof_names[pcnt] = key;
                        if (strcmp(key, "a2dp-sink-ldac") == 0) snprintf(label_bufs[pcnt], 48, "LDAC (High Quality)");
                        else if (strcmp(key, "a2dp-sink-aptx_hd") == 0) snprintf(label_bufs[pcnt], 48, "aptX HD");
                        else if (strcmp(key, "a2dp-sink-aptx_ll") == 0) snprintf(label_bufs[pcnt], 48, "aptX Low Latency");
                        else if (strcmp(key, "a2dp-sink-aptx") == 0) snprintf(label_bufs[pcnt], 48, "aptX");
                        else if (strcmp(key, "a2dp-sink-aac") == 0) snprintf(label_bufs[pcnt], 48, "AAC");
                        else if (strcmp(key, "a2dp-sink-sbc_xq") == 0) snprintf(label_bufs[pcnt], 48, "SBC-XQ");
                        else if (strcmp(key, "a2dp-sink-sbc") == 0) snprintf(label_bufs[pcnt], 48, "SBC");
                        else if (strcmp(key, "a2dp-sink") == 0) snprintf(label_bufs[pcnt], 48, "A2DP (Default)");
                        else if (strcmp(key, "a2dp-auto-prefer-quality") == 0) snprintf(label_bufs[pcnt], 48, "Auto (Prefer Quality)");
                        else if (strcmp(key, "a2dp-auto-prefer-latency") == 0) snprintf(label_bufs[pcnt], 48, "Auto (Low Latency)");
                        else if (strncmp(key, "a2dp-sink-opus", 14) == 0) snprintf(label_bufs[pcnt], 48, "Opus");
                        else if (strcmp(key, "headset-head-unit-cvsd") == 0) snprintf(label_bufs[pcnt], 48, "HFP / Mic (CVSD)");
                        else if (strcmp(key, "headset-head-unit-msbc") == 0) snprintf(label_bufs[pcnt], 48, "HFP / Mic (mSBC)");
                        else if (strcmp(key, "headset-head-unit") == 0) snprintf(label_bufs[pcnt], 48, "HFP / Mic");
                        else snprintf(label_bufs[pcnt], 48, "%s", key);
                        prof_labels[pcnt] = label_bufs[pcnt];
                        if (active_prof && strcmp(key, active_prof) == 0) sel = pcnt;
                        pcnt++;
                    }
                }

                if (pcnt > 1) {
                    const char *dev_title = cname + 11;
                    if (json_object_object_get_ex(card, "properties", &jprops) &&
                        json_object_is_type(jprops, json_type_object)) {
                        struct json_object *jdesc = NULL;
                        if (json_object_object_get_ex(jprops, "device.description", &jdesc) ||
                            json_object_object_get_ex(jprops, "api.bluez5.name", &jdesc)) {
                            const char *dn = json_object_get_string(jdesc);
                            if (dn && dn[0]) dev_title = dn;
                        }
                    }

                    bt_codec_ui_t *st = g_new0(bt_codec_ui_t, 1);
                    st->card = g_strdup(cname);
                    st->dev_name = g_strdup(dev_title);
                    st->count = pcnt;
                    st->profiles = g_new0(char *, pcnt);
                    st->labels = g_new0(char *, pcnt);
                    for (int p = 0; p < pcnt; p++) {
                        st->profiles[p] = g_strdup(prof_names[p]);
                        st->labels[p] = g_strdup(prof_labels[p]);
                    }
                    prof_labels[pcnt] = NULL;

                    GtkWidget *dd = ui_dropdown(prof_labels, pcnt, sel, on_bt_codec_selected, st);
                    g_signal_connect_swapped(dd, "destroy", G_CALLBACK(free_bt_codec_ui), st);
                    ui_add_row(card_box, dev_title, "Select Bluetooth audio codec / profile", dd,
                               "audio-headphones-symbolic", "badge-bluetooth");
                    codec_dev_count++;
                }
            }
            json_object_put(root);
        } else if (root) {
            json_object_put(root);
        }
    }
    if (codec_dev_count == 0) {
        ui_add_row(card_box, "No Bluetooth Audio Devices",
                   "Connect headphones or a speaker to switch codecs (LDAC, aptX, AAC, SBC)",
                   NULL, "audio-headphones-symbolic", "badge-bluetooth");
    }
}

static void bt_apply_snapshot(bt_page_t *st, bt_snapshot_t *snap) {
    if (!st || !st->alive || !snap) {
        g_free(snap);
        return;
    }

    g_free(st->last_snap);
    st->last_snap = snap;

    st->syncing = true;
    gtk_switch_set_active(GTK_SWITCH(st->sw_power), snap->powered);
    gtk_switch_set_active(GTK_SWITCH(st->sw_disc), snap->discoverable && snap->powered);
    gtk_widget_set_sensitive(st->sw_disc, snap->powered);
    st->syncing = false;

    if (st->adapter_sub_lbl) {
        char sub[192];
        if (!snap->ctrl_mac[0]) {
            snprintf(sub, sizeof(sub), "No Bluetooth adapter found");
        } else if (snap->powered) {
            snprintf(sub, sizeof(sub), "Discoverable as \"%s\" (%s)",
                     snap->alias[0] ? snap->alias : "This Computer", snap->ctrl_mac);
        } else {
            snprintf(sub, sizeof(sub), "Bluetooth radio is turned off (%s)", snap->ctrl_mac);
        }
        gtk_label_set_text(GTK_LABEL(st->adapter_sub_lbl), sub);
    }

    if (st->power_pill) {
        gtk_widget_remove_css_class(st->power_pill, "connected-pill");
        gtk_widget_remove_css_class(st->power_pill, "disconnected-pill");
        gtk_label_set_text(GTK_LABEL(st->power_pill), snap->powered ? "On" : "Off");
        gtk_widget_add_css_class(st->power_pill, snap->powered ? "connected-pill" : "disconnected-pill");
    }

    if (st->scan_btn) gtk_widget_set_sensitive(st->scan_btn, snap->powered);

    // MY DEVICES
    ui_clear_box(st->my_card);
    if (!snap->powered) {
        ui_add_row(st->my_card, "Bluetooth is Turned Off",
                   "Turn on Bluetooth to connect to paired devices",
                   NULL, "bluetooth-disabled-symbolic", "badge-bluetooth");
    } else if (snap->paired_count == 0) {
        ui_add_row(st->my_card, "No Paired Devices",
                   "Scan for nearby devices below to pair an accessory",
                   NULL, "bluetooth-symbolic", "badge-bluetooth");
    } else {
        for (int i = 0; i < snap->paired_count; i++) {
            const bt_dev_info_t *dev = &snap->paired[i];
            bool is_busy = (st->busy_mac[0] && strcmp(st->busy_mac, dev->mac) == 0);

            char sub[128];
            if (dev->connected && dev->battery >= 0) {
                snprintf(sub, sizeof(sub), "Connected • Battery %d%%", dev->battery);
            } else if (dev->connected) {
                snprintf(sub, sizeof(sub), "Connected • %s", dev->mac);
            } else {
                snprintf(sub, sizeof(sub), "Not Connected • %s", dev->mac);
            }

            GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            if (is_busy) {
                GtkWidget *sp = gtk_spinner_new();
                gtk_spinner_start(GTK_SPINNER(sp));
                gtk_box_append(GTK_BOX(ctrl), sp);
                GtkWidget *b_busy = gtk_button_new_with_label(st->busy_action[0] ? st->busy_action : "Working…");
                gtk_widget_add_css_class(b_busy, "btn-subtle");
                gtk_widget_set_sensitive(b_busy, FALSE);
                gtk_box_append(GTK_BOX(ctrl), b_busy);
            } else {
                if (dev->connected) {
                    GtkWidget *cpill = gtk_label_new("Connected");
                    gtk_widget_add_css_class(cpill, "connected-pill");
                    gtk_widget_set_valign(cpill, GTK_ALIGN_CENTER);
                    gtk_box_append(GTK_BOX(ctrl), cpill);

                    GtkWidget *btn_disc = gtk_button_new_with_label("Disconnect");
                    gtk_widget_add_css_class(btn_disc, "btn-subtle");
                    gtk_widget_set_sensitive(btn_disc, st->busy_mac[0] == '\0');
                    g_signal_connect_data(btn_disc, "clicked", G_CALLBACK(on_bt_dev_disconnect),
                                          make_bt_dev_cb(st, dev), free_bt_dev_cb, 0);
                    gtk_box_append(GTK_BOX(ctrl), btn_disc);
                } else {
                    GtkWidget *btn_conn = gtk_button_new_with_label("Connect");
                    gtk_widget_add_css_class(btn_conn, "btn-primary");
                    gtk_widget_set_sensitive(btn_conn, st->busy_mac[0] == '\0');
                    g_signal_connect_data(btn_conn, "clicked", G_CALLBACK(on_bt_dev_connect),
                                          make_bt_dev_cb(st, dev), free_bt_dev_cb, 0);
                    gtk_box_append(GTK_BOX(ctrl), btn_conn);
                }

                GtkWidget *btn_rem = gtk_button_new_from_icon_name("user-trash-symbolic");
                gtk_widget_add_css_class(btn_rem, "btn-icon-destructive");
                gtk_widget_set_tooltip_text(btn_rem, "Forget Device");
                gtk_widget_set_sensitive(btn_rem, st->busy_mac[0] == '\0');
                g_signal_connect_data(btn_rem, "clicked", G_CALLBACK(on_bt_dev_remove),
                                      make_bt_dev_cb(st, dev), free_bt_dev_cb, 0);
                gtk_box_append(GTK_BOX(ctrl), btn_rem);
            }

            ui_add_row(st->my_card, dev->name, sub, ctrl, bt_device_icon(dev->icon), "badge-bluetooth");
        }
    }

    // NEARBY DEVICES
    ui_clear_box(st->nearby_card);
    gtk_widget_set_visible(st->nearby_sec, snap->powered);
    if (snap->powered) {
        if (snap->nearby_count == 0) {
            ui_add_row(st->nearby_card,
                       st->scanning ? "Scanning for Nearby Devices…" : "No Nearby Devices Shown",
                       st->scanning ? "Put your accessory in pairing mode" : "Click Scan to search for nearby accessories",
                       NULL, "bluetooth-symbolic", "badge-bluetooth");
        } else {
            for (int i = 0; i < snap->nearby_count; i++) {
                const bt_dev_info_t *dev = &snap->nearby[i];
                bool is_busy = (st->busy_mac[0] && strcmp(st->busy_mac, dev->mac) == 0);

                GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
                if (is_busy) {
                    GtkWidget *sp = gtk_spinner_new();
                    gtk_spinner_start(GTK_SPINNER(sp));
                    gtk_box_append(GTK_BOX(ctrl), sp);
                }
                GtkWidget *btn_pair = gtk_button_new_with_label(is_busy ? "Pairing…" : "Pair");
                gtk_widget_add_css_class(btn_pair, is_busy ? "btn-subtle" : "btn-primary");
                gtk_widget_set_sensitive(btn_pair, st->busy_mac[0] == '\0');
                g_signal_connect_data(btn_pair, "clicked", G_CALLBACK(on_bt_dev_pair),
                                      make_bt_dev_cb(st, dev), free_bt_dev_cb, 0);
                gtk_box_append(GTK_BOX(ctrl), btn_pair);

                ui_add_row(st->nearby_card, dev->name, dev->mac, ctrl, bt_device_icon(dev->icon), "badge-bluetooth");
            }
        }
    }

    // AUDIO CODECS
    if (st->codecs_card) {
        bt_populate_codecs(st->codecs_card, snap->cards_json);
    }
}

static void on_bt_page_destroy(GtkWidget *w, gpointer ud) {
    (void)w;
    bt_page_t *st = (bt_page_t *)ud;
    if (!st) return;
    bool was_scanning = st->scanning;
    st->alive = false;
    if (st->banner_timer_id > 0) {
        g_source_remove(st->banner_timer_id);
        st->banner_timer_id = 0;
    }
    bt_stop_scan_internal(st, was_scanning);
    bt_page_unref(st);
}

GtkWidget *build_page_bluetooth(void) {
    GtkWidget *page = ui_page_container("Bluetooth", "Connect wireless headphones, mice, keyboards, and accessories.");

    bt_page_t *st = g_new0(bt_page_t, 1);
    st->refcnt = 1;
    st->alive = true;
    st->page = page;
    g_signal_connect(page, "destroy", G_CALLBACK(on_bt_page_destroy), st);

    st->banner = ui_make_banner(page, &st->banner_lbl);

    // 1. Power & Discoverable card
    GtkWidget *c_pwr = ui_card(page, NULL);
    GtkWidget *pwr_ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    st->power_pill = gtk_label_new("Checking…");
    gtk_widget_add_css_class(st->power_pill, "disconnected-pill");
    gtk_widget_set_valign(st->power_pill, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(pwr_ctrl), st->power_pill);

    st->sw_power = gtk_switch_new();
    g_signal_connect(st->sw_power, "notify::active", G_CALLBACK(on_bt_power_notify), st);
    gtk_box_append(GTK_BOX(pwr_ctrl), st->sw_power);

    GtkWidget *pwr_row = ui_add_row(c_pwr, "Bluetooth", "Checking Bluetooth adapter…",
                                    pwr_ctrl, "bluetooth-symbolic", "badge-bluetooth");
    // Grab the subtitle GtkLabel inside pwr_row so we can update it dynamically
    GtkWidget *badge_child = gtk_widget_get_first_child(pwr_row);
    GtkWidget *lbl_box = badge_child ? gtk_widget_get_next_sibling(badge_child) : NULL;
    GtkWidget *title_lbl = lbl_box ? gtk_widget_get_first_child(lbl_box) : NULL;
    st->adapter_sub_lbl = title_lbl ? gtk_widget_get_next_sibling(title_lbl) : NULL;

    st->sw_disc = gtk_switch_new();
    g_signal_connect(st->sw_disc, "notify::active", G_CALLBACK(on_bt_disc_notify), st);
    ui_add_row(c_pwr, "Discoverable", "Allow other Bluetooth devices to find this computer",
               st->sw_disc, "bluetooth-active-symbolic", "badge-bluetooth");

    // 2. My Devices
    st->my_card = ui_card(page, "MY DEVICES");
    ui_add_row(st->my_card, "Loading Paired Devices…", "Querying Bluetooth controller",
               NULL, "bluetooth-symbolic", "badge-bluetooth");

    // 3. Nearby Devices (with live Scan button + spinner)
    st->nearby_sec = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(page), st->nearby_sec);

    GtkWidget *nearby_actions = NULL;
    ui_section_header_with_actions(st->nearby_sec, "NEARBY DEVICES", &nearby_actions);

    st->scan_spinner = gtk_spinner_new();
    gtk_widget_set_visible(st->scan_spinner, FALSE);
    gtk_box_append(GTK_BOX(nearby_actions), st->scan_spinner);

    st->scan_btn = gtk_button_new_with_label("Scan");
    gtk_widget_add_css_class(st->scan_btn, "btn-subtle");
    g_signal_connect(st->scan_btn, "clicked", G_CALLBACK(on_bt_scan_btn), st);
    gtk_box_append(GTK_BOX(nearby_actions), st->scan_btn);

    st->nearby_card = ui_card(st->nearby_sec, NULL);

    // 4. Audio Codecs
    st->codecs_card = ui_card(page, "AUDIO CODECS");
    bt_populate_codecs(st->codecs_card, NULL);

    bt_refresh_async(st);

    return page;
}

// -------------------------------------------------------------
// PAGE: PRINTERS
// -------------------------------------------------------------

#define MAX_PRINTERS 16
#define MAX_PRINTER_OPTS 5
#define MAX_PRINTER_VALS 24
#define MAX_PRINT_JOBS 24
#define MAX_DISCOVERED_PRINTERS 16

typedef struct {
    char key[64];
    char label[64];
    char values[MAX_PRINTER_VALS][64];
    int value_count;
    int selected_idx;
} printer_opt_t;

typedef struct {
    char name[128];
    char description[128];
    char location[128];
    char uri[256];
    char alerts[128];
    char state_str[64];
    bool is_default;
    bool is_disabled;
    bool is_printing;
    printer_opt_t opts[MAX_PRINTER_OPTS];
    int opt_count;
} printer_info_t;

typedef struct {
    char job_id[128];
    char printer[128];
    char owner[64];
    char detail[128];
} print_job_t;

typedef struct {
    char uri[256];
    char suggested_name[128];
    char kind[32];
} discovered_printer_t;

typedef struct {
    bool cups_running;
    char default_printer[128];
    printer_info_t printers[MAX_PRINTERS];
    int printer_count;
    print_job_t jobs[MAX_PRINT_JOBS];
    int job_count;
    discovered_printer_t discovered[MAX_DISCOVERED_PRINTERS];
    int discovered_count;
} printers_snapshot_t;

typedef struct {
    gint refcnt;
    bool alive;
    bool scanning;
    char busy_printer[128];
    char busy_label[32];
    printers_snapshot_t *last_snap;
    guint banner_timer_id;

    GtkWidget *page;
    GtkWidget *banner;
    GtkWidget *banner_lbl;
    GtkWidget *cups_pill;
    GtkWidget *cups_sub_lbl;
    GtkWidget *btn_cups_start;
    GtkWidget *printers_card;
    GtkWidget *queue_sec;
    GtkWidget *queue_card;
    GtkWidget *discover_card;
    GtkWidget *scan_btn;
    GtkWidget *scan_spinner;
} printers_page_t;

static printers_page_t *printers_page_ref(printers_page_t *st) {
    if (st) g_atomic_int_inc(&st->refcnt);
    return st;
}

static void printers_page_unref(printers_page_t *st) {
    if (!st) return;
    if (g_atomic_int_dec_and_test(&st->refcnt)) {
        g_free(st->last_snap);
        g_free(st);
    }
}

static gboolean on_printers_banner_timeout(gpointer ud) {
    printers_page_t *st = (printers_page_t *)ud;
    if (!st) return G_SOURCE_REMOVE;
    st->banner_timer_id = 0;
    if (st->alive && st->banner) {
        gtk_widget_set_visible(st->banner, FALSE);
    }
    return G_SOURCE_REMOVE;
}

static void printers_show_banner(printers_page_t *st, const char *msg, bool is_err) {
    if (!st || !st->alive) return;
    ui_set_banner_text(st->banner, st->banner_lbl, &st->banner_timer_id,
                       msg, is_err, on_printers_banner_timeout, st);
}

static bool run_cups_admin_argv(const char *const *argv, char *out, size_t out_sz, char *err, size_t err_sz) {
    if (run_argv_capture(argv, out, out_sz, err, err_sz)) return true;

    const char *msg = (err && err[0]) ? err : (out ? out : "");
    if (msg[0] && (strcasestr(msg, "unauthorized") ||
                   strcasestr(msg, "forbidden") ||
                   strcasestr(msg, "permission denied") ||
                   strcasestr(msg, "not authorized"))) {
        const char *pk_argv[16] = { "pkexec" };
        int argc = 0;
        while (argv[argc] && argc < 14) {
            pk_argv[argc + 1] = argv[argc];
            argc++;
        }
        pk_argv[argc + 1] = NULL;
        return run_argv_capture(pk_argv, out, out_sz, err, err_sz);
    }
    return false;
}

static const char *trim_leading_ws(const char *s) {
    while (s && (*s == ' ' || *s == '\t')) s++;
    return s ? s : "";
}

static void sanitize_printer_queue_name(const char *raw, char *out, size_t out_sz) {
    if (!out || out_sz < 2) return;
    out[0] = '\0';
    if (!raw) return;
    size_t j = 0;
    for (const char *p = raw; *p && j < out_sz - 1; p++) {
        unsigned char c = (unsigned char)*p;
        if (g_ascii_isalnum(c) || c == '_' || c == '-') {
            out[j++] = (char)c;
        } else if (c == ' ' || c == '.' || c == ':' || c == '/') {
            if (j > 0 && out[j - 1] != '_') out[j++] = '_';
        }
    }
    while (j > 0 && out[j - 1] == '_') j--;
    out[j] = '\0';
}

static void suggest_printer_name_from_uri(const char *uri, char *out, size_t out_sz) {
    if (!out || out_sz < 2) return;
    out[0] = '\0';
    if (!uri || !*uri) {
        snprintf(out, out_sz, "Network_Printer");
        return;
    }

    const char *host = strstr(uri, "://");
    host = host ? host + 3 : uri;
    if (strncmp(uri, "usb://", 6) == 0) {
        const char *q = strchr(host, '?');
        char raw[128] = "";
        size_t len = q ? (size_t)(q - host) : strlen(host);
        if (len >= sizeof(raw)) len = sizeof(raw) - 1;
        memcpy(raw, host, len);
        raw[len] = '\0';
        sanitize_printer_queue_name(raw, out, out_sz);
    } else {
        char host_only[128] = "";
        size_t len = 0;
        while (host[len] && host[len] != '/' && host[len] != ':' && host[len] != '?' && len < sizeof(host_only) - 1) {
            host_only[len] = host[len];
            len++;
        }
        host_only[len] = '\0';
        char clean[128] = "";
        sanitize_printer_queue_name(host_only, clean, sizeof(clean));
        if (clean[0]) snprintf(out, out_sz, "Printer_%.110s", clean);
    }
    if (!out[0]) snprintf(out, out_sz, "Printer");
}

static const char *printer_friendly_opt_label(const char *key, const char *raw_lbl) {
    if (strcmp(key, "PageSize") == 0) return "Paper Size";
    if (strcmp(key, "ColorModel") == 0) return "Color Mode";
    if (strcmp(key, "cupsPrintQuality") == 0 ||
        strcmp(key, "PrintQuality") == 0 ||
        strcmp(key, "Quality") == 0) return "Print Quality";
    if (strcmp(key, "Duplex") == 0) return "Two-Sided";
    if (strcmp(key, "MediaType") == 0) return "Media Type";
    return (raw_lbl && *raw_lbl) ? raw_lbl : key;
}

static bool is_tracked_printer_opt(const char *key) {
    return strcmp(key, "PageSize") == 0 ||
           strcmp(key, "ColorModel") == 0 ||
           strcmp(key, "cupsPrintQuality") == 0 ||
           strcmp(key, "PrintQuality") == 0 ||
           strcmp(key, "Quality") == 0 ||
           strcmp(key, "Duplex") == 0 ||
           strcmp(key, "MediaType") == 0;
}

static void parse_printer_options(printer_info_t *p) {
    if (!p || !p->name[0]) return;
    char out[8192] = "";
    const char *argv[] = { "lpoptions", "-p", p->name, "-l", NULL };
    if (!run_argv_capture(argv, out, sizeof(out), NULL, 0)) return;

    char *saveptr = NULL;
    for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
        if (p->opt_count >= MAX_PRINTER_OPTS) break;
        char *colon = strchr(line, ':');
        if (!colon) continue;
        *colon = '\0';
        const char *vals_str = trim_leading_ws(colon + 1);

        char *slash = strchr(line, '/');
        if (slash) *slash = '\0';
        const char *key = trim_leading_ws(line);
        const char *raw_lbl = slash ? trim_leading_ws(slash + 1) : key;
        if (!is_tracked_printer_opt(key)) continue;

        printer_opt_t *opt = &p->opts[p->opt_count];
        memset(opt, 0, sizeof(*opt));
        snprintf(opt->key, sizeof(opt->key), "%.63s", key);
        snprintf(opt->label, sizeof(opt->label), "%.63s", printer_friendly_opt_label(key, raw_lbl));

        char vals_copy[2048] = "";
        snprintf(vals_copy, sizeof(vals_copy), "%s", vals_str);
        char *tok_sp = NULL;
        for (char *tok = strtok_r(vals_copy, " \t", &tok_sp); tok; tok = strtok_r(NULL, " \t", &tok_sp)) {
            bool is_sel = (*tok == '*');
            const char *v = is_sel ? tok + 1 : tok;
            if (!*v || strncmp(v, "Custom.", 7) == 0) continue;
            if (opt->value_count < MAX_PRINTER_VALS) {
                if (is_sel) opt->selected_idx = opt->value_count;
                snprintf(opt->values[opt->value_count++], 64, "%.63s", v);
            }
        }
        if (opt->value_count > 1) {
            p->opt_count++;
        }
    }
}

static bool printers_has_uri(const printers_snapshot_t *snap, const char *uri) {
    if (!snap || !uri || !*uri) return false;
    for (int i = 0; i < snap->printer_count; i++) {
        if (strcmp(snap->printers[i].uri, uri) == 0) return true;
    }
    return false;
}

static void add_discovered_uri(printers_snapshot_t *snap, const char *uri, const char *kind) {
    if (!snap || !uri || !*uri || snap->discovered_count >= MAX_DISCOVERED_PRINTERS) return;
    if (printers_has_uri(snap, uri)) return;
    for (int i = 0; i < snap->discovered_count; i++) {
        if (strcmp(snap->discovered[i].uri, uri) == 0) return;
    }
    discovered_printer_t *d = &snap->discovered[snap->discovered_count++];
    snprintf(d->uri, sizeof(d->uri), "%.255s", uri);
    snprintf(d->kind, sizeof(d->kind), "%.31s", kind ? kind : "Network");
    suggest_printer_name_from_uri(uri, d->suggested_name, sizeof(d->suggested_name));
}

static printers_snapshot_t *printers_fetch_snapshot(bool do_discover) {
    printers_snapshot_t *snap = g_new0(printers_snapshot_t, 1);

    char out[8192] = "";
    const char *r_argv[] = { "lpstat", "-r", NULL };
    if (run_argv_capture(r_argv, out, sizeof(out), NULL, 0)) {
        snap->cups_running = (strstr(out, "running") != NULL);
    }
    if (!snap->cups_running) {
        const char *sc_argv[] = { "systemctl", "is-active", "cups", NULL };
        if (run_argv_capture(sc_argv, out, sizeof(out), NULL, 0) && strcmp(out, "active") == 0) {
            snap->cups_running = true;
        }
    }

    if (!snap->cups_running) {
        return snap;
    }

    const char *d_argv[] = { "lpstat", "-d", NULL };
    if (run_argv_capture(d_argv, out, sizeof(out), NULL, 0) && strstr(out, "no system") == NULL) {
        char *colon = strchr(out, ':');
        if (colon) {
            snprintf(snap->default_printer, sizeof(snap->default_printer), "%.127s",
                     trim_leading_ws(colon + 1));
        }
    }

    const char *p_argv[] = { "lpstat", "-l", "-p", NULL };
    if (run_argv_capture(p_argv, out, sizeof(out), NULL, 0)) {
        printer_info_t *cur = NULL;
        char *saveptr = NULL;
        for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            if (strncmp(line, "printer ", 8) == 0) {
                if (snap->printer_count >= MAX_PRINTERS) {
                    cur = NULL;
                    continue;
                }
                char qname[128] = "";
                if (sscanf(line + 8, "%127s", qname) != 1 || !qname[0]) {
                    cur = NULL;
                    continue;
                }
                cur = &snap->printers[snap->printer_count++];
                memset(cur, 0, sizeof(*cur));
                snprintf(cur->name, sizeof(cur->name), "%.127s", qname);
                cur->is_default = (snap->default_printer[0] && strcmp(cur->name, snap->default_printer) == 0);
                if (strstr(line, "disabled") || strstr(line, "paused")) {
                    cur->is_disabled = true;
                    snprintf(cur->state_str, sizeof(cur->state_str), "Paused");
                } else if (strstr(line, "now printing")) {
                    cur->is_printing = true;
                    snprintf(cur->state_str, sizeof(cur->state_str), "Printing");
                } else if (strstr(line, "is idle")) {
                    snprintf(cur->state_str, sizeof(cur->state_str), "Idle");
                } else {
                    snprintf(cur->state_str, sizeof(cur->state_str), "Ready");
                }
            } else if (cur && (line[0] == '\t' || line[0] == ' ')) {
                const char *t = trim_leading_ws(line);
                if (strncmp(t, "Description:", 12) == 0) {
                    snprintf(cur->description, sizeof(cur->description), "%.127s", trim_leading_ws(t + 12));
                } else if (strncmp(t, "Location:", 9) == 0) {
                    snprintf(cur->location, sizeof(cur->location), "%.127s", trim_leading_ws(t + 9));
                } else if (strncmp(t, "Alerts:", 7) == 0) {
                    const char *av = trim_leading_ws(t + 7);
                    if (av[0] && strcmp(av, "none") != 0) {
                        snprintf(cur->alerts, sizeof(cur->alerts), "%.127s", av);
                    }
                }
            }
        }
    }

    const char *v_argv[] = { "lpstat", "-v", NULL };
    if (run_argv_capture(v_argv, out, sizeof(out), NULL, 0)) {
        char *saveptr = NULL;
        for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            if (strncmp(line, "device for ", 11) != 0) continue;
            char *colon = strchr(line + 11, ':');
            if (!colon) continue;
            *colon = '\0';
            const char *pname = trim_leading_ws(line + 11);
            const char *uri = trim_leading_ws(colon + 1);
            for (int i = 0; i < snap->printer_count; i++) {
                if (strcmp(snap->printers[i].name, pname) == 0) {
                    snprintf(snap->printers[i].uri, sizeof(snap->printers[i].uri), "%.255s", uri);
                    break;
                }
            }
        }
    }

    for (int i = 0; i < snap->printer_count && i < 8; i++) {
        parse_printer_options(&snap->printers[i]);
    }

    const char *o_argv[] = { "lpstat", "-W", "not-completed", "-o", NULL };
    if (run_argv_capture(o_argv, out, sizeof(out), NULL, 0)) {
        char *saveptr = NULL;
        for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
            if (snap->job_count >= MAX_PRINT_JOBS) break;
            char jid[128] = "", owner[64] = "", detail[128] = "";
            if (sscanf(line, "%127s %63s %127[^\n]", jid, owner, detail) >= 1 && jid[0]) {
                print_job_t *j = &snap->jobs[snap->job_count++];
                snprintf(j->job_id, sizeof(j->job_id), "%.127s", jid);
                snprintf(j->owner, sizeof(j->owner), "%.63s", owner);
                snprintf(j->detail, sizeof(j->detail), "%.127s", trim_leading_ws(detail));
                snprintf(j->printer, sizeof(j->printer), "%.127s", jid);
                char *dash = strrchr(j->printer, '-');
                if (dash && g_ascii_isdigit((unsigned char)*(dash + 1))) {
                    *dash = '\0';
                }
            }
        }
    }

    if (do_discover) {
        const char *li_argv[] = { "lpinfo", "-v", NULL };
        if (run_argv_capture(li_argv, out, sizeof(out), NULL, 0)) {
            char *saveptr = NULL;
            for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
                char cls[32] = "", uri[256] = "";
                if (sscanf(line, "%31s %255s", cls, uri) == 2 && strstr(uri, "://") != NULL) {
                    const char *kind = (strncmp(uri, "usb://", 6) == 0) ? "USB"
                                       : ((strncmp(uri, "ipp", 3) == 0 || strncmp(uri, "dnssd", 5) == 0) ? "IPP" : "Network");
                    add_discovered_uri(snap, uri, kind);
                }
            }
        }
        const char *dl_argv[] = { "driverless", NULL };
        if (run_argv_capture(dl_argv, out, sizeof(out), NULL, 0)) {
            char *saveptr = NULL;
            for (char *line = strtok_r(out, "\n", &saveptr); line; line = strtok_r(NULL, "\n", &saveptr)) {
                char uri[256] = "";
                if (sscanf(line, "%255s", uri) == 1 && strstr(uri, "://") != NULL) {
                    add_discovered_uri(snap, uri, "Driverless IPP");
                }
            }
        }
    }

    return snap;
}

static void printers_apply_snapshot(printers_page_t *st, printers_snapshot_t *snap);
static void printers_refresh_async(printers_page_t *st, bool do_discover);

typedef struct {
    printers_page_t *st;
    bool do_discover;
    printers_snapshot_t *snap;
} printers_refresh_task_t;

static gboolean printers_refresh_idle(gpointer ud) {
    printers_refresh_task_t *t = (printers_refresh_task_t *)ud;
    if (t->st && t->st->alive) {
        if (t->do_discover) t->st->scanning = false;
        printers_apply_snapshot(t->st, t->snap);
    } else {
        g_free(t->snap);
    }
    printers_page_unref(t->st);
    g_free(t);
    return G_SOURCE_REMOVE;
}

static gpointer printers_refresh_worker(gpointer ud) {
    printers_refresh_task_t *t = (printers_refresh_task_t *)ud;
    t->snap = printers_fetch_snapshot(t->do_discover);
    g_idle_add(printers_refresh_idle, t);
    return NULL;
}

static void printers_refresh_async(printers_page_t *st, bool do_discover) {
    if (!st || !st->alive) return;
    if (do_discover) {
        st->scanning = true;
        if (st->scan_btn) gtk_widget_set_sensitive(st->scan_btn, FALSE);
        if (st->scan_spinner) {
            gtk_widget_set_visible(st->scan_spinner, TRUE);
            gtk_spinner_start(GTK_SPINNER(st->scan_spinner));
        }
    }
    printers_refresh_task_t *t = g_new0(printers_refresh_task_t, 1);
    t->st = printers_page_ref(st);
    t->do_discover = do_discover;
    g_thread_new("printers-scan", printers_refresh_worker, t);
}

typedef enum {
    PRINTER_ACT_START_CUPS = 0,
    PRINTER_ACT_TEST_PAGE,
    PRINTER_ACT_SET_DEFAULT,
    PRINTER_ACT_TOGGLE_ENABLE,
    PRINTER_ACT_SET_OPTION,
    PRINTER_ACT_REMOVE,
    PRINTER_ACT_ADD,
    PRINTER_ACT_CANCEL_JOB,
    PRINTER_ACT_CANCEL_ALL
} printer_act_kind_t;

typedef struct {
    printers_page_t *st;
    printer_act_kind_t kind;
    char name[128];
    char uri[256];
    char model[64];
    char opt_key[64];
    char opt_val[64];
    char job_id[128];
    bool flag; // true = enable, false = disable
    bool ok;
    char err[256];
    printers_snapshot_t *snap;
} printers_act_task_t;

static gboolean printers_act_idle(gpointer ud) {
    printers_act_task_t *t = (printers_act_task_t *)ud;
    printers_page_t *st = t->st;
    if (st && st->alive) {
        st->busy_printer[0] = '\0';
        st->busy_label[0] = '\0';
        if (t->snap) {
            printers_apply_snapshot(st, t->snap);
            t->snap = NULL;
        }
        if (!t->ok) {
            printers_show_banner(st, t->err[0] ? t->err : "Printer operation failed.", true);
        } else {
            char msg[256] = "";
            switch (t->kind) {
            case PRINTER_ACT_START_CUPS:
                snprintf(msg, sizeof(msg), "Print service (CUPS) started");
                break;
            case PRINTER_ACT_TEST_PAGE:
                snprintf(msg, sizeof(msg), "Test page queued for %s", t->name);
                break;
            case PRINTER_ACT_SET_DEFAULT:
                snprintf(msg, sizeof(msg), "%s set as default printer", t->name);
                break;
            case PRINTER_ACT_TOGGLE_ENABLE:
                snprintf(msg, sizeof(msg), "%s %s", t->name, t->flag ? "resumed" : "paused");
                break;
            case PRINTER_ACT_SET_OPTION:
                snprintf(msg, sizeof(msg), "Updated %.96s option (%.48s = %.48s)",
                         t->name, t->opt_key, t->opt_val);
                break;
            case PRINTER_ACT_REMOVE:
                snprintf(msg, sizeof(msg), "Removed printer %s", t->name);
                break;
            case PRINTER_ACT_ADD:
                snprintf(msg, sizeof(msg), "Added printer %s", t->name);
                break;
            case PRINTER_ACT_CANCEL_JOB:
                snprintf(msg, sizeof(msg), "Cancelled job %s", t->job_id);
                break;
            case PRINTER_ACT_CANCEL_ALL:
                snprintf(msg, sizeof(msg), "Cleared print queue");
                break;
            }
            if (msg[0]) printers_show_banner(st, msg, false);
        }
    }
    g_free(t->snap);
    printers_page_unref(st);
    g_free(t);
    return G_SOURCE_REMOVE;
}

static gpointer printers_act_worker(gpointer ud) {
    printers_act_task_t *t = (printers_act_task_t *)ud;
    char out[2048] = "";

    switch (t->kind) {
    case PRINTER_ACT_START_CUPS: {
        const char *argv[] = { "pkexec", "systemctl", "start", "cups", NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        if (t->ok) g_usleep(300000);
        break;
    }
    case PRINTER_ACT_TEST_PAGE: {
        const char *test_file = g_file_test("/usr/share/cups/data/default-testpage.pdf", G_FILE_TEST_EXISTS)
                                ? "/usr/share/cups/data/default-testpage.pdf"
                                : "/usr/share/cups/data/testprint";
        const char *argv[] = { "lp", "-d", t->name, test_file, NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    case PRINTER_ACT_SET_DEFAULT: {
        const char *u_argv[] = { "lpoptions", "-d", t->name, NULL };
        t->ok = run_argv_capture(u_argv, out, sizeof(out), t->err, sizeof(t->err));
        const char *a_argv[] = { "lpadmin", "-d", t->name, NULL };
        if (run_argv_capture(a_argv, NULL, 0, NULL, 0)) {
            t->ok = true;
        }
        break;
    }
    case PRINTER_ACT_TOGGLE_ENABLE: {
        const char *argv[] = { t->flag ? "cupsenable" : "cupsdisable", t->name, NULL };
        t->ok = run_cups_admin_argv(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    case PRINTER_ACT_SET_OPTION: {
        char opt_arg[160];
        snprintf(opt_arg, sizeof(opt_arg), "%s=%s", t->opt_key, t->opt_val);
        const char *argv[] = { "lpoptions", "-p", t->name, "-o", opt_arg, NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    case PRINTER_ACT_REMOVE: {
        const char *argv[] = { "lpadmin", "-x", t->name, NULL };
        t->ok = run_cups_admin_argv(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    case PRINTER_ACT_ADD: {
        char uri_buf[300] = "";
        if (strstr(t->uri, "://") == NULL) {
            snprintf(uri_buf, sizeof(uri_buf), "ipp://%.240s:631/ipp/print", t->uri);
        } else {
            snprintf(uri_buf, sizeof(uri_buf), "%s", t->uri);
        }
        char clean_name[128] = "";
        if (t->name[0]) {
            sanitize_printer_queue_name(t->name, clean_name, sizeof(clean_name));
        } else {
            suggest_printer_name_from_uri(uri_buf, clean_name, sizeof(clean_name));
        }
        if (!clean_name[0]) snprintf(clean_name, sizeof(clean_name), "Printer");
        snprintf(t->name, sizeof(t->name), "%s", clean_name);

        bool is_ipp_uri = (strncmp(uri_buf, "ipp://", 6) == 0 ||
                           strncmp(uri_buf, "ipps://", 7) == 0 ||
                           strncmp(uri_buf, "dnssd://", 8) == 0);
        bool explicit_non_ipp_model = (t->model[0] && strcmp(t->model, "everywhere") != 0);
        if (explicit_non_ipp_model) {
            const char *argv[] = { "lpadmin", "-p", clean_name, "-E", "-v", uri_buf, "-m", t->model, NULL };
            t->ok = run_cups_admin_argv(argv, out, sizeof(out), t->err, sizeof(t->err));
        } else if (is_ipp_uri) {
            const char *argv[] = { "lpadmin", "-p", clean_name, "-E", "-v", uri_buf, "-m", "everywhere", NULL };
            t->ok = run_cups_admin_argv(argv, out, sizeof(out), t->err, sizeof(t->err));
        } else {
            // Non-IPP URI (e.g. lpd://, socket://, usb://):
            // 1) For network lpd/socket printers, try IPP Everywhere on the same host first
            bool tried_ipp = false;
            if (strncmp(uri_buf, "lpd://", 6) == 0 || strncmp(uri_buf, "socket://", 9) == 0) {
                const char *hstart = strstr(uri_buf, "://") + 3;
                const char *hend = hstart;
                while (*hend && *hend != ':' && *hend != '/') hend++;
                size_t hlen = (size_t)(hend - hstart);
                if (hlen > 0 && hlen < 128) {
                    char host[128];
                    memcpy(host, hstart, hlen);
                    host[hlen] = '\0';
                    char ipp_uri[256];
                    snprintf(ipp_uri, sizeof(ipp_uri), "ipp://%s:631/ipp/print", host);
                    const char *argv_ipp[] = { "lpadmin", "-p", clean_name, "-E", "-v", ipp_uri, "-m", "everywhere", NULL };
                    t->ok = run_cups_admin_argv(argv_ipp, out, sizeof(out), t->err, sizeof(t->err));
                    tried_ipp = true;
                }
            }
            // 2) Fallback: add original URI with generic driver / raw queue
            if (!tried_ipp || !t->ok) {
                t->err[0] = '\0';
                const char *argv_gen[] = { "lpadmin", "-p", clean_name, "-E", "-v", uri_buf, "-m", "drv:///sample.drv/generic.ppd", NULL };
                t->ok = run_cups_admin_argv(argv_gen, out, sizeof(out), t->err, sizeof(t->err));
                if (!t->ok) {
                    t->err[0] = '\0';
                    const char *argv_raw[] = { "lpadmin", "-p", clean_name, "-E", "-v", uri_buf, "-m", "raw", NULL };
                    t->ok = run_cups_admin_argv(argv_raw, out, sizeof(out), t->err, sizeof(t->err));
                }
            }
        }
        break;
    }
    case PRINTER_ACT_CANCEL_JOB: {
        const char *argv[] = { "cancel", t->job_id, NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    case PRINTER_ACT_CANCEL_ALL: {
        const char *argv[] = { "cancel", "-a", NULL };
        t->ok = run_argv_capture(argv, out, sizeof(out), t->err, sizeof(t->err));
        break;
    }
    }

    t->snap = printers_fetch_snapshot(false);
    g_idle_add(printers_act_idle, t);
    return NULL;
}

static void printers_start_action(printers_page_t *st, printers_act_task_t *t, const char *busy_lbl) {
    t->st = printers_page_ref(st);
    if (t->name[0] && busy_lbl) {
        snprintf(st->busy_printer, sizeof(st->busy_printer), "%.127s", t->name);
        snprintf(st->busy_label, sizeof(st->busy_label), "%.31s", busy_lbl);
        if (st->last_snap) {
            printers_snapshot_t *dup = g_memdup2(st->last_snap, sizeof(printers_snapshot_t));
            printers_apply_snapshot(st, dup);
        }
    }
    g_thread_new("printer-act", printers_act_worker, t);
}

typedef struct {
    printers_page_t *st;
    char name[128];
    char uri[256];
    char job_id[128];
    bool flag;
} printer_row_cb_t;

static void free_printer_row_cb(gpointer ud, GClosure *closure) {
    (void)closure;
    printer_row_cb_t *d = (printer_row_cb_t *)ud;
    if (!d) return;
    printers_page_unref(d->st);
    g_free(d);
}

static printer_row_cb_t *make_printer_row_cb(printers_page_t *st, const char *name) {
    printer_row_cb_t *d = g_new0(printer_row_cb_t, 1);
    d->st = printers_page_ref(st);
    if (name) snprintf(d->name, sizeof(d->name), "%.127s", name);
    return d;
}

static void on_printer_test_page(GtkButton *btn, gpointer ud) {
    (void)btn;
    printer_row_cb_t *d = (printer_row_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_printer[0]) return;
    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_TEST_PAGE;
    snprintf(t->name, sizeof(t->name), "%.127s", d->name);
    printers_start_action(d->st, t, "Sending…");
}

static void on_printer_remove(GtkButton *btn, gpointer ud) {
    (void)btn;
    printer_row_cb_t *d = (printer_row_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_printer[0]) return;
    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_REMOVE;
    snprintf(t->name, sizeof(t->name), "%.127s", d->name);
    printers_start_action(d->st, t, "Removing…");
}

static void on_printer_set_default(GtkButton *btn, gpointer ud) {
    (void)btn;
    printer_row_cb_t *d = (printer_row_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_printer[0]) return;
    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_SET_DEFAULT;
    snprintf(t->name, sizeof(t->name), "%.127s", d->name);
    printers_start_action(d->st, t, "Updating…");
}

static void on_printer_toggle_enable(GtkButton *btn, gpointer ud) {
    (void)btn;
    printer_row_cb_t *d = (printer_row_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_printer[0]) return;
    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_TOGGLE_ENABLE;
    t->flag = d->flag;
    snprintf(t->name, sizeof(t->name), "%.127s", d->name);
    printers_start_action(d->st, t, d->flag ? "Resuming…" : "Pausing…");
}

static void on_printer_cancel_job(GtkButton *btn, gpointer ud) {
    (void)btn;
    printer_row_cb_t *d = (printer_row_cb_t *)ud;
    if (!d || !d->st || !d->st->alive) return;
    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_CANCEL_JOB;
    snprintf(t->job_id, sizeof(t->job_id), "%.127s", d->job_id);
    printers_start_action(d->st, t, NULL);
}

static void on_printer_cancel_all(GtkButton *btn, gpointer ud) {
    (void)btn;
    printers_page_t *st = (printers_page_t *)ud;
    if (!st || !st->alive) return;
    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_CANCEL_ALL;
    printers_start_action(st, t, NULL);
}

static void on_printer_add_discovered(GtkButton *btn, gpointer ud) {
    (void)btn;
    printer_row_cb_t *d = (printer_row_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || d->st->busy_printer[0]) return;
    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_ADD;
    snprintf(t->name, sizeof(t->name), "%.127s", d->name);
    snprintf(t->uri, sizeof(t->uri), "%.255s", d->uri);
    snprintf(t->model, sizeof(t->model), "everywhere");
    printers_start_action(d->st, t, NULL);
}

typedef struct {
    printers_page_t *st;
    char printer_name[128];
    char opt_key[64];
    char values[MAX_PRINTER_VALS][64];
    int value_count;
    bool initialized;
} printer_opt_dd_cb_t;

static void free_printer_opt_dd_cb(gpointer ud, GClosure *closure) {
    (void)closure;
    printer_opt_dd_cb_t *d = (printer_opt_dd_cb_t *)ud;
    if (!d) return;
    printers_page_unref(d->st);
    g_free(d);
}

static void on_printer_opt_selected(GObject *obj, GParamSpec *pspec, gpointer ud) {
    (void)pspec;
    printer_opt_dd_cb_t *d = (printer_opt_dd_cb_t *)ud;
    if (!d || !d->initialized || !d->st || !d->st->alive) return;
    guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
    if (idx >= (guint)d->value_count) return;

    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_SET_OPTION;
    snprintf(t->name, sizeof(t->name), "%.127s", d->printer_name);
    snprintf(t->opt_key, sizeof(t->opt_key), "%.63s", d->opt_key);
    snprintf(t->opt_val, sizeof(t->opt_val), "%.63s", d->values[idx]);
    printers_start_action(d->st, t, NULL);
}

static void on_printer_pop_close(GtkButton *btn, gpointer ud) {
    (void)btn;
    GtkWidget *pop = GTK_WIDGET(ud);
    if (pop) gtk_popover_popdown(GTK_POPOVER(pop));
}

static void on_printer_options_clicked(GtkButton *btn, gpointer ud) {
    printer_row_cb_t *d = (printer_row_cb_t *)ud;
    if (!d || !d->st || !d->st->alive || !d->st->last_snap) return;

    const printer_info_t *p = NULL;
    for (int i = 0; i < d->st->last_snap->printer_count; i++) {
        if (strcmp(d->st->last_snap->printers[i].name, d->name) == 0) {
            p = &d->st->last_snap->printers[i];
            break;
        }
    }
    if (!p) return;

    GtkWidget *pop = gtk_popover_new();
    g_signal_connect_swapped(btn, "destroy", G_CALLBACK(gtk_widget_unparent), pop);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_top(box, 10);
    gtk_widget_set_margin_bottom(box, 10);
    gtk_widget_set_size_request(box, 290, -1);

    GtkWidget *hdr = gtk_label_new(p->description[0] ? p->description : p->name);
    gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(hdr), TRUE);
    gtk_widget_add_css_class(hdr, "title");
    gtk_box_append(GTK_BOX(box), hdr);

    GtkWidget *meta_grid = gtk_grid_new();
    gtk_grid_set_row_spacing(GTK_GRID(meta_grid), 4);
    gtk_grid_set_column_spacing(GTK_GRID(meta_grid), 12);
    const char *mkeys[] = { "Queue", "URI", "Status" };
    const char *mvals[] = {
        p->name,
        p->uri[0] ? p->uri : "—",
        p->state_str[0] ? p->state_str : "Ready"
    };
    for (int r = 0; r < 3; r++) {
        GtkWidget *kl = gtk_label_new(mkeys[r]);
        gtk_label_set_xalign(GTK_LABEL(kl), 0.0f);
        gtk_widget_add_css_class(kl, "subtitle");
        GtkWidget *vl = gtk_label_new(mvals[r]);
        gtk_label_set_xalign(GTK_LABEL(vl), 1.0f);
        gtk_label_set_ellipsize(GTK_LABEL(vl), PANGO_ELLIPSIZE_MIDDLE);
        gtk_label_set_max_width_chars(GTK_LABEL(vl), 28);
        gtk_label_set_selectable(GTK_LABEL(vl), TRUE);
        gtk_widget_set_hexpand(vl, TRUE);
        gtk_widget_add_css_class(vl, "title");
        gtk_grid_attach(GTK_GRID(meta_grid), kl, 0, r, 1, 1);
        gtk_grid_attach(GTK_GRID(meta_grid), vl, 1, r, 1, 1);
    }
    gtk_box_append(GTK_BOX(box), meta_grid);

    if (p->opt_count > 0) {
        GtkWidget *sep = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_add_css_class(sep, "mac-sep");
        gtk_box_append(GTK_BOX(box), sep);

        GtkWidget *opt_grid = gtk_grid_new();
        gtk_grid_set_row_spacing(GTK_GRID(opt_grid), 8);
        gtk_grid_set_column_spacing(GTK_GRID(opt_grid), 12);

        for (int i = 0; i < p->opt_count; i++) {
            const printer_opt_t *opt = &p->opts[i];
            GtkWidget *ol = gtk_label_new(opt->label);
            gtk_label_set_xalign(GTK_LABEL(ol), 0.0f);
            gtk_widget_set_hexpand(ol, TRUE);
            gtk_widget_add_css_class(ol, "title");

            const char *labels[MAX_PRINTER_VALS + 1];
            for (int v = 0; v < opt->value_count; v++) labels[v] = opt->values[v];
            labels[opt->value_count] = NULL;

            GtkWidget *dd = gtk_drop_down_new_from_strings(labels);
            gtk_drop_down_set_selected(GTK_DROP_DOWN(dd), (guint)opt->selected_idx);

            printer_opt_dd_cb_t *cb = g_new0(printer_opt_dd_cb_t, 1);
            cb->st = printers_page_ref(d->st);
            snprintf(cb->printer_name, sizeof(cb->printer_name), "%.127s", p->name);
            snprintf(cb->opt_key, sizeof(cb->opt_key), "%.63s", opt->key);
            cb->value_count = opt->value_count;
            for (int v = 0; v < opt->value_count; v++) {
                snprintf(cb->values[v], 64, "%.63s", opt->values[v]);
            }
            cb->initialized = true;
            g_signal_connect_data(dd, "notify::selected", G_CALLBACK(on_printer_opt_selected),
                                  cb, free_printer_opt_dd_cb, 0);

            gtk_grid_attach(GTK_GRID(opt_grid), ol, 0, i, 1, 1);
            gtk_grid_attach(GTK_GRID(opt_grid), dd, 1, i, 1, 1);
        }
        gtk_box_append(GTK_BOX(box), opt_grid);
    }

    GtkWidget *act_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(act_row, GTK_ALIGN_END);

    GtkWidget *btn_def = gtk_button_new_with_label(p->is_default ? "Default Printer" : "Set as Default");
    gtk_widget_add_css_class(btn_def, "btn-subtle");
    gtk_widget_set_sensitive(btn_def, !p->is_default);
    g_signal_connect_data(btn_def, "clicked", G_CALLBACK(on_printer_set_default),
                          make_printer_row_cb(d->st, p->name), free_printer_row_cb, 0);
    g_signal_connect(btn_def, "clicked", G_CALLBACK(on_printer_pop_close), pop);
    gtk_box_append(GTK_BOX(act_row), btn_def);

    printer_row_cb_t *tcb = make_printer_row_cb(d->st, p->name);
    tcb->flag = p->is_disabled; // disabled -> resume (true), enabled -> pause (false)
    GtkWidget *btn_en = gtk_button_new_with_label(p->is_disabled ? "Resume Printing" : "Pause Printing");
    gtk_widget_add_css_class(btn_en, p->is_disabled ? "btn-primary" : "btn-destructive");
    g_signal_connect_data(btn_en, "clicked", G_CALLBACK(on_printer_toggle_enable),
                          tcb, free_printer_row_cb, 0);
    g_signal_connect(btn_en, "clicked", G_CALLBACK(on_printer_pop_close), pop);
    gtk_box_append(GTK_BOX(act_row), btn_en);

    gtk_box_append(GTK_BOX(box), act_row);

    gtk_popover_set_child(GTK_POPOVER(pop), box);
    gtk_widget_set_parent(pop, GTK_WIDGET(btn));
    gtk_popover_popup(GTK_POPOVER(pop));
}

typedef struct {
    printers_page_t *st;
    GtkWidget *uri_entry;
    GtkWidget *name_entry;
    GtkWidget *driver_dd;
    GtkWidget *popover;
} printer_add_dialog_t;

static void free_printer_add_dialog(gpointer ud) {
    printer_add_dialog_t *d = (printer_add_dialog_t *)ud;
    if (!d) return;
    printers_page_unref(d->st);
    g_free(d);
}

static void on_printer_add_submit(GtkWidget *w, gpointer ud) {
    (void)w;
    printer_add_dialog_t *d = (printer_add_dialog_t *)ud;
    if (!d || !d->st || !d->st->alive) return;

    const char *uri = d->uri_entry ? gtk_editable_get_text(GTK_EDITABLE(d->uri_entry)) : "";
    const char *name = d->name_entry ? gtk_editable_get_text(GTK_EDITABLE(d->name_entry)) : "";
    if (!uri || !*uri) return;

    guint drv_idx = d->driver_dd ? gtk_drop_down_get_selected(GTK_DROP_DOWN(d->driver_dd)) : 0;
    if (d->popover) gtk_popover_popdown(GTK_POPOVER(d->popover));

    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_ADD;
    snprintf(t->uri, sizeof(t->uri), "%.255s", uri);
    if (name && *name) snprintf(t->name, sizeof(t->name), "%.127s", name);
    snprintf(t->model, sizeof(t->model), "%s", drv_idx == 1 ? "raw" : "everywhere");
    printers_start_action(d->st, t, NULL);
}

static void on_printer_add_manual_clicked(GtkButton *btn, gpointer ud) {
    printers_page_t *st = (printers_page_t *)ud;
    if (!st || !st->alive) return;

    GtkWidget *pop = gtk_popover_new();
    g_signal_connect_swapped(btn, "destroy", G_CALLBACK(gtk_widget_unparent), pop);

    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_top(box, 10);
    gtk_widget_set_margin_bottom(box, 10);
    gtk_widget_set_size_request(box, 290, -1);

    GtkWidget *hdr = gtk_label_new("Add Network or USB Printer");
    gtk_label_set_xalign(GTK_LABEL(hdr), 0.0f);
    gtk_widget_add_css_class(hdr, "title");
    gtk_box_append(GTK_BOX(box), hdr);

    printer_add_dialog_t *d = g_new0(printer_add_dialog_t, 1);
    d->st = printers_page_ref(st);
    d->popover = pop;

    d->uri_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(d->uri_entry), "IP or URI (e.g. 192.168.0.105 or ipp://...)");
    g_signal_connect(d->uri_entry, "activate", G_CALLBACK(on_printer_add_submit), d);
    gtk_box_append(GTK_BOX(box), d->uri_entry);

    d->name_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(d->name_entry), "Queue name (optional)");
    g_signal_connect(d->name_entry, "activate", G_CALLBACK(on_printer_add_submit), d);
    gtk_box_append(GTK_BOX(box), d->name_entry);

    const char *drv_labels[] = { "IPP Everywhere (Recommended)", "Generic Raw Queue", NULL };
    d->driver_dd = gtk_drop_down_new_from_strings(drv_labels);
    gtk_drop_down_set_selected(GTK_DROP_DOWN(d->driver_dd), 0);
    gtk_box_append(GTK_BOX(box), d->driver_dd);

    GtkWidget *btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(btn_row, GTK_ALIGN_END);
    GtkWidget *btn_cancel = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(btn_cancel, "btn-subtle");
    g_signal_connect(btn_cancel, "clicked", G_CALLBACK(on_printer_pop_close), pop);
    gtk_box_append(GTK_BOX(btn_row), btn_cancel);

    GtkWidget *btn_add = gtk_button_new_with_label("Add Printer");
    gtk_widget_add_css_class(btn_add, "btn-primary");
    g_signal_connect(btn_add, "clicked", G_CALLBACK(on_printer_add_submit), d);
    gtk_box_append(GTK_BOX(btn_row), btn_add);
    gtk_box_append(GTK_BOX(box), btn_row);

    g_signal_connect_swapped(pop, "destroy", G_CALLBACK(free_printer_add_dialog), d);
    gtk_popover_set_child(GTK_POPOVER(pop), box);
    gtk_widget_set_parent(pop, GTK_WIDGET(btn));
    gtk_popover_popup(GTK_POPOVER(pop));
}

static void on_printer_start_cups(GtkButton *btn, gpointer ud) {
    (void)btn;
    printers_page_t *st = (printers_page_t *)ud;
    if (!st || !st->alive) return;
    printers_act_task_t *t = g_new0(printers_act_task_t, 1);
    t->kind = PRINTER_ACT_START_CUPS;
    printers_start_action(st, t, NULL);
}

static void on_printer_open_cups_web(GtkButton *btn, gpointer ud) {
    (void)btn; (void)ud;
    run_cmd_async("xdg-open http://localhost:631 >/dev/null 2>&1");
}

static void on_printers_refresh_btn(GtkButton *btn, gpointer ud) {
    (void)btn;
    printers_page_t *st = (printers_page_t *)ud;
    if (!st || !st->alive) return;
    printers_refresh_async(st, false);
}

static void on_printers_scan_btn(GtkButton *btn, gpointer ud) {
    (void)btn;
    printers_page_t *st = (printers_page_t *)ud;
    if (!st || !st->alive || st->scanning) return;
    printers_refresh_async(st, true);
}

static void printers_apply_snapshot(printers_page_t *st, printers_snapshot_t *snap) {
    if (!st || !st->alive || !snap) {
        g_free(snap);
        return;
    }

    g_free(st->last_snap);
    st->last_snap = snap;

    if (st->cups_pill) {
        gtk_widget_remove_css_class(st->cups_pill, "connected-pill");
        gtk_widget_remove_css_class(st->cups_pill, "disconnected-pill");
        gtk_label_set_text(GTK_LABEL(st->cups_pill), snap->cups_running ? "Running" : "Stopped");
        gtk_widget_add_css_class(st->cups_pill, snap->cups_running ? "connected-pill" : "disconnected-pill");
    }
    if (st->cups_sub_lbl) {
        char sub[128];
        if (!snap->cups_running) {
            snprintf(sub, sizeof(sub), "CUPS print service is not running");
        } else if (snap->printer_count == 0) {
            snprintf(sub, sizeof(sub), "CUPS scheduler active • No printers configured");
        } else {
            snprintf(sub, sizeof(sub), "CUPS scheduler active • %d printer%s configured",
                     snap->printer_count, snap->printer_count == 1 ? "" : "s");
        }
        gtk_label_set_text(GTK_LABEL(st->cups_sub_lbl), sub);
    }
    if (st->btn_cups_start) {
        gtk_widget_set_visible(st->btn_cups_start, !snap->cups_running);
    }

    if (st->scan_btn) gtk_widget_set_sensitive(st->scan_btn, snap->cups_running && !st->scanning);
    if (st->scan_spinner) {
        if (!st->scanning) gtk_spinner_stop(GTK_SPINNER(st->scan_spinner));
        gtk_widget_set_visible(st->scan_spinner, st->scanning);
    }

    // MY PRINTERS
    ui_clear_box(st->printers_card);
    if (!snap->cups_running) {
        ui_add_row(st->printers_card, "Print Service Stopped",
                   "Click Start CUPS above to manage and use printers",
                   NULL, "printer-error-symbolic", "badge-printers");
    } else if (snap->printer_count == 0) {
        ui_add_row(st->printers_card, "No Printers Installed",
                   "Click Add Printer or Scan below to set up a printer",
                   NULL, "printer-symbolic", "badge-printers");
    } else {
        for (int i = 0; i < snap->printer_count; i++) {
            const printer_info_t *p = &snap->printers[i];
            bool is_busy = (st->busy_printer[0] && strcmp(st->busy_printer, p->name) == 0);
            const char *title = p->description[0] ? p->description : p->name;

            char sub[320];
            snprintf(sub, sizeof(sub), "%s", p->state_str[0] ? p->state_str : "Ready");
            if (p->uri[0]) {
                strncat(sub, " • ", sizeof(sub) - strlen(sub) - 1);
                strncat(sub, p->uri, sizeof(sub) - strlen(sub) - 1);
            }
            if (p->alerts[0]) {
                strncat(sub, " • Alert: ", sizeof(sub) - strlen(sub) - 1);
                strncat(sub, p->alerts, sizeof(sub) - strlen(sub) - 1);
            }

            const char *icon = p->is_disabled ? "printer-error-symbolic"
                               : ((strncmp(p->uri, "ipp", 3) == 0 || strncmp(p->uri, "socket", 6) == 0)
                                  ? "printer-network-symbolic" : "printer-symbolic");

            GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            if (is_busy) {
                GtkWidget *sp = gtk_spinner_new();
                gtk_spinner_start(GTK_SPINNER(sp));
                gtk_box_append(GTK_BOX(ctrl), sp);
                GtkWidget *b_busy = gtk_button_new_with_label(st->busy_label[0] ? st->busy_label : "Working…");
                gtk_widget_add_css_class(b_busy, "btn-subtle");
                gtk_widget_set_sensitive(b_busy, FALSE);
                gtk_box_append(GTK_BOX(ctrl), b_busy);
            } else {
                if (p->is_default) {
                    GtkWidget *dpill = gtk_label_new("Default");
                    gtk_widget_add_css_class(dpill, "connected-pill");
                    gtk_widget_set_valign(dpill, GTK_ALIGN_CENTER);
                    gtk_box_append(GTK_BOX(ctrl), dpill);
                } else if (p->is_disabled) {
                    GtkWidget *ppill = gtk_label_new("Paused");
                    gtk_widget_add_css_class(ppill, "disconnected-pill");
                    gtk_widget_set_valign(ppill, GTK_ALIGN_CENTER);
                    gtk_box_append(GTK_BOX(ctrl), ppill);
                }

                GtkWidget *btn_test = gtk_button_new_with_label("Test Page");
                gtk_widget_add_css_class(btn_test, "btn-subtle");
                gtk_widget_set_sensitive(btn_test, st->busy_printer[0] == '\0' && !p->is_disabled);
                g_signal_connect_data(btn_test, "clicked", G_CALLBACK(on_printer_test_page),
                                      make_printer_row_cb(st, p->name), free_printer_row_cb, 0);
                gtk_box_append(GTK_BOX(ctrl), btn_test);

                GtkWidget *btn_opt = gtk_button_new_with_label("Options");
                gtk_widget_add_css_class(btn_opt, "btn-subtle");
                gtk_widget_set_sensitive(btn_opt, st->busy_printer[0] == '\0');
                g_signal_connect_data(btn_opt, "clicked", G_CALLBACK(on_printer_options_clicked),
                                      make_printer_row_cb(st, p->name), free_printer_row_cb, 0);
                gtk_box_append(GTK_BOX(ctrl), btn_opt);

                GtkWidget *btn_rem = gtk_button_new_from_icon_name("user-trash-symbolic");
                gtk_widget_add_css_class(btn_rem, "btn-icon-destructive");
                gtk_widget_set_tooltip_text(btn_rem, "Remove Printer");
                gtk_widget_set_sensitive(btn_rem, st->busy_printer[0] == '\0');
                g_signal_connect_data(btn_rem, "clicked", G_CALLBACK(on_printer_remove),
                                      make_printer_row_cb(st, p->name), free_printer_row_cb, 0);
                gtk_box_append(GTK_BOX(ctrl), btn_rem);
            }

            ui_add_row(st->printers_card, title, sub, ctrl, icon, "badge-printers");
        }
    }

    // PRINT QUEUE
    ui_clear_box(st->queue_card);
    if (snap->cups_running && snap->job_count > 0) {
        gtk_widget_set_visible(st->queue_sec, TRUE);
        for (int i = 0; i < snap->job_count; i++) {
            const print_job_t *j = &snap->jobs[i];
            char jsub[256];
            snprintf(jsub, sizeof(jsub), "Printer: %s • User: %s",
                     j->printer[0] ? j->printer : "—", j->owner[0] ? j->owner : "user");
            GtkWidget *btn_c = gtk_button_new_with_label("Cancel");
            gtk_widget_add_css_class(btn_c, "btn-destructive");
            printer_row_cb_t *jcb = make_printer_row_cb(st, j->printer);
            snprintf(jcb->job_id, sizeof(jcb->job_id), "%.127s", j->job_id);
            g_signal_connect_data(btn_c, "clicked", G_CALLBACK(on_printer_cancel_job),
                                  jcb, free_printer_row_cb, 0);
            ui_add_row(st->queue_card, j->job_id, jsub, btn_c, "document-print-symbolic", "badge-printers");
        }
    } else {
        gtk_widget_set_visible(st->queue_sec, FALSE);
    }

    // DISCOVERED PRINTERS
    ui_clear_box(st->discover_card);
    if (!snap->cups_running) {
        ui_add_row(st->discover_card, "Discovery Unavailable", "Start CUPS service first",
                   NULL, "printer-symbolic", "badge-printers");
    } else if (snap->discovered_count == 0) {
        ui_add_row(st->discover_card,
                   st->scanning ? "Scanning for Printers…" : "Click Scan to Discover Printers",
                   st->scanning ? "Searching USB ports and IPP network printers" : "Or use Add Printer above to add by IP / URI",
                   NULL, "printer-network-symbolic", "badge-printers");
    } else {
        for (int i = 0; i < snap->discovered_count; i++) {
            const discovered_printer_t *d = &snap->discovered[i];
            char dsub[320];
            snprintf(dsub, sizeof(dsub), "%s • %s", d->kind, d->uri);

            GtkWidget *btn_add = gtk_button_new_with_label("Add");
            gtk_widget_add_css_class(btn_add, "btn-primary");
            gtk_widget_set_sensitive(btn_add, st->busy_printer[0] == '\0');
            printer_row_cb_t *acb = make_printer_row_cb(st, d->suggested_name);
            snprintf(acb->uri, sizeof(acb->uri), "%.255s", d->uri);
            g_signal_connect_data(btn_add, "clicked", G_CALLBACK(on_printer_add_discovered),
                                  acb, free_printer_row_cb, 0);

            ui_add_row(st->discover_card, d->suggested_name, dsub, btn_add,
                       strcmp(d->kind, "USB") == 0 ? "printer-symbolic" : "printer-network-symbolic",
                       "badge-printers");
        }
    }
}

static void on_printers_page_destroy(GtkWidget *w, gpointer ud) {
    (void)w;
    printers_page_t *st = (printers_page_t *)ud;
    if (!st) return;
    st->alive = false;
    if (st->banner_timer_id > 0) {
        g_source_remove(st->banner_timer_id);
        st->banner_timer_id = 0;
    }
    printers_page_unref(st);
}

GtkWidget *build_page_printers(void) {
    GtkWidget *page = ui_page_container("Printers & Scanners", "Manage CUPS printers, print queues, paper options, and network printers.");

    printers_page_t *st = g_new0(printers_page_t, 1);
    st->refcnt = 1;
    st->alive = true;
    st->page = page;
    g_signal_connect(page, "destroy", G_CALLBACK(on_printers_page_destroy), st);

    st->banner = ui_make_banner(page, &st->banner_lbl);

    // 1. CUPS Print Service Card
    GtkWidget *c_srv = ui_card(page, NULL);
    GtkWidget *srv_ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    st->cups_pill = gtk_label_new("Checking…");
    gtk_widget_add_css_class(st->cups_pill, "disconnected-pill");
    gtk_widget_set_valign(st->cups_pill, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(srv_ctrl), st->cups_pill);

    st->btn_cups_start = gtk_button_new_with_label("Start CUPS");
    gtk_widget_add_css_class(st->btn_cups_start, "btn-primary");
    gtk_widget_set_visible(st->btn_cups_start, FALSE);
    g_signal_connect(st->btn_cups_start, "clicked", G_CALLBACK(on_printer_start_cups), st);
    gtk_box_append(GTK_BOX(srv_ctrl), st->btn_cups_start);

    GtkWidget *btn_web = gtk_button_new_with_label("CUPS Web UI");
    gtk_widget_add_css_class(btn_web, "btn-subtle");
    g_signal_connect(btn_web, "clicked", G_CALLBACK(on_printer_open_cups_web), st);
    gtk_box_append(GTK_BOX(srv_ctrl), btn_web);

    GtkWidget *btn_add = gtk_button_new_with_label("Add Printer…");
    gtk_widget_add_css_class(btn_add, "btn-primary");
    g_signal_connect(btn_add, "clicked", G_CALLBACK(on_printer_add_manual_clicked), st);
    gtk_box_append(GTK_BOX(srv_ctrl), btn_add);

    GtkWidget *srv_row = ui_add_row(c_srv, "Print Service (CUPS)", "Checking CUPS print scheduler…",
                                    srv_ctrl, "printer-symbolic", "badge-printers");
    GtkWidget *badge_child = gtk_widget_get_first_child(srv_row);
    GtkWidget *lbl_box = badge_child ? gtk_widget_get_next_sibling(badge_child) : NULL;
    GtkWidget *title_lbl = lbl_box ? gtk_widget_get_first_child(lbl_box) : NULL;
    st->cups_sub_lbl = title_lbl ? gtk_widget_get_next_sibling(title_lbl) : NULL;

    // 2. Installed Printers Section
    GtkWidget *pr_actions = NULL;
    ui_section_header_with_actions(page, "MY PRINTERS", &pr_actions);
    GtkWidget *btn_ref = gtk_button_new_with_label("Refresh");
    gtk_widget_add_css_class(btn_ref, "btn-subtle");
    g_signal_connect(btn_ref, "clicked", G_CALLBACK(on_printers_refresh_btn), st);
    gtk_box_append(GTK_BOX(pr_actions), btn_ref);

    st->printers_card = ui_card(page, NULL);
    ui_add_row(st->printers_card, "Loading Printers…", "Querying CUPS destinations",
               NULL, "printer-symbolic", "badge-printers");

    // 3. Active Print Queue Section
    st->queue_sec = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(page), st->queue_sec);
    GtkWidget *q_actions = NULL;
    ui_section_header_with_actions(st->queue_sec, "PRINT QUEUE", &q_actions);
    GtkWidget *btn_call = gtk_button_new_with_label("Cancel All");
    gtk_widget_add_css_class(btn_call, "btn-destructive");
    g_signal_connect(btn_call, "clicked", G_CALLBACK(on_printer_cancel_all), st);
    gtk_box_append(GTK_BOX(q_actions), btn_call);
    st->queue_card = ui_card(st->queue_sec, NULL);
    gtk_widget_set_visible(st->queue_sec, FALSE);

    // 4. Discovered Printers Section
    GtkWidget *disc_actions = NULL;
    ui_section_header_with_actions(page, "DISCOVERED PRINTERS", &disc_actions);

    st->scan_spinner = gtk_spinner_new();
    gtk_widget_set_visible(st->scan_spinner, FALSE);
    gtk_box_append(GTK_BOX(disc_actions), st->scan_spinner);

    st->scan_btn = gtk_button_new_with_label("Scan");
    gtk_widget_add_css_class(st->scan_btn, "btn-subtle");
    g_signal_connect(st->scan_btn, "clicked", G_CALLBACK(on_printers_scan_btn), st);
    gtk_box_append(GTK_BOX(disc_actions), st->scan_btn);

    st->discover_card = ui_card(page, NULL);
    ui_add_row(st->discover_card, "Click Scan to Discover Printers",
               "Or use Add Printer above to add by IP / URI",
               NULL, "printer-network-symbolic", "badge-printers");

    printers_refresh_async(st, false);

    return page;
}

// -------------------------------------------------------------
// PAGE: SOUND
// -------------------------------------------------------------

static void on_sound_vol_changed(double val, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %.2f 2>/dev/null || pactl set-sink-volume @DEFAULT_SINK@ %d%% 2>/dev/null",
             val / 100.0, (int)val);
    run_cmd_async(cmd);
}

static void on_sound_mute_changed(bool active, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-mute @DEFAULT_AUDIO_SINK@ %d 2>/dev/null || pactl set-sink-mute @DEFAULT_SINK@ %d 2>/dev/null",
             active ? 1 : 0, active ? 1 : 0);
    run_cmd_async(cmd);
}

static void on_sound_in_vol_changed(double val, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SOURCE@ %.2f 2>/dev/null || pactl set-source-volume @DEFAULT_SOURCE@ %d%% 2>/dev/null",
             val / 100.0, (int)val);
    run_cmd_async(cmd);
}

static void on_sound_in_mute_changed(bool active, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-mute @DEFAULT_AUDIO_SOURCE@ %d 2>/dev/null || pactl set-source-mute @DEFAULT_SOURCE@ %d 2>/dev/null",
             active ? 1 : 0, active ? 1 : 0);
    run_cmd_async(cmd);
}

static void on_sound_test_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    run_cmd_async("canberra-gtk-play -i bell 2>/dev/null || paplay /usr/share/sounds/freedesktop/stereo/bell.oga 2>/dev/null || speaker-test -t sine -f 440 -l 1 >/dev/null 2>&1 &");
}

static void on_set_default_sound_device(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int dev_id = GPOINTER_TO_INT(user_data);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-default %d 2>/dev/null", dev_id);
    run_cmd_async(cmd);
    if (g_status_label) {
        gtk_label_set_text(GTK_LABEL(g_status_label), "Audio device set");
    }
}

typedef struct {
    GtkWidget *sc_vol;
    GtkWidget *sw_mute;
    GtkWidget *sc_in;
    GtkWidget *sw_in_mute;
    GtkWidget *apps_box;
    int app_ids[16];
    int app_count;
    GtkWidget *app_scales[16];
    GtkWidget *app_mutes[16];
} sound_live_t;

static void on_app_sound_vol_changed(double val, gpointer user_data) {
    if (g_ui_syncing) return;
    int stream_id = GPOINTER_TO_INT(user_data);
    int pct = (int)(val + 0.5);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "pactl set-sink-input-volume %d %d%% 2>/dev/null", stream_id, pct);
    run_cmd_async(cmd);
}

static void on_app_sound_mute_toggled(GtkToggleButton *btn, gpointer user_data) {
    if (g_ui_syncing) return;
    int stream_id = GPOINTER_TO_INT(user_data);
    bool muted = gtk_toggle_button_get_active(btn);
    gtk_button_set_icon_name(GTK_BUTTON(btn), muted ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic");
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "pactl set-sink-input-mute %d %d 2>/dev/null", stream_id, muted ? 1 : 0);
    run_cmd_async(cmd);
}

static void sound_apps_rebuild(sound_live_t *s, bool force) {
    if (!s || !s->apps_box) return;

    int ids[16];
    int vols[16];
    bool mutes[16];
    char names[16][64];
    char subs[16][96];
    char icons[16][64];
    int count = 0;

    char buf[32768] = "";
    if (run_cmd_capture("pactl -f json list sink-inputs 2>/dev/null", buf, sizeof(buf))) {
        struct json_object *root = json_tokener_parse(buf);
        if (root && json_object_is_type(root, json_type_array)) {
            int len = json_object_array_length(root);
            for (int i = 0; i < len && count < 16; i++) {
                struct json_object *obj = json_object_array_get_idx(root, i);
                struct json_object *jidx = NULL, *jmute = NULL, *jvol = NULL, *jprops = NULL;
                if (!json_object_object_get_ex(obj, "index", &jidx)) continue;
                ids[count] = json_object_get_int(jidx);
                mutes[count] = json_object_object_get_ex(obj, "mute", &jmute) ? json_object_get_boolean(jmute) : false;

                int pct = 100;
                if (json_object_object_get_ex(obj, "volume", &jvol) && json_object_is_type(jvol, json_type_object)) {
                    json_object_object_foreach(jvol, ch_key, ch_val) {
                        (void)ch_key;
                        struct json_object *jpct = NULL;
                        if (ch_val && json_object_object_get_ex(ch_val, "value_percent", &jpct)) {
                            const char *ps = json_object_get_string(jpct);
                            if (ps) pct = atoi(ps);
                            break;
                        }
                    }
                }
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;
                vols[count] = pct;

                const char *aname = NULL, *mname = NULL, *iname = NULL;
                if (json_object_object_get_ex(obj, "properties", &jprops) && json_object_is_type(jprops, json_type_object)) {
                    struct json_object *jn = NULL;
                    if (json_object_object_get_ex(jprops, "application.name", &jn)) aname = json_object_get_string(jn);
                    if ((!aname || !*aname) && json_object_object_get_ex(jprops, "node.name", &jn)) aname = json_object_get_string(jn);
                    if ((!aname || !*aname) && json_object_object_get_ex(jprops, "application.process.binary", &jn)) aname = json_object_get_string(jn);
                    if (json_object_object_get_ex(jprops, "media.name", &jn)) mname = json_object_get_string(jn);
                    if (json_object_object_get_ex(jprops, "application.icon_name", &jn)) iname = json_object_get_string(jn);
                }
                snprintf(names[count], sizeof(names[count]), "%s", (aname && *aname) ? aname : "Application");
                snprintf(subs[count], sizeof(subs[count]), "%s", (mname && *mname) ? mname : "Audio Stream");
                snprintf(icons[count], sizeof(icons[count]), "%s", (iname && *iname) ? iname : "multimedia-volume-control-symbolic");
                count++;
            }
            json_object_put(root);
        }
    }

    bool same = (!force && count == s->app_count);
    for (int i = 0; same && i < count; i++) {
        if (ids[i] != s->app_ids[i]) same = false;
    }

    if (same) {
        for (int i = 0; i < count; i++) {
            if (s->app_scales[i] && fabs(gtk_range_get_value(GTK_RANGE(s->app_scales[i])) - (double)vols[i]) >= 1.0) {
                gtk_range_set_value(GTK_RANGE(s->app_scales[i]), (double)vols[i]);
            }
            if (s->app_mutes[i]) {
                bool cur_m = gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(s->app_mutes[i]));
                if (cur_m != mutes[i]) {
                    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(s->app_mutes[i]), mutes[i]);
                    gtk_button_set_icon_name(GTK_BUTTON(s->app_mutes[i]),
                                             mutes[i] ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic");
                }
            }
        }
        return;
    }

    // Clear existing rows
    GtkWidget *child = gtk_widget_get_first_child(s->apps_box);
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(GTK_BOX(s->apps_box), child);
        child = next;
    }
    s->app_count = count;

    if (count == 0) {
        GtkWidget *lbl = gtk_label_new("No applications are currently playing audio");
        gtk_widget_add_css_class(lbl, "dim-label");
        gtk_widget_set_margin_top(lbl, 12);
        gtk_widget_set_margin_bottom(lbl, 12);
        gtk_box_append(GTK_BOX(s->apps_box), lbl);
        return;
    }

    for (int i = 0; i < count; i++) {
        s->app_ids[i] = ids[i];
        GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_set_valign(ctrl, GTK_ALIGN_CENTER);

        GtkWidget *sc = ui_scale((double)vols[i], 0.0, 100.0, 1.0, 0,
                                 on_app_sound_vol_changed, GINT_TO_POINTER(ids[i]));
        GtkWidget *btn_m = gtk_toggle_button_new();
        gtk_button_set_icon_name(GTK_BUTTON(btn_m),
                                 mutes[i] ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic");
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(btn_m), mutes[i]);
        gtk_widget_set_tooltip_text(btn_m, "Mute application");
        g_signal_connect(btn_m, "toggled", G_CALLBACK(on_app_sound_mute_toggled), GINT_TO_POINTER(ids[i]));

        gtk_box_append(GTK_BOX(ctrl), sc);
        gtk_box_append(GTK_BOX(ctrl), btn_m);
        ui_add_row(s->apps_box, names[i], subs[i], ctrl, icons[i], "badge-sound");
        s->app_scales[i] = sc;
        s->app_mutes[i] = btn_m;
    }
}

static gboolean on_sound_auto_refresh(gpointer user_data) {
    sound_live_t *s = user_data;
    if (!g_stack) return G_SOURCE_CONTINUE;
    const char *vis = gtk_stack_get_visible_child_name(GTK_STACK(g_stack));
    if (!vis || strcmp(vis, "sound") != 0) return G_SOURCE_CONTINUE;

    char buf[128] = "";
    g_ui_syncing = true;
    if (run_cmd_capture("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", buf, sizeof(buf))) {
        double v = 0.0;
        if (sscanf(buf, "Volume: %lf", &v) == 1) {
            double pct = v * 100.0;
            if (fabs(gtk_range_get_value(GTK_RANGE(s->sc_vol)) - pct) >= 1.0)
                gtk_range_set_value(GTK_RANGE(s->sc_vol), pct);
            gtk_switch_set_active(GTK_SWITCH(s->sw_mute), strstr(buf, "[MUTED]") != NULL);
        }
    }
    if (run_cmd_capture("wpctl get-volume @DEFAULT_AUDIO_SOURCE@ 2>/dev/null", buf, sizeof(buf))) {
        double v = 0.0;
        if (sscanf(buf, "Volume: %lf", &v) == 1) {
            double pct = v * 100.0;
            if (fabs(gtk_range_get_value(GTK_RANGE(s->sc_in)) - pct) >= 1.0)
                gtk_range_set_value(GTK_RANGE(s->sc_in), pct);
            gtk_switch_set_active(GTK_SWITCH(s->sw_in_mute), strstr(buf, "[MUTED]") != NULL);
        }
    }
    sound_apps_rebuild(s, false);
    g_ui_syncing = false;
    return G_SOURCE_CONTINUE;
}

GtkWidget *build_page_sound(void) {
    GtkWidget *page = ui_page_container("Sound", "Configure speaker volume, application levels, microphones, and audio devices.");

    double cur_vol = 50.0;
    bool is_muted = false;
    char vol_buf[128] = "";
    if (run_cmd_capture("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", vol_buf, sizeof(vol_buf))) {
        double v = 0.0;
        if (sscanf(vol_buf, "Volume: %lf", &v) == 1) {
            cur_vol = v * 100.0;
            is_muted = (strstr(vol_buf, "[MUTED]") != NULL);
        }
    }

    double cur_in_vol = 65.0;
    bool is_in_muted = false;
    char in_vol_buf[128] = "";
    if (run_cmd_capture("wpctl get-volume @DEFAULT_AUDIO_SOURCE@ 2>/dev/null", in_vol_buf, sizeof(in_vol_buf))) {
        double v = 0.0;
        if (sscanf(in_vol_buf, "Volume: %lf", &v) == 1) {
            cur_in_vol = v * 100.0;
            is_in_muted = (strstr(in_vol_buf, "[MUTED]") != NULL);
        }
    }

    // Output Card
    GtkWidget *c_out = ui_card(page, "OUTPUT & SPEAKERS");
    GtkWidget *sc_vol = ui_scale(cur_vol, 0.0, 100.0, 1.0, 0, on_sound_vol_changed, NULL);
    ui_add_row(c_out, "Output Volume", "Master system playback volume", sc_vol, "audio-volume-high-symbolic", "badge-sound");

    GtkWidget *sw_mute = ui_switch(is_muted, on_sound_mute_changed, NULL);
    ui_add_row(c_out, "Mute Audio", "Mute all sound output immediately", sw_mute, "audio-volume-muted-symbolic", "badge-sound");

    GtkWidget *btn_test = gtk_button_new_with_label("Play Alert Sound");
    gtk_widget_add_css_class(btn_test, "btn-primary");
    g_signal_connect(btn_test, "clicked", G_CALLBACK(on_sound_test_clicked), NULL);
    ui_add_row(c_out, "Sound Test", "Verify audio playback and speaker balance", btn_test, "audio-speakers-symbolic", "badge-sound");

    // Per-Application Volume Mixer Card
    GtkWidget *c_apps = ui_card(page, "APPLICATIONS");
    GtkWidget *apps_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(c_apps), apps_box);

    // Output Devices Card
    GtkWidget *c_sinks = ui_card(page, "OUTPUT DEVICES");

    // Input Card
    GtkWidget *c_in = ui_card(page, "INPUT & MICROPHONE");
    GtkWidget *sc_in = ui_scale(cur_in_vol, 0.0, 100.0, 1.0, 0, on_sound_in_vol_changed, NULL);
    ui_add_row(c_in, "Microphone Volume", "Default recording and microphone input level", sc_in, "audio-input-microphone-symbolic", "badge-sound");

    GtkWidget *sw_in_mute = ui_switch(is_in_muted, on_sound_in_mute_changed, NULL);
    ui_add_row(c_in, "Mute Microphone", "Silence input microphone stream", sw_in_mute, "audio-input-microphone-symbolic", "badge-sound");

    sound_live_t *sl = g_new0(sound_live_t, 1);
    sl->sc_vol = sc_vol;
    sl->sw_mute = sw_mute;
    sl->sc_in = sc_in;
    sl->sw_in_mute = sw_in_mute;
    sl->apps_box = apps_box;
    g_ui_syncing = true;
    sound_apps_rebuild(sl, true);
    g_ui_syncing = false;
    g_timeout_add(2000, on_sound_auto_refresh, sl);

    // Input Devices Card
    GtkWidget *c_sources = ui_card(page, "INPUT DEVICES");

    // Parse wpctl status for sinks and sources
    char st_buf[8192] = "";
    if (run_cmd_capture("wpctl status 2>/dev/null", st_buf, sizeof(st_buf))) {
        char *line = strtok(st_buf, "\n");
        int section = 0; // 1 = Sinks, 2 = Sources
        int sink_count = 0, source_count = 0;

        while (line) {
            char clean[256];
            strncpy(clean, line, sizeof(clean) - 1);
            clean[sizeof(clean) - 1] = '\0';

            if (strstr(clean, "Sinks:")) {
                section = 1;
            } else if (strstr(clean, "Sources:")) {
                section = 2;
            } else if (strstr(clean, "Filters:") || strstr(clean, "Streams:") || strstr(clean, "Video")) {
                section = 0;
            } else if (section != 0) {
                // Check if line contains a device: e.g. " │  *   60. Built-in Audio Analog Stereo        [vol: 0.06]"
                char *dot = strchr(clean, '.');
                if (dot && dot > clean) {
                    bool is_def = (strchr(clean, '*') != NULL);
                    // Find digit before dot
                    char *p = dot - 1;
                    while (p >= clean && (*p == ' ' || *p == '*' || *p == '|')) p--;
                    char *num_end = p + 1;
                    while (p >= clean && *p >= '0' && *p <= '9') p--;
                    char *num_start = p + 1;

                    if (num_start < num_end) {
                        int dev_id = atoi(num_start);
                        char *name_start = dot + 1;
                        while (*name_start == ' ') name_start++;
                        char dev_name[128] = "";
                        strncpy(dev_name, name_start, sizeof(dev_name) - 1);
                        char *bracket = strchr(dev_name, '[');
                        if (bracket) *bracket = '\0';
                        // Trim trailing spaces
                        size_t nlen = strlen(dev_name);
                        while (nlen > 0 && dev_name[nlen - 1] == ' ') dev_name[--nlen] = '\0';

                        if (dev_name[0]) {
                            GtkWidget *ctrl;
                            if (is_def) {
                                ctrl = gtk_label_new("Default");
                                gtk_widget_add_css_class(ctrl, "connected-pill");
                            } else {
                                ctrl = gtk_button_new_with_label("Use Device");
                                g_signal_connect(ctrl, "clicked", G_CALLBACK(on_set_default_sound_device), GINT_TO_POINTER(dev_id));
                            }

                            if (section == 1) {
                                ui_add_row(c_sinks, dev_name, "PipeWire Audio Output", ctrl, "audio-speakers-symbolic",
                                           is_def ? "badge-sound" : "badge-about");
                                sink_count++;
                            } else if (section == 2) {
                                ui_add_row(c_sources, dev_name, "PipeWire Audio Input", ctrl, "audio-input-microphone-symbolic",
                                           is_def ? "badge-wifi" : "badge-about");
                                source_count++;
                            }
                        }
                    }
                }
            }
            line = strtok(NULL, "\n");
        }

        if (sink_count == 0) {
            ui_add_row(c_sinks, "Default Output Device", "Active system sink", NULL, "audio-speakers-symbolic", "badge-sound");
        }
        if (source_count == 0) {
            ui_add_row(c_sources, "Default Input Device", "Active system source", NULL, "audio-input-microphone-symbolic", "badge-wifi");
        }
    }

    return page;
}

// -------------------------------------------------------------
// PAGE: DISPLAYS
// -------------------------------------------------------------

static void on_brightness_changed(double val, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "brightnessctl set %d%% 2>/dev/null", (int)val);
    run_cmd_async(cmd);
}

static void on_night_light_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.night_light = active;
    gsettings_set_bool("org.gnome.settings-daemon.plugins.color", "night-light-enabled", active);
}

static void on_night_light_temp_changed(double val, gpointer user_data) {
    (void)user_data;
    g_config.night_light_temp = (int)val;
    gsettings_set_int("org.gnome.settings-daemon.plugins.color", "night-light-temperature", (int)val);
}

static void on_ui_scale_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const double scale_vals[] = {1.0, 1.25, 1.5, 2.0};
    static const char *const scales[] = {"100%", "125%", "150%", "200%"};
    if (idx >= 0 && idx < 4) {
        g_config.ui_scale = scale_vals[idx];
        if (g_status_label) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Display scale set to %s", scales[idx]);
            gtk_label_set_text(GTK_LABEL(g_status_label), msg);
        }
    }
}

static gboolean on_disp_auto_refresh(gpointer user_data) {
    GtkWidget *sc_br = GTK_WIDGET(user_data);
    if (!g_stack || !sc_br) return G_SOURCE_CONTINUE;
    const char *vis = gtk_stack_get_visible_child_name(GTK_STACK(g_stack));
    if (!vis || strcmp(vis, "display") != 0) return G_SOURCE_CONTINUE;

    char br_buf[128] = "";
    if (run_cmd_capture("brightnessctl -m 2>/dev/null", br_buf, sizeof(br_buf))) {
        char *pct_str = strrchr(br_buf, ',');
        if (pct_str) {
            int p = atoi(pct_str + 1);
            if (p >= 5 && p <= 100 && fabs(gtk_range_get_value(GTK_RANGE(sc_br)) - p) >= 1.0) {
                g_ui_syncing = true;
                gtk_range_set_value(GTK_RANGE(sc_br), p);
                g_ui_syncing = false;
            }
        }
    }
    return G_SOURCE_CONTINUE;
}

GtkWidget *build_page_display(void) {
    GtkWidget *page = ui_page_container("Displays", "Screen resolution, brightness, Night Light and display scaling.");

    double cur_br = 80.0;
    char br_buf[128] = "";
    if (run_cmd_capture("brightnessctl -m 2>/dev/null", br_buf, sizeof(br_buf))) {
        char *pct_str = strrchr(br_buf, ',');
        if (pct_str) {
            int p = atoi(pct_str + 1);
            if (p > 0 && p <= 100) cur_br = p;
        }
    }

    GtkWidget *c_disp = ui_card(page, "SCREEN BRIGHTNESS & RESOLUTION");
    GtkWidget *sc_br = ui_scale(cur_br, 5.0, 100.0, 1.0, 0, on_brightness_changed, NULL);
    ui_add_row(c_disp, "Screen Brightness", "Adjust built-in panel backlighting", sc_br, "display-brightness-symbolic", "badge-display");
    g_timeout_add(2000, on_disp_auto_refresh, sc_br);

    // Dynamic Display Resolution modes
    glob_t globbuf;
    char *modes[32] = {NULL};
    int mode_count = 0;
    if (glob("/sys/class/drm/*/modes", 0, NULL, &globbuf) == 0) {
        for (size_t i = 0; i < globbuf.gl_pathc && mode_count < 30; i++) {
            FILE *f = fopen(globbuf.gl_pathv[i], "r");
            if (f) {
                char mline[64];
                while (fgets(mline, sizeof(mline), f) && mode_count < 30) {
                    char *nl = strchr(mline, '\n');
                    if (nl) *nl = '\0';
                    if (mline[0]) {
                        bool exists = false;
                        for (int k = 0; k < mode_count; k++) {
                            if (strcmp(modes[k], mline) == 0) { exists = true; break; }
                        }
                        if (!exists) {
                            modes[mode_count++] = g_strdup(mline);
                        }
                    }
                }
                fclose(f);
            }
        }
        globfree(&globbuf);
    }
    if (mode_count == 0) {
        modes[0] = g_strdup("1920x1080");
        modes[1] = g_strdup("1366x768");
        modes[2] = g_strdup("1280x720");
        mode_count = 3;
    }
    modes[mode_count] = NULL;

    GtkWidget *mode_dd = ui_dropdown((const char *const *)modes, mode_count, 0, NULL, NULL);
    ui_add_row(c_disp, "Display Resolution", "Active monitor video resolution mode", mode_dd, "video-display-symbolic", "badge-display");

    // Night Light Card
    GtkWidget *c_nl = ui_card(page, "NIGHT LIGHT");
    bool nl_active = g_config.night_light;
    GtkWidget *sw_nl = ui_switch(nl_active, on_night_light_toggled, NULL);
    ui_add_row(c_nl, "Night Light", "Makes screen colours warmer to help prevent eye strain", sw_nl, "weather-clear-night-symbolic", "badge-display");

    int cur_temp = g_config.night_light_temp;
    GtkWidget *sc_temp = ui_scale(cur_temp >= 1700 && cur_temp <= 6500 ? cur_temp : 3500, 1700.0, 5000.0, 100.0, 0, on_night_light_temp_changed, NULL);
    gtk_widget_set_size_request(sc_temp, 160, -1);
    ui_add_row(c_nl, "Color Temperature", "Warmer colours reduce blue light emission", sc_temp, "preferences-system-symbolic", "badge-display");

    // Display Scaling Card
    GtkWidget *c_scale = ui_card(page, "DISPLAY SCALING");
    static const char *const SCALING_OPTIONS[] = { "100% (Standard)", "125%", "150%", "200% (HiDPI / Retina)", NULL };
    int scale_idx = 0;
    if (fabs(g_config.ui_scale - 2.0) < 0.05) scale_idx = 3;
    else if (fabs(g_config.ui_scale - 1.5) < 0.05) scale_idx = 2;
    else if (fabs(g_config.ui_scale - 1.25) < 0.05) scale_idx = 1;
    GtkWidget *dd_scale = ui_dropdown(SCALING_OPTIONS, 4, scale_idx, on_ui_scale_changed, NULL);
    ui_add_row(c_scale, "UI Scale Factor", "Enlarge interface items for higher DPI screens", dd_scale, "zoom-fit-best-symbolic", "badge-display");

    return page;
}

// -------------------------------------------------------------
// PAGE: WORKSPACES
// -------------------------------------------------------------

static GtkWidget *g_ws_spin = NULL;

static void on_ws_spin_changed(GtkSpinButton *spin, gpointer user_data) {
    (void)user_data;
    int count = gtk_spin_button_get_value_as_int(spin);
    if (count < 1) count = 1;
    if (count > 16) count = 16;
    if (count != g_config.num_workspaces) {
        g_config.num_workspaces = count;
        settings_schedule_save();
    }
}

static void on_autofocus_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.workspace_auto_focus = active;
}

static void on_tiling_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.tiling_enabled = active;
}

static void on_tiling_gap_changed(double val, gpointer user_data) {
    (void)user_data;
    g_config.tiling_gap = (int)val;
}

GtkWidget *build_page_workspaces(void) {
    GtkWidget *page = ui_page_container("Workspaces", "Configure virtual workspaces, add or delete spaces, and customize desktop switching.");

    // Workspace Count Card
    GtkWidget *c_cnt = ui_card(page, "WORKSPACE COUNT");
    int cur_ws = g_config.num_workspaces > 0 ? g_config.num_workspaces : 4;
    g_ws_spin = gtk_spin_button_new_with_range(1, 16, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_ws_spin), cur_ws);
    g_signal_connect(g_ws_spin, "value-changed", G_CALLBACK(on_ws_spin_changed), NULL);
    ui_add_row(c_cnt, "Number of Spaces", "Choose between 1 and 16 virtual desktops", g_ws_spin, "view-grid-symbolic", "badge-workspaces");

    // Window Tiling Card
    GtkWidget *c_tile = ui_card(page, "WINDOW TILING (HYPRLAND STYLE)");
    GtkWidget *sw_tile = ui_switch(g_config.tiling_enabled, on_tiling_toggled, NULL);
    ui_add_row(c_tile, "Dynamic Window Tiling",
               "Automatically arrange windows in a Hyprland-style Dwindle spiral layout (off by default). Press Super + V to float/tile, or Super + Drag to swap tiles.",
               sw_tile, "view-grid-symbolic", "badge-workspaces");

    GtkWidget *sc_gap = ui_scale(g_config.tiling_gap >= 0 ? g_config.tiling_gap : 10, 0, 32, 1, 0, on_tiling_gap_changed, NULL);
    ui_add_row(c_tile, "Tiling Window Gaps", "Spacing in pixels between tiled windows and screen edges (0–32 px)",
               sc_gap, "preferences-system-windows-symbolic", "badge-appearance");

    // Focus Card
    GtkWidget *c_focus = ui_card(page, "WINDOW FOCUS");
    GtkWidget *sw_af = ui_switch(g_config.workspace_auto_focus, on_autofocus_toggled, NULL);
    ui_add_row(c_focus, "Auto-Focus on Space Switch", "Automatically focus the frontmost window when switching between workspaces",
               sw_af, "preferences-system-windows-symbolic", "badge-workspaces");

    // Navigation Guide Card
    GtkWidget *c_nav = ui_card(page, "GESTURES & NAVIGATION");
    ui_add_row(c_nav, "Trackpad Switching", "Swipe left or right with 3 fingers to move smoothly between adjacent workspaces", NULL, "input-touchpad-symbolic", "badge-gestures");
    ui_add_row(c_nav, "Mission Control", "Swipe up with 3 fingers to view all active workspaces in the top Spaces bar", NULL, "view-grid-symbolic", "badge-workspaces");
    ui_add_row(c_nav, "Keyboard Navigation", "Use Ctrl + Alt + Left/Right arrows to instantly switch workspaces", NULL, "input-keyboard-symbolic", "badge-keyboard");

    return page;
}

// -------------------------------------------------------------
// PAGE: MOUSE & TOUCHPAD
// -------------------------------------------------------------

static void on_tp_tap_to_click(bool active, gpointer user_data) {
    (void)user_data;
    gsettings_set_bool("org.gnome.desktop.peripherals.touchpad", "tap-to-click", active);
}

static void on_natural_scroll_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.natural_scroll = active;
    gsettings_set_bool("org.gnome.desktop.peripherals.touchpad", "natural-scroll", active);
}

static void on_dwt_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.disable_while_typing = active;
    gsettings_set_bool("org.gnome.desktop.peripherals.touchpad", "disable-while-typing", active);
}

static void on_mouse_speed_changed(double val, gpointer user_data) {
    (void)user_data;
    g_config.mouse_speed = val;
    gsettings_set_double("org.gnome.desktop.peripherals.mouse", "speed", val);
}

static void on_mouse_left_handed_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.mouse_left_handed = active;
    gsettings_set_bool("org.gnome.desktop.peripherals.mouse", "left-handed", active);
}

static void on_mouse_natural_scroll_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.mouse_natural_scroll = active;
    gsettings_set_bool("org.gnome.desktop.peripherals.mouse", "natural-scroll", active);
}

static void on_smooth_wheel_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.smooth_wheel_scroll = active;
}

GtkWidget *build_page_mouse(void) {
    GtkWidget *page = ui_page_container("Mouse & Touchpad", "Pointer speed, natural scrolling, tap-to-click and gesture acceleration.");

    // Touchpad Card
    GtkWidget *c_tp = ui_card(page, "TOUCHPAD");

    bool tap = gsettings_get_bool("org.gnome.desktop.peripherals.touchpad", "tap-to-click", true);
    GtkWidget *sw_tap = ui_switch(tap, on_tp_tap_to_click, NULL);
    ui_add_row(c_tp, "Tap to Click", "Tap with one finger to click, two fingers to right-click", sw_tap, "input-mouse-symbolic", "badge-mouse");

    GtkWidget *sw_nat = ui_switch(g_config.natural_scroll, on_natural_scroll_toggled, NULL);
    ui_add_row(c_tp, "Natural Scrolling (Touchpad)", "Content tracks finger movement directly (reverse direction)", sw_nat, "input-mouse-symbolic", "badge-mouse");

    GtkWidget *sw_dwt = ui_switch(g_config.disable_while_typing, on_dwt_toggled, NULL);
    ui_add_row(c_tp, "Lock While Typing", "Prevent accidental palm taps while working on the keyboard", sw_dwt, "input-keyboard-symbolic", "badge-mouse");

    // Physical Mouse Card
    GtkWidget *c_mouse = ui_card(page, "PHYSICAL MOUSE");

    double m_speed = g_config.mouse_speed;
    if (m_speed < -1.0) m_speed = -1.0;
    if (m_speed > 1.0) m_speed = 1.0;
    GtkWidget *sc_m_speed = ui_scale(m_speed, -1.0, 1.0, 0.05, 2, on_mouse_speed_changed, NULL);
    ui_add_row(c_mouse, "Mouse Speed", "Primary pointer tracking velocity", sc_m_speed, "input-mouse-symbolic", "badge-mouse");

    GtkWidget *sw_left = ui_switch(g_config.mouse_left_handed, on_mouse_left_handed_toggled, NULL);
    ui_add_row(c_mouse, "Left-Handed Mouse", "Swap primary left and right click buttons", sw_left, "input-mouse-symbolic", "badge-mouse");

    GtkWidget *sw_mouse_nat = ui_switch(g_config.mouse_natural_scroll, on_mouse_natural_scroll_toggled, NULL);
    ui_add_row(c_mouse, "Natural Scrolling (Mouse)", "Invert physical mouse wheel scroll direction independently from touchpad", sw_mouse_nat, "input-mouse-symbolic", "badge-mouse");

    GtkWidget *sw_wheel = ui_switch(g_config.smooth_wheel_scroll, on_smooth_wheel_toggled, NULL);
    ui_add_row(c_mouse, "Smooth Mouse Wheel Scroll", "Kinetic inertia for mouse wheel (auto-paused in locked-pointer games)", sw_wheel, "input-mouse-symbolic", "badge-mouse");

    return page;
}

// -------------------------------------------------------------
// PAGE: KEYBOARD
// -------------------------------------------------------------

static void on_layout_changed(const char *text, gpointer user_data) {
    (void)user_data;
    strncpy(g_config.kb_layout, text, sizeof(g_config.kb_layout) - 1);
}

static void on_variant_changed(const char *text, gpointer user_data) {
    (void)user_data;
    strncpy(g_config.kb_variant, text, sizeof(g_config.kb_variant) - 1);
}

static void on_model_changed(const char *text, gpointer user_data) {
    (void)user_data;
    strncpy(g_config.kb_model, text, sizeof(g_config.kb_model) - 1);
}

static void on_options_changed(const char *text, gpointer user_data) {
    (void)user_data;
    strncpy(g_config.kb_options, text, sizeof(g_config.kb_options) - 1);
}

static GtkWidget *g_custom_shortcuts_card = NULL;
static GtkWidget *g_shortcut_err_banner = NULL;

static void shortcut_show_error(const char *msg) {
    if (!g_shortcut_err_banner) return;
    if (msg && msg[0]) {
        gtk_label_set_text(GTK_LABEL(g_shortcut_err_banner), msg);
        gtk_widget_set_visible(g_shortcut_err_banner, TRUE);
    } else {
        gtk_widget_set_visible(g_shortcut_err_banner, FALSE);
    }
}

static bool is_dedicated_non_typing_key(const char *k) {
    if (!k || !*k) return false;
    if (strncasecmp(k, "XF86", 4) == 0) return true;
    if (strcasecmp(k, "Print") == 0 || strcasecmp(k, "Pause") == 0 ||
        strcasecmp(k, "Insert") == 0 || strcasecmp(k, "Menu") == 0) return true;
    if ((k[0] == 'F' || k[0] == 'f') && k[1] >= '1' && k[1] <= '9') {
        int n = atoi(k + 1);
        if (n >= 1 && n <= 24) return true;
    }
    return false;
}

static void normalize_shortcut_combo(const char *combo, char *norm_out, size_t norm_cap,
                                     bool *out_super, bool *out_ctrl, bool *out_alt, bool *out_shift,
                                     char *key_out, size_t key_cap) {
    bool has_super = false, has_ctrl = false, has_alt = false, has_shift = false;
    char key[64] = "";
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", combo ? combo : "");

    char *saveptr = NULL;
    char *tok = strtok_r(buf, "+- ", &saveptr);
    while (tok) {
        if (strcasecmp(tok, "super") == 0 || strcasecmp(tok, "logo") == 0 ||
            strcasecmp(tok, "win") == 0 || strcasecmp(tok, "mod4") == 0) {
            has_super = true;
        } else if (strcasecmp(tok, "ctrl") == 0 || strcasecmp(tok, "control") == 0) {
            has_ctrl = true;
        } else if (strcasecmp(tok, "alt") == 0 || strcasecmp(tok, "mod1") == 0) {
            has_alt = true;
        } else if (strcasecmp(tok, "shift") == 0) {
            has_shift = true;
        } else if (*tok) {
            snprintf(key, sizeof(key), "%s", tok);
        }
        tok = strtok_r(NULL, "+- ", &saveptr);
    }

    if (out_super) *out_super = has_super;
    if (out_ctrl) *out_ctrl = has_ctrl;
    if (out_alt) *out_alt = has_alt;
    if (out_shift) *out_shift = has_shift;
    if (key_out && key_cap > 0) snprintf(key_out, key_cap, "%s", key);

    if (norm_out && norm_cap > 0) {
        char klow[64] = "";
        for (size_t i = 0; key[i] && i + 1 < sizeof(klow); i++) {
            klow[i] = (char)g_ascii_tolower(key[i]);
        }
        snprintf(norm_out, norm_cap, "%s%s%s%s%s",
                 has_super ? "super+" : "",
                 has_ctrl  ? "ctrl+"  : "",
                 has_alt   ? "alt+"   : "",
                 has_shift ? "shift+" : "",
                 klow);
    }
}

static bool validate_shortcut_combo(const char *combo, const char *self_ptr, bool allow_empty,
                                    char *err_buf, size_t err_cap) {
    char trimmed[128] = "";
    if (combo) {
        const char *p = combo;
        while (*p == ' ' || *p == '\t') p++;
        snprintf(trimmed, sizeof(trimmed), "%s", p);
        size_t len = strlen(trimmed);
        while (len > 0 && (trimmed[len - 1] == ' ' || trimmed[len - 1] == '\t')) trimmed[--len] = '\0';
    }

    if (!trimmed[0] || strcasecmp(trimmed, "none") == 0) {
        if (allow_empty) return true;
        snprintf(err_buf, err_cap, "Blocked: shortcut combination cannot be empty.");
        return false;
    }

    bool has_super = false, has_ctrl = false, has_alt = false, has_shift = false;
    char key[64] = "", norm[128] = "";
    normalize_shortcut_combo(trimmed, norm, sizeof(norm),
                             &has_super, &has_ctrl, &has_alt, &has_shift,
                             key, sizeof(key));

    // Rule 1: Modifier-only shortcuts (Ctrl, Alt, Shift, Ctrl+Alt, etc.) are blocked except standalone Super
    if (!key[0]) {
        if (!(has_super && !has_ctrl && !has_alt && !has_shift)) {
            snprintf(err_buf, err_cap,
                     "Blocked: \"%s\" uses only modifier keys (Ctrl/Alt/Shift). Only standalone Super is allowed without a key.",
                     trimmed);
            return false;
        }
    } else if (!has_super && !has_ctrl && !has_alt) {
        // Rule 2: Plain letters/numbers/text keys without Super, Ctrl, or Alt are blocked
        if (!is_dedicated_non_typing_key(key)) {
            snprintf(err_buf, err_cap,
                     "Blocked: \"%s\" has no Super, Ctrl, or Alt modifier and would interfere with normal typing.",
                     trimmed);
            return false;
        }
    }

    // Rule 3: Duplicate shortcut check across all system & custom shortcuts
    struct { const char *name; const char *field; } sys_all[] = {
        { "Clipboard Menu",   g_config.clipboard_shortcut },
        { "Switch Layout",    g_config.sc_switch_layout },
        { "Lock Screen",      g_config.sc_lock_screen },
        { "Close Window",     g_config.sc_close_window },
        { "Minimize Window",  g_config.sc_minimize_window },
        { "Maximize Window",  g_config.sc_maximize_window },
        { "Toggle Floating",  g_config.sc_toggle_floating },
        { "Tile Left",        g_config.sc_tile_left },
        { "Tile Right",       g_config.sc_tile_right },
        { "Mission Control",  g_config.sc_mission_control },
        { "Launchpad",        g_config.sc_launchpad },
        { "Control Center",   g_config.sc_control_center },
        { "Full Screenshot",  g_config.sc_screenshot },
        { "Area Screenshot",  g_config.sc_screenshot_region },
        { "Screen Recording", g_config.sc_screen_record },
        { "Volume Up",        g_config.sc_volume_up },
        { "Volume Down",      g_config.sc_volume_down },
        { "Mute Audio",       g_config.sc_volume_mute },
        { "Brightness Up",    g_config.sc_brightness_up },
        { "Brightness Down",  g_config.sc_brightness_down },
    };
    for (size_t i = 0; i < sizeof(sys_all) / sizeof(sys_all[0]); i++) {
        if (sys_all[i].field == self_ptr || !sys_all[i].field[0]) continue;
        char other_norm[128] = "";
        normalize_shortcut_combo(sys_all[i].field, other_norm, sizeof(other_norm),
                                 NULL, NULL, NULL, NULL, NULL, 0);
        if (other_norm[0] && strcmp(norm, other_norm) == 0) {
            snprintf(err_buf, err_cap, "Blocked: shortcut \"%s\" is already assigned to \"%s\".",
                     trimmed, sys_all[i].name);
            return false;
        }
    }
    for (int i = 0; i < g_config.custom_shortcuts_count; i++) {
        if (g_config.custom_shortcuts[i].combo == self_ptr || !g_config.custom_shortcuts[i].combo[0]) continue;
        char other_norm[128] = "";
        normalize_shortcut_combo(g_config.custom_shortcuts[i].combo, other_norm, sizeof(other_norm),
                                 NULL, NULL, NULL, NULL, NULL, 0);
        if (other_norm[0] && strcmp(norm, other_norm) == 0) {
            snprintf(err_buf, err_cap, "Blocked: shortcut \"%s\" is already assigned to \"%s\".",
                     trimmed, g_config.custom_shortcuts[i].name[0] ? g_config.custom_shortcuts[i].name : "Custom Shortcut");
            return false;
        }
    }

    return true;
}

static void on_sys_shortcut_changed(const char *text, gpointer user_data) {
    char *dst = (char *)user_data;
    if (!dst) return;
    char err[256] = "";
    if (!validate_shortcut_combo(text, dst, true, err, sizeof(err))) {
        shortcut_show_error(err);
        return;
    }
    shortcut_show_error(NULL);
    snprintf(dst, 64, "%s", text ? text : "");
}

static void on_remove_custom_shortcut_clicked(GtkButton *btn, gpointer user_data);
static void rebuild_custom_shortcuts_list(void);

static void on_remove_custom_shortcut_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    if (idx < 0 || idx >= g_config.custom_shortcuts_count) return;

    for (int i = idx; i < g_config.custom_shortcuts_count - 1; i++) {
        g_config.custom_shortcuts[i] = g_config.custom_shortcuts[i + 1];
    }
    g_config.custom_shortcuts_count--;
    memset(&g_config.custom_shortcuts[g_config.custom_shortcuts_count], 0, sizeof(custom_shortcut_t));

    settings_schedule_save();
    rebuild_custom_shortcuts_list();
}

static void on_custom_shortcut_name_edited(GtkEditable *ed, gpointer user_data) {
    int idx = GPOINTER_TO_INT(user_data);
    if (idx < 0 || idx >= g_config.custom_shortcuts_count) return;
    const char *txt = gtk_editable_get_text(ed);
    snprintf(g_config.custom_shortcuts[idx].name, sizeof(g_config.custom_shortcuts[0].name),
             "%s", txt ? txt : "");
    settings_schedule_save();
}

static void on_custom_shortcut_combo_edited(GtkEditable *ed, gpointer user_data) {
    int idx = GPOINTER_TO_INT(user_data);
    if (idx < 0 || idx >= g_config.custom_shortcuts_count) return;
    const char *txt = gtk_editable_get_text(ed);
    char err[256] = "";
    if (!validate_shortcut_combo(txt, g_config.custom_shortcuts[idx].combo, false, err, sizeof(err))) {
        shortcut_show_error(err);
        return;
    }
    shortcut_show_error(NULL);
    snprintf(g_config.custom_shortcuts[idx].combo, sizeof(g_config.custom_shortcuts[0].combo),
             "%s", txt ? txt : "");
    settings_schedule_save();
}

static void on_custom_shortcut_cmd_edited(GtkEditable *ed, gpointer user_data) {
    int idx = GPOINTER_TO_INT(user_data);
    if (idx < 0 || idx >= g_config.custom_shortcuts_count) return;
    const char *txt = gtk_editable_get_text(ed);
    snprintf(g_config.custom_shortcuts[idx].command, sizeof(g_config.custom_shortcuts[0].command),
             "%s", txt ? txt : "");
    settings_schedule_save();
}

static void rebuild_custom_shortcuts_list(void) {
    if (!g_custom_shortcuts_card) return;

    GtkWidget *child = gtk_widget_get_first_child(g_custom_shortcuts_card);
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(GTK_BOX(g_custom_shortcuts_card), child);
        child = next;
    }

    if (g_config.custom_shortcuts_count == 0) {
        ui_add_row(g_custom_shortcuts_card, "No Custom Shortcuts", "Use the form below to configure custom hotkeys.", NULL, "input-keyboard-symbolic", "badge-keyboard");
        return;
    }

    for (int i = 0; i < g_config.custom_shortcuts_count; i++) {
        GtkWidget *row_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(row_box, "card-row");
        gtk_widget_set_valign(row_box, GTK_ALIGN_CENTER);

        GtkWidget *en_name = gtk_entry_new();
        gtk_editable_set_text(GTK_EDITABLE(en_name), g_config.custom_shortcuts[i].name);
        gtk_entry_set_placeholder_text(GTK_ENTRY(en_name), "Name");
        gtk_widget_set_size_request(en_name, 110, -1);
        gtk_widget_set_hexpand(en_name, TRUE);
        g_signal_connect(en_name, "changed", G_CALLBACK(on_custom_shortcut_name_edited), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(row_box), en_name);

        GtkWidget *en_combo = gtk_entry_new();
        gtk_editable_set_text(GTK_EDITABLE(en_combo), g_config.custom_shortcuts[i].combo);
        gtk_entry_set_placeholder_text(GTK_ENTRY(en_combo), "Combo");
        gtk_widget_add_css_class(en_combo, "mono");
        gtk_widget_set_size_request(en_combo, 125, -1);
        g_signal_connect(en_combo, "changed", G_CALLBACK(on_custom_shortcut_combo_edited), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(row_box), en_combo);

        GtkWidget *en_cmd = gtk_entry_new();
        gtk_editable_set_text(GTK_EDITABLE(en_cmd), g_config.custom_shortcuts[i].command);
        gtk_entry_set_placeholder_text(GTK_ENTRY(en_cmd), "Command");
        gtk_widget_set_size_request(en_cmd, 130, -1);
        gtk_widget_set_hexpand(en_cmd, TRUE);
        g_signal_connect(en_cmd, "changed", G_CALLBACK(on_custom_shortcut_cmd_edited), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(row_box), en_cmd);

        GtkWidget *btn_del = gtk_button_new_with_label("Delete");
        gtk_widget_add_css_class(btn_del, "btn-destructive");
        g_signal_connect(btn_del, "clicked", G_CALLBACK(on_remove_custom_shortcut_clicked), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(row_box), btn_del);

        gtk_box_append(GTK_BOX(g_custom_shortcuts_card), row_box);
    }
}

typedef struct {
    GtkWidget *en_name;
    GtkWidget *en_combo;
    GtkWidget *en_cmd;
} shortcut_form_t;

static void on_add_custom_shortcut_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    shortcut_form_t *form = (shortcut_form_t *)user_data;
    if (!form) return;

    const char *name = gtk_editable_get_text(GTK_EDITABLE(form->en_name));
    const char *combo = gtk_editable_get_text(GTK_EDITABLE(form->en_combo));
    const char *cmd = gtk_editable_get_text(GTK_EDITABLE(form->en_cmd));

    if (!combo || !*combo || !cmd || !*cmd) {
        shortcut_show_error("Blocked: both Key Combination and Command are required.");
        return;
    }
    char err[256] = "";
    if (!validate_shortcut_combo(combo, NULL, false, err, sizeof(err))) {
        shortcut_show_error(err);
        return;
    }
    shortcut_show_error(NULL);
    if (g_config.custom_shortcuts_count >= MAX_CUSTOM_SHORTCUTS) return;

    int idx = g_config.custom_shortcuts_count++;
    snprintf(g_config.custom_shortcuts[idx].name, sizeof(g_config.custom_shortcuts[0].name),
             "%s", (name && *name) ? name : cmd);
    snprintf(g_config.custom_shortcuts[idx].combo, sizeof(g_config.custom_shortcuts[0].combo),
             "%s", combo);
    snprintf(g_config.custom_shortcuts[idx].command, sizeof(g_config.custom_shortcuts[0].command),
             "%s", cmd);

    settings_schedule_save();

    gtk_editable_set_text(GTK_EDITABLE(form->en_name), "");
    gtk_editable_set_text(GTK_EDITABLE(form->en_combo), "");
    gtk_editable_set_text(GTK_EDITABLE(form->en_cmd), "");

    rebuild_custom_shortcuts_list();
}

GtkWidget *build_page_keyboard(void) {
    GtkWidget *page = ui_page_container("Keyboard", "Configure layout, input sources and keyboard shortcuts.");

    g_shortcut_err_banner = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(g_shortcut_err_banner), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(g_shortcut_err_banner), TRUE);
    gtk_widget_add_css_class(g_shortcut_err_banner, "status-banner");
    gtk_widget_add_css_class(g_shortcut_err_banner, "status-banner-err");
    gtk_widget_set_visible(g_shortcut_err_banner, FALSE);
    gtk_box_append(GTK_BOX(page), g_shortcut_err_banner);

    // Input Sources & Layout Card
    GtkWidget *c_layout = ui_card(page, "INPUT SOURCES & LAYOUT");
    GtkWidget *en_lay = ui_entry(g_config.kb_layout[0] ? g_config.kb_layout : "us,ua", "e.g. us,ua", on_layout_changed, NULL);
    ui_add_row(c_layout, "Layouts", "Comma separated XKB layouts, e.g. us,ua", en_lay, "input-keyboard-symbolic", "badge-keyboard");

    GtkWidget *en_var = ui_entry(g_config.kb_variant, "e.g. ,winkeysenhanced", on_variant_changed, NULL);
    ui_add_row(c_layout, "Variants", "One variant per layout, e.g. ,winkeysenhanced", en_var, "preferences-system-symbolic", "badge-keyboard");

    GtkWidget *en_mod = ui_entry(g_config.kb_model[0] ? g_config.kb_model : "pc105", "Usually pc105", on_model_changed, NULL);
    ui_add_row(c_layout, "Model", "Hardware keyboard model definition", en_mod, "input-keyboard-symbolic", "badge-keyboard");

    GtkWidget *en_opt = ui_entry(g_config.kb_options, "e.g. grp:alt_shift_toggle", on_options_changed, NULL);
    ui_add_row(c_layout, "Options", "XKB options for layout switching", en_opt, "preferences-system-symbolic", "badge-keyboard");

    // System Shortcuts Card (all remappable; leave empty to disable)
    GtkWidget *c_sys_sc = ui_card(page, "SYSTEM SHORTCUTS");
    struct {
        const char *title;
        const char *sub;
        char *field;
        const char *placeholder;
    } sys_sc[] = {
        { "Clipboard Menu",          "Toggle floating clipboard & drop-shelf",     g_config.clipboard_shortcut,    "e.g. Super+V" },
        { "Switch Layout",           "Cycle keyboard input layouts",               g_config.sc_switch_layout,      "e.g. Super+Space" },
        { "Lock Screen",             "Lock current session",                       g_config.sc_lock_screen,        "e.g. Super+L" },
        { "Close Window",            "Close active window",                        g_config.sc_close_window,       "e.g. Super+Q" },
        { "Minimize Window",         "Minimize active window to dock",             g_config.sc_minimize_window,    "e.g. Super+M" },
        { "Maximize Window",         "Toggle maximize on active window",           g_config.sc_maximize_window,    "e.g. Super+F" },
        { "Toggle Floating (Tiling)","Float or tile active window",                g_config.sc_toggle_floating,    "e.g. Super+Shift+V" },
        { "Tile Window Left",        "Snap active window to left half",            g_config.sc_tile_left,          "e.g. Super+Left" },
        { "Tile Window Right",       "Snap active window to right half",           g_config.sc_tile_right,         "e.g. Super+Right" },
        { "Mission Control",         "Open workspace & window overview",           g_config.sc_mission_control,    "Disabled (set e.g. Super+Up)" },
        { "Launchpad",               "Open application launcher",                  g_config.sc_launchpad,          "Disabled (set e.g. Super+A)" },
        { "Control Center",          "Toggle quick settings panel",                g_config.sc_control_center,     "e.g. Super+C" },
        { "Full Screenshot",         "Capture screen or stop recording",           g_config.sc_screenshot,         "e.g. Print" },
        { "Area Screenshot",         "Capture selected screen region",             g_config.sc_screenshot_region,  "e.g. Shift+Print" },
        { "Screen Recording",        "Start or stop screen recording",             g_config.sc_screen_record,      "e.g. Super+Shift+R" },
        { "Volume Up",               "Increase audio volume",                      g_config.sc_volume_up,          "e.g. Super+equal" },
        { "Volume Down",             "Decrease audio volume",                      g_config.sc_volume_down,        "e.g. Super+minus" },
        { "Mute Audio",              "Toggle audio mute",                          g_config.sc_volume_mute,        "Disabled" },
        { "Brightness Up",           "Increase screen brightness",                 g_config.sc_brightness_up,      "Disabled" },
        { "Brightness Down",         "Decrease screen brightness",                 g_config.sc_brightness_down,    "Disabled" },
    };
    for (size_t i = 0; i < sizeof(sys_sc) / sizeof(sys_sc[0]); i++) {
        GtkWidget *en = ui_entry(sys_sc[i].field, sys_sc[i].placeholder, on_sys_shortcut_changed, sys_sc[i].field);
        gtk_widget_add_css_class(en, "mono");
        ui_add_row(c_sys_sc, sys_sc[i].title, sys_sc[i].sub, en, "input-keyboard-symbolic", "badge-keyboard");
    }

    // Custom Shortcuts Card (editable inline)
    GtkWidget *c_custom = ui_card(page, "CUSTOM KEYBOARD SHORTCUTS");
    g_custom_shortcuts_card = c_custom;
    rebuild_custom_shortcuts_list();

    // Add Custom Shortcut Card
    GtkWidget *c_add = ui_card(page, "ADD CUSTOM SHORTCUT");
    shortcut_form_t *form = g_new0(shortcut_form_t, 1);

    form->en_name = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(form->en_name), "e.g. Browser, File Manager, Music");
    gtk_widget_set_hexpand(form->en_name, FALSE);
    gtk_widget_set_size_request(form->en_name, 220, -1);
    ui_add_row(c_add, "Shortcut Name", "Friendly title for this shortcut action", form->en_name, "document-properties-symbolic", "badge-keyboard");

    form->en_combo = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(form->en_combo), "e.g. Super+Return, Ctrl+Alt+T, Super+B");
    gtk_widget_set_hexpand(form->en_combo, FALSE);
    gtk_widget_set_size_request(form->en_combo, 220, -1);
    ui_add_row(c_add, "Key Combination", "Modifiers (Super, Ctrl, Alt, Shift) + Key", form->en_combo, "preferences-desktop-keyboard-shortcuts-symbolic", "badge-keyboard");

    form->en_cmd = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(form->en_cmd), "e.g. foot, firefox, nautilus, btop");
    gtk_widget_set_hexpand(form->en_cmd, FALSE);
    gtk_widget_set_size_request(form->en_cmd, 220, -1);
    ui_add_row(c_add, "Command", "Application executable or shell command to run", form->en_cmd, "utilities-terminal-symbolic", "badge-keyboard");

    GtkWidget *btn_add = gtk_button_new_with_label("+ Add Shortcut");
    gtk_widget_add_css_class(btn_add, "btn-primary");
    g_signal_connect(btn_add, "clicked", G_CALLBACK(on_add_custom_shortcut_clicked), form);
    g_signal_connect(form->en_name, "activate", G_CALLBACK(on_add_custom_shortcut_clicked), form);
    g_signal_connect(form->en_combo, "activate", G_CALLBACK(on_add_custom_shortcut_clicked), form);
    g_signal_connect(form->en_cmd, "activate", G_CALLBACK(on_add_custom_shortcut_clicked), form);

    ui_add_row(c_add, "Save Shortcut", "Register and activate this hotkey across AuraDE", btn_add, "emblem-default-symbolic", "badge-keyboard");

    return page;
}

// -------------------------------------------------------------
// PAGE: APPEARANCE
// -------------------------------------------------------------

static GtkWidget *g_wallpaper_label = NULL;
static GtkWidget *g_win_opacity_box = NULL;

static void on_dark_mode_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.dark_mode = active;
    apply_theme(active);
    gsettings_set_string("org.gnome.desktop.interface", "color-scheme", active ? "prefer-dark" : "prefer-light");
}

static GtkWidget *g_accent_color_btn = NULL;
static gboolean g_updating_accent_btn = FALSE;

static void apply_accent_hex(const char *hex, gboolean update_picker) {
    if (!hex || !hex[0]) return;
    snprintf(g_config.accent_color, sizeof(g_config.accent_color), "%s", hex);
    if (update_picker && g_accent_color_btn) {
        GdkRGBA rgba;
        if (gdk_rgba_parse(&rgba, hex)) {
            g_updating_accent_btn = TRUE;
            gtk_color_dialog_button_set_rgba(GTK_COLOR_DIALOG_BUTTON(g_accent_color_btn), &rgba);
            g_updating_accent_btn = FALSE;
        }
    }
    apply_theme(g_config.dark_mode);
    settings_schedule_save();
}

static void on_accent_color_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    apply_accent_hex((const char *)user_data, TRUE);
}

static void on_custom_accent_rgba_changed(GObject *obj, GParamSpec *pspec, gpointer user_data) {
    (void)pspec;
    (void)user_data;
    if (g_updating_accent_btn) return;
    const GdkRGBA *rgba = gtk_color_dialog_button_get_rgba(GTK_COLOR_DIALOG_BUTTON(obj));
    if (!rgba) return;
    int r = (int)(rgba->red * 255.0 + 0.5);
    int g = (int)(rgba->green * 255.0 + 0.5);
    int b = (int)(rgba->blue * 255.0 + 0.5);
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    char hex[16];
    snprintf(hex, sizeof(hex), "#%02X%02X%02X", r, g, b);
    apply_accent_hex(hex, FALSE);
}

static void on_tinted_icons_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.tinted_icons = active;
    settings_schedule_save();
}

static void on_custom_css_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.custom_css_enabled = active;
    settings_schedule_save();
}

#define MAX_CURSOR_THEMES 48
static char g_cursor_theme_buf[MAX_CURSOR_THEMES][64];
static const char *g_cursor_themes[MAX_CURSOR_THEMES + 1];
static int g_cursor_theme_count = 0;

static void scan_cursor_themes(void) {
    g_cursor_theme_count = 0;
    const char *home = getenv("HOME");
    char p1[512] = "", p2[512] = "";
    if (home && *home) {
        snprintf(p1, sizeof(p1), "%s/.local/share/icons", home);
        snprintf(p2, sizeof(p2), "%s/.icons", home);
    }
    const char *dirs[] = { p1, p2, "/usr/local/share/icons", "/usr/share/icons", NULL };
    for (int d = 0; dirs[d]; d++) {
        if (!dirs[d][0]) continue;
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL && g_cursor_theme_count < MAX_CURSOR_THEMES) {
            if (ent->d_name[0] == '.') continue;
            if (strcmp(ent->d_name, "default") == 0) continue;
            char cdir[768];
            snprintf(cdir, sizeof(cdir), "%s/%s/cursors", dirs[d], ent->d_name);
            struct stat st;
            if (stat(cdir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            bool dup = false;
            for (int i = 0; i < g_cursor_theme_count; i++) {
                if (strcmp(g_cursor_theme_buf[i], ent->d_name) == 0) { dup = true; break; }
            }
            if (!dup) {
                snprintf(g_cursor_theme_buf[g_cursor_theme_count], sizeof(g_cursor_theme_buf[0]), "%s", ent->d_name);
                g_cursor_themes[g_cursor_theme_count] = g_cursor_theme_buf[g_cursor_theme_count];
                g_cursor_theme_count++;
            }
        }
        closedir(dir);
    }
    if (g_cursor_theme_count == 0) {
        static const char *const fallback[] = { "Aura-Circle", "Adwaita" };
        for (int i = 0; i < 2; i++) {
            snprintf(g_cursor_theme_buf[i], sizeof(g_cursor_theme_buf[0]), "%s", fallback[i]);
            g_cursor_themes[i] = g_cursor_theme_buf[i];
        }
        g_cursor_theme_count = 2;
    }
    g_cursor_themes[g_cursor_theme_count] = NULL;
}

static void on_cursor_theme_changed(int idx, gpointer user_data) {
    (void)user_data;
    if (idx >= 0 && idx < g_cursor_theme_count) {
        const char *theme = g_cursor_themes[idx];
        gsettings_set_string("org.gnome.desktop.interface", "cursor-theme", theme);
        snprintf(g_config.cursor_theme, sizeof(g_config.cursor_theme), "%s", theme);
        settings_schedule_save();
        if (g_status_label) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Cursor theme set to %s", theme);
            gtk_label_set_text(GTK_LABEL(g_status_label), msg);
        }
    }
}

static void on_cursor_size_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const int sizes[] = {24, 32, 48, 64};
    if (idx >= 0 && idx < 4) {
        gsettings_set_int("org.gnome.desktop.interface", "cursor-size", sizes[idx]);
        g_config.cursor_size = sizes[idx];
        settings_schedule_save();
        if (g_status_label) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Cursor size set to %dpx", sizes[idx]);
            gtk_label_set_text(GTK_LABEL(g_status_label), msg);
        }
    }
}

static void on_wallpaper_file_chosen(GtkFileDialog *dialog, GAsyncResult *res, gpointer user_data) {
    (void)user_data;
    GFile *file = gtk_file_dialog_open_finish(dialog, res, NULL);
    if (file) {
        char *path = g_file_get_path(file);
        if (path) {
            strncpy(g_config.wallpaper_path, path, sizeof(g_config.wallpaper_path) - 1);
            if (g_wallpaper_label) {
                gtk_label_set_text(GTK_LABEL(g_wallpaper_label), path);
            }
            settings_schedule_save();
            g_free(path);
        }
        g_object_unref(file);
    }
}

static void on_choose_wallpaper_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    GtkFileDialog *dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, "Choose a desktop wallpaper");
    gtk_file_dialog_open(dialog, GTK_WINDOW(g_main_window), NULL, (GAsyncReadyCallback)on_wallpaper_file_chosen, NULL);
}

static void on_clear_wallpaper_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    g_config.wallpaper_path[0] = '\0';
    if (g_wallpaper_label) {
        gtk_label_set_text(GTK_LABEL(g_wallpaper_label), "Built-in dynamic gradient");
    }
    settings_schedule_save();
}

static void on_music_pill_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.music_pill_enabled = active;
}

static void on_music_pill_pos_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const char *const pos_values[] = {"topbar_center", "dock_left", "dock_right", "disabled"};
    if (idx >= 0 && idx < 4) {
        strncpy(g_config.music_pill_position, pos_values[idx], sizeof(g_config.music_pill_position) - 1);
    }
}

static void on_desktop_icons_enabled_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.desktop_icons_enabled = active;
}

static void on_desktop_icon_size_changed(double val, gpointer user_data) {
    (void)user_data;
    g_config.desktop_icon_size = (int)lround(val);
}

static void on_launchpad_style_changed(int idx, gpointer user_data) {
    (void)user_data;
    snprintf(g_config.launchpad_style, sizeof(g_config.launchpad_style), "%s",
             (idx == 1) ? "fullscreen" : "window");
}

static int lp_count_hidden_apps(void) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) return 0;
    char path[512];
    snprintf(path, sizeof(path), "%s/.config/aurade/launchpad_layout.json", home);
    struct json_object *root = json_object_from_file(path);
    if (!root || !json_object_is_type(root, json_type_array)) {
        if (root) json_object_put(root);
        return 0;
    }
    int hidden = 0;
    int len = json_object_array_length(root);
    for (int i = 0; i < len; i++) {
        struct json_object *obj = json_object_array_get_idx(root, i);
        struct json_object *vt = NULL;
        if (obj && json_object_is_type(obj, json_type_object) &&
            json_object_object_get_ex(obj, "type", &vt) &&
            json_object_get_string(vt) &&
            strcmp(json_object_get_string(vt), "hidden") == 0) {
            hidden++;
        }
    }
    json_object_put(root);
    return hidden;
}

static void on_restore_hidden_launchpad_clicked(GtkButton *btn, gpointer user_data) {
    (void)user_data;
    const char *home = getenv("HOME");
    if (!home || !home[0]) return;
    char path[512];
    snprintf(path, sizeof(path), "%s/.config/aurade/launchpad_layout.json", home);
    struct json_object *root = json_object_from_file(path);
    if (root && json_object_is_type(root, json_type_array)) {
        struct json_object *kept = json_object_new_array();
        int len = json_object_array_length(root);
        for (int i = 0; i < len; i++) {
            struct json_object *obj = json_object_array_get_idx(root, i);
            struct json_object *vt = NULL;
            if (obj && json_object_is_type(obj, json_type_object) &&
                json_object_object_get_ex(obj, "type", &vt) &&
                json_object_get_string(vt) &&
                strcmp(json_object_get_string(vt), "hidden") == 0) {
                continue;
            }
            json_object_array_add(kept, json_object_get(obj));
        }
        json_object_to_file_ext(path, kept, JSON_C_TO_STRING_PRETTY);
        json_object_put(kept);
    }
    if (root) json_object_put(root);

    gtk_button_set_label(btn, "Restored ✓");
    gtk_widget_set_sensitive(GTK_WIDGET(btn), FALSE);
}

static void on_blur_radius_changed(double val, gpointer user_data) { (void)user_data; g_config.blur_radius = (int)lround(val); }
static void on_blur_passes_changed(double val, gpointer user_data) { (void)user_data; g_config.blur_passes = (int)lround(val); }
static void on_blur_saturation_changed(double val, gpointer user_data) { (void)user_data; g_config.blur_saturation = val; }
static void on_glass_light_changed(double val, gpointer user_data) { (void)user_data; g_config.glass_light = val; }
static void on_glass_bezel_changed(double val, gpointer user_data) { (void)user_data; g_config.glass_bezel = val; }
static void on_glass_refraction_changed(double val, gpointer user_data) { (void)user_data; g_config.glass_refraction = val; }

// Running Windows Opacity Helpers
static void populate_running_windows(GtkWidget *card);

typedef struct {
    char app_id[128];
    GtkWidget *scale;
    GtkWidget *label;
} win_rule_ctx_t;

static void on_win_opacity_slider_changed(double val, gpointer user_data) {
    win_rule_ctx_t *ctx = user_data;
    for (int i = 0; i < g_config.window_rules_count; i++) {
        if (strcmp(g_config.window_rules[i].app_id, ctx->app_id) == 0) {
            g_config.window_rules[i].opacity = val;
            char pct[16];
            snprintf(pct, sizeof(pct), "%d%%", (int)(val * 100.0));
            gtk_label_set_text(GTK_LABEL(ctx->label), pct);
            settings_schedule_save();
            return;
        }
    }
    if (g_config.window_rules_count < 64) {
        snprintf(g_config.window_rules[g_config.window_rules_count].app_id,
                 sizeof(g_config.window_rules[0].app_id), "%s", ctx->app_id);
        g_config.window_rules[g_config.window_rules_count].title[0] = '\0';
        g_config.window_rules[g_config.window_rules_count].opacity = val;
        g_config.window_rules_count++;
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", (int)(val * 100.0));
        gtk_label_set_text(GTK_LABEL(ctx->label), pct);
        settings_schedule_save();
    }
}

static void on_win_opacity_reset_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    win_rule_ctx_t *ctx = user_data;
    gtk_range_set_value(GTK_RANGE(ctx->scale), 1.0);
    on_win_opacity_slider_changed(1.0, ctx);
}

static void on_win_rule_remove_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    const char *app_id = (const char *)user_data;
    for (int i = 0; i < g_config.window_rules_count; i++) {
        if (strcmp(g_config.window_rules[i].app_id, app_id) == 0) {
            for (int j = i; j < g_config.window_rules_count - 1; j++) {
                g_config.window_rules[j] = g_config.window_rules[j + 1];
            }
            g_config.window_rules_count--;
            settings_schedule_save();
            break;
        }
    }
    if (g_win_opacity_box) {
        populate_running_windows(g_win_opacity_box);
    }
}

static void populate_running_windows(GtkWidget *card) {
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(card)) != NULL) {
        gtk_box_remove(GTK_BOX(card), child);
    }

    char seen_apps[64][128];
    int seen_count = 0;

    // Load running windows from /tmp/aurade-windows.json
    struct json_object *arr = json_object_from_file("/tmp/aurade-windows.json");
    if (arr && json_object_is_type(arr, json_type_array)) {
        size_t len = json_object_array_length(arr);
        for (size_t i = 0; i < len; i++) {
            struct json_object *obj = json_object_array_get_idx(arr, i);
            if (!obj) continue;
            struct json_object *aid_o, *title_o, *op_o;
            json_object_object_get_ex(obj, "app_id", &aid_o);
            json_object_object_get_ex(obj, "title", &title_o);
            json_object_object_get_ex(obj, "opacity", &op_o);

            const char *aid = aid_o ? json_object_get_string(aid_o) : "";
            const char *title = title_o ? json_object_get_string(title_o) : aid;
            if (!aid[0] && !title[0]) continue;
            const char *app_key = aid[0] ? aid : title;

            bool already_seen = false;
            for (int k = 0; k < seen_count; k++) {
                if (strcmp(seen_apps[k], app_key) == 0) { already_seen = true; break; }
            }
            if (already_seen) continue;
            if (seen_count < 64) {
                strncpy(seen_apps[seen_count++], app_key, 127);
            }

            double cur_op = 1.0;
            for (int r = 0; r < g_config.window_rules_count; r++) {
                if (strcmp(g_config.window_rules[r].app_id, app_key) == 0) {
                    cur_op = g_config.window_rules[r].opacity;
                    break;
                }
            }
            if (op_o && cur_op == 1.0) cur_op = json_object_get_double(op_o);
            if (cur_op < 0.3) cur_op = 1.0;

            win_rule_ctx_t *ctx = g_new0(win_rule_ctx_t, 1);
            strncpy(ctx->app_id, app_key, sizeof(ctx->app_id) - 1);

            GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            GtkWidget *sc = ui_scale(cur_op, 0.30, 1.00, 0.05, 2, on_win_opacity_slider_changed, ctx);
            ctx->scale = sc;

            char pct_str[16];
            snprintf(pct_str, sizeof(pct_str), "%d%%", (int)(cur_op * 100.0));
            GtkWidget *lbl_pct = gtk_label_new(pct_str);
            gtk_widget_add_css_class(lbl_pct, "mono");
            ctx->label = lbl_pct;

            GtkWidget *btn_rst = gtk_button_new_with_label("Reset");
            gtk_widget_add_css_class(btn_rst, "btn-destructive");
            g_signal_connect(btn_rst, "clicked", G_CALLBACK(on_win_opacity_reset_clicked), ctx);

            gtk_box_append(GTK_BOX(ctrl), sc);
            gtk_box_append(GTK_BOX(ctrl), lbl_pct);
            gtk_box_append(GTK_BOX(ctrl), btn_rst);

            char sub[196];
            snprintf(sub, sizeof(sub), "%s • Running", app_key);
            ui_add_row(card, title[0] ? title : app_key, sub, ctrl, "preferences-system-windows-symbolic", "badge-appearance");
        }
        json_object_put(arr);
    }

    // Also list saved rules that are not currently running
    for (int r = 0; r < g_config.window_rules_count; r++) {
        const char *saved_app = g_config.window_rules[r].app_id;
        if (!saved_app[0]) continue;
        bool already_shown = false;
        for (int k = 0; k < seen_count; k++) {
            if (strcmp(seen_apps[k], saved_app) == 0) { already_shown = true; break; }
        }
        if (already_shown) continue;

        win_rule_ctx_t *ctx = g_new0(win_rule_ctx_t, 1);
        strncpy(ctx->app_id, saved_app, sizeof(ctx->app_id) - 1);

        double cur_op = g_config.window_rules[r].opacity;
        GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *sc = ui_scale(cur_op, 0.30, 1.00, 0.05, 2, on_win_opacity_slider_changed, ctx);
        ctx->scale = sc;

        char pct_str[16];
        snprintf(pct_str, sizeof(pct_str), "%d%%", (int)(cur_op * 100.0));
        GtkWidget *lbl_pct = gtk_label_new(pct_str);
        gtk_widget_add_css_class(lbl_pct, "mono");
        ctx->label = lbl_pct;

        GtkWidget *btn_rem = gtk_button_new_with_label("Remove");
        gtk_widget_add_css_class(btn_rem, "btn-destructive");
        g_signal_connect(btn_rem, "clicked", G_CALLBACK(on_win_rule_remove_clicked), g_strdup(saved_app));

        gtk_box_append(GTK_BOX(ctrl), sc);
        gtk_box_append(GTK_BOX(ctrl), lbl_pct);
        gtk_box_append(GTK_BOX(ctrl), btn_rem);

        char sub[196];
        snprintf(sub, sizeof(sub), "%s • (Saved Rule)", saved_app);
        ui_add_row(card, saved_app, sub, ctrl, "preferences-system-windows-symbolic", "badge-appearance");
    }

    if (gtk_widget_get_first_child(card) == NULL) {
        ui_add_row(card, "No Active Application Windows", "Launch applications to adjust per-window opacity", NULL, "view-dual-symbolic", "badge-appearance");
    }
}

GtkWidget *build_page_appearance(void) {
    GtkWidget *page = ui_page_container("Appearance", "Theme, accent colour, cursor styling and desktop wallpaper.");

    // Theme & Colors Card
    GtkWidget *c_theme = ui_card(page, "THEME & COLORS");
    char *live_dark = gsettings_get_string("org.gnome.desktop.interface", "color-scheme", "");
    bool is_dark = (strstr(live_dark, "dark") != NULL) || g_config.dark_mode;
    g_free(live_dark);

    GtkWidget *sw_dark = ui_switch(is_dark, on_dark_mode_toggled, NULL);
    ui_add_row(c_theme, "Dark Mode", "Switch between dark glass and light glass aesthetic", sw_dark, "weather-clear-night-symbolic", "badge-appearance");

    GtkWidget *box_accents = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    static const struct { const char *hex; const char *name; } ACCENTS[] = {
        {"#007AFF", "Blue"},
        {"#AF52DE", "Purple"},
        {"#FF2D55", "Pink"},
        {"#FF9500", "Orange"},
        {"#34C759", "Green"},
        {"#8E8E93", "Graphite"},
    };
    for (size_t i = 0; i < sizeof(ACCENTS)/sizeof(ACCENTS[0]); i++) {
        GtkWidget *b = gtk_button_new_with_label(ACCENTS[i].name);
        g_signal_connect(b, "clicked", G_CALLBACK(on_accent_color_clicked), (gpointer)ACCENTS[i].hex);
        gtk_box_append(GTK_BOX(box_accents), b);
    }
    GtkColorDialog *color_dlg = gtk_color_dialog_new();
    gtk_color_dialog_set_title(color_dlg, "Custom Accent Colour");
    gtk_color_dialog_set_with_alpha(color_dlg, FALSE);
    g_accent_color_btn = gtk_color_dialog_button_new(color_dlg);
    GdkRGBA init_rgba;
    if (!gdk_rgba_parse(&init_rgba, g_config.accent_color[0] ? g_config.accent_color : "#007AFF")) {
        gdk_rgba_parse(&init_rgba, "#007AFF");
    }
    gtk_color_dialog_button_set_rgba(GTK_COLOR_DIALOG_BUTTON(g_accent_color_btn), &init_rgba);
    gtk_widget_set_tooltip_text(g_accent_color_btn, "Choose custom accent colour");
    g_signal_connect(g_accent_color_btn, "notify::rgba", G_CALLBACK(on_custom_accent_rgba_changed), NULL);
    gtk_box_append(GTK_BOX(box_accents), g_accent_color_btn);
    ui_add_row(c_theme, "Accent Colour", "Used for toggles, highlights and Control Center controls", NULL, "applications-graphics-symbolic", "badge-wifi");
    gtk_widget_set_margin_start(box_accents, 56);
    gtk_widget_set_margin_end(box_accents, 16);
    gtk_widget_set_margin_bottom(box_accents, 12);
    gtk_box_append(GTK_BOX(c_theme), box_accents);

    GtkWidget *sw_tinted = ui_switch(g_config.tinted_icons, on_tinted_icons_toggled, NULL);
    ui_add_row(c_theme, "Tinted App Icons", "Stylize Dock, Launchpad and desktop icons with the selected accent colour", sw_tinted, "preferences-desktop-theme-symbolic", "badge-appearance");

    GtkWidget *sw_css = ui_switch(g_config.custom_css_enabled, on_custom_css_toggled, NULL);
    ui_add_row(c_theme, "Custom Lua Themes", "Apply ~/.config/aurade/lua/*.lua overrides (turn off to restore default theme without deleting files)", sw_css, "preferences-desktop-theme-symbolic", "badge-appearance");

    // Cursor Theme & Size Card
    GtkWidget *c_cursor = ui_card(page, "CURSOR & POINTER");
    scan_cursor_themes();
    char *gs_theme = gsettings_get_string("org.gnome.desktop.interface", "cursor-theme", "Aura-Circle");
    const char *cur_theme = g_config.cursor_theme[0] ? g_config.cursor_theme : gs_theme;
    int c_idx = 0;
    for (int i = 0; i < g_cursor_theme_count; i++) {
        if (strcmp(cur_theme, g_cursor_themes[i]) == 0) { c_idx = i; break; }
    }
    g_free(gs_theme);
    GtkWidget *dd_ct = ui_dropdown(g_cursor_themes, g_cursor_theme_count, c_idx, on_cursor_theme_changed, NULL);
    ui_add_row(c_cursor, "Cursor Theme", "Choose the system-wide pointer appearance", dd_ct, "input-mouse-symbolic", "badge-mouse");

    static const char *const CURSOR_SIZES[] = { "24 px", "32 px", "48 px", "64 px", NULL };
    int cur_size = (g_config.cursor_size >= 16) ? g_config.cursor_size
                   : gsettings_get_int("org.gnome.desktop.interface", "cursor-size", 24);
    int s_idx = (cur_size <= 24) ? 0 : (cur_size <= 32) ? 1 : (cur_size <= 48) ? 2 : 3;
    GtkWidget *dd_cs = ui_dropdown(CURSOR_SIZES, 4, s_idx, on_cursor_size_changed, NULL);
    ui_add_row(c_cursor, "Cursor Size", "Scale pointer icon size for readability", dd_cs, "zoom-fit-best-symbolic", "badge-workspaces");

    // Wallpaper Card
    GtkWidget *c_wp = ui_card(page, "DESKTOP WALLPAPER");
    g_wallpaper_label = gtk_label_new(g_config.wallpaper_path[0] ? g_config.wallpaper_path : "Built-in dynamic gradient");
    gtk_widget_add_css_class(g_wallpaper_label, "mono");
    gtk_label_set_ellipsize(GTK_LABEL(g_wallpaper_label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(g_wallpaper_label), 24);

    GtkWidget *wp_buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *btn_choose = gtk_button_new_with_label("Choose…");
    gtk_widget_add_css_class(btn_choose, "btn-primary");
    g_signal_connect(btn_choose, "clicked", G_CALLBACK(on_choose_wallpaper_clicked), NULL);
    gtk_box_append(GTK_BOX(wp_buttons), btn_choose);

    GtkWidget *btn_clear = gtk_button_new_with_label("Default");
    g_signal_connect(btn_clear, "clicked", G_CALLBACK(on_clear_wallpaper_clicked), NULL);
    gtk_box_append(GTK_BOX(wp_buttons), btn_clear);

    ui_add_row(c_wp, "Current Image", "Custom image or dynamic wallpaper", g_wallpaper_label, "preferences-desktop-wallpaper-symbolic", "badge-appearance");
    ui_add_row(c_wp, "Wallpaper Source", "Select custom wallpaper file or reset to default", wp_buttons, "folder-pictures-symbolic", "badge-appearance");

    // Music Pill Card
    GtkWidget *c_pill = ui_card(page, "MUSIC PILL (DYNAMIC ISLAND)");
    GtkWidget *sw_mp = ui_switch(g_config.music_pill_enabled, on_music_pill_toggled, NULL);
    ui_add_row(c_pill, "Show Music Pill", "Display an interactive dynamic island music pill when media is playing", sw_mp, "audio-x-generic-symbolic", "badge-sound");

    static const char *const PILL_POSITIONS[] = { "Top Bar (Center)", "Dock (Left)", "Dock (Right)", "Disabled", NULL };
    int pill_idx = (strcmp(g_config.music_pill_position, "dock_left") == 0) ? 1 :
                   (strcmp(g_config.music_pill_position, "dock_right") == 0) ? 2 :
                   (strcmp(g_config.music_pill_position, "disabled") == 0) ? 3 : 0;
    GtkWidget *dd_mp = ui_dropdown(PILL_POSITIONS, 4, pill_idx, on_music_pill_pos_changed, NULL);
    ui_add_row(c_pill, "Pill Placement", "Choose where the Dynamic Island appears (Top Bar Center, Dock Left or Right)", dd_mp, "preferences-system-symbolic", "badge-appearance");

    // Desktop Icons Card
    GtkWidget *c_di = ui_card(page, "DESKTOP ICONS");
    GtkWidget *sw_di = ui_switch(g_config.desktop_icons_enabled, on_desktop_icons_enabled_toggled, NULL);
    ui_add_row(c_di, "Show Desktop Icons", "Display files and folders from ~/Desktop on the wallpaper", sw_di, "user-desktop-symbolic", "badge-appearance");
    GtkWidget *sc_di_sz = ui_scale((double)g_config.desktop_icon_size, 32.0, 96.0, 4.0, 0, on_desktop_icon_size_changed, NULL);
    ui_add_row(c_di, "Icon Size", "Adjust desktop icon size in pixels (32–96 px)", sc_di_sz, "zoom-in-symbolic", "badge-appearance");

    // Launchpad Theme Card
    GtkWidget *c_lp = ui_card(page, "LAUNCHPAD");
    static const char *const LP_STYLES[] = { "Compact Glass Window", "Fullscreen Menu", NULL };
    int lp_idx = (strcmp(g_config.launchpad_style, "fullscreen") == 0) ? 1 : 0;
    GtkWidget *dd_lp = ui_dropdown(LP_STYLES, 2, lp_idx, on_launchpad_style_changed, NULL);
    ui_add_row(c_lp, "Launchpad Theme", "Choose between a floating glass window or classic fullscreen app launcher", dd_lp, "view-app-grid-symbolic", "badge-appearance");

    int hidden_cnt = lp_count_hidden_apps();
    char hidden_sub[128];
    if (hidden_cnt > 0) {
        snprintf(hidden_sub, sizeof(hidden_sub), "%d hidden app%s — restore all back to Launchpad",
                 hidden_cnt, hidden_cnt == 1 ? "" : "s");
    } else {
        snprintf(hidden_sub, sizeof(hidden_sub), "No hidden apps right now");
    }
    GtkWidget *btn_restore_lp = gtk_button_new_with_label("Restore All");
    gtk_widget_set_valign(btn_restore_lp, GTK_ALIGN_CENTER);
    gtk_widget_set_sensitive(btn_restore_lp, hidden_cnt > 0);
    g_signal_connect(btn_restore_lp, "clicked", G_CALLBACK(on_restore_hidden_launchpad_clicked), NULL);
    ui_add_row(c_lp, "Hidden Icons", hidden_sub, btn_restore_lp, "view-refresh-symbolic", "badge-appearance");

    return page;
}

// -------------------------------------------------------------
// PAGE: BLUR & GLASS
// -------------------------------------------------------------

static void on_elem_opacity_changed(double val, gpointer user_data) {
    glass_element_t *el = (glass_element_t *)user_data;
    if (el) el->opacity = val;
}

static void on_elem_blur_changed(double val, gpointer user_data) {
    glass_element_t *el = (glass_element_t *)user_data;
    if (el) el->blur = val;
}

static void on_elem_liquid_glass_toggled(bool active, gpointer user_data) {
    glass_element_t *el = (glass_element_t *)user_data;
    if (el) el->liquid_glass = active;
}

GtkWidget *build_page_blur_glass(void) {
    GtkWidget *page = ui_page_container("Blur & Glass", "Per-element opacity, frosted blur, Liquid Glass refraction, and optical tuning.");

    GtkWidget *perf_note = gtk_label_new("Blur and liquid glass effects increase GPU load and power consumption. Disable these options on lower-end hardware to maintain smooth performance.");
    gtk_label_set_xalign(GTK_LABEL(perf_note), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(perf_note), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(perf_note), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(perf_note, "subtitle");
    gtk_box_append(GTK_BOX(page), perf_note);

    // Optical Blur Tuning Card
    GtkWidget *c_opt = ui_card(page, "OPTICAL BLUR TUNING");
    GtkWidget *sc_rad = ui_scale(g_config.blur_radius > 0 ? g_config.blur_radius : 3, 1, 8, 1, 0, on_blur_radius_changed, NULL);
    ui_add_row(c_opt, "Diffusion Radius", "Base optical diffusion radius in pixels (1 = crisp, 8 = heavy diffusion)", sc_rad, "preferences-desktop-display-symbolic", "badge-appearance");

    GtkWidget *sc_pass = ui_scale(g_config.blur_passes > 0 ? g_config.blur_passes : 2, 1, 4, 1, 0, on_blur_passes_changed, NULL);
    ui_add_row(c_opt, "Blur Passes", "Number of Kawase downsample / upsample filter iterations (1 = fastest, 4 = smoothest)", sc_pass, "emblem-system-symbolic", "badge-appearance");

    GtkWidget *sc_sat = ui_scale(g_config.blur_saturation > 0.1 ? g_config.blur_saturation : 1.25, 0.50, 2.00, 0.05, 2, on_blur_saturation_changed, NULL);
    ui_add_row(c_opt, "Vibrancy Saturation", "Color vibrance and saturation enhancement for backdrop lighting", sc_sat, "color-management-symbolic", "badge-appearance");

    GtkWidget *sc_light = ui_scale(g_config.glass_light >= 0.0 ? g_config.glass_light : 1.00, 0.00, 4.00, 0.10, 2, on_glass_light_changed, NULL);
    ui_add_row(c_opt, "Glass Effect", "Refractive edge rim, specular crest, and surface sheen on glass elements (0.00 = off, 4.00 = ultra)", sc_light, "weather-clear-symbolic", "badge-appearance");

    GtkWidget *sc_bezel = ui_scale(g_config.glass_bezel >= 4.0 ? g_config.glass_bezel : 28.0, 4.0, 64.0, 2.0, 0, on_glass_bezel_changed, NULL);
    ui_add_row(c_opt, "Glass Distortion Zone", "Width in pixels of the curved refraction band along glass edges (4 = thin, 64 = wide)", sc_bezel, "zoom-in-symbolic", "badge-appearance");

    GtkWidget *sc_refract = ui_scale(g_config.glass_refraction >= 0.0 ? g_config.glass_refraction : 22.0, 0.0, 48.0, 2.0, 0, on_glass_refraction_changed, NULL);
    ui_add_row(c_opt, "Glass Refraction", "Strength of edge lens bending and optical distortion (0 = flat, 48 = extreme)", sc_refract, "applications-graphics-symbolic", "badge-appearance");

    // Per-element Opacity, Blur & Liquid Glass Cards
    struct {
        const char *header;
        const char *icon;
        const char *badge;
        glass_element_t *cfg;
        bool has_liquid_glass;
    } elements[] = {
        { "WINDOWS",               "preferences-system-windows-symbolic",      "badge-appearance", &g_config.glass_windows,            true },
        { "DOCK",                  "view-paged-symbolic",                      "badge-dock",       &g_config.glass_dock,               true },
        { "TOP BAR",               "preferences-desktop-wallpaper-symbolic",   "badge-appearance", &g_config.glass_topbar,             true },
        { "CONTROL CENTER",        "preferences-system-symbolic",              "badge-appearance", &g_config.glass_control_center,     true },
        { "POWER MENU",            "system-shutdown-symbolic",                 "badge-appearance", &g_config.glass_power_menu,         true },
        { "NOTIFICATIONS",         "preferences-system-notifications-symbolic","badge-appearance", &g_config.glass_notifications,      true },
        { "NOTIFICATION CENTER",   "notifications-symbolic",                   "badge-appearance", &g_config.glass_notification_center,true },
        { "VOLUME & BRIGHTNESS OSD","audio-volume-high-symbolic",              "badge-sound",      &g_config.glass_osd,                true },
        { "MUSIC PILL",            "audio-x-generic-symbolic",                 "badge-appearance", &g_config.glass_music_pill,         true },
        { "LOCK SCREEN",           "system-lock-screen-symbolic",              "badge-appearance", &g_config.glass_lockscreen,         false },
        { "LAUNCHPAD",             "view-grid-symbolic",                       "badge-workspaces", &g_config.glass_launchpad,          true },
        { "WORKSPACE OVERVIEW",    "preferences-desktop-display-symbolic",     "badge-appearance", &g_config.glass_workspace_overview, false },
        { "DESKTOP WIDGETS",       "view-app-grid-symbolic",                   "badge-appearance", &g_config.glass_widgets,            true },
    };

    for (size_t i = 0; i < sizeof(elements) / sizeof(elements[0]); i++) {
        GtkWidget *card = ui_card(page, elements[i].header);
        glass_element_t *el = elements[i].cfg;

        GtkWidget *sc_op = ui_scale(el->opacity, 0.0, 1.0, 0.05, 2, on_elem_opacity_changed, el);
        ui_add_row(card, "Opacity", "Background opacity (0.00 = clear, 1.00 = solid)", sc_op, "preferences-color-symbolic", elements[i].badge);

        GtkWidget *sc_bl = ui_scale(el->blur, 0.0, 2.50, 0.05, 2, on_elem_blur_changed, el);
        ui_add_row(card, "Blur Strength", "Frosted backdrop blur intensity (0.00 = disabled)", sc_bl, "preferences-desktop-theme-symbolic", elements[i].badge);

        if (elements[i].has_liquid_glass) {
            GtkWidget *sw_lg = ui_switch(el->liquid_glass, on_elem_liquid_glass_toggled, el);
            ui_add_row(card, "Liquid Glass", "Specular refractive edge rim and hardware vibrancy", sw_lg, "applications-graphics-symbolic", elements[i].badge);
        }
    }

    // Running Windows Opacity Card
    GtkWidget *c_winop = ui_card(page, "RUNNING WINDOWS OPACITY");
    g_win_opacity_box = c_winop;
    populate_running_windows(c_winop);

    return page;
}

// -------------------------------------------------------------
// PAGE: DOCK
// -------------------------------------------------------------

static void on_dock_enabled_toggled(bool active, gpointer user_data) { (void)user_data; g_config.dock_enabled = active; }
static void on_dock_autohide_toggled(bool active, gpointer user_data) { (void)user_data; g_config.dock_autohide = active; }
static void on_dock_intellihide_toggled(bool active, gpointer user_data) { (void)user_data; g_config.dock_intellihide = active; }
static void on_dock_magnification_toggled(bool active, gpointer user_data) { (void)user_data; g_config.dock_magnification = active; }
static void on_dock_hover_highlight_toggled(bool active, gpointer user_data) { (void)user_data; g_config.dock_hover_highlight = active; settings_schedule_save(); }

static void on_dock_size_changed(double val, gpointer user_data) { (void)user_data; g_config.dock_icon_size = (int)val; }
static void on_dock_max_scale_changed(double val, gpointer user_data) { (void)user_data; g_config.dock_max_scale = val; }
static void on_dock_mag_radius_changed(double val, gpointer user_data) { (void)user_data; g_config.dock_mag_radius = val; }

static void on_dock_theme_changed(int idx, gpointer user_data) {
    (void)user_data;
    if (idx == 0) snprintf(g_config.dock_theme, sizeof(g_config.dock_theme), "%s", DOCK_THEME_MODERN);
    else if (idx == 1) snprintf(g_config.dock_theme, sizeof(g_config.dock_theme), "%s", DOCK_THEME_TABLE_3D);
    else if (idx == 2) snprintf(g_config.dock_theme, sizeof(g_config.dock_theme), "%s", DOCK_THEME_PLANK);
}

static void on_dock_position_changed(int idx, gpointer user_data) {
    (void)user_data;
    if (idx == 1) snprintf(g_config.dock_position, sizeof(g_config.dock_position), "%s", DOCK_POS_LEFT);
    else if (idx == 2) snprintf(g_config.dock_position, sizeof(g_config.dock_position), "%s", DOCK_POS_RIGHT);
    else snprintf(g_config.dock_position, sizeof(g_config.dock_position), "%s", DOCK_POS_BOTTOM);
}

GtkWidget *build_page_dock(void) {
    GtkWidget *page = ui_page_container("Dock", "Position, autohide, intellihide, icon sizing, and magnification.");

    // Theme & Style Card
    GtkWidget *c_look = ui_card(page, "THEME & STYLE");
    static const char *const DOCK_THEMES[] = { "Modern Floating Glass Pill", "Classic 3D Glass Shelf (Table)", "Plank Base Shelf", NULL };
    int sel_theme = 0;
    if (strcmp(g_config.dock_theme, DOCK_THEME_TABLE_3D) == 0) sel_theme = 1;
    else if (strcmp(g_config.dock_theme, DOCK_THEME_PLANK) == 0) sel_theme = 2;
    GtkWidget *dd_th = ui_dropdown(DOCK_THEMES, 3, sel_theme, on_dock_theme_changed, NULL);
    ui_add_row(c_look, "Dock Theme", "Choose between modern floating pill, classic 3D glass table shelf, or Plank shelf", dd_th, "preferences-desktop-theme-symbolic", "badge-appearance");

    static const char *const DOCK_POSITIONS[] = { "Bottom", "Left", "Right", NULL };
    int sel_pos = 0;
    if (strcasecmp(g_config.dock_position, DOCK_POS_LEFT) == 0) sel_pos = 1;
    else if (strcasecmp(g_config.dock_position, DOCK_POS_RIGHT) == 0) sel_pos = 2;
    GtkWidget *dd_pos = ui_dropdown(DOCK_POSITIONS, 3, sel_pos, on_dock_position_changed, NULL);
    ui_add_row(c_look, "Dock Position", "Place the dock on the bottom, left, or right edge of the screen", dd_pos, "view-paged-symbolic", "badge-dock");

    // Behaviour Card
    GtkWidget *c_behave = ui_card(page, "BEHAVIOUR");
    GtkWidget *sw_en = ui_switch(g_config.dock_enabled, on_dock_enabled_toggled, NULL);
    ui_add_row(c_behave, "Show the Dock", "Display the application dock along the bottom edge", sw_en, "view-paged-symbolic", "badge-dock");

    GtkWidget *sw_ah = ui_switch(g_config.dock_autohide, on_dock_autohide_toggled, NULL);
    ui_add_row(c_behave, "Automatically Hide", "Hide the dock until the pointer reaches the bottom edge", sw_ah, "view-reveal-symbolic", "badge-wifi");

    GtkWidget *sw_ih = ui_switch(g_config.dock_intellihide, on_dock_intellihide_toggled, NULL);
    ui_add_row(c_behave, "Intelligent Autohide", "Hide the dock only when a window overlaps it", sw_ih, "preferences-system-windows-symbolic", "badge-workspaces");

    // Size & Magnification Card
    GtkWidget *c_mag = ui_card(page, "SIZE & MAGNIFICATION");
    GtkWidget *sc_sz = ui_scale(g_config.dock_icon_size >= 32 ? g_config.dock_icon_size : 52, 32, 96, 1, 0, on_dock_size_changed, NULL);
    ui_add_row(c_mag, "Icon Size", "Base icon size in pixels (32–96)", sc_sz, "preferences-system-symbolic", "badge-dock");

    GtkWidget *sw_mag = ui_switch(g_config.dock_magnification, on_dock_magnification_toggled, NULL);
    ui_add_row(c_mag, "Magnification", "Grow icons under the pointer", sw_mag, "zoom-in-symbolic", "badge-dock");

    GtkWidget *sw_hov = ui_switch(g_config.dock_hover_highlight, on_dock_hover_highlight_toggled, NULL);
    ui_add_row(c_mag, "Icon Hover Highlight", "Show a subtle translucent background behind hovered Dock icons", sw_hov, "view-reveal-symbolic", "badge-dock");

    GtkWidget *sc_max = ui_scale(g_config.dock_max_scale >= 1.0 ? g_config.dock_max_scale : 1.5, 1.0, 2.2, 0.05, 2, on_dock_max_scale_changed, NULL);
    ui_add_row(c_mag, "Maximum Scale", "How large an icon grows under the pointer", sc_max, "zoom-fit-best-symbolic", "badge-dock");

    GtkWidget *sc_rad = ui_scale(g_config.dock_mag_radius >= 40.0 ? g_config.dock_mag_radius : 120.0, 40, 300, 5, 0, on_dock_mag_radius_changed, NULL);
    ui_add_row(c_mag, "Magnification Range", "Radius of the magnification hump in pixels", sc_rad, "preferences-system-symbolic", "badge-dock");

    // Dynamic Island / Music Pill Card
    GtkWidget *c_music = ui_card(page, "MUSIC PILL (DYNAMIC ISLAND)");
    GtkWidget *sw_mp = ui_switch(g_config.music_pill_enabled, on_music_pill_toggled, NULL);
    ui_add_row(c_music, "Show Music Pill", "Display an interactive dynamic island music pill when media is playing", sw_mp, "audio-x-generic-symbolic", "badge-sound");

    static const char *const PILL_POSITIONS[] = { "Top Bar (Center)", "Dock (Left)", "Dock (Right)", "Disabled", NULL };
    int pill_idx = (strcmp(g_config.music_pill_position, "dock_left") == 0) ? 1 :
                   (strcmp(g_config.music_pill_position, "dock_right") == 0) ? 2 :
                   (strcmp(g_config.music_pill_position, "disabled") == 0) ? 3 : 0;
    GtkWidget *dd_mp = ui_dropdown(PILL_POSITIONS, 4, pill_idx, on_music_pill_pos_changed, NULL);
    ui_add_row(c_music, "Pill Placement", "Choose where the Dynamic Island appears (Top Bar Center, Dock Left or Right)", dd_mp, "preferences-system-symbolic", "badge-appearance");

    return page;
}

// -------------------------------------------------------------
// PAGE: GESTURES
// -------------------------------------------------------------

static void on_gesture_3_up(int idx, gpointer user_data) { (void)user_data; g_config.swipe_up_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_down(int idx, gpointer user_data) { (void)user_data; g_config.swipe_down_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_left(int idx, gpointer user_data) { (void)user_data; g_config.swipe_left_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_right(int idx, gpointer user_data) { (void)user_data; g_config.swipe_right_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_pin(int idx, gpointer user_data) { (void)user_data; g_config.pinch_in_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_pout(int idx, gpointer user_data) { (void)user_data; g_config.pinch_out_3.type = dropdown_index_to_action(idx); }

static void on_gesture_4_up(int idx, gpointer user_data) { (void)user_data; g_config.swipe_up_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_down(int idx, gpointer user_data) { (void)user_data; g_config.swipe_down_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_left(int idx, gpointer user_data) { (void)user_data; g_config.swipe_left_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_right(int idx, gpointer user_data) { (void)user_data; g_config.swipe_right_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_pin(int idx, gpointer user_data) { (void)user_data; g_config.pinch_in_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_pout(int idx, gpointer user_data) { (void)user_data; g_config.pinch_out_4.type = dropdown_index_to_action(idx); }

static void on_gesture_edge_rt(int idx, gpointer user_data) { (void)user_data; g_config.edge_swipe_right.type = dropdown_index_to_action(idx); }
static void on_nc_side_changed(int idx, gpointer user_data) { (void)user_data; g_config.notif_center_left = (idx == 1); }

static void on_spring_stiff_changed(double val, gpointer user_data) { (void)user_data; g_config.spring.stiffness = val; }
static void on_spring_damp_changed(double val, gpointer user_data) { (void)user_data; g_config.spring.damping = val; }
static void on_spring_mass_changed(double val, gpointer user_data) { (void)user_data; g_config.spring.mass = val; }
static void on_gest_sens_changed(double val, gpointer user_data) { (void)user_data; g_config.sensitivity = val; }
static void on_gest_snap_changed(double val, gpointer user_data) { (void)user_data; g_config.snap_threshold = val; }
static void on_gest_deadzone_changed(double val, gpointer user_data) { (void)user_data; g_config.deadzone_px = val; }
static void on_gest_flick_changed(double val, gpointer user_data) { (void)user_data; g_config.flick_velocity_threshold = val; }
static void on_gest_rubber_changed(double val, gpointer user_data) { (void)user_data; g_config.rubber_band_limit = val; }

typedef struct {
    GtkWidget *bar;
    GtkWidget *lbl_fingers;
    GtkWidget *lbl_gesture;
    int fd;
} telemetry_ui_t;

static gboolean on_telemetry_socket_data(GIOChannel *source, GIOCondition cond, gpointer user_data) {
    (void)source;
    telemetry_ui_t *t = user_data;
    if (cond & (G_IO_HUP | G_IO_ERR)) return FALSE;

    char buf[1024];
    ssize_t n = read(t->fd, buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        char *line = strtok(buf, "\n");
        while (line) {
            struct json_object *obj = json_tokener_parse(line);
            if (obj) {
                struct json_object *fingers_obj, *gesture_obj, *prog_obj;
                if (json_object_object_get_ex(obj, "fingers", &fingers_obj) &&
                    json_object_object_get_ex(obj, "gesture", &gesture_obj) &&
                    json_object_object_get_ex(obj, "progress", &prog_obj)) {
                    int fingers = json_object_get_int(fingers_obj);
                    const char *gest = json_object_get_string(gesture_obj);
                    double prog = json_object_get_double(prog_obj);
                    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(t->bar), prog > 1.0 ? 1.0 : (prog < 0.0 ? 0.0 : prog));

                    char f_txt[32], g_txt[64];
                    snprintf(f_txt, sizeof(f_txt), "Fingers: %d", fingers);
                    snprintf(g_txt, sizeof(g_txt), "Gesture: %s", gest);
                    gtk_label_set_text(GTK_LABEL(t->lbl_fingers), f_txt);
                    gtk_label_set_text(GTK_LABEL(t->lbl_gesture), g_txt);
                }
                json_object_put(obj);
            }
            line = strtok(NULL, "\n");
        }
    }
    return TRUE;
}

GtkWidget *build_page_gestures(void) {
    GtkWidget *page = ui_page_container("Gestures", "Touchpad trackpad swipes, pinches, edge gestures, and physics tuning.");

    // Three-finger gestures
    GtkWidget *c_3f = ui_card(page, "THREE-FINGER GESTURES");
    GtkWidget *d_up3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_up_3.type), on_gesture_3_up, NULL);
    ui_add_row(c_3f, "Swipe Up", "Three fingers sliding upwards", d_up3, "go-up-symbolic", "badge-gestures");

    GtkWidget *d_dn3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_down_3.type), on_gesture_3_down, NULL);
    ui_add_row(c_3f, "Swipe Down", "Three fingers sliding downwards", d_dn3, "go-down-symbolic", "badge-gestures");

    GtkWidget *d_lf3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_left_3.type), on_gesture_3_left, NULL);
    ui_add_row(c_3f, "Swipe Left", "Three fingers sliding to the left", d_lf3, "go-previous-symbolic", "badge-gestures");

    GtkWidget *d_rt3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_right_3.type), on_gesture_3_right, NULL);
    ui_add_row(c_3f, "Swipe Right", "Three fingers sliding to the right", d_rt3, "go-next-symbolic", "badge-gestures");

    GtkWidget *d_pi3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.pinch_in_3.type), on_gesture_3_pin, NULL);
    ui_add_row(c_3f, "Pinch In", "Thumb and fingers closing inward", d_pi3, "zoom-in-symbolic", "badge-gestures");

    GtkWidget *d_po3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.pinch_out_3.type), on_gesture_3_pout, NULL);
    ui_add_row(c_3f, "Pinch Out", "Thumb and fingers spreading outward", d_po3, "zoom-out-symbolic", "badge-gestures");

    // Four-finger gestures
    GtkWidget *c_4f = ui_card(page, "FOUR-FINGER GESTURES");
    GtkWidget *d_up4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_up_4.type), on_gesture_4_up, NULL);
    ui_add_row(c_4f, "Swipe Up", "Four fingers sliding upwards", d_up4, "go-up-symbolic", "badge-gestures");

    GtkWidget *d_dn4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_down_4.type), on_gesture_4_down, NULL);
    ui_add_row(c_4f, "Swipe Down", "Four fingers sliding downwards", d_dn4, "go-down-symbolic", "badge-gestures");

    GtkWidget *d_lf4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_left_4.type), on_gesture_4_left, NULL);
    ui_add_row(c_4f, "Swipe Left", "Four fingers sliding to the left", d_lf4, "go-previous-symbolic", "badge-gestures");

    GtkWidget *d_rt4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_right_4.type), on_gesture_4_right, NULL);
    ui_add_row(c_4f, "Swipe Right", "Four fingers sliding to the right", d_rt4, "go-next-symbolic", "badge-gestures");

    GtkWidget *d_pi4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.pinch_in_4.type), on_gesture_4_pin, NULL);
    ui_add_row(c_4f, "Pinch In", "Thumb and fingers closing inward", d_pi4, "zoom-in-symbolic", "badge-gestures");

    GtkWidget *d_po4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.pinch_out_4.type), on_gesture_4_pout, NULL);
    ui_add_row(c_4f, "Pinch Out / Spread", "Thumb and fingers spreading outward", d_po4, "zoom-out-symbolic", "badge-gestures");

    // Edge Gestures Card
    GtkWidget *c_edge = ui_card(page, "EDGE GESTURES");
    GtkWidget *d_ert = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.edge_swipe_right.type), on_gesture_edge_rt, NULL);
    ui_add_row(c_edge, "Right Edge Swipe", "Swipe inward from the right trackpad edge (Control Center)", d_ert, "go-previous-symbolic", "badge-gestures");

    static const char *const NC_SIDE_LABELS[] = { "Right Edge", "Left Edge" };
    GtkWidget *d_nc_side = ui_dropdown(NC_SIDE_LABELS, 2, g_config.notif_center_left ? 1 : 0, on_nc_side_changed, NULL);
    ui_add_row(c_edge, "Notification Center Swipe Side", "Small edge zone where a 2-finger horizontal swipe slides open Notification Center", d_nc_side, "preferences-system-notifications-symbolic", "badge-gestures");

    // Physics Tuning Card
    GtkWidget *c_phys = ui_card(page, "PHYSICS & SPRINGS");
    GtkWidget *sc_st = ui_scale(g_config.spring.stiffness >= 80.0 ? g_config.spring.stiffness : 280.0, 80.0, 600.0, 10.0, 0, on_spring_stiff_changed, NULL);
    ui_add_row(c_phys, "Spring Stiffness", "Higher values snap back faster with snappier response", sc_st, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_da = ui_scale(g_config.spring.damping >= 0.4 ? g_config.spring.damping : 0.92, 0.40, 1.30, 0.02, 2, on_spring_damp_changed, NULL);
    ui_add_row(c_phys, "Spring Damping", "Ratio of friction. Under 1.0 produces subtle natural overshoot bounce", sc_da, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_ma = ui_scale(g_config.spring.mass >= 0.5 ? g_config.spring.mass : 1.0, 0.5, 3.0, 0.1, 1, on_spring_mass_changed, NULL);
    ui_add_row(c_phys, "Virtual Mass", "Apparent weight of desktop windows during spring simulation", sc_ma, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_gsens = ui_scale(g_config.sensitivity >= 0.3 ? g_config.sensitivity : 1.0, 0.30, 2.50, 0.05, 2, on_gest_sens_changed, NULL);
    ui_add_row(c_phys, "Gesture Sensitivity", "Touchpad tracking speed multiplier for trackpad motions", sc_gsens, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_snap = ui_scale(g_config.snap_threshold >= 0.1 ? g_config.snap_threshold : 0.35, 0.10, 0.70, 0.02, 2, on_gest_snap_changed, NULL);
    ui_add_row(c_phys, "Snap Threshold", "Fraction of screen distance required to commit a gesture transition", sc_snap, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_dead = ui_scale(g_config.deadzone_px >= 1.0 ? g_config.deadzone_px : 8.0, 1.0, 25.0, 1.0, 0, on_gest_deadzone_changed, NULL);
    ui_add_row(c_phys, "Recognition Deadzone", "Ignore accidental micro-movements smaller than this threshold (px)", sc_dead, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_flk = ui_scale(g_config.flick_velocity_threshold >= 150.0 ? g_config.flick_velocity_threshold : 350.0, 150.0, 1500.0, 25.0, 0, on_gest_flick_changed, NULL);
    ui_add_row(c_phys, "Flick Speed Threshold", "Speed required to trigger an instant momentum flick", sc_flk, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_rub = ui_scale(g_config.rubber_band_limit >= 30.0 ? g_config.rubber_band_limit : 180.0, 30.0, 300.0, 10.0, 0, on_gest_rubber_changed, NULL);
    ui_add_row(c_phys, "Rubber-band Limit", "Maximum resistance stretch distance beyond screen bounds (px)", sc_rub, "preferences-system-symbolic", "badge-gestures");

    // Live Telemetry Socket Card
    GtkWidget *c_tel = ui_card(page, "LIVE TOUCHPAD TELEMETRY");
    GtkWidget *t_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(t_box, 10);
    gtk_widget_set_margin_bottom(t_box, 10);
    gtk_widget_set_margin_start(t_box, 14);
    gtk_widget_set_margin_end(t_box, 14);

    GtkWidget *t_sub = gtk_label_new("Touch the pad with 3 or 4 fingers to inspect live gesture recognition.");
    gtk_widget_add_css_class(t_sub, "subtitle");
    gtk_label_set_xalign(GTK_LABEL(t_sub), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(t_sub), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(t_sub), PANGO_WRAP_WORD_CHAR);
    gtk_box_append(GTK_BOX(t_box), t_sub);

    GtkWidget *stat_lbls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *lbl_fin = gtk_label_new("Fingers: —");
    gtk_widget_add_css_class(lbl_fin, "mono");
    gtk_label_set_xalign(GTK_LABEL(lbl_fin), 0.0f);
    gtk_box_append(GTK_BOX(stat_lbls), lbl_fin);

    GtkWidget *lbl_gst = gtk_label_new("Gesture: —");
    gtk_widget_add_css_class(lbl_gst, "mono");
    gtk_label_set_xalign(GTK_LABEL(lbl_gst), 0.0f);
    gtk_widget_set_hexpand(lbl_gst, TRUE);
    gtk_box_append(GTK_BOX(stat_lbls), lbl_gst);
    gtk_box_append(GTK_BOX(t_box), stat_lbls);

    GtkWidget *pbar = gtk_progress_bar_new();
    gtk_widget_set_hexpand(pbar, TRUE);
    gtk_widget_set_valign(pbar, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(t_box), pbar);

    gtk_box_append(GTK_BOX(c_tel), t_box);

    int sock = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (sock >= 0) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, "/tmp/aurade-gesture.sock", sizeof(addr.sun_path) - 1);
        if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            telemetry_ui_t *t = g_new0(telemetry_ui_t, 1);
            t->bar = pbar;
            t->lbl_fingers = lbl_fin;
            t->lbl_gesture = lbl_gst;
            t->fd = sock;
            GIOChannel *chan = g_io_channel_unix_new(sock);
            g_io_add_watch(chan, G_IO_IN | G_IO_HUP, on_telemetry_socket_data, t);
            g_io_channel_unref(chan);
        } else {
            close(sock);
        }
    }

    return page;
}

// -------------------------------------------------------------
// PAGE: ABOUT
// -------------------------------------------------------------

static void on_save_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    settings_save_now();
}

static void on_open_folder_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    run_cmd_async("xdg-open ~/.config/aurade >/dev/null 2>&1 &");
}

static void on_reset_defaults_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    settings_reset_defaults();
}

GtkWidget *build_page_about(void) {
    GtkWidget *page = ui_page_container("About This Computer", "AuraDE — a fluid glass-inspired Wayland desktop environment.");

    char hostname[64] = "AuraDE";
    gethostname(hostname, sizeof(hostname) - 1);

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    uname(&uts);

    // Hero Banner (AuraDE About This Computer style)
    GtkWidget *hero = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_widget_add_css_class(hero, "hero-banner");

    GtkWidget *hero_badge = ui_make_badge("computer-symbolic", "badge-wifi", "row-badge");
    gtk_box_append(GTK_BOX(hero), hero_badge);

    GtkWidget *hcol = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(hcol, TRUE);

    char ht_buf[128];
    snprintf(ht_buf, sizeof(ht_buf), "%s • AuraDE Desktop", hostname);
    GtkWidget *ht = gtk_label_new(ht_buf);
    gtk_label_set_xalign(GTK_LABEL(ht), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(ht), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(ht), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(ht, "title");
    gtk_box_append(GTK_BOX(hcol), ht);

    char hs_buf[196];
    snprintf(hs_buf, sizeof(hs_buf), "Arch Linux  •  Wayland Native Compositor  •  Kernel %s", uts.release);
    GtkWidget *hs = gtk_label_new(hs_buf);
    gtk_label_set_xalign(GTK_LABEL(hs), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(hs), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(hs), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(hs, "subtitle");
    gtk_box_append(GTK_BOX(hcol), hs);
    gtk_box_append(GTK_BOX(hero), hcol);

    GtkWidget *ver_pill = gtk_label_new("AuraDE 2.0");
    gtk_widget_add_css_class(ver_pill, "connected-pill");
    gtk_widget_set_valign(ver_pill, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(hero), ver_pill);

    gtk_box_append(GTK_BOX(page), hero);

    // Hardware & System Specifications Card
    GtkWidget *c_sys = ui_card(page, "HARDWARE & SYSTEM SPECIFICATIONS");

    char cpu_model[128] = "Unknown Processor";
    FILE *fcpu = fopen("/proc/cpuinfo", "r");
    if (fcpu) {
        char line[256];
        while (fgets(line, sizeof(line), fcpu)) {
            if (strncmp(line, "model name", 10) == 0) {
                char *colon = strchr(line, ':');
                if (colon) {
                    strncpy(cpu_model, colon + 2, sizeof(cpu_model) - 1);
                    char *nl = strchr(cpu_model, '\n');
                    if (nl) *nl = '\0';
                    break;
                }
            }
        }
        fclose(fcpu);
    }

    char ram_str[64] = "Unknown RAM";
    FILE *fmem = fopen("/proc/meminfo", "r");
    if (fmem) {
        char line[256];
        while (fgets(line, sizeof(line), fmem)) {
            if (strncmp(line, "MemTotal:", 9) == 0) {
                long long kb = 0;
                if (sscanf(line + 9, "%lld", &kb) == 1) {
                    snprintf(ram_str, sizeof(ram_str), "%.1f GB", (double)kb / (1024.0 * 1024.0));
                    break;
                }
            }
        }
        fclose(fmem);
    }

    char kver_str[256];
    snprintf(kver_str, sizeof(kver_str), "%s (%s)", uts.release, uts.machine);

    static const struct {
        const char *name;
        const char *val;
        const char *icon;
        const char *badge;
    } SYS_ITEMS[] = {
        { "Computer Name", NULL, "computer-symbolic", "badge-wifi" },
        { "Operating System", "Arch Linux", "applications-system-symbolic", "badge-display" },
        { "Desktop Environment", "AuraDE (Wayland Native)", "preferences-desktop-display-symbolic", "badge-workspaces" },
        { "Kernel Version", NULL, "utilities-terminal-symbolic", "badge-keyboard" },
        { "Processor", NULL, "preferences-system-symbolic", "badge-dock" },
        { "Memory (RAM)", NULL, "drive-harddisk-solidstate-symbolic", "badge-gestures" },
    };

    for (size_t i = 0; i < sizeof(SYS_ITEMS) / sizeof(SYS_ITEMS[0]); i++) {
        const char *val = SYS_ITEMS[i].val;
        if (i == 0) val = hostname;
        else if (i == 3) val = kver_str;
        else if (i == 4) val = cpu_model;
        else if (i == 5) val = ram_str;

        GtkWidget *vl = gtk_label_new(val);
        gtk_widget_add_css_class(vl, "subtitle");
        gtk_label_set_ellipsize(GTK_LABEL(vl), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(vl), 28);
        ui_add_row(c_sys, SYS_ITEMS[i].name, NULL, vl, SYS_ITEMS[i].icon, SYS_ITEMS[i].badge);
    }

    // Configuration & Diagnostics Card
    GtkWidget *c_cfg = ui_card(page, "CONFIGURATION & DIAGNOSTICS");
    const char *cfg_path = config_get_default_path();
    GtkWidget *path_lbl = gtk_label_new(cfg_path);
    gtk_widget_add_css_class(path_lbl, "mono");
    gtk_label_set_selectable(GTK_LABEL(path_lbl), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(path_lbl), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(path_lbl), 24);

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *save = gtk_button_new_with_label("Save");
    gtk_widget_add_css_class(save, "btn-primary");
    g_signal_connect(save, "clicked", G_CALLBACK(on_save_clicked), NULL);
    gtk_box_append(GTK_BOX(buttons), save);

    GtkWidget *folder = gtk_button_new_with_label("Folder");
    g_signal_connect(folder, "clicked", G_CALLBACK(on_open_folder_clicked), NULL);
    gtk_box_append(GTK_BOX(buttons), folder);

    GtkWidget *reset = gtk_button_new_with_label("Defaults");
    gtk_widget_add_css_class(reset, "btn-destructive");
    g_signal_connect(reset, "clicked", G_CALLBACK(on_reset_defaults_clicked), NULL);
    gtk_box_append(GTK_BOX(buttons), reset);

    ui_add_row(c_cfg, "Configuration File", "JSON configuration live-reloaded by the AuraDE compositor", path_lbl, "document-properties-symbolic", "badge-about");
    ui_add_row(c_cfg, "Profile Actions", "Save, inspect, or reset all AuraDE settings to factory defaults", buttons, "preferences-system-symbolic", "badge-about");

    // Secret Easter Egg (~1 meter of scrolling down)
    GtkWidget *secret_spacer = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_size_request(secret_spacer, -1, 3200);
    gtk_box_append(GTK_BOX(page), secret_spacer);

    GtkWidget *c_pro = ui_card(page, "AURA PRO");
    GtkWidget *pro_btn = gtk_link_button_new_with_label(
        "https://www.youtube.com/watch?v=dQw4w9WgXcQ",
        "Claim Free Access"
    );
    gtk_widget_add_css_class(pro_btn, "btn-primary");
    ui_add_row(c_pro,
               "Subscription Aura Pro",
               "Free access to Aura AI 900b",
               pro_btn,
               "starred-symbolic",
               "badge-wifi");

    return page;
}

typedef struct {
    const char *title;
    const char *subtitle;
    const char *icon;
    const char *badge;
    const char *mimes[8];
    bool is_terminal;
} default_app_cat_t;

typedef struct {
    char *title;
    GPtrArray *apps; /* GAppInfo* */
    const char *mimes[8];
    bool is_terminal;
} default_app_state_t;

static void free_default_app_state(gpointer data) {
    default_app_state_t *st = (default_app_state_t *)data;
    if (!st) return;
    if (st->apps) g_ptr_array_unref(st->apps);
    g_free(st->title);
    g_free(st);
}

static void on_default_app_changed(int idx, gpointer user_data) {
    default_app_state_t *st = (default_app_state_t *)user_data;
    if (!st || !st->apps || idx < 0 || (guint)idx >= st->apps->len) return;

    GAppInfo *app = G_APP_INFO(g_ptr_array_index(st->apps, (guint)idx));
    const char *name = g_app_info_get_display_name(app);
    const char *id = g_app_info_get_id(app);

    if (st->is_terminal) {
        if (id) {
            const char *cfg_dir = g_get_user_config_dir();
            g_mkdir_with_parents(cfg_dir, 0755);
            char *path = g_build_filename(cfg_dir, "xdg-terminals.list", NULL);
            g_file_set_contents(path, id, -1, NULL);
            g_free(path);
        }
        const char *exec_bin = g_app_info_get_executable(app);
        if (exec_bin && exec_bin[0]) {
            gsettings_set_string("org.gnome.desktop.default-applications.terminal", "exec", exec_bin);
        }
    } else {
        for (int i = 0; st->mimes[i] != NULL; i++) {
            g_app_info_set_as_default_for_type(app, st->mimes[i], NULL);
        }
    }

    if (g_status_label && name) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Default %s set to %s", st->title, name);
        gtk_label_set_text(GTK_LABEL(g_status_label), msg);
    }
}

static bool app_in_ptr_array(GPtrArray *arr, const char *id) {
    if (!id) return false;
    for (guint i = 0; i < arr->len; i++) {
        GAppInfo *a = G_APP_INFO(g_ptr_array_index(arr, i));
        const char *aid = g_app_info_get_id(a);
        if (aid && strcmp(aid, id) == 0) return true;
    }
    return false;
}

static void add_default_app_row(GtkWidget *card, const default_app_cat_t *cat) {
    GPtrArray *apps = g_ptr_array_new_with_free_func(g_object_unref);
    int selected = 0;

    if (cat->is_terminal) {
        char *cur_term_id = NULL;
        char *list_path = g_build_filename(g_get_user_config_dir(), "xdg-terminals.list", NULL);
        char *contents = NULL;
        if (g_file_get_contents(list_path, &contents, NULL, NULL) && contents) {
            char **lines = g_strsplit(contents, "\n", -1);
            for (int i = 0; lines && lines[i]; i++) {
                char *trimmed = g_strstrip(lines[i]);
                if (trimmed[0] && trimmed[0] != '#') {
                    cur_term_id = g_strdup(trimmed);
                    break;
                }
            }
            g_strfreev(lines);
            g_free(contents);
        }
        g_free(list_path);

        char *gs_exec = gsettings_get_string("org.gnome.desktop.default-applications.terminal", "exec", "");

        GList *all = g_app_info_get_all();
        for (GList *l = all; l != NULL; l = l->next) {
            GAppInfo *app = G_APP_INFO(l->data);
            if (!G_IS_DESKTOP_APP_INFO(app) || !g_app_info_should_show(app)) continue;
            const char *cats = g_desktop_app_info_get_categories(G_DESKTOP_APP_INFO(app));
            if (!cats || !strstr(cats, "TerminalEmulator")) continue;
            const char *id = g_app_info_get_id(app);
            if (!id || app_in_ptr_array(apps, id)) continue;

            if (cur_term_id && strcmp(id, cur_term_id) == 0) {
                selected = (int)apps->len;
            } else if (!cur_term_id && gs_exec && gs_exec[0]) {
                const char *exe = g_app_info_get_executable(app);
                if (exe && g_str_has_suffix(exe, gs_exec)) {
                    selected = (int)apps->len;
                }
            }
            g_ptr_array_add(apps, g_object_ref(app));
        }
        g_list_free_full(all, g_object_unref);
        g_free(cur_term_id);
        g_free(gs_exec);
    } else {
        GAppInfo *def_app = g_app_info_get_default_for_type(cat->mimes[0], FALSE);
        const char *def_id = def_app ? g_app_info_get_id(def_app) : NULL;

        GList *list = g_app_info_get_all_for_type(cat->mimes[0]);
        for (GList *l = list; l != NULL; l = l->next) {
            GAppInfo *app = G_APP_INFO(l->data);
            const char *id = g_app_info_get_id(app);
            if (!id || app_in_ptr_array(apps, id)) continue;
            if (def_id && strcmp(id, def_id) == 0) {
                selected = (int)apps->len;
            }
            g_ptr_array_add(apps, g_object_ref(app));
        }
        g_list_free_full(list, g_object_unref);
        if (def_app) g_object_unref(def_app);
    }

    if (apps->len == 0) {
        g_ptr_array_unref(apps);
        GtkWidget *none_lbl = gtk_label_new("No apps installed");
        gtk_widget_add_css_class(none_lbl, "subtitle");
        ui_add_row(card, cat->title, cat->subtitle, none_lbl, cat->icon, cat->badge);
        return;
    }

    const char **labels = g_new0(const char *, apps->len + 1);
    for (guint i = 0; i < apps->len; i++) {
        GAppInfo *app = G_APP_INFO(g_ptr_array_index(apps, i));
        labels[i] = g_app_info_get_display_name(app);
    }

    default_app_state_t *st = g_new0(default_app_state_t, 1);
    st->title = g_strdup(cat->title);
    st->apps = apps;
    st->is_terminal = cat->is_terminal;
    for (int i = 0; i < 8 && cat->mimes[i]; i++) {
        st->mimes[i] = cat->mimes[i];
    }

    GtkWidget *dd = ui_dropdown(labels, (int)apps->len, selected, on_default_app_changed, st);
    g_signal_connect_swapped(dd, "destroy", G_CALLBACK(free_default_app_state), st);
    g_free(labels);

    ui_add_row(card, cat->title, cat->subtitle, dd, cat->icon, cat->badge);
}

GtkWidget *build_page_default_apps(void) {
    GtkWidget *page = ui_page_container("Default Apps", "Choose preferred applications for files, links, media, and terminal");

    GtkWidget *c_sys = ui_card(page, "System & Internet");
    static const default_app_cat_t SYS_CATS[] = {
        {
            "File Manager",
            "Opens folders and downloads (e.g. Nautilus, Dolphin, Thunar)",
            "system-file-manager-symbolic",
            "badge-wifi",
            { "inode/directory", NULL },
            false
        },
        {
            "Web Browser",
            "Opens web links and HTML documents",
            "web-browser-symbolic",
            "badge-bluetooth",
            { "x-scheme-handler/https", "x-scheme-handler/http", "text/html", "application/xhtml+xml", NULL },
            false
        },
        {
            "Terminal",
            "Default terminal emulator",
            "utilities-terminal-symbolic",
            "badge-keyboard",
            { NULL },
            true
        },
        {
            "Mail Client",
            "Opens mailto: links and email messages",
            "mail-unread-symbolic",
            "badge-sound",
            { "x-scheme-handler/mailto", NULL },
            false
        },
    };
    for (size_t i = 0; i < sizeof(SYS_CATS) / sizeof(SYS_CATS[0]); i++) {
        add_default_app_row(c_sys, &SYS_CATS[i]);
    }

    GtkWidget *c_media = ui_card(page, "Media & Documents");
    static const default_app_cat_t MEDIA_CATS[] = {
        {
            "Video Player",
            "Plays MP4, MKV, WebM, AVI and MOV video files",
            "video-x-generic-symbolic",
            "badge-display",
            { "video/mp4", "video/x-matroska", "video/webm", "video/x-msvideo", "video/quicktime", NULL },
            false
        },
        {
            "Music Player",
            "Plays MP3, FLAC, OGG, WAV and AAC audio files",
            "audio-x-generic-symbolic",
            "badge-sound",
            { "audio/mpeg", "audio/flac", "audio/ogg", "audio/x-wav", "audio/mp4", "audio/aac", NULL },
            false
        },
        {
            "Photo Viewer",
            "Opens PNG, JPEG, WebP, GIF and SVG images",
            "image-x-generic-symbolic",
            "badge-appearance",
            { "image/png", "image/jpeg", "image/webp", "image/gif", "image/bmp", "image/svg+xml", NULL },
            false
        },
        {
            "PDF & Document Viewer",
            "Opens PDF documents",
            "x-office-document-symbolic",
            "badge-workspaces",
            { "application/pdf", NULL },
            false
        },
        {
            "Text & Code Editor",
            "Opens plain text and configuration files",
            "accessories-text-editor-symbolic",
            "badge-mouse",
            { "text/plain", NULL },
            false
        },
        {
            "Archive Manager",
            "Opens ZIP, TAR, GZ, 7Z and RAR archives",
            "package-x-generic-symbolic",
            "badge-dock",
            { "application/zip", "application/x-tar", "application/gzip", "application/x-7z-compressed", "application/vnd.rar", NULL },
            false
        },
    };
    for (size_t i = 0; i < sizeof(MEDIA_CATS) / sizeof(MEDIA_CATS[0]); i++) {
        add_default_app_row(c_media, &MEDIA_CATS[i]);
    }

    return page;
}

static void on_ext_reenable_clicked(GtkButton *btn, gpointer user_data) {
    GtkWidget *status_lbl = GTK_WIDGET(user_data);
    const char *home = getenv("HOME");
    if (home && *home) {
        char path[512];
        snprintf(path, sizeof(path), "%s/.config/aurade/ext_disabled", home);
        unlink(path);
    }
    gtk_widget_set_sensitive(GTK_WIDGET(btn), FALSE);
    gtk_button_set_label(btn, "Re-enabled (Restart DE)");
    if (status_lbl) {
        gtk_label_set_text(GTK_LABEL(status_lbl), "Safe Mode cleared. Restart AuraDE to load extensions.");
    }
}

static void on_ext_open_dir_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    const char *home = getenv("HOME");
    if (home && *home) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd), "mkdir -p '%s/.local/share/aurade/extensions' && xdg-open '%s/.local/share/aurade/extensions' >/dev/null 2>&1 &", home, home);
        run_cmd_async(cmd);
    }
}

GtkWidget *build_page_extensions(void) {
    GtkWidget *page = ui_page_container("Extensions", "Native .so modules that extend AuraDE UI or modify compositor behavior.");

    const char *home = getenv("HOME");
    char flag_path[512] = {0};
    bool safe_mode = false;
    char crash_info[256] = {0};
    if (home && *home) {
        snprintf(flag_path, sizeof(flag_path), "%s/.config/aurade/ext_disabled", home);
        FILE *fp = fopen(flag_path, "r");
        if (fp) {
            safe_mode = true;
            size_t r = fread(crash_info, 1, sizeof(crash_info) - 1, fp);
            crash_info[r] = '\0';
            fclose(fp);
        }
    }

    GtkWidget *c_status = ui_card(page, "EXTENSION RUNTIME");
    if (safe_mode) {
        char msg[320];
        snprintf(msg, sizeof(msg), "All extensions disabled after a crash (%s).",
                 crash_info[0] ? crash_info : "unknown module");
        GtkWidget *btn = gtk_button_new_with_label("Re-enable Extensions");
        gtk_widget_add_css_class(btn, "suggested-action");
        GtkWidget *row = ui_add_row(c_status, "Safe Mode Active", msg, btn,
                                    "dialog-warning-symbolic", "badge-gestures");
        (void)row;
        g_signal_connect(btn, "clicked", G_CALLBACK(on_ext_reenable_clicked), NULL);
    } else {
        GtkWidget *btn_open = gtk_button_new_with_label("Open Folder");
        ui_add_row(c_status, "Extension Engine Active",
                   "Place compiled .so modules in ~/.local/share/aurade/extensions/",
                   btn_open, "application-x-addon-symbolic", "badge-appearance");
        g_signal_connect(btn_open, "clicked", G_CALLBACK(on_ext_open_dir_clicked), NULL);
    }

    GtkWidget *c_list = ui_card(page, "INSTALLED MODULES");
    const char *dirs[2] = { NULL, "/usr/local/share/aurade/extensions" };
    char user_dir[512] = {0};
    if (home && *home) {
        snprintf(user_dir, sizeof(user_dir), "%s/.local/share/aurade/extensions", home);
        dirs[0] = user_dir;
    }

    int found = 0;
    for (int d_idx = 0; d_idx < 2; d_idx++) {
        if (!dirs[d_idx]) continue;
        GDir *dir = g_dir_open(dirs[d_idx], 0, NULL);
        if (!dir) continue;
        const char *name;
        while ((name = g_dir_read_name(dir)) != NULL) {
            if (!g_str_has_suffix(name, ".so")) continue;
            found++;
            GtkWidget *pill = gtk_label_new(safe_mode ? "Disabled (Safe Mode)" : "Enabled");
            gtk_widget_add_css_class(pill, safe_mode ? "disconnected-pill" : "connected-pill");
            ui_add_row(c_list, name, dirs[d_idx], pill, "application-x-addon-symbolic", "badge-appearance");
        }
        g_dir_close(dir);
    }
    if (found == 0) {
        ui_add_row(c_list, "No Extensions Installed",
                   "SDK header: src/ext/aurade_ext.h (compile with gcc -shared -fPIC)",
                   NULL, "emblem-documents-symbolic", "badge-about");
    }

    return page;
}

// -------------------------------------------------------------
// PAGE: BATTERY & POWER
// -------------------------------------------------------------

static long pwr_read_sysfs_long(const char *dir, const char *file) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, file);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    long v = -1;
    if (fscanf(f, "%ld", &v) != 1) v = -1;
    fclose(f);
    return v;
}

static bool pwr_read_sysfs_str(const char *dir, const char *file, char *out, size_t sz) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, file);
    FILE *f = fopen(p, "r");
    if (!f) return false;
    bool ok = (fgets(out, (int)sz, f) != NULL);
    fclose(f);
    if (ok) out[strcspn(out, "\r\n")] = '\0';
    return ok && out[0] != '\0';
}

static bool pwr_find_battery_dir(char *out, size_t sz) {
    GDir *d = g_dir_open("/sys/class/power_supply", 0, NULL);
    if (!d) return false;
    const char *name;
    bool found = false;
    while ((name = g_dir_read_name(d)) != NULL) {
        if (g_str_has_prefix(name, "BAT")) {
            snprintf(out, sz, "/sys/class/power_supply/%s", name);
            found = true;
            break;
        }
    }
    g_dir_close(d);
    return found;
}

static void on_pwr_profile_changed(int idx, gpointer user_data) {
    (void)user_data;
    const char *prof = (idx == 0) ? "power-saver" : (idx == 2 ? "performance" : "balanced");
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "powerprofilesctl set %s 2>/dev/null", prof);
    run_cmd_async(cmd);
}

static void on_pwr_topbar_pct_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.topbar_battery_percent = active;
}

static void on_pwr_low_res_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.low_resources_mode = active;
}

static void on_pwr_low_res_auto_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.low_resources_auto_battery = active;
}

static void on_pwr_dim_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const int vals[6] = { 0, 2, 5, 10, 15, 30 };
    if (idx >= 0 && idx < 6) {
        g_config.power_idle_dim_min = vals[idx];
        gsettings_set_bool("org.gnome.settings-daemon.plugins.power", "idle-dim", vals[idx] > 0);
    }
}

static void on_pwr_lock_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const int vals[7] = { 0, 1, 2, 5, 10, 15, 30 };
    if (idx >= 0 && idx < 7) {
        g_config.power_idle_lock_min = vals[idx];
    }
}

static void on_pwr_suspend_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const int vals[5] = { 0, 10, 15, 30, 60 };
    if (idx >= 0 && idx < 5) {
        g_config.power_idle_suspend_min = vals[idx];
        gsettings_set_int("org.gnome.settings-daemon.plugins.power", "sleep-inactive-battery-timeout", vals[idx] * 60);
    }
}

static void on_pwr_lid_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const char *vals[3] = { "suspend", "lock", "nothing" };
    if (idx >= 0 && idx < 3) {
        strncpy(g_config.power_lid_action, vals[idx], sizeof(g_config.power_lid_action) - 1);
    }
}

static void on_pwr_btn_action_changed(int idx, gpointer user_data) {
    GtkWidget **cmd_row_ptr = (GtkWidget **)user_data;
    static const char *vals[6] = { "poweroff", "sleep", "lock", "power_menu", "nothing", "custom" };
    if (idx >= 0 && idx < 6) {
        snprintf(g_config.power_button_action, sizeof(g_config.power_button_action), "%s", vals[idx]);
        if (cmd_row_ptr && *cmd_row_ptr) {
            gtk_widget_set_visible(*cmd_row_ptr, idx == 5);
        }
    }
}

static void on_pwr_btn_cmd_changed(const char *text, gpointer user_data) {
    (void)user_data;
    snprintf(g_config.power_button_command, sizeof(g_config.power_button_command), "%s", text ? text : "");
}

static void on_pwr_low_bat_changed(double val, gpointer user_data) {
    (void)user_data;
    g_config.power_low_battery_pct = (int)lround(val);
}

typedef struct {
    GtkWidget *pct_lbl;
    GtkWidget *prog;
    GtkWidget *rate_lbl;
    GtkWidget *health_lbl;
    GtkWidget *dd_prof;
    char bat_dir[256];
} pwr_status_widgets_t;

static void pwr_refresh_status(pwr_status_widgets_t *w) {
    if (!w) return;
    if (w->bat_dir[0] && w->pct_lbl) {
        long cap = pwr_read_sysfs_long(w->bat_dir, "capacity");
        char status[64] = "Unknown";
        pwr_read_sysfs_str(w->bat_dir, "status", status, sizeof(status));

        long p_now = pwr_read_sysfs_long(w->bat_dir, "power_now");
        long e_now = pwr_read_sysfs_long(w->bat_dir, "energy_now");
        long e_full = pwr_read_sysfs_long(w->bat_dir, "energy_full");
        long e_des = pwr_read_sysfs_long(w->bat_dir, "energy_full_design");

        long c_now = pwr_read_sysfs_long(w->bat_dir, "current_now");
        long v_now = pwr_read_sysfs_long(w->bat_dir, "voltage_now");
        long ch_now = pwr_read_sysfs_long(w->bat_dir, "charge_now");
        long ch_full = pwr_read_sysfs_long(w->bat_dir, "charge_full");
        long ch_des = pwr_read_sysfs_long(w->bat_dir, "charge_full_design");
        long cycles = pwr_read_sysfs_long(w->bat_dir, "cycle_count");

        double watts = 0.0;
        if (p_now > 0) watts = (double)p_now / 1e6;
        else if (c_now > 0 && v_now > 0) watts = ((double)c_now / 1e6) * ((double)v_now / 1e6);

        int mins = -1;
        bool charging = (strcmp(status, "Charging") == 0);
        if (strcmp(status, "Discharging") == 0) {
            if (e_now > 0 && p_now > 0) mins = (int)lround(((double)e_now / (double)p_now) * 60.0);
            else if (ch_now > 0 && c_now > 0) mins = (int)lround(((double)ch_now / (double)c_now) * 60.0);
        } else if (charging) {
            if (e_full > e_now && p_now > 0) mins = (int)lround(((double)(e_full - e_now) / (double)p_now) * 60.0);
            else if (ch_full > ch_now && c_now > 0) mins = (int)lround(((double)(ch_full - ch_now) / (double)c_now) * 60.0);
        }

        char pct_buf[64];
        snprintf(pct_buf, sizeof(pct_buf), "%ld%% (%s)", cap >= 0 ? cap : 0, status);
        gtk_label_set_text(GTK_LABEL(w->pct_lbl), pct_buf);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(w->prog), cap >= 0 ? (double)cap / 100.0 : 0.0);

        char rate_buf[128];
        if (watts > 0.2 && mins > 0) {
            int h = mins / 60, m = mins % 60;
            if (h > 0) snprintf(rate_buf, sizeof(rate_buf), "%.1f W • %dh %dm %s", watts, h, m, charging ? "to full" : "remaining");
            else snprintf(rate_buf, sizeof(rate_buf), "%.1f W • %dm %s", watts, m, charging ? "to full" : "remaining");
        } else if (watts > 0.2) {
            snprintf(rate_buf, sizeof(rate_buf), "%.1f W (%s)", watts, status);
        } else {
            snprintf(rate_buf, sizeof(rate_buf), "%s", status);
        }
        gtk_label_set_text(GTK_LABEL(w->rate_lbl), rate_buf);

        int health = -1;
        if (e_full > 0 && e_des > 0) health = (int)lround(100.0 * (double)e_full / (double)e_des);
        else if (ch_full > 0 && ch_des > 0) health = (int)lround(100.0 * (double)ch_full / (double)ch_des);
        if (health > 100) health = 100;

        char hbuf[128];
        if (health >= 0 && cycles > 0) snprintf(hbuf, sizeof(hbuf), "%d%% • %ld cycles", health, cycles);
        else if (health >= 0) snprintf(hbuf, sizeof(hbuf), "%d%% of design capacity", health);
        else snprintf(hbuf, sizeof(hbuf), "Unavailable");
        gtk_label_set_text(GTK_LABEL(w->health_lbl), hbuf);
    }

    if (w->dd_prof) {
        char pbuf[64] = {0};
        if (run_cmd_capture("powerprofilesctl get 2>/dev/null", pbuf, sizeof(pbuf))) {
            guint cur = 1;
            if (strcmp(pbuf, "power-saver") == 0) cur = 0;
            else if (strcmp(pbuf, "performance") == 0) cur = 2;
            if (gtk_drop_down_get_selected(GTK_DROP_DOWN(w->dd_prof)) != cur) {
                g_ui_syncing = true;
                gtk_drop_down_set_selected(GTK_DROP_DOWN(w->dd_prof), cur);
                g_ui_syncing = false;
            }
        }
    }
}

static gboolean on_pwr_auto_refresh(gpointer user_data) {
    if (!g_stack) return G_SOURCE_CONTINUE;
    const char *vis = gtk_stack_get_visible_child_name(GTK_STACK(g_stack));
    if (!vis || strcmp(vis, "power") != 0) return G_SOURCE_CONTINUE;
    pwr_refresh_status((pwr_status_widgets_t *)user_data);
    return G_SOURCE_CONTINUE;
}

static void on_pwr_refresh_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    pwr_refresh_status((pwr_status_widgets_t *)user_data);
}

GtkWidget *build_page_power(void) {
    GtkWidget *page = ui_page_container("Battery & Power", "Battery health, charging telemetry, power profiles, and sleep behavior.");

    char bat_dir[256] = {0};
    bool has_bat = pwr_find_battery_dir(bat_dir, sizeof(bat_dir));
    pwr_status_widgets_t *st = g_new0(pwr_status_widgets_t, 1);

    // 1. Battery Status Card
    GtkWidget *c_stat = ui_card(page, "BATTERY STATUS");
    if (has_bat) {
        strncpy(st->bat_dir, bat_dir, sizeof(st->bat_dir) - 1);

        st->pct_lbl = gtk_label_new("...");
        gtk_widget_add_css_class(st->pct_lbl, "connected-pill");
        ui_add_row(c_stat, "Charge Level", "Current battery percentage and charging state", st->pct_lbl, "battery-full-charged-symbolic", "badge-sound");

        st->prog = gtk_progress_bar_new();
        gtk_widget_set_size_request(st->prog, 140, 8);
        ui_add_row(c_stat, "Charge Bar", "Visual battery charge indicator", st->prog, "battery-good-symbolic", "badge-sound");

        st->rate_lbl = gtk_label_new("...");
        ui_add_row(c_stat, "Charging & Power Draw", "Live wattage and estimated time remaining", st->rate_lbl, "weather-storm-symbolic", "badge-appearance");

        char model[128] = "System Battery";
        char mfg[64] = {0}, mdl[64] = {0};
        bool hm = pwr_read_sysfs_str(bat_dir, "manufacturer", mfg, sizeof(mfg));
        bool hd = pwr_read_sysfs_str(bat_dir, "model_name", mdl, sizeof(mdl));
        if (hm && hd) snprintf(model, sizeof(model), "%s %s", mfg, mdl);
        else if (hd) snprintf(model, sizeof(model), "%s", mdl);

        st->health_lbl = gtk_label_new("...");
        ui_add_row(c_stat, "Battery Health", model, st->health_lbl, "emblem-ok-symbolic", "badge-sound");

        GtkWidget *btn_ref = gtk_button_new_with_label("Refresh");
        ui_add_row(c_stat, "Update Telemetry", "Re-read live power and charging values from sysfs", btn_ref, "view-refresh-symbolic", "badge-appearance");
        g_signal_connect(btn_ref, "clicked", G_CALLBACK(on_pwr_refresh_clicked), st);
    } else {
        ui_add_row(c_stat, "AC Power (No Battery Detected)", "Running on desktop / external power supply", NULL, "ac-adapter-symbolic", "badge-sound");
    }

    // 2. Power Mode Card
    GtkWidget *c_mode = ui_card(page, "POWER MODE");
    static const char *const PROFILES[] = { "Power Saver", "Balanced", "Performance", NULL };
    int cur_prof = 1;
    char pbuf[64] = {0};
    if (run_cmd_capture("powerprofilesctl get 2>/dev/null", pbuf, sizeof(pbuf))) {
        if (strcmp(pbuf, "power-saver") == 0) cur_prof = 0;
        else if (strcmp(pbuf, "performance") == 0) cur_prof = 2;
    }
    GtkWidget *dd_prof = ui_dropdown(PROFILES, 3, cur_prof, on_pwr_profile_changed, NULL);
    st->dd_prof = dd_prof;
    ui_add_row(c_mode, "Active Power Profile", "Adjust CPU governor and platform thermal/power profile", dd_prof, "speedometer-symbolic", "badge-gestures");

    pwr_refresh_status(st);
    g_timeout_add(2000, on_pwr_auto_refresh, st);

    GtkWidget *sw_pct = ui_switch(g_config.topbar_battery_percent, on_pwr_topbar_pct_toggled, NULL);
    ui_add_row(c_mode, "Show Percentage in Top Bar", "Display numeric battery percentage next to the topbar battery icon", sw_pct, "preferences-desktop-display-symbolic", "badge-appearance");

    GtkWidget *sw_lowres = ui_switch(g_config.low_resources_mode, on_pwr_low_res_toggled, NULL);
    ui_add_row(c_mode, "Low-Resources Mode", "Turn off all blur, liquid glass and transparency to save CPU/GPU and battery", sw_lowres, "battery-level-30-symbolic", "badge-gestures");

    GtkWidget *sw_lowres_auto = ui_switch(g_config.low_resources_auto_battery, on_pwr_low_res_auto_toggled, NULL);
    ui_add_row(c_mode, "Auto Low-Resources on Battery", "Enable Low-Resources Mode automatically while running on battery power", sw_lowres_auto, "battery-caution-symbolic", "badge-gestures");


    // 3. Power Management Card
    GtkWidget *c_mgmt = ui_card(page, "POWER & BATTERY MANAGEMENT");

    static const char *const DIM_LABELS[] = { "Never", "2 minutes", "5 minutes", "10 minutes", "15 minutes", "30 minutes", NULL };
    static const int DIM_VALS[6] = { 0, 2, 5, 10, 15, 30 };
    int sel_dim = 2;
    for (int i = 0; i < 6; i++) if (DIM_VALS[i] == g_config.power_idle_dim_min) sel_dim = i;
    GtkWidget *dd_dim = ui_dropdown(DIM_LABELS, 6, sel_dim, on_pwr_dim_changed, NULL);
    ui_add_row(c_mgmt, "Dim Screen After", "Automatically dim display when idle on battery", dd_dim, "display-brightness-symbolic", "badge-display");

    static const char *const LOCK_LABELS[] = { "Never", "1 minute", "2 minutes", "5 minutes", "10 minutes", "15 minutes", "30 minutes", NULL };
    static const int LOCK_VALS[7] = { 0, 1, 2, 5, 10, 15, 30 };
    int sel_lock = 3;
    for (int i = 0; i < 7; i++) if (LOCK_VALS[i] == g_config.power_idle_lock_min) sel_lock = i;
    GtkWidget *dd_lock = ui_dropdown(LOCK_LABELS, 7, sel_lock, on_pwr_lock_changed, NULL);
    ui_add_row(c_mgmt, "Lock Screen After", "Automatically lock screen after inactivity", dd_lock, "system-lock-screen-symbolic", "badge-workspaces");

    static const char *const SUSP_LABELS[] = { "Never", "10 minutes", "15 minutes", "30 minutes", "1 hour", NULL };
    static const int SUSP_VALS[5] = { 0, 10, 15, 30, 60 };
    int sel_susp = 3;
    for (int i = 0; i < 5; i++) if (SUSP_VALS[i] == g_config.power_idle_suspend_min) sel_susp = i;
    GtkWidget *dd_susp = ui_dropdown(SUSP_LABELS, 5, sel_susp, on_pwr_suspend_changed, NULL);
    ui_add_row(c_mgmt, "Auto-Suspend After", "Put system to sleep after inactivity on battery", dd_susp, "weather-clear-night-symbolic", "badge-workspaces");

    static const char *const LID_LABELS[] = { "Suspend", "Lock Screen", "Do Nothing", NULL };
    int sel_lid = 0;
    if (strcmp(g_config.power_lid_action, "lock") == 0) sel_lid = 1;
    else if (strcmp(g_config.power_lid_action, "nothing") == 0) sel_lid = 2;
    GtkWidget *dd_lid = ui_dropdown(LID_LABELS, 3, sel_lid, on_pwr_lid_changed, NULL);
    ui_add_row(c_mgmt, "When Lid is Closed", "Action performed when laptop lid closes", dd_lid, "computer-laptop-symbolic", "badge-display");

    static const char *const BTN_LABELS[] = {
        "Power Off", "Sleep", "Lock Screen", "Power Menu", "Do Nothing", "Custom Command", NULL
    };
    static const char *const BTN_VALS[6] = {
        "poweroff", "sleep", "lock", "power_menu", "nothing", "custom"
    };
    int sel_btn = 0;
    for (int i = 0; i < 6; i++) {
        if (strcmp(g_config.power_button_action, BTN_VALS[i]) == 0) {
            sel_btn = i;
            break;
        }
    }
    GtkWidget **btn_cmd_row_ptr = g_new0(GtkWidget *, 1);
    GtkWidget *dd_btn = ui_dropdown(BTN_LABELS, 6, sel_btn, on_pwr_btn_action_changed, btn_cmd_row_ptr);
    g_signal_connect_swapped(dd_btn, "destroy", G_CALLBACK(g_free), btn_cmd_row_ptr);
    ui_add_row(c_mgmt, "When Power Button is Pressed", "Action performed when pressing the hardware power button",
               dd_btn, "system-shutdown-symbolic", "badge-sound");

    GtkWidget *ent_btn_cmd = ui_entry(g_config.power_button_command, "e.g. kitty or systemctl hibernate",
                                      on_pwr_btn_cmd_changed, NULL);
    gtk_widget_set_size_request(ent_btn_cmd, 200, -1);
    GtkWidget *btn_cmd_row = ui_add_row(c_mgmt, "Power Button Command",
                                        "Shell command executed when pressing the power button",
                                        ent_btn_cmd, "utilities-terminal-symbolic", "badge-keyboard");
    *btn_cmd_row_ptr = btn_cmd_row;
    gtk_widget_set_visible(btn_cmd_row, sel_btn == 5);

    GtkWidget *sc_low = ui_scale(g_config.power_low_battery_pct > 0 ? g_config.power_low_battery_pct : 20, 10, 30, 5, 0, on_pwr_low_bat_changed, NULL);
    ui_add_row(c_mgmt, "Low Battery Warning (%)", "Highlight battery indicator when charge falls below threshold", sc_low, "battery-caution-symbolic", "badge-gestures");

    return page;
}

// -------------------------------------------------------------
// PAGE: WIDGETS
// -------------------------------------------------------------

static GtkWidget *g_widgets_list_box = NULL;
static GtkWidget *g_cw_title_entry = NULL;
static GtkWidget *g_cw_cmd_entry = NULL;
static int g_cw_size_idx = 0;
static int g_cw_interval_sec = 10;

static void rebuild_widgets_list(void);

static void on_widgets_enabled_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.widgets_enabled = active;
}

static void on_widget_item_toggled(bool active, gpointer user_data) {
    int idx = GPOINTER_TO_INT(user_data);
    if (idx >= 0 && idx < g_config.widgets_count) {
        g_config.widgets[idx].enabled = active;
    }
}

static void on_widget_size_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    if (idx >= 0 && idx < g_config.widgets_count) {
        if (strcmp(g_config.widgets[idx].size, "medium") == 0) {
            snprintf(g_config.widgets[idx].size, sizeof(g_config.widgets[idx].size), "small");
        } else {
            snprintf(g_config.widgets[idx].size, sizeof(g_config.widgets[idx].size), "medium");
        }
        settings_schedule_save();
        rebuild_widgets_list();
    }
}

static void on_widget_remove_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    if (idx >= 0 && idx < g_config.widgets_count) {
        for (int i = idx; i < g_config.widgets_count - 1; i++) {
            g_config.widgets[i] = g_config.widgets[i + 1];
        }
        g_config.widgets_count--;
        settings_schedule_save();
        rebuild_widgets_list();
    }
}

static void add_widget_entry(const char *type, const char *title, const char *cmd, const char *size, int interval_sec) {
    if (g_config.widgets_count >= MAX_DESKTOP_WIDGETS) return;
    int idx = g_config.widgets_count++;
    memset(&g_config.widgets[idx], 0, sizeof(g_config.widgets[idx]));
    snprintf(g_config.widgets[idx].type, sizeof(g_config.widgets[idx].type), "%s", type);
    snprintf(g_config.widgets[idx].title, sizeof(g_config.widgets[idx].title), "%s", title);
    snprintf(g_config.widgets[idx].command, sizeof(g_config.widgets[idx].command), "%s", cmd ? cmd : "");
    snprintf(g_config.widgets[idx].size, sizeof(g_config.widgets[idx].size), "%s", size ? size : "small");
    g_config.widgets[idx].x = 24 + (idx % 3) * 190;
    g_config.widgets[idx].y = 54 + (idx / 3) * 190;
    g_config.widgets[idx].interval_sec = interval_sec > 0 ? interval_sec : 10;
    g_config.widgets[idx].enabled = true;
    settings_schedule_save();
    rebuild_widgets_list();
}

static void on_add_builtin_widget_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    const char *kind = (const char *)user_data;
    if (strcmp(kind, "batteries") == 0) add_widget_entry("batteries", "Batteries", "", "medium", 10);
    else if (strcmp(kind, "clock") == 0) add_widget_entry("clock", "Clock", "", "small", 1);
    else if (strcmp(kind, "calendar") == 0) add_widget_entry("calendar", "Calendar", "", "small", 60);
    else if (strcmp(kind, "notes") == 0) add_widget_entry("notes", "Quick Notes", "", "medium", 10);
}

static void on_cw_size_changed(int idx, gpointer user_data) {
    (void)user_data;
    g_cw_size_idx = idx;
}

static void on_cw_interval_changed(double val, gpointer user_data) {
    (void)user_data;
    g_cw_interval_sec = (int)lround(val);
}

static void on_add_custom_widget_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    if (!g_cw_title_entry || !g_cw_cmd_entry) return;
    const char *title = gtk_editable_get_text(GTK_EDITABLE(g_cw_title_entry));
    const char *cmd = gtk_editable_get_text(GTK_EDITABLE(g_cw_cmd_entry));
    if (!cmd || !*cmd) return;
    if (!title || !*title) title = "Custom Widget";
    add_widget_entry("custom", title, cmd, (g_cw_size_idx == 1) ? "medium" : "small", g_cw_interval_sec);
    gtk_editable_set_text(GTK_EDITABLE(g_cw_title_entry), "");
    gtk_editable_set_text(GTK_EDITABLE(g_cw_cmd_entry), "");
}

static void rebuild_widgets_list(void) {
    if (!g_widgets_list_box) return;
    GtkWidget *child = gtk_widget_get_first_child(g_widgets_list_box);
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(GTK_BOX(g_widgets_list_box), child);
        child = next;
    }

    if (g_config.widgets_count == 0) {
        GtkWidget *empty = gtk_label_new("No desktop widgets added yet.");
        gtk_widget_add_css_class(empty, "row-subtitle");
        gtk_widget_set_margin_top(empty, 12);
        gtk_widget_set_margin_bottom(empty, 12);
        gtk_box_append(GTK_BOX(g_widgets_list_box), empty);
        return;
    }

    for (int i = 0; i < g_config.widgets_count; i++) {
        GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_set_valign(ctrl, GTK_ALIGN_CENTER);

        const char *sz_lbl = (strcmp(g_config.widgets[i].size, "medium") == 0) ? "Medium" : "Small";
        GtkWidget *btn_sz = gtk_button_new_with_label(sz_lbl);
        gtk_widget_add_css_class(btn_sz, "btn-subtle");
        gtk_widget_set_valign(btn_sz, GTK_ALIGN_CENTER);
        g_signal_connect(btn_sz, "clicked", G_CALLBACK(on_widget_size_clicked), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(ctrl), btn_sz);

        GtkWidget *sw = ui_switch(g_config.widgets[i].enabled, on_widget_item_toggled, GINT_TO_POINTER(i));
        gtk_widget_set_valign(sw, GTK_ALIGN_CENTER);
        gtk_box_append(GTK_BOX(ctrl), sw);

        GtkWidget *btn_rm = gtk_button_new_from_icon_name("user-trash-symbolic");
        gtk_widget_add_css_class(btn_rm, "btn-icon-destructive");
        gtk_widget_set_valign(btn_rm, GTK_ALIGN_CENTER);
        g_signal_connect(btn_rm, "clicked", G_CALLBACK(on_widget_remove_clicked), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(ctrl), btn_rm);

        char sub[320];
        if (strcmp(g_config.widgets[i].type, "custom") == 0) {
            snprintf(sub, sizeof(sub), "Custom • %s • %ds", g_config.widgets[i].command, g_config.widgets[i].interval_sec);
        } else {
            snprintf(sub, sizeof(sub), "Type: %s • Drag on desktop to reposition (%d, %d)",
                     g_config.widgets[i].type, g_config.widgets[i].x, g_config.widgets[i].y);
        }
        const char *title = g_config.widgets[i].title[0] ? g_config.widgets[i].title : g_config.widgets[i].type;
        ui_add_row(g_widgets_list_box, title, sub, ctrl, "view-app-grid-symbolic", "badge-appearance");
    }
}

GtkWidget *build_page_widgets(void) {
    GtkWidget *page = ui_page_container("Widgets", "Glass desktop widgets for batteries & headphones, analog clock, calendar, quick .txt notes, and custom scripts.");

    // General Card
    GtkWidget *c_gen = ui_card(page, "DESKTOP WIDGETS");
    GtkWidget *sw_en = ui_switch(g_config.widgets_enabled, on_widgets_enabled_toggled, NULL);
    ui_add_row(c_gen, "Show Desktop Widgets", "Display interactive glass widgets on the wallpaper (adapts to Light & Dark mode)", sw_en, "view-app-grid-symbolic", "badge-appearance");

    // Active Widgets Card
    g_widgets_list_box = ui_card(page, "ACTIVE WIDGETS");
    rebuild_widgets_list();

    // Quick Add Built-in Widgets
    GtkWidget *c_add = ui_card(page, "ADD BUILT-IN WIDGET");
    GtkWidget *row_btns = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(row_btns), GTK_SELECTION_NONE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(row_btns), 4);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(row_btns), 1);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(row_btns), 8);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(row_btns), 8);
    gtk_widget_set_margin_top(row_btns, 8);
    gtk_widget_set_margin_bottom(row_btns, 8);
    gtk_widget_set_margin_start(row_btns, 12);
    gtk_widget_set_margin_end(row_btns, 12);

    const struct { const char *label; const char *kind; } builtins[] = {
        { "+ Batteries & Headphones", "batteries" },
        { "+ Analog Clock", "clock" },
        { "+ Calendar", "calendar" },
        { "+ Quick Notes (.txt)", "notes" },
    };
    for (int i = 0; i < 4; i++) {
        GtkWidget *b = gtk_button_new_with_label(builtins[i].label);
        gtk_widget_add_css_class(b, "btn-subtle");
        g_signal_connect(b, "clicked", G_CALLBACK(on_add_builtin_widget_clicked), (gpointer)builtins[i].kind);
        gtk_flow_box_append(GTK_FLOW_BOX(row_btns), b);
    }
    gtk_box_append(GTK_BOX(c_add), row_btns);

    // Custom Widget Builder Card
    GtkWidget *c_custom = ui_card(page, "CREATE CUSTOM WIDGET");
    g_cw_title_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(g_cw_title_entry), "e.g. System Uptime");
    gtk_widget_set_size_request(g_cw_title_entry, 180, -1);
    ui_add_row(c_custom, "Widget Title", "Header shown at the top of your custom widget", g_cw_title_entry, "document-edit-symbolic", "badge-appearance");

    g_cw_cmd_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(g_cw_cmd_entry), "e.g. uptime -p || sensors | head -n 4");
    gtk_widget_set_size_request(g_cw_cmd_entry, 200, -1);
    ui_add_row(c_custom, "Shell Command", "Command whose output is rendered inside the glass widget", g_cw_cmd_entry, "utilities-terminal-symbolic", "badge-keyboard");

    static const char *const CW_SIZES[] = { "Small (176x176)", "Medium (364x176)", NULL };
    GtkWidget *dd_sz = ui_dropdown(CW_SIZES, 2, g_cw_size_idx, on_cw_size_changed, NULL);
    ui_add_row(c_custom, "Widget Size", "Choose compact square or wide medium card", dd_sz, "view-fullscreen-symbolic", "badge-display");

    GtkWidget *sc_iv = ui_scale((double)g_cw_interval_sec, 1.0, 120.0, 1.0, 0, on_cw_interval_changed, NULL);
    ui_add_row(c_custom, "Refresh Interval (sec)", "How often the command re-runs in the background", sc_iv, "view-refresh-symbolic", "badge-workspaces");

    GtkWidget *btn_add_cw = gtk_button_new_with_label("Add Custom Widget");
    gtk_widget_add_css_class(btn_add_cw, "btn-primary");
    g_signal_connect(btn_add_cw, "clicked", G_CALLBACK(on_add_custom_widget_clicked), NULL);
    ui_add_row(c_custom, "Add to Desktop", "Append this custom widget to your desktop", btn_add_cw, "list-add-symbolic", "badge-appearance");

    return page;
}


