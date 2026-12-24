/*
 * Aura Connect Daemon — Native Linux C Service for AuraDE
 *
 * Provides:
 *   - UDP Discovery & Low-Latency Trackpad/Keyboard Receiver (Port 53317)
 *   - TCP Control, Remote Commands & Continuity Camera Receiver (Port 53318)
 *   - HTTP AirDrop File Transfer, Local IPC API & APK Hosting (Port 53319)
 *   - BlueZ RFCOMM Profile1 + Pairing Agent1 via GDBus (UUID 6f3b2d1e-..., Ch 22)
 *   - Kernel /dev/uinput Virtual Mouse & Keyboard with batched event writes
 */

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <glib.h>
#include <ifaddrs.h>
#include <json-c/json.h>
#include <libavcodec/avcodec.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <linux/input.h>
#include <linux/uinput.h>
#include <net/if.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <zlib.h>
#include "screen_shm.h"
#include "pw_camera.h"

#define UDP_PORT 54717
#define TCP_PORT 54718
#define HTTP_PORT 54719

#define BT_SERVICE_UUID "6f3b2d1e-7a9c-4c58-9d3e-a07a0c2f5b11"
#define BT_PROFILE_PATH "/org/aurade/connect/profile"
#define BT_AGENT_PATH "/org/aurade/connect/agent"
#define BT_RFCOMM_CHANNEL 22
#define BT_PREFIX "bt:"

#define AURADE_REMOTE_SOCK "/tmp/aurade-remote.sock"
static const char *resolve_apk_path(void) {
    static const char *const cands[] = {
        "/usr/local/share/aura-connect/AuraConnect.apk",
        "/usr/share/aura-connect/AuraConnect.apk",
        "/home/user/AI/de/aura-connect/AuraConnect.apk",
        NULL
    };
    for (int i = 0; cands[i]; i++) {
        if (access(cands[i], R_OK) == 0) return cands[i];
    }
    return cands[0];
}

#define MAX_DEVICES 32
#define MAX_TRANSFERS 64
#define MAX_CMD_LOGS 32
#define MAX_IPS 16

typedef struct {
    char id[128];
    char name[128];
    char ip[64];
    int battery;
    bool charging;
    double last_seen;
    int sock_fd;
    pthread_mutex_t send_lock;
} device_entry_t;

typedef struct {
    char id[32];
    char filename[256];
    long long size;
    char direction[16];
    char status[32];
    char path[512];
    char device_name[128];
    char timestamp[16];
    int progress;
} transfer_entry_t;

typedef struct {
    char command[128];
    int exit_code;
    char timestamp[16];
} cmd_log_entry_t;

typedef struct {
    int fd;
    pthread_mutex_t lock;
    double rem_x;
    double rem_y;
} uinput_ctrl_t;

typedef struct {
    pthread_mutex_t lock;
    volatile bool running;

    char home_dir[512];
    char config_dir[512];
    char config_file[512];
    char download_dir[512];
    char snapshot_dir[512];
    char runtime_dir[256];
    char camera_frame_path[512];
    char camera_rgb_path[512];
    char screen_rgb_path[512];
    char state_file_path[512];

    /* Hardware-encoded H.264 stream decoder (Camera) */
    pthread_mutex_t h264_lock;
    AVCodecContext *h264_ctx;
    AVPacket *h264_pkt;
    AVFrame *h264_frame;
    struct SwsContext *h264_sws;
    int h264_sws_w, h264_sws_h, h264_sws_fmt;
    unsigned char *h264_rgb_buf;
    size_t h264_rgb_cap;

    /* Hardware-encoded H.264 stream decoder (Phone Screen Mirror) */
    pthread_mutex_t scr_h264_lock;
    AVCodecContext *scr_h264_ctx;
    AVPacket *scr_h264_pkt;
    AVFrame *scr_h264_frame;
    struct SwsContext *scr_h264_sws;
    int scr_h264_sws_w, scr_h264_sws_h, scr_h264_sws_fmt;
    unsigned char *scr_rgb_buf;
    size_t scr_rgb_cap;
    bool scr_active;
    int scr_width;
    int scr_height;
    double scr_fps;
    double scr_last_frame_ts;
    long long scr_frame_seq;
    int scr_fps_count;
    double scr_fps_ts;

    char hostname[128];
    char device_id[160];

    /* Config */
    bool enabled;
    char device_name[128];
    bool mouse_enabled;
    bool crossmouse_enabled;
    char portal_edge[16];
    int portal_resistance;
    double pointer_speed;
    bool invert_scroll;
    bool auto_accept_files;
    bool v4l2_enabled;
    char v4l2_device[128];
    struct json_object *commands_arr;

    /* Runtime */
    int udp_sock;
    uinput_ctrl_t uinput;
    device_entry_t devices[MAX_DEVICES];
    int device_count;

    transfer_entry_t transfers[MAX_TRANSFERS];
    int transfer_count;

    cmd_log_entry_t cmd_logs[MAX_CMD_LOGS];
    int cmd_log_count;

    /* Camera */
    bool cam_active;
    char cam_device_id[128];
    char cam_device_name[128];
    char cam_facing[16];
    bool cam_torch;
    int cam_width;
    int cam_height;
    int cam_rotation;
    double cam_fps;
    double cam_last_frame_ts;
    long long cam_frame_seq;
    int cam_fps_count;
    double cam_fps_ts;
    FILE *v4l2_pipe;

    /* Bluetooth */
    bool bluetooth_ready;
    char bt_adapter_name[128];
    char bt_adapter_addr[64];
    GDBusConnection *sys_bus;
    pid_t active_dialog_pid;
    pthread_mutex_t dialog_lock;

    /* Incoming Bluetooth file transfer */
    FILE *bt_rx_fp;
    char bt_rx_path[512];
    char bt_rx_name[256];
    char bt_rx_dev[128];
    long long bt_rx_bytes;
    bool bt_rx_zlib;
    z_stream bt_rx_zst;

    /* Outgoing Wi-Fi offered files ring buffer (supports rapid multi-file sends) */
    struct {
        char path[512];
        char token[64];
    } offered_files[16];
    int offered_file_idx;

    /* Phone Media (Dynamic Bar remote media control) */
    bool pm_active;
    bool pm_playing;
    char pm_device_name[128];
    char pm_title[256];
    char pm_artist[256];
    char pm_art_path[512];
    int64_t pm_duration_ms;
    int64_t pm_position_ms;
    double pm_updated_ts;
    long long pm_art_seq;

    /* Cross Mouse live state */
    bool cm_cursor_on_phone;
    double cm_phone_x;
    double cm_phone_y;
} daemon_state_t;

static daemon_state_t g_daemon;

static double now_sec(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (double)tv.tv_sec + (double)tv.tv_usec / 1e6;
}

static void format_hms(char *out, size_t sz) {
    time_t t = time(NULL);
    struct tm tm_now;
    localtime_r(&t, &tm_now);
    strftime(out, sz, "%H:%M:%S", &tm_now);
}

static void mkdir_p(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    if (len > 0 && tmp[len - 1] == '/') tmp[len - 1] = '\0';
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static void notify_desktop(const char *title, const char *body, const char *icon) {
    pid_t pid = fork();
    if (pid == 0) {
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, STDOUT_FILENO);
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("notify-send", "notify-send", "-a", "Aura Connect",
               "-i", icon ? icon : "phone", title, body, (char *)NULL);
        _exit(127);
    }
}

/* ------------------------------------------------------------------------- */
/* /dev/uinput Virtual Mouse & Keyboard                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    const char *name;
    int code;
} key_map_entry_t;

static const key_map_entry_t KEY_MAP[] = {
    {"escape", KEY_ESC}, {"esc", KEY_ESC},
    {"1", KEY_1}, {"2", KEY_2}, {"3", KEY_3}, {"4", KEY_4}, {"5", KEY_5},
    {"6", KEY_6}, {"7", KEY_7}, {"8", KEY_8}, {"9", KEY_9}, {"0", KEY_0},
    {"-", KEY_MINUS}, {"=", KEY_EQUAL}, {"backspace", KEY_BACKSPACE}, {"tab", KEY_TAB},
    {"q", KEY_Q}, {"w", KEY_W}, {"e", KEY_E}, {"r", KEY_R}, {"t", KEY_T},
    {"y", KEY_Y}, {"u", KEY_U}, {"i", KEY_I}, {"o", KEY_O}, {"p", KEY_P},
    {"[", KEY_LEFTBRACE}, {"]", KEY_RIGHTBRACE}, {"enter", KEY_ENTER},
    {"return", KEY_ENTER}, {"ctrl", KEY_LEFTCTRL},
    {"a", KEY_A}, {"s", KEY_S}, {"d", KEY_D}, {"f", KEY_F}, {"g", KEY_G},
    {"h", KEY_H}, {"j", KEY_J}, {"k", KEY_K}, {"l", KEY_L},
    {";", KEY_SEMICOLON}, {"'", KEY_APOSTROPHE}, {"`", KEY_GRAVE},
    {"shift", KEY_LEFTSHIFT}, {"\\", KEY_BACKSLASH},
    {"z", KEY_Z}, {"x", KEY_X}, {"c", KEY_C}, {"v", KEY_V}, {"b", KEY_B},
    {"n", KEY_N}, {"m", KEY_M}, {",", KEY_COMMA}, {".", KEY_DOT},
    {"/", KEY_SLASH}, {"space", KEY_SPACE}, {" ", KEY_SPACE},
    {"up", KEY_UP}, {"left", KEY_LEFT}, {"right", KEY_RIGHT}, {"down", KEY_DOWN},
    {"alt", KEY_LEFTALT}, {"delete", KEY_DELETE}, {"mute", KEY_MUTE},
    {"volumedown", KEY_VOLUMEDOWN}, {"volumeup", KEY_VOLUMEUP},
    {"f1", KEY_F1}, {"f2", KEY_F2}, {"f3", KEY_F3}, {"f4", KEY_F4},
    {"f5", KEY_F5}, {"f6", KEY_F6}, {"f7", KEY_F7}, {"f8", KEY_F8},
    {"f9", KEY_F9}, {"f10", KEY_F10}, {"f11", KEY_F11}, {"f12", KEY_F12},
    {"super", KEY_LEFTMETA}, {"meta", KEY_LEFTMETA}, {"playpause", KEY_PLAYPAUSE},
    {NULL, 0}
};

static int lookup_key_code(const char *name) {
    if (!name) return -1;
    char low[64];
    size_t i = 0;
    for (; name[i] && i < sizeof(low) - 1; i++) {
        low[i] = (char)tolower((unsigned char)name[i]);
    }
    low[i] = '\0';
    for (int k = 0; KEY_MAP[k].name != NULL; k++) {
        if (strcmp(KEY_MAP[k].name, low) == 0) return KEY_MAP[k].code;
    }
    return -1;
}

static char shift_char_base(char ch) {
    switch (ch) {
        case '!': return '1'; case '@': return '2'; case '#': return '3';
        case '$': return '4'; case '%': return '5'; case '^': return '6';
        case '&': return '7'; case '*': return '8'; case '(': return '9';
        case ')': return '0'; case '_': return '-'; case '+': return '=';
        case '{': return '['; case '}': return ']'; case '|': return '\\';
        case ':': return ';'; case '"': return '\''; case '<': return ',';
        case '>': return '.'; case '?': return '/'; case '~': return '`';
        default: return 0;
    }
}

static void uinput_init(uinput_ctrl_t *u) {
    pthread_mutex_init(&u->lock, NULL);
    u->fd = -1;
    u->rem_x = 0.0;
    u->rem_y = 0.0;

    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK);
    if (fd < 0) {
        fprintf(stderr, "[AuraConnect] Warning: /dev/uinput open failed (%s)\n", strerror(errno));
        return;
    }

    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_REL);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);

    ioctl(fd, UI_SET_KEYBIT, BTN_LEFT);
    ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT);
    ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE);
    for (int k = 0; KEY_MAP[k].name != NULL; k++) {
        ioctl(fd, UI_SET_KEYBIT, KEY_MAP[k].code);
    }

    const int rels[] = {REL_X, REL_Y, REL_WHEEL, REL_HWHEEL, REL_WHEEL_HI_RES, REL_HWHEEL_HI_RES};
    for (size_t i = 0; i < sizeof(rels) / sizeof(rels[0]); i++) {
        ioctl(fd, UI_SET_RELBIT, rels[i]);
    }

    struct uinput_user_dev uud;
    memset(&uud, 0, sizeof(uud));
    snprintf(uud.name, sizeof(uud.name), "Aura Connect Virtual Input");
    uud.id.bustype = BUS_USB;
    uud.id.vendor = 0x1d6b;
    uud.id.product = 0x0104;
    uud.id.version = 1;

    if (write(fd, &uud, sizeof(uud)) < 0 || ioctl(fd, UI_DEV_CREATE) < 0) {
        fprintf(stderr, "[AuraConnect] Warning: /dev/uinput setup failed (%s)\n", strerror(errno));
        close(fd);
        return;
    }
    u->fd = fd;
    printf("[AuraConnect] /dev/uinput virtual mouse & keyboard initialized.\n");
    fflush(stdout);
}

static void uinput_move(uinput_ctrl_t *u, double dx, double dy, double speed) {
    pthread_mutex_lock(&u->lock);
    if (u->fd < 0) {
        pthread_mutex_unlock(&u->lock);
        return;
    }
    u->rem_x += dx * speed;
    u->rem_y += dy * speed;
    int ix = (int)u->rem_x;
    int iy = (int)u->rem_y;
    u->rem_x -= ix;
    u->rem_y -= iy;
    if (ix != 0 || iy != 0) {
        struct input_event evs[3];
        int n = 0;
        struct timeval tv;
        gettimeofday(&tv, NULL);
        if (ix != 0) {
            memset(&evs[n], 0, sizeof(evs[n]));
            evs[n].time = tv;
            evs[n].type = EV_REL;
            evs[n].code = REL_X;
            evs[n].value = ix;
            n++;
        }
        if (iy != 0) {
            memset(&evs[n], 0, sizeof(evs[n]));
            evs[n].time = tv;
            evs[n].type = EV_REL;
            evs[n].code = REL_Y;
            evs[n].value = iy;
            n++;
        }
        memset(&evs[n], 0, sizeof(evs[n]));
        evs[n].time = tv;
        evs[n].type = EV_SYN;
        evs[n].code = SYN_REPORT;
        evs[n].value = 0;
        n++;
        ssize_t w = write(u->fd, evs, (size_t)n * sizeof(struct input_event));
        (void)w;
    }
    pthread_mutex_unlock(&u->lock);
}

static void uinput_emit_pair(int fd, uint16_t type, uint16_t code, int32_t value) {
    struct input_event evs[2];
    struct timeval tv;
    gettimeofday(&tv, NULL);
    memset(evs, 0, sizeof(evs));
    evs[0].time = tv;
    evs[0].type = type;
    evs[0].code = code;
    evs[0].value = value;
    evs[1].time = tv;
    evs[1].type = EV_SYN;
    evs[1].code = SYN_REPORT;
    evs[1].value = 0;
    ssize_t w = write(fd, evs, sizeof(evs));
    (void)w;
}

static void uinput_click(uinput_ctrl_t *u, const char *button, const char *action) {
    uint16_t code = BTN_LEFT;
    if (button && strcmp(button, "right") == 0) code = BTN_RIGHT;
    else if (button && strcmp(button, "middle") == 0) code = BTN_MIDDLE;

    pthread_mutex_lock(&u->lock);
    if (u->fd >= 0) {
        if (action && strcmp(action, "down") == 0) {
            uinput_emit_pair(u->fd, EV_KEY, code, 1);
        } else if (action && strcmp(action, "up") == 0) {
            uinput_emit_pair(u->fd, EV_KEY, code, 0);
        } else {
            uinput_emit_pair(u->fd, EV_KEY, code, 1);
            usleep(12000);
            uinput_emit_pair(u->fd, EV_KEY, code, 0);
        }
    }
    pthread_mutex_unlock(&u->lock);
}

static void uinput_scroll(uinput_ctrl_t *u, double dx, double dy, bool invert) {
    pthread_mutex_lock(&u->lock);
    if (u->fd < 0) {
        pthread_mutex_unlock(&u->lock);
        return;
    }
    double mult = invert ? -1.0 : 1.0;
    int hi_y = (int)(dy * mult * 30.0);
    int hi_x = (int)(dx * mult * 30.0);
    struct input_event evs[4];
    int n = 0;
    struct timeval tv;
    gettimeofday(&tv, NULL);

    if (hi_y != 0) {
        memset(&evs[n], 0, sizeof(evs[n]));
        evs[n].time = tv; evs[n].type = EV_REL; evs[n].code = REL_WHEEL_HI_RES; evs[n].value = hi_y;
        n++;
        int steps = hi_y / 120;
        if (steps == 0 && abs(hi_y) >= 25) steps = (hi_y > 0) ? 1 : -1;
        if (steps != 0) {
            memset(&evs[n], 0, sizeof(evs[n]));
            evs[n].time = tv; evs[n].type = EV_REL; evs[n].code = REL_WHEEL; evs[n].value = steps;
            n++;
        }
    }
    if (hi_x != 0) {
        memset(&evs[n], 0, sizeof(evs[n]));
        evs[n].time = tv; evs[n].type = EV_REL; evs[n].code = REL_HWHEEL_HI_RES; evs[n].value = hi_x;
        n++;
    }
    if (n > 0) {
        memset(&evs[n], 0, sizeof(evs[n]));
        evs[n].time = tv; evs[n].type = EV_SYN; evs[n].code = SYN_REPORT; evs[n].value = 0;
        n++;
        ssize_t w = write(u->fd, evs, (size_t)n * sizeof(struct input_event));
        (void)w;
    }
    pthread_mutex_unlock(&u->lock);
}

static void uinput_press_key(uinput_ctrl_t *u, const char *key_name) {
    int code = lookup_key_code(key_name);
    if (code < 0) return;
    pthread_mutex_lock(&u->lock);
    if (u->fd >= 0) {
        uinput_emit_pair(u->fd, EV_KEY, (uint16_t)code, 1);
        usleep(10000);
        uinput_emit_pair(u->fd, EV_KEY, (uint16_t)code, 0);
    }
    pthread_mutex_unlock(&u->lock);
}

static void uinput_send_shifted(uinput_ctrl_t *u, int code) {
    pthread_mutex_lock(&u->lock);
    if (u->fd >= 0) {
        struct input_event evs[3];
        struct timeval tv;
        gettimeofday(&tv, NULL);
        memset(evs, 0, sizeof(evs));
        evs[0].time = tv; evs[0].type = EV_KEY; evs[0].code = KEY_LEFTSHIFT; evs[0].value = 1;
        evs[1].time = tv; evs[1].type = EV_KEY; evs[1].code = (uint16_t)code; evs[1].value = 1;
        evs[2].time = tv; evs[2].type = EV_SYN; evs[2].code = SYN_REPORT; evs[2].value = 0;
        ssize_t w = write(u->fd, evs, sizeof(evs));
        (void)w;
        usleep(8000);
        gettimeofday(&tv, NULL);
        evs[0].time = tv; evs[0].code = (uint16_t)code; evs[0].value = 0;
        evs[1].time = tv; evs[1].code = KEY_LEFTSHIFT; evs[1].value = 0;
        evs[2].time = tv;
        w = write(u->fd, evs, sizeof(evs));
        (void)w;
    }
    pthread_mutex_unlock(&u->lock);
}

static void uinput_type_text(uinput_ctrl_t *u, const char *text) {
    if (!text) return;
    for (const unsigned char *p = (const unsigned char *)text; *p;) {
        if (*p < 0x80) {
            char ch = (char)*p++;
            if (ch == '\n') {
                uinput_press_key(u, "enter");
                continue;
            }
            char sbase = shift_char_base(ch);
            if (sbase) {
                char k[2] = {sbase, '\0'};
                int code = lookup_key_code(k);
                if (code >= 0) uinput_send_shifted(u, code);
            } else if (isupper((unsigned char)ch)) {
                char k[2] = {(char)tolower((unsigned char)ch), '\0'};
                int code = lookup_key_code(k);
                if (code >= 0) uinput_send_shifted(u, code);
            } else {
                char k[2] = {ch, '\0'};
                int code = lookup_key_code(k);
                if (code >= 0) uinput_press_key(u, k);
            }
        } else {
            /* UTF-8 multi-byte character: copy via wl-copy and paste with Ctrl+V */
            const unsigned char *start = p;
            p++;
            while ((*p & 0xC0) == 0x80) p++;
            size_t clen = (size_t)(p - start);
            char utf8_ch[8] = {0};
            if (clen < sizeof(utf8_ch)) {
                memcpy(utf8_ch, start, clen);
                pid_t pid = fork();
                if (pid == 0) {
                    execlp("wl-copy", "wl-copy", "--", utf8_ch, (char *)NULL);
                    _exit(127);
                }
                if (pid > 0) waitpid(pid, NULL, 0);
                pthread_mutex_lock(&u->lock);
                if (u->fd >= 0) {
                    struct input_event evs[3];
                    struct timeval tv;
                    gettimeofday(&tv, NULL);
                    memset(evs, 0, sizeof(evs));
                    evs[0].time = tv; evs[0].type = EV_KEY; evs[0].code = KEY_LEFTCTRL; evs[0].value = 1;
                    evs[1].time = tv; evs[1].type = EV_KEY; evs[1].code = KEY_V; evs[1].value = 1;
                    evs[2].time = tv; evs[2].type = EV_SYN; evs[2].code = SYN_REPORT; evs[2].value = 0;
                    ssize_t w = write(u->fd, evs, sizeof(evs));
                    (void)w;
                    usleep(15000);
                    gettimeofday(&tv, NULL);
                    evs[0].time = tv; evs[0].code = KEY_V; evs[0].value = 0;
                    evs[1].time = tv; evs[1].code = KEY_LEFTCTRL; evs[1].value = 0;
                    evs[2].time = tv;
                    w = write(u->fd, evs, sizeof(evs));
                    (void)w;
                }
                pthread_mutex_unlock(&u->lock);
            }
        }
    }
}

