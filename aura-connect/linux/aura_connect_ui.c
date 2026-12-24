/*
 * Aura Connect — Native GTK4 Desktop UI (macOS Settings Liquid Glass Design)
 * Compiled together with aura_connect_daemon.c into one native binary: aura_connect
 */

#include <arpa/inet.h>
#include <fcntl.h>
#include <gtk/gtk.h>
#include <json-c/json.h>
#include <math.h>
#include <netinet/in.h>
#include <pthread.h>
#include <pwd.h>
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
    GtkWidget *frame_bg;
    GtkWidget *sidebar_widget;
    GtkWidget *sidebar_list;
    GtkWidget *status_pill;
    GtkWidget *stack;
    GtkCssProvider *css_provider;

    /* Theme sync with ~/.config/aurade/aurade.conf */
    bool dark_mode;
    char accent_color[32];
    char conf_path[512];
    struct timespec last_conf_mtim;

    /* Sidebar profile card */
    GtkWidget *lbl_prof_name;
    GtkWidget *lbl_prof_sub;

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
    GtkWidget *sw_crossmouse;
    GtkWidget *dd_portal_edge;
    GtkWidget *scale_portal_resistance;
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
    if (g_ui.sw_crossmouse) {
        json_object_object_add(o, "crossmouse_enabled",
            json_object_new_boolean(gtk_switch_get_active(GTK_SWITCH(g_ui.sw_crossmouse))));
    }
    if (g_ui.dd_portal_edge) {
        guint sel = gtk_drop_down_get_selected(GTK_DROP_DOWN(g_ui.dd_portal_edge));
        json_object_object_add(o, "portal_edge",
            json_object_new_string(sel == 1 ? "left" : "right"));
    }
    if (g_ui.scale_portal_resistance) {
        json_object_object_add(o, "portal_resistance",
            json_object_new_int((int)gtk_range_get_value(GTK_RANGE(g_ui.scale_portal_resistance))));
    }
    json_object_object_add(o, "invert_scroll",
        json_object_new_boolean(gtk_switch_get_active(GTK_SWITCH(g_ui.sw_invert_scroll))));
    json_object_object_add(o, "pointer_speed",
        json_object_new_double(gtk_range_get_value(GTK_RANGE(g_ui.scale_speed))));
    send_api_action_json(o);
    json_object_put(o);
}

/* ------------------------------------------------------------------------- */
/* Theme & Monet Accent Sync + Settings-Style Liquid Glass Frame             */
/* ------------------------------------------------------------------------- */

