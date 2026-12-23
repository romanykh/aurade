#include "music_pill.h"
#include "topbar.h"
#include "dock.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <json-c/json.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define OVERLAY_WIDTH 360.0
#define OVERLAY_HEIGHT 116.0
#define OVERLAY_DUAL_HEIGHT 198.0
#define OVERLAY_RADIUS 26.0
#define CONNECT_API_PORT 54719

static void *phone_media_cmd_worker(void *arg) {
    char *action = (char *)arg;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd >= 0) {
        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(CONNECT_API_PORT);
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        struct timeval tv = {0, 400000};
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            char req[416];
            char body[160];
            int blen = snprintf(body, sizeof(body),
                "{\"action\":\"phone_media_control\",\"media_action\":\"%s\"}", action);
            int rlen = snprintf(req, sizeof(req),
                "POST /api/action HTTP/1.1\r\n"
                "Host: 127.0.0.1:%d\r\n"
                "Content-Type: application/json\r\n"
                "Content-Length: %d\r\n"
                "Connection: close\r\n\r\n%s",
                CONNECT_API_PORT, blen, body);
            if (rlen > 0) {
                ssize_t w = send(fd, req, (size_t)rlen, MSG_NOSIGNAL);
                if (w > 0) {
                    char resp[64];
                    ssize_t r = recv(fd, resp, sizeof(resp), 0);
                    (void)r;
                }
            }
        }
        close(fd);
    }
    free(action);
    return NULL;
}

static void music_pill_send_phone_cmd(const char *action) {
    if (!action || !action[0]) return;
    char *copy = strdup(action);
    if (!copy) return;
    pthread_t th;
    if (pthread_create(&th, NULL, phone_media_cmd_worker, copy) == 0) {
        pthread_detach(th);
    } else {
        free(copy);
    }
}

static bool music_pill_poll_phone(aurade_music_pill_t *pill) {
    if (!pill) return false;
    char path[256];
    snprintf(path, sizeof(path), "/tmp/aurade-connect-%d/state.json", (int)getuid());
    struct stat st;
    if (stat(path, &st) != 0) {
        if (pill->phone_active) {
            pill->phone_active = false;
            pill->phone_playing = false;
            return true;
        }
        return false;
    }
    if (st.st_mtim.tv_sec == pill->last_connect_mtim.tv_sec &&
        st.st_mtim.tv_nsec == pill->last_connect_mtim.tv_nsec) {
        return false;
    }
    pill->last_connect_mtim = st.st_mtim;

    struct json_object *root = json_object_from_file(path);
    if (!root) return false;

    bool changed = false;
    struct json_object *pm = NULL;
    if (json_object_object_get_ex(root, "phone_media", &pm)) {
        struct json_object *v = NULL;
        bool act = json_object_object_get_ex(pm, "active", &v) && json_object_get_boolean(v);
        bool ply = json_object_object_get_ex(pm, "playing", &v) && json_object_get_boolean(v);
        const char *dn = (json_object_object_get_ex(pm, "device_name", &v) && json_object_get_string(v))
                         ? json_object_get_string(v) : "Phone";
        const char *ti = (json_object_object_get_ex(pm, "title", &v) && json_object_get_string(v))
                         ? json_object_get_string(v) : "";
        const char *ar = (json_object_object_get_ex(pm, "artist", &v) && json_object_get_string(v))
                         ? json_object_get_string(v) : "";
        const char *ap = (json_object_object_get_ex(pm, "art_path", &v) && json_object_get_string(v))
                         ? json_object_get_string(v) : "";
        long long aseq = json_object_object_get_ex(pm, "art_seq", &v) ? json_object_get_int64(v) : 0;

        if (act != pill->phone_active || ply != pill->phone_playing ||
            strcmp(ti, pill->phone_title) != 0 || strcmp(ar, pill->phone_artist) != 0 ||
            strcmp(dn, pill->phone_device) != 0) {
            changed = true;
        }
        pill->phone_active = act;
        pill->phone_playing = ply;
        snprintf(pill->phone_device, sizeof(pill->phone_device), "%s", dn);
        snprintf(pill->phone_title, sizeof(pill->phone_title), "%s", ti);
        snprintf(pill->phone_artist, sizeof(pill->phone_artist), "%s", ar);

        if (act && ap[0] && (aseq != pill->phone_art_seq || !pill->phone_art_surface)) {
            aura_image_t *img = aura_image_from_file(ap, 96, 96);
            if (img) {
                if (pill->phone_art_surface) aura_image_unref(pill->phone_art_surface);
                pill->phone_art_surface = img;
                pill->phone_art_seq = aseq;
                changed = true;
            }
        } else if ((!act || !ap[0]) && pill->phone_art_surface) {
            aura_image_unref(pill->phone_art_surface);
            pill->phone_art_surface = NULL;
            pill->phone_art_seq = 0;
            changed = true;
        }
    } else if (pill->phone_active) {
        pill->phone_active = false;
        pill->phone_playing = false;
        changed = true;
    }

    json_object_put(root);
    return changed;
}

static void music_pill_render_overlay(aurade_music_pill_t *pill);
static int music_pill_anim_tick(void *data);

// ---------------------------------------------------------------------------
// Real-time PipeWire/PulseAudio monitor spectrum analyzer (5 Goertzel bands)
// ---------------------------------------------------------------------------
static void *music_pill_audio_thread(void *arg) {
    aurade_music_pill_t *pill = (aurade_music_pill_t *)arg;
    const int N = 256; // 16ms at 16 kHz
    const float sample_rate = 16000.0f;
    static const float band_freqs[5] = { 90.0f, 260.0f, 750.0f, 2000.0f, 4800.0f };
    // Slight weighting to balance pink-noise rolloff of real music
    static const float band_gain[5]  = { 0.85f, 1.00f, 1.25f, 1.65f, 2.20f };

    float coeffs[5];
    for (int b = 0; b < 5; b++) {
        float w = 2.0f * (float)M_PI * band_freqs[b] / sample_rate;
        coeffs[b] = 2.0f * cosf(w);
    }
    float hann[256];
    for (int i = 0; i < N; i++) {
        hann[i] = 0.5f * (1.0f - cosf(2.0f * (float)M_PI * (float)i / (float)(N - 1)));
    }

    int16_t pcm[256];
    float agc_peak = 0.08f;

    while (pill->audio_running) {
        int fd = pill->audio_pipe_fd;
        if (fd < 0) break;

        size_t need = sizeof(pcm);
        size_t got = 0;
        uint8_t *dst = (uint8_t *)pcm;
        while (got < need && pill->audio_running) {
            ssize_t r = read(fd, dst + got, need - got);
            if (r > 0) {
                got += (size_t)r;
            } else if (r < 0 && errno == EINTR) {
                continue;
            } else {
                got = 0;
                break;
            }
        }
        if (got < need || !pill->audio_running) break;

        float mags[5];
        float frame_peak = 0.0f;
        for (int b = 0; b < 5; b++) {
            float c = coeffs[b];
            float s0 = 0.0f, s1 = 0.0f, s2 = 0.0f;
            for (int i = 0; i < N; i++) {
                float x = ((float)pcm[i] / 32768.0f) * hann[i];
                s0 = x + c * s1 - s2;
                s2 = s1;
                s1 = s0;
            }
            float power = s1 * s1 + s2 * s2 - c * s1 * s2;
            if (power < 0.0f) power = 0.0f;
            float mag = (sqrtf(power) / (float)(N * 0.5f)) * band_gain[b];
            mags[b] = mag;
            if (mag > frame_peak) frame_peak = mag;
        }

        // Adaptive gain control: fast rise, slow decay so quiet and loud tracks both bounce cleanly
        if (frame_peak > agc_peak) {
            agc_peak = agc_peak * 0.65f + frame_peak * 0.35f;
        } else {
            agc_peak = agc_peak * 0.988f;
            if (agc_peak < 0.025f) agc_peak = 0.025f;
        }

        pthread_mutex_lock(&pill->audio_lock);
        for (int b = 0; b < 5; b++) {
            float norm = mags[b] / agc_peak;
            if (norm < 0.0f) norm = 0.0f;
            if (norm > 1.0f) norm = 1.0f;
            // Gentle perceptual curve
            pill->audio_target[b] = powf(norm, 0.72f);
        }
        pill->audio_live = true;
        pthread_mutex_unlock(&pill->audio_lock);
    }

    pthread_mutex_lock(&pill->audio_lock);
    pill->audio_live = false;
    for (int b = 0; b < 5; b++) pill->audio_target[b] = 0.0f;
    pthread_mutex_unlock(&pill->audio_lock);
    return NULL;
}

static void music_pill_audio_start(aurade_music_pill_t *pill) {
    if (!pill || pill->audio_running) return;

    int pipefd[2];
    if (pipe(pipefd) != 0) return;

    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return;
    }
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        execlp("parec", "parec",
               "--device=@DEFAULT_SINK@.monitor",
               "--format=s16le",
               "--rate=16000",
               "--channels=1",
               "--latency-msec=25",
               (char *)NULL);
        _exit(127);
    }

    close(pipefd[1]);
    pill->audio_pid = pid;
    pill->audio_pipe_fd = pipefd[0];
    pill->audio_running = true;
    if (pthread_create(&pill->audio_thread, NULL, music_pill_audio_thread, pill) != 0) {
        pill->audio_running = false;
        close(pill->audio_pipe_fd);
        pill->audio_pipe_fd = -1;
        kill(pid, SIGTERM);
        waitpid(pid, NULL, 0);
        pill->audio_pid = -1;
    }
}

static void music_pill_audio_stop(aurade_music_pill_t *pill) {
    if (!pill || !pill->audio_running) return;
    pill->audio_running = false;
    pid_t pid = pill->audio_pid;
    pill->audio_pid = -1;
    if (pid > 0) {
        kill(pid, SIGKILL);
    }
    if (pill->audio_pipe_fd >= 0) {
        close(pill->audio_pipe_fd);
        pill->audio_pipe_fd = -1;
    }
    pthread_detach(pill->audio_thread);
    if (pid > 0) {
        waitpid(pid, NULL, WNOHANG);
    }
    pthread_mutex_lock(&pill->audio_lock);
    pill->audio_live = false;
    for (int b = 0; b < 5; b++) pill->audio_target[b] = 0.0f;
    pthread_mutex_unlock(&pill->audio_lock);
}

static uint64_t get_time_ms(void) {
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (uint64_t)tv.tv_sec * 1000 + (uint64_t)tv.tv_usec / 1000;
}

