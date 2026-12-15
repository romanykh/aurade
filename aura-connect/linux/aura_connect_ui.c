/*
 * Aura Connect — Native GTK4 Desktop UI
 * Compiled together with aura_connect_daemon.c into one native binary: aura_connect
 */

#include <arpa/inet.h>
#include <fcntl.h>
#include <gtk/gtk.h>
#include <json-c/json.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include "screen_shm.h"

#define API_PORT 54719

typedef struct {
    GtkWidget *win;
    GtkWidget *status_pill;
    GtkWidget *stack;

    /* Overview */
    GtkWidget *lbl_host_title;
    GtkWidget *lbl_host_sub;
    GtkWidget *lbl_bt_sub;
    GtkWidget *sw_enabled;
    GtkWidget *devices_box;
    char apk_url[256];

    /* AirDrop */
    GtkWidget *transfers_box;
    char download_dir[512];

    /* Camera */
    GtkWidget *cam_picture;
    GtkWidget *lbl_cam_status;
    long long last_cam_seq;
    struct timespec last_cam_mtim;

    /* Input */
    GtkWidget *sw_mouse;
    GtkWidget *sw_invert_scroll;
    GtkWidget *scale_speed;
    bool updating_controls;

    /* Commands */
    GtkWidget *commands_box;
    GtkWidget *cmd_logs_box;

    char state_path[256];
    char cam_path[256];
    char cam_rgb_path[256];
} ui_state_t;

static ui_state_t g_ui;

static bool is_daemon_listening(void) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return false;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(API_PORT);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    struct timeval tv = {0, 300000};
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    bool ok = (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0);
    close(fd);
    return ok;
}

static void ensure_daemon_running(void) {
    if (is_daemon_listening()) return;
    char exe[512] = {0};
    ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
    if (n <= 0) return;
    exe[n] = '\0';

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDIN_FILENO);
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execl(exe, exe, "--daemon", (char *)NULL);
        _exit(127);
    }
    usleep(350000);
}

static void *post_action_worker(void *arg) {
    char *json_body = (char *)arg;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(API_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            size_t blen = strlen(json_body);
            char hdr[256];
            int hlen = snprintf(hdr, sizeof(hdr),
                "POST /api/action HTTP/1.1\r\n"
                "Host: 127.0.0.1:%d\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: %zu\r\n"
                "Connection: close\r\n\r\n",
                API_PORT, blen);
            ssize_t w = send(fd, hdr, (size_t)hlen, MSG_NOSIGNAL);
            (void)w;
            w = send(fd, json_body, blen, MSG_NOSIGNAL);
            (void)w;
        }
        close(fd);
    }
    free(json_body);
    return NULL;
}

static void send_api_action_json(struct json_object *obj) {
    const char *s = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    char *copy = strdup(s);
    if (!copy) return;
    pthread_t th;
    pthread_create(&th, NULL, post_action_worker, copy);
    pthread_detach(th);
}

static void send_simple_action(const char *action, const char *extra_key, const char *extra_val) {
    struct json_object *o = json_object_new_object();
    json_object_object_add(o, "action", json_object_new_string(action));
    if (extra_key && extra_val) {
        json_object_object_add(o, extra_key, json_object_new_string(extra_val));
    }
    send_api_action_json(o);
    json_object_put(o);
}

static void send_config_update(void) {
    if (g_ui.updating_controls) return;
    struct json_object *o = json_object_new_object();
    json_object_object_add(o, "action", json_object_new_string("update_config"));
    json_object_object_add(o, "enabled",
        json_object_new_boolean(gtk_switch_get_active(GTK_SWITCH(g_ui.sw_enabled))));
    json_object_object_add(o, "mouse_enabled",
        json_object_new_boolean(gtk_switch_get_active(GTK_SWITCH(g_ui.sw_mouse))));
    json_object_object_add(o, "invert_scroll",
        json_object_new_boolean(gtk_switch_get_active(GTK_SWITCH(g_ui.sw_invert_scroll))));
    json_object_object_add(o, "pointer_speed",
        json_object_new_double(gtk_range_get_value(GTK_RANGE(g_ui.scale_speed))));
    send_api_action_json(o);
    json_object_put(o);
}

static void clear_box_children(GtkWidget *box) {
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(box)) != NULL) {
        gtk_box_remove(GTK_BOX(box), child);
    }
}

static GtkWidget *make_card(const char *title) {
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_add_css_class(card, "aura-card");
    if (title) {
        GtkWidget *lbl = gtk_label_new(title);
        gtk_widget_set_halign(lbl, GTK_ALIGN_START);
        gtk_widget_add_css_class(lbl, "aura-section-title");
        gtk_box_append(GTK_BOX(card), lbl);
    }
    return card;
}

static GtkWidget *make_row_box(const char *title, const char *sub, const char *badge_txt, bool badge_blue) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(row, "aura-row");

    GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(left, TRUE);

    GtkWidget *lt = gtk_label_new(title);
    gtk_widget_set_halign(lt, GTK_ALIGN_START);
    gtk_widget_add_css_class(lt, "aura-row-title");
    gtk_box_append(GTK_BOX(left), lt);

    if (sub && sub[0]) {
        GtkWidget *ls = gtk_label_new(sub);
        gtk_widget_set_halign(ls, GTK_ALIGN_START);
        gtk_widget_add_css_class(ls, "aura-row-sub");
        gtk_box_append(GTK_BOX(left), ls);
    }
    gtk_box_append(GTK_BOX(row), left);

    if (badge_txt && badge_txt[0]) {
        GtkWidget *b = gtk_label_new(badge_txt);
        gtk_widget_set_valign(b, GTK_ALIGN_CENTER);
        gtk_widget_add_css_class(b, badge_blue ? "aura-badge-blue" : "aura-badge");
        gtk_box_append(GTK_BOX(row), b);
    }
    return row;
}

typedef struct {
    GtkWidget *btn;
    char msg[256];
} adb_ui_res_t;

static gboolean on_adb_done_idle(gpointer data) {
    adb_ui_res_t *r = data;
    if (r->btn && GTK_IS_BUTTON(r->btn)) {
        gtk_button_set_label(GTK_BUTTON(r->btn), r->msg);
        gtk_widget_set_sensitive(r->btn, TRUE);
    }
    free(r);
    return G_SOURCE_REMOVE;
}

