#include "screenshot.h"
#include "topbar.h"
#include "../server.h"
#include "../util/apps.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SHOT_REC_STATE_PATH "/tmp/aurade-rec.state"

struct aurade_screenshot {
    aurade_server_t *server;
    struct wl_event_source *rec_poll_timer;
    bool last_recording_state;
};

static uint64_t get_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static bool read_rec_state(pid_t *out_pid, uint64_t *out_start_ms, char *out_file, size_t file_cap) {
    FILE *fp = fopen(SHOT_REC_STATE_PATH, "r");
    if (!fp) return false;

    int pid_i = 0;
    unsigned long long start_llu = 0;
    char fbuf[1024] = {0};
    bool ok = (fscanf(fp, "%d\n%llu\n", &pid_i, &start_llu) == 2);
    if (ok && fgets(fbuf, sizeof(fbuf), fp)) {
        fbuf[strcspn(fbuf, "\r\n")] = '\0';
    }
    fclose(fp);

    if (!ok || pid_i <= 0) {
        unlink(SHOT_REC_STATE_PATH);
        return false;
    }

    if (kill((pid_t)pid_i, 0) != 0) {
        unlink(SHOT_REC_STATE_PATH);
        return false;
    }

    if (out_pid) *out_pid = (pid_t)pid_i;
    if (out_start_ms) *out_start_ms = (uint64_t)start_llu;
    if (out_file && file_cap > 0) snprintf(out_file, file_cap, "%s", fbuf);
    return true;
}

static int rec_poll_cb(void *data) {
    aurade_screenshot_t *shot = data;
    if (!shot) return 0;

    bool is_rec = read_rec_state(NULL, NULL, NULL, 0);
    if (is_rec || shot->last_recording_state != is_rec) {
        shot->last_recording_state = is_rec;
        if (shot->server && shot->server->topbar) {
            if (!is_rec) {
                shot->server->topbar->rec_w = 0;
                shot->server->topbar->rec_h = 0;
                shot->server->topbar->hover_rec = false;
            }
            topbar_render(shot->server->topbar);
        }
        if (shot->server) schedule_all_outputs(shot->server);
    }

    if (shot->rec_poll_timer) {
        wl_event_source_timer_update(shot->rec_poll_timer, is_rec ? 1000 : 1500);
    }
    return 0;
}

static void launch_screenshot_bin(const char *flag) {
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        pid_t gpid = fork();
        if (gpid == 0) {
            setsid();
            const char *candidates[] = {
                "./screenshot/aurade-screenshot",
                "/usr/local/bin/aurade-screenshot",
                "aurade-screenshot",
            };
            for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
                if (i < 2 && access(candidates[i], X_OK) != 0) continue;
                if (flag) execlp(candidates[i], "aurade-screenshot", flag, (char *)NULL);
                else execlp(candidates[i], "aurade-screenshot", (char *)NULL);
            }
            _exit(127);
        }
        _exit(gpid < 0 ? 1 : 0);
    }
    waitpid(pid, NULL, 0);
}

aurade_screenshot_t *screenshot_create(aurade_server_t *server) {
    if (!server) return NULL;
    aurade_screenshot_t *shot = calloc(1, sizeof(*shot));
    if (!shot) return NULL;
    shot->server = server;
    if (server->wl_display) {
        struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
        shot->rec_poll_timer = wl_event_loop_add_timer(loop, rec_poll_cb, shot);
        if (shot->rec_poll_timer) {
            wl_event_source_timer_update(shot->rec_poll_timer, 1500);
        }
    }
    return shot;
}

void screenshot_destroy(aurade_screenshot_t *shot) {
    if (!shot) return;
    if (shot->rec_poll_timer) {
        wl_event_source_remove(shot->rec_poll_timer);
        shot->rec_poll_timer = NULL;
    }
    free(shot);
}

void screenshot_resize(aurade_screenshot_t *shot, int width, int height) {
    (void)shot; (void)width; (void)height;
}

bool screenshot_is_active(aurade_screenshot_t *shot) {
    (void)shot;
    return false;
}

void screenshot_begin(aurade_screenshot_t *shot) {
    (void)shot;
    launch_screenshot_bin(NULL);
}

void screenshot_begin_region(aurade_screenshot_t *shot) {
    (void)shot;
    launch_screenshot_bin("--region");
}

void screenshot_begin_video(aurade_screenshot_t *shot) {
    (void)shot;
    launch_screenshot_bin("--video");
}

void screenshot_capture_full(aurade_screenshot_t *shot) {
    (void)shot;
    launch_screenshot_bin("--full");
}

bool screenshot_is_recording(aurade_screenshot_t *shot) {
    (void)shot;
    return read_rec_state(NULL, NULL, NULL, 0);
}

uint32_t screenshot_get_recording_duration_sec(aurade_screenshot_t *shot) {
    (void)shot;
    uint64_t start_ms = 0;
    if (!read_rec_state(NULL, &start_ms, NULL, 0)) return 0;
    uint64_t now = get_time_ms();
    if (now <= start_ms) return 0;
    return (uint32_t)((now - start_ms) / 1000);
}

void screenshot_start_recording(aurade_screenshot_t *shot) {
    screenshot_begin_video(shot);
}

void screenshot_stop_recording(aurade_screenshot_t *shot) {
    pid_t pid = 0;
    char file[1024] = {0};
    if (read_rec_state(&pid, NULL, file, sizeof(file)) && pid > 0) {
        kill(pid, SIGINT);
    }
    unlink(SHOT_REC_STATE_PATH);
    if (shot) {
        shot->last_recording_state = false;
        if (shot->server && shot->server->topbar) {
            shot->server->topbar->rec_w = 0;
            shot->server->topbar->rec_h = 0;
            shot->server->topbar->hover_rec = false;
            topbar_render(shot->server->topbar);
        }
        if (shot->server) schedule_all_outputs(shot->server);
        if (file[0]) {
            char cmd[2048];
            snprintf(cmd, sizeof(cmd),
                     "notify-send -a 'Screen Recorder' -i 'video-x-generic' "
                     "'Screen Recording Saved' '%s' 2>/dev/null &", file);
            app_launch_command(cmd);
        }
    }
}

bool screenshot_handle_motion(aurade_screenshot_t *shot, double x, double y) {
    (void)shot; (void)x; (void)y;
    return false;
}

bool screenshot_handle_button(aurade_screenshot_t *shot, double x, double y,
                              uint32_t button, bool pressed) {
    (void)shot; (void)x; (void)y; (void)button; (void)pressed;
    return false;
}

bool screenshot_handle_key(aurade_screenshot_t *shot, uint32_t sym, bool pressed) {
    (void)shot; (void)sym; (void)pressed;
    return false;
}

bool screenshot_handle_axis(aurade_screenshot_t *shot, double x, double y, double delta) {
    (void)shot; (void)x; (void)y; (void)delta;
    return false;
}