music_pill_pos_t music_pill_get_pos(aurade_music_pill_t *pill) {
    if (!pill || !pill->server || !pill->server->config.music_pill_enabled) {
        return MUSIC_PILL_POS_DISABLED;
    }
    const char *pos = pill->server->config.music_pill_position;
    if (!pos || !*pos || strcmp(pos, "topbar_center") == 0 || strcmp(pos, "topbar") == 0) {
        return MUSIC_PILL_POS_TOPBAR_CENTER;
    }
    if (strcmp(pos, "dock_left") == 0 || strcmp(pos, "left") == 0) {
        return MUSIC_PILL_POS_DOCK_LEFT;
    }
    if (strcmp(pos, "dock_right") == 0 || strcmp(pos, "right") == 0) {
        return MUSIC_PILL_POS_DOCK_RIGHT;
    }
    if (strcmp(pos, "disabled") == 0 || strcmp(pos, "none") == 0 || strcmp(pos, "off") == 0) {
        return MUSIC_PILL_POS_DISABLED;
    }
    return MUSIC_PILL_POS_TOPBAR_CENTER;
}

// Format microseconds to M:SS
static void format_time(int64_t us, char *buf, size_t sz) {
    if (us < 0) us = 0;
    int total_sec = (int)(us / 1000000);
    int m = total_sec / 60;
    int s = total_sec % 60;
    snprintf(buf, sz, "%d:%02d", m, s);
}

// Load artwork from URI/path into aura_image_t
static void music_pill_load_artwork(aurade_music_pill_t *pill) {
    if (!pill->art_url[0]) {
        if (pill->art_surface) {
            aura_image_unref(pill->art_surface);
            pill->art_surface = NULL;
        }
        pill->loaded_art_path[0] = '\0';
        return;
    }

    const char *filepath = pill->art_url;
    if (strncmp(filepath, "file://", 7) == 0) {
        filepath += 7;
    }

    if (strcmp(pill->loaded_art_path, filepath) == 0 && pill->art_surface) {
        return; // already loaded
    }

    if (pill->art_surface) {
        aura_image_unref(pill->art_surface);
        pill->art_surface = NULL;
    }
    pill->loaded_art_path[0] = '\0';

    aura_image_t *img = aura_image_from_file(filepath, 128, 128);
    if (!img) {
        return;
    }

    pill->art_surface = img;
    snprintf(pill->loaded_art_path, sizeof(pill->loaded_art_path), "%s", filepath);
}

static uint64_t s_resume_ignore_until_ms = 0;

typedef struct {
    GDBusConnection *conn;
    char bus_name[256];
    char cmd[64];
} mpris_cmd_req_t;

static void *mpris_cmd_worker(void *arg) {
    mpris_cmd_req_t *req = arg;
    if (req && req->conn && req->bus_name[0] && req->cmd[0]) {
        GVariant *res = g_dbus_connection_call_sync(
            req->conn,
            req->bus_name,
            "/org/mpris/MediaPlayer2",
            "org.mpris.MediaPlayer2.Player",
            req->cmd,
            NULL,
            NULL,
            G_DBUS_CALL_FLAGS_NONE,
            500,
            NULL,
            NULL);
        if (res) g_variant_unref(res);
    }
    if (req) {
        if (req->conn) g_object_unref(req->conn);
        free(req);
    }
    return NULL;
}

// Send MPRIS player method call ("PlayPause", "Previous", "Next")
static void music_pill_send_cmd(aurade_music_pill_t *pill, const char *cmd) {
    if (!pill || !pill->dbus_conn || !pill->player_bus_name[0] || !cmd || !cmd[0]) return;
    mpris_cmd_req_t *req = calloc(1, sizeof(*req));
    if (req) {
        req->conn = g_object_ref(pill->dbus_conn);
        snprintf(req->bus_name, sizeof(req->bus_name), "%s", pill->player_bus_name);
        snprintf(req->cmd, sizeof(req->cmd), "%s", cmd);
        pthread_t th;
        if (pthread_create(&th, NULL, mpris_cmd_worker, req) == 0) {
            pthread_detach(th);
        } else {
            g_object_unref(req->conn);
            free(req);
        }
    }

    if (strcmp(cmd, "PlayPause") == 0) {
        pill->playing = !pill->playing;
        pill->last_pos_update_ms = get_time_ms();
        if (pill->playing) {
            s_resume_ignore_until_ms = pill->last_pos_update_ms + 2000;
        }
    }

    if (pill->overlay_open) {
        music_pill_render_overlay(pill);
    }
    if (pill->anim_timer) {
        wl_event_source_timer_update(pill->anim_timer, 16);
    }
    if (pill->server) {
        if (pill->server->topbar) topbar_render(pill->server->topbar);
        if (pill->server->dock) dock_render(pill->server->dock);
        schedule_all_outputs(pill->server);
    }
}

// Seek to a specific progress (0.0 to 1.0)
static void music_pill_seek_to(aurade_music_pill_t *pill, double progress) {
    if (!pill || !pill->dbus_conn || !pill->player_bus_name[0] || pill->track_length <= 0) return;
    if (progress < 0.0) progress = 0.0;
    if (progress > 1.0) progress = 1.0;

    int64_t target_us = (int64_t)(progress * (double)pill->track_length);
    pill->track_position = target_us;
    pill->last_pos_update_ms = get_time_ms();

    const char *tid = pill->track_id[0] ? pill->track_id : "/org/mpris/MediaPlayer2/track";
    g_dbus_connection_call(pill->dbus_conn,
                           pill->player_bus_name,
                           "/org/mpris/MediaPlayer2",
                           "org.mpris.MediaPlayer2.Player",
                           "SetPosition",
                           g_variant_new("(ox)", tid, target_us),
                           NULL,
                           G_DBUS_CALL_FLAGS_NONE,
                           500,
                           NULL,
                           NULL,
                           NULL);

    if (pill->overlay_open) {
        music_pill_render_overlay(pill);
    }
    if (pill->anim_timer) {
        wl_event_source_timer_update(pill->anim_timer, 16);
    }
    if (pill->server) schedule_all_outputs(pill->server);
}

// D-Bus signal handler for instant updates
static void on_mpris_signal(GDBusConnection *conn, const gchar *sender_name,
                            const gchar *object_path, const gchar *interface_name,
                            const gchar *signal_name, GVariant *parameters,
                            gpointer user_data) {
    (void)conn; (void)sender_name; (void)object_path;
    (void)interface_name; (void)signal_name; (void)parameters;
    aurade_music_pill_t *pill = user_data;
    if (!pill) return;
    music_pill_update(pill);
    if (pill->anim_timer) {
        wl_event_source_timer_update(pill->anim_timer, 16);
    }
    if (pill->server) {
        if (pill->server->topbar) topbar_render(pill->server->topbar);
        if (pill->server->dock) dock_render(pill->server->dock);
        schedule_all_outputs(pill->server);
    }
}

// Query single MPRIS player via GetAll on org.mpris.MediaPlayer2.Player
static bool music_pill_query_player(aurade_music_pill_t *pill, const char *name) {
    if (!pill || !pill->dbus_conn || !name || !*name) return false;

    GVariant *res = g_dbus_connection_call_sync(pill->dbus_conn,
        name,
        "/org/mpris/MediaPlayer2",
        "org.freedesktop.DBus.Properties",
        "GetAll",
        g_variant_new("(s)", "org.mpris.MediaPlayer2.Player"),
        G_VARIANT_TYPE("(a{sv})"),
        G_DBUS_CALL_FLAGS_NONE,
        80,
        NULL,
        NULL);
    if (!res) return false;

    GVariant *dict_v = NULL;
    g_variant_get(res, "(@a{sv})", &dict_v);
    if (!dict_v) {
        g_variant_unref(res);
        return false;
    }

    GVariantDict dict;
    g_variant_dict_init(&dict, dict_v);

    GVariant *st_var = g_variant_dict_lookup_value(&dict, "PlaybackStatus", G_VARIANT_TYPE_STRING);
    const char *status = st_var ? g_variant_get_string(st_var, NULL) : "";

    GVariant *pos_var = g_variant_dict_lookup_value(&dict, "Position", G_VARIANT_TYPE_INT64);
    int64_t cur_pos = pos_var ? g_variant_get_int64(pos_var) : 0;

    GVariant *meta_var = g_variant_dict_lookup_value(&dict, "Metadata", G_VARIANT_TYPE("a{sv}"));
    bool success = false;

    if (meta_var) {
        GVariantDict meta_dict;
        g_variant_dict_init(&meta_dict, meta_var);

        GVariant *t = g_variant_dict_lookup_value(&meta_dict, "xesam:title", G_VARIANT_TYPE_STRING);
        GVariant *art = g_variant_dict_lookup_value(&meta_dict, "mpris:artUrl", G_VARIANT_TYPE_STRING);
        GVariant *a = g_variant_dict_lookup_value(&meta_dict, "xesam:artist", G_VARIANT_TYPE("as"));
        GVariant *len = g_variant_dict_lookup_value(&meta_dict, "mpris:length", G_VARIANT_TYPE_INT64);
        GVariant *tid = g_variant_dict_lookup_value(&meta_dict, "mpris:trackid", G_VARIANT_TYPE_OBJECT_PATH);

        const char *title_str = t ? g_variant_get_string(t, NULL) : NULL;
        if (title_str && *title_str) {
            snprintf(pill->player_bus_name, sizeof(pill->player_bus_name), "%s", name);
            snprintf(pill->title, sizeof(pill->title), "%s", title_str);

            pill->artist[0] = '\0';
            if (a) {
                GVariantIter *aiter;
                g_variant_get(a, "as", &aiter);
                char *art_entry;
                if (g_variant_iter_loop(aiter, "s", &art_entry)) {
                    snprintf(pill->artist, sizeof(pill->artist), "%s", art_entry);
                }
                g_variant_iter_free(aiter);
                g_variant_unref(a);
            }

            if (art) {
                snprintf(pill->art_url, sizeof(pill->art_url), "%s", g_variant_get_string(art, NULL));
                g_variant_unref(art);
            } else {
                pill->art_url[0] = '\0';
            }

            if (len) {
                pill->track_length = g_variant_get_int64(len);
                g_variant_unref(len);
            } else {
                pill->track_length = 0;
            }

            bool is_playing = (strcmp(status, "Playing") == 0);
            bool track_changed = (strcmp(pill->title, title_str) != 0);

            if (tid) {
                const char *new_tid = g_variant_get_string(tid, NULL);
                if (strcmp(pill->track_id, new_tid) != 0) {
                    track_changed = true;
                }
                snprintf(pill->track_id, sizeof(pill->track_id), "%s", new_tid);
                g_variant_unref(tid);
            } else {
                pill->track_id[0] = '\0';
            }

            static int64_t s_last_dbus_pos = -1;
            uint64_t now_ms = get_time_ms();
            bool was_playing = pill->playing;
            if (!was_playing && is_playing) {
                s_resume_ignore_until_ms = now_ms + 2000;
            }
            if (track_changed || !pill->active) {
                pill->track_position = cur_pos;
                s_last_dbus_pos = cur_pos;
            } else if (cur_pos != s_last_dbus_pos) {
                s_last_dbus_pos = cur_pos;
                if (is_playing && was_playing && now_ms >= s_resume_ignore_until_ms) {
                    if (llabs(cur_pos - pill->track_position) > 1500000) {
                        pill->track_position = cur_pos;
                    }
                } else if (cur_pos < pill->track_position - 1000000) {
                    // Only accept backward seeks while paused or right on resume; never jump forward on resume!
                    pill->track_position = cur_pos;
                }
            }

            pill->last_pos_update_ms = now_ms;
            pill->playing = is_playing;
            pill->active = true;
            success = true;

            music_pill_load_artwork(pill);
        }

        if (t) g_variant_unref(t);
        g_variant_dict_clear(&meta_dict);
        g_variant_unref(meta_var);
    }

    if (st_var) g_variant_unref(st_var);
    if (pos_var) g_variant_unref(pos_var);
    g_variant_dict_clear(&dict);
    g_variant_unref(dict_v);
    g_variant_unref(res);

    return success;
}