static void *adb_install_thread(void *arg) {
    GtkWidget *btn = arg;
    const char *home = getenv("HOME");
    char dl_apk[512] = "";
    if (home && home[0]) {
        snprintf(dl_apk, sizeof(dl_apk), "%s/Downloads/AuraConnect.apk", home);
    }
    const char *cands[] = {
        "/usr/local/share/aura-connect/AuraConnect.apk",
        "/usr/share/aura-connect/AuraConnect.apk",
        dl_apk,
        NULL
    };
    const char *apk = NULL;
    for (int i = 0; cands[i]; i++) {
        if (cands[i][0] && access(cands[i], R_OK) == 0) {
            apk = cands[i];
            break;
        }
    }

    adb_ui_res_t *res = calloc(1, sizeof(*res));
    res->btn = btn;
    if (!apk) {
        snprintf(res->msg, sizeof(res->msg), "APK Not Found");
        g_idle_add(on_adb_done_idle, res);
        return NULL;
    }

    if (system("command -v adb >/dev/null 2>&1") != 0) {
        snprintf(res->msg, sizeof(res->msg), "ADB Not Installed");
        g_idle_add(on_adb_done_idle, res);
        return NULL;
    }

    char cmd[1024];
    snprintf(cmd, sizeof(cmd), "adb install -r \"%s\" 2>&1", apk);
    FILE *fp = popen(cmd, "r");
    char out[512] = "";
    if (fp) {
        size_t n = fread(out, 1, sizeof(out) - 1, fp);
        out[n] = '\0';
        int rc = pclose(fp);
        if (rc == 0 && strstr(out, "Success")) {
            int r1 = system("adb shell pm grant com.aurade.auraconnect android.permission.READ_LOGS >/dev/null 2>&1");
            int r2 = system("adb shell appops set com.aurade.auraconnect SYSTEM_ALERT_WINDOW allow >/dev/null 2>&1");
            (void)system(
                "adb shell 'svc=com.aurade.auraconnect/com.aurade.auraconnect.AuraTouchService; "
                "cur=$(settings get secure enabled_accessibility_services); "
                "case \"$cur\" in *\"$svc\"*) ;; null|\"\") settings put secure enabled_accessibility_services \"$svc\" ;; "
                "*) settings put secure enabled_accessibility_services \"$cur:$svc\" ;; esac; "
                "settings put secure accessibility_enabled 1' >/dev/null 2>&1"
            );
            if (r1 == 0 && r2 == 0) {
                snprintf(res->msg, sizeof(res->msg), "Installed + Permissions ✓");
            } else {
                snprintf(res->msg, sizeof(res->msg), "Installed via ADB ✓");
            }
        } else if (strstr(out, "no devices") || strstr(out, "not found")) {
            snprintf(res->msg, sizeof(res->msg), "No ADB Device");
        } else {
            snprintf(res->msg, sizeof(res->msg), "ADB Install Failed");
        }
    } else {
        snprintf(res->msg, sizeof(res->msg), "ADB Not Installed");
    }
    g_idle_add(on_adb_done_idle, res);
    return NULL;
}

static void on_install_adb_clicked(GtkButton *btn, gpointer data) {
    (void)data;
    gtk_widget_set_sensitive(GTK_WIDGET(btn), FALSE);
    gtk_button_set_label(btn, "Installing via ADB…");
    pthread_t th;
    if (pthread_create(&th, NULL, adb_install_thread, btn) == 0) {
        pthread_detach(th);
    } else {
        gtk_widget_set_sensitive(GTK_WIDGET(btn), TRUE);
        gtk_button_set_label(btn, "Install via ADB");
    }
}

static void on_copy_apk_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    if (!g_ui.apk_url[0]) return;
    GdkClipboard *cb = gtk_widget_get_clipboard(g_ui.win);
    gdk_clipboard_set_text(cb, g_ui.apk_url);
}

static void on_ping_phone_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    send_simple_action("ping_phone", NULL, NULL);
}

static void on_open_downloads_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    if (!g_ui.download_dir[0]) return;
    pid_t pid = fork();
    if (pid == 0) {
        execlp("xdg-open", "xdg-open", g_ui.download_dir, (char *)NULL);
        _exit(127);
    }
}

static void on_send_file_dialog_done(GObject *src, GAsyncResult *res, gpointer data) {
    (void)data;
    GFile *file = gtk_file_dialog_open_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (file) {
        char *path = g_file_get_path(file);
        if (path) {
            send_simple_action("send_file", "path", path);
            g_free(path);
        }
        g_object_unref(file);
    }
    g_object_unref(src);
}

static void on_send_file_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Send File to Phone");
    gtk_file_dialog_open(dlg, GTK_WINDOW(g_ui.win), NULL, on_send_file_dialog_done, NULL);
}

static void on_cam_switch_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    send_simple_action("camera_control", "camera_action", "switch_lens");
}

static void on_cam_torch_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    send_simple_action("camera_control", "camera_action", "toggle_torch");
}

static void on_cam_rotate_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    send_simple_action("camera_control", "camera_action", "rotate");
}

static void on_switch_changed(GtkSwitch *sw, GParamSpec *pspec, gpointer data) {
    (void)sw; (void)pspec; (void)data;
    send_config_update();
}

static void on_speed_changed(GtkRange *range, gpointer data) {
    (void)range; (void)data;
    send_config_update();
}