/* ------------------------------------------------------------------------- */
/* Config & State JSON                                                       */
/* ------------------------------------------------------------------------- */

static struct json_object *build_default_commands(void) {
    static const struct {
        const char *id, *name, *sub, *icon, *cmd;
    } defs[] = {
        {"lock_screen", "Lock Screen", "Lock AuraDE session", "lock",
         "loginctl lock-session || swaylock -f -c 000000"},
        {"play_pause", "Play / Pause Media", "Toggle media playback", "play",
         "playerctl play-pause 2>/dev/null || wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle"},
        {"vol_up", "Volume Up (+10%)", "Increase system audio volume", "volume_up",
         "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ 10%+ || pactl set-sink-volume @DEFAULT_SINK@ +10%"},
        {"vol_down", "Volume Down (-10%)", "Decrease system audio volume", "volume_down",
         "wpctl set-volume @DEFAULT_AUDIO_SINK@ 10%- || pactl set-sink-volume @DEFAULT_SINK@ -10%"},
        {"mute_audio", "Mute / Unmute", "Toggle system audio mute", "mute",
         "wpctl set-mute @DEFAULT_AUDIO_SINK@ toggle || pactl set-sink-mute @DEFAULT_SINK@ toggle"},
        {"brightness_up", "Brightness Up", "Increase display backlight", "sun",
         "brightnessctl set +15% 2>/dev/null || true"},
        {"brightness_down", "Brightness Down", "Decrease display backlight", "moon",
         "brightnessctl set 15%- 2>/dev/null || true"},
        {"screenshot", "Take Screenshot", "Capture desktop to ~/Pictures", "camera",
         "mkdir -p ~/Pictures && grim ~/Pictures/Screenshot_$(date +%Y%m%d_%H%M%S).png && notify-send -a 'Aura Connect' 'Screenshot Saved' 'Saved to ~/Pictures'"},
        {"open_terminal", "Open Terminal", "Launch terminal on desktop", "terminal",
         "kitty & disown || kgx & disown || alacritty & disown || xterm & disown"},
        {"ping_pc", "Find My Mac / PC", "Show alert notification on desktop", "bell",
         "notify-send -a 'Aura Connect' 'Ping from Phone' 'Your Android phone pinged this computer!' && paplay /usr/share/sounds/freedesktop/stereo/complete.oga 2>/dev/null || true"},
        {NULL, NULL, NULL, NULL, NULL}
    };
    struct json_object *arr = json_object_new_array();
    for (int i = 0; defs[i].id != NULL; i++) {
        struct json_object *o = json_object_new_object();
        json_object_object_add(o, "id", json_object_new_string(defs[i].id));
        json_object_object_add(o, "name", json_object_new_string(defs[i].name));
        json_object_object_add(o, "subtitle", json_object_new_string(defs[i].sub));
        json_object_object_add(o, "icon", json_object_new_string(defs[i].icon));
        json_object_object_add(o, "cmd", json_object_new_string(defs[i].cmd));
        json_object_array_add(arr, o);
    }
    return arr;
}

static void save_config_locked(void) {
    struct json_object *root = json_object_new_object();
    json_object_object_add(root, "enabled", json_object_new_boolean(g_daemon.enabled));
    json_object_object_add(root, "device_name", json_object_new_string(g_daemon.device_name));
    json_object_object_add(root, "mouse_enabled", json_object_new_boolean(g_daemon.mouse_enabled));
    json_object_object_add(root, "crossmouse_enabled", json_object_new_boolean(g_daemon.crossmouse_enabled));
    json_object_object_add(root, "portal_edge", json_object_new_string(g_daemon.portal_edge));
    json_object_object_add(root, "portal_resistance", json_object_new_int(g_daemon.portal_resistance));
    json_object_object_add(root, "pointer_speed", json_object_new_double(g_daemon.pointer_speed));
    json_object_object_add(root, "invert_scroll", json_object_new_boolean(g_daemon.invert_scroll));
    json_object_object_add(root, "auto_accept_files", json_object_new_boolean(g_daemon.auto_accept_files));
    json_object_object_add(root, "v4l2_enabled", json_object_new_boolean(g_daemon.v4l2_enabled));
    json_object_object_add(root, "v4l2_device", json_object_new_string(g_daemon.v4l2_device));
    if (g_daemon.commands_arr) {
        json_object_object_add(root, "commands", json_object_get(g_daemon.commands_arr));
    }
    char tmp[540];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_daemon.config_file);
    if (json_object_to_file_ext(tmp, root, JSON_C_TO_STRING_PRETTY) == 0) {
        rename(tmp, g_daemon.config_file);
    }
    json_object_put(root);
}

static void load_config(void) {
    struct json_object *root = json_object_from_file(g_daemon.config_file);
    if (!root) {
        pthread_mutex_lock(&g_daemon.lock);
        save_config_locked();
        pthread_mutex_unlock(&g_daemon.lock);
        return;
    }
    struct json_object *v = NULL;
    if (json_object_object_get_ex(root, "enabled", &v)) g_daemon.enabled = json_object_get_boolean(v);
    if (json_object_object_get_ex(root, "device_name", &v))
        snprintf(g_daemon.device_name, sizeof(g_daemon.device_name), "%s", json_object_get_string(v));
    if (json_object_object_get_ex(root, "mouse_enabled", &v)) g_daemon.mouse_enabled = json_object_get_boolean(v);
    if (json_object_object_get_ex(root, "crossmouse_enabled", &v)) g_daemon.crossmouse_enabled = json_object_get_boolean(v);
    if (json_object_object_get_ex(root, "portal_edge", &v)) {
        const char *e = json_object_get_string(v);
        if (e && (strcmp(e, "left") == 0 || strcmp(e, "right") == 0))
            snprintf(g_daemon.portal_edge, sizeof(g_daemon.portal_edge), "%s", e);
    }
    if (json_object_object_get_ex(root, "portal_resistance", &v)) {
        int r = json_object_get_int(v);
        if (r < 0) r = 0;
        if (r > 400) r = 400;
        g_daemon.portal_resistance = r;
    }
    if (json_object_object_get_ex(root, "pointer_speed", &v)) g_daemon.pointer_speed = json_object_get_double(v);
    if (json_object_object_get_ex(root, "invert_scroll", &v)) g_daemon.invert_scroll = json_object_get_boolean(v);
    if (json_object_object_get_ex(root, "auto_accept_files", &v)) g_daemon.auto_accept_files = json_object_get_boolean(v);
    if (json_object_object_get_ex(root, "v4l2_enabled", &v)) g_daemon.v4l2_enabled = json_object_get_boolean(v);
    if (json_object_object_get_ex(root, "v4l2_device", &v))
        snprintf(g_daemon.v4l2_device, sizeof(g_daemon.v4l2_device), "%s", json_object_get_string(v));
    if (json_object_object_get_ex(root, "commands", &v) && json_object_is_type(v, json_type_array)) {
        json_object_put(g_daemon.commands_arr);
        g_daemon.commands_arr = json_object_get(v);
    }
    json_object_put(root);
}

static int get_local_ips(char ips[][64], char bcasts[][64], int max_ips) {
    int count = 0;
    struct ifaddrs *ifaddr = NULL;
    if (getifaddrs(&ifaddr) == -1) return 0;
    for (struct ifaddrs *ifa = ifaddr; ifa != NULL && count < max_ips; ifa = ifa->ifa_next) {
        if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET) continue;
        if (ifa->ifa_flags & IFF_LOOPBACK) continue;
        if (!(ifa->ifa_flags & IFF_UP)) continue;
        struct sockaddr_in *sa = (struct sockaddr_in *)ifa->ifa_addr;
        char ip[64];
        inet_ntop(AF_INET, &sa->sin_addr, ip, sizeof(ip));
        if (strncmp(ip, "127.", 4) == 0) continue;
        bool dup = false;
        for (int i = 0; i < count; i++) {
            if (strcmp(ips[i], ip) == 0) { dup = true; break; }
        }
        if (dup) continue;
        snprintf(ips[count], 64, "%s", ip);
        if (ifa->ifa_broadaddr && ifa->ifa_broadaddr->sa_family == AF_INET) {
            struct sockaddr_in *ba = (struct sockaddr_in *)ifa->ifa_broadaddr;
            inet_ntop(AF_INET, &ba->sin_addr, bcasts[count], 64);
        } else {
            snprintf(bcasts[count], 64, "255.255.255.255");
        }
        count++;
    }
    freeifaddrs(ifaddr);
    return count;
}

static struct json_object *build_public_state_json(void) {
    char ips[MAX_IPS][64], bcasts[MAX_IPS][64];
    int nip = get_local_ips(ips, bcasts, MAX_IPS);
    const char *primary_ip = (nip > 0) ? ips[0] : "127.0.0.1";

    struct json_object *root = json_object_new_object();
    pthread_mutex_lock(&g_daemon.lock);

    json_object_object_add(root, "device_id", json_object_new_string(g_daemon.device_id));
    json_object_object_add(root, "device_name", json_object_new_string(g_daemon.device_name));

    struct json_object *ips_arr = json_object_new_array();
    for (int i = 0; i < nip; i++) json_object_array_add(ips_arr, json_object_new_string(ips[i]));
    json_object_object_add(root, "ips", ips_arr);
    json_object_object_add(root, "primary_ip", json_object_new_string(primary_ip));
    json_object_object_add(root, "udp_port", json_object_new_int(UDP_PORT));
    json_object_object_add(root, "tcp_port", json_object_new_int(TCP_PORT));
    json_object_object_add(root, "http_port", json_object_new_int(HTTP_PORT));

    struct json_object *bt = json_object_new_object();
    json_object_object_add(bt, "ready", json_object_new_boolean(g_daemon.bluetooth_ready));
    json_object_object_add(bt, "uuid", json_object_new_string(BT_SERVICE_UUID));
    json_object_object_add(bt, "adapter_name", json_object_new_string(g_daemon.bt_adapter_name));
    json_object_object_add(bt, "adapter_address", json_object_new_string(g_daemon.bt_adapter_addr));
    json_object_object_add(root, "bluetooth", bt);

    json_object_object_add(root, "apk_available", json_object_new_boolean(access(resolve_apk_path(), R_OK) == 0));
    char apk_url[128];
    snprintf(apk_url, sizeof(apk_url), "http://%s:%d/AuraConnect.apk", primary_ip, HTTP_PORT);
    json_object_object_add(root, "apk_url", json_object_new_string(apk_url));

    struct json_object *cfg = json_object_new_object();
    json_object_object_add(cfg, "enabled", json_object_new_boolean(g_daemon.enabled));
    json_object_object_add(cfg, "device_name", json_object_new_string(g_daemon.device_name));
    json_object_object_add(cfg, "mouse_enabled", json_object_new_boolean(g_daemon.mouse_enabled));
    json_object_object_add(cfg, "crossmouse_enabled", json_object_new_boolean(g_daemon.crossmouse_enabled));
    json_object_object_add(cfg, "portal_edge", json_object_new_string(g_daemon.portal_edge));
    json_object_object_add(cfg, "portal_resistance", json_object_new_int(g_daemon.portal_resistance));
    json_object_object_add(cfg, "pointer_speed", json_object_new_double(g_daemon.pointer_speed));
    json_object_object_add(cfg, "invert_scroll", json_object_new_boolean(g_daemon.invert_scroll));
    json_object_object_add(cfg, "auto_accept_files", json_object_new_boolean(g_daemon.auto_accept_files));
    json_object_object_add(cfg, "v4l2_enabled", json_object_new_boolean(g_daemon.v4l2_enabled));
    json_object_object_add(cfg, "v4l2_device", json_object_new_string(g_daemon.v4l2_device));
    json_object_object_add(root, "config", cfg);

    struct json_object *cm = json_object_new_object();
    json_object_object_add(cm, "cursor_on_phone", json_object_new_boolean(g_daemon.cm_cursor_on_phone));
    json_object_object_add(cm, "pc_x", json_object_new_double(0.5));
    json_object_object_add(cm, "pc_y", json_object_new_double(0.5));
    json_object_object_add(cm, "phone_x", json_object_new_double(g_daemon.cm_phone_x));
    json_object_object_add(cm, "phone_y", json_object_new_double(g_daemon.cm_phone_y));
    json_object_object_add(cm, "portal_edge", json_object_new_string(g_daemon.portal_edge));
    json_object_object_add(root, "crossmouse", cm);

    if (g_daemon.commands_arr) {
        json_object_object_add(root, "commands", json_object_get(g_daemon.commands_arr));
    }

    double now = now_sec();
    struct json_object *devs = json_object_new_array();
    for (int i = 0; i < g_daemon.device_count; i++) {
        device_entry_t *d = &g_daemon.devices[i];
        bool connected = (now - d->last_seen) < 20.0 || (d->sock_fd >= 0);
        const char *transport = (strncmp(d->ip, BT_PREFIX, strlen(BT_PREFIX)) == 0)
            ? "bluetooth"
            : ((strcmp(d->ip, "127.0.0.1") == 0 || strcmp(d->ip, "::1") == 0) ? "usb" : "wifi");
        struct json_object *do_obj = json_object_new_object();
        json_object_object_add(do_obj, "device_id", json_object_new_string(d->id));
        json_object_object_add(do_obj, "name", json_object_new_string(d->name));
        json_object_object_add(do_obj, "ip", json_object_new_string(d->ip));
        json_object_object_add(do_obj, "transport", json_object_new_string(transport));
        json_object_object_add(do_obj, "battery", json_object_new_int(d->battery));
        json_object_object_add(do_obj, "charging", json_object_new_boolean(d->charging));
        json_object_object_add(do_obj, "connected", json_object_new_boolean(connected));
        json_object_object_add(do_obj, "last_seen", json_object_new_double(d->last_seen));
        json_object_array_add(devs, do_obj);
    }
    json_object_object_add(root, "devices", devs);

    struct json_object *tr_arr = json_object_new_array();
    int t_start = g_daemon.transfer_count > 30 ? g_daemon.transfer_count - 30 : 0;
    for (int i = t_start; i < g_daemon.transfer_count; i++) {
        transfer_entry_t *t = &g_daemon.transfers[i];
        struct json_object *to = json_object_new_object();
        json_object_object_add(to, "id", json_object_new_string(t->id));
        json_object_object_add(to, "filename", json_object_new_string(t->filename));
        json_object_object_add(to, "size", json_object_new_int64(t->size));
        json_object_object_add(to, "direction", json_object_new_string(t->direction));
        json_object_object_add(to, "status", json_object_new_string(t->status));
        json_object_object_add(to, "path", json_object_new_string(t->path));
        json_object_object_add(to, "device_name", json_object_new_string(t->device_name));
        json_object_object_add(to, "timestamp", json_object_new_string(t->timestamp));
        json_object_object_add(to, "progress", json_object_new_int(t->progress));
        json_object_array_add(tr_arr, to);
    }
    json_object_object_add(root, "transfers", tr_arr);

    struct json_object *cl_arr = json_object_new_array();
    int c_start = g_daemon.cmd_log_count > 25 ? g_daemon.cmd_log_count - 25 : 0;
    for (int i = c_start; i < g_daemon.cmd_log_count; i++) {
        cmd_log_entry_t *c = &g_daemon.cmd_logs[i];
        struct json_object *co = json_object_new_object();
        json_object_object_add(co, "command", json_object_new_string(c->command));
        json_object_object_add(co, "exit_code", json_object_new_int(c->exit_code));
        json_object_object_add(co, "timestamp", json_object_new_string(c->timestamp));
        json_object_array_add(cl_arr, co);
    }
    json_object_object_add(root, "command_logs", cl_arr);

    struct json_object *cam = json_object_new_object();
    json_object_object_add(cam, "active", json_object_new_boolean(g_daemon.cam_active));
    json_object_object_add(cam, "device_id",
        g_daemon.cam_device_id[0] ? json_object_new_string(g_daemon.cam_device_id) : NULL);
    json_object_object_add(cam, "device_name", json_object_new_string(g_daemon.cam_device_name));
    json_object_object_add(cam, "facing", json_object_new_string(g_daemon.cam_facing));
    json_object_object_add(cam, "torch", json_object_new_boolean(g_daemon.cam_torch));
    json_object_object_add(cam, "width", json_object_new_int(g_daemon.cam_width));
    json_object_object_add(cam, "height", json_object_new_int(g_daemon.cam_height));
    json_object_object_add(cam, "fps", json_object_new_double(g_daemon.cam_fps));
    json_object_object_add(cam, "last_frame_ts", json_object_new_double(g_daemon.cam_last_frame_ts));
    json_object_object_add(cam, "frame_seq", json_object_new_int64(g_daemon.cam_frame_seq));
    json_object_object_add(root, "camera", cam);

    struct json_object *scr = json_object_new_object();
    json_object_object_add(scr, "active", json_object_new_boolean(g_daemon.scr_active));
    json_object_object_add(scr, "width", json_object_new_int(g_daemon.scr_width));
    json_object_object_add(scr, "height", json_object_new_int(g_daemon.scr_height));
    json_object_object_add(scr, "fps", json_object_new_double(g_daemon.scr_fps));
    json_object_object_add(scr, "frame_seq", json_object_new_int64(g_daemon.scr_frame_seq));
    json_object_object_add(root, "screen", scr);

    bool any_dev_online = false;
    double now_t = now_sec();
    for (int i = 0; i < g_daemon.device_count; i++) {
        if (now_t - g_daemon.devices[i].last_seen < 30.0) {
            any_dev_online = true;
            break;
        }
    }
    bool pm_live = any_dev_online && g_daemon.pm_active;
    struct json_object *pm = json_object_new_object();
    json_object_object_add(pm, "active", json_object_new_boolean(pm_live));
    json_object_object_add(pm, "playing", json_object_new_boolean(pm_live && g_daemon.pm_playing));
    json_object_object_add(pm, "device_name", json_object_new_string(g_daemon.pm_device_name));
    json_object_object_add(pm, "title", json_object_new_string(g_daemon.pm_title));
    json_object_object_add(pm, "artist", json_object_new_string(g_daemon.pm_artist));
    json_object_object_add(pm, "art_path", json_object_new_string(pm_live ? g_daemon.pm_art_path : ""));
    json_object_object_add(pm, "art_seq", json_object_new_int64(g_daemon.pm_art_seq));
    json_object_object_add(pm, "duration_ms", json_object_new_int64(g_daemon.pm_duration_ms));
    json_object_object_add(pm, "position_ms", json_object_new_int64(g_daemon.pm_position_ms));
    json_object_object_add(root, "phone_media", pm);

    json_object_object_add(root, "download_dir", json_object_new_string(g_daemon.download_dir));
    json_object_object_add(root, "snapshot_dir", json_object_new_string(g_daemon.snapshot_dir));

    pthread_mutex_unlock(&g_daemon.lock);
    return root;
}

static void write_state_file(void) {
    struct json_object *st = build_public_state_json();
    char tmp[540];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_daemon.state_file_path);
    if (json_object_to_file_ext(tmp, st, JSON_C_TO_STRING_PLAIN) == 0) {
        rename(tmp, g_daemon.state_file_path);
    }
    json_object_put(st);
}