// Query MPRIS players on session bus
void music_pill_update(aurade_music_pill_t *pill) {
    if (!pill) return;
    if (!pill->dbus_conn) {
        pill->dbus_conn = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, NULL);
        if (!pill->dbus_conn) return;

        // Subscribe to D-Bus signals for instantaneous reactive updates
        pill->prop_change_sub_id = g_dbus_connection_signal_subscribe(pill->dbus_conn,
            NULL,
            "org.freedesktop.DBus.Properties",
            "PropertiesChanged",
            "/org/mpris/MediaPlayer2",
            NULL,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_mpris_signal,
            pill,
            NULL);

        pill->name_change_sub_id = g_dbus_connection_signal_subscribe(pill->dbus_conn,
            "org.freedesktop.DBus",
            "org.freedesktop.DBus",
            "NameOwnerChanged",
            "/org/freedesktop/DBus",
            NULL,
            G_DBUS_SIGNAL_FLAGS_NONE,
            on_mpris_signal,
            pill,
            NULL);
    }

    // Fast path: if we already have a player_bus_name, query it directly!
    if (pill->player_bus_name[0] != '\0') {
        if (music_pill_query_player(pill, pill->player_bus_name)) {
            return;
        }
        // Player disappeared or closed
        pill->player_bus_name[0] = '\0';
    }

    // Fallback path: ListNames to discover active players
    GVariant *res = g_dbus_connection_call_sync(pill->dbus_conn,
        "org.freedesktop.DBus",
        "/org/freedesktop/DBus",
        "org.freedesktop.DBus",
        "ListNames",
        NULL,
        G_VARIANT_TYPE("(as)"),
        G_DBUS_CALL_FLAGS_NONE,
        80,
        NULL,
        NULL);
    if (!res) {
        pill->active = false;
        pill->playing = false;
        return;
    }

    GVariantIter *iter;
    g_variant_get(res, "(as)", &iter);
    char *name;
    bool found_active = false;

    while (g_variant_iter_loop(iter, "s", &name)) {
        if (strncmp(name, "org.mpris.MediaPlayer2.", 23) == 0 &&
            strcmp(name, "org.mpris.MediaPlayer2.playerctld") != 0) {
            if (music_pill_query_player(pill, name)) {
                found_active = true;
                break;
            }
        }
    }

    g_variant_iter_free(iter);
    g_variant_unref(res);

    if (!found_active) {
        pill->active = false;
        pill->playing = false;
        pill->player_bus_name[0] = '\0';
    }
}

// Animation tick for waveform, spring opening morph, and display updates
static int music_pill_anim_tick(void *data) {
    aurade_music_pill_t *pill = data;
    if (!pill) return 0;

    // Pump GLib default main context so GDBus PropertiesChanged / NameOwnerChanged signals fire immediately!
    while (g_main_context_iteration(NULL, FALSE)) {}

    uint64_t now_ms = get_time_ms();
    static uint64_t last_mpris_poll_ms = 0;
    // D-Bus signals (PropertiesChanged, NameOwnerChanged) update state reactively.
    // Periodic poll runs every 3 seconds to catch drift or missed events.
    if (now_ms - last_mpris_poll_ms >= 3000) {
        last_mpris_poll_ms = now_ms;
        music_pill_update(pill);
    }
    if (now_ms - pill->last_phone_poll_ms >= 450) {
        pill->last_phone_poll_ms = now_ms;
        if (music_pill_poll_phone(pill)) {
            if (pill->overlay_open) music_pill_render_overlay(pill);
            if (pill->server && pill->server->topbar) topbar_render(pill->server->topbar);
            if (pill->server) schedule_all_outputs(pill->server);
        }
    }

    // Step spring simulation if opening or closing
    if (pill->is_animating) {
        bool active = spring_simulation_step(&pill->expand_spring, 0.016);
        pill->expand_progress = pill->expand_spring.current_pos;
        if (pill->expand_progress < 0.0) pill->expand_progress = 0.0;
        if (pill->expand_progress > 1.05) pill->expand_progress = 1.05;

        if (!active || pill->expand_spring.settled) {
            pill->is_animating = false;
            if (!pill->expanding && pill->expand_progress <= 0.02) {
                pill->overlay_open = false;
                pill->expand_progress = 0.0;
                wlr_scene_node_set_enabled(&pill->overlay_scene->node, false);
                if (pill->blur_node) wlr_scene_node_set_enabled(&pill->blur_node->node, false);
                if (pill->server && pill->server->topbar) {
                    topbar_render(pill->server->topbar);
                }
            } else if (pill->expanding) {
                pill->expand_progress = 1.0;
            }
        }
    }

    // Advance track position smoothly between queries when playing
    if (pill->playing && pill->last_pos_update_ms > 0) {
        uint64_t diff_ms = now_ms - pill->last_pos_update_ms;
        if (diff_ms > 250) diff_ms = 250;
        pill->track_position += (int64_t)diff_ms * 1000;
        if (pill->track_length > 0 && pill->track_position > pill->track_length) {
            pill->track_position = pill->track_length;
        }
    }
    pill->last_pos_update_ms = now_ms;

    if (pill->playing && !pill->audio_running) {
        music_pill_audio_start(pill);
    } else if (!pill->playing && pill->audio_running) {
        music_pill_audio_stop(pill);
    }

    bool tb_hidden = (pill->server && pill->server->topbar &&
                      pill->server->topbar->hide_anim >= 0.995);
    bool visible_anim = pill->is_animating || pill->overlay_open ||
                        (pill->playing && !tb_hidden);

    if (visible_anim) {
        pill->waveform_phase += 0.055;
        if (pill->waveform_phase > 2.0 * M_PI * 100.0) {
            pill->waveform_phase = 0.0;
        }

        if (pill->playing) {
            float targets[5];
            bool live = false;
            pthread_mutex_lock(&pill->audio_lock);
            live = pill->audio_live;
            for (int b = 0; b < 5; b++) targets[b] = pill->audio_target[b];
            pthread_mutex_unlock(&pill->audio_lock);

            if (live) {
                for (int b = 0; b < 5; b++) {
                    float cur = pill->audio_bands[b];
                    float tgt = targets[b];
                    // Fast punch on beat attack, smooth organic decay
                    float alpha = (tgt > cur) ? 0.42f : 0.16f;
                    pill->audio_bands[b] = cur + (tgt - cur) * alpha;
                }
            }
        } else {
            for (int b = 0; b < 5; b++) {
                pill->audio_bands[b] *= 0.78f;
            }
        }

        music_pill_pos_t pos = music_pill_get_pos(pill);
        if (pos == MUSIC_PILL_POS_TOPBAR_CENTER && pill->server && pill->server->topbar) {
            if (!tb_hidden && (!pill->overlay_open || pill->is_animating)) {
                topbar_render(pill->server->topbar);
            }
        } else if ((pos == MUSIC_PILL_POS_DOCK_LEFT || pos == MUSIC_PILL_POS_DOCK_RIGHT) &&
                   pill->server && pill->server->dock) {
            dock_render(pill->server->dock);
        }

        if (pill->overlay_open) {
            music_pill_render_overlay(pill);
        }

        // Schedule hardware redraw on every frame so animation is 60fps!
        if (pill->server) {
            schedule_all_outputs(pill->server);
        }
    }

    int next_delay;
    if (pill->is_animating || (pill->playing && !tb_hidden) || (pill->playing && pill->overlay_open)) {
        next_delay = 16;
    } else if (pill->overlay_open) {
        next_delay = 100;
    } else if (pill->playing) {
        next_delay = 250;
    } else {
        next_delay = 1000;
    }
    if (pill->anim_timer) {
        wl_event_source_timer_update(pill->anim_timer, next_delay);
    }
    return 0;
}