static gboolean refresh_state_cb(gpointer data) {
    (void)data;
    struct json_object *st = json_object_from_file(g_ui.state_path);
    if (!st) return G_SOURCE_CONTINUE;

    struct json_object *v = NULL;
    const char *dname = "AuraDE PC";
    const char *pip = "127.0.0.1";
    if (json_object_object_get_ex(st, "device_name", &v) && json_object_get_string(v))
        dname = json_object_get_string(v);
    if (json_object_object_get_ex(st, "primary_ip", &v) && json_object_get_string(v))
        pip = json_object_get_string(v);
    if (json_object_object_get_ex(st, "apk_url", &v) && json_object_get_string(v))
        snprintf(g_ui.apk_url, sizeof(g_ui.apk_url), "%s", json_object_get_string(v));
    if (json_object_object_get_ex(st, "download_dir", &v) && json_object_get_string(v))
        snprintf(g_ui.download_dir, sizeof(g_ui.download_dir), "%s", json_object_get_string(v));

    char htitle[192], hsub[256];
    snprintf(htitle, sizeof(htitle), "This PC: %s", dname);
    snprintf(hsub, sizeof(hsub), "Wi-Fi IP: %s  •  UDP 54717 / TCP 54718 / HTTP 54719", pip);
    gtk_label_set_text(GTK_LABEL(g_ui.lbl_host_title), htitle);
    gtk_label_set_text(GTK_LABEL(g_ui.lbl_host_sub), hsub);

    struct json_object *bt = NULL;
    if (json_object_object_get_ex(st, "bluetooth", &bt)) {
        struct json_object *bv = NULL;
        bool ready = json_object_object_get_ex(bt, "ready", &bv) && json_object_get_boolean(bv);
        const char *addr = json_object_object_get_ex(bt, "adapter_address", &bv)
                           ? json_object_get_string(bv) : "";
        char bt_txt[256];
        if (ready) {
            snprintf(bt_txt, sizeof(bt_txt), "Bluetooth: Ready (%s)", addr ? addr : "BlueZ");
        } else {
            snprintf(bt_txt, sizeof(bt_txt), "Bluetooth: Unavailable");
        }
        gtk_label_set_text(GTK_LABEL(g_ui.lbl_bt_sub), bt_txt);
    }

    struct json_object *cfg = NULL;
    if (json_object_object_get_ex(st, "config", &cfg)) {
        g_ui.updating_controls = true;
        struct json_object *cv = NULL;
        if (json_object_object_get_ex(cfg, "enabled", &cv))
            gtk_switch_set_active(GTK_SWITCH(g_ui.sw_enabled), json_object_get_boolean(cv));
        if (json_object_object_get_ex(cfg, "mouse_enabled", &cv))
            gtk_switch_set_active(GTK_SWITCH(g_ui.sw_mouse), json_object_get_boolean(cv));
        if (json_object_object_get_ex(cfg, "invert_scroll", &cv))
            gtk_switch_set_active(GTK_SWITCH(g_ui.sw_invert_scroll), json_object_get_boolean(cv));
        if (json_object_object_get_ex(cfg, "pointer_speed", &cv))
            gtk_range_set_value(GTK_RANGE(g_ui.scale_speed), json_object_get_double(cv));
        g_ui.updating_controls = false;
    }

    /* Devices */
    clear_box_children(g_ui.devices_box);
    bool any_online = false;
    struct json_object *devs = NULL;
    if (json_object_object_get_ex(st, "devices", &devs) && json_object_is_type(devs, json_type_array)) {
        int n = (int)json_object_array_length(devs);
        if (n == 0) {
            gtk_box_append(GTK_BOX(g_ui.devices_box),
                make_row_box("No Devices Connected",
                             "Open Aura Connect on your Android phone and tap Link via Wi-Fi or Bluetooth",
                             NULL, false));
        }
        for (int i = 0; i < n; i++) {
            struct json_object *d = json_object_array_get_idx(devs, i);
            struct json_object *dv = NULL;
            const char *name = json_object_object_get_ex(d, "name", &dv) ? json_object_get_string(dv) : "Phone";
            const char *ip = json_object_object_get_ex(d, "ip", &dv) ? json_object_get_string(dv) : "";
            const char *tr = json_object_object_get_ex(d, "transport", &dv) ? json_object_get_string(dv) : "wifi";
            int bat = json_object_object_get_ex(d, "battery", &dv) ? json_object_get_int(dv) : -1;
            bool conn = json_object_object_get_ex(d, "connected", &dv) && json_object_get_boolean(dv);
            if (conn) any_online = true;

            char sub[192], badge[64];
            if (strcmp(tr, "usb") == 0) {
                snprintf(sub, sizeof(sub), "Transport: USB (ADB • Ultra-Low Latency)");
            } else if (strcmp(tr, "bluetooth") == 0) {
                snprintf(sub, sizeof(sub), "Transport: Bluetooth RFCOMM (%s)", ip);
            } else {
                snprintf(sub, sizeof(sub), "Transport: Wi-Fi (%s)", ip);
            }
            if (bat >= 0) snprintf(badge, sizeof(badge), "%s • %d%%", conn ? "Connected" : "Offline", bat);
            else snprintf(badge, sizeof(badge), "%s", conn ? "Connected" : "Offline");

            gtk_box_append(GTK_BOX(g_ui.devices_box), make_row_box(name, sub, badge, conn));
        }
    }

    gtk_label_set_text(GTK_LABEL(g_ui.status_pill), any_online ? "Connected" : "Waiting for Phone…");
    if (any_online) {
        gtk_widget_remove_css_class(g_ui.status_pill, "aura-status-wait");
        gtk_widget_add_css_class(g_ui.status_pill, "aura-status-ok");
    } else {
        gtk_widget_remove_css_class(g_ui.status_pill, "aura-status-ok");
        gtk_widget_add_css_class(g_ui.status_pill, "aura-status-wait");
    }

    /* Transfers */
    clear_box_children(g_ui.transfers_box);
    struct json_object *trs = NULL;
    if (json_object_object_get_ex(st, "transfers", &trs) && json_object_is_type(trs, json_type_array)) {
        int n = (int)json_object_array_length(trs);
        if (n == 0) {
            gtk_box_append(GTK_BOX(g_ui.transfers_box),
                make_row_box("No Recent Transfers", "Files shared via AirDrop appear in ~/Downloads/AuraConnect", NULL, false));
        }
        for (int i = n - 1; i >= 0; i--) {
            struct json_object *t = json_object_array_get_idx(trs, i);
            struct json_object *tv = NULL;
            const char *fn = json_object_object_get_ex(t, "filename", &tv) ? json_object_get_string(tv) : "file";
            const char *dn = json_object_object_get_ex(t, "device_name", &tv) ? json_object_get_string(tv) : "Phone";
            const char *ts = json_object_object_get_ex(t, "timestamp", &tv) ? json_object_get_string(tv) : "";
            const char *stat = json_object_object_get_ex(t, "status", &tv) ? json_object_get_string(tv) : "";
            const char *dir = json_object_object_get_ex(t, "direction", &tv) ? json_object_get_string(tv) : "incoming";
            long long sz = json_object_object_get_ex(t, "size", &tv) ? json_object_get_int64(tv) : 0;
            char sub[192];
            snprintf(sub, sizeof(sub), "%s %s • %lld KB • %s",
                     strcmp(dir, "outgoing") == 0 ? "To" : "From", dn, sz / 1024, ts);
            gtk_box_append(GTK_BOX(g_ui.transfers_box), make_row_box(fn, sub, stat, strcmp(stat, "completed") == 0));
        }
    }

    /* Camera */
    struct json_object *cam = NULL;
    if (json_object_object_get_ex(st, "camera", &cam)) {
        struct json_object *cv = NULL;
        bool active = json_object_object_get_ex(cam, "active", &cv) && json_object_get_boolean(cv);
        int w = json_object_object_get_ex(cam, "width", &cv) ? json_object_get_int(cv) : 0;
        int h = json_object_object_get_ex(cam, "height", &cv) ? json_object_get_int(cv) : 0;
        double fps = json_object_object_get_ex(cam, "fps", &cv) ? json_object_get_double(cv) : 0.0;
        long long seq = json_object_object_get_ex(cam, "frame_seq", &cv) ? json_object_get_int64(cv) : 0;

        char ctxt[128];
        if (active) {
            snprintf(ctxt, sizeof(ctxt), "Streaming %dx%d @ %.1f FPS", w, h, fps);
            g_ui.last_cam_seq = seq;
        } else {
            snprintf(ctxt, sizeof(ctxt), "Standby — start Continuity Camera on phone");
        }
        gtk_label_set_text(GTK_LABEL(g_ui.lbl_cam_status), ctxt);
    }

    /* Commands & Logs */
    clear_box_children(g_ui.commands_box);
    struct json_object *cmds = NULL;
    if (json_object_object_get_ex(st, "commands", &cmds) && json_object_is_type(cmds, json_type_array)) {
        int n = (int)json_object_array_length(cmds);
        for (int i = 0; i < n; i++) {
            struct json_object *c = json_object_array_get_idx(cmds, i);
            struct json_object *cv = NULL;
            const char *name = json_object_object_get_ex(c, "name", &cv) ? json_object_get_string(cv) : "Command";
            const char *sub = json_object_object_get_ex(c, "subtitle", &cv) ? json_object_get_string(cv) : "";
            gtk_box_append(GTK_BOX(g_ui.commands_box), make_row_box(name, sub, "Ready", false));
        }
    }

    clear_box_children(g_ui.cmd_logs_box);
    struct json_object *clogs = NULL;
    if (json_object_object_get_ex(st, "command_logs", &clogs) && json_object_is_type(clogs, json_type_array)) {
        int n = (int)json_object_array_length(clogs);
        for (int i = n - 1; i >= 0; i--) {
            struct json_object *c = json_object_array_get_idx(clogs, i);
            struct json_object *cv = NULL;
            const char *cmd = json_object_object_get_ex(c, "command", &cv) ? json_object_get_string(cv) : "";
            const char *ts = json_object_object_get_ex(c, "timestamp", &cv) ? json_object_get_string(cv) : "";
            int rc = json_object_object_get_ex(c, "exit_code", &cv) ? json_object_get_int(cv) : 0;
            char b[32];
            snprintf(b, sizeof(b), "exit %d", rc);
            gtk_box_append(GTK_BOX(g_ui.cmd_logs_box), make_row_box(cmd, ts, b, rc == 0));
        }
    }

    json_object_put(st);
    return G_SOURCE_CONTINUE;
}