static struct json_object *build_identity_packet(void) {
    char ips[MAX_IPS][64], bcasts[MAX_IPS][64];
    int nip = get_local_ips(ips, bcasts, MAX_IPS);
    const char *primary_ip = (nip > 0) ? ips[0] : "127.0.0.1";

    struct json_object *o = json_object_new_object();
    json_object_object_add(o, "type", json_object_new_string("identity"));
    json_object_object_add(o, "device_id", json_object_new_string(g_daemon.device_id));
    json_object_object_add(o, "device_name", json_object_new_string(g_daemon.device_name));
    json_object_object_add(o, "device_type", json_object_new_string("desktop"));
    json_object_object_add(o, "os", json_object_new_string("AuraDE Linux"));
    json_object_object_add(o, "ip", json_object_new_string(primary_ip));
    json_object_object_add(o, "udp_port", json_object_new_int(UDP_PORT));
    json_object_object_add(o, "tcp_port", json_object_new_int(TCP_PORT));
    json_object_object_add(o, "http_port", json_object_new_int(HTTP_PORT));
    json_object_object_add(o, "crossmouse_enabled", json_object_new_boolean(g_daemon.crossmouse_enabled));
    json_object_object_add(o, "portal_edge", json_object_new_string(g_daemon.portal_edge));
    json_object_object_add(o, "version", json_object_new_string("1.1"));
    return o;
}

static bool send_json_fd(int fd, pthread_mutex_t *lock, struct json_object *obj) {
    if (fd < 0 || !obj) return false;
    const char *s = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    size_t len = strlen(s);
    char *line = malloc(len + 2);
    if (!line) return false;
    memcpy(line, s, len);
    line[len] = '\n';
    line[len + 1] = '\0';

    if (lock) pthread_mutex_lock(lock);
    size_t sent = 0;
    bool ok = true;
    while (sent < len + 1) {
        ssize_t w = send(fd, line + sent, (len + 1) - sent, MSG_NOSIGNAL);
        if (w <= 0) { ok = false; break; }
        sent += (size_t)w;
    }
    if (lock) pthread_mutex_unlock(lock);
    free(line);
    return ok;
}

static void register_device(struct json_object *msg, const char *addr_ip, int sock_fd,
                            char *out_did, size_t out_sz) {
    struct json_object *v = NULL;
    char did[128];
    if (json_object_object_get_ex(msg, "device_id", &v) && json_object_get_string(v)) {
        snprintf(did, sizeof(did), "%s", json_object_get_string(v));
    } else {
        snprintf(did, sizeof(did), "android-%s", addr_ip);
    }
    if (out_did) snprintf(out_did, out_sz, "%s", did);

    const char *name = "Android Phone";
    if (json_object_object_get_ex(msg, "device_name", &v) && json_object_get_string(v)) {
        name = json_object_get_string(v);
    }
    int battery = -1;
    if (json_object_object_get_ex(msg, "battery", &v)) battery = json_object_get_int(v);
    bool charging = false;
    if (json_object_object_get_ex(msg, "charging", &v)) charging = json_object_get_boolean(v);

    pthread_mutex_lock(&g_daemon.lock);
    device_entry_t *found = NULL;
    for (int i = 0; i < g_daemon.device_count; i++) {
        if (strcmp(g_daemon.devices[i].id, did) == 0) {
            found = &g_daemon.devices[i];
            break;
        }
    }
    bool is_new = false;
    if (!found && g_daemon.device_count < MAX_DEVICES) {
        found = &g_daemon.devices[g_daemon.device_count++];
        memset(found, 0, sizeof(*found));
        found->sock_fd = -1;
        pthread_mutex_init(&found->send_lock, NULL);
        snprintf(found->id, sizeof(found->id), "%s", did);
        is_new = true;
    }
    if (found) {
        snprintf(found->name, sizeof(found->name), "%s", name);
        snprintf(found->ip, sizeof(found->ip), "%s", addr_ip);
        if (battery >= 0) found->battery = battery;
        found->charging = charging;
        found->last_seen = now_sec();
        if (sock_fd >= 0) found->sock_fd = sock_fd;
    }
    pthread_mutex_unlock(&g_daemon.lock);

    if (is_new) {
        char body[256];
        snprintf(body, sizeof(body), "%s (%s) connected to Aura Connect", name, addr_ip);
        notify_desktop("Device Connected", body, "phone");
    }
    write_state_file();
}

static bool send_to_device(const char *did, struct json_object *payload) {
    int fd = -1;
    pthread_mutex_t *lock = NULL;
    pthread_mutex_lock(&g_daemon.lock);
    for (int i = 0; i < g_daemon.device_count; i++) {
        if (strcmp(g_daemon.devices[i].id, did) == 0) {
            fd = g_daemon.devices[i].sock_fd;
            lock = &g_daemon.devices[i].send_lock;
            break;
        }
    }
    pthread_mutex_unlock(&g_daemon.lock);
    if (fd < 0) return false;
    return send_json_fd(fd, lock, payload);
}

static bool broadcast_to_connected(struct json_object *payload) {
    int fds[MAX_DEVICES];
    pthread_mutex_t *locks[MAX_DEVICES];
    int count = 0;
    pthread_mutex_lock(&g_daemon.lock);
    for (int i = 0; i < g_daemon.device_count; i++) {
        if (g_daemon.devices[i].sock_fd >= 0) {
            fds[count] = g_daemon.devices[i].sock_fd;
            locks[count] = &g_daemon.devices[i].send_lock;
            count++;
        }
    }
    pthread_mutex_unlock(&g_daemon.lock);
    bool any = false;
    for (int i = 0; i < count; i++) {
        if (send_json_fd(fds[i], locks[i], payload)) any = true;
    }
    return any;
}

static void trigger_trackpad_gesture(const char *gesture) {
    if (!gesture) return;
    const char *action = NULL;
    if (strcmp(gesture, "swipe_up_3") == 0) action = "mission_control";
    else if (strcmp(gesture, "swipe_down_3") == 0) action = "app_expose";
    else if (strcmp(gesture, "swipe_left_3") == 0) action = "workspace_next";
    else if (strcmp(gesture, "swipe_right_3") == 0) action = "workspace_prev";
    else if (strcmp(gesture, "pinch_in_3") == 0) action = "launchpad";
    if (!action) return;

    int s = socket(AF_UNIX, SOCK_STREAM, 0);
    if (s >= 0) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        snprintf(addr.sun_path, sizeof(addr.sun_path), "%s", AURADE_REMOTE_SOCK);
        if (connect(s, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            char line[64];
            int n = snprintf(line, sizeof(line), "%s\n", action);
            ssize_t w = write(s, line, (size_t)n);
            (void)w;
            close(s);
            return;
        }
        close(s);
    }

    if (strcmp(action, "mission_control") == 0 || strcmp(action, "app_expose") == 0) {
        uinput_press_key(&g_daemon.uinput, "f3");
    } else if (strcmp(action, "launchpad") == 0) {
        uinput_press_key(&g_daemon.uinput, "f4");
    }
}

typedef struct {
    char did[128];
    char cmd_id[64];
    char name[128];
    char shell_cmd[512];
} exec_cmd_task_t;

static void *exec_command_worker(void *arg) {
    exec_cmd_task_t *t = (exec_cmd_task_t *)arg;
    char full_cmd[600];
    snprintf(full_cmd, sizeof(full_cmd), "%s 2>&1", t->shell_cmd);
    FILE *fp = popen(full_cmd, "r");
    char out[2048] = {0};
    int rc = -1;
    if (fp) {
        size_t total = 0;
        while (total < sizeof(out) - 1) {
            size_t r = fread(out + total, 1, sizeof(out) - 1 - total, fp);
            if (r == 0) break;
            total += r;
        }
        out[total] = '\0';
        int st = pclose(fp);
        rc = WIFEXITED(st) ? WEXITSTATUS(st) : -1;
    }

    pthread_mutex_lock(&g_daemon.lock);
    if (g_daemon.cmd_log_count >= MAX_CMD_LOGS) {
        memmove(&g_daemon.cmd_logs[0], &g_daemon.cmd_logs[1],
                (MAX_CMD_LOGS - 1) * sizeof(cmd_log_entry_t));
        g_daemon.cmd_log_count = MAX_CMD_LOGS - 1;
    }
    cmd_log_entry_t *cl = &g_daemon.cmd_logs[g_daemon.cmd_log_count++];
    snprintf(cl->command, sizeof(cl->command), "%s", t->name);
    cl->exit_code = rc;
    format_hms(cl->timestamp, sizeof(cl->timestamp));
    pthread_mutex_unlock(&g_daemon.lock);

    write_state_file();

    struct json_object *res = json_object_new_object();
    json_object_object_add(res, "type", json_object_new_string("command_result"));
    json_object_object_add(res, "id", json_object_new_string(t->cmd_id));
    json_object_object_add(res, "name", json_object_new_string(t->name));
    json_object_object_add(res, "exit_code", json_object_new_int(rc));
    json_object_object_add(res, "output", json_object_new_string(out));
    send_to_device(t->did, res);
    json_object_put(res);

    free(t);
    return NULL;
}

static void process_camera_jpeg(const unsigned char *raw, size_t len,
                                const char *did, const char *dev_name,
                                const char *facing, bool torch, int w, int h) {
    if (!raw || len == 0) return;

    char tmp[540];
    snprintf(tmp, sizeof(tmp), "%s.tmp", g_daemon.camera_frame_path);
    FILE *f = fopen(tmp, "wb");
    if (f) {
        fwrite(raw, 1, len, f);
        fclose(f);
        rename(tmp, g_daemon.camera_frame_path);
    }

    double now = now_sec();
    pthread_mutex_lock(&g_daemon.lock);
    g_daemon.cam_active = true;
    snprintf(g_daemon.cam_device_id, sizeof(g_daemon.cam_device_id), "%s", did ? did : "");
    snprintf(g_daemon.cam_device_name, sizeof(g_daemon.cam_device_name), "%s", dev_name ? dev_name : "Phone");
    snprintf(g_daemon.cam_facing, sizeof(g_daemon.cam_facing), "%s", facing ? facing : "back");
    g_daemon.cam_torch = torch;
    g_daemon.cam_width = w > 0 ? w : 640;
    g_daemon.cam_height = h > 0 ? h : 480;
    g_daemon.cam_last_frame_ts = now;
    g_daemon.cam_frame_seq++;
    g_daemon.cam_fps_count++;
    if (now - g_daemon.cam_fps_ts >= 1.0) {
        g_daemon.cam_fps = g_daemon.cam_fps_count / (now - g_daemon.cam_fps_ts);
        g_daemon.cam_fps_count = 0;
        g_daemon.cam_fps_ts = now;
    }
    long long seq = g_daemon.cam_frame_seq;
    static double last_cam_state_ts = 0.0;
    bool need_state = (seq == 1 || (now - last_cam_state_ts) >= 0.45);
    if (need_state) last_cam_state_ts = now;
    pthread_mutex_unlock(&g_daemon.lock);

    if (need_state) write_state_file();
}