aurade_music_pill_t *music_pill_create(aurade_server_t *server) {
    aurade_music_pill_t *pill = calloc(1, sizeof(*pill));
    pill->server = server;
    pill->available = true;
    pill->hover_control = 0;
    pill->start_pill_w = 180.0;
    pill->start_pill_h = 21.0;
    pill->audio_pid = -1;
    pill->audio_pipe_fd = -1;
    pthread_mutex_init(&pill->audio_lock, NULL);

    // Create overlay buffer & scene on overlay_tree (above desktop & windows)
    if (nvg_renderer_available()) {
        pill->overlay_nvg_buf = nvg_buffer_create((int)OVERLAY_WIDTH, (int)OVERLAY_HEIGHT);
    }
    struct wlr_scene_tree *mp_tree = server->popup_tree ? server->popup_tree : server->overlay_tree;
    pill->overlay_scene = wlr_scene_buffer_create(mp_tree, NULL);
    pill->blur_node = wlr_scene_blur_create(mp_tree, (int)OVERLAY_WIDTH, (int)OVERLAY_HEIGHT);
    if (pill->blur_node) {
        wlr_scene_node_place_below(&pill->blur_node->node, &pill->overlay_scene->node);
        wlr_scene_blur_set_corner_radius(pill->blur_node, (int)OVERLAY_RADIUS);
        wlr_scene_blur_set_liquid_glass(pill->blur_node, server->config.glass_music_pill.liquid_glass);
        wlr_scene_blur_set_strength(pill->blur_node, (float)server->config.glass_music_pill.blur);
        wlr_scene_node_set_enabled(&pill->blur_node->node, false);
    }
    pill->overlay_open = false;
    wlr_scene_node_set_enabled(&pill->overlay_scene->node, false);

    // Initial update
    music_pill_update(pill);

    // Animation timer on Wayland event loop
    struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
    pill->anim_timer = wl_event_loop_add_timer(loop, music_pill_anim_tick, pill);
    if (pill->anim_timer) {
        wl_event_source_timer_update(pill->anim_timer, 16);
    }

    return pill;
}

void music_pill_destroy(aurade_music_pill_t *pill) {
    if (!pill) return;
    music_pill_audio_stop(pill);
    pthread_mutex_destroy(&pill->audio_lock);
    if (pill->anim_timer) wl_event_source_remove(pill->anim_timer);
    if (pill->art_surface) aura_image_unref(pill->art_surface);
    if (pill->phone_art_surface) aura_image_unref(pill->phone_art_surface);
    if (pill->overlay_nvg_buf) {
        nvg_buffer_destroy(pill->overlay_nvg_buf);
        pill->overlay_nvg_buf = NULL;
    }
    if (pill->dbus_conn) {
        if (pill->prop_change_sub_id) g_dbus_connection_signal_unsubscribe(pill->dbus_conn, pill->prop_change_sub_id);
        if (pill->name_change_sub_id) g_dbus_connection_signal_unsubscribe(pill->dbus_conn, pill->name_change_sub_id);
        g_object_unref(pill->dbus_conn);
    }
    free(pill);
}

static void nvg_draw_equalizer_waveform(NVGcontext *vg, float cx, float cy, float h,
                                        const aurade_music_pill_t *pill) {
    const int bars = 5;
    float bar_w = 2.4f, gap = 2.2f;
    float total_w = bars * bar_w + (bars - 1) * gap;
    float start_x = cx - total_w * 0.5f;
    bool playing = pill && pill->playing;
    bool live = pill && pill->audio_live;
    double phase = pill ? pill->waveform_phase : 0.0;
    static const double freqs[5] = { 1.5, 1.1, 1.9, 1.3, 1.7 };
    static const double phase_offsets[5] = { 0.0, 1.3, 2.7, 0.8, 3.5 };
    static const double weights[5] = { 0.92, 0.85, 1.0, 0.85, 0.78 };
    float ar, ag, ab;
    nvg_get_accent_color(&ar, &ag, &ab);
    nvgFillColor(vg, nvgRGBAf(ar, ag, ab, playing ? 1.0f : 0.65f));
    for (int i = 0; i < bars; i++) {
        float bx = start_x + i * (bar_w + gap);
        float bh;
        if (playing && live) {
            float lvl = pill->audio_bands[i];
            if (lvl < 0.0f) lvl = 0.0f;
            if (lvl > 1.0f) lvl = 1.0f;
            bh = 2.5f + lvl * (h - 2.5f);
        } else if (playing) {
            double beat = sin(phase * 1.6);
            if (beat < 0.0) beat = 0.0;
            double wave = 0.5 + 0.5 * sin(phase * freqs[i] + phase_offsets[i]);
            bh = (float)(2.8 + (0.35 * beat + 0.65 * wave) * (h - 3.5) * weights[i]);
        } else {
            bh = 2.5f;
        }
        if (bh < 2.5f) bh = 2.5f;
        if (bh > h) bh = h;
        float by = cy + (h - bh) * 0.5f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, bx, by, bar_w, bh, bar_w * 0.5f);
        nvgFill(vg);
    }
}

static void nvg_draw_mp_button(NVGcontext *vg, float cx, float cy, float r, int icon_type, bool hovered) {
    if (hovered) {
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, r);
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.22f));
        nvgFill(vg);
    }
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, hovered ? 1.0f : 0.88f));
    if (icon_type == 1) {
        float sz = r * 0.72f;
        nvgBeginPath(vg);
        nvgRect(vg, cx - sz * 0.75f, cy - sz * 0.65f, sz * 0.22f, sz * 1.3f);
        nvgFill(vg);
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx + sz * 0.65f, cy - sz * 0.65f);
        nvgLineTo(vg, cx - sz * 0.35f, cy);
        nvgLineTo(vg, cx + sz * 0.65f, cy + sz * 0.65f);
        nvgClosePath(vg);
        nvgFill(vg);
    } else if (icon_type == 2) {
        float sz = r * 0.78f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - sz * 0.50f, cy - sz * 0.65f);
        nvgLineTo(vg, cx + sz * 0.65f, cy);
        nvgLineTo(vg, cx - sz * 0.50f, cy + sz * 0.65f);
        nvgClosePath(vg);
        nvgFill(vg);
    } else if (icon_type == 3) {
        float sz = r * 0.72f, bw = sz * 0.32f, gap = sz * 0.24f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - gap * 0.5f - bw, cy - sz * 0.65f, bw, sz * 1.3f, 1.5f);
        nvgRoundedRect(vg, cx + gap * 0.5f, cy - sz * 0.65f, bw, sz * 1.3f, 1.5f);
        nvgFill(vg);
    } else if (icon_type == 4) {
        float sz = r * 0.72f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - sz * 0.65f, cy - sz * 0.65f);
        nvgLineTo(vg, cx + sz * 0.35f, cy);
        nvgLineTo(vg, cx - sz * 0.65f, cy + sz * 0.65f);
        nvgClosePath(vg);
        nvgFill(vg);
        nvgBeginPath(vg);
        nvgRect(vg, cx + sz * 0.53f, cy - sz * 0.65f, sz * 0.22f, sz * 1.3f);
        nvgFill(vg);
    }
}

static void nvg_draw_marquee_text(NVGcontext *vg, const char *text, float size, bool bold,
                                  float r, float g, float b, float a,
                                  float x, float cy, float max_w, double phase_rad) {
    if (!vg || !text || !text[0] || max_w <= 4.0f) return;
    float tw = nvg_text_width(vg, text, size, bold);
    if (tw <= max_w) {
        nvg_draw_text_clamped(vg, text, size, bold, r, g, b, a, x, cy, max_w);
        return;
    }
    nvgSave(vg);
    nvgIntersectScissor(vg, x, cy - size, max_w, size * 2.0f);
    float gap = 36.0f;
    float cycle_dist = tw + gap;
    float speed = 28.0f;
    double t = phase_rad / (0.055 * 60.0); // seconds from 60fps waveform_phase
    double pause_s = 1.6;
    double cycle_s = pause_s + (double)(cycle_dist / speed);
    double ph = fmod(t, cycle_s);
    float off = (ph > pause_s) ? (float)((ph - pause_s) * speed) : 0.0f;
    nvg_draw_text(vg, text, size, bold, r, g, b, a, x - off, cy, false, true);
    if (off > 0.0f) {
        nvg_draw_text(vg, text, size, bold, r, g, b, a, x - off + cycle_dist, cy, false, true);
    }
    nvgRestore(vg);
}

static void nvg_draw_compact_pill_content(NVGcontext *vg, aurade_music_pill_t *pill,
                                          float fx, float fy, float fw, float fh, float alpha) {
    if (!vg || !pill || alpha <= 0.01f) return;
    bool use_phone = (!pill->active && pill->phone_active);
    const char *c_title = use_phone ? pill->phone_title : pill->title;
    const char *c_artist = use_phone ? pill->phone_artist : pill->artist;
    aura_image_t *c_art = use_phone ? pill->phone_art_surface : pill->art_surface;

    char label[256];
    if (c_artist[0]) snprintf(label, sizeof(label), "%s  •  %s", c_title, c_artist);
    else snprintf(label, sizeof(label), "%s", c_title[0] ? c_title : "Media");

    double icon_sz = 15.0, wave_w = 22.0, pad = 8.0, gap = 8.0;
    double text_w = use_phone
        ? ((double)fw - (pad + icon_sz + gap + pad))
        : ((double)fw - (pad + icon_sz + gap + gap + wave_w + pad));
    if (text_w < 20.0) text_w = 20.0;

    nvgSave(vg);
    nvgGlobalAlpha(vg, alpha);

    float ix = fx + (float)pad, iy = fy + (fh - (float)icon_sz) * 0.5f, isz = (float)icon_sz;
    int art_img = c_art ? nvg_image_from_aura(vg, c_art) : 0;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, ix, iy, isz, isz, 3.5f);
    if (art_img > 0) {
        nvgFillPaint(vg, nvgImagePattern(vg, ix, iy, isz, isz, 0.0f, art_img, 1.0f));
        nvgFill(vg);
    } else {
        float ar, ag, ab;
        nvg_get_accent_color(&ar, &ag, &ab);
        nvgFillPaint(vg, nvgLinearGradient(vg, ix, iy, ix + isz, iy + isz,
                                           nvgRGBAf(fminf(1.0f, ar * 1.12f + 0.06f), fminf(1.0f, ag * 1.12f + 0.06f), fminf(1.0f, ab * 1.12f + 0.06f), 1.0f),
                                           nvgRGBAf(ar * 0.72f, ag * 0.72f, ab * 0.72f, 1.0f)));
        nvgFill(vg);
        nvg_draw_music_note_icon(vg, ix + isz * 0.5f, iy + isz * 0.5f, isz * 0.75f, nvgRGBAf(1, 1, 1, 0.95f));
    }

    float tx = ix + isz + (float)gap;
    nvg_draw_marquee_text(vg, label, 11.5f, true, 1.0f, 1.0f, 1.0f, 0.94f,
                          tx, fy + fh * 0.5f, (float)text_w, pill->waveform_phase);
    if (!use_phone) {
        nvg_draw_equalizer_waveform(vg, tx + (float)text_w + (float)gap + (float)wave_w * 0.5f,
                                    fy + (fh - 11.0f) * 0.5f, 11.0f, pill);
    }
    nvgRestore(vg);
}