static const char *connect_get_css(bool dark) {
    if (dark) {
        return
            "* {\n"
            "    font-family: 'Open Sans', sans-serif;\n"
            "}\n"
            "window, window.csd, window.background {\n"
            "    background-color: #2a2a2e;\n"
            "    color: #f5f5f7;\n"
            "}\n"
            "label {\n"
            "    color: #f5f5f7;\n"
            "}\n"
            "window.connect-main-window, window.connect-main-window.csd, window.connect-main-window.background {\n"
            "    background-color: transparent;\n"
            "}\n"
            "headerbar, headerbar.titlebar {\n"
            "    background: linear-gradient(180deg, #323236 0%, #2a2a2e 100%);\n"
            "    color: #f5f5f7;\n"
            "    border: none;\n"
            "    border-bottom: none;\n"
            "    border-top-left-radius: 14px;\n"
            "    border-top-right-radius: 14px;\n"
            "    min-height: 40px;\n"
            "    padding: 0 12px;\n"
            "    margin: 0;\n"
            "    box-shadow: none;\n"
            "}\n"
            "headerbar > windowhandle > box { padding: 0; margin: 0; }\n"
            "headerbar windowcontrols { padding: 0; margin: 0; border-spacing: 8px; }\n"
            "headerbar windowcontrols button { padding: 0; margin: 13px 0; min-width: 14px; min-height: 14px; border-radius: 999px; border: none; box-shadow: none; background-image: none; color: transparent; }\n"
            "headerbar windowcontrols button > image { opacity: 0; -gtk-icon-size: 8px; color: rgba(0, 0, 0, 0.65); }\n"
            "headerbar windowcontrols:hover button > image { opacity: 1; }\n"
            "headerbar windowcontrols button.close { background-color: #ff5f57; }\n"
            "headerbar windowcontrols button.minimize { background-color: #febc2e; }\n"
            "headerbar windowcontrols button.maximize { background-color: #28c840; }\n"
            "headerbar windowcontrols button:hover { filter: brightness(1.12); }\n"
            "headerbar .header-title {\n"
            "    font-size: 14px;\n"
            "    font-weight: 700;\n"
            "    color: #f5f5f7;\n"
            "}\n"
            ".main-hbox { background-color: transparent; }\n"
            ".sidebar {\n"
            "    background: linear-gradient(180deg, rgba(35, 38, 53, 0.72) 0%, rgba(27, 29, 40, 0.86) 100%);\n"
            "    border: 1px solid rgba(255, 255, 255, 0.18);\n"
            "    border-top: 1px solid rgba(255, 255, 255, 0.36);\n"
            "    border-radius: 16px;\n"
            "    box-shadow: 0 8px 28px rgba(0, 0, 0, 0.26), inset 0 1px 0 rgba(255, 255, 255, 0.28), inset 0 0 18px rgba(255, 255, 255, 0.04);\n"
            "    margin: 0px 6px 12px 12px;\n"
            "    padding: 10px;\n"
            "}\n"
            ".profile-card {\n"
            "    background: linear-gradient(135deg, rgba(255, 255, 255, 0.14) 0%, rgba(255, 255, 255, 0.03) 100%), rgba(255, 255, 255, 0.04);\n"
            "    border: 1px solid rgba(255, 255, 255, 0.18);\n"
            "    border-top: 1px solid rgba(255, 255, 255, 0.32);\n"
            "    border-radius: 12px;\n"
            "    box-shadow: inset 0 1px 0 rgba(255, 255, 255, 0.22), 0 2px 8px rgba(0, 0, 0, 0.18);\n"
            "    padding: 10px;\n"
            "    margin: 0 0 10px 0;\n"
            "}\n"
            ".content-stack {\n"
            "    background: linear-gradient(180deg, rgba(35, 38, 53, 0.72) 0%, rgba(27, 29, 40, 0.86) 100%);\n"
            "    border: 1px solid rgba(255, 255, 255, 0.18);\n"
            "    border-top: 1px solid rgba(255, 255, 255, 0.34);\n"
            "    border-radius: 16px;\n"
            "    margin: 0px 12px 12px 6px;\n"
            "    box-shadow: 0 8px 28px rgba(0, 0, 0, 0.24), inset 0 1px 0 rgba(255, 255, 255, 0.26), inset 0 0 18px rgba(255, 255, 255, 0.04);\n"
            "}\n"
            "scrolledwindow, viewport { background: transparent; }\n"
            ".profile-avatar {\n"
            "    min-width: 38px;\n"
            "    min-height: 38px;\n"
            "    border-radius: 19px;\n"
            "    background: linear-gradient(145deg, #0A84FF, #5E5CE6);\n"
            "}\n"
            ".profile-avatar image { color: #ffffff; -gtk-icon-size: 20px; margin: 9px; }\n"
            ".profile-name { font-size: 14px; font-weight: 700; line-height: 1.25; color: #f5f5f7; }\n"
            ".profile-sub { font-size: 12px; line-height: 1.25; color: rgba(235, 235, 245, 0.60); }\n"
            ".sidebar list { background: transparent; }\n"
            ".sidebar row {\n"
            "    border-radius: 8px;\n"
            "    padding: 5px 8px;\n"
            "    margin: 1px 0;\n"
            "    color: #f5f5f7;\n"
            "    font-size: 13px;\n"
            "    font-weight: 500;\n"
            "}\n"
            ".sidebar row:hover { background-color: rgba(255, 255, 255, 0.06); }\n"
            ".sidebar row:selected { background-color: #007AFF; color: #ffffff; font-weight: 600; }\n"
            ".sidebar row:selected label { color: #ffffff; }\n"
            ".sidebar-badge {\n"
            "    min-width: 26px;\n"
            "    min-height: 26px;\n"
            "    border-radius: 7px;\n"
            "    margin-right: 8px;\n"
            "    box-shadow: 0 1px 2px rgba(0, 0, 0, 0.22), inset 0 1px 0 rgba(255, 255, 255, 0.25);\n"
            "}\n"
            ".sidebar-badge image { color: #ffffff; -gtk-icon-size: 15px; margin: 5px; }\n"
            ".row-badge {\n"
            "    min-width: 28px;\n"
            "    min-height: 28px;\n"
            "    border-radius: 7px;\n"
            "    box-shadow: 0 1px 2px rgba(0, 0, 0, 0.20), inset 0 1px 0 rgba(255, 255, 255, 0.22);\n"
            "}\n"
            ".row-badge image { color: #ffffff; -gtk-icon-size: 15px; margin: 6px; }\n"
            ".badge-overview  { background: linear-gradient(180deg, #3498ff 0%, #007AFF 100%); }\n"
            ".badge-bluetooth { background: linear-gradient(180deg, #2E9AFE 0%, #0A66C2 100%); }\n"
            ".badge-airdrop   { background: linear-gradient(180deg, #30B0C7 0%, #0E7C94 100%); }\n"
            ".badge-camera    { background: linear-gradient(180deg, #FF6259 0%, #FF3B30 100%); }\n"
            ".badge-trackpad  { background: linear-gradient(180deg, #FF5E7E 0%, #FF2D55 100%); }\n"
            ".badge-commands  { background: linear-gradient(180deg, #7D7AFF 0%, #5856D6 100%); }\n"
            ".badge-green     { background: linear-gradient(180deg, #4CD964 0%, #28CD41 100%); }\n"
            ".badge-orange    { background: linear-gradient(180deg, #FFB340 0%, #FF9500 100%); }\n"
            ".badge-purple    { background: linear-gradient(180deg, #BF5AF2 0%, #8944AB 100%); }\n"
            ".badge-gray      { background: linear-gradient(180deg, #8E8E93 0%, #48484A 100%); }\n"
            ".headline { font-size: 21px; font-weight: 700; line-height: 1.25; letter-spacing: -0.3px; color: #f5f5f7; }\n"
            ".lead { font-size: 13px; line-height: 1.3; color: rgba(235, 235, 245, 0.60); margin-top: 3px; margin-bottom: 14px; }\n"
            ".section { font-size: 11px; font-weight: 700; line-height: 1.25; letter-spacing: 0.4px; color: rgba(235, 235, 245, 0.60); margin: 16px 0 6px 0; }\n"
            ".card {\n"
            "    background: linear-gradient(135deg, rgba(255, 255, 255, 0.11) 0%, rgba(255, 255, 255, 0.03) 50%, rgba(255, 255, 255, 0.05) 100%), rgba(255, 255, 255, 0.02);\n"
            "    border: 1px solid rgba(255, 255, 255, 0.14);\n"
            "    border-top: 1px solid rgba(255, 255, 255, 0.28);\n"
            "    box-shadow: 0 4px 16px rgba(0, 0, 0, 0.22), inset 0 1px 0 rgba(255, 255, 255, 0.18), inset 0 0 12px rgba(255, 255, 255, 0.03);\n"
            "    border-radius: 12px;\n"
            "    padding: 0;\n"
            "    margin-bottom: 10px;\n"
            "}\n"
            ".row { padding: 12px 16px; }\n"
            ".mac-sep { background-color: rgba(255, 255, 255, 0.07); min-height: 1px; margin-left: 16px; margin-right: 16px; }\n"
            ".title { font-weight: 600; font-size: 14px; line-height: 1.25; color: #f5f5f7; }\n"
            ".subtitle { font-size: 12px; line-height: 1.25; color: rgba(235, 235, 245, 0.65); }\n"
            ".connected-pill {\n"
            "    background-color: rgba(48, 209, 88, 0.16);\n"
            "    color: #30D158;\n"
            "    border: 1px solid rgba(48, 209, 88, 0.32);\n"
            "    border-radius: 999px;\n"
            "    padding: 4px 11px;\n"
            "    min-height: 0;\n"
            "    font-size: 12px;\n"
            "    font-weight: 700;\n"
            "}\n"
            ".wait-pill {\n"
            "    background-color: rgba(255, 159, 10, 0.16);\n"
            "    color: #FFB340;\n"
            "    border: 1px solid rgba(255, 159, 10, 0.32);\n"
            "    border-radius: 999px;\n"
            "    padding: 4px 11px;\n"
            "    min-height: 0;\n"
            "    font-size: 12px;\n"
            "    font-weight: 700;\n"
            "}\n"
            ".disconnected-pill {\n"
            "    background-color: rgba(255, 255, 255, 0.10);\n"
            "    color: rgba(235, 235, 245, 0.72);\n"
            "    border: 1px solid rgba(255, 255, 255, 0.12);\n"
            "    border-radius: 999px;\n"
            "    padding: 4px 11px;\n"
            "    min-height: 0;\n"
            "    font-size: 12px;\n"
            "    font-weight: 600;\n"
            "}\n"
            ".err-pill {\n"
            "    background-color: rgba(255, 69, 58, 0.16);\n"
            "    color: #FF6961;\n"
            "    border: 1px solid rgba(255, 69, 58, 0.32);\n"
            "    border-radius: 999px;\n"
            "    padding: 4px 11px;\n"
            "    min-height: 0;\n"
            "    font-size: 12px;\n"
            "    font-weight: 700;\n"
            "}\n"
            ".btn-primary {\n"
            "    background: linear-gradient(180deg, #1A89FF 0%, #007AFF 100%);\n"
            "    color: #ffffff;\n"
            "    font-weight: 600;\n"
            "    font-size: 13px;\n"
            "    border-radius: 8px;\n"
            "    padding: 5px 14px;\n"
            "    border: none;\n"
            "    box-shadow: 0 1px 2px rgba(0, 0, 0, 0.20);\n"
            "}\n"
            ".btn-subtle {\n"
            "    background-color: rgba(255, 255, 255, 0.09);\n"
            "    color: #f5f5f7;\n"
            "    border: 1px solid rgba(255, 255, 255, 0.14);\n"
            "    border-radius: 8px;\n"
            "    padding: 5px 12px;\n"
            "    font-weight: 600;\n"
            "    font-size: 13px;\n"
            "}\n"
            ".btn-subtle:hover { background-color: rgba(255, 255, 255, 0.16); }\n"
            ".cam-frame {\n"
            "    background-color: rgba(0, 0, 0, 0.38);\n"
            "    border: 1px solid rgba(255, 255, 255, 0.10);\n"
            "    border-radius: 10px;\n"
            "    margin: 12px 16px;\n"
            "}\n"
            "scale > trough { margin-right: 4px; }\n"
            "scale > value { margin-left: 12px; min-width: 34px; font-size: 12px; font-weight: 500; color: rgba(235, 235, 245, 0.78); }\n";
    } else {
        return
            "* {\n"
            "    font-family: 'Open Sans', sans-serif;\n"
            "}\n"
            "window, window.csd, window.background {\n"
            "    background-color: #e8e8ec;\n"
            "    color: #1d1d1f;\n"
            "}\n"
            "label {\n"
            "    color: #1d1d1f;\n"
            "}\n"
            "window.connect-main-window, window.connect-main-window.csd, window.connect-main-window.background {\n"
            "    background-color: transparent;\n"
            "}\n"
            "headerbar, headerbar.titlebar {\n"
            "    background: linear-gradient(180deg, #f4f4f6 0%, #e8e8ec 100%);\n"
            "    color: #1d1d1f;\n"
            "    border: none;\n"
            "    border-bottom: none;\n"
            "    border-top-left-radius: 14px;\n"
            "    border-top-right-radius: 14px;\n"
            "    min-height: 40px;\n"
            "    padding: 0 12px;\n"
            "    margin: 0;\n"
            "    box-shadow: none;\n"
            "}\n"
            "headerbar > windowhandle > box { padding: 0; margin: 0; }\n"
            "headerbar windowcontrols { padding: 0; margin: 0; border-spacing: 8px; }\n"
            "headerbar windowcontrols button { padding: 0; margin: 13px 0; min-width: 14px; min-height: 14px; border-radius: 999px; border: none; box-shadow: none; background-image: none; color: transparent; }\n"
            "headerbar windowcontrols button > image { opacity: 0; -gtk-icon-size: 8px; color: rgba(0, 0, 0, 0.65); }\n"
            "headerbar windowcontrols:hover button > image { opacity: 1; }\n"
            "headerbar windowcontrols button.close { background-color: #ff5f57; }\n"
            "headerbar windowcontrols button.minimize { background-color: #febc2e; }\n"
            "headerbar windowcontrols button.maximize { background-color: #28c840; }\n"
            "headerbar windowcontrols button:hover { filter: brightness(1.12); }\n"
            "headerbar .header-title {\n"
            "    font-size: 14px;\n"
            "    font-weight: 700;\n"
            "    color: #1d1d1f;\n"
            "}\n"
            ".main-hbox { background-color: transparent; }\n"
            ".sidebar {\n"
            "    background: linear-gradient(180deg, rgba(248, 249, 252, 0.76) 0%, rgba(235, 238, 246, 0.86) 100%);\n"
            "    border: 1px solid rgba(255, 255, 255, 0.65);\n"
            "    border-top: 1px solid rgba(255, 255, 255, 0.90);\n"
            "    border-radius: 16px;\n"
            "    box-shadow: 0 8px 32px rgba(0, 0, 0, 0.10), inset 0 1px 0 rgba(255, 255, 255, 0.80), inset 0 0 16px rgba(255, 255, 255, 0.20);\n"
            "    margin: 0px 6px 12px 12px;\n"
            "    padding: 10px;\n"
            "}\n"
            ".profile-card {\n"
            "    background: linear-gradient(135deg, rgba(255, 255, 255, 0.85) 0%, rgba(255, 255, 255, 0.50) 100%);\n"
            "    border: 1px solid rgba(255, 255, 255, 0.70);\n"
            "    border-top: 1px solid rgba(255, 255, 255, 0.95);\n"
            "    border-radius: 12px;\n"
            "    box-shadow: inset 0 1px 0 rgba(255, 255, 255, 0.90), 0 2px 8px rgba(0, 0, 0, 0.06);\n"
            "    padding: 10px;\n"
            "    margin: 0 0 10px 0;\n"
            "}\n"
            ".content-stack {\n"
            "    background: linear-gradient(180deg, rgba(250, 251, 254, 0.74) 0%, rgba(240, 243, 250, 0.85) 100%);\n"
            "    border: 1px solid rgba(255, 255, 255, 0.65);\n"
            "    border-top: 1px solid rgba(255, 255, 255, 0.92);\n"
            "    border-radius: 16px;\n"
            "    margin: 0px 12px 12px 6px;\n"
            "    box-shadow: 0 8px 32px rgba(0, 0, 0, 0.10), inset 0 1px 0 rgba(255, 255, 255, 0.80);\n"
            "}\n"
            "scrolledwindow, viewport { background: transparent; }\n"
            ".profile-avatar {\n"
            "    min-width: 38px;\n"
            "    min-height: 38px;\n"
            "    border-radius: 19px;\n"
            "    background: linear-gradient(145deg, #0A84FF, #5E5CE6);\n"
            "}\n"
            ".profile-avatar image { color: #ffffff; -gtk-icon-size: 20px; margin: 9px; }\n"
            ".profile-name { font-size: 14px; font-weight: 700; line-height: 1.25; color: #1d1d1f; }\n"
            ".profile-sub { font-size: 12px; line-height: 1.25; color: rgba(60, 60, 67, 0.68); }\n"
            ".sidebar list { background: transparent; }\n"
            ".sidebar row {\n"
            "    border-radius: 8px;\n"
            "    padding: 5px 8px;\n"
            "    margin: 1px 0;\n"
            "    color: #1d1d1f;\n"
            "    font-size: 13px;\n"
            "    font-weight: 500;\n"
            "}\n"
            ".sidebar row:hover { background-color: rgba(0, 0, 0, 0.05); }\n"
            ".sidebar row:selected { background-color: #007AFF; color: #ffffff; font-weight: 600; }\n"
            ".sidebar row:selected label { color: #ffffff; }\n"
            ".sidebar-badge {\n"
            "    min-width: 26px;\n"
            "    min-height: 26px;\n"
            "    border-radius: 7px;\n"
            "    margin-right: 8px;\n"
            "    box-shadow: 0 1px 2px rgba(0, 0, 0, 0.22), inset 0 1px 0 rgba(255, 255, 255, 0.25);\n"
            "}\n"
            ".sidebar-badge image { color: #ffffff; -gtk-icon-size: 15px; margin: 5px; }\n"
            ".row-badge {\n"
            "    min-width: 28px;\n"
            "    min-height: 28px;\n"
            "    border-radius: 7px;\n"
            "    box-shadow: 0 1px 2px rgba(0, 0, 0, 0.20), inset 0 1px 0 rgba(255, 255, 255, 0.22);\n"
            "}\n"
            ".row-badge image { color: #ffffff; -gtk-icon-size: 15px; margin: 6px; }\n"
            ".badge-overview  { background: linear-gradient(180deg, #3498ff 0%, #007AFF 100%); }\n"
            ".badge-bluetooth { background: linear-gradient(180deg, #2E9AFE 0%, #0A66C2 100%); }\n"
            ".badge-airdrop   { background: linear-gradient(180deg, #30B0C7 0%, #0E7C94 100%); }\n"
            ".badge-camera    { background: linear-gradient(180deg, #FF6259 0%, #FF3B30 100%); }\n"
            ".badge-trackpad  { background: linear-gradient(180deg, #FF5E7E 0%, #FF2D55 100%); }\n"
            ".badge-commands  { background: linear-gradient(180deg, #7D7AFF 0%, #5856D6 100%); }\n"
            ".badge-green     { background: linear-gradient(180deg, #4CD964 0%, #28CD41 100%); }\n"
            ".badge-orange    { background: linear-gradient(180deg, #FFB340 0%, #FF9500 100%); }\n"
            ".badge-purple    { background: linear-gradient(180deg, #BF5AF2 0%, #8944AB 100%); }\n"
            ".badge-gray      { background: linear-gradient(180deg, #8E8E93 0%, #48484A 100%); }\n"
            ".headline { font-size: 21px; font-weight: 700; letter-spacing: -0.3px; color: #1d1d1f; }\n"
            ".lead { font-size: 13px; color: rgba(60, 60, 67, 0.68); margin-top: 3px; margin-bottom: 14px; }\n"
            ".section { font-size: 11px; font-weight: 700; letter-spacing: 0.4px; color: rgba(60, 60, 67, 0.68); margin: 16px 0 6px 0; }\n"
            ".card {\n"
            "    background: linear-gradient(180deg, #ffffff 0%, #fbfbfd 100%);\n"
            "    border: 1px solid rgba(0, 0, 0, 0.08);\n"
            "    border-top: 1px solid rgba(255, 255, 255, 0.90);\n"
            "    box-shadow: 0 3px 12px rgba(0, 0, 0, 0.05), inset 0 1px 0 rgba(255, 255, 255, 0.60);\n"
            "    border-radius: 12px;\n"
            "    padding: 0;\n"
            "    margin-bottom: 10px;\n"
            "}\n"
            ".row { padding: 12px 16px; }\n"
            ".mac-sep { background-color: rgba(0, 0, 0, 0.07); min-height: 1px; margin-left: 16px; margin-right: 16px; }\n"
            ".title { font-weight: 600; font-size: 14px; line-height: 1.25; color: #1d1d1f; }\n"
            ".subtitle { font-size: 12px; line-height: 1.25; color: rgba(29, 29, 31, 0.72); }\n"
            ".connected-pill {\n"
            "    background-color: rgba(40, 205, 65, 0.16);\n"
            "    color: #1A7F37;\n"
            "    border: 1px solid rgba(40, 205, 65, 0.34);\n"
            "    border-radius: 999px;\n"
            "    padding: 3px 10px;\n"
            "    font-size: 12px;\n"
            "    font-weight: 700;\n"
            "}\n"
            ".wait-pill {\n"
            "    background-color: rgba(255, 149, 0, 0.14);\n"
            "    color: #B25000;\n"
            "    border: 1px solid rgba(255, 149, 0, 0.30);\n"
            "    border-radius: 999px;\n"
            "    padding: 3px 10px;\n"
            "    font-size: 12px;\n"
            "    font-weight: 700;\n"
            "}\n"
            ".disconnected-pill {\n"
            "    background-color: rgba(0, 0, 0, 0.06);\n"
            "    color: rgba(60, 60, 67, 0.72);\n"
            "    border: 1px solid rgba(0, 0, 0, 0.10);\n"
            "    border-radius: 999px;\n"
            "    padding: 3px 10px;\n"
            "    font-size: 12px;\n"
            "    font-weight: 600;\n"
            "}\n"
            ".err-pill {\n"
            "    background-color: rgba(255, 59, 48, 0.14);\n"
            "    color: #C91D12;\n"
            "    border: 1px solid rgba(255, 59, 48, 0.30);\n"
            "    border-radius: 999px;\n"
            "    padding: 3px 10px;\n"
            "    font-size: 12px;\n"
            "    font-weight: 700;\n"
            "}\n"
            ".btn-primary {\n"
            "    background: linear-gradient(180deg, #1A89FF 0%, #007AFF 100%);\n"
            "    color: #ffffff;\n"
            "    font-weight: 600;\n"
            "    font-size: 13px;\n"
            "    border-radius: 8px;\n"
            "    padding: 5px 14px;\n"
            "    border: none;\n"
            "    box-shadow: 0 1px 2px rgba(0, 0, 0, 0.18);\n"
            "}\n"
            ".btn-subtle {\n"
            "    background-color: rgba(0, 0, 0, 0.06);\n"
            "    color: #1d1d1f;\n"
            "    border: 1px solid rgba(0, 0, 0, 0.10);\n"
            "    border-radius: 8px;\n"
            "    padding: 5px 12px;\n"
            "    font-weight: 600;\n"
            "    font-size: 13px;\n"
            "}\n"
            ".btn-subtle:hover { background-color: rgba(0, 0, 0, 0.11); }\n"
            ".cam-frame {\n"
            "    background-color: rgba(0, 0, 0, 0.08);\n"
            "    border: 1px solid rgba(0, 0, 0, 0.10);\n"
            "    border-radius: 10px;\n"
            "    margin: 12px 16px;\n"
            "}\n"
            "scale > trough { margin-right: 4px; }\n"
            "scale > value { margin-left: 12px; min-width: 34px; font-size: 12px; font-weight: 500; color: rgba(60, 60, 67, 0.78); }\n";
    }
}