static void apply_css(void) {
    static const char *CSS =
        "window { background-color: #111319; color: #f5f7fa; }"
        "headerbar { background-color: #161922; border-bottom: 1px solid rgba(255,255,255,0.08); min-height: 40px; padding: 0 12px; }"
        "headerbar > windowhandle > box { padding: 0; margin: 0; }"
        "headerbar windowcontrols { padding: 0; margin: 0; border-spacing: 8px; }"
        "headerbar windowcontrols button { padding: 0; margin: 0; }"
        ".aura-card { background-color: rgba(255,255,255,0.05); border: 1px solid rgba(255,255,255,0.09);"
        "  border-radius: 16px; padding: 16px; margin-bottom: 12px; }"
        ".aura-section-title { font-size: 14px; font-weight: 700; color: #ffffff; margin-bottom: 4px; }"
        ".aura-row { background-color: rgba(255,255,255,0.04); border: 1px solid rgba(255,255,255,0.06);"
        "  border-radius: 12px; padding: 10px 14px; }"
        ".aura-row-title { font-size: 13px; font-weight: 600; color: #f5f7fa; }"
        ".aura-row-sub { font-size: 11px; color: #9aa2b4; }"
        ".aura-badge { background-color: rgba(255,255,255,0.10); color: #cfd6e4; border-radius: 99px;"
        "  padding: 3px 10px; font-size: 11px; font-weight: 600; }"
        ".aura-badge-blue { background-color: rgba(10,132,255,0.22); color: #64b5ff; border-radius: 99px;"
        "  padding: 3px 10px; font-size: 11px; font-weight: 700; }"
        ".aura-status-ok { background-color: rgba(48,209,88,0.18); color: #5ce67e; border-radius: 99px;"
        "  padding: 4px 12px; font-size: 11px; font-weight: 700; }"
        ".aura-status-wait { background-color: rgba(255,159,10,0.18); color: #ffb340; border-radius: 99px;"
        "  padding: 4px 12px; font-size: 11px; font-weight: 700; }"
        ".aura-btn { background-color: #0a84ff; color: #ffffff; border-radius: 10px; padding: 8px 14px; font-weight: 600; }"
        ".aura-btn-sec { background-color: rgba(255,255,255,0.09); color: #f5f7fa; border-radius: 10px; padding: 8px 14px; font-weight: 600; }";

    GtkCssProvider *prov = gtk_css_provider_new();
    gtk_css_provider_load_from_string(prov, CSS);
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(prov),
        GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(prov);
}

static GtkWidget *wrap_scroll(GtkWidget *child) {
    GtkWidget *sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sc), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_widget_set_margin_start(child, 16);
    gtk_widget_set_margin_end(child, 16);
    gtk_widget_set_margin_top(child, 16);
    gtk_widget_set_margin_bottom(child, 16);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(sc), child);
    return sc;
}

static void load_rgb_file_into_picture(const char *path, GtkWidget *pic, struct timespec *last_mtim) {
    if (!path || !path[0] || !pic || !gtk_widget_get_mapped(pic)) return;
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size <= 12) return;
    if (st.st_mtim.tv_sec == last_mtim->tv_sec && st.st_mtim.tv_nsec == last_mtim->tv_nsec) return;

    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    unsigned char hdr[12];
    if (read(fd, hdr, 12) == 12 && memcmp(hdr, "AURC", 4) == 0) {
        uint32_t w = 0, h = 0;
        memcpy(&w, hdr + 4, 4);
        memcpy(&h, hdr + 8, 4);
        if (w > 0 && h > 0 && w <= 2560 && h <= 2560) {
            size_t need = (size_t)w * (size_t)h * 3;
            unsigned char *rgb = g_malloc(need);
            size_t got = 0;
            while (got < need) {
                ssize_t r = read(fd, rgb + got, need - got);
                if (r > 0) got += (size_t)r;
                else break;
            }
            if (got == need) {
                *last_mtim = st.st_mtim;
                GBytes *gb = g_bytes_new_take(rgb, need);
                GdkTexture *tex = gdk_memory_texture_new((int)w, (int)h,
                    GDK_MEMORY_R8G8B8, gb, (gsize)w * 3);
                g_bytes_unref(gb);
                if (tex) {
                    gtk_picture_set_paintable(GTK_PICTURE(pic), GDK_PAINTABLE(tex));
                    g_object_unref(tex);
                }
            } else {
                g_free(rgb);
            }
        }
    }
    close(fd);
}