void music_pill_render_topbar_nvg(aurade_music_pill_t *pill, NVGcontext *vg, int topbar_w, int topbar_h) {
    if (!pill || (!pill->active && !pill->phone_active) || !vg) {
        if (pill) { pill->pill_w = 0; pill->pill_h = 0; }
        return;
    }

    bool merged = (pill->server && pill->server->topbar && topbar_is_merged(pill->server->topbar));
    double h = merged ? fmin((double)topbar_h - 14.0, 30.0) : 21.0;
    if (h < 21.0) h = 21.0;
    double y = (topbar_h - h) / 2.0;

    bool use_phone = (!pill->active && pill->phone_active);
    const char *c_title = use_phone ? pill->phone_title : pill->title;
    const char *c_artist = use_phone ? pill->phone_artist : pill->artist;
    char label[256];
    if (c_artist[0]) snprintf(label, sizeof(label), "%s  •  %s", c_title, c_artist);
    else snprintf(label, sizeof(label), "%s", c_title[0] ? c_title : "Media");

    if (strcmp(pill->cached_label, label) != 0 || pill->cached_label_w <= 0.0) {
        snprintf(pill->cached_label, sizeof(pill->cached_label), "%s", label);
        pill->cached_label_w = (double)nvg_text_width(vg, label, 11.5f, true);
    }
    double text_w = pill->cached_label_w;
    if (text_w > 180.0) text_w = 180.0;
    if (text_w < 60.0) text_w = 60.0;

    double icon_sz = 15.0, wave_w = 22.0, pad = 8.0, gap = 8.0;
    double w = use_phone
        ? (pad + icon_sz + gap + text_w + pad)
        : (pad + icon_sz + gap + text_w + gap + wave_w + pad);
    double x = (topbar_w - w) / 2.0;

    if (merged && pill->server && pill->server->topbar) {
        // Place cleanly in the empty left area of the merged shelf so it never overlaps centered dock icons
        aurade_topbar_t *tb = pill->server->topbar;
        double left_x = 14.0;
        if (tb->sysmenu_w > 0.0) {
            left_x = tb->sysmenu_x + tb->sysmenu_w + 12.0;
        } else if (pill->server->dock && pill->server->dock->item_count > 0) {
            aurade_dock_t *dk = pill->server->dock;
            double rcx = dk->items[0].rest_center_x > 0.0 ? dk->items[0].rest_center_x : dk->items[0].center_x;
            double rsz = dk->base_icon_size > 0 ? (double)dk->base_icon_size : dk->items[0].width;
            if (rcx > 0.0 && rcx < (double)topbar_w * 0.25 && rsz > 0.0) {
                left_x = rcx + rsz * 0.5 + 14.0;
            }
        }
        x = left_x;
    }

    pill->pill_x = x; pill->pill_y = y; pill->pill_w = w; pill->pill_h = h;
    pill->start_pill_w = w; pill->start_pill_h = h;
    if (pill->overlay_open) return;

    float fx = (float)x, fy = (float)y, fw = (float)w, fh = (float)h, fr = fh * 0.5f;
    nvg_draw_drop_shadow(vg, fx, fy, fw, fh, fr, 5.0f, 0.40f);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, fx, fy, fw, fh, fr);
    if (pill->server && (pill->server->config.blur_dock || pill->server->config.liquid_glass)) {
        float ta = pill->hover_topbar_pill ? 0.36f : 0.28f;
        float ba = pill->hover_topbar_pill ? 0.48f : 0.40f;
        nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh,
                                           nvgRGBAf(0.14f, 0.16f, 0.22f, ta),
                                           nvgRGBAf(0.06f, 0.07f, 0.10f, ba)));
        nvgFill(vg);
        nvg_draw_refractive_glass_rim(vg, fx, fy, fw, fh, fr, 0.85f);
    } else {
        nvgFillColor(vg, pill->hover_topbar_pill ? nvgRGBAf(0.08f, 0.08f, 0.11f, 0.98f)
                                                 : nvgRGBAf(0.04f, 0.04f, 0.06f, 0.94f));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, pill->hover_topbar_pill ? 0.28f : 0.16f));
        nvgStrokeWidth(vg, 0.75f);
        nvgStroke(vg);
    }

    nvg_draw_compact_pill_content(vg, pill, fx, fy, fw, fh, 1.0f);
}

// ---------------------------------------------------------------------------
// TOPBAR RENDERING (Center Dynamic Island)
// ---------------------------------------------------------------------------