static void apply_theme(bool dark_mode, const char *accent) {
    if (!g_ui.css_provider) return;
    GtkSettings *gs = gtk_settings_get_default();
    if (gs) {
        g_object_set(gs, "gtk-application-prefer-dark-theme", dark_mode ? TRUE : FALSE, NULL);
    }
    const char *base_css = connect_get_css(dark_mode);
    const char *acc = (accent && accent[0] == '#') ? accent : "#007AFF";
    char accent_css[1024];
    snprintf(accent_css, sizeof(accent_css),
        "\n"
        "@define-color accent_bg_color %s;\n"
        "@define-color accent_color %s;\n"
        ".sidebar row:selected { background-color: %s; }\n"
        ".profile-avatar { background: linear-gradient(145deg, %s, shade(%s, 0.72)); }\n"
        ".btn-primary { background: linear-gradient(180deg, shade(%s, 1.12) 0%%, %s 100%%); }\n"
        "switch:checked { background-color: %s; background-image: none; }\n"
        "scale highlight { background-color: %s; }\n",
        acc, acc, acc, acc, acc, acc, acc, acc, acc);
    char *full_css = g_strconcat(base_css, accent_css, NULL);
    gtk_css_provider_load_from_string(g_ui.css_provider, full_css);
    g_free(full_css);
    if (g_ui.frame_bg) gtk_widget_queue_draw(g_ui.frame_bg);
}