static void process_camera_h264(const unsigned char *data, size_t len,
                                const char *did, const char *dev_name,
                                int hint_w, int hint_h) {
    if (!data || len == 0) return;

    pthread_mutex_lock(&g_daemon.h264_lock);
    if (!g_daemon.h264_ctx) {
        const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (codec) {
            AVCodecContext *ctx = avcodec_alloc_context3(codec);
            if (ctx) {
                ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
                ctx->flags2 |= AV_CODEC_FLAG2_FAST;
                ctx->thread_count = 1;
                if (avcodec_open2(ctx, codec, NULL) == 0) {
                    g_daemon.h264_ctx = ctx;
                    g_daemon.h264_pkt = av_packet_alloc();
                    g_daemon.h264_frame = av_frame_alloc();
                } else {
                    avcodec_free_context(&ctx);
                }
            }
        }
    }
    if (!g_daemon.h264_ctx || !g_daemon.h264_pkt || !g_daemon.h264_frame) {
        pthread_mutex_unlock(&g_daemon.h264_lock);
        return;
    }

    av_packet_unref(g_daemon.h264_pkt);
    if (av_new_packet(g_daemon.h264_pkt, (int)len) != 0) {
        pthread_mutex_unlock(&g_daemon.h264_lock);
        return;
    }
    memcpy(g_daemon.h264_pkt->data, data, len);

    bool decoded_any = false;
    int out_w = hint_w > 0 ? hint_w : 640;
    int out_h = hint_h > 0 ? hint_h : 480;

    if (avcodec_send_packet(g_daemon.h264_ctx, g_daemon.h264_pkt) == 0) {
        while (avcodec_receive_frame(g_daemon.h264_ctx, g_daemon.h264_frame) == 0) {
            AVFrame *fr = g_daemon.h264_frame;
            int fw = fr->width;
            int fh = fr->height;
            if (fw <= 0 || fh <= 0) continue;
            out_w = fw;
            out_h = fh;

            if (!g_daemon.h264_sws ||
                g_daemon.h264_sws_w != fw || g_daemon.h264_sws_h != fh ||
                g_daemon.h264_sws_fmt != fr->format) {
                if (g_daemon.h264_sws) sws_freeContext(g_daemon.h264_sws);
                g_daemon.h264_sws = sws_getContext(
                    fw, fh, (enum AVPixelFormat)fr->format,
                    fw, fh, AV_PIX_FMT_RGB24,
                    SWS_FAST_BILINEAR, NULL, NULL, NULL);
                g_daemon.h264_sws_w = fw;
                g_daemon.h264_sws_h = fh;
                g_daemon.h264_sws_fmt = fr->format;
            }
            size_t need = 12 + (size_t)fw * (size_t)fh * 3;
            if (g_daemon.h264_rgb_cap < need) {
                unsigned char *nb = realloc(g_daemon.h264_rgb_buf, need);
                if (!nb) continue;
                g_daemon.h264_rgb_buf = nb;
                g_daemon.h264_rgb_cap = need;
            }
            if (g_daemon.h264_sws && g_daemon.h264_rgb_buf) {
                memcpy(g_daemon.h264_rgb_buf, "AURC", 4);
                uint32_t uw = (uint32_t)fw, uh = (uint32_t)fh;
                memcpy(g_daemon.h264_rgb_buf + 4, &uw, 4);
                memcpy(g_daemon.h264_rgb_buf + 8, &uh, 4);

                uint8_t *dst_planes[4] = { g_daemon.h264_rgb_buf + 12, NULL, NULL, NULL };
                int dst_stride[4] = { fw * 3, 0, 0, 0 };
                sws_scale(g_daemon.h264_sws,
                          (const uint8_t *const *)fr->data, fr->linesize,
                          0, fh, dst_planes, dst_stride);

                char tmp[540];
                snprintf(tmp, sizeof(tmp), "%s.tmp", g_daemon.camera_rgb_path);
                int wfd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                if (wfd >= 0) {
                    size_t off = 0;
                    while (off < need) {
                        ssize_t nw = write(wfd, g_daemon.h264_rgb_buf + off, need - off);
                        if (nw > 0) off += (size_t)nw;
                        else if (nw < 0 && errno == EINTR) continue;
                        else break;
                    }
                    close(wfd);
                    rename(tmp, g_daemon.camera_rgb_path);
                    pw_camera_push_rgb(g_daemon.h264_rgb_buf + 12, fw, fh);
                    decoded_any = true;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_daemon.h264_lock);

    if (!decoded_any) return;

    double now = now_sec();
    pthread_mutex_lock(&g_daemon.lock);
    g_daemon.cam_active = true;
    snprintf(g_daemon.cam_device_id, sizeof(g_daemon.cam_device_id), "%s", did ? did : "");
    snprintf(g_daemon.cam_device_name, sizeof(g_daemon.cam_device_name), "%s", dev_name ? dev_name : "Phone");
    g_daemon.cam_width = out_w;
    g_daemon.cam_height = out_h;
    g_daemon.cam_last_frame_ts = now;
    g_daemon.cam_frame_seq++;
    g_daemon.cam_fps_count++;
    if (now - g_daemon.cam_fps_ts >= 1.0) {
        g_daemon.cam_fps = g_daemon.cam_fps_count / (now - g_daemon.cam_fps_ts);
        g_daemon.cam_fps_count = 0;
        g_daemon.cam_fps_ts = now;
    }
    long long seq = g_daemon.cam_frame_seq;
    static double last_h264_state_ts = 0.0;
    bool need_state = (seq == 1 || (now - last_h264_state_ts) >= 0.45);
    if (need_state) last_h264_state_ts = now;
    pthread_mutex_unlock(&g_daemon.lock);

    if (need_state) write_state_file();
}

static aura_screen_shm_t *g_scr_shm = NULL;

static aura_screen_shm_t *ensure_screen_shm(void) {
    if (g_scr_shm) return g_scr_shm;
    char path[320];
    snprintf(path, sizeof(path), "%s/screen_shm.bin", g_daemon.runtime_dir);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return NULL;
    if (ftruncate(fd, (off_t)sizeof(aura_screen_shm_t)) != 0) {
        close(fd);
        return NULL;
    }
    void *p = mmap(NULL, sizeof(aura_screen_shm_t), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    g_scr_shm = (aura_screen_shm_t *)p;
    g_scr_shm->magic = AURA_SCREEN_SHM_MAGIC;
    return g_scr_shm;
}

static void process_screen_h264(const unsigned char *data, size_t len, int hint_w, int hint_h) {
    if (!data || len == 0) return;

    pthread_mutex_lock(&g_daemon.scr_h264_lock);
    if (!g_daemon.scr_h264_ctx) {
        const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (codec) {
            AVCodecContext *ctx = avcodec_alloc_context3(codec);
            if (ctx) {
                ctx->flags |= AV_CODEC_FLAG_LOW_DELAY;
                ctx->flags2 |= AV_CODEC_FLAG2_FAST;
                ctx->has_b_frames = 0;
                ctx->thread_type = FF_THREAD_SLICE;
                ctx->thread_count = 4;
                if (avcodec_open2(ctx, codec, NULL) == 0) {
                    g_daemon.scr_h264_ctx = ctx;
                    g_daemon.scr_h264_pkt = av_packet_alloc();
                    g_daemon.scr_h264_frame = av_frame_alloc();
                } else {
                    avcodec_free_context(&ctx);
                }
            }
        }
    }
    if (!g_daemon.scr_h264_ctx || !g_daemon.scr_h264_pkt || !g_daemon.scr_h264_frame) {
        pthread_mutex_unlock(&g_daemon.scr_h264_lock);
        return;
    }

    av_packet_unref(g_daemon.scr_h264_pkt);
    if (av_new_packet(g_daemon.scr_h264_pkt, (int)len) != 0) {
        pthread_mutex_unlock(&g_daemon.scr_h264_lock);
        return;
    }
    memcpy(g_daemon.scr_h264_pkt->data, data, len);

    bool decoded_any = false;
    int out_w = hint_w > 0 ? hint_w : 540;
    int out_h = hint_h > 0 ? hint_h : 960;

    if (avcodec_send_packet(g_daemon.scr_h264_ctx, g_daemon.scr_h264_pkt) == 0) {
        while (avcodec_receive_frame(g_daemon.scr_h264_ctx, g_daemon.scr_h264_frame) == 0) {
            AVFrame *fr = g_daemon.scr_h264_frame;
            int fw = fr->width;
            int fh = fr->height;
            if (fw <= 0 || fh <= 0) continue;
            out_w = fw;
            out_h = fh;

            if (!g_daemon.scr_h264_sws ||
                g_daemon.scr_h264_sws_w != fw || g_daemon.scr_h264_sws_h != fh ||
                g_daemon.scr_h264_sws_fmt != fr->format) {
                if (g_daemon.scr_h264_sws) sws_freeContext(g_daemon.scr_h264_sws);
                g_daemon.scr_h264_sws = sws_getContext(
                    fw, fh, (enum AVPixelFormat)fr->format,
                    fw, fh, AV_PIX_FMT_RGBA,
                    SWS_FAST_BILINEAR, NULL, NULL, NULL);
                g_daemon.scr_h264_sws_w = fw;
                g_daemon.scr_h264_sws_h = fh;
                g_daemon.scr_h264_sws_fmt = fr->format;
            }
            size_t need = (size_t)fw * (size_t)fh * 4;
            aura_screen_shm_t *shm = ensure_screen_shm();
            if (g_daemon.scr_h264_sws && shm && need <= AURA_SCREEN_MAX_BYTES) {
                uint32_t next_slot = (__atomic_load_n(&shm->active_slot, __ATOMIC_RELAXED) ^ 1u) & 1u;
                uint8_t *dst_planes[4] = { shm->slots[next_slot], NULL, NULL, NULL };
                int dst_stride[4] = { fw * 4, 0, 0, 0 };
                sws_scale(g_daemon.scr_h264_sws,
                          (const uint8_t *const *)fr->data, fr->linesize,
                          0, fh, dst_planes, dst_stride);
                __atomic_store_n(&shm->width, (uint32_t)fw, __ATOMIC_RELAXED);
                __atomic_store_n(&shm->height, (uint32_t)fh, __ATOMIC_RELAXED);
                __atomic_store_n(&shm->active_slot, next_slot, __ATOMIC_RELEASE);
                __atomic_fetch_add(&shm->seq, 1u, __ATOMIC_RELEASE);
                decoded_any = true;
            }
        }
    }
    pthread_mutex_unlock(&g_daemon.scr_h264_lock);

    if (!decoded_any) return;

    double now = now_sec();
    pthread_mutex_lock(&g_daemon.lock);
    bool was_active = g_daemon.scr_active;
    g_daemon.scr_active = true;
    g_daemon.scr_width = out_w;
    g_daemon.scr_height = out_h;
    g_daemon.scr_last_frame_ts = now;
    g_daemon.scr_frame_seq++;
    g_daemon.scr_fps_count++;
    if (now - g_daemon.scr_fps_ts >= 1.0) {
        g_daemon.scr_fps = g_daemon.scr_fps_count / (now - g_daemon.scr_fps_ts);
        g_daemon.scr_fps_count = 0;
        g_daemon.scr_fps_ts = now;
    }
    long long seq = g_daemon.scr_frame_seq;
    static double last_scr_state_ts = 0.0;
    bool need_state = (!was_active || seq == 1 || (now - last_scr_state_ts) >= 0.45);
    if (need_state) last_scr_state_ts = now;
    pthread_mutex_unlock(&g_daemon.lock);

    if (need_state) write_state_file();

    if (!was_active) {
        char exe[512] = {0};
        ssize_t n = readlink("/proc/self/exe", exe, sizeof(exe) - 1);
        if (n > 0) {
            exe[n] = '\0';
            char *del = strstr(exe, " (deleted)");
            if (del) *del = '\0';
        }
        if (!exe[0] || access(exe, X_OK) != 0) {
            snprintf(exe, sizeof(exe), "/usr/local/bin/aura_connect");
        }
        pid_t pid = fork();
        if (pid == 0) {
            setsid();
            pid_t pid2 = fork();
            if (pid2 == 0) {
                int devnull = open("/dev/null", O_RDWR);
                if (devnull >= 0) {
                    dup2(devnull, STDIN_FILENO);
                    dup2(devnull, STDOUT_FILENO);
                    dup2(devnull, STDERR_FILENO);
                    close(devnull);
                }
                execl(exe, exe, "--screen-mirror", (char *)NULL);
                _exit(127);
            }
            _exit(0);
        } else if (pid > 0) {
            int st_wait = 0;
            waitpid(pid, &st_wait, 0);
        }
    }
}

static void notify_aurade_shared_file(const char *path) {
    if (!path || !path[0] || !g_daemon.home_dir[0]) return;
    char sync_dir[600], tmp_p[640], dst_p[640];
    snprintf(sync_dir, sizeof(sync_dir), "%s/.cache/aurade/clip_sync", g_daemon.home_dir);
    mkdir_p(sync_dir);
    snprintf(tmp_p, sizeof(tmp_p), "%s/.from_phone_file.tmp", sync_dir);
    snprintf(dst_p, sizeof(dst_p), "%s/from_phone_file.txt", sync_dir);
    int fd = open(tmp_p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t len = strlen(path);
    ssize_t w = write(fd, path, len);
    (void)w;
    w = write(fd, "\n", 1);
    (void)w;
    close(fd);
    rename(tmp_p, dst_p);
}

static void handle_control_message(struct json_object *msg, const char *addr_ip,
                                   int tcp_fd, int udp_fd, const struct sockaddr_in *udp_peer) {
    if (!g_daemon.enabled || !msg) return;
    struct json_object *v = NULL;
    if (!json_object_object_get_ex(msg, "type", &v)) return;
    const char *mtype = json_object_get_string(v);
    if (!mtype) return;

    /* Cross Mouse <-> Trackpad Recursion Paradox Guard */
    static int s_paradox_count = 0;
    static uint64_t s_paradox_lockout_until_ms = 0;
    static bool s_paradox_permanent_guard = false;
    static uint64_t s_paradox_last_event_ms = 0;
    static uint64_t s_paradox_last_notif_ms = 0;

    /* Fast path for high-frequency mouse_move */
    if (strcmp(mtype, "mouse_move") == 0) {
        if (g_daemon.mouse_enabled) {
            struct timespec pts;
            clock_gettime(CLOCK_MONOTONIC, &pts);
            uint64_t now_ms = (uint64_t)pts.tv_sec * 1000ULL + (uint64_t)(pts.tv_nsec / 1000000LL);
            if (now_ms < s_paradox_lockout_until_ms) return;
            if (g_daemon.cm_cursor_on_phone && s_paradox_permanent_guard) return;
            double dx = 0.0, dy = 0.0;
            if (json_object_object_get_ex(msg, "dx", &v)) dx = json_object_get_double(v);
            if (json_object_object_get_ex(msg, "dy", &v)) dy = json_object_get_double(v);
            uinput_move(&g_daemon.uinput, dx, dy, g_daemon.pointer_speed);
        }
        return;
    }

    if (strcmp(mtype, "mouse_click") == 0) {
        if (g_daemon.mouse_enabled) {
            const char *btn = "left", *act = "click";
            if (json_object_object_get_ex(msg, "button", &v)) btn = json_object_get_string(v);
            if (json_object_object_get_ex(msg, "action", &v)) act = json_object_get_string(v);

            struct timespec pts;
            clock_gettime(CLOCK_MONOTONIC, &pts);
            uint64_t now_ms = (uint64_t)pts.tv_sec * 1000ULL + (uint64_t)(pts.tv_nsec / 1000000LL);

            if (now_ms < s_paradox_lockout_until_ms) {
                if ((!act || strcmp(act, "up") != 0) && now_ms - s_paradox_last_notif_ms >= 3500) {
                    s_paradox_last_notif_ms = now_ms;
                    int rem = (int)((s_paradox_lockout_until_ms - now_ms + 999) / 1000);
                    char body[160];
                    snprintf(body, sizeof(body),
                             "Touchpad is still in timeout (%ds left). Think about what you've done.", rem);
                    notify_desktop("🔒 Touchpad Grounded", body, "dialog-error");
                }
                return;
            }

            if (g_daemon.cm_cursor_on_phone) {
                if (act && strcmp(act, "up") == 0) return;
                if (s_paradox_permanent_guard) {
                    if (now_ms - s_paradox_last_notif_ms >= 3500) {
                        s_paradox_last_notif_ms = now_ms;
                        notify_desktop("😒 Touchpad Locked (Cross Mouse)",
                                       "Are you proud of what you've done?", "dialog-warning");
                    }
                    return;
                }
                if (now_ms - s_paradox_last_event_ms < 400) return;
                s_paradox_last_event_ms = now_ms;
                s_paradox_count++;

                static const char *const ROAST_TITLES[9] = {
                    "🌀 Reality Glitch Prevented (1/10)",
                    "🤨 Seriously, Phone? (2/10)",
                    "😠 Knock It Off! (3/10)",
                    "🤬 Are You Kidding Me?! (4/10)",
                    "🔥 /dev/uinput Is Screaming (5/10)",
                    "💀 Stop It, Get Some Help (6/10)",
                    "😤 Pocket Rectangle, Listen Here (7/10)",
                    "🚨 Recursion Police Alert (8/10)",
                    "💣 FINAL WARNING (9/10)"
                };
                static const char *const ROAST_BODIES[9] = {
                    "Did you just try to click your PC from your phone using your PC's own mouse?!",
                    "Hey phone, stop clicking me back with my own cursor.",
                    "Bro, I am literally controlling YOU right now. Stop clicking the trackpad!",
                    "Listen here you little touchscreen, ONE MORE recursive click and we're gonna have problems.",
                    "Do you want a black hole in /dev/uinput?! Because this is how you get one.",
                    "Phone! I swear to Linus Torvalds I will revoke your touchpad privileges.",
                    "7 times?! You're really testing my patience, glowing brick.",
                    "Two more recursive clicks and I'm putting the touchpad in timeout.",
                    "I'm warning you. One more click and the touchpad is grounded for 60 seconds."
                };

                if (s_paradox_count < 10) {
                    notify_desktop(ROAST_TITLES[s_paradox_count - 1],
                                   ROAST_BODIES[s_paradox_count - 1], "dialog-warning");
                } else {
                    s_paradox_lockout_until_ms = now_ms + 60000ULL;
                    s_paradox_permanent_guard = true;
                    s_paradox_last_notif_ms = now_ms;
                    notify_desktop("🔒 Touchpad Grounded for 60s (10/10)",
                                   "That's it! Touchpad is locked for 1 minute. After this, it stays locked in Cross Mouse.",
                                   "dialog-error");
                }
                return;
            }

            uinput_click(&g_daemon.uinput, btn, act);
        }
        return;
    }

    if (strcmp(mtype, "mouse_scroll") == 0) {
        if (g_daemon.mouse_enabled) {
            struct timespec pts;
            clock_gettime(CLOCK_MONOTONIC, &pts);
            uint64_t now_ms = (uint64_t)pts.tv_sec * 1000ULL + (uint64_t)(pts.tv_nsec / 1000000LL);
            if (now_ms < s_paradox_lockout_until_ms) return;
            if (g_daemon.cm_cursor_on_phone && s_paradox_permanent_guard) return;
            double dx = 0.0, dy = 0.0;
            if (json_object_object_get_ex(msg, "dx", &v)) dx = json_object_get_double(v);
            if (json_object_object_get_ex(msg, "dy", &v)) dy = json_object_get_double(v);
            uinput_scroll(&g_daemon.uinput, dx, dy, g_daemon.invert_scroll);
        }
        return;
    }

    if (strcmp(mtype, "key_input") == 0) {
        if (g_daemon.mouse_enabled) {
            if (json_object_object_get_ex(msg, "key", &v) && json_object_get_string(v)) {
                uinput_press_key(&g_daemon.uinput, json_object_get_string(v));
            }
            if (json_object_object_get_ex(msg, "text", &v) && json_object_get_string(v)) {
                uinput_type_text(&g_daemon.uinput, json_object_get_string(v));
            }
        }
        return;
    }

    if (strcmp(mtype, "trackpad_gesture") == 0) {
        if (g_daemon.mouse_enabled && json_object_object_get_ex(msg, "gesture", &v)) {
            trigger_trackpad_gesture(json_object_get_string(v));
        }
        return;
    }

    if (strcmp(mtype, "phone_media") == 0) {
        struct json_object *v = NULL;
        bool active = json_object_object_get_ex(msg, "active", &v) && json_object_get_boolean(v);
        bool playing = json_object_object_get_ex(msg, "playing", &v) && json_object_get_boolean(v);
        const char *dname = (json_object_object_get_ex(msg, "device_name", &v) && json_object_get_string(v))
                            ? json_object_get_string(v) : "Phone";
        const char *title = (json_object_object_get_ex(msg, "title", &v) && json_object_get_string(v))
                            ? json_object_get_string(v) : "";
        const char *artist = (json_object_object_get_ex(msg, "artist", &v) && json_object_get_string(v))
                             ? json_object_get_string(v) : "";
        int64_t dur = json_object_object_get_ex(msg, "duration_ms", &v) ? json_object_get_int64(v) : 0;
        int64_t pos = json_object_object_get_ex(msg, "position_ms", &v) ? json_object_get_int64(v) : 0;
        bool clear_art = json_object_object_get_ex(msg, "clear_art", &v) && json_object_get_boolean(v);
        const char *art_b64 = (json_object_object_get_ex(msg, "art_b64", &v) && json_object_get_string(v))
                              ? json_object_get_string(v) : NULL;

        char new_art_path[512] = "";
        bool updated_art = false;
        if (active && art_b64 && art_b64[0]) {
            gsize out_len = 0;
            guchar *raw = g_base64_decode(art_b64, &out_len);
            if (raw && out_len > 32 && out_len < 512 * 1024) {
                char art_p[512], tmp_p[540];
                snprintf(art_p, sizeof(art_p), "/tmp/aurade-connect-%d/phone_art.jpg", (int)getuid());
                snprintf(tmp_p, sizeof(tmp_p), "%s.tmp", art_p);
                FILE *fp = fopen(tmp_p, "wb");
                if (fp) {
                    fwrite(raw, 1, out_len, fp);
                    fclose(fp);
                    rename(tmp_p, art_p);
                    snprintf(new_art_path, sizeof(new_art_path), "%s", art_p);
                    updated_art = true;
                }
            }
            if (raw) g_free(raw);
        }

        pthread_mutex_lock(&g_daemon.lock);
        g_daemon.pm_active = active;
        g_daemon.pm_playing = playing;
        snprintf(g_daemon.pm_device_name, sizeof(g_daemon.pm_device_name), "%s", dname);
        snprintf(g_daemon.pm_title, sizeof(g_daemon.pm_title), "%s", title);
        snprintf(g_daemon.pm_artist, sizeof(g_daemon.pm_artist), "%s", artist);
        g_daemon.pm_duration_ms = dur;
        g_daemon.pm_position_ms = pos;
        g_daemon.pm_updated_ts = now_sec();
        if (updated_art) {
            snprintf(g_daemon.pm_art_path, sizeof(g_daemon.pm_art_path), "%s", new_art_path);
            g_daemon.pm_art_seq++;
        } else if (!active || clear_art) {
            g_daemon.pm_art_path[0] = '\0';
        }
        pthread_mutex_unlock(&g_daemon.lock);
        write_state_file();
        return;
    }

    if (strcmp(mtype, "discover") == 0 || strcmp(mtype, "hello") == 0 ||
        strcmp(mtype, "ping") == 0 || strcmp(mtype, "status") == 0) {
        char did[128];
        register_device(msg, addr_ip, tcp_fd, did, sizeof(did));
        struct json_object *ident = build_identity_packet();
        if (udp_fd >= 0 && udp_peer) {
            const char *s = json_object_to_json_string_ext(ident, JSON_C_TO_STRING_PLAIN);
            sendto(udp_fd, s, strlen(s), 0, (const struct sockaddr *)udp_peer, sizeof(*udp_peer));
        }
        if (tcp_fd >= 0) {
            send_to_device(did, ident);
            if (strcmp(mtype, "hello") == 0) {
                struct json_object *cl = json_object_new_object();
                json_object_object_add(cl, "type", json_object_new_string("commands_list"));
                pthread_mutex_lock(&g_daemon.lock);
                if (g_daemon.commands_arr)
                    json_object_object_add(cl, "commands", json_object_get(g_daemon.commands_arr));
                pthread_mutex_unlock(&g_daemon.lock);
                send_to_device(did, cl);
                json_object_put(cl);
            }
        }
        json_object_put(ident);
        return;
    }

    if (strcmp(mtype, "get_commands") == 0) {
        char did[128];
        register_device(msg, addr_ip, tcp_fd, did, sizeof(did));
        struct json_object *cl = json_object_new_object();
        json_object_object_add(cl, "type", json_object_new_string("commands_list"));
        pthread_mutex_lock(&g_daemon.lock);
        if (g_daemon.commands_arr)
            json_object_object_add(cl, "commands", json_object_get(g_daemon.commands_arr));
        pthread_mutex_unlock(&g_daemon.lock);
        send_to_device(did, cl);
        json_object_put(cl);
        return;
    }

    if (strcmp(mtype, "run_command") == 0) {
        char did[128];
        register_device(msg, addr_ip, tcp_fd, did, sizeof(did));
        const char *cmd_id = "";
        const char *custom_cmd = "";
        if (json_object_object_get_ex(msg, "id", &v) && json_object_get_string(v))
            cmd_id = json_object_get_string(v);
        if (json_object_object_get_ex(msg, "custom_cmd", &v) && json_object_get_string(v))
            custom_cmd = json_object_get_string(v);

        exec_cmd_task_t *task = calloc(1, sizeof(*task));
        snprintf(task->did, sizeof(task->did), "%s", did);
        snprintf(task->cmd_id, sizeof(task->cmd_id), "%s", cmd_id);
        if (custom_cmd[0]) {
            snprintf(task->name, sizeof(task->name), "%s", custom_cmd);
            snprintf(task->shell_cmd, sizeof(task->shell_cmd), "%s", custom_cmd);
        } else {
            pthread_mutex_lock(&g_daemon.lock);
            int len = g_daemon.commands_arr ? (int)json_object_array_length(g_daemon.commands_arr) : 0;
            for (int i = 0; i < len; i++) {
                struct json_object *item = json_object_array_get_idx(g_daemon.commands_arr, i);
                struct json_object *iv = NULL;
                if (json_object_object_get_ex(item, "id", &iv) &&
                    strcmp(json_object_get_string(iv), cmd_id) == 0) {
                    if (json_object_object_get_ex(item, "cmd", &iv))
                        snprintf(task->shell_cmd, sizeof(task->shell_cmd), "%s", json_object_get_string(iv));
                    if (json_object_object_get_ex(item, "name", &iv))
                        snprintf(task->name, sizeof(task->name), "%s", json_object_get_string(iv));
                    break;
                }
            }
            pthread_mutex_unlock(&g_daemon.lock);
        }
        if (task->shell_cmd[0]) {
            pthread_t th;
            pthread_create(&th, NULL, exec_command_worker, task);
            pthread_detach(th);
        } else {
            free(task);
        }
        return;
    }

    if (strcmp(mtype, "camera_frame") == 0) {
        if ((json_object_object_get_ex(msg, "b64", &v) ||
             json_object_object_get_ex(msg, "data", &v)) && json_object_get_string(v)) {
            gsize out_len = 0;
            guchar *raw = g_base64_decode(json_object_get_string(v), &out_len);
            if (raw && out_len > 0) {
                char did[128];
                snprintf(did, sizeof(did), "android-%s", addr_ip);
                const char *dname = "Android Phone", *facing = "back";
                bool torch = false;
                int w = 640, h = 480;
                if (json_object_object_get_ex(msg, "device_id", &v) && json_object_get_string(v))
                    snprintf(did, sizeof(did), "%s", json_object_get_string(v));
                if (json_object_object_get_ex(msg, "device_name", &v) && json_object_get_string(v))
                    dname = json_object_get_string(v);
                if (json_object_object_get_ex(msg, "facing", &v) && json_object_get_string(v))
                    facing = json_object_get_string(v);
                if (json_object_object_get_ex(msg, "torch", &v))
                    torch = json_object_get_boolean(v);
                if (json_object_object_get_ex(msg, "width", &v))
                    w = json_object_get_int(v);
                if (json_object_object_get_ex(msg, "height", &v))
                    h = json_object_get_int(v);
                process_camera_jpeg(raw, out_len, did, dname, facing, torch, w, h);
            }
            g_free(raw);
        }
        return;
    }

    if (strcmp(mtype, "clipboard") == 0) {
        if (json_object_object_get_ex(msg, "text", &v) && json_object_get_string(v)) {
            const char *txt = json_object_get_string(v);
            size_t tlen = strlen(txt);
            if (tlen > 0 && tlen <= 65536) {
                char sync_dir[600], tmp_p[640], dst_p[640];
                snprintf(sync_dir, sizeof(sync_dir), "%s/.cache/aurade/clip_sync", g_daemon.home_dir);
                mkdir_p(sync_dir);
                snprintf(tmp_p, sizeof(tmp_p), "%s/.from_phone.tmp", sync_dir);
                snprintf(dst_p, sizeof(dst_p), "%s/from_phone.txt", sync_dir);
                int fd = open(tmp_p, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                if (fd >= 0) {
                    size_t off = 0;
                    while (off < tlen) {
                        ssize_t w = write(fd, txt + off, tlen - off);
                        if (w > 0) off += (size_t)w;
                        else if (w < 0 && errno == EINTR) continue;
                        else break;
                    }
                    close(fd);
                    rename(tmp_p, dst_p);
                }
                printf("[AuraConnect] Synced clipboard from phone (%zu bytes)\n", tlen);
                fflush(stdout);
            }
        }
        return;
    }

    if (strcmp(mtype, "file_start") == 0) {
        const char *fn = "received_file";
        const char *dname = "Android Phone";
        if (json_object_object_get_ex(msg, "filename", &v) && json_object_get_string(v))
            fn = json_object_get_string(v);
        if (json_object_object_get_ex(msg, "device_name", &v) && json_object_get_string(v))
            dname = json_object_get_string(v);
        const char *base = strrchr(fn, '/');
        base = base ? base + 1 : fn;
        if (!base[0]) base = "received_file";

        pthread_mutex_lock(&g_daemon.lock);
        if (g_daemon.bt_rx_fp) {
            fclose(g_daemon.bt_rx_fp);
            g_daemon.bt_rx_fp = NULL;
        }
        if (g_daemon.bt_rx_zlib) {
            inflateEnd(&g_daemon.bt_rx_zst);
            g_daemon.bt_rx_zlib = false;
        }
        mkdir_p(g_daemon.download_dir);
        snprintf(g_daemon.bt_rx_name, sizeof(g_daemon.bt_rx_name), "%s", base);
        snprintf(g_daemon.bt_rx_dev, sizeof(g_daemon.bt_rx_dev), "%s", dname);
        snprintf(g_daemon.bt_rx_path, sizeof(g_daemon.bt_rx_path), "%s/%s", g_daemon.download_dir, base);
        if (access(g_daemon.bt_rx_path, F_OK) == 0) {
            snprintf(g_daemon.bt_rx_path, sizeof(g_daemon.bt_rx_path), "%s/%ld_%s",
                     g_daemon.download_dir, (long)time(NULL), base);
        }
        g_daemon.bt_rx_fp = fopen(g_daemon.bt_rx_path, "wb");
        g_daemon.bt_rx_bytes = 0;
        if (json_object_object_get_ex(msg, "compress", &v) && json_object_get_string(v) &&
            strcmp(json_object_get_string(v), "zlib") == 0) {
            memset(&g_daemon.bt_rx_zst, 0, sizeof(g_daemon.bt_rx_zst));
            g_daemon.bt_rx_zlib = (inflateInit(&g_daemon.bt_rx_zst) == Z_OK);
        }
        pthread_mutex_unlock(&g_daemon.lock);
        return;
    }

    if (strcmp(mtype, "file_chunk") == 0) {
        if (json_object_object_get_ex(msg, "b64", &v) && json_object_get_string(v)) {
            gsize out_len = 0;
            guchar *raw = g_base64_decode(json_object_get_string(v), &out_len);
            if (raw && out_len > 0) {
                pthread_mutex_lock(&g_daemon.lock);
                if (g_daemon.bt_rx_fp) {
                    fwrite(raw, 1, out_len, g_daemon.bt_rx_fp);
                    g_daemon.bt_rx_bytes += (long long)out_len;
                }
                pthread_mutex_unlock(&g_daemon.lock);
            }
            g_free(raw);
        }
        return;
    }

    if (strcmp(mtype, "file_end") == 0) {
        char fname[256] = "received_file", dname[128] = "Android Phone", dest[512] = "";
        long long received = 0;
        bool ok = false;

        pthread_mutex_lock(&g_daemon.lock);
        if (g_daemon.bt_rx_zlib) {
            inflateEnd(&g_daemon.bt_rx_zst);
            g_daemon.bt_rx_zlib = false;
        }
        if (g_daemon.bt_rx_fp) {
            fclose(g_daemon.bt_rx_fp);
            g_daemon.bt_rx_fp = NULL;
            ok = true;
        }
        snprintf(fname, sizeof(fname), "%s", g_daemon.bt_rx_name);
        snprintf(dname, sizeof(dname), "%s", g_daemon.bt_rx_dev);
        snprintf(dest, sizeof(dest), "%s", g_daemon.bt_rx_path);
        received = g_daemon.bt_rx_bytes;

        if (ok) {
            if (g_daemon.transfer_count >= MAX_TRANSFERS) {
                memmove(&g_daemon.transfers[0], &g_daemon.transfers[1],
                        (MAX_TRANSFERS - 1) * sizeof(transfer_entry_t));
                g_daemon.transfer_count = MAX_TRANSFERS - 1;
            }
            transfer_entry_t *tr = &g_daemon.transfers[g_daemon.transfer_count++];
            snprintf(tr->id, sizeof(tr->id), "%08x", (unsigned)time(NULL));
            snprintf(tr->filename, sizeof(tr->filename), "%s", fname);
            tr->size = received;
            snprintf(tr->direction, sizeof(tr->direction), "incoming");
            snprintf(tr->status, sizeof(tr->status), "completed");
            snprintf(tr->path, sizeof(tr->path), "%s", dest);
            snprintf(tr->device_name, sizeof(tr->device_name), "%s", dname);
            format_hms(tr->timestamp, sizeof(tr->timestamp));
            tr->progress = 100;
        }
        pthread_mutex_unlock(&g_daemon.lock);

        if (ok) {
            char nbody[384];
            snprintf(nbody, sizeof(nbody), "Received '%s' (%lld KB) via Bluetooth",
                     fname, received / 1024);
            notify_desktop("AirDrop", nbody, "folder-download");
            notify_aurade_shared_file(dest);
            write_state_file();
        }
        return;
    }

    if (strcmp(mtype, "camera_stopped") == 0) {
        pthread_mutex_lock(&g_daemon.lock);
        g_daemon.cam_active = false;
        g_daemon.cam_fps = 0.0;
        pthread_mutex_unlock(&g_daemon.lock);
        write_state_file();
        return;
    }

    if (strcmp(mtype, "screen_stopped") == 0) {
        pthread_mutex_lock(&g_daemon.lock);
        g_daemon.scr_active = false;
        g_daemon.scr_fps = 0.0;
        pthread_mutex_unlock(&g_daemon.lock);
        write_state_file();
        return;
    }
}

/* ------------------------------------------------------------------------- */
/* UDP Server & Broadcaster (Port 53317)                                     */
/* ------------------------------------------------------------------------- */

static void *udp_broadcaster_thread(void *arg) {
    (void)arg;
    while (g_daemon.running) {
        sleep(3);
        if (!g_daemon.enabled || g_daemon.udp_sock < 0) continue;
        struct json_object *ident = build_identity_packet();
        const char *s = json_object_to_json_string_ext(ident, JSON_C_TO_STRING_PLAIN);
        size_t slen = strlen(s);

        char ips[MAX_IPS][64], bcasts[MAX_IPS][64];
        int nip = get_local_ips(ips, bcasts, MAX_IPS);

        struct sockaddr_in dst;
        memset(&dst, 0, sizeof(dst));
        dst.sin_family = AF_INET;
        dst.sin_port = htons(UDP_PORT);
        inet_pton(AF_INET, "255.255.255.255", &dst.sin_addr);
        sendto(g_daemon.udp_sock, s, slen, 0, (struct sockaddr *)&dst, sizeof(dst));

        for (int i = 0; i < nip; i++) {
            if (strcmp(bcasts[i], "255.255.255.255") == 0) continue;
            inet_pton(AF_INET, bcasts[i], &dst.sin_addr);
            sendto(g_daemon.udp_sock, s, slen, 0, (struct sockaddr *)&dst, sizeof(dst));
        }
        json_object_put(ident);
    }
    return NULL;
}

static void *udp_server_thread(void *arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return NULL;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &yes, sizeof(yes));
    int rcvbuf = 1024 * 1024;
    setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));

    struct sockaddr_in bind_addr;
    memset(&bind_addr, 0, sizeof(bind_addr));
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(UDP_PORT);
    bind_addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(fd, (struct sockaddr *)&bind_addr, sizeof(bind_addr)) < 0) {
        fprintf(stderr, "[AuraConnect] UDP bind failed: %s\n", strerror(errno));
        close(fd);
        return NULL;
    }
    g_daemon.udp_sock = fd;
    printf("[AuraConnect] UDP discovery & trackpad listening on 0.0.0.0:%d\n", UDP_PORT);
    fflush(stdout);

    pthread_t bcast_th;
    pthread_create(&bcast_th, NULL, udp_broadcaster_thread, NULL);
    pthread_detach(bcast_th);

    char buf[65536];
    while (g_daemon.running) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr *)&peer, &plen);
        if (n <= 0) continue;
        if (n == 5 && ((uint8_t)buf[0] == 0x01 || (uint8_t)buf[0] == 0x02)) {
            if (g_daemon.mouse_enabled) {
                int16_t dx_q = (int16_t)(((uint16_t)(uint8_t)buf[1] << 8) | (uint8_t)buf[2]);
                int16_t dy_q = (int16_t)(((uint16_t)(uint8_t)buf[3] << 8) | (uint8_t)buf[4]);
                if ((uint8_t)buf[0] == 0x01) {
                    uinput_move(&g_daemon.uinput, dx_q / 16.0, dy_q / 16.0, g_daemon.pointer_speed);
                } else {
                    uinput_scroll(&g_daemon.uinput, dx_q / 16.0, dy_q / 16.0, g_daemon.invert_scroll);
                }
            }
            continue;
        }
        buf[n] = '\0';
        char ip[64];
        inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));
        struct json_object *msg = json_tokener_parse(buf);
        if (msg) {
            handle_control_message(msg, ip, -1, fd, &peer);
            json_object_put(msg);
        }
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* TCP & Bluetooth RFCOMM Client Reader                                      */
/* ------------------------------------------------------------------------- */