static void music_pill_render_overlay(aurade_music_pill_t *pill) {
    if (!pill || !pill->overlay_nvg_buf || !pill->overlay_scene) return;

    double p = pill->expand_progress;
    if (p < 0.0) p = 0.0;
    if (p > 1.05) p = 1.05;

    double start_w = pill->start_pill_w > 50.0 ? pill->start_pill_w : 180.0;
    double start_h = pill->start_pill_h > 15.0 ? pill->start_pill_h : 21.0;

    bool dual = (pill->active && pill->phone_active);
    bool phone_only = (!pill->active && pill->phone_active);
    double target_h = dual ? OVERLAY_DUAL_HEIGHT : (phone_only ? 80.0 : OVERLAY_HEIGHT);

    if (pill->overlay_nvg_buf && pill->overlay_nvg_buf->height != (int)target_h) {
        nvg_buffer_resize(pill->overlay_nvg_buf, (int)OVERLAY_WIDTH, (int)target_h);
    }

    // Morph dimensions from compact pill -> expanded card
    double curr_w = start_w + (OVERLAY_WIDTH - start_w) * p;
    double curr_h = start_h + (target_h - start_h) * p;
    double curr_r = (start_h / 2.0) + (OVERLAY_RADIUS - (start_h / 2.0)) * p;

    double screen_w = (pill->server && pill->server->screen_width > 0) ?
                      (double)pill->server->screen_width : 1920.0;
    bool tb_bottom = (pill->server && pill->server->topbar && topbar_is_bottom(pill->server->topbar));
    bool tb_merged = (pill->server && pill->server->topbar && topbar_is_merged(pill->server->topbar));
    double tb_hide = (pill->server && pill->server->topbar) ? pill->server->topbar->hide_anim : 0.0;
    double tb_h = (pill->server && pill->server->topbar) ? (double)pill->server->topbar->height : 28.0;
    int scene_x = (int)((screen_w - OVERLAY_WIDTH) / 2.0);
    int scene_y = 3 - (int)lround(tb_h * tb_hide);
    double bx = (OVERLAY_WIDTH - curr_w) / 2.0;
    double by = 0.0;
    if (tb_bottom && pill->server && pill->server->topbar) {
        double tb_y = (double)topbar_effective_y(pill->server->topbar) + tb_h * tb_hide;
        double end_bottom = tb_y - 8.0;
        double start_bottom = tb_y + pill->pill_y + start_h;
        double cur_bottom = start_bottom + (end_bottom - start_bottom) * p;
        scene_y = (int)lround(cur_bottom - curr_h);
        if (scene_y < 8) scene_y = 8;
        by = 0.0;
        if (tb_merged && pill->pill_w > 0.0) {
            scene_x = (int)lround(pill->pill_x);
            if (scene_x < 10) scene_x = 10;
            if (scene_x + (int)OVERLAY_WIDTH > (int)screen_w - 10) {
                scene_x = (int)screen_w - (int)OVERLAY_WIDTH - 10;
            }
            bx = 0.0;
        }
    }
    wlr_scene_node_set_position(&pill->overlay_scene->node, scene_x, scene_y);

    // Global screen hit test coordinates for the capsule
    pill->overlay_x = (double)scene_x + bx;
    pill->overlay_y = (double)scene_y + by;
    pill->overlay_w = curr_w;
    pill->overlay_h = curr_h;

    glass_element_t gmp = pill->server ? pill->server->config.glass_music_pill : (glass_element_t){ 0.85, 1.0, true };
    bool glass_enabled = (gmp.blur > 0.01 || gmp.liquid_glass);
    if (pill->blur_node) {
        if (glass_enabled && pill->overlay_open && curr_w >= 8.0 && curr_h >= 8.0) {
            int bw = (int)round(curr_w);
            int bh = (int)round(curr_h);
            int br = (int)round(curr_r);
            int max_r = (bw < bh ? bw : bh) / 2;
            if (br > max_r) br = max_r;
            wlr_scene_node_set_position(&pill->blur_node->node,
                                        scene_x + (int)round(bx),
                                        scene_y + (int)round(by));
            wlr_scene_blur_set_size(pill->blur_node, bw, bh);
            wlr_scene_blur_set_corner_radius(pill->blur_node, br);
            wlr_scene_blur_set_liquid_glass(pill->blur_node, gmp.liquid_glass);
            wlr_scene_blur_set_strength(pill->blur_node, (float)gmp.blur);
            wlr_scene_node_raise_to_top(&pill->overlay_scene->node);
            wlr_scene_node_place_below(&pill->blur_node->node, &pill->overlay_scene->node);
            wlr_scene_node_set_enabled(&pill->blur_node->node, true);
        } else {
            wlr_scene_node_set_enabled(&pill->blur_node->node, false);
        }
    }

    if (pill->overlay_nvg_buf && nvg_renderer_available()) {
        NVGcontext *vg = nvg_buffer_begin(pill->overlay_nvg_buf);
        if (vg) {
            const style_rule_t *sr_mp = pill->server ? styles_get(pill->server->styles, "music-pill", STYLE_STATE_NORMAL) : NULL;
            float fbx = (float)bx, fby = (float)by, fcw = (float)curr_w, fch = (float)curr_h;
            float fcr = (sr_mp && sr_mp->has_border_radius) ? sr_mp->border_radius : (float)curr_r;
            float fp = (float)p;
            if (fp > 0.05f) {
                nvg_draw_drop_shadow(vg, fbx + 2.0f, fby + 2.0f, fcw - 4.0f, fch - 4.0f, fcr, 10.0f * fp, 0.50f * fp);
            }
            nvgBeginPath(vg);
            nvgRoundedRect(vg, fbx, fby, fcw, fch, fcr);
            if (sr_mp && (sr_mp->has_bg || sr_mp->has_bg_grad)) {
                if (sr_mp->has_bg_grad) {
                    nvgFillPaint(vg, nvgLinearGradient(vg, fbx, fby, fbx, fby + fch,
                                                       nvgRGBAf(sr_mp->bg_grad_start.r, sr_mp->bg_grad_start.g,
                                                                sr_mp->bg_grad_start.b, sr_mp->bg_grad_start.a),
                                                       nvgRGBAf(sr_mp->bg_grad_end.r, sr_mp->bg_grad_end.g,
                                                                sr_mp->bg_grad_end.b, sr_mp->bg_grad_end.a)));
                } else {
                    nvgFillColor(vg, nvgRGBAf(sr_mp->bg.r, sr_mp->bg.g, sr_mp->bg.b, sr_mp->bg.a));
                }
                nvgFill(vg);
                style_color_t bc = sr_mp->has_border_color ? sr_mp->border_color : (style_color_t){1, 1, 1, 0.20f};
                nvgStrokeColor(vg, nvgRGBAf(bc.r, bc.g, bc.b, bc.a));
                nvgStrokeWidth(vg, sr_mp->has_border_width ? sr_mp->border_width : 1.0f);
                nvgStroke(vg);
            } else if (glass_enabled) {
                float fop = (float)gmp.opacity;
                nvgFillPaint(vg, nvgLinearGradient(vg, fbx, fby, fbx, fby + fch,
                                                   nvgRGBAf(0.22f, 0.22f, 0.24f, 0.12f * fop),
                                                   nvgRGBAf(0.10f, 0.10f, 0.12f, 0.20f * fop)));
                nvgFill(vg);
                nvg_draw_refractive_glass_rim(vg, fbx, fby, fcw, fch, fcr, 0.85f);
            } else {
                nvgFillColor(vg, nvgRGBAf(0.04f, 0.04f, 0.06f, 0.96f));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.18f + 0.10f * fp));
                nvgStrokeWidth(vg, 0.85f);
                nvgStroke(vg);
            }

            if (fp < 0.35f) {
                float compact_a = 1.0f - (fp / 0.35f);
                if (compact_a > 1.0f) compact_a = 1.0f;
                nvg_draw_compact_pill_content(vg, pill, fbx, fby, fcw, (float)start_h, compact_a);
            }

            if (fp > 0.20f) {
                float ca = (fp - 0.20f) / 0.80f;
                if (ca > 1.0f) ca = 1.0f;
                nvgSave(vg);
                nvgGlobalAlpha(vg, ca);

                float mar, mag, mab;
                nvg_get_accent_color(&mar, &mag, &mab);

                /* Reset hit-test rects before drawing */
                pill->prev_btn_r = 0; pill->play_btn_r = 0; pill->next_btn_r = 0;
                pill->seek_bar_w = 0;
                pill->p_prev_r = 0; pill->p_play_r = 0; pill->p_next_r = 0;

                if (!phone_only) {
                    float art_x = fbx + 16.0f, art_y = fby + 14.0f, art_sz = 48.0f;
                    int art_img = pill->art_surface ? nvg_image_from_aura(vg, pill->art_surface) : 0;
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, art_x, art_y, art_sz, art_sz, 10.0f);
                    if (art_img > 0) {
                        nvgFillPaint(vg, nvgImagePattern(vg, art_x, art_y, art_sz, art_sz, 0.0f, art_img, 1.0f));
                        nvgFill(vg);
                        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.15f));
                        nvgStrokeWidth(vg, 1.0f);
                        nvgStroke(vg);
                    } else {
                        nvgFillPaint(vg, nvgLinearGradient(vg, art_x, art_y, art_x + art_sz, art_y + art_sz,
                                                           nvgRGBAf(fminf(1.0f, mar * 1.12f + 0.06f), fminf(1.0f, mag * 1.12f + 0.06f), fminf(1.0f, mab * 1.12f + 0.06f), 1.0f),
                                                           nvgRGBAf(mar * 0.72f, mag * 0.72f, mab * 0.72f, 1.0f)));
                        nvgFill(vg);
                        nvg_draw_music_note_icon(vg, art_x + art_sz * 0.5f, art_y + art_sz * 0.5f, art_sz * 0.65f, nvgRGBAf(1, 1, 1, 0.96f));
                    }

                    float tx = art_x + art_sz + 12.0f;
                    nvg_draw_marquee_text(vg, pill->title[0] ? pill->title : "Music", 13.5f, true, 1.0f, 1.0f, 1.0f, 0.98f, tx, fby + 22.0f, 145.0f, pill->waveform_phase);
                    nvg_draw_marquee_text(vg, pill->artist[0] ? pill->artist : "Media Player", 11.0f, false, 1.0f, 1.0f, 1.0f, 0.65f, tx, fby + 38.0f, 145.0f, pill->waveform_phase);

                    float sy = fby + 52.0f;
                    nvgBeginPath(vg);
                    nvgCircle(vg, tx + 3.0f, sy, 2.5f);
                    nvgFillColor(vg, pill->playing ? nvgRGBAf(mar, mag, mab, 0.95f) : nvgRGBAf(0.70f, 0.70f, 0.75f, 0.75f));
                    nvgFill(vg);
                    nvg_draw_text_clamped(vg, pill->playing ? "Playing" : "Paused", 9.5f, true, 1.0f, 1.0f, 1.0f, 0.60f, tx + 10.0f, sy, 80.0f);

                    pill->prev_btn_x = curr_w - 110.0; pill->prev_btn_y = 38.0; pill->prev_btn_r = 13.0;
                    pill->play_btn_x = curr_w - 74.0;  pill->play_btn_y = 38.0; pill->play_btn_r = 16.0;
                    pill->next_btn_x = curr_w - 38.0;  pill->next_btn_y = 38.0; pill->next_btn_r = 13.0;
                    nvg_draw_mp_button(vg, fbx + (float)pill->prev_btn_x, fby + (float)pill->prev_btn_y, (float)pill->prev_btn_r, 1, pill->hover_control == 1);
                    nvg_draw_mp_button(vg, fbx + (float)pill->play_btn_x, fby + (float)pill->play_btn_y, (float)pill->play_btn_r, pill->playing ? 3 : 2, pill->hover_control == 2);
                    nvg_draw_mp_button(vg, fbx + (float)pill->next_btn_x, fby + (float)pill->next_btn_y, (float)pill->next_btn_r, 4, pill->hover_control == 3);

                    // Seek bar
                    pill->seek_bar_x = 18.0; pill->seek_bar_y = 86.0; pill->seek_bar_w = curr_w - 36.0; pill->seek_bar_h = 18.0;
                    double prog = 0.0;
                    if (pill->is_seeking) prog = pill->seek_drag_progress;
                    else if (pill->track_length > 0) prog = (double)pill->track_position / (double)pill->track_length;
                    if (prog < 0.0) prog = 0.0;
                    if (prog > 1.0) prog = 1.0;

                    float sbx = fbx + (float)pill->seek_bar_x, sby = fby + (float)pill->seek_bar_y, sbw = (float)pill->seek_bar_w;
                    char el_str[32], rem_str[32];
                    format_time(pill->is_seeking ? (int64_t)(prog * pill->track_length) : pill->track_position, el_str, sizeof(el_str));
                    if (pill->track_length > 0) format_time(pill->track_length, rem_str, sizeof(rem_str));
                    else snprintf(rem_str, sizeof(rem_str), "--:--");
                    nvg_draw_text(vg, el_str, 10.0f, false, 1.0f, 1.0f, 1.0f, 0.75f, sbx, sby, false, true);
                    float rw = nvg_text_width(vg, rem_str, 10.0f, false);
                    nvg_draw_text(vg, rem_str, 10.0f, false, 1.0f, 1.0f, 1.0f, 0.75f, sbx + sbw - rw, sby, false, true);

                    float tr_x = sbx + 32.0f, tr_w = sbw - 64.0f;
                    float tr_h = pill->hover_seek_bar ? 5.0f : 3.5f;
                    float tr_y = sby - tr_h * 0.5f, tr_r = tr_h * 0.5f;
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, tr_x, tr_y, tr_w, tr_h, tr_r);
                    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.18f));
                    nvgFill(vg);
                    float fw = tr_w * (float)prog;
                    if (fw > 0.5f) {
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, tr_x, tr_y, fw, tr_h, tr_r);
                        nvgFillPaint(vg, nvgLinearGradient(vg, tr_x, tr_y, tr_x + fw, tr_y,
                                                           nvgRGBAf(mar, mag, mab, 0.95f),
                                                           nvgRGBAf(fminf(1.0f, mar * 1.15f + 0.12f),
                                                                    fminf(1.0f, mag * 1.15f + 0.12f),
                                                                    fminf(1.0f, mab * 1.15f + 0.12f), 1.0f)));
                        nvgFill(vg);
                    }
                    nvgBeginPath(vg);
                    nvgCircle(vg, tr_x + fw, sby, pill->hover_seek_bar ? 5.5f : 4.0f);
                    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 1.0f));
                    nvgFill(vg);
                }

                /* Phone Media section (standalone when phone_only, or stacked below when dual) */
                if (pill->phone_active) {
                    float py_off = dual ? (float)(OVERLAY_HEIGHT + 2.0) : 0.0f;
                    if (dual) {
                        nvgBeginPath(vg);
                        nvgMoveTo(vg, fbx + 16.0f, fby + py_off);
                        nvgLineTo(vg, fbx + fcw - 16.0f, fby + py_off);
                        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.12f));
                        nvgStrokeWidth(vg, 1.0f);
                        nvgStroke(vg);
                        py_off += 14.0f;
                    } else {
                        py_off = 16.0f;
                    }

                    float art_x = fbx + 16.0f, art_y = fby + py_off, art_sz = 48.0f;
                    int p_art_img = pill->phone_art_surface ? nvg_image_from_aura(vg, pill->phone_art_surface) : 0;
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, art_x, art_y, art_sz, art_sz, 10.0f);
                    if (p_art_img > 0) {
                        nvgFillPaint(vg, nvgImagePattern(vg, art_x, art_y, art_sz, art_sz, 0.0f, p_art_img, 1.0f));
                        nvgFill(vg);
                        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.15f));
                        nvgStrokeWidth(vg, 1.0f);
                        nvgStroke(vg);
                    } else {
                        nvgFillPaint(vg, nvgLinearGradient(vg, art_x, art_y, art_x + art_sz, art_y + art_sz,
                                                           nvgRGBAf(0.18f, 0.62f, 0.98f, 1.0f),
                                                           nvgRGBAf(0.36f, 0.36f, 0.90f, 1.0f)));
                        nvgFill(vg);
                        nvg_draw_music_note_icon(vg, art_x + art_sz * 0.5f, art_y + art_sz * 0.5f, art_sz * 0.65f, nvgRGBAf(1, 1, 1, 0.96f));
                    }

                    float tx = art_x + art_sz + 12.0f;
                    nvg_draw_text_clamped(vg, pill->phone_title[0] ? pill->phone_title : "Phone Audio",
                                          13.5f, true, 1.0f, 1.0f, 1.0f, 0.98f, tx, art_y + 8.0f, 145.0f);
                    nvg_draw_text_clamped(vg, pill->phone_artist[0] ? pill->phone_artist : (pill->phone_device[0] ? pill->phone_device : "Android"),
                                          11.0f, false, 1.0f, 1.0f, 1.0f, 0.65f, tx, art_y + 24.0f, 145.0f);

                    float sy = art_y + 39.0f;
                    nvgBeginPath(vg);
                    nvgCircle(vg, tx + 3.0f, sy, 2.5f);
                    nvgFillColor(vg, pill->phone_playing ? nvgRGBAf(0.24f, 0.84f, 0.48f, 0.95f) : nvgRGBAf(0.70f, 0.70f, 0.75f, 0.75f));
                    nvgFill(vg);
                    char pstat[96];
                    snprintf(pstat, sizeof(pstat), "%s • %s",
                             pill->phone_device[0] ? pill->phone_device : "Phone",
                             pill->phone_playing ? "Playing" : "Paused");
                    nvg_draw_text_clamped(vg, pstat, 9.5f, true, 1.0f, 1.0f, 1.0f, 0.65f, tx + 10.0f, sy, 138.0f);

                    double p_btn_y = (double)py_off + 24.0;
                    pill->p_prev_x = curr_w - 110.0; pill->p_prev_y = p_btn_y; pill->p_prev_r = 13.0;
                    pill->p_play_x = curr_w - 74.0;  pill->p_play_y = p_btn_y; pill->p_play_r = 16.0;
                    pill->p_next_x = curr_w - 38.0;  pill->p_next_y = p_btn_y; pill->p_next_r = 13.0;
                    nvg_draw_mp_button(vg, fbx + (float)pill->p_prev_x, fby + (float)pill->p_prev_y, (float)pill->p_prev_r, 1, pill->phone_hover_control == 1);
                    nvg_draw_mp_button(vg, fbx + (float)pill->p_play_x, fby + (float)pill->p_play_y, (float)pill->p_play_r, pill->phone_playing ? 3 : 2, pill->phone_hover_control == 2);
                    nvg_draw_mp_button(vg, fbx + (float)pill->p_next_x, fby + (float)pill->p_next_y, (float)pill->p_next_r, 4, pill->phone_hover_control == 3);
                }

                nvgRestore(vg);
            }
            nvg_buffer_end(pill->overlay_nvg_buf, pill->overlay_scene);
            return;
        }
    }

}