static void sync_aurade_theme(bool force) {
    if (!g_ui.conf_path[0]) {
        const char *home = getenv("HOME");
        if (!home || !home[0]) {
            struct passwd *pw = getpwuid(getuid());
            home = pw ? pw->pw_dir : "/tmp";
        }
        snprintf(g_ui.conf_path, sizeof(g_ui.conf_path), "%s/.config/aurade/aurade.conf", home);
    }

    struct stat st;
    bool has_file = (stat(g_ui.conf_path, &st) == 0);
    if (!force && has_file &&
        st.st_mtim.tv_sec == g_ui.last_conf_mtim.tv_sec &&
        st.st_mtim.tv_nsec == g_ui.last_conf_mtim.tv_nsec) {
        return;
    }

    bool dark = true;
    char acc[32] = "#007AFF";
    if (has_file) {
        g_ui.last_conf_mtim = st.st_mtim;
        FILE *fp = fopen(g_ui.conf_path, "r");
        if (fp) {
            char line[256];
            while (fgets(line, sizeof(line), fp)) {
                char *p = line;
                while (*p == ' ' || *p == '\t') p++;
                if (*p == '#' || *p == '\0' || *p == '\n') continue;
                char *eq = strchr(p, '=');
                if (!eq) continue;
                *eq = '\0';
                char *k = p;
                char *kend = eq - 1;
                while (kend >= k && (*kend == ' ' || *kend == '\t')) *kend-- = '\0';
                char *val = eq + 1;
                while (*val == ' ' || *val == '\t') val++;
                val[strcspn(val, "\r\n")] = '\0';
                size_t vl = strlen(val);
                while (vl > 0 && (val[vl - 1] == ' ' || val[vl - 1] == '\t')) val[--vl] = '\0';

                if (strcmp(k, "theme.dark_mode") == 0) {
                    dark = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0);
                } else if (strcmp(k, "theme.accent_color") == 0 && val[0] == '#') {
                    snprintf(acc, sizeof(acc), "%s", val);
                }
            }
            fclose(fp);
        }
    }

    if (force || dark != g_ui.dark_mode || strcmp(acc, g_ui.accent_color) != 0) {
        g_ui.dark_mode = dark;
        snprintf(g_ui.accent_color, sizeof(g_ui.accent_color), "%s", acc);
        apply_theme(g_ui.dark_mode, g_ui.accent_color);
    }
}

static void cairo_rounded_rect_path(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -G_PI_2, 0.0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0, G_PI_2);
    cairo_arc(cr, x + r, y + h - r, r, G_PI_2, G_PI);
    cairo_arc(cr, x + r, y + r, r, G_PI, 1.5 * G_PI);
    cairo_close_path(cr);
}

static void draw_frame_bg(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer user_data) {
    (void)user_data;
    if (width <= 0 || height <= 0) return;

    cairo_save(cr);
    double r = 14.0;
    cairo_new_sub_path(cr);
    cairo_move_to(cr, 0.0, 0.0);
    cairo_line_to(cr, width, 0.0);
    cairo_line_to(cr, width, height - r);
    cairo_arc(cr, width - r, height - r, r, 0.0, G_PI_2);
    cairo_line_to(cr, r, height);
    cairo_arc(cr, r, height - r, r, G_PI_2, G_PI);
    cairo_close_path(cr);

    if (g_ui.dark_mode) {
        cairo_set_source_rgba(cr, 0.165, 0.165, 0.180, 1.0); /* #2a2a2e */
    } else {
        cairo_set_source_rgba(cr, 0.910, 0.910, 0.925, 1.0); /* #e8e8ec */
    }
    cairo_fill(cr);

    /* Punch transparent cutouts for the two Liquid Glass panels */
    cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 1.0);

    graphene_rect_t bounds;
    graphene_rect_t sb_win = {0}, ct_win = {0};
    bool has_sb = false, has_ct = false;
    if (g_ui.sidebar_widget && gtk_widget_compute_bounds(g_ui.sidebar_widget, GTK_WIDGET(area), &bounds)) {
        cairo_rounded_rect_path(cr, bounds.origin.x + 1.0, bounds.origin.y + 1.0,
                                bounds.size.width - 2.0, bounds.size.height - 2.0, 15.0);
        cairo_fill(cr);
        has_sb = gtk_widget_compute_bounds(g_ui.sidebar_widget, g_ui.win, &sb_win);
    }
    if (g_ui.stack && gtk_widget_compute_bounds(g_ui.stack, GTK_WIDGET(area), &bounds)) {
        cairo_rounded_rect_path(cr, bounds.origin.x + 1.0, bounds.origin.y + 1.0,
                                bounds.size.width - 2.0, bounds.size.height - 2.0, 15.0);
        cairo_fill(cr);
        has_ct = gtk_widget_compute_bounds(g_ui.stack, g_ui.win, &ct_win);
    }
    if (has_sb && has_ct) {
        static int prev[8] = {0};
        int cur[8] = {
            (int)roundf(sb_win.origin.x), (int)roundf(sb_win.origin.y),
            (int)roundf(sb_win.size.width), (int)roundf(sb_win.size.height),
            (int)roundf(ct_win.origin.x), (int)roundf(ct_win.origin.y),
            (int)roundf(ct_win.size.width), (int)roundf(ct_win.size.height)
        };
        if (memcmp(prev, cur, sizeof(cur)) != 0) {
            memcpy(prev, cur, sizeof(cur));
            FILE *fp = fopen("/tmp/aurade-connect-panels.rect", "w");
            if (fp) {
                fprintf(fp, "%d %d %d %d %d %d %d %d\n",
                        cur[0], cur[1], cur[2], cur[3],
                        cur[4], cur[5], cur[6], cur[7]);
                fclose(fp);
            }
        }
    }
    cairo_restore(cr);
}

/* ------------------------------------------------------------------------- */
/* Settings-Style UI Helpers                                                 */
/* ------------------------------------------------------------------------- */

static void clear_box_children(GtkWidget *box) {
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(box)) != NULL) {
        gtk_box_remove(GTK_BOX(box), child);
    }
}