typedef struct {
    int fd;
    char addr_str[64];
} client_conn_t;

static void *client_reader_thread(void *arg) {
    client_conn_t *c = (client_conn_t *)arg;
    int fd = c->fd;
    char addr_str[64];
    snprintf(addr_str, sizeof(addr_str), "%s", c->addr_str);
    free(c);

    if (strncmp(addr_str, BT_PREFIX, strlen(BT_PREFIX)) != 0) {
        int yes = 1;
        setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &yes, sizeof(yes));
        setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &yes, sizeof(yes));
    }

    size_t cap = 65536;
    char *buf = malloc(cap);
    size_t used = 0;

    while (g_daemon.running && buf) {
        if (used + 4096 >= cap) {
            if (cap >= 4 * 1024 * 1024) { used = 0; continue; }
            cap *= 2;
            char *nb = realloc(buf, cap);
            if (!nb) break;
            buf = nb;
        }
        ssize_t n = recv(fd, buf + used, cap - used - 1, 0);
        if (n <= 0) {
            fprintf(stderr, "[AuraConnect] client_reader_thread(%s) recv=%zd errno=%d (%s)\n",
                    addr_str, n, errno, strerror(errno));
            fflush(stderr);
            break;
        }
        used += (size_t)n;
        buf[used] = '\0';

        char *start = buf;
        size_t rem = used;
        while (rem > 0) {
            uint8_t first = (uint8_t)start[0];
            if (first == 0x01 || first == 0x02) {
                if (rem < 5) break;
                if (g_daemon.mouse_enabled) {
                    int16_t dx_q = (int16_t)(((uint16_t)(uint8_t)start[1] << 8) | (uint8_t)start[2]);
                    int16_t dy_q = (int16_t)(((uint16_t)(uint8_t)start[3] << 8) | (uint8_t)start[4]);
                    if (first == 0x01) {
                        uinput_move(&g_daemon.uinput, dx_q / 16.0, dy_q / 16.0, g_daemon.pointer_speed);
                    } else {
                        uinput_scroll(&g_daemon.uinput, dx_q / 16.0, dy_q / 16.0, g_daemon.invert_scroll);
                    }
                }
                start += 5;
                rem -= 5;
                continue;
            }
            if (first == 0x06) {
                if (rem < 5) break;
                uint32_t clen = ((uint32_t)(uint8_t)start[1] << 24) |
                                ((uint32_t)(uint8_t)start[2] << 16) |
                                ((uint32_t)(uint8_t)start[3] << 8)  |
                                ((uint32_t)(uint8_t)start[4]);
                if (clen == 0 || clen > 2 * 1024 * 1024) {
                    start += 1;
                    rem -= 1;
                    continue;
                }
                if (rem < 5 + (size_t)clen) break;
                pthread_mutex_lock(&g_daemon.lock);
                if (g_daemon.bt_rx_fp) {
                    if (g_daemon.bt_rx_zlib) {
                        uint8_t out_buf[65536];
                        g_daemon.bt_rx_zst.next_in = (Bytef *)(start + 5);
                        g_daemon.bt_rx_zst.avail_in = (uInt)clen;
                        while (g_daemon.bt_rx_zst.avail_in > 0) {
                            g_daemon.bt_rx_zst.next_out = out_buf;
                            g_daemon.bt_rx_zst.avail_out = sizeof(out_buf);
                            int zret = inflate(&g_daemon.bt_rx_zst, Z_NO_FLUSH);
                            size_t have = sizeof(out_buf) - g_daemon.bt_rx_zst.avail_out;
                            if (have > 0) {
                                fwrite(out_buf, 1, have, g_daemon.bt_rx_fp);
                                g_daemon.bt_rx_bytes += (long long)have;
                            }
                            if (zret == Z_STREAM_END || zret < 0) break;
                        }
                    } else {
                        fwrite(start + 5, 1, (size_t)clen, g_daemon.bt_rx_fp);
                        g_daemon.bt_rx_bytes += (long long)clen;
                    }
                }
                pthread_mutex_unlock(&g_daemon.lock);
                start += 5 + (size_t)clen;
                rem -= 5 + (size_t)clen;
                continue;
            }
            if (first == 0x03 || first == 0x04 || first == 0x05) {
                if (rem < 9) break;
                uint32_t jlen = ((uint32_t)(uint8_t)start[1] << 24) |
                                ((uint32_t)(uint8_t)start[2] << 16) |
                                ((uint32_t)(uint8_t)start[3] << 8)  |
                                ((uint32_t)(uint8_t)start[4]);
                uint16_t cw = (uint16_t)(((uint16_t)(uint8_t)start[5] << 8) | (uint8_t)start[6]);
                uint16_t ch = (uint16_t)(((uint16_t)(uint8_t)start[7] << 8) | (uint8_t)start[8]);
                if (jlen == 0 || jlen > 2 * 1024 * 1024) {
                    start += 1;
                    rem -= 1;
                    continue;
                }
                if (rem < 9 + (size_t)jlen) break;
                if (first == 0x05) {
                    process_screen_h264((const unsigned char *)(start + 9), (size_t)jlen, cw, ch);
                } else if (first == 0x04) {
                    process_camera_h264((const unsigned char *)(start + 9), (size_t)jlen,
                                        addr_str, "Android Phone", cw, ch);
                } else {
                    process_camera_jpeg((const unsigned char *)(start + 9), (size_t)jlen,
                                        addr_str, "Android Phone", "back", false, cw, ch);
                }
                start += 9 + (size_t)jlen;
                rem -= 9 + (size_t)jlen;
                continue;
            }
            char *nl = memchr(start, '\n', rem);
            if (!nl) break;
            *nl = '\0';
            if (nl > start) {
                struct json_object *msg = json_tokener_parse(start);
                if (msg) {
                    handle_control_message(msg, addr_str, fd, -1, NULL);
                    json_object_put(msg);
                }
            }
            rem -= (size_t)((nl + 1) - start);
            start = nl + 1;
        }
        if (rem > 0 && start != buf) memmove(buf, start, rem);
        used = rem;
    }

    free(buf);
    pthread_mutex_lock(&g_daemon.lock);
    for (int i = 0; i < g_daemon.device_count; i++) {
        if (g_daemon.devices[i].sock_fd == fd) {
            g_daemon.devices[i].sock_fd = -1;
        }
    }
    pthread_mutex_unlock(&g_daemon.lock);
    close(fd);
    write_state_file();
    return NULL;
}

static void *tcp_server_thread(void *arg) {
    (void)arg;
    int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) return NULL;
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(TCP_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(srv, 16) < 0) {
        fprintf(stderr, "[AuraConnect] TCP bind/listen failed: %s\n", strerror(errno));
        close(srv);
        return NULL;
    }
    printf("[AuraConnect] TCP control server listening on 0.0.0.0:%d\n", TCP_PORT);
    fflush(stdout);

    while (g_daemon.running) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int fd = accept(srv, (struct sockaddr *)&peer, &plen);
        if (fd < 0) continue;
        client_conn_t *c = calloc(1, sizeof(*c));
        c->fd = fd;
        inet_ntop(AF_INET, &peer.sin_addr, c->addr_str, sizeof(c->addr_str));
        pthread_t th;
        pthread_create(&th, NULL, client_reader_thread, c);
        pthread_detach(th);
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* BlueZ RFCOMM Profile1 + Pairing Agent1 via GDBus                          */
/* ------------------------------------------------------------------------- */

static const gchar PROFILE_XML[] =
    "<node>"
    "  <interface name='org.bluez.Profile1'>"
    "    <method name='Release'/>"
    "    <method name='NewConnection'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='h' name='fd' direction='in'/>"
    "      <arg type='a{sv}' name='fd_properties' direction='in'/>"
    "    </method>"
    "    <method name='RequestDisconnection'>"
    "      <arg type='o' name='device' direction='in'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static const gchar AGENT_XML[] =
    "<node>"
    "  <interface name='org.bluez.Agent1'>"
    "    <method name='Release'/>"
    "    <method name='Cancel'/>"
    "    <method name='RequestConfirmation'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='u' name='passkey' direction='in'/>"
    "    </method>"
    "    <method name='RequestAuthorization'>"
    "      <arg type='o' name='device' direction='in'/>"
    "    </method>"
    "    <method name='AuthorizeService'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='s' name='uuid' direction='in'/>"
    "    </method>"
    "    <method name='DisplayPinCode'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='s' name='pincode' direction='in'/>"
    "    </method>"
    "    <method name='DisplayPasskey'>"
    "      <arg type='o' name='device' direction='in'/>"
    "      <arg type='u' name='passkey' direction='in'/>"
    "      <arg type='q' name='entered' direction='in'/>"
    "    </method>"
    "  </interface>"
    "</node>";

static void bt_addr_from_path(const char *path, char *out, size_t sz) {
    const char *p = strstr(path, "dev_");
    if (!p) { snprintf(out, sz, "%s", path); return; }
    p += 4;
    size_t i = 0;
    while (p[i] && i < sz - 1) {
        out[i] = (p[i] == '_') ? ':' : p[i];
        i++;
    }
    out[i] = '\0';
}