static gboolean refresh_camera_cb(gpointer data) {
    (void)data;
    load_rgb_file_into_picture(g_ui.cam_rgb_path, g_ui.cam_picture, &g_ui.last_cam_mtim);

    if (g_ui.cam_picture && gtk_widget_get_mapped(g_ui.cam_picture) &&
        (!g_ui.cam_rgb_path[0] || access(g_ui.cam_rgb_path, R_OK) != 0)) {
        struct stat st;
        if (g_ui.cam_path[0] && stat(g_ui.cam_path, &st) == 0 && st.st_size > 0) {
            if (st.st_mtim.tv_sec != g_ui.last_cam_mtim.tv_sec ||
                st.st_mtim.tv_nsec != g_ui.last_cam_mtim.tv_nsec) {
                g_ui.last_cam_mtim = st.st_mtim;
                GdkTexture *tex = gdk_texture_new_from_filename(g_ui.cam_path, NULL);
                if (tex) {
                    gtk_picture_set_paintable(GTK_PICTURE(g_ui.cam_picture), GDK_PAINTABLE(tex));
                    g_object_unref(tex);
                }
            }
        }
    }
    return G_SOURCE_CONTINUE;
}

static void on_activate(GtkApplication *app, gpointer user_data) {
    (void)user_data;
    apply_css();

    snprintf(g_ui.state_path, sizeof(g_ui.state_path), "/tmp/aurade-connect-%d/state.json", (int)getuid());
    snprintf(g_ui.cam_path, sizeof(g_ui.cam_path), "/tmp/aurade-connect-%d/camera_latest.jpg", (int)getuid());
    snprintf(g_ui.cam_rgb_path, sizeof(g_ui.cam_rgb_path), "/tmp/aurade-connect-%d/camera_latest.rgb", (int)getuid());

    g_ui.win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(g_ui.win), "Aura Connect");
    gtk_window_set_default_size(GTK_WINDOW(g_ui.win), 780, 620);

    GtkWidget *hdr = gtk_header_bar_new();
    g_ui.stack = gtk_stack_new();
    gtk_stack_set_transition_type(GTK_STACK(g_ui.stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);

    GtkWidget *switcher = gtk_stack_switcher_new();
    gtk_widget_set_valign(switcher, GTK_ALIGN_CENTER);
    gtk_stack_switcher_set_stack(GTK_STACK_SWITCHER(switcher), GTK_STACK(g_ui.stack));
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(hdr), switcher);

    g_ui.status_pill = gtk_label_new("Waiting for Phone…");
    gtk_widget_set_valign(g_ui.status_pill, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(g_ui.status_pill, "aura-status-wait");
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hdr), g_ui.status_pill);
    gtk_window_set_titlebar(GTK_WINDOW(g_ui.win), hdr);

    /* 1. Overview Page */
    GtkWidget *ov_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *host_card = make_card("This Computer");
    g_ui.lbl_host_title = gtk_label_new("This PC");
    gtk_widget_set_halign(g_ui.lbl_host_title, GTK_ALIGN_START);
    gtk_widget_add_css_class(g_ui.lbl_host_title, "aura-row-title");
    g_ui.lbl_host_sub = gtk_label_new("Loading…");
    gtk_widget_set_halign(g_ui.lbl_host_sub, GTK_ALIGN_START);
    gtk_widget_add_css_class(g_ui.lbl_host_sub, "aura-row-sub");
    g_ui.lbl_bt_sub = gtk_label_new("Bluetooth: Checking…");
    gtk_widget_set_halign(g_ui.lbl_bt_sub, GTK_ALIGN_START);
    gtk_widget_add_css_class(g_ui.lbl_bt_sub, "aura-row-sub");
    gtk_box_append(GTK_BOX(host_card), g_ui.lbl_host_title);
    gtk_box_append(GTK_BOX(host_card), g_ui.lbl_host_sub);
    gtk_box_append(GTK_BOX(host_card), g_ui.lbl_bt_sub);

    GtkWidget *btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *btn_copy = gtk_button_new_with_label("Copy APK Link");
    gtk_widget_add_css_class(btn_copy, "aura-btn");
    g_signal_connect(btn_copy, "clicked", G_CALLBACK(on_copy_apk_clicked), NULL);
    GtkWidget *btn_adb = gtk_button_new_with_label("Install via ADB");
    gtk_widget_add_css_class(btn_adb, "aura-btn-sec");
    g_signal_connect(btn_adb, "clicked", G_CALLBACK(on_install_adb_clicked), NULL);
    GtkWidget *btn_ping = gtk_button_new_with_label("Ping Phone");
    gtk_widget_add_css_class(btn_ping, "aura-btn-sec");
    g_signal_connect(btn_ping, "clicked", G_CALLBACK(on_ping_phone_clicked), NULL);
    GtkWidget *en_lbl = gtk_label_new("Service Enabled");
    gtk_widget_set_hexpand(en_lbl, TRUE);
    gtk_widget_set_halign(en_lbl, GTK_ALIGN_END);
    g_ui.sw_enabled = gtk_switch_new();
    gtk_widget_set_valign(g_ui.sw_enabled, GTK_ALIGN_CENTER);
    g_signal_connect(g_ui.sw_enabled, "notify::active", G_CALLBACK(on_switch_changed), NULL);
    gtk_box_append(GTK_BOX(btn_row), btn_copy);
    gtk_box_append(GTK_BOX(btn_row), btn_adb);
    gtk_box_append(GTK_BOX(btn_row), btn_ping);
    gtk_box_append(GTK_BOX(btn_row), en_lbl);
    gtk_box_append(GTK_BOX(btn_row), g_ui.sw_enabled);
    gtk_box_append(GTK_BOX(host_card), btn_row);
    gtk_box_append(GTK_BOX(ov_box), host_card);

    GtkWidget *dev_card = make_card("Connected Devices");
    g_ui.devices_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_box_append(GTK_BOX(dev_card), g_ui.devices_box);
    gtk_box_append(GTK_BOX(ov_box), dev_card);
    gtk_stack_add_titled(GTK_STACK(g_ui.stack), wrap_scroll(ov_box), "overview", "Overview");

    /* 2. AirDrop Page */
    GtkWidget *ad_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *ad_card = make_card("AirDrop Transfers");
    GtkWidget *ad_btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *btn_send_file = gtk_button_new_with_label("Send File to Phone…");
    gtk_widget_add_css_class(btn_send_file, "aura-btn-pri");
    g_signal_connect(btn_send_file, "clicked", G_CALLBACK(on_send_file_clicked), NULL);
    GtkWidget *btn_open_dl = gtk_button_new_with_label("Open Downloads Folder");
    gtk_widget_add_css_class(btn_open_dl, "aura-btn-sec");
    g_signal_connect(btn_open_dl, "clicked", G_CALLBACK(on_open_downloads_clicked), NULL);
    gtk_box_append(GTK_BOX(ad_btn_row), btn_send_file);
    gtk_box_append(GTK_BOX(ad_btn_row), btn_open_dl);
    gtk_box_append(GTK_BOX(ad_card), ad_btn_row);
    g_ui.transfers_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_box_append(GTK_BOX(ad_card), g_ui.transfers_box);
    gtk_box_append(GTK_BOX(ad_box), ad_card);
    gtk_stack_add_titled(GTK_STACK(g_ui.stack), wrap_scroll(ad_box), "airdrop", "AirDrop");

    /* 3. Camera Page */
    GtkWidget *cam_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *cam_card = make_card("Continuity Camera");
    g_ui.lbl_cam_status = gtk_label_new("Standby");
    gtk_widget_set_halign(g_ui.lbl_cam_status, GTK_ALIGN_START);
    gtk_widget_add_css_class(g_ui.lbl_cam_status, "aura-row-sub");
    gtk_box_append(GTK_BOX(cam_card), g_ui.lbl_cam_status);

    g_ui.cam_picture = gtk_picture_new();
    gtk_widget_set_size_request(g_ui.cam_picture, -1, 320);
    gtk_picture_set_can_shrink(GTK_PICTURE(g_ui.cam_picture), TRUE);
    gtk_box_append(GTK_BOX(cam_card), g_ui.cam_picture);

    GtkWidget *cam_btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *btn_lens = gtk_button_new_with_label("Switch Lens");
    gtk_widget_add_css_class(btn_lens, "aura-btn-sec");
    g_signal_connect(btn_lens, "clicked", G_CALLBACK(on_cam_switch_clicked), NULL);
    GtkWidget *btn_torch = gtk_button_new_with_label("Toggle Flash");
    gtk_widget_add_css_class(btn_torch, "aura-btn-sec");
    g_signal_connect(btn_torch, "clicked", G_CALLBACK(on_cam_torch_clicked), NULL);
    GtkWidget *btn_rot = gtk_button_new_with_label("Rotate 90°");
    gtk_widget_add_css_class(btn_rot, "aura-btn-sec");
    g_signal_connect(btn_rot, "clicked", G_CALLBACK(on_cam_rotate_clicked), NULL);
    gtk_box_append(GTK_BOX(cam_btns), btn_lens);
    gtk_box_append(GTK_BOX(cam_btns), btn_torch);
    gtk_box_append(GTK_BOX(cam_btns), btn_rot);
    gtk_box_append(GTK_BOX(cam_card), cam_btns);
    gtk_box_append(GTK_BOX(cam_box), cam_card);
    gtk_stack_add_titled(GTK_STACK(g_ui.stack), wrap_scroll(cam_box), "camera", "Camera");

    /* 4. Input Page */
    GtkWidget *in_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *in_card = make_card("Remote Trackpad & Keyboard");

    GtkWidget *r1 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *l1 = gtk_label_new("Enable Virtual Mouse & Keyboard");
    gtk_widget_set_hexpand(l1, TRUE); gtk_widget_set_halign(l1, GTK_ALIGN_START);
    g_ui.sw_mouse = gtk_switch_new();
    g_signal_connect(g_ui.sw_mouse, "notify::active", G_CALLBACK(on_switch_changed), NULL);
    gtk_box_append(GTK_BOX(r1), l1); gtk_box_append(GTK_BOX(r1), g_ui.sw_mouse);
    gtk_box_append(GTK_BOX(in_card), r1);

    GtkWidget *r2 = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *l2 = gtk_label_new("Natural (Inverted) Scroll");
    gtk_widget_set_hexpand(l2, TRUE); gtk_widget_set_halign(l2, GTK_ALIGN_START);
    g_ui.sw_invert_scroll = gtk_switch_new();
    g_signal_connect(g_ui.sw_invert_scroll, "notify::active", G_CALLBACK(on_switch_changed), NULL);
    gtk_box_append(GTK_BOX(r2), l2); gtk_box_append(GTK_BOX(r2), g_ui.sw_invert_scroll);
    gtk_box_append(GTK_BOX(in_card), r2);

    GtkWidget *l3 = gtk_label_new("Pointer Speed");
    gtk_widget_set_halign(l3, GTK_ALIGN_START);
    g_ui.scale_speed = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.5, 3.0, 0.05);
    g_signal_connect(g_ui.scale_speed, "value-changed", G_CALLBACK(on_speed_changed), NULL);
    gtk_box_append(GTK_BOX(in_card), l3);
    gtk_box_append(GTK_BOX(in_card), g_ui.scale_speed);
    gtk_box_append(GTK_BOX(in_box), in_card);
    gtk_stack_add_titled(GTK_STACK(g_ui.stack), wrap_scroll(in_box), "input", "Trackpad");

    /* 5. Commands Page */
    GtkWidget *cmd_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    GtkWidget *c_card = make_card("Remote Commands");
    g_ui.commands_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_box_append(GTK_BOX(c_card), g_ui.commands_box);
    gtk_box_append(GTK_BOX(cmd_box), c_card);

    GtkWidget *cl_card = make_card("Recent Executions");
    g_ui.cmd_logs_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_box_append(GTK_BOX(cl_card), g_ui.cmd_logs_box);
    gtk_box_append(GTK_BOX(cmd_box), cl_card);
    gtk_stack_add_titled(GTK_STACK(g_ui.stack), wrap_scroll(cmd_box), "commands", "Commands");

    gtk_window_set_child(GTK_WINDOW(g_ui.win), g_ui.stack);
    gtk_window_set_default_icon_name("aura-connect");

    refresh_state_cb(NULL);
    g_timeout_add(300, refresh_state_cb, NULL);
    g_timeout_add(33, refresh_camera_cb, NULL);
    gtk_window_present(GTK_WINDOW(g_ui.win));
}