static GtkWidget *make_badge(const char *icon_name, const char *color_cls, const char *size_cls) {
    GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(badge, size_cls);
    gtk_widget_add_css_class(badge, color_cls);
    gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
    GtkWidget *img = gtk_image_new_from_icon_name(icon_name);
    gtk_widget_set_halign(img, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(img, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(badge), img);
    return badge;
}

static GtkWidget *make_sep(void) {
    GtkWidget *sep = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(sep, "mac-sep");
    return sep;
}

static GtkWidget *make_card(void) {
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(card, "card");
    return card;
}

static GtkWidget *make_section_label(const char *text) {
    GtkWidget *lbl = gtk_label_new(text);
    gtk_widget_set_halign(lbl, GTK_ALIGN_START);
    gtk_widget_add_css_class(lbl, "section");
    return lbl;
}

static GtkWidget *make_page_box(const char *headline, const char *lead) {
    GtkWidget *page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_start(page, 22);
    gtk_widget_set_margin_end(page, 22);
    gtk_widget_set_margin_top(page, 20);
    gtk_widget_set_margin_bottom(page, 22);

    GtkWidget *h = gtk_label_new(headline);
    gtk_widget_set_halign(h, GTK_ALIGN_START);
    gtk_widget_add_css_class(h, "headline");
    gtk_box_append(GTK_BOX(page), h);

    if (lead && lead[0]) {
        GtkWidget *l = gtk_label_new(lead);
        gtk_widget_set_halign(l, GTK_ALIGN_START);
        gtk_label_set_wrap(GTK_LABEL(l), TRUE);
        gtk_label_set_xalign(GTK_LABEL(l), 0.0f);
        gtk_widget_add_css_class(l, "lead");
        gtk_box_append(GTK_BOX(page), l);
    }
    return page;
}

static GtkWidget *make_settings_row(const char *icon_name, const char *badge_cls,
                                    const char *title, const char *sub,
                                    GtkWidget *right_widget,
                                    GtkWidget **out_title, GtkWidget **out_sub) {
    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(row, "row");

    if (icon_name && badge_cls) {
        gtk_box_append(GTK_BOX(row), make_badge(icon_name, badge_cls, "row-badge"));
    }

    GtkWidget *left = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(left, TRUE);
    gtk_widget_set_valign(left, GTK_ALIGN_CENTER);

    GtkWidget *lt = gtk_label_new(title ? title : "");
    gtk_widget_set_halign(lt, GTK_ALIGN_START);
    gtk_label_set_xalign(GTK_LABEL(lt), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(lt), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(lt, "title");
    gtk_box_append(GTK_BOX(left), lt);
    if (out_title) *out_title = lt;

    if (sub) {
        GtkWidget *ls = gtk_label_new(sub);
        gtk_widget_set_halign(ls, GTK_ALIGN_START);
        gtk_label_set_xalign(GTK_LABEL(ls), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(ls), TRUE);
        gtk_widget_add_css_class(ls, "subtitle");
        gtk_box_append(GTK_BOX(left), ls);
        if (out_sub) *out_sub = ls;
    }
    gtk_box_append(GTK_BOX(row), left);

    if (right_widget) {
        gtk_widget_set_valign(right_widget, GTK_ALIGN_CENTER);
        gtk_box_append(GTK_BOX(row), right_widget);
    }
    return row;
}

static GtkWidget *make_dynamic_row(const char *icon_name, const char *badge_cls,
                                   const char *title, const char *sub,
                                   const char *pill_txt, const char *pill_cls) {
    GtkWidget *pill = NULL;
    if (pill_txt && pill_txt[0]) {
        pill = gtk_label_new(pill_txt);
        gtk_widget_add_css_class(pill, pill_cls ? pill_cls : "disconnected-pill");
    }
    return make_settings_row(icon_name, badge_cls, title, sub, pill, NULL, NULL);
}

/* ------------------------------------------------------------------------- */
/* Actions & Callbacks                                                       */
/* ------------------------------------------------------------------------- */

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
                "settings put secure accessibility_enabled 1; "
                "cmd notification allow_listener com.aurade.auraconnect/com.aurade.auraconnect.AuraMediaListenerService' >/dev/null 2>&1"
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
    gtk_button_set_label(btn, "Installing…");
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

static void on_portal_edge_changed(GObject *obj, GParamSpec *pspec, gpointer data) {
    (void)obj; (void)pspec; (void)data;
    send_config_update();
}

static void on_speed_changed(GtkRange *range, gpointer data) {
    (void)range; (void)data;
    send_config_update();
}

static gboolean refresh_state_cb(gpointer data) {
    (void)data;
    sync_aurade_theme(false);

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
    snprintf(htitle, sizeof(htitle), "Aura Connect • %s", dname);
    snprintf(hsub, sizeof(hsub), "Wi-Fi %s • UDP 54717 / TCP 54718 / HTTP 54719", pip);
    gtk_label_set_text(GTK_LABEL(g_ui.lbl_host_title), htitle);
    gtk_label_set_text(GTK_LABEL(g_ui.lbl_host_sub), hsub);
    if (g_ui.lbl_prof_name) gtk_label_set_text(GTK_LABEL(g_ui.lbl_prof_name), dname);

    struct json_object *bt = NULL;
    if (json_object_object_get_ex(st, "bluetooth", &bt)) {
        struct json_object *bv = NULL;
        bool ready = json_object_object_get_ex(bt, "ready", &bv) && json_object_get_boolean(bv);
        const char *addr = json_object_object_get_ex(bt, "adapter_address", &bv)
                           ? json_object_get_string(bv) : "";
        char bt_txt[256];
        if (ready) {
            snprintf(bt_txt, sizeof(bt_txt), "Ready (%s)", addr ? addr : "BlueZ");
        } else {
            snprintf(bt_txt, sizeof(bt_txt), "Adapter unavailable");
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
        if (g_ui.sw_crossmouse && json_object_object_get_ex(cfg, "crossmouse_enabled", &cv))
            gtk_switch_set_active(GTK_SWITCH(g_ui.sw_crossmouse), json_object_get_boolean(cv));
        if (g_ui.dd_portal_edge && json_object_object_get_ex(cfg, "portal_edge", &cv) && json_object_get_string(cv)) {
            gtk_drop_down_set_selected(GTK_DROP_DOWN(g_ui.dd_portal_edge),
                strcmp(json_object_get_string(cv), "left") == 0 ? 1 : 0);
        }
        if (g_ui.scale_portal_resistance && json_object_object_get_ex(cfg, "portal_resistance", &cv)) {
            gtk_range_set_value(GTK_RANGE(g_ui.scale_portal_resistance), (double)json_object_get_int(cv));
        }
        if (json_object_object_get_ex(cfg, "invert_scroll", &cv))
            gtk_switch_set_active(GTK_SWITCH(g_ui.sw_invert_scroll), json_object_get_boolean(cv));
        if (json_object_object_get_ex(cfg, "pointer_speed", &cv))
            gtk_range_set_value(GTK_RANGE(g_ui.scale_speed), json_object_get_double(cv));
        g_ui.updating_controls = false;
    }

    /* Devices */
    clear_box_children(g_ui.devices_box);
    bool any_online = false;
    int online_cnt = 0;
    struct json_object *devs = NULL;
    if (json_object_object_get_ex(st, "devices", &devs) && json_object_is_type(devs, json_type_array)) {
        int n = (int)json_object_array_length(devs);
        if (n == 0) {
            gtk_box_append(GTK_BOX(g_ui.devices_box),
                make_dynamic_row("phone-symbolic", "badge-gray",
                                 "No Devices Connected",
                                 "Open Aura Connect on your Android phone and link via Wi-Fi, USB, or Bluetooth",
                                 NULL, NULL));
        }
        for (int i = 0; i < n; i++) {
            if (i > 0) gtk_box_append(GTK_BOX(g_ui.devices_box), make_sep());
            struct json_object *d = json_object_array_get_idx(devs, i);
            struct json_object *dv = NULL;
            const char *name = json_object_object_get_ex(d, "name", &dv) ? json_object_get_string(dv) : "Phone";
            const char *ip = json_object_object_get_ex(d, "ip", &dv) ? json_object_get_string(dv) : "";
            const char *tr = json_object_object_get_ex(d, "transport", &dv) ? json_object_get_string(dv) : "wifi";
            int bat = json_object_object_get_ex(d, "battery", &dv) ? json_object_get_int(dv) : -1;
            bool conn = json_object_object_get_ex(d, "connected", &dv) && json_object_get_boolean(dv);
            if (conn) { any_online = true; online_cnt++; }

            char sub[192], badge[64];
            const char *icon = "phone-symbolic";
            const char *bcls = "badge-overview";
            if (strcmp(tr, "usb") == 0) {
                snprintf(sub, sizeof(sub), "USB (ADB • Ultra-Low Latency)");
                bcls = "badge-green";
            } else if (strcmp(tr, "bluetooth") == 0) {
                snprintf(sub, sizeof(sub), "Bluetooth RFCOMM • %s", ip);
                icon = "bluetooth-symbolic";
                bcls = "badge-bluetooth";
            } else {
                snprintf(sub, sizeof(sub), "Wi-Fi • %s", ip);
                icon = "network-wireless-symbolic";
                bcls = "badge-overview";
            }
            if (bat >= 0) snprintf(badge, sizeof(badge), "%s • %d%%", conn ? "Connected" : "Offline", bat);
            else snprintf(badge, sizeof(badge), "%s", conn ? "Connected" : "Offline");

            gtk_box_append(GTK_BOX(g_ui.devices_box),
                make_dynamic_row(icon, bcls, name, sub, badge,
                                 conn ? "connected-pill" : "disconnected-pill"));
        }
    }

    gtk_label_set_text(GTK_LABEL(g_ui.status_pill), any_online ? "Connected" : "Waiting…");
    if (any_online) {
        gtk_widget_remove_css_class(g_ui.status_pill, "wait-pill");
        gtk_widget_add_css_class(g_ui.status_pill, "connected-pill");
    } else {
        gtk_widget_remove_css_class(g_ui.status_pill, "connected-pill");
        gtk_widget_add_css_class(g_ui.status_pill, "wait-pill");
    }
    if (g_ui.lbl_prof_sub) {
        char psub[64];
        if (online_cnt == 1) snprintf(psub, sizeof(psub), "1 device connected");
        else if (online_cnt > 1) snprintf(psub, sizeof(psub), "%d devices connected", online_cnt);
        else snprintf(psub, sizeof(psub), "Waiting for phone");
        gtk_label_set_text(GTK_LABEL(g_ui.lbl_prof_sub), psub);
    }

    /* Transfers */
    clear_box_children(g_ui.transfers_box);
    struct json_object *trs = NULL;
    if (json_object_object_get_ex(st, "transfers", &trs) && json_object_is_type(trs, json_type_array)) {
        int n = (int)json_object_array_length(trs);
        if (n == 0) {
            gtk_box_append(GTK_BOX(g_ui.transfers_box),
                make_dynamic_row("folder-download-symbolic", "badge-gray",
                                 "No Recent Transfers",
                                 "Files shared via AirDrop appear in ~/Downloads/AuraConnect",
                                 NULL, NULL));
        }
        for (int i = n - 1; i >= 0; i--) {
            if (i < n - 1) gtk_box_append(GTK_BOX(g_ui.transfers_box), make_sep());
            struct json_object *t = json_object_array_get_idx(trs, i);
            struct json_object *tv = NULL;
            const char *fn = json_object_object_get_ex(t, "filename", &tv) ? json_object_get_string(tv) : "file";
            const char *dn = json_object_object_get_ex(t, "device_name", &tv) ? json_object_get_string(tv) : "Phone";
            const char *ts = json_object_object_get_ex(t, "timestamp", &tv) ? json_object_get_string(tv) : "";
            const char *stat = json_object_object_get_ex(t, "status", &tv) ? json_object_get_string(tv) : "";
            const char *dir = json_object_object_get_ex(t, "direction", &tv) ? json_object_get_string(tv) : "incoming";
            long long sz = json_object_object_get_ex(t, "size", &tv) ? json_object_get_int64(tv) : 0;
            bool out = (strcmp(dir, "outgoing") == 0);
            char sub[192];
            if (sz >= 1024 * 1024) {
                snprintf(sub, sizeof(sub), "%s %s • %.1f MB • %s", out ? "To" : "From", dn, (double)sz / (1024.0 * 1024.0), ts);
            } else {
                snprintf(sub, sizeof(sub), "%s %s • %lld KB • %s", out ? "To" : "From", dn, sz / 1024, ts);
            }
            bool ok = (strcmp(stat, "completed") == 0);
            gtk_box_append(GTK_BOX(g_ui.transfers_box),
                make_dynamic_row(out ? "document-send-symbolic" : "document-save-symbolic",
                                 out ? "badge-overview" : "badge-airdrop",
                                 fn, sub, stat, ok ? "connected-pill" : "disconnected-pill"));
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
            snprintf(ctxt, sizeof(ctxt), "Standby — start Continuity Camera on your phone");
        }
        gtk_label_set_text(GTK_LABEL(g_ui.lbl_cam_status), ctxt);
    }

    /* Commands & Logs */
    clear_box_children(g_ui.commands_box);
    struct json_object *cmds = NULL;
    if (json_object_object_get_ex(st, "commands", &cmds) && json_object_is_type(cmds, json_type_array)) {
        int n = (int)json_object_array_length(cmds);
        if (n == 0) {
            gtk_box_append(GTK_BOX(g_ui.commands_box),
                make_dynamic_row("utilities-terminal-symbolic", "badge-gray",
                                 "No Remote Commands", "Configure commands to trigger from your phone", NULL, NULL));
        }
        for (int i = 0; i < n; i++) {
            if (i > 0) gtk_box_append(GTK_BOX(g_ui.commands_box), make_sep());
            struct json_object *c = json_object_array_get_idx(cmds, i);
            struct json_object *cv = NULL;
            const char *name = json_object_object_get_ex(c, "name", &cv) ? json_object_get_string(cv) : "Command";
            const char *sub = json_object_object_get_ex(c, "subtitle", &cv) ? json_object_get_string(cv) : "";
            gtk_box_append(GTK_BOX(g_ui.commands_box),
                make_dynamic_row("utilities-terminal-symbolic", "badge-commands",
                                 name, sub, "Ready", "disconnected-pill"));
        }
    }

    clear_box_children(g_ui.cmd_logs_box);
    struct json_object *clogs = NULL;
    if (json_object_object_get_ex(st, "command_logs", &clogs) && json_object_is_type(clogs, json_type_array)) {
        int n = (int)json_object_array_length(clogs);
        if (n == 0) {
            gtk_box_append(GTK_BOX(g_ui.cmd_logs_box),
                make_dynamic_row("document-open-recent-symbolic", "badge-gray",
                                 "No Recent Executions", "Commands launched from your phone will appear here", NULL, NULL));
        }
        for (int i = n - 1; i >= 0; i--) {
            if (i < n - 1) gtk_box_append(GTK_BOX(g_ui.cmd_logs_box), make_sep());
            struct json_object *c = json_object_array_get_idx(clogs, i);
            struct json_object *cv = NULL;
            const char *cmd = json_object_object_get_ex(c, "command", &cv) ? json_object_get_string(cv) : "";
            const char *ts = json_object_object_get_ex(c, "timestamp", &cv) ? json_object_get_string(cv) : "";
            int rc = json_object_object_get_ex(c, "exit_code", &cv) ? json_object_get_int(cv) : 0;
            char b[32];
            snprintf(b, sizeof(b), "exit %d", rc);
            gtk_box_append(GTK_BOX(g_ui.cmd_logs_box),
                make_dynamic_row("utilities-terminal-symbolic", rc == 0 ? "badge-green" : "badge-camera",
                                 cmd, ts, b, rc == 0 ? "connected-pill" : "err-pill"));
        }
    }

    json_object_put(st);
    return G_SOURCE_CONTINUE;
}

static GtkWidget *wrap_scroll(GtkWidget *child) {
    GtkWidget *sc = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(sc), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(sc), FALSE);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(sc), 100);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(sc), 100);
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

typedef struct {
    const char *id;
    const char *title;
    const char *icon;
    const char *badge_cls;
} connect_page_t;

static const connect_page_t CONNECT_PAGES[] = {
    { "overview", "Overview", "network-wireless-symbolic",   "badge-overview" },
    { "airdrop",  "AirDrop",  "document-send-symbolic",      "badge-airdrop"  },
    { "camera",   "Camera",   "camera-web-symbolic",         "badge-camera"   },
    { "input",    "Trackpad", "input-touchpad-symbolic",     "badge-trackpad" },
    { "commands", "Commands", "utilities-terminal-symbolic", "badge-commands" },
};
static const int CONNECT_PAGES_COUNT = (int)(sizeof(CONNECT_PAGES) / sizeof(CONNECT_PAGES[0]));

static void on_sidebar_row_selected(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box; (void)data;
    if (!row || !g_ui.stack) return;
    const char *id = g_object_get_data(G_OBJECT(row), "page_id");
    if (id) {
        gtk_stack_set_visible_child_name(GTK_STACK(g_ui.stack), id);
    }
}

static GtkWidget *build_sidebar(void) {
    GtkWidget *sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(sidebar, "sidebar");
    gtk_widget_set_size_request(sidebar, 218, -1);
    gtk_widget_set_hexpand(sidebar, FALSE);

    /* Top Profile / Device Card */
    GtkWidget *prof_card = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_add_css_class(prof_card, "profile-card");

    GtkWidget *avatar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(avatar, "profile-avatar");
    GtkWidget *av_icon = gtk_image_new_from_icon_name("phone-symbolic");
    gtk_widget_set_halign(av_icon, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(av_icon, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(avatar), av_icon);
    gtk_box_append(GTK_BOX(prof_card), avatar);

    GtkWidget *prof_text = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(prof_text, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(prof_text, TRUE);

    char username[64] = "AuraDE PC";
    struct passwd *pw = getpwuid(getuid());
    if (pw && pw->pw_name) snprintf(username, sizeof(username), "%s", pw->pw_name);

    g_ui.lbl_prof_name = gtk_label_new(username);
    gtk_label_set_xalign(GTK_LABEL(g_ui.lbl_prof_name), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(g_ui.lbl_prof_name), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(g_ui.lbl_prof_name, "profile-name");
    gtk_box_append(GTK_BOX(prof_text), g_ui.lbl_prof_name);

    g_ui.lbl_prof_sub = gtk_label_new("Waiting for phone");
    gtk_label_set_xalign(GTK_LABEL(g_ui.lbl_prof_sub), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(g_ui.lbl_prof_sub), PANGO_ELLIPSIZE_END);
    gtk_widget_add_css_class(g_ui.lbl_prof_sub, "profile-sub");
    gtk_box_append(GTK_BOX(prof_text), g_ui.lbl_prof_sub);

    gtk_box_append(GTK_BOX(prof_card), prof_text);
    gtk_box_append(GTK_BOX(sidebar), prof_card);

    /* Navigation List */
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER, GTK_POLICY_EXTERNAL);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(scroll), FALSE);
    gtk_widget_set_vexpand(scroll, TRUE);

    GtkWidget *list = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(list), GTK_SELECTION_SINGLE);
    g_ui.sidebar_list = list;

    GtkListBoxRow *first_row = NULL;
    for (int i = 0; i < CONNECT_PAGES_COUNT; i++) {
        GtkWidget *row = gtk_list_box_row_new();
        g_object_set_data(G_OBJECT(row), "page_id", (gpointer)CONNECT_PAGES[i].id);
        if (i == 0) first_row = GTK_LIST_BOX_ROW(row);

        GtkWidget *row_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_box_append(GTK_BOX(row_box), make_badge(CONNECT_PAGES[i].icon, CONNECT_PAGES[i].badge_cls, "sidebar-badge"));

        GtkWidget *lbl = gtk_label_new(CONNECT_PAGES[i].title);
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(lbl, TRUE);
        gtk_box_append(GTK_BOX(row_box), lbl);

        gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), row_box);
        gtk_list_box_append(GTK_LIST_BOX(list), row);
    }

    g_signal_connect(list, "row-selected", G_CALLBACK(on_sidebar_row_selected), NULL);
    if (first_row) gtk_list_box_select_row(GTK_LIST_BOX(list), first_row);

    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), list);
    gtk_box_append(GTK_BOX(sidebar), scroll);
    return sidebar;
}