static void bt_device_label(GDBusConnection *bus, const char *dev_path, char *out, size_t sz) {
    char addr[64];
    bt_addr_from_path(dev_path, addr, sizeof(addr));
    GVariant *res = g_dbus_connection_call_sync(
        bus, "org.bluez", dev_path, "org.freedesktop.DBus.Properties", "Get",
        g_variant_new("(ss)", "org.bluez.Device1", "Alias"),
        G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
    if (res) {
        GVariant *inner = NULL;
        g_variant_get(res, "(v)", &inner);
        const char *alias = inner ? g_variant_get_string(inner, NULL) : NULL;
        if (alias && alias[0] && strcmp(alias, addr) != 0) {
            snprintf(out, sz, "%s (%s)", alias, addr);
        } else {
            snprintf(out, sz, "%s", addr);
        }
        if (inner) g_variant_unref(inner);
        g_variant_unref(res);
    } else {
        snprintf(out, sz, "%s", addr);
    }
}

static void bt_set_trusted(GDBusConnection *bus, const char *dev_path) {
    GVariant *res = g_dbus_connection_call_sync(
        bus, "org.bluez", dev_path, "org.freedesktop.DBus.Properties", "Set",
        g_variant_new("(ssv)", "org.bluez.Device1", "Trusted", g_variant_new_boolean(TRUE)),
        NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
    if (res) g_variant_unref(res);
}

static bool prompt_user_pair(const char *title, const char *body) {
    notify_desktop(title, body, "bluetooth");
    pid_t pid = fork();
    if (pid == 0) {
        execlp("zenity", "zenity", "--question",
               "--title", title, "--text", body,
               "--ok-label", "Pair", "--cancel-label", "Reject",
               "--width", "360", (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return false;
    pthread_mutex_lock(&g_daemon.dialog_lock);
    g_daemon.active_dialog_pid = pid;
    pthread_mutex_unlock(&g_daemon.dialog_lock);

    int status = 0;
    waitpid(pid, &status, 0);

    pthread_mutex_lock(&g_daemon.dialog_lock);
    if (g_daemon.active_dialog_pid == pid) g_daemon.active_dialog_pid = 0;
    pthread_mutex_unlock(&g_daemon.dialog_lock);
    return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

typedef struct {
    GDBusMethodInvocation *inv;
    char dev_path[256];
    char title[128];
    char body[384];
    bool trust;
} pair_prompt_task_t;

static void *pair_prompt_worker(void *arg) {
    pair_prompt_task_t *t = (pair_prompt_task_t *)arg;
    bool ok = prompt_user_pair(t->title, t->body);
    if (ok) {
        if (t->trust && g_daemon.sys_bus) bt_set_trusted(g_daemon.sys_bus, t->dev_path);
        g_dbus_method_invocation_return_value(t->inv, NULL);
    } else {
        g_dbus_method_invocation_return_dbus_error(
            t->inv, "org.bluez.Error.Rejected", "Rejected by user");
    }
    free(t);
    return NULL;
}

static void handle_profile_call(GDBusConnection *conn, const gchar *sender,
                                const gchar *obj_path, const gchar *iface,
                                const gchar *method, GVariant *params,
                                GDBusMethodInvocation *inv, gpointer user_data) {
    (void)conn; (void)sender; (void)obj_path; (void)iface; (void)user_data;
    if (strcmp(method, "NewConnection") == 0) {
        const gchar *dev_path = NULL;
        gint32 fd_idx = -1;
        GVariant *props = NULL;
        g_variant_get(params, "(&oh@a{sv})", &dev_path, &fd_idx, &props);
        if (props) g_variant_unref(props);

        GDBusMessage *msg = g_dbus_method_invocation_get_message(inv);
        GUnixFDList *fd_list = g_dbus_message_get_unix_fd_list(msg);
        int fd = -1;
        if (fd_list && fd_idx >= 0) {
            fd = g_unix_fd_list_get(fd_list, fd_idx, NULL);
        }
        if (fd >= 0) {
            int flags = fcntl(fd, F_GETFL, 0);
            if (flags >= 0 && (flags & O_NONBLOCK)) {
                fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
            }
            int sndbuf = 262144;
            int rcvbuf = 262144;
            setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &sndbuf, sizeof(sndbuf));
            setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcvbuf, sizeof(rcvbuf));
            client_conn_t *c = calloc(1, sizeof(*c));
            c->fd = fd;
            char mac[64];
            bt_addr_from_path(dev_path, mac, sizeof(mac));
            snprintf(c->addr_str, sizeof(c->addr_str), "%s%s", BT_PREFIX, mac);
            printf("[AuraConnect] Bluetooth RFCOMM connection from %s\n", c->addr_str);
            fflush(stdout);
            pthread_t th;
            pthread_create(&th, NULL, client_reader_thread, c);
            pthread_detach(th);
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    } else if (strcmp(method, "RequestDisconnection") == 0 || strcmp(method, "Release") == 0) {
        g_dbus_method_invocation_return_value(inv, NULL);
    }
}

static void handle_agent_call(GDBusConnection *conn, const gchar *sender,
                              const gchar *obj_path, const gchar *iface,
                              const gchar *method, GVariant *params,
                              GDBusMethodInvocation *inv, gpointer user_data) {
    (void)sender; (void)obj_path; (void)iface; (void)user_data;
    if (strcmp(method, "Release") == 0) {
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }
    if (strcmp(method, "Cancel") == 0) {
        pthread_mutex_lock(&g_daemon.dialog_lock);
        if (g_daemon.active_dialog_pid > 0) {
            kill(g_daemon.active_dialog_pid, SIGTERM);
            g_daemon.active_dialog_pid = 0;
        }
        pthread_mutex_unlock(&g_daemon.dialog_lock);
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }
    if (strcmp(method, "RequestConfirmation") == 0) {
        const gchar *dev = NULL;
        guint32 passkey = 0;
        g_variant_get(params, "(&ou)", &dev, &passkey);
        char label[128];
        bt_device_label(conn, dev, label, sizeof(label));
        pair_prompt_task_t *t = calloc(1, sizeof(*t));
        t->inv = inv;
        t->trust = true;
        snprintf(t->dev_path, sizeof(t->dev_path), "%s", dev);
        snprintf(t->title, sizeof(t->title), "Bluetooth Pairing Request");
        snprintf(t->body, sizeof(t->body),
                 "Device: %s\nPasskey: %06u\n\nAllow this device to pair?", label, passkey);
        pthread_t th;
        pthread_create(&th, NULL, pair_prompt_worker, t);
        pthread_detach(th);
        return;
    }
    if (strcmp(method, "RequestAuthorization") == 0) {
        const gchar *dev = NULL;
        g_variant_get(params, "(&o)", &dev);
        char label[128];
        bt_device_label(conn, dev, label, sizeof(label));
        pair_prompt_task_t *t = calloc(1, sizeof(*t));
        t->inv = inv;
        t->trust = true;
        snprintf(t->dev_path, sizeof(t->dev_path), "%s", dev);
        snprintf(t->title, sizeof(t->title), "Bluetooth Connection Request");
        snprintf(t->body, sizeof(t->body),
                 "Device: %s\n\nAllow this device to connect?", label);
        pthread_t th;
        pthread_create(&th, NULL, pair_prompt_worker, t);
        pthread_detach(th);
        return;
    }
    if (strcmp(method, "AuthorizeService") == 0) {
        const gchar *dev = NULL, *uuid = NULL;
        g_variant_get(params, "(&o&s)", &dev, &uuid);
        if (uuid && g_ascii_strcasecmp(uuid, BT_SERVICE_UUID) == 0) {
            g_dbus_method_invocation_return_value(inv, NULL);
            return;
        }
        char label[128];
        bt_device_label(conn, dev, label, sizeof(label));
        pair_prompt_task_t *t = calloc(1, sizeof(*t));
        t->inv = inv;
        t->trust = false;
        snprintf(t->dev_path, sizeof(t->dev_path), "%s", dev);
        snprintf(t->title, sizeof(t->title), "Bluetooth Service Request");
        snprintf(t->body, sizeof(t->body),
                 "Allow %s to use service %s?", label, uuid ? uuid : "");
        pthread_t th;
        pthread_create(&th, NULL, pair_prompt_worker, t);
        pthread_detach(th);
        return;
    }
    if (strcmp(method, "DisplayPinCode") == 0) {
        const gchar *dev = NULL, *pin = NULL;
        g_variant_get(params, "(&o&s)", &dev, &pin);
        char label[128], body[256];
        bt_device_label(conn, dev, label, sizeof(label));
        snprintf(body, sizeof(body), "Device: %s\nPIN: %s", label, pin ? pin : "");
        notify_desktop("Bluetooth Pairing PIN", body, "bluetooth");
        g_dbus_method_invocation_return_value(inv, NULL);
        return;
    }
    if (strcmp(method, "DisplayPasskey") == 0) {
        const gchar *dev = NULL;
        guint32 passkey = 0;
        guint16 entered = 0;
        g_variant_get(params, "(&ouq)", &dev, &passkey, &entered);
        if (entered == 0) {
            char label[128], body[256];
            bt_device_label(conn, dev, label, sizeof(label));
            snprintf(body, sizeof(body), "Device: %s\nPasskey: %06u", label, passkey);
            notify_desktop("Bluetooth Pairing Passkey", body, "bluetooth");
        }
        g_dbus_method_invocation_return_value(inv, NULL);
    }
}

static void enable_bt_adapters(GDBusConnection *bus) {
    GVariant *objs = g_dbus_connection_call_sync(
        bus, "org.bluez", "/", "org.freedesktop.DBus.ObjectManager", "GetManagedObjects",
        NULL, G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
    if (!objs) return;

    GVariantIter *iter = NULL;
    g_variant_get(objs, "(a{oa{sa{sv}}})", &iter);
    const gchar *path = NULL;
    GVariant *ifaces = NULL;
    while (g_variant_iter_loop(iter, "{&o@a{sa{sv}}}", &path, &ifaces)) {
        GVariant *ad_props = g_variant_lookup_value(ifaces, "org.bluez.Adapter1", NULL);
        if (!ad_props) continue;

        const gchar *aname = NULL, *aaddr = NULL;
        if (g_variant_lookup(ad_props, "Name", "&s", &aname))
            snprintf(g_daemon.bt_adapter_name, sizeof(g_daemon.bt_adapter_name), "%s", aname);
        if (g_variant_lookup(ad_props, "Address", "&s", &aaddr))
            snprintf(g_daemon.bt_adapter_addr, sizeof(g_daemon.bt_adapter_addr), "%s", aaddr);
        g_variant_unref(ad_props);

        const char *bool_keys[] = {"Pairable", "Discoverable"};
        const char *u32_keys[] = {"PairableTimeout", "DiscoverableTimeout"};
        for (int i = 0; i < 2; i++) {
            GVariant *r = g_dbus_connection_call_sync(
                bus, "org.bluez", path, "org.freedesktop.DBus.Properties", "Set",
                g_variant_new("(ssv)", "org.bluez.Adapter1", u32_keys[i], g_variant_new_uint32(0)),
                NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
            if (r) g_variant_unref(r);
            r = g_dbus_connection_call_sync(
                bus, "org.bluez", path, "org.freedesktop.DBus.Properties", "Set",
                g_variant_new("(ssv)", "org.bluez.Adapter1", bool_keys[i], g_variant_new_boolean(TRUE)),
                NULL, G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
            if (r) g_variant_unref(r);
        }
        printf("[AuraConnect] Bluetooth adapter %s set Pairable & Discoverable (%s)\n",
               path, g_daemon.bt_adapter_addr);
        fflush(stdout);
    }
    g_variant_iter_free(iter);
    g_variant_unref(objs);
}

static void *bluetooth_server_thread(void *arg) {
    (void)arg;
    GError *err = NULL;
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, &err);
    if (!bus) {
        fprintf(stderr, "[AuraConnect] SystemBus failed: %s\n", err ? err->message : "unknown");
        if (err) g_error_free(err);
        return NULL;
    }
    g_daemon.sys_bus = bus;
    enable_bt_adapters(bus);

    GDBusNodeInfo *agent_node = g_dbus_node_info_new_for_xml(AGENT_XML, NULL);
    GDBusInterfaceVTable agent_vt = {handle_agent_call, NULL, NULL, {0}};
    g_dbus_connection_register_object(bus, BT_AGENT_PATH, agent_node->interfaces[0],
                                      &agent_vt, NULL, NULL, NULL);

    GVariant *r = g_dbus_connection_call_sync(
        bus, "org.bluez", "/org/bluez", "org.bluez.AgentManager1", "RegisterAgent",
        g_variant_new("(os)", BT_AGENT_PATH, "DisplayYesNo"),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err);
    if (r) {
        g_variant_unref(r);
        r = g_dbus_connection_call_sync(
            bus, "org.bluez", "/org/bluez", "org.bluez.AgentManager1", "RequestDefaultAgent",
            g_variant_new("(o)", BT_AGENT_PATH),
            NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, NULL);
        if (r) g_variant_unref(r);
        printf("[AuraConnect] Bluetooth pairing agent registered (DisplayYesNo)\n");
        fflush(stdout);
    } else if (err) {
        fprintf(stderr, "[AuraConnect] RegisterAgent warning: %s\n", err->message);
        g_clear_error(&err);
    }

    GDBusNodeInfo *prof_node = g_dbus_node_info_new_for_xml(PROFILE_XML, NULL);
    GDBusInterfaceVTable prof_vt = {handle_profile_call, NULL, NULL, {0}};
    g_dbus_connection_register_object(bus, BT_PROFILE_PATH, prof_node->interfaces[0],
                                      &prof_vt, NULL, NULL, NULL);

    GVariantBuilder opts;
    g_variant_builder_init(&opts, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&opts, "{sv}", "Name", g_variant_new_string("Aura Connect"));
    g_variant_builder_add(&opts, "{sv}", "Role", g_variant_new_string("server"));
    g_variant_builder_add(&opts, "{sv}", "Channel", g_variant_new_uint16(BT_RFCOMM_CHANNEL));
    g_variant_builder_add(&opts, "{sv}", "RequireAuthentication", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&opts, "{sv}", "RequireAuthorization", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&opts, "{sv}", "AutoConnect", g_variant_new_boolean(FALSE));

    r = g_dbus_connection_call_sync(
        bus, "org.bluez", "/org/bluez", "org.bluez.ProfileManager1", "RegisterProfile",
        g_variant_new("(osa{sv})", BT_PROFILE_PATH, BT_SERVICE_UUID, &opts),
        NULL, G_DBUS_CALL_FLAGS_NONE, 2000, NULL, &err);
    if (r) {
        g_variant_unref(r);
        g_daemon.bluetooth_ready = true;
        write_state_file();
        printf("[AuraConnect] Bluetooth RFCOMM service %s registered (channel %d)\n",
               BT_SERVICE_UUID, BT_RFCOMM_CHANNEL);
        fflush(stdout);
    } else {
        fprintf(stderr, "[AuraConnect] RegisterProfile failed: %s\n", err ? err->message : "unknown");
        g_clear_error(&err);
    }

    GMainLoop *loop = g_main_loop_new(NULL, FALSE);
    g_main_loop_run(loop);
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* HTTP Server (Port 53319)                                                  */
/* ------------------------------------------------------------------------- */

static void http_send_response(int fd, int status, const char *status_txt,
                               const char *ctype, const void *body, size_t len,
                               bool head_only, const char *extra_hdrs) {
    char hdr[1024];
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: %s\r\n"
        "Content-Length: %zu\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n"
        "%s\r\n",
        status, status_txt, ctype, len, extra_hdrs ? extra_hdrs : "");
    ssize_t w = send(fd, hdr, (size_t)n, MSG_NOSIGNAL);
    (void)w;
    if (!head_only && body && len > 0) {
        size_t sent = 0;
        while (sent < len) {
            ssize_t r = send(fd, (const char *)body + sent, len - sent, MSG_NOSIGNAL);
            if (r <= 0) break;
            sent += (size_t)r;
        }
    }
}

static void http_send_json(int fd, int status, struct json_object *obj) {
    const char *s = json_object_to_json_string_ext(obj, JSON_C_TO_STRING_PLAIN);
    http_send_response(fd, status, status == 200 ? "OK" : "Bad Request",
                       "application/json", s, strlen(s), false, NULL);
}

static void http_send_file(int fd, const char *path, const char *ctype,
                           const char *dl_name, bool head_only) {
    struct stat st;
    if (stat(path, &st) != 0 || !S_ISREG(st.st_mode)) {
        http_send_response(fd, 404, "Not Found", "text/plain", "Not Found", 9, head_only, NULL);
        return;
    }
    char extra[384] = "";
    if (dl_name) {
        snprintf(extra, sizeof(extra), "Content-Disposition: attachment; filename=\"%s\"\r\n", dl_name);
    } else {
        snprintf(extra, sizeof(extra), "Cache-Control: no-store\r\n");
    }
    http_send_response(fd, 200, "OK", ctype, NULL, (size_t)st.st_size, true, extra);
    if (!head_only) {
        FILE *f = fopen(path, "rb");
        if (f) {
            size_t bsz = 262144;
            char *buf = malloc(bsz);
            if (buf) {
                size_t r;
                while ((r = fread(buf, 1, bsz, f)) > 0) {
                    size_t off = 0;
                    while (off < r) {
                        ssize_t w = send(fd, buf + off, r - off, MSG_NOSIGNAL);
                        if (w <= 0) { free(buf); fclose(f); return; }
                        off += (size_t)w;
                    }
                }
                free(buf);
            }
            fclose(f);
        }
    }
}

static const char *find_header(const char *hdrs, const char *name, char *out, size_t sz) {
    size_t nlen = strlen(name);
    const char *p = hdrs;
    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        size_t llen = eol ? (size_t)(eol - p) : strlen(p);
        if (llen > nlen + 1 && strncasecmp(p, name, nlen) == 0 && p[nlen] == ':') {
            const char *val = p + nlen + 1;
            while (*val == ' ' || *val == '\t') val++;
            size_t vlen = (size_t)(p + llen - val);
            if (vlen >= sz) vlen = sz - 1;
            memcpy(out, val, vlen);
            out[vlen] = '\0';
            return out;
        }
        if (!eol) break;
        p = eol + 2;
    }
    return NULL;
}

static void url_decode_inplace(char *s) {
    char *dst = s;
    for (char *src = s; *src; src++) {
        if (src[0] == '%' && isxdigit((unsigned char)src[1]) && isxdigit((unsigned char)src[2])) {
            char hex[3] = {src[1], src[2], '\0'};
            *dst++ = (char)strtol(hex, NULL, 16);
            src += 2;
        } else if (*src == '+') {
            *dst++ = ' ';
        } else {
            *dst++ = *src;
        }
    }
    *dst = '\0';
}

static pthread_mutex_t g_bt_tx_lock = PTHREAD_MUTEX_INITIALIZER;

static bool is_already_compressed_ext(const char *filename) {
    if (!filename) return false;
    const char *dot = strrchr(filename, '.');
    if (!dot || !dot[1]) return false;
    char ext[16];
    size_t i = 0;
    for (dot++; dot[i] && i + 1 < sizeof(ext); i++) {
        ext[i] = (char)tolower((unsigned char)dot[i]);
    }
    ext[i] = '\0';
    static const char *const exts[] = {
        "jpg","jpeg","png","webp","heic","heif","gif","avif","jxl",
        "mp4","mkv","webm","mov","avi","m4v","3gp",
        "mp3","aac","ogg","opus","flac","m4a",
        "zip","gz","bz2","xz","zst","7z","rar",
        "apk","jar","docx","xlsx","pptx","odt", NULL
    };
    for (int k = 0; exts[k]; k++) {
        if (strcmp(ext, exts[k]) == 0) return true;
    }
    return false;
}

static bool send_bin_chunk_fd(int fd, pthread_mutex_t *lock, const unsigned char *data, size_t len) {
    if (fd < 0 || !data || len == 0 || len > 65536) return false;
    unsigned char pkt[5 + 65536];
    pkt[0] = 0x06;
    pkt[1] = (unsigned char)((len >> 24) & 0xFF);
    pkt[2] = (unsigned char)((len >> 16) & 0xFF);
    pkt[3] = (unsigned char)((len >> 8) & 0xFF);
    pkt[4] = (unsigned char)(len & 0xFF);
    memcpy(pkt + 5, data, len);

    size_t total = 5 + len;
    if (lock) pthread_mutex_lock(lock);
    bool ok = true;
    size_t sent = 0;
    while (sent < total) {
        /* Pack full 3-DH5 / L2CAP OMTU (~1680 B) frames with combined header so no 5-byte frame wastes RFCOMM credits */
        size_t slice = total - sent;
        if (slice > 1680) slice = 1680;
        ssize_t w = send(fd, pkt + sent, slice, MSG_NOSIGNAL);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { ok = false; break; }
        sent += (size_t)w;
    }
    if (lock) pthread_mutex_unlock(lock);
    return ok;
}

typedef struct {
    int fd;
    pthread_mutex_t *lock;
    char fpath[512];
    char base[256];
    char dname[128];
    long long fsize;
} bt_send_task_t;

static void record_outgoing_transfer(const char *base, const char *fpath,
                                     const char *dname, long long fsize) {
    pthread_mutex_lock(&g_daemon.lock);
    if (g_daemon.transfer_count >= MAX_TRANSFERS) {
        memmove(&g_daemon.transfers[0], &g_daemon.transfers[1],
                (MAX_TRANSFERS - 1) * sizeof(transfer_entry_t));
        g_daemon.transfer_count = MAX_TRANSFERS - 1;
    }
    transfer_entry_t *tr = &g_daemon.transfers[g_daemon.transfer_count++];
    snprintf(tr->id, sizeof(tr->id), "%08x", (unsigned)time(NULL));
    snprintf(tr->filename, sizeof(tr->filename), "%s", base);
    tr->size = fsize;
    snprintf(tr->direction, sizeof(tr->direction), "outgoing");
    snprintf(tr->status, sizeof(tr->status), "completed");
    snprintf(tr->path, sizeof(tr->path), "%s", fpath);
    snprintf(tr->device_name, sizeof(tr->device_name), "%s", dname);
    format_hms(tr->timestamp, sizeof(tr->timestamp));
    tr->progress = 100;
    pthread_mutex_unlock(&g_daemon.lock);
    write_state_file();
}

static void *bt_send_file_thread(void *arg) {
    bt_send_task_t *task = (bt_send_task_t *)arg;
    pthread_mutex_lock(&g_bt_tx_lock);

    FILE *fp = fopen(task->fpath, "rb");
    if (fp) {
        bool use_zlib = !is_already_compressed_ext(task->base);
        z_stream zs;
        if (use_zlib) {
            memset(&zs, 0, sizeof(zs));
            if (deflateInit(&zs, Z_BEST_SPEED) != Z_OK) use_zlib = false;
        }

        struct json_object *mstart = json_object_new_object();
        json_object_object_add(mstart, "type", json_object_new_string("file_start"));
        json_object_object_add(mstart, "filename", json_object_new_string(task->base));
        json_object_object_add(mstart, "size", json_object_new_int64((int64_t)task->fsize));
        if (use_zlib) {
            json_object_object_add(mstart, "compress", json_object_new_string("zlib"));
        }
        bool ok = send_json_fd(task->fd, task->lock, mstart);
        json_object_put(mstart);

        unsigned char raw[16384];
        unsigned char zout[16384];
        size_t r;
        while (ok && (r = fread(raw, 1, sizeof(raw), fp)) > 0) {
            if (!use_zlib) {
                ok = send_bin_chunk_fd(task->fd, task->lock, raw, r);
            } else {
                zs.next_in = raw;
                zs.avail_in = (uInt)r;
                while (ok && zs.avail_in > 0) {
                    zs.next_out = zout;
                    zs.avail_out = sizeof(zout);
                    deflate(&zs, Z_NO_FLUSH);
                    size_t have = sizeof(zout) - zs.avail_out;
                    if (have > 0) {
                        ok = send_bin_chunk_fd(task->fd, task->lock, zout, have);
                    }
                }
            }
        }
        if (use_zlib) {
            if (ok) {
                zs.next_in = NULL;
                zs.avail_in = 0;
                int zret;
                do {
                    zs.next_out = zout;
                    zs.avail_out = sizeof(zout);
                    zret = deflate(&zs, Z_FINISH);
                    size_t have = sizeof(zout) - zs.avail_out;
                    if (have > 0) {
                        ok = send_bin_chunk_fd(task->fd, task->lock, zout, have);
                    }
                } while (ok && zret != Z_STREAM_END && zret >= 0);
            }
            deflateEnd(&zs);
        }
        fclose(fp);

        if (ok) {
            struct json_object *mend = json_object_new_object();
            json_object_object_add(mend, "type", json_object_new_string("file_end"));
            ok = send_json_fd(task->fd, task->lock, mend);
            json_object_put(mend);
        }
        if (ok) {
            record_outgoing_transfer(task->base, task->fpath, task->dname, task->fsize);
        }
    }

    pthread_mutex_unlock(&g_bt_tx_lock);
    free(task);
    return NULL;
}

static bool send_file_to_connected_phones(const char *fpath) {
    if (!fpath || !fpath[0]) return false;
    struct stat st_buf;
    if (stat(fpath, &st_buf) != 0 || !S_ISREG(st_buf.st_mode)) return false;

    const char *base = strrchr(fpath, '/');
    base = base ? base + 1 : fpath;
    if (!base[0]) base = "file";

    char tok[64];
    snprintf(tok, sizeof(tok), "%08x%08x", (unsigned)time(NULL), (unsigned)rand());

    int fds[MAX_DEVICES];
    pthread_mutex_t *locks[MAX_DEVICES];
    bool is_bt[MAX_DEVICES];
    char dnames[MAX_DEVICES][128];
    int count = 0;

    pthread_mutex_lock(&g_daemon.lock);
    int slot = g_daemon.offered_file_idx++ & 15;
    snprintf(g_daemon.offered_files[slot].path, sizeof(g_daemon.offered_files[slot].path), "%s", fpath);
    snprintf(g_daemon.offered_files[slot].token, sizeof(g_daemon.offered_files[slot].token), "%s", tok);
    for (int i = 0; i < g_daemon.device_count && count < MAX_DEVICES; i++) {
        if (g_daemon.devices[i].sock_fd >= 0) {
            fds[count] = g_daemon.devices[i].sock_fd;
            locks[count] = &g_daemon.devices[i].send_lock;
            is_bt[count] = (strncmp(g_daemon.devices[i].ip, BT_PREFIX, strlen(BT_PREFIX)) == 0);
            snprintf(dnames[count], sizeof(dnames[count]), "%s", g_daemon.devices[i].name);
            count++;
        }
    }
    pthread_mutex_unlock(&g_daemon.lock);

    bool sent_any = false;
    bool sent_wifi = false;
    for (int i = 0; i < count; i++) {
        if (!is_bt[i]) {
            struct sockaddr_in laddr;
            socklen_t llen = sizeof(laddr);
            char lip[64] = "127.0.0.1";
            if (getsockname(fds[i], (struct sockaddr *)&laddr, &llen) == 0) {
                inet_ntop(AF_INET, &laddr.sin_addr, lip, sizeof(lip));
            }
            char url[640];
            snprintf(url, sizeof(url), "http://%s:%d/download?token=%s",
                     lip, HTTP_PORT, tok);
            struct json_object *msg = json_object_new_object();
            json_object_object_add(msg, "type", json_object_new_string("file_offer"));
            json_object_object_add(msg, "filename", json_object_new_string(base));
            json_object_object_add(msg, "url", json_object_new_string(url));
            json_object_object_add(msg, "size", json_object_new_int64((int64_t)st_buf.st_size));
            if (send_json_fd(fds[i], locks[i], msg)) {
                sent_any = true;
                sent_wifi = true;
            }
            json_object_put(msg);
        } else {
            bt_send_task_t *task = calloc(1, sizeof(*task));
            if (task) {
                task->fd = fds[i];
                task->lock = locks[i];
                snprintf(task->fpath, sizeof(task->fpath), "%s", fpath);
                snprintf(task->base, sizeof(task->base), "%s", base);
                snprintf(task->dname, sizeof(task->dname), "%s", dnames[i]);
                task->fsize = (long long)st_buf.st_size;
                pthread_t th;
                if (pthread_create(&th, NULL, bt_send_file_thread, task) == 0) {
                    pthread_detach(th);
                    sent_any = true;
                } else {
                    free(task);
                }
            }
        }
    }

    if (sent_wifi) {
        record_outgoing_transfer(base, fpath, count > 0 ? dnames[0] : "Phone", (long long)st_buf.st_size);
    }
    return sent_any;
}

static void *http_client_thread(void *arg) {
    client_conn_t *c = (client_conn_t *)arg;
    int fd = c->fd;
    char peer_ip[64];
    snprintf(peer_ip, sizeof(peer_ip), "%s", c->addr_str);
    free(c);

    size_t hcap = 16384;
    char *hbuf = malloc(hcap);
    size_t hused = 0;
    char *hdr_end = NULL;
    while (hbuf && hused < hcap - 1) {
        ssize_t n = recv(fd, hbuf + hused, hcap - 1 - hused, 0);
        if (n <= 0) break;
        hused += (size_t)n;
        hbuf[hused] = '\0';
        hdr_end = strstr(hbuf, "\r\n\r\n");
        if (hdr_end) break;
    }
    if (!hdr_end) { free(hbuf); close(fd); return NULL; }

    *hdr_end = '\0';
    size_t hdr_bytes = (size_t)(hdr_end + 4 - hbuf);
    size_t pre_body_len = hused - hdr_bytes;
    char *pre_body = hdr_end + 4;

    char method[16] = "", raw_url[512] = "";
    sscanf(hbuf, "%15s %511s", method, raw_url);
    char *qmark = strchr(raw_url, '?');
    const char *query = NULL;
    if (qmark) {
        *qmark = '\0';
        query = qmark + 1;
    }

    if (strcmp(method, "OPTIONS") == 0) {
        http_send_response(fd, 204, "No Content", "text/plain", NULL, 0, true,
                           "Access-Control-Allow-Methods: GET, HEAD, POST, OPTIONS\r\n"
                           "Access-Control-Allow-Headers: *\r\n");
        free(hbuf); close(fd); return NULL;
    }

    if (strcmp(method, "GET") == 0 || strcmp(method, "HEAD") == 0) {
        bool head_only = (strcmp(method, "HEAD") == 0);
        if (strcmp(raw_url, "/api/state") == 0) {
            struct json_object *st = build_public_state_json();
            http_send_json(fd, 200, st);
            json_object_put(st);
        } else if (strcmp(raw_url, "/api/commands") == 0) {
            struct json_object *o = json_object_new_object();
            pthread_mutex_lock(&g_daemon.lock);
            if (g_daemon.commands_arr)
                json_object_object_add(o, "commands", json_object_get(g_daemon.commands_arr));
            pthread_mutex_unlock(&g_daemon.lock);
            http_send_json(fd, 200, o);
            json_object_put(o);
        } else if (strcmp(raw_url, "/AuraConnect.apk") == 0) {
            http_send_file(fd, resolve_apk_path(), "application/vnd.android.package-archive",
                           "AuraConnect.apk", head_only);
        } else if (strcmp(raw_url, "/camera.jpg") == 0) {
            http_send_file(fd, g_daemon.camera_frame_path, "image/jpeg", NULL, head_only);
        } else if (strcmp(raw_url, "/download") == 0) {
            char tok[64] = "", fpath[512] = "";
            if (query) {
                const char *tp = strstr(query, "token=");
                if (tp) {
                    tp += 6;
                    size_t ti = 0;
                    while (tp[ti] && tp[ti] != '&' && ti + 1 < sizeof(tok)) {
                        tok[ti] = tp[ti];
                        ti++;
                    }
                    tok[ti] = '\0';
                }
            }
            pthread_mutex_lock(&g_daemon.lock);
            if (tok[0]) {
                for (int oi = 0; oi < 16; oi++) {
                    if (g_daemon.offered_files[oi].token[0] &&
                        strcmp(tok, g_daemon.offered_files[oi].token) == 0) {
                        snprintf(fpath, sizeof(fpath), "%s", g_daemon.offered_files[oi].path);
                        break;
                    }
                }
            }
            pthread_mutex_unlock(&g_daemon.lock);
            if (fpath[0]) {
                const char *base = strrchr(fpath, '/');
                base = base ? base + 1 : fpath;
                http_send_file(fd, fpath, "application/octet-stream", base, head_only);
            } else {
                http_send_response(fd, 404, "Not Found", "text/plain", "Not Found", 9, false, NULL);
            }
        } else {
            char page[512];
            snprintf(page, sizeof(page),
                     "<html><body><h2>Aura Connect (%s)</h2>"
                     "<a href='/AuraConnect.apk'>Download AuraConnect.apk</a></body></html>",
                     g_daemon.device_name);
            http_send_response(fd, 200, "OK", "text/html; charset=utf-8",
                               page, strlen(page), head_only, NULL);
        }
        free(hbuf); close(fd); return NULL;
    }

    char cl_str[32] = "0";
    find_header(hbuf, "Content-Length", cl_str, sizeof(cl_str));
    long long content_len = atoll(cl_str);

    if (strcmp(method, "POST") == 0 && strcmp(raw_url, "/upload") == 0) {
        char fname[256] = "received_file", dev_name[128] = "Android Phone";
        if (find_header(hbuf, "X-Filename", fname, sizeof(fname))) url_decode_inplace(fname);
        find_header(hbuf, "X-Device-Name", dev_name, sizeof(dev_name));
        const char *base = strrchr(fname, '/');
        base = base ? base + 1 : fname;
        if (!base[0]) base = "received_file";

        mkdir_p(g_daemon.download_dir);
        char dest[512];
        snprintf(dest, sizeof(dest), "%s/%s", g_daemon.download_dir, base);
        if (access(dest, F_OK) == 0) {
            snprintf(dest, sizeof(dest), "%s/%ld_%s", g_daemon.download_dir, (long)time(NULL), base);
        }

        FILE *out = fopen(dest, "wb");
        long long received = 0;
        if (out) {
            size_t bsz = 262144;
            char *buf = malloc(bsz);
            if (buf) {
                char te_str[64] = "";
                bool is_chunked = find_header(hbuf, "Transfer-Encoding", te_str, sizeof(te_str)) &&
                                  strcasestr(te_str, "chunked") != NULL;
                if (is_chunked) {
                    /* Stream HTTP/1.1 chunked encoding directly to disk */
                    size_t ccap = pre_body_len + 65536;
                    if (ccap < 262144) ccap = 262144;
                    char *cbuf = malloc(ccap);
                    size_t cused = 0;
                    if (cbuf) {
                        if (pre_body_len > 0) {
                            memcpy(cbuf, pre_body, pre_body_len);
                            cused = pre_body_len;
                        }
                        for (;;) {
                            char *crlf = NULL;
                            while (!(crlf = memmem(cbuf, cused, "\r\n", 2))) {
                                if (cused >= ccap - 1) break;
                                ssize_t n = recv(fd, cbuf + cused, ccap - cused - 1, 0);
                                if (n <= 0) break;
                                cused += (size_t)n;
                            }
                            if (!crlf) break;
                            *crlf = '\0';
                            unsigned long long chunk_sz = strtoull(cbuf, NULL, 16);
                            size_t hdr_len = (size_t)(crlf + 2 - cbuf);
                            memmove(cbuf, crlf + 2, cused - hdr_len);
                            cused -= hdr_len;
                            if (chunk_sz == 0) break;
                            unsigned long long rem_chunk = chunk_sz;
                            while (rem_chunk > 0) {
                                if (cused == 0) {
                                    ssize_t n = recv(fd, cbuf, ccap, 0);
                                    if (n <= 0) { rem_chunk = 0; break; }
                                    cused = (size_t)n;
                                }
                                size_t take = (cused > rem_chunk) ? (size_t)rem_chunk : cused;
                                fwrite(cbuf, 1, take, out);
                                received += (long long)take;
                                rem_chunk -= take;
                                if (take < cused) memmove(cbuf, cbuf + take, cused - take);
                                cused -= take;
                            }
                            while (cused < 2) {
                                ssize_t n = recv(fd, cbuf + cused, ccap - cused, 0);
                                if (n <= 0) break;
                                cused += (size_t)n;
                            }
                            if (cused >= 2) {
                                memmove(cbuf, cbuf + 2, cused - 2);
                                cused -= 2;
                            }
                        }
                        free(cbuf);
                    }
                } else if (content_len > 0) {
                    if (pre_body_len > 0) {
                        size_t take = (long long)pre_body_len > content_len ? (size_t)content_len : pre_body_len;
                        fwrite(pre_body, 1, take, out);
                        received += (long long)take;
                    }
                    while (received < content_len) {
                        long long want = content_len - received;
                        if (want > (long long)bsz) want = (long long)bsz;
                        ssize_t n = recv(fd, buf, (size_t)want, 0);
                        if (n <= 0) break;
                        fwrite(buf, 1, (size_t)n, out);
                        received += n;
                    }
                } else {
                    if (pre_body_len > 0) {
                        fwrite(pre_body, 1, pre_body_len, out);
                        received += (long long)pre_body_len;
                    }
                    ssize_t n;
                    while ((n = recv(fd, buf, bsz, 0)) > 0) {
                        fwrite(buf, 1, (size_t)n, out);
                        received += n;
                    }
                }
                free(buf);
            }
            fclose(out);
        }

        pthread_mutex_lock(&g_daemon.lock);
        if (g_daemon.transfer_count >= MAX_TRANSFERS) {
            memmove(&g_daemon.transfers[0], &g_daemon.transfers[1],
                    (MAX_TRANSFERS - 1) * sizeof(transfer_entry_t));
            g_daemon.transfer_count = MAX_TRANSFERS - 1;
        }
        transfer_entry_t *tr = &g_daemon.transfers[g_daemon.transfer_count++];
        snprintf(tr->id, sizeof(tr->id), "%08x", (unsigned)time(NULL));
        snprintf(tr->filename, sizeof(tr->filename), "%s", base);
        tr->size = received;
        snprintf(tr->direction, sizeof(tr->direction), "incoming");
        snprintf(tr->status, sizeof(tr->status), out ? "completed" : "failed");
        snprintf(tr->path, sizeof(tr->path), "%s", dest);
        snprintf(tr->device_name, sizeof(tr->device_name), "%s", dev_name);
        format_hms(tr->timestamp, sizeof(tr->timestamp));
        tr->progress = out ? 100 : 0;
        pthread_mutex_unlock(&g_daemon.lock);

        char nbody[384];
        snprintf(nbody, sizeof(nbody), "Received '%s' (%lld KB) in ~/Downloads/AuraConnect",
                 base, received / 1024);
        notify_desktop("AirDrop", nbody, "folder-download");
        if (out) notify_aurade_shared_file(dest);
        write_state_file();

        struct json_object *resp = json_object_new_object();
        json_object_object_add(resp, "ok", json_object_new_boolean(out != NULL));
        json_object_object_add(resp, "path", json_object_new_string(dest));
        json_object_object_add(resp, "size", json_object_new_int64(received));
        http_send_json(fd, out ? 200 : 500, resp);
        json_object_put(resp);
        free(hbuf); close(fd); return NULL;
    }

    if (strcmp(method, "POST") == 0 && (strcmp(raw_url, "/camera_frame") == 0 || strcmp(raw_url, "/api/action") == 0)) {
        if (content_len > 8 * 1024 * 1024) content_len = 8 * 1024 * 1024;
        unsigned char *body = malloc((size_t)content_len + 1);
        size_t got = 0;
        if (body && content_len > 0) {
            if (pre_body_len > 0) {
                size_t take = (long long)pre_body_len > content_len ? (size_t)content_len : pre_body_len;
                memcpy(body, pre_body, take);
                got = take;
            }
            while ((long long)got < content_len) {
                ssize_t n = recv(fd, body + got, (size_t)content_len - got, 0);
                if (n <= 0) break;
                got += (size_t)n;
            }
            body[got] = '\0';
        }

        if (strcmp(raw_url, "/camera_frame") == 0) {
            char did[128], dname[128] = "Android Phone", facing[16] = "back";
            char torch_s[8] = "0", w_s[16] = "640", h_s[16] = "480";
            snprintf(did, sizeof(did), "android-%s", peer_ip);
            find_header(hbuf, "X-Device-Id", did, sizeof(did));
            find_header(hbuf, "X-Device-Name", dname, sizeof(dname));
            find_header(hbuf, "X-Camera-Facing", facing, sizeof(facing));
            find_header(hbuf, "X-Camera-Torch", torch_s, sizeof(torch_s));
            find_header(hbuf, "X-Camera-Width", w_s, sizeof(w_s));
            find_header(hbuf, "X-Camera-Height", h_s, sizeof(h_s));
            if (body && got > 0) {
                process_camera_jpeg(body, got, did, dname, facing,
                                    strcmp(torch_s, "1") == 0, atoi(w_s), atoi(h_s));
            }
            struct json_object *ok = json_object_new_object();
            json_object_object_add(ok, "ok", json_object_new_boolean(true));
            http_send_json(fd, 200, ok);
            json_object_put(ok);
        } else {
            struct json_object *req = body ? json_tokener_parse((const char *)body) : NULL;
            struct json_object *av = NULL;
            const char *act = (req && json_object_object_get_ex(req, "action", &av))
                              ? json_object_get_string(av) : "";
            struct json_object *resp = json_object_new_object();

            if (strcmp(act, "camera_control") == 0) {
                const char *ca = "switch_lens";
                if (json_object_object_get_ex(req, "camera_action", &av)) ca = json_object_get_string(av);
                if (strcmp(ca, "rotate") == 0) {
                    pthread_mutex_lock(&g_daemon.lock);
                    g_daemon.cam_rotation = (g_daemon.cam_rotation + 90) % 360;
                    int rot = g_daemon.cam_rotation;
                    pthread_mutex_unlock(&g_daemon.lock);
                    pw_camera_set_rotation(rot);
                    write_state_file();
                    json_object_object_add(resp, "ok", json_object_new_boolean(true));
                    http_send_json(fd, 200, resp);
                } else {
                    struct json_object *msg = json_object_new_object();
                    json_object_object_add(msg, "type", json_object_new_string("camera_control"));
                    json_object_object_add(msg, "action", json_object_new_string(ca));
                    bool ok = broadcast_to_connected(msg);
                    json_object_put(msg);
                    json_object_object_add(resp, "ok", json_object_new_boolean(ok));
                    http_send_json(fd, 200, resp);
                }
            } else if (strcmp(act, "phone_touch") == 0) {
                struct json_object *msg = json_object_new_object();
                json_object_object_add(msg, "type", json_object_new_string("phone_touch"));
                struct json_object *tv = NULL;
                if (json_object_object_get_ex(req, "kind", &tv))
                    json_object_object_add(msg, "kind", json_object_get(tv));
                if (json_object_object_get_ex(req, "x", &tv))
                    json_object_object_add(msg, "x", json_object_get(tv));
                if (json_object_object_get_ex(req, "y", &tv))
                    json_object_object_add(msg, "y", json_object_get(tv));
                if (json_object_object_get_ex(req, "x2", &tv))
                    json_object_object_add(msg, "x2", json_object_get(tv));
                if (json_object_object_get_ex(req, "y2", &tv))
                    json_object_object_add(msg, "y2", json_object_get(tv));
                if (json_object_object_get_ex(req, "ms", &tv))
                    json_object_object_add(msg, "ms", json_object_get(tv));
                bool ok = broadcast_to_connected(msg);
                json_object_put(msg);
                json_object_object_add(resp, "ok", json_object_new_boolean(ok));
                http_send_json(fd, 200, resp);
            } else if (strcmp(act, "phone_nav") == 0) {
                const char *nav = (req && json_object_object_get_ex(req, "nav", &av))
                                  ? json_object_get_string(av) : "back";
                if (strcmp(nav, "stop_screen") == 0) {
                    pthread_mutex_lock(&g_daemon.lock);
                    g_daemon.scr_active = false;
                    g_daemon.scr_fps = 0.0;
                    pthread_mutex_unlock(&g_daemon.lock);
                    write_state_file();
                }
                struct json_object *msg = json_object_new_object();
                json_object_object_add(msg, "type", json_object_new_string("phone_nav"));
                json_object_object_add(msg, "action", json_object_new_string(nav));
                bool ok = broadcast_to_connected(msg);
                json_object_put(msg);
                json_object_object_add(resp, "ok", json_object_new_boolean(ok));
                http_send_json(fd, 200, resp);
            } else if (strcmp(act, "phone_media_control") == 0) {
                const char *mact = (req && json_object_object_get_ex(req, "media_action", &av))
                                   ? json_object_get_string(av) : "play_pause";
                struct json_object *msg = json_object_new_object();
                json_object_object_add(msg, "type", json_object_new_string("phone_media_control"));
                json_object_object_add(msg, "action", json_object_new_string(mact));
                bool ok = broadcast_to_connected(msg);
                json_object_put(msg);
                json_object_object_add(resp, "ok", json_object_new_boolean(ok));
                http_send_json(fd, 200, resp);
            } else if (strcmp(act, "ping_phone") == 0) {
                struct json_object *msg = json_object_new_object();
                json_object_object_add(msg, "type", json_object_new_string("ping_alert"));
                json_object_object_add(msg, "sender", json_object_new_string(g_daemon.device_name));
                char pmsg[192];
                snprintf(pmsg, sizeof(pmsg), "Ping from %s", g_daemon.device_name);
                json_object_object_add(msg, "message", json_object_new_string(pmsg));
                bool ok = broadcast_to_connected(msg);
                json_object_put(msg);
                json_object_object_add(resp, "ok", json_object_new_boolean(ok));
                http_send_json(fd, 200, resp);
            } else if (strcmp(act, "update_config") == 0) {
                pthread_mutex_lock(&g_daemon.lock);
                struct json_object *v = NULL;
                if (json_object_object_get_ex(req, "enabled", &v)) g_daemon.enabled = json_object_get_boolean(v);
                if (json_object_object_get_ex(req, "device_name", &v))
                    snprintf(g_daemon.device_name, sizeof(g_daemon.device_name), "%s", json_object_get_string(v));
                if (json_object_object_get_ex(req, "mouse_enabled", &v)) g_daemon.mouse_enabled = json_object_get_boolean(v);
                if (json_object_object_get_ex(req, "crossmouse_enabled", &v)) g_daemon.crossmouse_enabled = json_object_get_boolean(v);
                if (json_object_object_get_ex(req, "portal_edge", &v) && json_object_get_string(v)) {
                    const char *pe = json_object_get_string(v);
                    if (strcmp(pe, "left") == 0 || strcmp(pe, "right") == 0) {
                        snprintf(g_daemon.portal_edge, sizeof(g_daemon.portal_edge), "%s", pe);
                    }
                }
                if (json_object_object_get_ex(req, "portal_resistance", &v)) {
                    int r = json_object_get_int(v);
                    if (r < 0) r = 0;
                    if (r > 400) r = 400;
                    g_daemon.portal_resistance = r;
                }
                if (json_object_object_get_ex(req, "pointer_speed", &v)) g_daemon.pointer_speed = json_object_get_double(v);
                if (json_object_object_get_ex(req, "invert_scroll", &v)) g_daemon.invert_scroll = json_object_get_boolean(v);
                if (json_object_object_get_ex(req, "auto_accept_files", &v)) g_daemon.auto_accept_files = json_object_get_boolean(v);
                if (json_object_object_get_ex(req, "commands", &v) && json_object_is_type(v, json_type_array)) {
                    json_object_put(g_daemon.commands_arr);
                    g_daemon.commands_arr = json_object_get(v);
                }
                save_config_locked();
                pthread_mutex_unlock(&g_daemon.lock);
                write_state_file();
                json_object_object_add(resp, "ok", json_object_new_boolean(true));
                json_object_object_add(resp, "state", build_public_state_json());
                http_send_json(fd, 200, resp);
            } else if (strcmp(act, "send_file") == 0) {
                const char *fpath = (req && json_object_object_get_ex(req, "path", &av))
                                    ? json_object_get_string(av) : "";
                bool sent_any = send_file_to_connected_phones(fpath);
                json_object_object_add(resp, "ok", json_object_new_boolean(sent_any));
                if (!sent_any) {
                    json_object_object_add(resp, "error", json_object_new_string("No connected device or unreadable file"));
                }
                http_send_json(fd, 200, resp);
            } else {
                json_object_object_add(resp, "ok", json_object_new_boolean(false));
                json_object_object_add(resp, "error", json_object_new_string("Unknown action"));
                http_send_json(fd, 400, resp);
            }
            json_object_put(resp);
            if (req) json_object_put(req);
        }
        free(body);
        free(hbuf); close(fd); return NULL;
    }

    http_send_response(fd, 404, "Not Found", "text/plain", "Not Found", 9, false, NULL);
    free(hbuf); close(fd); return NULL;
}

static void *http_server_thread(void *arg) {
    (void)arg;
    int srv = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (srv < 0) return NULL;
    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(HTTP_PORT);
    addr.sin_addr.s_addr = INADDR_ANY;

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(srv, 16) < 0) {
        fprintf(stderr, "[AuraConnect] HTTP bind/listen failed: %s\n", strerror(errno));
        close(srv);
        return NULL;
    }
    printf("[AuraConnect] HTTP AirDrop & API server listening on 0.0.0.0:%d\n", HTTP_PORT);
    fflush(stdout);

    while (g_daemon.running) {
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int fd = accept(srv, (struct sockaddr *)&peer, &plen);
        if (fd < 0) continue;
        client_conn_t *c = calloc(1, sizeof(*c));
        c->fd = fd;
        inet_ntop(AF_INET, &peer.sin_addr, c->addr_str, sizeof(c->addr_str));
        pthread_t th;
        pthread_create(&th, NULL, http_client_thread, c);
        pthread_detach(th);
    }
    return NULL;
}

static void *clip_sync_watcher_thread(void *arg) {
    (void)arg;
    char sync_dir[600];
    snprintf(sync_dir, sizeof(sync_dir), "%s/.cache/aurade/clip_sync", g_daemon.home_dir);
    mkdir_p(sync_dir);

    int ifd = inotify_init();
    if (ifd < 0) return NULL;
    int wd = inotify_add_watch(ifd, sync_dir, IN_MOVED_TO | IN_CLOSE_WRITE);
    if (wd < 0) {
        close(ifd);
        return NULL;
    }

    char evbuf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    while (g_daemon.running) {
        ssize_t n = read(ifd, evbuf, sizeof(evbuf));
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            usleep(100000);
            continue;
        }
        bool got_to_phone = false;
        bool got_to_phone_file = false;
        for (char *p = evbuf; p < evbuf + n; ) {
            struct inotify_event *ev = (struct inotify_event *)p;
            if (ev->len > 0) {
                if (strcmp(ev->name, "to_phone.txt") == 0) got_to_phone = true;
                else if (strcmp(ev->name, "to_phone_file.txt") == 0) got_to_phone_file = true;
            }
            p += sizeof(struct inotify_event) + ev->len;
        }
        if (!g_daemon.enabled) continue;

        if (got_to_phone_file) {
            char fpath_src[640];
            snprintf(fpath_src, sizeof(fpath_src), "%s/to_phone_file.txt", sync_dir);
            FILE *ffp = fopen(fpath_src, "r");
            if (ffp) {
                char line[1024];
                while (fgets(line, sizeof(line), ffp)) {
                    size_t l = strlen(line);
                    while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
                    if (l > 0) {
                        if (send_file_to_connected_phones(line)) {
                            printf("[AuraConnect] AirDropped PC file to phone: %s\n", line);
                            fflush(stdout);
                        }
                    }
                }
                fclose(ffp);
            }
        }

        if (!got_to_phone) continue;

        char src_p[640];
        snprintf(src_p, sizeof(src_p), "%s/to_phone.txt", sync_dir);
        int rfd = open(src_p, O_RDONLY | O_CLOEXEC);
        if (rfd < 0) continue;
        char *buf = malloc(65537);
        if (!buf) {
            close(rfd);
            continue;
        }
        size_t total = 0;
        while (total < 65536) {
            ssize_t r = read(rfd, buf + total, 65536 - total);
            if (r > 0) total += (size_t)r;
            else if (r < 0 && errno == EINTR) continue;
            else break;
        }
        close(rfd);
        buf[total] = '\0';

        if (total > 0) {
            struct json_object *pkt = json_object_new_object();
            json_object_object_add(pkt, "type", json_object_new_string("clipboard"));
            json_object_object_add(pkt, "text", json_object_new_string(buf));
            if (broadcast_to_connected(pkt)) {
                printf("[AuraConnect] Broadcasted PC clipboard to phone (%zu bytes)\n", total);
                fflush(stdout);
            }
            json_object_put(pkt);
        }
        free(buf);
    }
    close(ifd);
    return NULL;
}

static void *usb_adb_watcher_thread(void *arg) {
    (void)arg;
    while (g_daemon.running) {
        bool dev_ready = false;
        FILE *fp = popen("adb get-state 2>/dev/null", "r");
        if (fp) {
            char st[64] = {0};
            if (fgets(st, sizeof(st), fp) && strncmp(st, "device", 6) == 0) {
                dev_ready = true;
            }
            pclose(fp);
        }
        if (dev_ready) {
            char buf[1024] = {0};
            FILE *lfp = popen("adb reverse --list 2>/dev/null", "r");
            if (lfp) {
                size_t n = fread(buf, 1, sizeof(buf) - 1, lfp);
                buf[n] = '\0';
                pclose(lfp);
            }
            if (!strstr(buf, "tcp:54718") || !strstr(buf, "tcp:54719")) {
                FILE *rfp = popen("adb reverse tcp:54718 tcp:54718 >/dev/null 2>&1 && "
                                  "adb reverse tcp:54719 tcp:54719 >/dev/null 2>&1 && echo OK", "r");
                if (rfp) {
                    char ok[16] = {0};
                    if (fgets(ok, sizeof(ok), rfp) && strncmp(ok, "OK", 2) == 0) {
                        fprintf(stderr, "[AuraConnect] USB ADB reverse tunnel ready (ports 54718, 54719)\n");
                    }
                    pclose(rfp);
                }
            }
        }
        sleep(2);
    }
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Cross Mouse Local UDP Loopback Relay (127.0.0.1:54720)                    */
/* ------------------------------------------------------------------------- */

#define CM_IPC_PORT 54720

static void *crossmouse_ipc_thread(void *arg) {
    (void)arg;
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return NULL;
    int yes = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(CM_IPC_PORT);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return NULL;
    }

    char buf[512];
    while (g_daemon.running) {
        ssize_t n = recv(fd, buf, sizeof(buf) - 1, 0);
        if (n <= 0) continue;
        buf[n] = '\0';

        char cmd = buf[0];
        struct json_object *msg = NULL;

        if (cmd == 'E') {
            double x = 0.02, y = 0.5;
            sscanf(buf + 1, "%lf %lf", &x, &y);
            pthread_mutex_lock(&g_daemon.lock);
            g_daemon.cm_cursor_on_phone = true;
            g_daemon.cm_phone_x = x;
            g_daemon.cm_phone_y = y;
            pthread_mutex_unlock(&g_daemon.lock);
            msg = json_object_new_object();
            json_object_object_add(msg, "type", json_object_new_string("cm_enter"));
            json_object_object_add(msg, "x", json_object_new_double(x));
            json_object_object_add(msg, "y", json_object_new_double(y));
            broadcast_to_connected(msg);
            json_object_put(msg);
            write_state_file();
        } else if (cmd == 'M') {
            double x = 0.5, y = 0.5;
            sscanf(buf + 1, "%lf %lf", &x, &y);
            pthread_mutex_lock(&g_daemon.lock);
            g_daemon.cm_phone_x = x;
            g_daemon.cm_phone_y = y;
            pthread_mutex_unlock(&g_daemon.lock);
            msg = json_object_new_object();
            json_object_object_add(msg, "type", json_object_new_string("cm_move"));
            json_object_object_add(msg, "x", json_object_new_double(x));
            json_object_object_add(msg, "y", json_object_new_double(y));
            broadcast_to_connected(msg);
            json_object_put(msg);
        } else if (cmd == 'L') {
            pthread_mutex_lock(&g_daemon.lock);
            g_daemon.cm_cursor_on_phone = false;
            pthread_mutex_unlock(&g_daemon.lock);
            msg = json_object_new_object();
            json_object_object_add(msg, "type", json_object_new_string("cm_leave"));
            broadcast_to_connected(msg);
            json_object_put(msg);
            write_state_file();
        } else if (cmd == 'B') {
            int btn = 0, down = 0;
            double x = 0.5, y = 0.5;
            sscanf(buf + 1, "%d %d %lf %lf", &btn, &down, &x, &y);
            msg = json_object_new_object();
            json_object_object_add(msg, "type", json_object_new_string("cm_button"));
            json_object_object_add(msg, "btn", json_object_new_int(btn));
            json_object_object_add(msg, "down", json_object_new_boolean(down != 0));
            json_object_object_add(msg, "x", json_object_new_double(x));
            json_object_object_add(msg, "y", json_object_new_double(y));
            broadcast_to_connected(msg);
            json_object_put(msg);
        } else if (cmd == 'S') {
            double dx = 0.0, dy = 0.0, x = 0.5, y = 0.5;
            sscanf(buf + 1, "%lf %lf %lf %lf", &dx, &dy, &x, &y);
            msg = json_object_new_object();
            json_object_object_add(msg, "type", json_object_new_string("cm_scroll"));
            json_object_object_add(msg, "dx", json_object_new_double(dx));
            json_object_object_add(msg, "dy", json_object_new_double(dy));
            json_object_object_add(msg, "x", json_object_new_double(x));
            json_object_object_add(msg, "y", json_object_new_double(y));
            broadcast_to_connected(msg);
            json_object_put(msg);
        } else if (cmd == 'K' && buf[1] == ' ') {
            const char *key = buf + 2;
            msg = json_object_new_object();
            json_object_object_add(msg, "type", json_object_new_string("cm_key"));
            json_object_object_add(msg, "key", json_object_new_string(key));
            broadcast_to_connected(msg);
            json_object_put(msg);
        } else if (cmd == 'T' && buf[1] == ' ') {
            const char *txt = buf + 2;
            msg = json_object_new_object();
            json_object_object_add(msg, "type", json_object_new_string("cm_text"));
            json_object_object_add(msg, "text", json_object_new_string(txt));
            broadcast_to_connected(msg);
            json_object_put(msg);
        }
    }
    close(fd);
    return NULL;
}

int aura_daemon_main(void) {
    signal(SIGPIPE, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    memset(&g_daemon, 0, sizeof(g_daemon));
    pthread_mutex_init(&g_daemon.lock, NULL);
    pthread_mutex_init(&g_daemon.dialog_lock, NULL);
    pthread_mutex_init(&g_daemon.h264_lock, NULL);
    pthread_mutex_init(&g_daemon.scr_h264_lock, NULL);
    g_daemon.running = true;
    g_daemon.udp_sock = -1;

    const char *home = getenv("HOME");
    if (!home) home = "/home/user";
    snprintf(g_daemon.home_dir, sizeof(g_daemon.home_dir), "%s", home);
    snprintf(g_daemon.config_dir, sizeof(g_daemon.config_dir), "%s/.config/aura-connect", home);
    snprintf(g_daemon.config_file, sizeof(g_daemon.config_file), "%s/aura_connect.json", g_daemon.config_dir);
    snprintf(g_daemon.download_dir, sizeof(g_daemon.download_dir), "%s/Downloads/AuraConnect", home);
    snprintf(g_daemon.snapshot_dir, sizeof(g_daemon.snapshot_dir), "%s/Pictures/AuraConnect", home);
    snprintf(g_daemon.runtime_dir, sizeof(g_daemon.runtime_dir), "/tmp/aurade-connect-%d", (int)getuid());
    snprintf(g_daemon.camera_frame_path, sizeof(g_daemon.camera_frame_path), "%s/camera_latest.jpg", g_daemon.runtime_dir);
    snprintf(g_daemon.camera_rgb_path, sizeof(g_daemon.camera_rgb_path), "%s/camera_latest.rgb", g_daemon.runtime_dir);
    snprintf(g_daemon.screen_rgb_path, sizeof(g_daemon.screen_rgb_path), "%s/screen_latest.rgb", g_daemon.runtime_dir);
    snprintf(g_daemon.state_file_path, sizeof(g_daemon.state_file_path), "%s/state.json", g_daemon.runtime_dir);

    mkdir_p(g_daemon.config_dir);
    mkdir_p(g_daemon.download_dir);
    mkdir_p(g_daemon.snapshot_dir);
    mkdir_p(g_daemon.runtime_dir);

    if (gethostname(g_daemon.hostname, sizeof(g_daemon.hostname) - 1) != 0 || !g_daemon.hostname[0]) {
        snprintf(g_daemon.hostname, sizeof(g_daemon.hostname), "AuraDE-PC");
    }
    snprintf(g_daemon.device_id, sizeof(g_daemon.device_id), "aurade-");
    size_t off = strlen(g_daemon.device_id);
    for (size_t i = 0; g_daemon.hostname[i] && off < sizeof(g_daemon.device_id) - 1; i++) {
        g_daemon.device_id[off++] = (char)tolower((unsigned char)g_daemon.hostname[i]);
    }
    g_daemon.device_id[off] = '\0';

    g_daemon.enabled = true;
    snprintf(g_daemon.device_name, sizeof(g_daemon.device_name), "%s", g_daemon.hostname);
    g_daemon.mouse_enabled = true;
    g_daemon.crossmouse_enabled = true;
    snprintf(g_daemon.portal_edge, sizeof(g_daemon.portal_edge), "right");
    g_daemon.portal_resistance = 90;
    g_daemon.pointer_speed = 1.35;
    g_daemon.invert_scroll = false;
    g_daemon.auto_accept_files = true;
    g_daemon.v4l2_enabled = false;
    snprintf(g_daemon.v4l2_device, sizeof(g_daemon.v4l2_device), "/dev/video2");
    g_daemon.commands_arr = build_default_commands();
    g_daemon.cam_fps_ts = now_sec();
    snprintf(g_daemon.cam_facing, sizeof(g_daemon.cam_facing), "back");

    load_config();
    uinput_init(&g_daemon.uinput);
    pw_camera_init();

    char pid_path[300];
    snprintf(pid_path, sizeof(pid_path), "%s/daemon.pid", g_daemon.runtime_dir);
    FILE *pf = fopen(pid_path, "w");
    if (pf) {
        fprintf(pf, "%d\n", (int)getpid());
        fclose(pf);
    }

    write_state_file();

    pthread_t udp_th, tcp_th, http_th, bt_th, clip_th, usb_th, cm_th;
    pthread_create(&udp_th, NULL, udp_server_thread, NULL);
    pthread_create(&tcp_th, NULL, tcp_server_thread, NULL);
    pthread_create(&http_th, NULL, http_server_thread, NULL);
    pthread_create(&bt_th, NULL, bluetooth_server_thread, NULL);
    pthread_create(&clip_th, NULL, clip_sync_watcher_thread, NULL);
    pthread_create(&usb_th, NULL, usb_adb_watcher_thread, NULL);
    pthread_create(&cm_th, NULL, crossmouse_ipc_thread, NULL);

    while (g_daemon.running) {
        sleep(5);
        write_state_file();
    }
    return 0;
}