int aura_ui_main(int argc, char **argv) {
    ensure_daemon_running();
    GtkApplication *app = gtk_application_new("com.aurade.AuraConnect", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    int rc = g_application_run(G_APPLICATION(app), argc, argv);
    g_object_unref(app);
    return rc;
}

/* ------------------------------------------------------------------------- */
/* Standalone Interactive Phone Screen Mirror Window (--screen-mirror)       */
/* ------------------------------------------------------------------------- */

typedef struct {
    GtkWidget *win;
    GtkWidget *pic;
    GtkWidget *lbl_meta;
    char state_path[256];
    char scr_shm_path[256];
    aura_screen_shm_t *shm;
    uint32_t last_seq;
    int frame_w;
    int frame_h;
    bool sized_once;
    double drag_start_x;
    double drag_start_y;
    gint64 drag_start_us;
} mirror_ui_t;

static mirror_ui_t g_mirror;

static bool mirror_widget_to_norm(double wx, double wy, double *out_nx, double *out_ny) {
    if (!g_mirror.pic || g_mirror.frame_w <= 0 || g_mirror.frame_h <= 0) return false;
    double pw = (double)gtk_widget_get_width(g_mirror.pic);
    double ph = (double)gtk_widget_get_height(g_mirror.pic);
    if (pw <= 1.0 || ph <= 1.0) return false;

    double f_aspect = (double)g_mirror.frame_w / (double)g_mirror.frame_h;
    double w_aspect = pw / ph;
    double rx, ry, rw, rh;
    if (w_aspect > f_aspect) {
        rh = ph;
        rw = ph * f_aspect;
        rx = (pw - rw) * 0.5;
        ry = 0.0;
    } else {
        rw = pw;
        rh = pw / f_aspect;
        rx = 0.0;
        ry = (ph - rh) * 0.5;
    }
    if (wx < rx || wx > rx + rw || wy < ry || wy > ry + rh) return false;
    *out_nx = (wx - rx) / rw;
    *out_ny = (wy - ry) / rh;
    return true;
}

static void mirror_send_touch(const char *kind, double x1, double y1, double x2, double y2, long ms) {
    struct json_object *o = json_object_new_object();
    json_object_object_add(o, "action", json_object_new_string("phone_touch"));
    json_object_object_add(o, "kind", json_object_new_string(kind));
    json_object_object_add(o, "x", json_object_new_double(x1));
    json_object_object_add(o, "y", json_object_new_double(y1));
    json_object_object_add(o, "x2", json_object_new_double(x2));
    json_object_object_add(o, "y2", json_object_new_double(y2));
    json_object_object_add(o, "ms", json_object_new_int64(ms));
    send_api_action_json(o);
    json_object_put(o);
}

static void mirror_send_nav(const char *nav) {
    send_simple_action("phone_nav", "nav", nav);
}

static void on_mirror_drag_begin(GtkGestureDrag *g, double sx, double sy, gpointer data) {
    (void)g; (void)data;
    g_mirror.drag_start_x = sx;
    g_mirror.drag_start_y = sy;
    g_mirror.drag_start_us = g_get_monotonic_time();
}

static void on_mirror_drag_end(GtkGestureDrag *g, double off_x, double off_y, gpointer data) {
    (void)g; (void)data;
    double nx1, ny1, nx2, ny2;
    if (!mirror_widget_to_norm(g_mirror.drag_start_x, g_mirror.drag_start_y, &nx1, &ny1)) return;
    double ex = g_mirror.drag_start_x + off_x;
    double ey = g_mirror.drag_start_y + off_y;
    if (!mirror_widget_to_norm(ex, ey, &nx2, &ny2)) {
        nx2 = nx1;
        ny2 = ny1;
    }
    double dist = hypot(off_x, off_y);
    if (dist < 10.0) {
        mirror_send_touch("tap", nx1, ny1, nx1, ny1, 35);
    } else {
        long ms = (long)((g_get_monotonic_time() - g_mirror.drag_start_us) / 1000);
        if (ms < 50) ms = 50;
        if (ms > 900) ms = 900;
        mirror_send_touch("swipe", nx1, ny1, nx2, ny2, ms);
    }
}

static void on_mirror_right_click(GtkGestureClick *g, int n_press, double x, double y, gpointer data) {
    (void)g; (void)n_press; (void)x; (void)y; (void)data;
    mirror_send_nav("back");
}

static gboolean on_mirror_scroll(GtkEventControllerScroll *ctrl, double dx, double dy, gpointer data) {
    (void)ctrl; (void)dx; (void)data;
    if (fabs(dy) < 0.05) return TRUE;
    static gint64 last_scroll_us = 0;
    gint64 now = g_get_monotonic_time();
    if (now - last_scroll_us < 120000) return TRUE;
    last_scroll_us = now;
    if (dy > 0) {
        mirror_send_touch("swipe", 0.5, 0.65, 0.5, 0.35, 110);
    } else {
        mirror_send_touch("swipe", 0.5, 0.35, 0.5, 0.65, 110);
    }
    return TRUE;
}

static gboolean on_mirror_close_req(GtkWindow *win, gpointer data) {
    (void)win; (void)data;
    mirror_send_nav("stop_screen");
    return FALSE;
}

static gboolean mirror_frame_cb(gpointer data) {
    (void)data;
    if (!g_mirror.pic || !g_mirror.scr_shm_path[0]) return G_SOURCE_CONTINUE;
    if (!g_mirror.shm) {
        int fd = open(g_mirror.scr_shm_path, O_RDONLY | O_CLOEXEC);
        if (fd < 0) return G_SOURCE_CONTINUE;
        struct stat st;
        if (fstat(fd, &st) != 0 || (size_t)st.st_size < sizeof(aura_screen_shm_t)) {
            close(fd);
            return G_SOURCE_CONTINUE;
        }
        void *p = mmap(NULL, sizeof(aura_screen_shm_t), PROT_READ, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) return G_SOURCE_CONTINUE;
        g_mirror.shm = (aura_screen_shm_t *)p;
    }
    aura_screen_shm_t *shm = g_mirror.shm;
    if (shm->magic != AURA_SCREEN_SHM_MAGIC) return G_SOURCE_CONTINUE;
    uint32_t seq = __atomic_load_n(&shm->seq, __ATOMIC_ACQUIRE);
    if (seq == 0 || seq == g_mirror.last_seq) return G_SOURCE_CONTINUE;

    uint32_t slot = __atomic_load_n(&shm->active_slot, __ATOMIC_ACQUIRE) & 1u;
    uint32_t w = __atomic_load_n(&shm->width, __ATOMIC_RELAXED);
    uint32_t h = __atomic_load_n(&shm->height, __ATOMIC_RELAXED);
    if (w == 0 || h == 0 || w > 1600 || h > 1600) return G_SOURCE_CONTINUE;
    size_t need = (size_t)w * (size_t)h * 4;
    if (need > AURA_SCREEN_MAX_BYTES) return G_SOURCE_CONTINUE;

    unsigned char *rgba = g_malloc(need);
    memcpy(rgba, shm->slots[slot], need);
    g_mirror.last_seq = seq;

    bool dim_changed = (g_mirror.frame_w != (int)w || g_mirror.frame_h != (int)h);
    g_mirror.frame_w = (int)w;
    g_mirror.frame_h = (int)h;
    if ((!g_mirror.sized_once || dim_changed) && g_mirror.win) {
        g_mirror.sized_once = true;
        int target_w, target_h;
        if (w > h) {
            target_w = 640;
            target_h = (int)lround((double)target_w * ((double)h / (double)w));
        } else {
            target_h = 600;
            target_w = (int)lround((double)target_h * ((double)w / (double)h));
        }
        if (target_w < 220) target_w = 220;
        if (target_h < 220) target_h = 220;
        gtk_window_set_default_size(GTK_WINDOW(g_mirror.win), target_w, target_h + 28);
    }

    GBytes *gb = g_bytes_new_take(rgba, need);
    GdkTexture *tex = gdk_memory_texture_new((int)w, (int)h,
        GDK_MEMORY_R8G8B8A8, gb, (gsize)w * 4);
    g_bytes_unref(gb);
    if (tex) {
        gtk_picture_set_paintable(GTK_PICTURE(g_mirror.pic), GDK_PAINTABLE(tex));
        g_object_unref(tex);
    }
    return G_SOURCE_CONTINUE;
}

static gboolean mirror_state_cb(gpointer data) {
    (void)data;
    struct json_object *st = json_object_from_file(g_mirror.state_path);
    if (!st) return G_SOURCE_CONTINUE;
    struct json_object *scr = NULL;
    if (json_object_object_get_ex(st, "screen", &scr)) {
        struct json_object *sv = NULL;
        bool active = json_object_object_get_ex(scr, "active", &sv) && json_object_get_boolean(sv);
        int w = json_object_object_get_ex(scr, "width", &sv) ? json_object_get_int(sv) : 0;
        int h = json_object_object_get_ex(scr, "height", &sv) ? json_object_get_int(sv) : 0;
        double fps = json_object_object_get_ex(scr, "fps", &sv) ? json_object_get_double(sv) : 0.0;
        if (!active && g_mirror.sized_once && g_mirror.win) {
            json_object_put(st);
            gtk_window_close(GTK_WINDOW(g_mirror.win));
            return G_SOURCE_REMOVE;
        }
        if (g_mirror.lbl_meta && w > 0 && h > 0) {
            char m[64];
            snprintf(m, sizeof(m), "%dx%d • %.0f FPS", w, h, fps);
            gtk_label_set_text(GTK_LABEL(g_mirror.lbl_meta), m);
        }
    }
    json_object_put(st);
    return G_SOURCE_CONTINUE;
}

static void on_mirror_activate(GtkApplication *app, gpointer user_data) {
    (void)user_data;
    if (g_mirror.win) {
        gtk_window_present(GTK_WINDOW(g_mirror.win));
        return;
    }
    memset(&g_mirror, 0, sizeof(g_mirror));
    snprintf(g_mirror.state_path, sizeof(g_mirror.state_path), "/tmp/aurade-connect-%d/state.json", (int)getuid());
    snprintf(g_mirror.scr_shm_path, sizeof(g_mirror.scr_shm_path), "/tmp/aurade-connect-%d/screen_shm.bin", (int)getuid());

    GtkCssProvider *prov = gtk_css_provider_new();
    gtk_css_provider_load_from_string(prov,
        "window.mirror-win { background: #000000; color: #f5f5f7; }"
        "headerbar.mirror-hdr { background: #0c0d11; border: none; box-shadow: none; min-height: 32px; padding: 0 8px; }"
        "headerbar.mirror-hdr > windowhandle > box { padding: 0; margin: 0; }"
        "headerbar.mirror-hdr windowcontrols { padding: 0; margin: 0; border-spacing: 6px; }"
        "headerbar.mirror-hdr windowcontrols button { padding: 0; margin: 0; }"
        ".mirror-meta { font-size: 11px; color: rgba(255,255,255,0.55); }"
    );
    gtk_style_context_add_provider_for_display(gdk_display_get_default(),
        GTK_STYLE_PROVIDER(prov), GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    g_object_unref(prov);

    g_mirror.win = gtk_application_window_new(app);
    gtk_widget_add_css_class(g_mirror.win, "mirror-win");
    gtk_window_set_title(GTK_WINDOW(g_mirror.win), "Phone Mirror");
    gtk_window_set_default_icon_name("aura-connect");
    gtk_window_set_resizable(GTK_WINDOW(g_mirror.win), TRUE);
    gtk_window_set_default_size(GTK_WINDOW(g_mirror.win), 284, 628);
    g_signal_connect(g_mirror.win, "close-request", G_CALLBACK(on_mirror_close_req), NULL);

    GtkWidget *hdr = gtk_header_bar_new();
    gtk_widget_add_css_class(hdr, "mirror-hdr");
    gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(hdr), TRUE);
    g_mirror.lbl_meta = gtk_label_new("Phone Mirror");
    gtk_widget_add_css_class(g_mirror.lbl_meta, "mirror-meta");
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(hdr), g_mirror.lbl_meta);
    gtk_window_set_titlebar(GTK_WINDOW(g_mirror.win), hdr);

    g_mirror.pic = gtk_picture_new();
    gtk_widget_set_size_request(g_mirror.pic, 180, 260);
    gtk_widget_set_hexpand(g_mirror.pic, TRUE);
    gtk_widget_set_vexpand(g_mirror.pic, TRUE);
    gtk_picture_set_can_shrink(GTK_PICTURE(g_mirror.pic), TRUE);
    gtk_picture_set_content_fit(GTK_PICTURE(g_mirror.pic), GTK_CONTENT_FIT_CONTAIN);
    gtk_widget_set_cursor_from_name(g_mirror.pic, "pointer");

    GtkGesture *drag = gtk_gesture_drag_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), 1);
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_mirror_drag_begin), NULL);
    g_signal_connect(drag, "drag-end", G_CALLBACK(on_mirror_drag_end), NULL);
    gtk_widget_add_controller(g_mirror.pic, GTK_EVENT_CONTROLLER(drag));

    GtkGesture *rclick = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(rclick), 3);
    g_signal_connect(rclick, "pressed", G_CALLBACK(on_mirror_right_click), NULL);
    gtk_widget_add_controller(g_mirror.pic, GTK_EVENT_CONTROLLER(rclick));

    GtkEventController *scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(scroll, "scroll", G_CALLBACK(on_mirror_scroll), NULL);
    gtk_widget_add_controller(g_mirror.pic, scroll);

    gtk_window_set_child(GTK_WINDOW(g_mirror.win), g_mirror.pic);

    mirror_frame_cb(NULL);
    g_timeout_add(8, mirror_frame_cb, NULL);
    g_timeout_add(450, mirror_state_cb, NULL);
    gtk_window_present(GTK_WINDOW(g_mirror.win));
}

int aura_screen_mirror_main(int argc, char **argv) {
    (void)argc; (void)argv;
    GtkApplication *app = gtk_application_new("com.aurade.AuraScreenMirror", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app, "activate", G_CALLBACK(on_mirror_activate), NULL);
    int rc = g_application_run(G_APPLICATION(app), 0, NULL);
    g_object_unref(app);
    return rc;
}