static void on_activate(GtkApplication *app, gpointer user_data) {
    (void)user_data;
    if (g_ui.win) {
        gtk_window_present(GTK_WINDOW(g_ui.win));
        return;
    }

    snprintf(g_ui.state_path, sizeof(g_ui.state_path), "/tmp/aurade-connect-%d/state.json", (int)getuid());
    snprintf(g_ui.cam_path, sizeof(g_ui.cam_path), "/tmp/aurade-connect-%d/camera_latest.jpg", (int)getuid());
    snprintf(g_ui.cam_rgb_path, sizeof(g_ui.cam_rgb_path), "/tmp/aurade-connect-%d/camera_latest.rgb", (int)getuid());

    gtk_window_set_default_icon_name("aura-connect");
    g_ui.win = gtk_application_window_new(app);
    gtk_widget_add_css_class(g_ui.win, "connect-main-window");
    gtk_window_set_title(GTK_WINDOW(g_ui.win), "Aura Connect");
    gtk_window_set_default_size(GTK_WINDOW(g_ui.win), 840, 580);
    gtk_widget_set_size_request(GTK_WIDGET(g_ui.win), 360, 240);

    g_ui.css_provider = gtk_css_provider_new();
    g_ui.dark_mode = true;
    snprintf(g_ui.accent_color, sizeof(g_ui.accent_color), "#007AFF");
    sync_aurade_theme(true);
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(g_ui.css_provider),
        GTK_STYLE_PROVIDER_PRIORITY_USER + 1);

    /* Headerbar matching System Settings */
    GtkWidget *hdr = gtk_header_bar_new();
    gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(hdr), TRUE);
    gtk_header_bar_set_decoration_layout(GTK_HEADER_BAR(hdr), "close,minimize,maximize:");

    GtkWidget *htitle = gtk_label_new("Aura Connect");
    gtk_widget_add_css_class(htitle, "header-title");
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(hdr), htitle);

    g_ui.status_pill = gtk_label_new("Waiting…");
    gtk_widget_set_valign(g_ui.status_pill, GTK_ALIGN_CENTER);
    gtk_widget_add_css_class(g_ui.status_pill, "wait-pill");
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hdr), g_ui.status_pill);
    gtk_window_set_titlebar(GTK_WINDOW(g_ui.win), hdr);

    /* Main HBox: Floating Glass Sidebar + Floating Glass Content Stack */
    GtkWidget *main_hbox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(main_hbox, "main-hbox");

    g_ui.stack = gtk_stack_new();
    gtk_widget_add_css_class(g_ui.stack, "content-stack");
    gtk_stack_set_transition_type(GTK_STACK(g_ui.stack), GTK_STACK_TRANSITION_TYPE_CROSSFADE);
    gtk_stack_set_transition_duration(GTK_STACK(g_ui.stack), 150);
    gtk_stack_set_hhomogeneous(GTK_STACK(g_ui.stack), FALSE);
    gtk_stack_set_vhomogeneous(GTK_STACK(g_ui.stack), FALSE);
    gtk_widget_set_hexpand(g_ui.stack, TRUE);
    gtk_widget_set_vexpand(g_ui.stack, TRUE);

    g_ui.sidebar_widget = build_sidebar();
    gtk_box_append(GTK_BOX(main_hbox), g_ui.sidebar_widget);
    gtk_box_append(GTK_BOX(main_hbox), g_ui.stack);

    /* 1. Overview Page */
    GtkWidget *ov_page = make_page_box("Overview", "Connect your Android phone for AirDrop, Continuity Camera, remote trackpad, and screen mirror.");
    GtkWidget *host_card = make_card();

    g_ui.sw_enabled = gtk_switch_new();
    g_signal_connect(g_ui.sw_enabled, "notify::active", G_CALLBACK(on_switch_changed), NULL);
    gtk_box_append(GTK_BOX(host_card),
        make_settings_row("network-wireless-symbolic", "badge-overview",
                          "Aura Connect Service", "Loading…",
                          g_ui.sw_enabled, &g_ui.lbl_host_title, &g_ui.lbl_host_sub));
    gtk_box_append(GTK_BOX(host_card), make_sep());

    GtkWidget *btn_ping = gtk_button_new_with_label("Ping Phone");
    gtk_widget_add_css_class(btn_ping, "btn-subtle");
    g_signal_connect(btn_ping, "clicked", G_CALLBACK(on_ping_phone_clicked), NULL);
    gtk_box_append(GTK_BOX(host_card),
        make_settings_row("bluetooth-symbolic", "badge-bluetooth",
                          "Bluetooth RFCOMM", "Checking adapter…",
                          btn_ping, NULL, &g_ui.lbl_bt_sub));
    gtk_box_append(GTK_BOX(host_card), make_sep());

    GtkWidget *apk_btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *btn_copy = gtk_button_new_with_label("Copy Link");
    gtk_widget_add_css_class(btn_copy, "btn-subtle");
    g_signal_connect(btn_copy, "clicked", G_CALLBACK(on_copy_apk_clicked), NULL);
    GtkWidget *btn_adb = gtk_button_new_with_label("Install via ADB");
    gtk_widget_add_css_class(btn_adb, "btn-primary");
    g_signal_connect(btn_adb, "clicked", G_CALLBACK(on_install_adb_clicked), NULL);
    gtk_box_append(GTK_BOX(apk_btns), btn_copy);
    gtk_box_append(GTK_BOX(apk_btns), btn_adb);
    gtk_box_append(GTK_BOX(host_card),
        make_settings_row("phone-symbolic", "badge-green",
                          "Android Companion App", "Install via USB ADB or copy the local download link",
                          apk_btns, NULL, NULL));
    gtk_box_append(GTK_BOX(ov_page), host_card);

    gtk_box_append(GTK_BOX(ov_page), make_section_label("CONNECTED DEVICES"));
    GtkWidget *dev_card = make_card();
    g_ui.devices_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(dev_card), g_ui.devices_box);
    gtk_box_append(GTK_BOX(ov_page), dev_card);
    gtk_stack_add_named(GTK_STACK(g_ui.stack), wrap_scroll(ov_page), "overview");

    /* 2. AirDrop Page */
    GtkWidget *ad_page = make_page_box("AirDrop", "Share files seamlessly between your PC and phone over Wi-Fi, USB, or Bluetooth.");
    GtkWidget *ad_act_card = make_card();

    GtkWidget *btn_send_file = gtk_button_new_with_label("Send File…");
    gtk_widget_add_css_class(btn_send_file, "btn-primary");
    g_signal_connect(btn_send_file, "clicked", G_CALLBACK(on_send_file_clicked), NULL);
    gtk_box_append(GTK_BOX(ad_act_card),
        make_settings_row("document-send-symbolic", "badge-airdrop",
                          "Send File to Phone", "Pick any file from this computer to send immediately",
                          btn_send_file, NULL, NULL));
    gtk_box_append(GTK_BOX(ad_act_card), make_sep());

    GtkWidget *btn_open_dl = gtk_button_new_with_label("Open Folder");
    gtk_widget_add_css_class(btn_open_dl, "btn-subtle");
    g_signal_connect(btn_open_dl, "clicked", G_CALLBACK(on_open_downloads_clicked), NULL);
    gtk_box_append(GTK_BOX(ad_act_card),
        make_settings_row("folder-download-symbolic", "badge-orange",
                          "Downloads Folder", "Received files are saved to ~/Downloads/AuraConnect",
                          btn_open_dl, NULL, NULL));
    gtk_box_append(GTK_BOX(ad_page), ad_act_card);

    gtk_box_append(GTK_BOX(ad_page), make_section_label("RECENT TRANSFERS"));
    GtkWidget *ad_list_card = make_card();
    g_ui.transfers_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(ad_list_card), g_ui.transfers_box);
    gtk_box_append(GTK_BOX(ad_page), ad_list_card);
    gtk_stack_add_named(GTK_STACK(g_ui.stack), wrap_scroll(ad_page), "airdrop");

    /* 3. Camera Page */
    GtkWidget *cam_page = make_page_box("Continuity Camera", "Use your Android phone as a live wireless or USB webcam for this computer.");
    GtkWidget *cam_card = make_card();

    gtk_box_append(GTK_BOX(cam_card),
        make_settings_row("camera-web-symbolic", "badge-camera",
                          "Camera Feed", "Standby — start Continuity Camera on your phone",
                          NULL, NULL, &g_ui.lbl_cam_status));
    gtk_box_append(GTK_BOX(cam_card), make_sep());

    GtkWidget *cam_frame = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(cam_frame, "cam-frame");
    g_ui.cam_picture = gtk_picture_new();
    gtk_widget_set_size_request(g_ui.cam_picture, -1, 280);
    gtk_picture_set_can_shrink(GTK_PICTURE(g_ui.cam_picture), TRUE);
    gtk_box_append(GTK_BOX(cam_frame), g_ui.cam_picture);
    gtk_box_append(GTK_BOX(cam_card), cam_frame);
    gtk_box_append(GTK_BOX(cam_card), make_sep());

    GtkWidget *cam_btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_add_css_class(cam_btns, "row");
    GtkWidget *btn_lens = gtk_button_new_with_label("Switch Lens");
    gtk_widget_add_css_class(btn_lens, "btn-subtle");
    g_signal_connect(btn_lens, "clicked", G_CALLBACK(on_cam_switch_clicked), NULL);
    GtkWidget *btn_torch = gtk_button_new_with_label("Toggle Flash");
    gtk_widget_add_css_class(btn_torch, "btn-subtle");
    g_signal_connect(btn_torch, "clicked", G_CALLBACK(on_cam_torch_clicked), NULL);
    GtkWidget *btn_rot = gtk_button_new_with_label("Rotate 90°");
    gtk_widget_add_css_class(btn_rot, "btn-subtle");
    g_signal_connect(btn_rot, "clicked", G_CALLBACK(on_cam_rotate_clicked), NULL);
    gtk_box_append(GTK_BOX(cam_btns), btn_lens);
    gtk_box_append(GTK_BOX(cam_btns), btn_torch);
    gtk_box_append(GTK_BOX(cam_btns), btn_rot);
    gtk_box_append(GTK_BOX(cam_card), cam_btns);
    gtk_box_append(GTK_BOX(cam_page), cam_card);
    gtk_stack_add_named(GTK_STACK(g_ui.stack), wrap_scroll(cam_page), "camera");

    /* 4. Trackpad Page */
    GtkWidget *in_page = make_page_box("Trackpad & Keyboard", "Control your desktop pointer, scrolling, and keyboard input remotely from your phone.");
    GtkWidget *in_card = make_card();

    g_ui.sw_mouse = gtk_switch_new();
    g_signal_connect(g_ui.sw_mouse, "notify::active", G_CALLBACK(on_switch_changed), NULL);
    gtk_box_append(GTK_BOX(in_card),
        make_settings_row("input-touchpad-symbolic", "badge-trackpad",
                          "Virtual Mouse & Keyboard", "Allow remote cursor movement, clicks, and typing",
                          g_ui.sw_mouse, NULL, NULL));
    gtk_box_append(GTK_BOX(in_card), make_sep());

    g_ui.sw_invert_scroll = gtk_switch_new();
    g_signal_connect(g_ui.sw_invert_scroll, "notify::active", G_CALLBACK(on_switch_changed), NULL);
    gtk_box_append(GTK_BOX(in_card),
        make_settings_row("view-refresh-symbolic", "badge-purple",
                          "Natural (Inverted) Scroll", "Content tracks finger movement direction",
                          g_ui.sw_invert_scroll, NULL, NULL));
    gtk_box_append(GTK_BOX(in_card), make_sep());

    g_ui.scale_speed = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.5, 3.0, 0.05);
    gtk_widget_set_size_request(g_ui.scale_speed, 190, -1);
    gtk_scale_set_draw_value(GTK_SCALE(g_ui.scale_speed), TRUE);
    gtk_scale_set_value_pos(GTK_SCALE(g_ui.scale_speed), GTK_POS_RIGHT);
    gtk_scale_set_digits(GTK_SCALE(g_ui.scale_speed), 2);
    g_signal_connect(g_ui.scale_speed, "value-changed", G_CALLBACK(on_speed_changed), NULL);
    gtk_box_append(GTK_BOX(in_card),
        make_settings_row("preferences-system-symbolic", "badge-orange",
                          "Pointer Speed", "Sensitivity multiplier for remote trackpad",
                          g_ui.scale_speed, NULL, NULL));
    gtk_box_append(GTK_BOX(in_page), in_card);

    gtk_box_append(GTK_BOX(in_page), make_section_label("CROSS MOUSE (UNIVERSAL CONTROL)"));
    GtkWidget *cm_card = make_card();

    g_ui.sw_crossmouse = gtk_switch_new();
    g_signal_connect(g_ui.sw_crossmouse, "notify::active", G_CALLBACK(on_switch_changed), NULL);
    gtk_box_append(GTK_BOX(cm_card),
        make_settings_row("phone-symbolic", "badge-overview",
                          "Enable Cross Mouse",
                          "Push cursor past your screen edge to control your phone • RMB = Back • MMB = Home • F12 / Super+Esc = return",
                          g_ui.sw_crossmouse, NULL, NULL));
    gtk_box_append(GTK_BOX(cm_card), make_sep());

    const char *edges[] = { "Right Edge", "Left Edge", NULL };
    g_ui.dd_portal_edge = gtk_drop_down_new_from_strings(edges);
    g_signal_connect(g_ui.dd_portal_edge, "notify::selected", G_CALLBACK(on_portal_edge_changed), NULL);
    gtk_box_append(GTK_BOX(cm_card),
        make_settings_row("view-paged-symbolic", "badge-green",
                          "Phone Position (Portal Edge)", "Which screen edge bridges your cursor to the smartphone",
                          g_ui.dd_portal_edge, NULL, NULL));
    gtk_box_append(GTK_BOX(cm_card), make_sep());

    g_ui.scale_portal_resistance = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 400.0, 10.0);
    gtk_range_set_value(GTK_RANGE(g_ui.scale_portal_resistance), 90.0);
    gtk_widget_set_size_request(g_ui.scale_portal_resistance, 190, -1);
    gtk_scale_set_draw_value(GTK_SCALE(g_ui.scale_portal_resistance), TRUE);
    gtk_scale_set_value_pos(GTK_SCALE(g_ui.scale_portal_resistance), GTK_POS_RIGHT);
    gtk_scale_set_digits(GTK_SCALE(g_ui.scale_portal_resistance), 0);
    g_signal_connect(g_ui.scale_portal_resistance, "value-changed", G_CALLBACK(on_speed_changed), NULL);
    gtk_box_append(GTK_BOX(cm_card),
        make_settings_row("input-mouse-symbolic", "badge-orange",
                          "Edge Push Resistance", "How hard to push against the screen edge before jumping (0 = instant)",
                          g_ui.scale_portal_resistance, NULL, NULL));
    gtk_box_append(GTK_BOX(in_page), cm_card);

    gtk_stack_add_named(GTK_STACK(g_ui.stack), wrap_scroll(in_page), "input");

    /* 5. Commands Page */
    GtkWidget *cmd_page = make_page_box("Remote Commands", "Quick actions available on your phone and recent command execution history.");
    gtk_box_append(GTK_BOX(cmd_page), make_section_label("AVAILABLE COMMANDS"));
    GtkWidget *c_card = make_card();
    g_ui.commands_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(c_card), g_ui.commands_box);
    gtk_box_append(GTK_BOX(cmd_page), c_card);

    gtk_box_append(GTK_BOX(cmd_page), make_section_label("RECENT EXECUTIONS"));
    GtkWidget *cl_card = make_card();
    g_ui.cmd_logs_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_box_append(GTK_BOX(cl_card), g_ui.cmd_logs_box);
    gtk_box_append(GTK_BOX(cmd_page), cl_card);
    gtk_stack_add_named(GTK_STACK(g_ui.stack), wrap_scroll(cmd_page), "commands");

    gtk_stack_set_visible_child_name(GTK_STACK(g_ui.stack), "overview");

    /* Overlay frame background + transparent glass cutouts */
    GtkWidget *overlay = gtk_overlay_new();
    g_ui.frame_bg = gtk_drawing_area_new();
    gtk_widget_set_hexpand(g_ui.frame_bg, TRUE);
    gtk_widget_set_vexpand(g_ui.frame_bg, TRUE);
    gtk_widget_set_can_target(g_ui.frame_bg, FALSE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(g_ui.frame_bg), draw_frame_bg, NULL, NULL);
    gtk_overlay_set_child(GTK_OVERLAY(overlay), g_ui.frame_bg);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), main_hbox);

    gtk_window_set_child(GTK_WINDOW(g_ui.win), overlay);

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
    gtk_header_bar_set_decoration_layout(GTK_HEADER_BAR(hdr), "close,minimize,maximize:");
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