void music_pill_collapse(aurade_music_pill_t *pill) {
    if (!pill || !pill->overlay_open) return;
    spring_config_t spring = {
        .mass = 1.0,
        .stiffness = 360.0,
        .damping = 0.86,
        .velocity_threshold = 0.005,
        .position_threshold = 0.002,
    };
    spring_simulation_start(&pill->expand_spring, &spring, pill->expand_progress, 0.0, 0.0);
    pill->is_animating = true;
    pill->expanding = false;
    pill->hover_control = 0;
    pill->hover_seek_bar = false;
    if (pill->anim_timer) {
        wl_event_source_timer_update(pill->anim_timer, 16);
    }
    if (pill->server) schedule_all_outputs(pill->server);
}

bool music_pill_is_expanded(aurade_music_pill_t *pill) {
    return pill && pill->overlay_open;
}

bool music_pill_overlay_owns(aurade_music_pill_t *pill, double x, double y) {
    if (!pill || !pill->overlay_open) return false;
    return (x >= pill->overlay_x && x <= pill->overlay_x + pill->overlay_w &&
            y >= pill->overlay_y && y <= pill->overlay_y + pill->overlay_h);
}

bool music_pill_handle_overlay_motion(aurade_music_pill_t *pill, double x, double y) {
    if (!pill || !pill->overlay_open) return false;
    double lx = x - pill->overlay_x;
    double ly = y - pill->overlay_y;

    int hover = 0;
    int phover = 0;
    if (pill->prev_btn_r > 0 && hypot(lx - pill->prev_btn_x, ly - pill->prev_btn_y) <= pill->prev_btn_r + 2.0) {
        hover = 1;
    } else if (pill->play_btn_r > 0 && hypot(lx - pill->play_btn_x, ly - pill->play_btn_y) <= pill->play_btn_r + 2.0) {
        hover = 2;
    } else if (pill->next_btn_r > 0 && hypot(lx - pill->next_btn_x, ly - pill->next_btn_y) <= pill->next_btn_r + 2.0) {
        hover = 3;
    } else if (pill->p_prev_r > 0 && hypot(lx - pill->p_prev_x, ly - pill->p_prev_y) <= pill->p_prev_r + 2.0) {
        phover = 1;
    } else if (pill->p_play_r > 0 && hypot(lx - pill->p_play_x, ly - pill->p_play_y) <= pill->p_play_r + 2.0) {
        phover = 2;
    } else if (pill->p_next_r > 0 && hypot(lx - pill->p_next_x, ly - pill->p_next_y) <= pill->p_next_r + 2.0) {
        phover = 3;
    } else if (pill->seek_bar_w > 0) {
        double track_x = pill->seek_bar_x + 36.0;
        double track_w = pill->seek_bar_w - 72.0;
        if (lx >= track_x && lx <= track_x + track_w &&
            ly >= pill->seek_bar_y - 4.0 && ly <= pill->seek_bar_y + pill->seek_bar_h + 4.0) {
            hover = 4;
        } else if (lx >= 0 && lx <= pill->overlay_w && ly >= 0 && ly <= pill->overlay_h) {
            hover = 5;
        }
    }

    bool seek_hover = (hover == 4);
    if (hover != pill->hover_control || phover != pill->phone_hover_control || seek_hover != pill->hover_seek_bar) {
        pill->hover_control = hover;
        pill->phone_hover_control = phover;
        pill->hover_seek_bar = seek_hover;
        music_pill_render_overlay(pill);
        if (pill->server) schedule_all_outputs(pill->server);
    }
    return true;
}

bool music_pill_handle_overlay_click(aurade_music_pill_t *pill, double x, double y) {
    if (!pill || !pill->overlay_open) return false;
    double lx = x - pill->overlay_x;
    double ly = y - pill->overlay_y;

    if (pill->prev_btn_r > 0 && hypot(lx - pill->prev_btn_x, ly - pill->prev_btn_y) <= pill->prev_btn_r + 8.0) {
        music_pill_send_cmd(pill, "Previous");
        return true;
    }
    if (pill->play_btn_r > 0 && hypot(lx - pill->play_btn_x, ly - pill->play_btn_y) <= pill->play_btn_r + 8.0) {
        music_pill_send_cmd(pill, "PlayPause");
        return true;
    }
    if (pill->next_btn_r > 0 && hypot(lx - pill->next_btn_x, ly - pill->next_btn_y) <= pill->next_btn_r + 8.0) {
        music_pill_send_cmd(pill, "Next");
        return true;
    }

    if (pill->p_prev_r > 0 && hypot(lx - pill->p_prev_x, ly - pill->p_prev_y) <= pill->p_prev_r + 8.0) {
        music_pill_send_phone_cmd("previous");
        return true;
    }
    if (pill->p_play_r > 0 && hypot(lx - pill->p_play_x, ly - pill->p_play_y) <= pill->p_play_r + 8.0) {
        pill->phone_playing = !pill->phone_playing;
        music_pill_send_phone_cmd("play_pause");
        music_pill_render_overlay(pill);
        if (pill->server) schedule_all_outputs(pill->server);
        return true;
    }
    if (pill->p_next_r > 0 && hypot(lx - pill->p_next_x, ly - pill->p_next_y) <= pill->p_next_r + 8.0) {
        music_pill_send_phone_cmd("next");
        return true;
    }

    // Seeking click on seekbar
    if (pill->seek_bar_w > 0) {
        double track_x = pill->seek_bar_x + 36.0;
        double track_w = pill->seek_bar_w - 72.0;
        if (lx >= track_x && lx <= track_x + track_w &&
            ly >= pill->seek_bar_y - 4.0 && ly <= pill->seek_bar_y + pill->seek_bar_h + 4.0) {
            double pr = (lx - track_x) / track_w;
            music_pill_seek_to(pill, pr);
            return true;
        }
    }

    // Clicking elsewhere on the expanded island collapses it
    music_pill_collapse(pill);
    return true;
}

bool music_pill_handle_topbar_motion(aurade_music_pill_t *pill, double x, double y) {
    if (!pill || (!pill->active && !pill->phone_active) || pill->pill_w <= 0) return false;
    bool inside = (x >= pill->pill_x && x <= pill->pill_x + pill->pill_w &&
                   y >= pill->pill_y && y <= pill->pill_y + pill->pill_h);

    if (inside != pill->hover_topbar_pill) {
        pill->hover_topbar_pill = inside;
        return true;
    }
    return false;
}

bool music_pill_handle_topbar_click(aurade_music_pill_t *pill, double x, double y) {
    if (!pill || (!pill->active && !pill->phone_active) || pill->pill_w <= 0) return false;
    if (x >= pill->pill_x && x <= pill->pill_x + pill->pill_w &&
        y >= pill->pill_y && y <= pill->pill_y + pill->pill_h) {

        if (pill->overlay_open && !pill->is_animating) {
            music_pill_collapse(pill);
        } else if (!pill->overlay_open) {
            // Trigger bouncy spring opening morph animation!
            spring_config_t spring = {
                .mass = 1.0,
                .stiffness = 340.0,
                .damping = 0.86,
                .velocity_threshold = 0.005,
                .position_threshold = 0.002,
            };
            spring_simulation_start(&pill->expand_spring, &spring, 0.0, 1.0, 0.0);
            pill->is_animating = true;
            pill->expanding = true;
            pill->overlay_open = true;
            pill->expand_progress = 0.0;
            wlr_scene_node_set_enabled(&pill->overlay_scene->node, true);
            music_pill_render_overlay(pill);
            if (pill->anim_timer) {
                wl_event_source_timer_update(pill->anim_timer, 16);
            }
            if (pill->server) schedule_all_outputs(pill->server);
        }
        return true;
    }
    return false;
}


static void music_pill_dock_button_centers(double w, double h, double *cx1, double *cx2, double *cx3) {
    double art_sz = h - 12.0;
    if (art_sz < 24.0) art_sz = 24.0;
    double area_x0 = 7.0 + art_sz + 4.0;
    double area_x1 = w - 6.0;
    double mid = (area_x0 + area_x1) * 0.5;
    double step = fmin(28.0, (area_x1 - area_x0) / 3.1);
    if (cx1) *cx1 = mid - step;
    if (cx2) *cx2 = mid;
    if (cx3) *cx3 = mid + step;
}

void music_pill_render_dock(aurade_music_pill_t *pill, NVGcontext *vg, double x, double y, double w, double h) {
    if (!pill || (!pill->active && !pill->phone_active) || !vg || w <= 4.0 || h <= 4.0) return;

    bool is_3d = (pill->server && strcmp(pill->server->config.dock_theme, DOCK_THEME_TABLE_3D) == 0);
    float fx = (float)x, fy = (float)y, fw = (float)w, fh = (float)h;
    float rad = is_3d ? fminf(13.0f, fh * 0.24f) : fminf(16.0f, fh * 0.45f);

    if (is_3d) {
        // Translucent frosted glass mini-player matching icon height on the 3D mirror dock
        nvg_draw_drop_shadow(vg, fx, fy + 2.0f, fw, fh, rad, 10.0f, 0.36f);

        // Smoked translucent glass body
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh, rad);
        nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh,
                                           nvgRGBAf(0.24f, 0.27f, 0.34f, pill->hover_dock_pill ? 0.52f : 0.44f),
                                           nvgRGBAf(0.08f, 0.10f, 0.14f, pill->hover_dock_pill ? 0.64f : 0.56f)));
        nvgFill(vg);

        // Subtle glass top specular sheen
        nvgSave(vg);
        nvgIntersectScissor(vg, fx + 1.0f, fy + 1.0f, fw - 2.0f, fh * 0.45f);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx + 1.0f, fy + 1.0f, fw - 2.0f, fh - 2.0f, rad - 1.0f);
        nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh * 0.45f,
                                           nvgRGBAf(1.0f, 1.0f, 1.0f, pill->hover_dock_pill ? 0.22f : 0.15f),
                                           nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f)));
        nvgFill(vg);
        nvgRestore(vg);

        // Crisp Liquid Glass refractive border
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx + 0.5f, fy + 0.5f, fw - 1.0f, fh - 1.0f, rad);
        nvgStrokePaint(vg, nvgLinearGradient(vg, fx, fy, fx + fw * 0.35f, fy + fh,
                                             nvgRGBAf(1.0f, 1.0f, 1.0f, 0.40f),
                                             nvgRGBAf(1.0f, 1.0f, 1.0f, 0.12f)));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    } else {
        // Subtle glass pill container inside modern/plank dock
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh, rad);
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, pill->hover_dock_pill ? 0.14f : 0.08f));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.16f));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    }

    // Album art thumbnail on the left
    double art_sz = h - 12.0;
    if (art_sz < 24.0) art_sz = 24.0;
    float ax = fx + 7.0f;
    float ay = fy + (fh - (float)art_sz) * 0.5f;
    float as = (float)art_sz;
    float arad = is_3d ? 8.0f : 8.0f;

    if (is_3d) {
        nvg_draw_drop_shadow(vg, ax, ay + 1.0f, as, as, arad, 4.0f, 0.35f);
    }

    if (pill->art_surface) {
        int img = nvg_image_from_aura(vg, pill->art_surface);
        if (img > 0) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, ax, ay, as, as, arad);
            nvgFillPaint(vg, nvgImagePattern(vg, ax, ay, as, as, 0.0f, img, 1.0f));
            nvgFill(vg);
        } else {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, ax, ay, as, as, arad);
            nvgFillColor(vg, nvgRGBAf(0.24f, 0.52f, 0.96f, 0.85f));
            nvgFill(vg);
        }
    } else {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, ax, ay, as, as, arad);
        nvgFillPaint(vg, nvgLinearGradient(vg, ax, ay, ax + as, ay + as,
                                           nvgRGBAf(0.28f, 0.58f, 0.96f, 0.92f),
                                           nvgRGBAf(0.18f, 0.24f, 0.54f, 0.92f)));
        nvgFill(vg);
    }

    if (is_3d) {
        // Subtle glossy diagonal glass reflection on album cover
        nvgSave(vg);
        nvgIntersectScissor(vg, ax, ay, as, as);
        nvgBeginPath(vg);
        nvgMoveTo(vg, ax, ay);
        nvgLineTo(vg, ax + as, ay);
        nvgLineTo(vg, ax + as, ay + as * 0.32f);
        nvgLineTo(vg, ax, ay + as * 0.54f);
        nvgClosePath(vg);
        nvgFillPaint(vg, nvgLinearGradient(vg, ax, ay, ax, ay + as * 0.54f,
                                           nvgRGBAf(1.0f, 1.0f, 1.0f, 0.24f),
                                           nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f)));
        nvgFill(vg);
        nvgRestore(vg);

        nvgBeginPath(vg);
        nvgRoundedRect(vg, ax + 0.5f, ay + 0.5f, as - 1.0f, as - 1.0f, arad);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.26f));
        nvgStrokeWidth(vg, 0.9f);
        nvgStroke(vg);
    }

    // Centered media transport buttons matching music_pill_handle_dock_motion
    double b1 = 0, b2 = 0, b3 = 0;
    music_pill_dock_button_centers(w, h, &b1, &b2, &b3);
    float cy = fy + fh * 0.5f;
    float cx1 = fx + (float)b1;
    float cx2 = fx + (float)b2;
    float cx3 = fx + (float)b3;

    float cxs[3] = { cx1, cx2, cx3 };
    for (int i = 0; i < 3; i++) {
        bool hov = (pill->dock_hover_control == i + 1);
        if (is_3d) {
            float br = (i == 1) ? 13.5f : 11.0f;
            // Subtle translucent glass disc behind each button
            nvgBeginPath(vg);
            nvgCircle(vg, cxs[i], cy, br);
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, hov ? 0.26f : (i == 1 ? 0.14f : 0.08f)));
            nvgFill(vg);
            nvgStrokePaint(vg, nvgLinearGradient(vg, cxs[i], cy - br, cxs[i], cy + br,
                                                 nvgRGBAf(1.0f, 1.0f, 1.0f, hov ? 0.48f : 0.24f),
                                                 nvgRGBAf(1.0f, 1.0f, 1.0f, 0.06f)));
            nvgStrokeWidth(vg, 0.9f);
            nvgStroke(vg);
        } else if (hov) {
            nvgBeginPath(vg);
            nvgCircle(vg, cxs[i], cy, i == 1 ? 13.0f : 11.0f);
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.20f));
            nvgFill(vg);
        }
    }

    // Prev icon (centered on cx1)
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, pill->dock_hover_control == 1 ? 1.0f : 0.90f));
    nvgBeginPath(vg);
    nvgRect(vg, cx1 - 4.8f, cy - 4.5f, 1.8f, 9.0f);
    nvgMoveTo(vg, cx1 - 2.6f, cy);
    nvgLineTo(vg, cx1 + 4.0f, cy - 4.5f);
    nvgLineTo(vg, cx1 + 4.0f, cy + 4.5f);
    nvgClosePath(vg);
    nvgFill(vg);

    // Play / Pause icon (centered on cx2)
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, pill->dock_hover_control == 2 ? 1.0f : 0.96f));
    nvgBeginPath(vg);
    if (pill->playing) {
        nvgRoundedRect(vg, cx2 - 4.5f, cy - 5.5f, 3.0f, 11.0f, 1.0f);
        nvgRoundedRect(vg, cx2 + 1.5f, cy - 5.5f, 3.0f, 11.0f, 1.0f);
    } else {
        nvgMoveTo(vg, cx2 - 3.5f, cy - 6.0f);
        nvgLineTo(vg, cx2 + 5.5f, cy);
        nvgLineTo(vg, cx2 - 3.5f, cy + 6.0f);
        nvgClosePath(vg);
    }
    nvgFill(vg);

    // Next icon (centered on cx3)
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, pill->dock_hover_control == 3 ? 1.0f : 0.90f));
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx3 + 2.6f, cy);
    nvgLineTo(vg, cx3 - 4.0f, cy - 4.5f);
    nvgLineTo(vg, cx3 - 4.0f, cy + 4.5f);
    nvgClosePath(vg);
    nvgRect(vg, cx3 + 3.0f, cy - 4.5f, 1.8f, 9.0f);
    nvgFill(vg);
}

bool music_pill_handle_dock_motion(aurade_music_pill_t *pill, double x, double y) {
    if (!pill || (!pill->active && !pill->phone_active) || pill->dock_pill_w <= 0) return false;
    bool inside = (x >= pill->dock_pill_x && x <= pill->dock_pill_x + pill->dock_pill_w &&
                   y >= pill->dock_pill_y && y <= pill->dock_pill_y + pill->dock_pill_h);

    int hover_ctrl = 0;
    if (inside) {
        double lx = x - pill->dock_pill_x;
        double cx1 = 0, cx2 = 0, cx3 = 0;
        music_pill_dock_button_centers(pill->dock_pill_w, pill->dock_pill_h, &cx1, &cx2, &cx3);
        if (fabs(lx - cx1) <= 12.0) hover_ctrl = 1;
        else if (fabs(lx - cx2) <= 14.0) hover_ctrl = 2;
        else if (fabs(lx - cx3) <= 12.0) hover_ctrl = 3;
    }

    if (inside != pill->hover_dock_pill || hover_ctrl != pill->dock_hover_control) {
        pill->hover_dock_pill = inside;
        pill->dock_hover_control = hover_ctrl;
        return true;
    }
    return false;
}

bool music_pill_handle_dock_click(aurade_music_pill_t *pill, double x, double y) {
    if (!pill || (!pill->active && !pill->phone_active) || pill->dock_pill_w <= 0) return false;
    if (x >= pill->dock_pill_x && x <= pill->dock_pill_x + pill->dock_pill_w &&
        y >= pill->dock_pill_y && y <= pill->dock_pill_y + pill->dock_pill_h) {

        if (pill->dock_hover_control == 1) {
            music_pill_send_cmd(pill, "Previous");
        } else if (pill->dock_hover_control == 3) {
            music_pill_send_cmd(pill, "Next");
        } else {
            music_pill_send_cmd(pill, "PlayPause");
        }
        return true;
    }
    return false;
}
