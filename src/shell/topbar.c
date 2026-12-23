#include "topbar.h"
#include "dock.h"
#include "launchpad.h"
#include "control_center.h"
#include "../ext/extension.h"
#include "music_pill.h"
#include "notifications.h"
#include "screenshot.h"
#include "mission_control.h"
#include "wallpaper.h"
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <glob.h>

// system menu geometry. The menu lives in its own scene buffer parented to the
// overlay tree so it paints above windows, the dock, and other shell chrome.
#define POWER_MENU_BUFFER_W 288
#define POWER_MENU_BUFFER_H 256
#define POWER_MENU_PANEL_X 10.0
#define POWER_MENU_PANEL_Y 10.0
#define POWER_MENU_PANEL_W 268.0
#define POWER_MENU_PANEL_H 228.0
#define POWER_MENU_CONFIRM_H 138.0
#define POWER_MENU_SCENE_X 4
#define POWER_MENU_SCENE_Y TOPBAR_HEIGHT
#define POWER_MENU_ROW_H 32.0
#define POWER_MENU_ITEM_COUNT 6
#define POWER_MENU_PAD 16.0
#define POWER_BUTTON_GAP 10.0
#define POWER_BUTTON_H 34.0
#define POWER_BUTTON_W ((POWER_MENU_PANEL_W - POWER_MENU_PAD * 2.0 - POWER_BUTTON_GAP) * 0.5)
#define POWER_BUTTON_X0 (POWER_MENU_PANEL_X + POWER_MENU_PAD)
#define POWER_BUTTON_X1 (POWER_BUTTON_X0 + POWER_BUTTON_W + POWER_BUTTON_GAP)

static const double power_row_y[POWER_MENU_ITEM_COUNT] = { 22.0, 60.0, 92.0, 124.0, 156.0, 194.0 };
static const power_action_t power_row_action[POWER_MENU_ITEM_COUNT] = {
    POWER_ACTION_SETTINGS, POWER_ACTION_LOCK, POWER_ACTION_SLEEP, POWER_ACTION_RESTART,
    POWER_ACTION_SHUTDOWN, POWER_ACTION_LOGOUT
};
static const char *const power_row_label[POWER_MENU_ITEM_COUNT] = {
    "System Settings…", "Lock Screen", "Sleep", "Restart…", "Shut Down…", "Log Out…"
};

static void power_menu_render(aurade_topbar_t *bar);
static void power_menu_perform(aurade_topbar_t *bar, power_action_t action);
static void bat_menu_render(aurade_topbar_t *bar);
static void topbar_open_bat_menu(aurade_topbar_t *bar);
static void res_menu_render(aurade_topbar_t *bar);
static void topbar_open_res_menu(aurade_topbar_t *bar);
static void topbar_close_res_menu(aurade_topbar_t *bar);
static void topbar_close_bat_menu(aurade_topbar_t *bar);

#define BAT_MENU_BUFFER_W 304
#define BAT_MENU_BUFFER_H 298
#define BAT_MENU_PANEL_X  12.0
#define BAT_MENU_PANEL_Y  8.0
#define BAT_MENU_PANEL_W  280.0
#define BAT_MENU_PANEL_H  276.0
#define BAT_MENU_SCENE_Y  TOPBAR_HEIGHT

typedef struct {
    bool found;
    int capacity;
    char status[32];      // Charging, Discharging, Full, Not charging
    bool charging;
    double power_w;       // Watts (0 if unavailable)
    int time_min;         // Estimated minutes to full / empty (-1 if unknown)
    int charge_limit;     // Charge threshold % (-1 if unavailable)
    int health_pct;       // Battery health % (-1 if unavailable)
} bat_details_t;

static long read_sysfs_long(const char *dir, const char *file) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, file);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    long v = -1;
    if (fscanf(f, "%ld", &v) != 1) v = -1;
    fclose(f);
    return v;
}

static bool read_battery_details(bat_details_t *out) {
    memset(out, 0, sizeof(*out));
    out->time_min = -1;
    out->charge_limit = -1;
    out->health_pct = -1;

    glob_t g;
    if (glob("/sys/class/power_supply/BAT*", 0, NULL, &g) != 0 || g.gl_pathc == 0) {
        return false;
    }

    const char *dir = g.gl_pathv[0];
    long cap = read_sysfs_long(dir, "capacity");
    if (cap >= 0 && cap <= 100) {
        out->found = true;
        out->capacity = (int)cap;
    }

    char p[512];
    snprintf(p, sizeof(p), "%s/status", dir);
    FILE *f = fopen(p, "r");
    if (f) {
        if (fgets(out->status, sizeof(out->status), f)) {
            out->status[strcspn(out->status, "\r\n")] = '\0';
            out->charging = (strcmp(out->status, "Charging") == 0);
        }
        fclose(f);
    }

    long power_now = read_sysfs_long(dir, "power_now");
    long energy_now = read_sysfs_long(dir, "energy_now");
    long energy_full = read_sysfs_long(dir, "energy_full");
    long energy_design = read_sysfs_long(dir, "energy_full_design");

    long current_now = read_sysfs_long(dir, "current_now");
    long voltage_now = read_sysfs_long(dir, "voltage_now");
    long charge_now = read_sysfs_long(dir, "charge_now");
    long charge_full = read_sysfs_long(dir, "charge_full");
    long charge_design = read_sysfs_long(dir, "charge_full_design");

    if (power_now > 0) {
        out->power_w = (double)power_now / 1e6;
    } else if (current_now > 0 && voltage_now > 0) {
        out->power_w = ((double)current_now / 1e6) * ((double)voltage_now / 1e6);
    }

    if (energy_full > 0 && energy_design > 0) {
        out->health_pct = (int)lround(100.0 * (double)energy_full / (double)energy_design);
    } else if (charge_full > 0 && charge_design > 0) {
        out->health_pct = (int)lround(100.0 * (double)charge_full / (double)charge_design);
    }
    if (out->health_pct > 100) out->health_pct = 100;

    if (strcmp(out->status, "Discharging") == 0) {
        if (energy_now > 0 && power_now > 0) {
            out->time_min = (int)lround(((double)energy_now / (double)power_now) * 60.0);
        } else if (charge_now > 0 && current_now > 0) {
            out->time_min = (int)lround(((double)charge_now / (double)current_now) * 60.0);
        }
    } else if (out->charging) {
        if (energy_full > energy_now && power_now > 0) {
            out->time_min = (int)lround(((double)(energy_full - energy_now) / (double)power_now) * 60.0);
        } else if (charge_full > charge_now && current_now > 0) {
            out->time_min = (int)lround(((double)(charge_full - charge_now) / (double)current_now) * 60.0);
        }
    }

    long lim = read_sysfs_long(dir, "charge_control_end_threshold");
    if (lim > 0 && lim <= 100) out->charge_limit = (int)lim;

    globfree(&g);
    return out->found;
}

static int read_active_power_profile(void) {
    char buf[64] = {0};
    FILE *fp = popen("powerprofilesctl get 2>/dev/null", "r");
    if (fp) {
        if (fgets(buf, sizeof(buf), fp)) {
            buf[strcspn(buf, "\r\n \t")] = '\0';
        }
        pclose(fp);
    }
    if (!buf[0]) {
        FILE *f = fopen("/sys/firmware/acpi/platform_profile", "r");
        if (f) {
            if (fgets(buf, sizeof(buf), f)) buf[strcspn(buf, "\r\n \t")] = '\0';
            fclose(f);
        }
    }
    if (strcmp(buf, "power-saver") == 0 || strcmp(buf, "low-power") == 0 || strcmp(buf, "quiet") == 0) return 0;
    if (strcmp(buf, "performance") == 0) return 2;
    return 1; // balanced
}

static void apply_power_profile(int profile) {
    const char *pp = (profile == 0) ? "power-saver" : (profile == 2 ? "performance" : "balanced");
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "powerprofilesctl set %s 2>/dev/null", pp);
    app_launch_command(cmd);
}

static bool read_battery(int *capacity, bool *charging) {
    static uint64_t last_check_ms = 0;
    static bool cached_found = false;
    static int cached_cap = 0;
    static bool cached_charging = false;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ms = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;

    if (last_check_ms > 0 && (now_ms - last_check_ms < 1500)) {
        if (!cached_found) return false;
        *capacity = cached_cap;
        *charging = cached_charging;
        return true;
    }
    last_check_ms = now_ms;

    glob_t g;
    if (glob("/sys/class/power_supply/BAT*", 0, NULL, &g) != 0) {
        cached_found = false;
        return false;
    }

    bool found = false;
    for (size_t i = 0; i < g.gl_pathc && !found; i++) {
        char path[512];
        snprintf(path, sizeof(path), "%s/capacity", g.gl_pathv[i]);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        int cap = -1;
        if (fscanf(f, "%d", &cap) == 1 && cap >= 0 && cap <= 100) {
            *capacity = cap;
            cached_cap = cap;
            found = true;
        }
        fclose(f);

        snprintf(path, sizeof(path), "%s/status", g.gl_pathv[i]);
        f = fopen(path, "r");
        if (f) {
            char status[32] = {0};
            if (fscanf(f, "%31s", status) == 1) {
                *charging = (strcmp(status, "Charging") == 0 ||
                             strcmp(status, "Full") == 0);
                cached_charging = *charging;
            }
            fclose(f);
        }
    }
    globfree(&g);
    cached_found = found;
    return found;
}

#define MAX_CPU_SENSORS 32

typedef struct {
    char paths[MAX_CPU_SENSORS][256];
    bool is_core[MAX_CPU_SENSORS];
    int count;
    uint64_t last_discovered_ms;
} cpu_sensor_cache_t;

static cpu_sensor_cache_t g_cpu_sensors = {0};

static uint64_t get_time_monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void discover_cpu_sensors(cpu_sensor_cache_t *sc) {
    sc->count = 0;
    glob_t g;
    if (glob("/sys/class/hwmon/hwmon*", 0, NULL, &g) != 0) return;

    bool found = false;
    for (size_t i = 0; i < g.gl_pathc && !found; i++) {
        char name_path[512];
        snprintf(name_path, sizeof(name_path), "%s/name", g.gl_pathv[i]);
        FILE *fn = fopen(name_path, "r");
        if (!fn) continue;
        char name[64] = {0};
        if (fscanf(fn, "%63s", name) != 1) { fclose(fn); continue; }
        fclose(fn);

        if (strcmp(name, "coretemp") == 0 || strcmp(name, "k10temp") == 0 || strcmp(name, "zenpower") == 0) {
            glob_t tg;
            char pattern[512];
            snprintf(pattern, sizeof(pattern), "%s/temp*_input", g.gl_pathv[i]);
            if (glob(pattern, 0, NULL, &tg) == 0) {
                for (size_t j = 0; j < tg.gl_pathc && sc->count < MAX_CPU_SENSORS; j++) {
                    snprintf(sc->paths[sc->count], sizeof(sc->paths[0]), "%s", tg.gl_pathv[j]);
                    sc->is_core[sc->count] = false;

                    // Check label to distinguish individual cores from overall package
                    char label_path[512];
                    snprintf(label_path, sizeof(label_path), "%s", tg.gl_pathv[j]);
                    char *suffix = strstr(label_path, "_input");
                    if (suffix) {
                        strcpy(suffix, "_label");
                        FILE *fl = fopen(label_path, "r");
                        if (fl) {
                            char label[64] = {0};
                            if (fgets(label, sizeof(label), fl)) {
                                if (strstr(label, "Core") || strstr(label, "Tccd")) {
                                    sc->is_core[sc->count] = true;
                                }
                            }
                            fclose(fl);
                        }
                    }
                    sc->count++;
                    found = true;
                }
                globfree(&tg);
            }
        }
    }
    globfree(&g);

    // Fallback thermal zones (x86_pkg_temp, cpu-thermal, etc.)
    if (!found) {
        glob_t zg;
        if (glob("/sys/class/thermal/thermal_zone*", 0, NULL, &zg) == 0) {
            for (size_t i = 0; i < zg.gl_pathc && sc->count < MAX_CPU_SENSORS; i++) {
                char type_path[512];
                snprintf(type_path, sizeof(type_path), "%s/type", zg.gl_pathv[i]);
                FILE *ft = fopen(type_path, "r");
                if (!ft) continue;
                char type[64] = {0};
                if (fscanf(ft, "%63s", type) == 1) {
                    if (strstr(type, "pkg") || strstr(type, "cpu") || strstr(type, "x86")) {
                        snprintf(sc->paths[sc->count], sizeof(sc->paths[0]), "%s/temp", zg.gl_pathv[i]);
                        sc->is_core[sc->count] = false;
                        sc->count++;
                    }
                }
                fclose(ft);
            }
            globfree(&zg);
        }
    }
    sc->last_discovered_ms = get_time_monotonic_ms();
}

static bool read_cpu_temp(double *out_avg, double *out_max) {
    uint64_t now = get_time_monotonic_ms();
    if (g_cpu_sensors.count == 0 || (now - g_cpu_sensors.last_discovered_ms > 30000)) {
        discover_cpu_sensors(&g_cpu_sensors);
    }
    if (g_cpu_sensors.count == 0) return false;

    double core_sum = 0.0;
    int core_count = 0;
    double all_sum = 0.0;
    int all_count = 0;
    double max_temp = -1000.0;

    for (int i = 0; i < g_cpu_sensors.count; i++) {
        FILE *f = fopen(g_cpu_sensors.paths[i], "r");
        if (!f) continue;
        long millideg = 0;
        if (fscanf(f, "%ld", &millideg) == 1 && millideg > 0 && millideg < 150000) {
            double deg = millideg / 1000.0;
            all_sum += deg;
            all_count++;
            if (deg > max_temp) max_temp = deg;
            if (g_cpu_sensors.is_core[i]) {
                core_sum += deg;
                core_count++;
            }
        }
        fclose(f);
    }

    if (all_count == 0) {
        g_cpu_sensors.count = 0; // force rediscovery next tick
        return false;
    }

    if (core_count > 0) {
        if (out_avg) *out_avg = core_sum / core_count;
    } else {
        if (out_avg) *out_avg = all_sum / all_count;
    }
    if (out_max) *out_max = max_temp;
    return true;
}

static int power_menu_scene_x(const aurade_topbar_t *bar);
static int power_menu_scene_y(const aurade_topbar_t *bar);

aurade_topbar_t *topbar_create(aurade_server_t *server) {
    aurade_topbar_t *bar = calloc(1, sizeof(*bar));
    bar->server = server;
    bar->width = server->screen_width > 0 ? server->screen_width : 1920;
    bar->height = TOPBAR_HEIGHT;
    strncpy(bar->active_app_title, "Finder", sizeof(bar->active_app_title) - 1);

    if (nvg_renderer_available()) {
        bar->nvg_buf = nvg_buffer_create(bar->width, bar->height);
    }
    bar->scene_buffer = wlr_scene_buffer_create(server->shell_tree, NULL);
    wlr_scene_node_set_position(&bar->scene_buffer->node, 0, 0);

    bar->blur_node = wlr_scene_blur_create(server->shell_tree, bar->width, bar->height);
    if (bar->blur_node) {
        wlr_scene_node_set_position(&bar->blur_node->node, 0, 0);
        wlr_scene_node_place_below(&bar->blur_node->node, &bar->scene_buffer->node);
        glass_element_t gt = server->config.glass_topbar;
        bool tb_blur = (gt.blur > 0.01 || gt.liquid_glass);
        wlr_scene_blur_set_strength(bar->blur_node, (float)gt.blur);
        wlr_scene_blur_set_liquid_glass(bar->blur_node, gt.liquid_glass);
        wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
    }

    bar->power_menu_state = POWER_MENU_CLOSED;
    bar->power_menu_hover_row = -1;
    bar->power_menu_confirm_hover = 0;
    if (nvg_renderer_available()) {
        bar->power_menu_nvg_buf = nvg_buffer_create(POWER_MENU_BUFFER_W, POWER_MENU_BUFFER_H);
    }
    bar->power_menu_scene = wlr_scene_buffer_create(server->overlay_tree, NULL);
    wlr_scene_node_set_position(&bar->power_menu_scene->node,
                                POWER_MENU_SCENE_X, POWER_MENU_SCENE_Y);
    wlr_scene_node_set_enabled(&bar->power_menu_scene->node, false);

    bar->power_menu_blur_node = wlr_scene_blur_create(server->overlay_tree,
                                                      (int)POWER_MENU_PANEL_W,
                                                      (int)POWER_MENU_PANEL_H);
    if (bar->power_menu_blur_node) {
        wlr_scene_node_set_position(&bar->power_menu_blur_node->node,
                                    (int)(power_menu_scene_x(bar) + POWER_MENU_PANEL_X),
                                    (int)(power_menu_scene_y(bar) + POWER_MENU_PANEL_Y));
        wlr_scene_node_place_below(&bar->power_menu_blur_node->node,
                                   &bar->power_menu_scene->node);
        wlr_scene_node_set_enabled(&bar->power_menu_blur_node->node, false);
        wlr_scene_blur_set_corner_radius(bar->power_menu_blur_node, 12);
        wlr_scene_blur_set_liquid_glass(bar->power_menu_blur_node, server->config.glass_power_menu.liquid_glass);
    }
    power_menu_render(bar);

    bar->bat_menu_open = false;
    bar->bat_menu_hover = -1;
    bar->bat_profile = 1;
    if (nvg_renderer_available()) {
        bar->bat_menu_nvg_buf = nvg_buffer_create(BAT_MENU_BUFFER_W, BAT_MENU_BUFFER_H);
    }
    bar->bat_menu_scene = wlr_scene_buffer_create(server->overlay_tree, NULL);
    wlr_scene_node_set_enabled(&bar->bat_menu_scene->node, false);

    bar->bat_menu_blur_node = wlr_scene_blur_create(server->overlay_tree,
                                                    (int)BAT_MENU_PANEL_W,
                                                    (int)BAT_MENU_PANEL_H);
    if (bar->bat_menu_blur_node) {
        wlr_scene_node_place_below(&bar->bat_menu_blur_node->node,
                                   &bar->bat_menu_scene->node);
        wlr_scene_node_set_enabled(&bar->bat_menu_blur_node->node, false);
        wlr_scene_blur_set_corner_radius(bar->bat_menu_blur_node, 14);
        wlr_scene_blur_set_liquid_glass(bar->bat_menu_blur_node, server->config.glass_power_menu.liquid_glass);
    }

    bar->res_menu_open = false;
    bar->res_menu_hover = -1;
    if (nvg_renderer_available()) {
        bar->res_menu_nvg_buf = nvg_buffer_create(310, 292);
    }
    bar->res_menu_scene = wlr_scene_buffer_create(server->overlay_tree, NULL);
    wlr_scene_node_set_enabled(&bar->res_menu_scene->node, false);

    bar->res_menu_blur_node = wlr_scene_blur_create(server->overlay_tree, 290, 272);
    if (bar->res_menu_blur_node) {
        wlr_scene_node_place_below(&bar->res_menu_blur_node->node,
                                   &bar->res_menu_scene->node);
        wlr_scene_node_set_enabled(&bar->res_menu_blur_node->node, false);
        wlr_scene_blur_set_corner_radius(bar->res_menu_blur_node, 14);
        wlr_scene_blur_set_liquid_glass(bar->res_menu_blur_node, server->config.glass_power_menu.liquid_glass);
    }

    topbar_render(bar);
    return bar;
}

void topbar_resize(aurade_topbar_t *bar, int width) {
    if (!bar || bar->width == width) return;
    bar->width = width;
    if (bar->nvg_buf) {
        nvg_buffer_resize(bar->nvg_buf, width, bar->height);
    }
    if (bar->blur_node) {
        wlr_scene_blur_set_size(bar->blur_node, width, bar->height);
        bool tb_blur = bar->server && (bar->server->config.glass_topbar.blur > 0.01 || bar->server->config.glass_topbar.liquid_glass);
        wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
    }
    topbar_render(bar);
}

void topbar_set_active_app(aurade_topbar_t *bar, const char *title) {
    if (!bar) return;
    const char *src = (title && *title) ? title : "Finder";
    strncpy(bar->active_app_title, src, sizeof(bar->active_app_title) - 1);
    bar->active_app_title[sizeof(bar->active_app_title) - 1] = '\0';
    topbar_render(bar);
}

static bool topbar_has_fullscreen_on_current_ws(const aurade_server_t *server) {
    if (!server || !server->views.next || !server->views.prev) return false;
    aurade_view_t *v;
    wl_list_for_each(v, &server->views, link) {
        bool is_mapped = false;
        if (v->xdg_toplevel) {
            is_mapped = v->xdg_toplevel->base &&
                        v->xdg_toplevel->base->surface &&
                        v->xdg_toplevel->base->surface->mapped;
        } else if (v->xwayland_surface) {
            is_mapped = v->xwayland_surface->surface &&
                        v->xwayland_surface->surface->mapped;
        }
        if (is_mapped &&
            v->workspace == server->current_workspace &&
            !v->minimized &&
            v->fullscreen &&
            v->anim_type != VIEW_ANIM_MINIMIZE &&
            v->anim_type != VIEW_ANIM_CLOSE) {
            return true;
        }
    }
    return false;
}

static bool topbar_hidden_by_css(const aurade_topbar_t *bar);
bool topbar_is_merged(const aurade_topbar_t *bar);
bool topbar_is_bottom(const aurade_topbar_t *bar);
int topbar_effective_y(const aurade_topbar_t *bar);

void topbar_update_visibility(aurade_topbar_t *bar) {
    if (!bar || !bar->server || !bar->scene_buffer) return;
    aurade_server_t *server = bar->server;

    if (topbar_hidden_by_css(bar)) {
        wlr_scene_node_set_enabled(&bar->scene_buffer->node, false);
        if (bar->blur_node) wlr_scene_node_set_enabled(&bar->blur_node->node, false);
        return;
    }

    // When merged with dock, visibility and sliding are owned by dock_apply_slide()
    // so intellihide/autohide hide both parts together seamlessly.
    if (topbar_is_merged(bar)) {
        if (bar->blur_node) wlr_scene_node_set_enabled(&bar->blur_node->node, false);
        if (bar->server->dock) dock_apply_slide(bar->server->dock);
        return;
    }

    bool mc_open = server->gesture_mode == GESTURE_MODE_MISSION_CONTROL ||
                   (server->mission_control &&
                    (server->mission_control->active || server->mission_control->progress > 0.001));
    if (mc_open) {
        topbar_close_power_menu(bar);
        return;
    }

    bool overlay_open = (server->launchpad && server->launchpad->active) ||
                        server->gesture_mode == GESTURE_MODE_LAUNCHPAD;

    bool has_fullscreen = !overlay_open && topbar_has_fullscreen_on_current_ws(server);

    if (has_fullscreen) {
        topbar_close_power_menu(bar);
    }

    wlr_scene_buffer_set_opacity(bar->scene_buffer, 1.0f);
    if (bar->blur_node) {
        wlr_scene_blur_set_alpha(bar->blur_node, 1.0f);
    }

    if (bar->target_hidden != has_fullscreen) {
        bar->target_hidden = has_fullscreen;
        bar->slide_animating = true;
        if (!has_fullscreen) {
            wlr_scene_node_set_enabled(&bar->scene_buffer->node, true);
            if (bar->blur_node) {
                bool tb_blur = (server->config.glass_topbar.blur > 0.01 || server->config.glass_topbar.liquid_glass);
                wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
            }
        }
        schedule_all_outputs(server);
    } else if (!bar->slide_animating) {
        bool visible = !has_fullscreen;
        bool merged = topbar_is_merged(bar);
        int base_y = topbar_effective_y(bar);
        int y = visible ? base_y : (topbar_is_bottom(bar) ? (server->screen_height > 0 ? server->screen_height : 1080) : -bar->height);
        bar->hide_anim = visible ? 0.0 : 1.0;
        wlr_scene_node_set_position(&bar->scene_buffer->node, 0, y);
        wlr_scene_node_set_enabled(&bar->scene_buffer->node, visible);
        if (bar->blur_node) {
            wlr_scene_node_set_position(&bar->blur_node->node, 0, y);
            bool tb_blur = !merged && visible && (server->config.glass_topbar.blur > 0.01 || server->config.glass_topbar.liquid_glass);
            wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
        }
    }
}

void topbar_set_mc_progress(aurade_topbar_t *bar, double progress) {
    if (!bar || !bar->server || !bar->scene_buffer) return;
    if (topbar_hidden_by_css(bar)) {
        wlr_scene_node_set_enabled(&bar->scene_buffer->node, false);
        if (bar->blur_node) wlr_scene_node_set_enabled(&bar->blur_node->node, false);
        return;
    }

    // When merged with dock, visibility and sliding are owned by dock_apply_slide()
    // so intellihide/autohide hide both parts together seamlessly.
    if (topbar_is_merged(bar)) {
        if (bar->blur_node) wlr_scene_node_set_enabled(&bar->blur_node->node, false);
        if (bar->server->dock) dock_apply_slide(bar->server->dock);
        return;
    }
    if (progress < 0.0) progress = 0.0;
    if (progress > 1.0) progress = 1.0;

    bar->slide_animating = false;

    if (topbar_has_fullscreen_on_current_ws(bar->server)) {
        bar->target_hidden = true;
        bar->hide_anim = 1.0;
        wlr_scene_node_set_enabled(&bar->scene_buffer->node, false);
        if (bar->blur_node) wlr_scene_node_set_enabled(&bar->blur_node->node, false);
        return;
    }

    bar->target_hidden = false;
    bar->hide_anim = progress;
    bool visible = (progress < 0.995);
    bool merged = topbar_is_merged(bar);
    int base_y = topbar_effective_y(bar);
    int y = topbar_is_bottom(bar)
        ? (base_y + (int)lround((double)bar->height * progress))
        : (base_y - (int)lround((double)bar->height * progress));
    float op = (float)(1.0 - progress);
    if (op < 0.0f) op = 0.0f;
    if (op > 1.0f) op = 1.0f;

    wlr_scene_node_set_position(&bar->scene_buffer->node, 0, y);
    wlr_scene_buffer_set_opacity(bar->scene_buffer, op);
    wlr_scene_node_set_enabled(&bar->scene_buffer->node, visible);
    if (bar->blur_node) {
        bool tb_blur = !merged && visible && (bar->server->config.glass_topbar.blur > 0.01 ||
                                   bar->server->config.glass_topbar.liquid_glass);
        wlr_scene_node_set_position(&bar->blur_node->node, 0, y);
        wlr_scene_blur_set_alpha(bar->blur_node, op);
        wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
    }
}

void topbar_tick(aurade_topbar_t *bar, double dt) {
    if (!bar || !bar->server || !bar->scene_buffer || !bar->slide_animating) return;
    if (topbar_hidden_by_css(bar)) {
        bar->slide_animating = false;
        wlr_scene_node_set_enabled(&bar->scene_buffer->node, false);
        if (bar->blur_node) wlr_scene_node_set_enabled(&bar->blur_node->node, false);
        return;
    }
    double target = bar->target_hidden ? 1.0 : 0.0;
    double alpha = 1.0 - exp(-15.0 * dt);
    if (alpha > 1.0) alpha = 1.0;
    bar->hide_anim += (target - bar->hide_anim) * alpha;

    if (fabs(target - bar->hide_anim) < 0.005) {
        bar->hide_anim = target;
        bar->slide_animating = false;
    }

    bool merged = topbar_is_merged(bar);
    int base_y = topbar_effective_y(bar);
    int y = topbar_is_bottom(bar)
        ? (base_y + (int)lround((double)bar->height * bar->hide_anim))
        : (base_y - (int)lround((double)bar->height * bar->hide_anim));
    bool visible = (bar->hide_anim < 0.995);

    wlr_scene_node_set_position(&bar->scene_buffer->node, 0, y);
    wlr_scene_node_set_enabled(&bar->scene_buffer->node, visible);
    if (bar->blur_node) {
        wlr_scene_node_set_position(&bar->blur_node->node, 0, y);
        bool tb_blur = !merged && visible && (bar->server->config.glass_topbar.blur > 0.01 || bar->server->config.glass_topbar.liquid_glass);
        wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
    }
}

static bool topbar_hidden_by_css(const aurade_topbar_t *bar) {
    if (!bar || !bar->server) return false;
    const style_rule_t *sr = styles_get(bar->server->styles, "topbar", STYLE_STATE_NORMAL);
    return sr && sr->has_display && sr->display_none;
}

bool topbar_is_merged(const aurade_topbar_t *bar) {
    if (!bar || !bar->server) return false;
    const style_rule_t *sr = styles_get(bar->server->styles, "topbar", STYLE_STATE_NORMAL);
    return sr && sr->has_merge_dock && sr->merge_dock;
}

bool topbar_is_bottom(const aurade_topbar_t *bar) {
    if (!bar || !bar->server) return false;
    if (topbar_is_merged(bar)) return true;
    const style_rule_t *sr = styles_get(bar->server->styles, "topbar", STYLE_STATE_NORMAL);
    return sr && sr->has_position && sr->position == STYLE_POS_BOTTOM;
}

int topbar_effective_y(const aurade_topbar_t *bar) {
    if (!bar || !bar->server) return 0;
    const style_rule_t *sr = styles_get(bar->server->styles, "topbar", STYLE_STATE_NORMAL);
    int sh = bar->server->screen_height > 0 ? bar->server->screen_height : 1080;
    if (topbar_is_merged(bar) && bar->server->dock && bar->server->dock->pill_height > 0.0) {
        double dock_mb = 0.0;
        const style_rule_t *sr_d = styles_get(bar->server->styles, "dock", STYLE_STATE_NORMAL);
        if (sr_d && sr_d->has_margin_bottom) dock_mb = (double)sr_d->margin_bottom;
        double py = bar->server->dock->pill_y - dock_mb;
        return (int)lround(py + (bar->server->dock->pill_height - (double)bar->height) * 0.5);
    }
    if (topbar_is_bottom(bar)) {
        float mb = (sr && sr->has_margin_bottom) ? sr->margin_bottom : 0.0f;
        return sh - bar->height - (int)roundf(mb);
    }
    return (sr && sr->has_margin_top) ? (int)roundf(sr->margin_top) : 0;
}

int topbar_reserved_top(const aurade_topbar_t *bar) {
    if (!bar) return TOPBAR_HEIGHT;
    if (topbar_hidden_by_css(bar) || topbar_is_bottom(bar)) return 0;
    return bar->height > 0 ? bar->height : TOPBAR_HEIGHT;
}

bool topbar_contains_y(const aurade_topbar_t *bar, double ly) {
    if (!bar || !topbar_is_visible(bar)) return false;
    int ty = topbar_effective_y(bar);
    return ly >= (double)ty && ly <= (double)(ty + bar->height);
}

bool topbar_is_visible(const aurade_topbar_t *bar) {
    if (topbar_hidden_by_css(bar)) return false;
    return bar && !bar->target_hidden && bar->scene_buffer && bar->scene_buffer->node.enabled;
}


void topbar_render(aurade_topbar_t *bar) {
    if (!bar || !bar->nvg_buf) return;
    bar->needs_render = false;
    int w = bar->width;
    int h = bar->height;

    if (topbar_hidden_by_css(bar)) {
        if (bar->scene_buffer) wlr_scene_node_set_enabled(&bar->scene_buffer->node, false);
        if (bar->blur_node) wlr_scene_node_set_enabled(&bar->blur_node->node, false);
        return;
    }

    bool merged = topbar_is_merged(bar);
    int target_h = TOPBAR_HEIGHT;
    if (merged && bar->server && bar->server->dock && bar->server->dock->pill_height > 0.0) {
        target_h = (int)lround(bar->server->dock->pill_height);
        if (target_h < TOPBAR_HEIGHT) target_h = TOPBAR_HEIGHT;
        if (target_h > 84) target_h = 84;
    }
    if (bar->height != target_h) {
        bar->height = target_h;
        h = target_h;
        if (bar->nvg_buf) {
            nvg_buffer_resize(bar->nvg_buf, bar->width, bar->height);
        }
    }
    if (bar->scene_buffer && bar->server) {
        struct wlr_scene_tree *want_tree = (merged && bar->server->dock_tree) ? bar->server->dock_tree : bar->server->shell_tree;
        if (want_tree && bar->scene_buffer->node.parent != want_tree) {
            wlr_scene_node_reparent(&bar->scene_buffer->node, want_tree);
        }
        if (merged) {
            wlr_scene_node_raise_to_top(&bar->scene_buffer->node);
        } else if (!bar->target_hidden) {
            wlr_scene_node_set_enabled(&bar->scene_buffer->node, true);
        }
    }

    glass_element_t gt = bar->server ? bar->server->config.glass_topbar : (glass_element_t){ 0.72, 0.0, false };
    if (bar->blur_node) {
        bool bar_shown = bar->scene_buffer && bar->scene_buffer->node.enabled;
        bool tb_blur = !merged && bar_shown && (gt.blur > 0.01 || gt.liquid_glass);
        wlr_scene_blur_set_strength(bar->blur_node, (float)gt.blur);
        wlr_scene_blur_set_liquid_glass(bar->blur_node, gt.liquid_glass);
        wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
    }

    // --- GPU NanoVG fast path ---
    if (bar->nvg_buf && nvg_renderer_available()) {
        NVGcontext *vg = nvg_buffer_begin(bar->nvg_buf);
        if (vg) {
            float fw = (float)w, fh = (float)h;
            double op_scale = gt.opacity / 0.72;
            if (op_scale < 0.0) op_scale = 0.0;
            if (op_scale > 1.4) op_scale = 1.4;

            const style_rule_t *sr_tb = bar->server ? styles_get(bar->server->styles, "topbar", STYLE_STATE_NORMAL) : NULL;
            float tb_ml = (sr_tb && sr_tb->has_margin_left) ? sr_tb->margin_left : 0.0f;
            float tb_mr = (sr_tb && sr_tb->has_margin_right) ? sr_tb->margin_right : 0.0f;
            int eff_y = topbar_effective_y(bar);
            float tb_r  = (sr_tb && sr_tb->has_border_radius) ? sr_tb->border_radius : 0.0f;
            if (bar->scene_buffer) {
                if (merged && bar->server && bar->server->dock) {
                    dock_apply_slide(bar->server->dock);
                } else {
                    wlr_scene_node_set_position(&bar->scene_buffer->node, 0, eff_y);
                }
            }
            if (bar->blur_node) {
                wlr_scene_node_set_position(&bar->blur_node->node, (int)roundf(tb_ml), eff_y);
                wlr_scene_blur_set_size(bar->blur_node, (int)roundf(fw - tb_ml - tb_mr), h);
                wlr_scene_blur_set_corner_radius(bar->blur_node, (int)roundf(tb_r));
            }

            // Background (transparent when merged into dock, CSS override, or default soft vignette)
            if (!merged) {
                nvgBeginPath(vg);
                if (tb_r > 0.5f || tb_ml > 0.5f || tb_mr > 0.5f) {
                    nvgRoundedRect(vg, tb_ml, 0.0f, fw - tb_ml - tb_mr, fh, tb_r);
                } else {
                    nvgRect(vg, 0.0f, 0.0f, fw, fh);
                }
                if (sr_tb && sr_tb->has_bg_grad) {
                    nvgFillPaint(vg, nvgLinearGradient(vg, 0, 0, 0, fh,
                                                       nvgRGBAf(sr_tb->bg_grad_start.r, sr_tb->bg_grad_start.g,
                                                                sr_tb->bg_grad_start.b, sr_tb->bg_grad_start.a),
                                                       nvgRGBAf(sr_tb->bg_grad_end.r, sr_tb->bg_grad_end.g,
                                                                sr_tb->bg_grad_end.b, sr_tb->bg_grad_end.a)));
                } else if (sr_tb && sr_tb->has_bg) {
                    nvgFillColor(vg, nvgRGBAf(sr_tb->bg.r, sr_tb->bg.g, sr_tb->bg.b, sr_tb->bg.a));
                } else {
                    nvgFillPaint(vg, nvgLinearGradient(vg, 0, 0, 0, fh,
                                                       nvgRGBAf(0.0f, 0.0f, 0.0f, (float)(0.42 * op_scale)),
                                                       nvgRGBAf(0.0f, 0.0f, 0.0f, 0.0f)));
                }
                nvgFill(vg);
                if (sr_tb && (sr_tb->has_border_color || sr_tb->has_border_width)) {
                    style_color_t bc = sr_tb->has_border_color ? sr_tb->border_color : (style_color_t){1, 1, 1, 0.16f};
                    nvgStrokeColor(vg, nvgRGBAf(bc.r, bc.g, bc.b, bc.a));
                    nvgStrokeWidth(vg, sr_tb->has_border_width ? sr_tb->border_width : 1.0f);
                    nvgStroke(vg);
                }
            }

            float ui_sc = 1.0f;
            if (merged) {
                ui_sc = fh / 44.0f;
                if (ui_sc < 1.0f) ui_sc = 1.0f;
                if (ui_sc > 1.18f) ui_sc = 1.18f;
            }
            const style_rule_t *sr_lp = bar->server ? styles_get(bar->server->styles, "dock-launchpad", STYLE_STATE_NORMAL) : NULL;
            bool lp_left = merged && sr_lp && sr_lp->has_position &&
                           (sr_lp->position == STYLE_POS_BOTTOM_LEFT || sr_lp->position == STYLE_POS_TOP_LEFT);

            // System menu sun logo (far left normally, or tucked neatly beside Launchpad when lp_left)
            {
                const style_rule_t *sr_pwr = bar->server ? styles_get(bar->server->styles, "topbar-power", STYLE_STATE_NORMAL) : NULL;
                if (sr_pwr && sr_pwr->has_display && sr_pwr->display_none) {
                    bar->sysmenu_x = 0; bar->sysmenu_y = 0;
                    bar->sysmenu_w = 0; bar->sysmenu_h = 0;
                } else {
                double sm_h = merged ? fmin((double)h - 12.0, 30.0 * ui_sc) : (double)(h - 6);
                double sm_w = merged ? sm_h : 28.0;
                double sm_x = merged ? 8.0 : 4.0;
                if (lp_left) {
                    double lp_ml = sr_lp->has_margin_left ? (double)sr_lp->margin_left : 14.0;
                    double lp_sz = (bar->server && bar->server->dock && bar->server->dock->base_icon_size > 0)
                                   ? (double)bar->server->dock->base_icon_size : 32.0;
                    sm_x = lp_ml + lp_sz + 14.0;
                }
                bar->sysmenu_x = sm_x;
                bar->sysmenu_y = ((double)h - sm_h) * 0.5;
                bar->sysmenu_w = sm_w;
                bar->sysmenu_h = sm_h;
                if (lp_left || bar->hover_sysmenu || bar->power_menu_state != POWER_MENU_CLOSED) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, (float)bar->sysmenu_x, (float)bar->sysmenu_y,
                                   (float)bar->sysmenu_w, (float)bar->sysmenu_h,
                                   merged ? (float)(sm_h * 0.5) : 5.0f);
                    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f,
                                              (bar->hover_sysmenu || bar->power_menu_state != POWER_MENU_CLOSED) ? 0.20f : 0.08f));
                    nvgFill(vg);
                }
                nvg_draw_sun_icon(vg, (float)(bar->sysmenu_x + bar->sysmenu_w * 0.5),
                                  fh * 0.5f + 0.5f, 14.0f * ui_sc, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.94f));
                }
            }

            // Clock (compact date + time when merged into ChromeOS shelf)
            float clock_fsz = 12.5f * ui_sc;
            time_t now = time(NULL);
            static time_t nvg_last_clock_sec = 0;
            static float nvg_last_clock_fsz = 0.0f;
            static bool nvg_last_clock_merged = false;
            static char nvg_clock_str[64] = {0};
            static double nvg_clock_w = 0.0;
            if (now != nvg_last_clock_sec || nvg_clock_w <= 0.0 ||
                fabsf(clock_fsz - nvg_last_clock_fsz) > 0.05f || nvg_last_clock_merged != merged) {
                nvg_last_clock_sec = now;
                nvg_last_clock_fsz = clock_fsz;
                nvg_last_clock_merged = merged;
                struct tm tm;
                localtime_r(&now, &tm);
                strftime(nvg_clock_str, sizeof(nvg_clock_str),
                         merged ? "%b %-d  %-I:%M %p" : "%a %b %-d  %-I:%M %p", &tm);
                nvg_clock_w = (double)nvg_text_width(vg, nvg_clock_str, clock_fsz, true);
            }

            // Pre-measure Battery & CC widths so merged mode can draw a unified ChromeOS status pill behind them
            int capacity = 0; bool charging = false;
            bool has_bat = read_battery(&capacity, &charging);
            bool show_pct = bar->server && bar->server->config.topbar_battery_percent;
            char pct_str[12] = {0};
            double pct_w = 0.0;
            float bat_fsz = 11.5f * ui_sc;
            double bw = 23.0 * ui_sc, bh = 11.0 * ui_sc;
            double bat_pill_w = 0.0, bat_pill_h = fmin((double)h - 10.0, 20.0 * ui_sc);
            if (has_bat) {
                if (show_pct) {
                    snprintf(pct_str, sizeof(pct_str), "%d%%", capacity);
                    pct_w = (double)nvg_text_width(vg, pct_str, bat_fsz, true) + 5.0 * ui_sc;
                }
                bat_pill_w = bw + pct_w + 12.0 * ui_sc;
            }
            double cc_w = 30.0 * ui_sc, cc_h = fmin((double)h - 10.0, 20.0 * ui_sc);
            double tray_gap = 8.0 * ui_sc;

            double clock_x = w - (merged ? 18.0 : 14.0) - nvg_clock_w;
            bar->clock_x = clock_x - 8.0 * ui_sc;
            bar->clock_w = nvg_clock_w + 16.0 * ui_sc;

            // Optional ChromeOS unified status tray pill behind [CC + Battery + Clock] when merged & styled
            if (merged && sr_tb && (sr_tb->has_bg || sr_tb->has_border_color)) {
                double group_left = clock_x - 16.0 * ui_sc;
                if (has_bat) group_left -= (bat_pill_w + tray_gap);
                group_left -= (cc_w + 8.0 * ui_sc);
                double group_right = (double)w - 8.0;
                double gp_h = fmin((double)h - 10.0, 32.0 * ui_sc);
                double gp_y = ((double)h - gp_h) * 0.5;
                float gp_r = (sr_tb->has_border_radius) ? sr_tb->border_radius : (float)(gp_h * 0.5);
                if (gp_r > (float)(gp_h * 0.5)) gp_r = (float)(gp_h * 0.5);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, (float)group_left, (float)gp_y, (float)(group_right - group_left), (float)gp_h, gp_r);
                if (sr_tb->has_bg) {
                    nvgFillColor(vg, nvgRGBAf(sr_tb->bg.r, sr_tb->bg.g, sr_tb->bg.b, sr_tb->bg.a));
                    nvgFill(vg);
                }
                if (sr_tb->has_border_color || sr_tb->has_border_width) {
                    style_color_t bc = sr_tb->has_border_color ? sr_tb->border_color : (style_color_t){1, 1, 1, 0.14f};
                    nvgStrokeColor(vg, nvgRGBAf(bc.r, bc.g, bc.b, bc.a));
                    nvgStrokeWidth(vg, sr_tb->has_border_width ? sr_tb->border_width : 1.0f);
                    nvgStroke(vg);
                }
            }

            bool cal_open = bar->server && notifications_nc_calendar_is_open(bar->server->notifications);
            if (bar->hover_clock || cal_open) {
                float ch_h = merged ? (float)fmin((double)h - 14.0, 26.0 * ui_sc) : (fh - 6.0f);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, (float)bar->clock_x, (fh - ch_h) * 0.5f, (float)bar->clock_w, ch_h, ch_h * 0.5f);
                nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, cal_open ? 0.22f : 0.14f));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, cal_open ? 0.22f : 0.12f));
                nvgStrokeWidth(vg, 1.0f);
                nvgStroke(vg);
            }
            nvg_draw_text(vg, nvg_clock_str, clock_fsz, true, 1.0f, 1.0f, 1.0f,
                          (bar->hover_clock || cal_open) ? 1.0f : 0.92f,
                          (float)clock_x, fh * 0.5f, false, true);

            double cursor_x = clock_x - 16.0 * ui_sc;

            // Battery
            bar->bat_w = 0.0;
            if (has_bat) {
                double pill_w = bat_pill_w, pill_h = bat_pill_h;
                cursor_x -= pill_w;
                bar->bat_x = cursor_x; bar->bat_y = (h - pill_h) * 0.5;
                bar->bat_w = pill_w; bar->bat_h = pill_h;
                if (bar->hover_bat || bar->bat_menu_open) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, (float)bar->bat_x, (float)bar->bat_y, (float)pill_w, (float)pill_h, (float)(pill_h * 0.5));
                    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, bar->bat_menu_open ? 0.22f : 0.14f));
                    nvgFill(vg);
                    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, bar->bat_menu_open ? 0.24f : 0.14f));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);
                }
                double ix = bar->bat_x + 6.0 * ui_sc;
                if (show_pct) {
                    nvg_draw_text(vg, pct_str, bat_fsz, true, 1.0f, 1.0f, 1.0f,
                                  (bar->hover_bat || bar->bat_menu_open) ? 1.0f : 0.90f,
                                  (float)ix, fh * 0.5f, false, true);
                    ix += pct_w;
                }
                nvg_draw_battery_icon(vg, (float)ix, (float)((h - bh) * 0.5), (float)bw, (float)bh,
                                      capacity, charging, nvgRGBAf(1.0f, 1.0f, 1.0f, (bar->hover_bat || bar->bat_menu_open) ? 1.0f : 0.92f));
                cursor_x -= tray_gap;
            }

            // Control Center pill
            cursor_x -= cc_w;
            bar->cc_x = cursor_x; bar->cc_y = (h - cc_h) * 0.5; bar->cc_w = cc_w; bar->cc_h = cc_h;
            bool cc_open = bar->server && control_center_is_open(bar->server->control_center);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, (float)cursor_x, (float)bar->cc_y, (float)cc_w, (float)cc_h, (float)(cc_h * 0.5));
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (bar->hover_cc || cc_open) ? 0.22f : 0.12f));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.18f));
            nvgStrokeWidth(vg, 1.0f);
            nvgStroke(vg);
            nvg_draw_sliders_icon(vg, (float)(cursor_x + cc_w * 0.5), fh * 0.5f, 14.0f * ui_sc,
                                  nvgRGBAf(1.0f, 1.0f, 1.0f, (bar->hover_cc || cc_open) ? 1.0f : 0.88f));
            cursor_x -= (merged && sr_tb && sr_tb->has_bg) ? (14.0 * ui_sc) : tray_gap;

            // CPU Temperature pill
            bool show_cpu = bar->server && bar->server->config.topbar_cpu_temp;
            if (show_cpu) {
                uint64_t now_ms = get_time_monotonic_ms();
                if (bar->last_temp_check_ms == 0 || (now_ms - bar->last_temp_check_ms >= 1000)) {
                    bar->last_temp_check_ms = now_ms;
                    double avg = 0.0, max = 0.0;
                    if (read_cpu_temp(&avg, &max)) {
                        bar->cached_cpu_avg = avg; bar->cached_cpu_max = max; bar->cpu_temp_valid = true;
                    }
                }
                if (bar->cpu_temp_valid) {
                    char str_avg_val[16], str_max_val[16];
                    snprintf(str_avg_val, sizeof(str_avg_val), "%.0f°", bar->cached_cpu_avg);
                    snprintf(str_max_val, sizeof(str_max_val), "%.0f°", bar->cached_cpu_max);
                    float fsz = 11.0f * ui_sc, pad_h = 7.0f * ui_sc, icon_sz = 11.0f * ui_sc;
                    const char *avg_lbl = merged ? "" : "avg ";
                    const char *sep_lbl = merged ? "/" : "  ";
                    const char *max_lbl = merged ? "" : "max ";
                    float w_avg_lbl = merged ? 0.0f : nvg_text_width(vg, avg_lbl, fsz, false);
                    float w_avg_val = nvg_text_width(vg, str_avg_val, fsz, true);
                    float w_sep     = nvg_text_width(vg, sep_lbl, fsz, false);
                    float w_max_lbl = merged ? 0.0f : nvg_text_width(vg, max_lbl, fsz, false);
                    float w_max_val = nvg_text_width(vg, str_max_val, fsz, true);
                    double pill_w = pad_h * 2.0 + icon_sz + 5.0 * ui_sc + w_avg_lbl + w_avg_val + w_sep + w_max_lbl + w_max_val;
                    double pill_h = fmin((double)h - 10.0, (merged ? 32.0 : 18.0) * ui_sc);
                    cursor_x -= pill_w;
                    bar->cpu_temp_x = cursor_x; bar->cpu_temp_y = (h - pill_h) * 0.5;
                    bar->cpu_temp_w = pill_w; bar->cpu_temp_h = pill_h;

                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, (float)bar->cpu_temp_x, (float)bar->cpu_temp_y, (float)pill_w, (float)pill_h, (float)(pill_h * 0.5));
                    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, bar->hover_cpu_temp ? 0.20f : 0.10f));
                    nvgFill(vg);
                    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, bar->hover_cpu_temp ? 0.26f : 0.15f));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);

                    float tr = 0.85f, tg = 0.92f, tb = 1.0f;
                    if (bar->cached_cpu_max >= 80.0) { tr = 1.0f; tg = 0.35f; tb = 0.32f; }
                    else if (bar->cached_cpu_max >= 65.0) { tr = 1.0f; tg = 0.80f; tb = 0.35f; }

                    // Small CPU chip glyph
                    float icx = (float)bar->cpu_temp_x + pad_h + icon_sz * 0.5f, icy = fh * 0.5f;
                    float cr = 4.0f * ui_sc;
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, icx - cr, icy - cr, cr * 2.0f, cr * 2.0f, 1.5f * ui_sc);
                    nvgStrokeColor(vg, nvgRGBAf(tr, tg, tb, 0.95f));
                    nvgStrokeWidth(vg, 1.2f * ui_sc);
                    nvgStroke(vg);

                    float tx = icx + icon_sz * 0.5f + 5.0f * ui_sc;
                    if (!merged) {
                        nvg_draw_text(vg, avg_lbl, fsz, false, 1.0f, 1.0f, 1.0f, 0.60f, tx, fh * 0.5f, false, true);
                        tx += w_avg_lbl;
                    }
                    nvg_draw_text(vg, str_avg_val, fsz, true, 1.0f, 1.0f, 1.0f, 0.95f, tx, fh * 0.5f, false, true); tx += w_avg_val;
                    if (merged) {
                        nvg_draw_text(vg, sep_lbl, fsz, false, 1.0f, 1.0f, 1.0f, 0.50f, tx, fh * 0.5f, false, true);
                    }
                    tx += w_sep;
                    if (!merged) {
                        nvg_draw_text(vg, max_lbl, fsz, false, 1.0f, 1.0f, 1.0f, 0.60f, tx, fh * 0.5f, false, true);
                        tx += w_max_lbl;
                    }
                    nvg_draw_text(vg, str_max_val, fsz, true, tr, tg, tb, 0.98f, tx, fh * 0.5f, false, true);
                    cursor_x -= tray_gap;
                } else {
                    bar->cpu_temp_w = 0; bar->cpu_temp_h = 0;
                }
            } else {
                bar->cpu_temp_w = 0; bar->cpu_temp_h = 0;
            }
            bar->right_tray_left_x = cursor_x;

            // Screen recording pill
            bool is_rec = bar->server && screenshot_is_recording(bar->server->screenshot);
            if (is_rec) {
                uint32_t dur = screenshot_get_recording_duration_sec(bar->server->screenshot);
                char dur_str[32];
                snprintf(dur_str, sizeof(dur_str), "%02u:%02u", dur / 60, dur % 60);
                float dur_w = nvg_text_width(vg, dur_str, 11.5f, true);
                double rec_w = 8.0 + 8.0 + 5.0 + dur_w + 6.0 + 8.0 + 8.0, rec_h = 20.0;
                cursor_x -= rec_w;
                bar->rec_x = cursor_x; bar->rec_y = (h - rec_h) * 0.5; bar->rec_w = rec_w; bar->rec_h = rec_h;
                bar->right_tray_left_x = cursor_x;

                nvgBeginPath(vg);
                nvgRoundedRect(vg, (float)bar->rec_x, (float)bar->rec_y, (float)rec_w, (float)rec_h, (float)(rec_h * 0.5));
                nvgFillColor(vg, bar->hover_rec ? nvgRGBAf(0.90f, 0.15f, 0.15f, 0.38f) : nvgRGBAf(0.85f, 0.12f, 0.12f, 0.22f));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 0.25f, 0.25f, 0.55f));
                nvgStrokeWidth(vg, 1.0f);
                nvgStroke(vg);

                struct timespec tms; clock_gettime(CLOCK_MONOTONIC, &tms);
                float pulse = (float)(0.65 + 0.35 * sin((tms.tv_sec + tms.tv_nsec / 1e9) * 4.0));
                float dot_cx = (float)bar->rec_x + 12.0f;
                nvgBeginPath(vg);
                nvgCircle(vg, dot_cx, fh * 0.5f, 4.0f);
                nvgFillColor(vg, nvgRGBAf(1.0f, 0.20f, 0.20f, pulse));
                nvgFill(vg);

                float tx = dot_cx + 9.0f;
                nvg_draw_text(vg, dur_str, 11.5f, true, 1.0f, 1.0f, 1.0f, 0.95f, tx, fh * 0.5f, false, true);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, tx + dur_w + 6.0f, (fh - 8.0f) * 0.5f, 8.0f, 8.0f, 2.0f);
                nvgFillColor(vg, nvgRGBAf(1.0f, 0.35f, 0.35f, 0.95f));
                nvgFill(vg);
            } else {
                bar->rec_x = bar->rec_y = bar->rec_w = bar->rec_h = 0;
                bar->hover_rec = false;
            }

            // Music Pill in topbar center
            if (bar->server->music_pill &&
                music_pill_get_pos(bar->server->music_pill) == MUSIC_PILL_POS_TOPBAR_CENTER) {
                music_pill_render_topbar_nvg(bar->server->music_pill, vg, w, h);
            }

            // Active application title
            double app_x = 36.0;
            double right_limit = (bar->rec_w > 0.0 && bar->rec_x < cursor_x) ? (bar->rec_x - 12.0) : (cursor_x - 14.0);
            if (bar->server->music_pill &&
                music_pill_get_pos(bar->server->music_pill) == MUSIC_PILL_POS_TOPBAR_CENTER &&
                (bar->server->music_pill->active || bar->server->music_pill->phone_active) && bar->server->music_pill->pill_w > 0.0) {
                double pl = bar->server->music_pill->pill_x - 14.0;
                if (pl < right_limit) right_limit = pl;
            }
            if (!merged && right_limit - app_x > 24.0) {
                nvg_draw_text_clamped(vg, bar->active_app_title, 13.0f, true, 1.0f, 1.0f, 1.0f, 0.96f,
                                      (float)app_x, fh * 0.5f, (float)(right_limit - app_x));
            }

            if (bar->server && bar->server->ext) {
                nvgSave(vg);
                ext_manager_render_topbar(bar->server->ext, vg, w, h);
                nvgRestore(vg);
            }
            nvg_buffer_end(bar->nvg_buf, bar->scene_buffer);

            if (merged && bar->server && bar->server->dock) {
                static double s_prev_right_x = -1.0;
                static double s_prev_mp_right = -1.0;
                double cur_right_x = bar->right_tray_left_x;
                double cur_mp_right = 0.0;
                if (bar->server->music_pill &&
                    (bar->server->music_pill->active || bar->server->music_pill->phone_active) &&
                    bar->server->music_pill->pill_w > 0.0) {
                    cur_mp_right = bar->server->music_pill->pill_x + bar->server->music_pill->pill_w;
                }
                if (fabs(cur_right_x - s_prev_right_x) > 0.5 || fabs(cur_mp_right - s_prev_mp_right) > 0.5) {
                    s_prev_right_x = cur_right_x;
                    s_prev_mp_right = cur_mp_right;
                    bar->server->dock->needs_render = true;
                    dock_render(bar->server->dock);
                }
            }
        }
    }


    if (bar->bat_menu_open) {
        static uint64_t last_bat_refresh_ms = 0;
        uint64_t now_ms = get_time_monotonic_ms();
        if (now_ms - last_bat_refresh_ms >= 1500) {
            last_bat_refresh_ms = now_ms;
            bat_menu_render(bar);
        }
    }
}

// -------------------------------------------------------------
// System / power menu
// -------------------------------------------------------------

static int power_menu_scene_x(const aurade_topbar_t *bar) {
    if (bar && bar->power_menu_custom_pos) {
        return bar->power_menu_custom_x;
    }
    if (bar && bar->sysmenu_w > 0.0 && bar->sysmenu_x > (double)bar->width * 0.5) {
        int x = (int)lround(bar->sysmenu_x + bar->sysmenu_w * 0.5 - POWER_MENU_BUFFER_W * 0.5);
        int max_x = bar->width - POWER_MENU_BUFFER_W - 4;
        if (x > max_x) x = max_x;
        if (x < 4) x = 4;
        return x;
    }
    return POWER_MENU_SCENE_X;
}

static int power_menu_scene_y(const aurade_topbar_t *bar) {
    if (bar && bar->power_menu_custom_pos) {
        return bar->power_menu_custom_y;
    }
    if (topbar_is_bottom(bar)) {
        int ty = topbar_effective_y(bar);
        int y = ty - POWER_MENU_BUFFER_H - 4;
        return y > 8 ? y : 8;
    }
    return POWER_MENU_SCENE_Y;
}

static int bat_menu_scene_y(const aurade_topbar_t *bar) {
    if (topbar_is_bottom(bar)) {
        int ty = topbar_effective_y(bar);
        int y = ty - BAT_MENU_BUFFER_H - 4;
        return y > 8 ? y : 8;
    }
    return BAT_MENU_SCENE_Y;
}

static int power_menu_row_at(const aurade_topbar_t *bar, double x, double y) {
    double mx = x - power_menu_scene_x(bar);
    double my = y - power_menu_scene_y(bar);
    if (mx < POWER_MENU_PANEL_X || mx > POWER_MENU_PANEL_X + POWER_MENU_PANEL_W ||
        my < POWER_MENU_PANEL_Y || my > POWER_MENU_PANEL_Y + POWER_MENU_PANEL_H) {
        return -1;
    }
    for (int i = 0; i < POWER_MENU_ITEM_COUNT; i++) {
        if (my >= power_row_y[i] && my < power_row_y[i] + POWER_MENU_ROW_H) {
            return i;
        }
    }
    return -1;
}

static double power_menu_current_panel_h(const aurade_topbar_t *bar) {
    double t = bar ? bar->pm_view_anim : 0.0;
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    return POWER_MENU_PANEL_H + (POWER_MENU_CONFIRM_H - POWER_MENU_PANEL_H) * t;
}

static double power_menu_current_panel_y(const aurade_topbar_t *bar) {
    if (bar && topbar_is_bottom(bar)) {
        return POWER_MENU_PANEL_Y + (POWER_MENU_PANEL_H - power_menu_current_panel_h(bar));
    }
    return POWER_MENU_PANEL_Y;
}

static int power_menu_confirm_button_at(const aurade_topbar_t *bar, double x, double y) {
    double mx = x - power_menu_scene_x(bar);
    double my = y - power_menu_scene_y(bar);
    double py = power_menu_current_panel_y(bar);
    double ph = power_menu_current_panel_h(bar);
    double btn_y = py + ph - POWER_MENU_PAD - POWER_BUTTON_H;
    if (my < btn_y || my > btn_y + POWER_BUTTON_H) return 0;
    if (mx >= POWER_BUTTON_X0 && mx <= POWER_BUTTON_X0 + POWER_BUTTON_W) return 1;
    if (mx >= POWER_BUTTON_X1 && mx <= POWER_BUTTON_X1 + POWER_BUTTON_W) return 2;
    return 0;
}

static const char *power_confirm_title(power_action_t action) {
    switch (action) {
        case POWER_ACTION_RESTART:  return "Restart this computer?";
        case POWER_ACTION_SHUTDOWN: return "Shut down this computer?";
        case POWER_ACTION_LOGOUT:   return "Log out of AuraDE?";
        default:                    return "Are you sure?";
    }
}

static const char *power_confirm_subtitle(power_action_t action) {
    switch (action) {
        case POWER_ACTION_RESTART:
        case POWER_ACTION_SHUTDOWN: return "Unsaved work will be lost.";
        case POWER_ACTION_LOGOUT:   return "Your session will end.";
        default:                    return "";
    }
}

static const char *power_confirm_label(power_action_t action) {
    switch (action) {
        case POWER_ACTION_RESTART:  return "Restart";
        case POWER_ACTION_SHUTDOWN: return "Shut Down";
        case POWER_ACTION_LOGOUT:   return "Log Out";
        default:                    return "OK";
    }
}

static void power_menu_render(aurade_topbar_t *bar) {
    if (!bar || !bar->power_menu_nvg_buf) return;

    if (bar->power_menu_nvg_buf && nvg_renderer_available()) {
        NVGcontext *vg = nvg_buffer_begin(bar->power_menu_nvg_buf);
        if (vg) {
            if (bar->power_menu_state != POWER_MENU_CLOSED) {
                bool dark = !bar->server || bar->server->config.dark_mode;
                float tr = dark ? 1.0f : 0.10f, tg = dark ? 1.0f : 0.11f, tb = dark ? 1.0f : 0.14f;
                float hr = dark ? 1.0f : 0.0f;
                float px = (float)POWER_MENU_PANEL_X;
                float py = (float)power_menu_current_panel_y(bar);
                float pw = (float)POWER_MENU_PANEL_W;
                float ph = (float)power_menu_current_panel_h(bar);
                nvg_draw_drop_shadow(vg, px, py, pw, ph, 12.0f, 10.0f, dark ? 0.55f : 0.24f);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, px, py, pw, ph, 12.0f);
                nvgFillPaint(vg, nvgLinearGradient(vg, px, py, px, py + ph,
                                                   dark ? nvgRGBAf(0.04f, 0.04f, 0.05f, 0.14f)
                                                        : nvgRGBAf(0.98f, 0.98f, 0.98f, 0.58f),
                                                   dark ? nvgRGBAf(0.04f, 0.04f, 0.05f, 0.22f)
                                                        : nvgRGBAf(0.96f, 0.96f, 0.96f, 0.68f)));
                nvgFill(vg);
                nvg_draw_refractive_glass_rim(vg, px, py, pw, ph, 12.0f, dark ? 0.70f : 0.85f);

                float t = (float)bar->pm_view_anim;
                if (t < 0.0f) t = 0.0f;
                if (t > 1.0f) t = 1.0f;
                float list_alpha = 1.0f - t;
                float conf_alpha = t;
                float list_dx = -28.0f * t;
                float conf_dx = 28.0f * (1.0f - t);

                nvgSave(vg);
                nvgScissor(vg, px, py, pw, ph);

                if (list_alpha > 0.01f) {
                    float y_off = py - (float)POWER_MENU_PANEL_Y;
                    for (int i = 0; i < POWER_MENU_ITEM_COUNT; i++) {
                        float ry = (float)power_row_y[i] + y_off;
                        if (i == bar->power_menu_hover_row && bar->power_menu_state == POWER_MENU_OPEN) {
                            nvgBeginPath(vg);
                            nvgRoundedRect(vg, px + 10.0f + list_dx, ry + 1.0f, pw - 20.0f, (float)POWER_MENU_ROW_H - 2.0f, 8.0f);
                            nvgFillColor(vg, nvgRGBAf(hr, hr, hr, (dark ? 0.16f : 0.08f) * list_alpha));
                            nvgFill(vg);
                            nvgStrokeColor(vg, nvgRGBAf(hr, hr, hr, (dark ? 0.14f : 0.09f) * list_alpha));
                            nvgStrokeWidth(vg, 1.0f);
                            nvgStroke(vg);
                        }
                        nvg_draw_text(vg, power_row_label[i], 13.0f, false, tr, tg, tb,
                                      (i == bar->power_menu_hover_row ? 1.0f : 0.90f) * list_alpha,
                                      px + 18.0f + list_dx, ry + (float)POWER_MENU_ROW_H * 0.5f, false, true);
                    }
                    float sep_ys[2] = { 57.0f + y_off, 191.0f + y_off };
                    for (int s = 0; s < 2; s++) {
                        nvgBeginPath(vg);
                        nvgRect(vg, px + 12.0f + list_dx, sep_ys[s], pw - 24.0f, 1.0f);
                        nvgFillColor(vg, nvgRGBAf(hr, hr, hr, (dark ? 0.14f : 0.10f) * list_alpha));
                        nvgFill(vg);
                    }
                }

                if (conf_alpha > 0.01f) {
                    power_action_t action = (bar->power_menu_confirm != POWER_ACTION_NONE)
                                            ? bar->power_menu_confirm : bar->pm_last_confirm;
                    float btn_y = py + ph - (float)POWER_MENU_PAD - (float)POWER_BUTTON_H;
                    float sep_y = btn_y - 14.0f;
                    float upper_cy = (py + sep_y) * 0.5f;
                    nvg_draw_text(vg, power_confirm_title(action), 14.5f, true, tr, tg, tb, 0.96f * conf_alpha,
                                  px + pw * 0.5f + conf_dx, upper_cy - 11.0f, true, true);
                    nvg_draw_text(vg, power_confirm_subtitle(action), 12.0f, false, tr, tg, tb, 0.64f * conf_alpha,
                                  px + pw * 0.5f + conf_dx, upper_cy + 12.0f, true, true);
                    nvgBeginPath(vg);
                    nvgRect(vg, px + (float)POWER_MENU_PAD + conf_dx, sep_y, pw - (float)POWER_MENU_PAD * 2.0f, 1.0f);
                    nvgFillColor(vg, nvgRGBAf(hr, hr, hr, (dark ? 0.12f : 0.10f) * conf_alpha));
                    nvgFill(vg);
                    // Cancel & Confirm buttons (exact symmetrical padding from all edges)
                    float bx[2] = { (float)POWER_BUTTON_X0 + conf_dx, (float)POWER_BUTTON_X1 + conf_dx };
                    const char *blbl[2] = { "Cancel", power_confirm_label(action) };
                    for (int b = 0; b < 2; b++) {
                        bool hov = (bar->power_menu_confirm_hover == b + 1 && bar->power_menu_state == POWER_MENU_CONFIRM);
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, bx[b], btn_y, (float)POWER_BUTTON_W, (float)POWER_BUTTON_H, 9.0f);
                        nvgFillColor(vg, b == 1 ? nvgRGBAf(0.92f, 0.25f, 0.22f, (hov ? 0.95f : 0.86f) * conf_alpha)
                                                : nvgRGBAf(hr, hr, hr, (hov ? (dark ? 0.22f : 0.14f) : (dark ? 0.12f : 0.08f)) * conf_alpha));
                        nvgFill(vg);
                        nvg_draw_text(vg, blbl[b], 12.5f, b == 1,
                                      b == 1 ? 1.0f : tr, b == 1 ? 1.0f : tg, b == 1 ? 1.0f : tb, 0.96f * conf_alpha,
                                      bx[b] + (float)POWER_BUTTON_W * 0.5f, btn_y + (float)POWER_BUTTON_H * 0.5f, true, true);
                    }
                }
                nvgRestore(vg);
            }
            nvg_buffer_end(bar->power_menu_nvg_buf, bar->power_menu_scene);
            return;
        }
    }

}

static void power_menu_perform(aurade_topbar_t *bar, power_action_t action) {
    switch (action) {
        case POWER_ACTION_SETTINGS:
            app_launch_settings(NULL);
            break;
        case POWER_ACTION_LOCK:
            server_lock_screen(bar->server);
            break;
        case POWER_ACTION_SLEEP:
            // Multi-init fallback: loginctl (elogind/systemd) -> systemctl -> zzz (runit/Void) -> pm-suspend
            app_launch_command("loginctl suspend 2>/dev/null || "
                               "systemctl suspend 2>/dev/null || "
                               "zzz 2>/dev/null || "
                               "pm-suspend 2>/dev/null");
            break;
        case POWER_ACTION_RESTART:
            // Multi-init fallback: loginctl -> systemctl -> openrc-shutdown -> reboot
            app_launch_command("loginctl reboot 2>/dev/null || "
                               "systemctl reboot 2>/dev/null || "
                               "openrc-shutdown -r now 2>/dev/null || "
                               "reboot 2>/dev/null");
            break;
        case POWER_ACTION_SHUTDOWN:
            // Multi-init fallback: loginctl -> systemctl -> openrc-shutdown -> poweroff
            app_launch_command("loginctl poweroff 2>/dev/null || "
                               "systemctl poweroff 2>/dev/null || "
                               "openrc-shutdown -p now 2>/dev/null || "
                               "poweroff 2>/dev/null");
            break;
        case POWER_ACTION_LOGOUT: {
            const char *sid = getenv("XDG_SESSION_ID");
            if (sid && *sid) {
                const char *argv[] = { "loginctl", "terminate-session", sid, NULL };
                app_launch_argv(argv);
            }
            // Always terminate Wayland display on logout so session exits cleanly even without logind
            if (bar->server && bar->server->wl_display) {
                wl_display_terminate(bar->server->wl_display);
            }
            break;
        }
        default:
            break;
    }
}

static void topbar_menu_spring_start(aurade_topbar_t *bar,
                                     spring_simulation_t *sim,
                                     double current_pos, bool open) {
    spring_config_t sc = bar->server ? bar->server->config.spring : spring_config_default();
    if (!open) {
        // Slightly snappier and critically damped on close so it retracts cleanly.
        sc.stiffness *= 1.35;
        if (sc.damping < 0.95) sc.damping = 0.95;
    }
    sc.position_threshold = 0.001;
    sc.velocity_threshold = 0.01;
    double init_vel = sim->settled ? 0.0 : sim->current_vel;
    spring_simulation_start(sim, &sc, current_pos, open ? 1.0 : 0.0, init_vel);
}

static void topbar_apply_droplet_anim(aurade_topbar_t *bar,
                                      struct wlr_scene_buffer *scene_buf,
                                      struct wlr_scene_blur *blur_node,
                                      double p, bool opening,
                                      int buf_w, int buf_h,
                                      int scene_x, int scene_y,
                                      double panel_x, double panel_y,
                                      double panel_w, double panel_h,
                                      double base_radius,
                                      double anchor_screen_x) {
    if (p < 0.0) p = 0.0;
    double p_clamped = p > 1.0 ? 1.0 : p;
    double overshoot = p > 1.0 ? (p - 1.0) : 0.0;
    if (overshoot > 0.15) overshoot = 0.15;

    const style_rule_t *sr_tb = (bar && bar->server) ? styles_get(bar->server->styles, "topbar", STYLE_STATE_NORMAL) : NULL;
    bool css_bottom_rise = sr_tb && sr_tb->has_translate_y && sr_tb->anim_ty > 0.0;

    bool settled_open = (fabs(p - 1.0) < 0.0005);
    double sy = settled_open ? 1.0 : (0.18 + 0.82 * pow(p_clamped, 0.80) + overshoot * 0.45);
    double sx = settled_open ? 1.0 : (0.28 + 0.72 * pow(p_clamped, 1.15) + overshoot * 0.35);
    double dy = settled_open ? 0.0 : (-10.0 * (1.0 - p_clamped) + overshoot * 6.0);
    double extra_r = settled_open ? 0.0 : (22.0 * pow(1.0 - p_clamped, 1.5));
    if (css_bottom_rise && !settled_open) {
        double s0 = sr_tb->has_scale ? sr_tb->anim_scale : 0.90;
        if (s0 < 0.1) s0 = 0.1;
        double e = pow(p_clamped, 0.75);
        sx = sy = s0 + (1.0 - s0) * e + overshoot * 0.10;
        dy = sr_tb->anim_ty * (1.0 - e);
        extra_r = 0.0;
    }
    double alpha = settled_open ? 1.0
        : (opening ? fmin(1.0, pow(p_clamped, 0.58) * 1.15) : p_clamped);

    double ax = (anchor_screen_x - (double)scene_x) / (double)buf_w;
    if (ax < 0.04) ax = 0.04;
    if (ax > 0.96) ax = 0.96;

    int dw = settled_open ? buf_w : (int)lround((double)buf_w * sx);
    int dh = settled_open ? buf_h : (int)lround((double)buf_h * sy);
    if (dw < 4) dw = 4;
    if (dh < 4) dh = 4;

    double bx_f = settled_open ? (double)scene_x : ((double)scene_x + ax * (double)buf_w * (1.0 - sx));
    double by_f = settled_open ? (double)scene_y
        : (css_bottom_rise ? ((double)scene_y + (double)(buf_h - dh) + dy) : ((double)scene_y + dy));

    if (scene_buf) {
        wlr_scene_buffer_set_dest_size(scene_buf, dw, dh);
        wlr_scene_buffer_set_opacity(scene_buf, (float)alpha);
        wlr_scene_node_set_position(&scene_buf->node, (int)lround(bx_f), (int)lround(by_f));
    }

    if (blur_node) {
        int bw = settled_open ? (int)panel_w : (int)lround(panel_w * sx);
        int bh = settled_open ? (int)panel_h : (int)lround(panel_h * sy);
        if (bw < 4) bw = 4;
        if (bh < 4) bh = 4;
        int blx = settled_open ? (int)(scene_x + panel_x) : (int)lround(bx_f + panel_x * sx);
        int bly = settled_open ? (int)(scene_y + panel_y) : (int)lround(by_f + panel_y * sy);

        int rad = settled_open ? (int)lround(base_radius)
                               : (int)lround(base_radius * fmin(sx, sy) + extra_r);
        int max_r = (bw < bh ? bw : bh) / 2;
        if (rad > max_r) rad = max_r;
        if (rad < 0) rad = 0;

        wlr_scene_blur_set_size(blur_node, bw, bh);
        wlr_scene_blur_set_corner_radius(blur_node, rad);
        wlr_scene_node_set_position(&blur_node->node, blx, bly);
        wlr_scene_blur_set_alpha(blur_node, (float)alpha);
        glass_element_t gp = bar->server ? bar->server->config.glass_power_menu : (glass_element_t){ 0.85, 1.0, true };
        wlr_scene_blur_set_strength(blur_node, (float)(gp.blur * alpha));
    }
}

static void pm_anim_apply(aurade_topbar_t *bar) {
    double anchor_x = bar->sysmenu_w > 0.0
        ? (bar->sysmenu_x + bar->sysmenu_w * 0.5)
        : (POWER_MENU_SCENE_X + 22.0);
    topbar_apply_droplet_anim(bar, bar->power_menu_scene, bar->power_menu_blur_node,
                              bar->pm_anim, bar->pm_target,
                              POWER_MENU_BUFFER_W, POWER_MENU_BUFFER_H,
                              power_menu_scene_x(bar), power_menu_scene_y(bar),
                              POWER_MENU_PANEL_X, power_menu_current_panel_y(bar),
                              POWER_MENU_PANEL_W, power_menu_current_panel_h(bar),
                              12.0, anchor_x);
}

static int pm_anim_tick(void *data) {
    aurade_topbar_t *bar = data;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    double dt_ms = bar->pm_last_ms ? (double)(now - bar->pm_last_ms) : 8.0;
    bar->pm_last_ms = now;
    double dt = dt_ms / 1000.0;
    if (dt < 0.001) dt = 0.001;
    if (dt > 0.05) dt = 0.05;

    bool active = spring_simulation_step(&bar->pm_spring, dt);
    bar->pm_anim = bar->pm_spring.current_pos;
    if (!active) bar->pm_anim = bar->pm_target ? 1.0 : 0.0;
    pm_anim_apply(bar);

    bool view_active = false;
    if (fabs(bar->pm_view_target - bar->pm_view_anim) > 0.004) {
        double alpha = 1.0 - exp(-18.0 * dt);
        if (alpha > 1.0) alpha = 1.0;
        bar->pm_view_anim += (bar->pm_view_target - bar->pm_view_anim) * alpha;
        if (fabs(bar->pm_view_target - bar->pm_view_anim) <= 0.004) {
            bar->pm_view_anim = bar->pm_view_target;
        } else {
            view_active = true;
        }
        pm_anim_apply(bar);
        power_menu_render(bar);
    }

    if (bar->server) schedule_all_outputs(bar->server);
    if (!active && !view_active) {
        bar->pm_last_ms = 0;
        if (!bar->pm_target) {
            if (bar->power_menu_scene) wlr_scene_node_set_enabled(&bar->power_menu_scene->node, false);
            if (bar->power_menu_blur_node) wlr_scene_node_set_enabled(&bar->power_menu_blur_node->node, false);
        }
    } else {
        wl_event_source_timer_update(bar->pm_timer, 8);
    }
    return 0;
}

static void pm_view_anim_to(aurade_topbar_t *bar, double target) {
    bar->pm_view_target = target;
    if (!bar->server || !bar->server->wl_display) {
        bar->pm_view_anim = target;
        power_menu_render(bar);
        return;
    }
    if (!bar->pm_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(bar->server->wl_display);
        bar->pm_timer = wl_event_loop_add_timer(loop, pm_anim_tick, bar);
    }
    bar->pm_last_ms = 0;
    wl_event_source_timer_update(bar->pm_timer, 1);
    power_menu_render(bar);
}

static void pm_anim_to(aurade_topbar_t *bar, bool open) {
    bar->pm_target = open;
    if (!bar->server || !bar->server->wl_display) { bar->pm_anim = open ? 1.0 : 0.0; pm_anim_apply(bar); return; }
    topbar_menu_spring_start(bar, &bar->pm_spring, bar->pm_anim, open);
    pm_anim_apply(bar);
    if (!bar->pm_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(bar->server->wl_display);
        bar->pm_timer = wl_event_loop_add_timer(loop, pm_anim_tick, bar);
    }
    bar->pm_last_ms = 0;
    wl_event_source_timer_update(bar->pm_timer, 1);
}

static int bat_menu_hit_test(aurade_topbar_t *bar, double x, double y) {
    double mx = x - bar->bat_menu_x;
    double my = y - bat_menu_scene_y(bar);
    if (mx < BAT_MENU_PANEL_X || mx > BAT_MENU_PANEL_X + BAT_MENU_PANEL_W ||
        my < BAT_MENU_PANEL_Y || my > BAT_MENU_PANEL_Y + BAT_MENU_PANEL_H) {
        return -2; // outside panel
    }
    double lx = mx - BAT_MENU_PANEL_X;
    double ly = my - BAT_MENU_PANEL_Y;
    // 3 power mode rows: y = 104, 144, 184 (height 36 each)
    for (int i = 0; i < 3; i++) {
        double ry = 104.0 + i * 38.0;
        if (lx >= 10.0 && lx <= BAT_MENU_PANEL_W - 10.0 && ly >= ry && ly <= ry + 34.0) {
            return i;
        }
    }
    // Footer "Battery & Power Settings..." row: y = 232..266
    if (lx >= 10.0 && lx <= BAT_MENU_PANEL_W - 10.0 && ly >= 230.0 && ly <= 268.0) {
        return 3;
    }
    return -1; // inside panel, no interactive row
}

static void bat_menu_render(aurade_topbar_t *bar) {
    if (!bar || !bar->bat_menu_nvg_buf) return;

    if (bar->bat_menu_nvg_buf && nvg_renderer_available()) {
        NVGcontext *vg = nvg_buffer_begin(bar->bat_menu_nvg_buf);
        if (vg) {
            if (bar->bat_menu_open || bar->bat_anim > 0.005) {
                bool dark = !bar->server || bar->server->config.dark_mode;
                float tr = dark ? 1.0f : 0.10f, tg = dark ? 1.0f : 0.11f, tb = dark ? 1.0f : 0.14f;
                float hr = dark ? 1.0f : 0.0f;
                float px = (float)BAT_MENU_PANEL_X, py = (float)BAT_MENU_PANEL_Y;
                float pw = (float)BAT_MENU_PANEL_W, ph = (float)BAT_MENU_PANEL_H;
                nvg_draw_drop_shadow(vg, px, py, pw, ph, 14.0f, 10.0f, dark ? 0.55f : 0.24f);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, px, py, pw, ph, 14.0f);
                nvgFillPaint(vg, nvgLinearGradient(vg, px, py, px, py + ph,
                                                   dark ? nvgRGBAf(0.04f, 0.04f, 0.05f, 0.14f)
                                                        : nvgRGBAf(0.98f, 0.98f, 0.98f, 0.58f),
                                                   dark ? nvgRGBAf(0.04f, 0.04f, 0.05f, 0.22f)
                                                        : nvgRGBAf(0.96f, 0.96f, 0.96f, 0.68f)));
                nvgFill(vg);
                nvg_draw_refractive_glass_rim(vg, px, py, pw, ph, 14.0f, dark ? 0.72f : 0.85f);

                bat_details_t bd;
                read_battery_details(&bd);
                nvg_draw_text(vg, "Battery", 14.0f, true, tr, tg, tb, 0.96f, px + 16.0f, py + 24.0f, false, true);

                char pct[16];
                snprintf(pct, sizeof(pct), "%d%%", bd.found ? bd.capacity : 0);
                float pr = tr, pg = tg, pb = tb;
                if (bd.charging) { pr = dark ? 0.38f : 0.10f; pg = dark ? 0.90f : 0.62f; pb = dark ? 0.52f : 0.26f; }
                else if (bd.found && bd.capacity <= 20) { pr = dark ? 1.0f : 0.85f; pg = dark ? 0.38f : 0.18f; pb = dark ? 0.34f : 0.15f; }
                float pct_w = nvg_text_width(vg, pct, 15.5f, true);
                nvg_draw_text(vg, pct, 15.5f, true, pr, pg, pb, 0.98f, px + pw - 16.0f - pct_w, py + 24.0f, false, true);

                char info[96] = "Battery status unavailable";
                if (bd.found) {
                    char tbuf[32] = {0}, wbuf[24] = {0};
                    if (bd.time_min > 0) {
                        int hrs = bd.time_min / 60, mins = bd.time_min % 60;
                        if (hrs > 0) snprintf(tbuf, sizeof(tbuf), " • %dh %dm %s", hrs, mins, bd.charging ? "to full" : "left");
                        else snprintf(tbuf, sizeof(tbuf), " • %dm %s", mins, bd.charging ? "to full" : "left");
                    }
                    if (bd.power_w > 0.2) snprintf(wbuf, sizeof(wbuf), " • %.1f W", bd.power_w);
                    if (bd.charging) snprintf(info, sizeof(info), "Charging%s%s", wbuf, tbuf);
                    else if (strcmp(bd.status, "Full") == 0) snprintf(info, sizeof(info), "Fully Charged • AC Power");
                    else if (strcmp(bd.status, "Not charging") == 0) {
                        snprintf(info, sizeof(info), "Plugged In • Not Charging");
                    } else snprintf(info, sizeof(info), "On Battery%s%s", wbuf, tbuf);
                }
                nvg_draw_text_clamped(vg, info, 11.2f, false, tr, tg, tb, 0.68f, px + 16.0f, py + 44.0f, pw - 32.0f);

                float bar_x = px + 16.0f, bar_y = py + 58.0f, bar_w = pw - 32.0f, bar_h = 6.0f;
                nvgBeginPath(vg);
                nvgRoundedRect(vg, bar_x, bar_y, bar_w, bar_h, 3.0f);
                nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.14f : 0.11f));
                nvgFill(vg);
                float frac = bd.found ? ((float)bd.capacity / 100.0f) : 0.0f;
                if (frac < 0.0f) frac = 0.0f;
                if (frac > 1.0f) frac = 1.0f;
                float bar_ar, bar_ag, bar_ab;
                nvg_get_accent_color(&bar_ar, &bar_ag, &bar_ab);
                if (frac > 0.01f) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, bar_x, bar_y, bar_w * frac, bar_h, 3.0f);
                    nvgFillColor(vg, (!bd.charging && bd.capacity <= 20)
                                         ? nvgRGBAf(1.0f, 0.36f, 0.32f, 0.95f)
                                         : nvgRGBAf(bar_ar, bar_ag, bar_ab, 0.95f));
                    nvgFill(vg);
                }

                nvgBeginPath(vg);
                nvgRect(vg, px + 12.0f, py + 76.0f, pw - 24.0f, 1.0f);
                nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.13f : 0.10f));
                nvgFill(vg);

                nvg_draw_text(vg, "POWER MODE", 10.0f, true, tr, tg, tb, 0.52f, px + 16.0f, py + 92.0f, false, true);
                static const char *mode_titles[3] = { "Power Saver", "Balanced", "Performance" };
                static const char *mode_subs[3]   = { "Extends battery life", "Standard efficiency", "Maximum speed" };
                for (int i = 0; i < 3; i++) {
                    float ry = py + 104.0f + i * 38.0f;
                    bool active = (bar->bat_profile == i), hov = (bar->bat_menu_hover == i);
                    if (active || hov) {
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, px + 10.0f, ry, pw - 20.0f, 34.0f, 9.0f);
                        nvgFillColor(vg, active ? nvgRGBAf(bar_ar, bar_ag, bar_ab, hov ? (dark ? 0.34f : 0.24f) : (dark ? 0.26f : 0.18f))
                                                : nvgRGBAf(hr, hr, hr, dark ? 0.12f : 0.07f));
                        nvgFill(vg);
                        nvgStrokeColor(vg, active ? nvgRGBAf(bar_ar, bar_ag, bar_ab, dark ? 0.32f : 0.36f)
                                                  : nvgRGBAf(hr, hr, hr, dark ? 0.12f : 0.08f));
                        nvgStrokeWidth(vg, 1.0f);
                        nvgStroke(vg);
                    }
                    float rcx = px + 26.0f, rcy = ry + 17.0f;
                    nvgBeginPath(vg);
                    nvgCircle(vg, rcx, rcy, 6.0f);
                    if (active) {
                        nvgFillColor(vg, nvgRGBAf(bar_ar, bar_ag, bar_ab, 0.98f));
                        nvgFill(vg);
                        nvgBeginPath(vg);
                        nvgCircle(vg, rcx, rcy, 2.4f);
                        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.98f));
                        nvgFill(vg);
                    } else {
                        nvgStrokeColor(vg, nvgRGBAf(tr, tg, tb, 0.35f));
                        nvgStrokeWidth(vg, 1.3f);
                        nvgStroke(vg);
                    }
                    nvg_draw_text(vg, mode_titles[i], 12.2f, active, tr, tg, tb, active ? 0.98f : 0.88f, px + 40.0f, ry + 11.5f, false, true);
                    nvg_draw_text(vg, mode_subs[i], 10.2f, false, tr, tg, tb, 0.58f, px + 40.0f, ry + 24.5f, false, true);
                }

                // Bottom settings button
                float sy = py + ph - 38.0f;
                nvgBeginPath(vg);
                nvgRect(vg, px + 12.0f, sy - 6.0f, pw - 24.0f, 1.0f);
                nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.12f : 0.10f));
                nvgFill(vg);
                if (bar->bat_menu_hover == 3) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, px + 10.0f, sy, pw - 20.0f, 28.0f, 8.0f);
                    nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.14f : 0.08f));
                    nvgFill(vg);
                }
                nvg_draw_text(vg, "Battery Settings…", 12.0f, false, tr, tg, tb,
                              bar->bat_menu_hover == 3 ? 0.98f : 0.84f, px + 18.0f, sy + 14.0f, false, true);
            }
            nvg_buffer_end(bar->bat_menu_nvg_buf, bar->bat_menu_scene);
            return;
        }
    }

}

static void bat_anim_apply(aurade_topbar_t *bar) {
    double anchor_x = bar->bat_w > 0.0
        ? (bar->bat_x + bar->bat_w * 0.5)
        : (bar->bat_menu_x + BAT_MENU_BUFFER_W * 0.5);
    topbar_apply_droplet_anim(bar, bar->bat_menu_scene, bar->bat_menu_blur_node,
                              bar->bat_anim, bar->bat_target,
                              BAT_MENU_BUFFER_W, BAT_MENU_BUFFER_H,
                              bar->bat_menu_x, bat_menu_scene_y(bar),
                              BAT_MENU_PANEL_X, BAT_MENU_PANEL_Y,
                              BAT_MENU_PANEL_W, BAT_MENU_PANEL_H,
                              14.0, anchor_x);
}

static int bat_anim_tick(void *data) {
    aurade_topbar_t *bar = data;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    double dt_ms = bar->bat_last_ms ? (double)(now - bar->bat_last_ms) : 8.0;
    bar->bat_last_ms = now;
    double dt = dt_ms / 1000.0;
    if (dt < 0.001) dt = 0.001;
    if (dt > 0.05) dt = 0.05;

    bool active = spring_simulation_step(&bar->bat_spring, dt);
    bar->bat_anim = bar->bat_spring.current_pos;
    if (!active) bar->bat_anim = bar->bat_target ? 1.0 : 0.0;
    bat_anim_apply(bar);
    if (bar->server) schedule_all_outputs(bar->server);
    if (!active) {
        bar->bat_last_ms = 0;
        if (!bar->bat_target) {
            if (bar->bat_menu_scene) wlr_scene_node_set_enabled(&bar->bat_menu_scene->node, false);
            if (bar->bat_menu_blur_node) wlr_scene_node_set_enabled(&bar->bat_menu_blur_node->node, false);
        }
    } else {
        wl_event_source_timer_update(bar->bat_timer, 8);
    }
    return 0;
}

static void bat_anim_to(aurade_topbar_t *bar, bool open) {
    bar->bat_target = open;
    if (!bar->server || !bar->server->wl_display) { bar->bat_anim = open ? 1.0 : 0.0; bat_anim_apply(bar); return; }
    topbar_menu_spring_start(bar, &bar->bat_spring, bar->bat_anim, open);
    bat_anim_apply(bar);
    if (!bar->bat_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(bar->server->wl_display);
        bar->bat_timer = wl_event_loop_add_timer(loop, bat_anim_tick, bar);
    }
    bar->bat_last_ms = 0;
    wl_event_source_timer_update(bar->bat_timer, 1);
}

static void topbar_open_bat_menu(aurade_topbar_t *bar) {
    if (!bar) return;
    if (bar->power_menu_state != POWER_MENU_CLOSED) topbar_close_power_menu(bar);
    if (bar->res_menu_open) topbar_close_res_menu(bar);

    bar->bat_menu_open = true;
    bar->bat_menu_hover = -1;
    bar->bat_profile = read_active_power_profile();

    int cx = (int)(bar->bat_x + bar->bat_w / 2.0 - BAT_MENU_BUFFER_W / 2.0);
    if (cx + BAT_MENU_BUFFER_W > bar->width - 4) cx = bar->width - BAT_MENU_BUFFER_W - 4;
    if (cx < 4) cx = 4;
    bar->bat_menu_x = cx;

    wlr_scene_node_set_enabled(&bar->bat_menu_scene->node, true);
    wlr_scene_node_raise_to_top(&bar->bat_menu_scene->node);
    if (bar->bat_menu_blur_node) {
        glass_element_t gp = bar->server ? bar->server->config.glass_power_menu : (glass_element_t){ 0.85, 1.0, true };
        wlr_scene_blur_set_liquid_glass(bar->bat_menu_blur_node, gp.liquid_glass);
        bool bm_glass = (gp.blur > 0.01 || gp.liquid_glass);
        wlr_scene_blur_set_strength(bar->bat_menu_blur_node, (float)gp.blur);
        wlr_scene_node_set_enabled(&bar->bat_menu_blur_node->node, bm_glass);
        wlr_scene_node_place_below(&bar->bat_menu_blur_node->node, &bar->bat_menu_scene->node);
    }
    bat_menu_render(bar);
    bat_anim_apply(bar);
    bat_anim_to(bar, true);
    topbar_render(bar);
}

static void topbar_close_bat_menu(aurade_topbar_t *bar) {
    if (!bar || !bar->bat_menu_open) return;
    bar->bat_menu_open = false;
    bar->bat_menu_hover = -1;
    bar->hover_bat = false;
    bat_anim_to(bar, false);
    topbar_render(bar);
}

#define RES_MENU_BUFFER_W 310
#define RES_MENU_BUFFER_H 292
#define RES_MENU_PANEL_X 10.0
#define RES_MENU_PANEL_Y 10.0
#define RES_MENU_PANEL_W 290.0
#define RES_MENU_PANEL_H 272.0
#define RES_MENU_SCENE_Y TOPBAR_HEIGHT

static void res_poll_telemetry(aurade_topbar_t *bar) {
    if (!bar) return;

    FILE *fs = fopen("/proc/stat", "r");
    if (fs) {
        char line[256];
        if (fgets(line, sizeof(line), fs)) {
            uint64_t u = 0, n = 0, s = 0, id = 0, io = 0, irq = 0, sirq = 0, st = 0;
            if (sscanf(line, "cpu %lu %lu %lu %lu %lu %lu %lu %lu",
                       &u, &n, &s, &id, &io, &irq, &sirq, &st) >= 4) {
                uint64_t idle_all = id + io;
                uint64_t total = u + n + s + idle_all + irq + sirq + st;
                if (bar->prev_cpu_total > 0 && total > bar->prev_cpu_total) {
                    uint64_t dt_total = total - bar->prev_cpu_total;
                    uint64_t dt_idle = idle_all > bar->prev_cpu_idle ? (idle_all - bar->prev_cpu_idle) : 0;
                    double pct = 100.0 * (double)(dt_total - dt_idle) / (double)dt_total;
                    if (pct < 0.0) pct = 0.0;
                    if (pct > 100.0) pct = 100.0;
                    bar->res_cpu_pct = pct;
                }
                bar->prev_cpu_total = total;
                bar->prev_cpu_idle = idle_all;
            }
        }
        fclose(fs);
    }

    FILE *fm = fopen("/proc/meminfo", "r");
    if (fm) {
        char line[256];
        double mem_total_kb = 0, mem_avail_kb = 0, swap_total_kb = 0, swap_free_kb = 0;
        while (fgets(line, sizeof(line), fm)) {
            double val = 0;
            if (sscanf(line, "MemTotal: %lf kB", &val) == 1) mem_total_kb = val;
            else if (sscanf(line, "MemAvailable: %lf kB", &val) == 1) mem_avail_kb = val;
            else if (sscanf(line, "SwapTotal: %lf kB", &val) == 1) swap_total_kb = val;
            else if (sscanf(line, "SwapFree: %lf kB", &val) == 1) swap_free_kb = val;
        }
        fclose(fm);
        if (mem_total_kb > 0) {
            double used_kb = mem_total_kb - mem_avail_kb;
            if (used_kb < 0) used_kb = 0;
            bar->res_ram_total_gb = mem_total_kb / (1024.0 * 1024.0);
            bar->res_ram_used_gb = used_kb / (1024.0 * 1024.0);
            bar->res_ram_pct = 100.0 * used_kb / mem_total_kb;
        }
        bar->res_swap_total_gb = swap_total_kb / (1024.0 * 1024.0);
        double sw_used = swap_total_kb - swap_free_kb;
        bar->res_swap_used_gb = (sw_used > 0 ? sw_used : 0.0) / (1024.0 * 1024.0);
    }

    FILE *fl = fopen("/proc/loadavg", "r");
    if (fl) {
        if (fscanf(fl, "%lf %lf %lf", &bar->res_load1, &bar->res_load5, &bar->res_load15) != 3) {
            bar->res_load1 = bar->res_load5 = bar->res_load15 = 0.0;
        }
        fclose(fl);
    }

    FILE *fc = fopen("/proc/cpuinfo", "r");
    if (fc) {
        char line[256];
        double sum_mhz = 0.0;
        int cnt = 0;
        while (fgets(line, sizeof(line), fc)) {
            double mhz = 0.0;
            if (sscanf(line, "cpu MHz : %lf", &mhz) == 1 && mhz > 0.0) {
                sum_mhz += mhz;
                cnt++;
            }
        }
        fclose(fc);
        if (cnt > 0) bar->res_cpu_ghz = (sum_mhz / cnt) / 1000.0;
    }

    double avg = 0.0, mx = 0.0;
    if (read_cpu_temp(&avg, &mx)) {
        bar->cached_cpu_avg = avg;
        bar->cached_cpu_max = mx;
        bar->cpu_temp_valid = true;
        bar->last_temp_check_ms = get_time_monotonic_ms();
    }
}

static int res_menu_scene_y(const aurade_topbar_t *bar) {
    if (topbar_is_bottom(bar)) {
        int ty = topbar_effective_y(bar);
        int y = ty - RES_MENU_BUFFER_H - 4;
        return y > 8 ? y : 8;
    }
    return RES_MENU_SCENE_Y;
}

static int res_menu_hit_test(aurade_topbar_t *bar, double x, double y) {
    double mx = x - bar->res_menu_x;
    double my = y - res_menu_scene_y(bar);
    if (mx < RES_MENU_PANEL_X || mx > RES_MENU_PANEL_X + RES_MENU_PANEL_W ||
        my < RES_MENU_PANEL_Y || my > RES_MENU_PANEL_Y + RES_MENU_PANEL_H) {
        return -2;
    }
    double lx = mx - RES_MENU_PANEL_X;
    double ly = my - RES_MENU_PANEL_Y;
    if (lx >= 10.0 && lx <= RES_MENU_PANEL_W - 10.0 && ly >= 230.0 && ly <= 264.0) {
        return 0;
    }
    return -1;
}

static void res_draw_bar(NVGcontext *vg, float x, float y, float w, float h,
                         float frac, float r, float g, float b, bool dark) {
    if (frac < 0.0f) frac = 0.0f;
    if (frac > 1.0f) frac = 1.0f;
    float hr = dark ? 1.0f : 0.0f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, w, h, h * 0.5f);
    nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.14f : 0.11f));
    nvgFill(vg);
    if (frac > 0.01f) {
        float fw = w * frac;
        if (fw < h) fw = h;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, fw, h, h * 0.5f);
        nvgFillColor(vg, nvgRGBAf(r, g, b, 0.95f));
        nvgFill(vg);
    }
}

static void res_menu_render(aurade_topbar_t *bar) {
    if (!bar || !bar->res_menu_nvg_buf) return;
    if (!nvg_renderer_available()) return;

    NVGcontext *vg = nvg_buffer_begin(bar->res_menu_nvg_buf);
    if (!vg) return;

    if (bar->res_menu_open || bar->res_anim > 0.005) {
        bool dark = !bar->server || bar->server->config.dark_mode;
        float tr = dark ? 1.0f : 0.10f, tg = dark ? 1.0f : 0.11f, tb = dark ? 1.0f : 0.14f;
        float hr = dark ? 1.0f : 0.0f;
        float px = (float)RES_MENU_PANEL_X, py = (float)RES_MENU_PANEL_Y;
        float pw = (float)RES_MENU_PANEL_W, ph = (float)RES_MENU_PANEL_H;
        nvg_draw_drop_shadow(vg, px, py, pw, ph, 14.0f, 10.0f, dark ? 0.55f : 0.24f);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, px, py, pw, ph, 14.0f);
        nvgFillPaint(vg, nvgLinearGradient(vg, px, py, px, py + ph,
                                           dark ? nvgRGBAf(0.04f, 0.04f, 0.05f, 0.14f)
                                                : nvgRGBAf(0.98f, 0.98f, 0.98f, 0.58f),
                                           dark ? nvgRGBAf(0.04f, 0.04f, 0.05f, 0.22f)
                                                : nvgRGBAf(0.96f, 0.96f, 0.96f, 0.68f)));
        nvgFill(vg);
        nvg_draw_refractive_glass_rim(vg, px, py, pw, ph, 14.0f, dark ? 0.72f : 0.85f);

        nvg_draw_text(vg, "Resources & Thermal", 14.0f, true, tr, tg, tb, 0.96f,
                      px + 16.0f, py + 24.0f, false, true);

        const char *st_txt = "Normal";
        float sr = dark ? 0.32f : 0.10f, sg = dark ? 0.88f : 0.62f, sb = dark ? 0.50f : 0.26f;
        if (bar->cpu_temp_valid && bar->cached_cpu_max >= 82.0) {
            st_txt = "Hot"; sr = dark ? 1.0f : 0.85f; sg = dark ? 0.36f : 0.18f; sb = dark ? 0.32f : 0.15f;
        } else if (bar->cpu_temp_valid && bar->cached_cpu_max >= 65.0) {
            st_txt = "Warm"; sr = dark ? 1.0f : 0.82f; sg = dark ? 0.72f : 0.48f; sb = dark ? 0.24f : 0.06f;
        }
        float st_w = nvg_text_width(vg, st_txt, 11.0f, true);
        nvgBeginPath(vg);
        nvgCircle(vg, px + pw - 22.0f - st_w, py + 24.0f, 3.5f);
        nvgFillColor(vg, nvgRGBAf(sr, sg, sb, 0.96f));
        nvgFill(vg);
        nvg_draw_text(vg, st_txt, 11.0f, true, sr, sg, sb, 0.96f,
                      px + pw - 16.0f - st_w, py + 24.0f, false, true);

        // CPU Usage
        char cpu_val[48];
        if (bar->res_cpu_ghz > 0.1) {
            snprintf(cpu_val, sizeof(cpu_val), "%.1f%% • %.2f GHz", bar->res_cpu_pct, bar->res_cpu_ghz);
        } else {
            snprintf(cpu_val, sizeof(cpu_val), "%.1f%%", bar->res_cpu_pct);
        }
        nvg_draw_text(vg, "CPU Usage", 12.0f, true, tr, tg, tb, 0.88f,
                      px + 16.0f, py + 52.0f, false, true);
        float cw = nvg_text_width(vg, cpu_val, 11.5f, true);
        nvg_draw_text(vg, cpu_val, 11.5f, true, tr, tg, tb, 0.82f,
                      px + pw - 16.0f - cw, py + 52.0f, false, true);
        float cr = 0.24f, cg = 0.56f, cb = 0.98f;
        if (bar->res_cpu_pct >= 85.0) { cr = 0.95f; cg = 0.30f; cb = 0.26f; }
        else if (bar->res_cpu_pct >= 65.0) { cr = 0.95f; cg = 0.65f; cb = 0.18f; }
        res_draw_bar(vg, px + 16.0f, py + 64.0f, pw - 32.0f, 6.0f,
                     (float)(bar->res_cpu_pct / 100.0), cr, cg, cb, dark);

        // Memory
        char ram_val[48];
        snprintf(ram_val, sizeof(ram_val), "%.1f / %.1f GB (%.0f%%)",
                 bar->res_ram_used_gb, bar->res_ram_total_gb, bar->res_ram_pct);
        nvg_draw_text(vg, "Memory", 12.0f, true, tr, tg, tb, 0.88f,
                      px + 16.0f, py + 88.0f, false, true);
        float rw = nvg_text_width(vg, ram_val, 11.5f, true);
        nvg_draw_text(vg, ram_val, 11.5f, true, tr, tg, tb, 0.82f,
                      px + pw - 16.0f - rw, py + 88.0f, false, true);
        float rr = 0.50f, rg = 0.42f, rb = 0.96f;
        if (bar->res_ram_pct >= 85.0) { rr = 0.95f; rg = 0.30f; rb = 0.26f; }
        else if (bar->res_ram_pct >= 70.0) { rr = 0.95f; rg = 0.65f; rb = 0.18f; }
        res_draw_bar(vg, px + 16.0f, py + 100.0f, pw - 32.0f, 6.0f,
                     (float)(bar->res_ram_pct / 100.0), rr, rg, rb, dark);

        // Divider
        nvgBeginPath(vg);
        nvgRect(vg, px + 12.0f, py + 118.0f, pw - 24.0f, 1.0f);
        nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.13f : 0.10f));
        nvgFill(vg);

        // Temperature section
        nvg_draw_text(vg, "TEMPERATURE", 10.0f, true, tr, tg, tb, 0.52f,
                      px + 16.0f, py + 134.0f, false, true);

        char t_avg[24], t_max[24];
        if (bar->cpu_temp_valid) {
            snprintf(t_avg, sizeof(t_avg), "%.0f°C", bar->cached_cpu_avg);
            snprintf(t_max, sizeof(t_max), "%.0f°C", bar->cached_cpu_max);
        } else {
            snprintf(t_avg, sizeof(t_avg), "N/A");
            snprintf(t_max, sizeof(t_max), "N/A");
        }

        nvg_draw_text(vg, "CPU Average", 12.0f, false, tr, tg, tb, 0.84f,
                      px + 16.0f, py + 154.0f, false, true);
        float aw = nvg_text_width(vg, t_avg, 12.0f, true);
        nvg_draw_text(vg, t_avg, 12.0f, true, tr, tg, tb, 0.94f,
                      px + pw - 16.0f - aw, py + 154.0f, false, true);

        nvg_draw_text(vg, "CPU Peak", 12.0f, false, tr, tg, tb, 0.84f,
                      px + 16.0f, py + 174.0f, false, true);
        float mw = nvg_text_width(vg, t_max, 12.0f, true);
        nvg_draw_text(vg, t_max, 12.0f, true, sr, sg, sb, 0.98f,
                      px + pw - 16.0f - mw, py + 174.0f, false, true);

        float temp_frac = bar->cpu_temp_valid ? (float)((bar->cached_cpu_max - 25.0) / 75.0) : 0.0f;
        res_draw_bar(vg, px + 16.0f, py + 188.0f, pw - 32.0f, 5.0f, temp_frac, sr, sg, sb, dark);

        // Load & Swap summary
        char sys_line[96];
        if (bar->res_swap_total_gb > 0.05) {
            snprintf(sys_line, sizeof(sys_line), "Load %.2f • %.2f • %.2f   |   Swap %.1f/%.1fG",
                     bar->res_load1, bar->res_load5, bar->res_load15,
                     bar->res_swap_used_gb, bar->res_swap_total_gb);
        } else {
            snprintf(sys_line, sizeof(sys_line), "Load Avg: %.2f • %.2f • %.2f",
                     bar->res_load1, bar->res_load5, bar->res_load15);
        }
        nvg_draw_text_clamped(vg, sys_line, 10.5f, false, tr, tg, tb, 0.58f,
                              px + 16.0f, py + 209.0f, pw - 32.0f);

        // Footer divider & Open System Monitor button
        float sy = py + 224.0f;
        nvgBeginPath(vg);
        nvgRect(vg, px + 12.0f, sy, pw - 24.0f, 1.0f);
        nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.13f : 0.10f));
        nvgFill(vg);
        sy += 6.0f;
        if (bar->res_menu_hover == 0) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, px + 10.0f, sy, pw - 20.0f, 32.0f, 8.0f);
            nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.14f : 0.08f));
            nvgFill(vg);
        }
        nvg_draw_text(vg, "Open System Monitor…", 12.0f, false, tr, tg, tb,
                      bar->res_menu_hover == 0 ? 0.98f : 0.84f, px + 18.0f, sy + 16.0f, false, true);
    }

    nvg_buffer_end(bar->res_menu_nvg_buf, bar->res_menu_scene);
}

static void res_anim_apply(aurade_topbar_t *bar) {
    double anchor_x = bar->cpu_temp_w > 0.0
        ? (bar->cpu_temp_x + bar->cpu_temp_w * 0.5)
        : (bar->res_menu_x + RES_MENU_BUFFER_W * 0.5);
    topbar_apply_droplet_anim(bar, bar->res_menu_scene, bar->res_menu_blur_node,
                              bar->res_anim, bar->res_target,
                              RES_MENU_BUFFER_W, RES_MENU_BUFFER_H,
                              bar->res_menu_x, res_menu_scene_y(bar),
                              RES_MENU_PANEL_X, RES_MENU_PANEL_Y,
                              RES_MENU_PANEL_W, RES_MENU_PANEL_H,
                              14.0, anchor_x);
}

static int res_anim_tick(void *data) {
    aurade_topbar_t *bar = data;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    double dt_ms = bar->res_last_ms ? (double)(now - bar->res_last_ms) : 8.0;
    bar->res_last_ms = now;
    double dt = dt_ms / 1000.0;
    if (dt < 0.001) dt = 0.001;
    if (dt > 0.05) dt = 0.05;

    bool active = spring_simulation_step(&bar->res_spring, dt);
    bar->res_anim = bar->res_spring.current_pos;
    if (!active) bar->res_anim = bar->res_target ? 1.0 : 0.0;
    res_anim_apply(bar);
    if (bar->server) schedule_all_outputs(bar->server);
    if (!active) {
        bar->res_last_ms = 0;
        if (!bar->res_target) {
            if (bar->res_menu_scene) wlr_scene_node_set_enabled(&bar->res_menu_scene->node, false);
            if (bar->res_menu_blur_node) wlr_scene_node_set_enabled(&bar->res_menu_blur_node->node, false);
        }
    } else {
        wl_event_source_timer_update(bar->res_anim_timer, 8);
    }
    return 0;
}

static void res_anim_to(aurade_topbar_t *bar, bool open) {
    bar->res_target = open;
    if (!bar->server || !bar->server->wl_display) {
        bar->res_anim = open ? 1.0 : 0.0;
        res_anim_apply(bar);
        return;
    }
    topbar_menu_spring_start(bar, &bar->res_spring, bar->res_anim, open);
    res_anim_apply(bar);
    if (!bar->res_anim_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(bar->server->wl_display);
        bar->res_anim_timer = wl_event_loop_add_timer(loop, res_anim_tick, bar);
    }
    bar->res_last_ms = 0;
    wl_event_source_timer_update(bar->res_anim_timer, 1);
}

static int res_poll_tick(void *data) {
    aurade_topbar_t *bar = data;
    if (!bar || !bar->res_menu_open) return 0;
    res_poll_telemetry(bar);
    res_menu_render(bar);
    topbar_render(bar);
    if (bar->server) schedule_all_outputs(bar->server);
    if (bar->res_poll_timer) {
        wl_event_source_timer_update(bar->res_poll_timer, 1000);
    }
    return 0;
}

static void topbar_open_res_menu(aurade_topbar_t *bar) {
    if (!bar) return;
    if (bar->power_menu_state != POWER_MENU_CLOSED) topbar_close_power_menu(bar);
    if (bar->bat_menu_open) topbar_close_bat_menu(bar);

    bar->res_menu_open = true;
    bar->res_menu_hover = -1;
    res_poll_telemetry(bar);

    int cx = (int)(bar->cpu_temp_x + bar->cpu_temp_w / 2.0 - RES_MENU_BUFFER_W / 2.0);
    if (cx + RES_MENU_BUFFER_W > bar->width - 4) cx = bar->width - RES_MENU_BUFFER_W - 4;
    if (cx < 4) cx = 4;
    bar->res_menu_x = cx;

    wlr_scene_node_set_enabled(&bar->res_menu_scene->node, true);
    wlr_scene_node_raise_to_top(&bar->res_menu_scene->node);
    if (bar->res_menu_blur_node) {
        glass_element_t gp = bar->server ? bar->server->config.glass_power_menu : (glass_element_t){ 0.85, 1.0, true };
        wlr_scene_blur_set_liquid_glass(bar->res_menu_blur_node, gp.liquid_glass);
        bool rm_glass = (gp.blur > 0.01 || gp.liquid_glass);
        wlr_scene_blur_set_strength(bar->res_menu_blur_node, (float)gp.blur);
        wlr_scene_node_set_enabled(&bar->res_menu_blur_node->node, rm_glass);
        wlr_scene_node_place_below(&bar->res_menu_blur_node->node, &bar->res_menu_scene->node);
    }
    res_menu_render(bar);
    res_anim_apply(bar);
    res_anim_to(bar, true);
    if (bar->server && bar->server->wl_display) {
        if (!bar->res_poll_timer) {
            struct wl_event_loop *loop = wl_display_get_event_loop(bar->server->wl_display);
            bar->res_poll_timer = wl_event_loop_add_timer(loop, res_poll_tick, bar);
        }
        if (bar->res_poll_timer) {
            wl_event_source_timer_update(bar->res_poll_timer, 1000);
        }
    }
    topbar_render(bar);
}

static void topbar_close_res_menu(aurade_topbar_t *bar) {
    if (!bar || !bar->res_menu_open) return;
    bar->res_menu_open = false;
    bar->res_menu_hover = -1;
    bar->hover_cpu_temp = false;
    if (bar->res_poll_timer) {
        wl_event_source_timer_update(bar->res_poll_timer, 0);
    }
    res_anim_to(bar, false);
    topbar_render(bar);
}

void topbar_open_power_menu(aurade_topbar_t *bar) {
    if (!bar) return;
    topbar_open_power_menu_at(bar, -1, -1);
}

void topbar_open_power_menu_at(aurade_topbar_t *bar, int anchor_x, int anchor_y) {
    if (!bar) return;
    if (anchor_x >= 0 && anchor_y >= 0) {
        int sw = (bar->server && bar->server->screen_width > 0) ? bar->server->screen_width : bar->width;
        int sh = (bar->server && bar->server->screen_height > 0) ? bar->server->screen_height : 1080;
        int x = anchor_x - POWER_MENU_BUFFER_W + 24;
        int y = anchor_y - POWER_MENU_BUFFER_H - 8;
        if (x < 8) x = 8;
        if (x + POWER_MENU_BUFFER_W > sw - 8) x = sw - POWER_MENU_BUFFER_W - 8;
        if (y < 8) y = 8;
        if (y + POWER_MENU_BUFFER_H > sh - 8) y = sh - POWER_MENU_BUFFER_H - 8;
        bar->power_menu_custom_pos = true;
        bar->power_menu_custom_x = x;
        bar->power_menu_custom_y = y;
    } else {
        bar->power_menu_custom_pos = false;
    }
    if (bar->bat_menu_open) topbar_close_bat_menu(bar);
    if (bar->res_menu_open) topbar_close_res_menu(bar);
    bar->power_menu_state = POWER_MENU_OPEN;
    bar->power_menu_confirm = POWER_ACTION_NONE;
    bar->pm_view_anim = 0.0;
    bar->pm_view_target = 0.0;
    bar->power_menu_hover_row = -1;
    bar->power_menu_confirm_hover = 0;
    bar->hover_sysmenu = true;

    wlr_scene_node_set_enabled(&bar->power_menu_scene->node, true);
    wlr_scene_node_raise_to_top(&bar->power_menu_scene->node);
    if (bar->power_menu_blur_node) {
        wlr_scene_node_set_position(&bar->power_menu_blur_node->node,
                                    (int)(power_menu_scene_x(bar) + POWER_MENU_PANEL_X),
                                    (int)(power_menu_scene_y(bar) + POWER_MENU_PANEL_Y));
        glass_element_t gp = bar->server ? bar->server->config.glass_power_menu : (glass_element_t){ 0.85, 1.0, true };
        wlr_scene_blur_set_liquid_glass(bar->power_menu_blur_node, gp.liquid_glass);
        bool pm_glass = (gp.blur > 0.01 || gp.liquid_glass);
        wlr_scene_blur_set_strength(bar->power_menu_blur_node, (float)gp.blur);
        wlr_scene_node_set_enabled(&bar->power_menu_blur_node->node, pm_glass);
        wlr_scene_node_place_below(&bar->power_menu_blur_node->node, &bar->power_menu_scene->node);
    }
    power_menu_render(bar);
    pm_anim_apply(bar);
    pm_anim_to(bar, true);
    topbar_render(bar);
}

bool topbar_power_menu_is_open(aurade_topbar_t *bar) {
    return bar && (bar->power_menu_state != POWER_MENU_CLOSED || bar->bat_menu_open || bar->res_menu_open);
}

void topbar_close_power_menu(aurade_topbar_t *bar) {
    if (!bar) return;
    if (bar->bat_menu_open) topbar_close_bat_menu(bar);
    if (bar->res_menu_open) topbar_close_res_menu(bar);
    if (bar->power_menu_state == POWER_MENU_CLOSED) return;

    bar->power_menu_state = POWER_MENU_CLOSED;
    bar->power_menu_confirm = POWER_ACTION_NONE;
    bar->power_menu_hover_row = -1;
    bar->power_menu_confirm_hover = 0;
    bar->hover_sysmenu = false;

    pm_anim_to(bar, false);
    topbar_render(bar);
}

bool topbar_handle_power_menu_click(aurade_topbar_t *bar, double x, double y) {
    if (!bar) return false;

    if (bar->res_menu_open) {
        int hit = res_menu_hit_test(bar, x, y);
        if (hit == 0) {
            topbar_close_res_menu(bar);
            app_launch_command("gnome-system-monitor 2>/dev/null || x-terminal-emulator -e htop 2>/dev/null &");
            return true;
        } else if (hit == -2) {
            topbar_close_res_menu(bar);
            return true;
        }
        return true;
    }

    if (bar->bat_menu_open) {
        int hit = bat_menu_hit_test(bar, x, y);
        if (hit >= 0 && hit <= 2) {
            bar->bat_profile = hit;
            apply_power_profile(hit);
            bat_menu_render(bar);
            return true;
        } else if (hit == 3) {
            topbar_close_bat_menu(bar);
            app_launch_settings("power");
            return true;
        } else if (hit == -2) {
            topbar_close_bat_menu(bar);
            return true;
        }
        return true;
    }

    if (bar->power_menu_state == POWER_MENU_CLOSED) return false;

    if (bar->power_menu_state == POWER_MENU_CONFIRM) {
        int button = power_menu_confirm_button_at(bar, x, y);
        if (button == 1) {
            // Back to the menu with smooth slide+fade transition.
            bar->power_menu_state = POWER_MENU_OPEN;
            bar->power_menu_confirm = POWER_ACTION_NONE;
            bar->power_menu_confirm_hover = 0;
            bar->power_menu_hover_row = -1;
            pm_view_anim_to(bar, 0.0);
        } else if (button == 2) {
            power_action_t action = bar->power_menu_confirm;
            topbar_close_power_menu(bar);
            power_menu_perform(bar, action);
        } else {
            topbar_close_power_menu(bar);
        }
        return true;
    }

    int row = power_menu_row_at(bar, x, y);
    if (row < 0) {
        topbar_close_power_menu(bar);
        return true;
    }

    power_action_t action = power_row_action[row];
    if (action == POWER_ACTION_RESTART || action == POWER_ACTION_SHUTDOWN ||
        action == POWER_ACTION_LOGOUT) {
        bar->power_menu_state = POWER_MENU_CONFIRM;
        bar->power_menu_confirm = action;
        bar->pm_last_confirm = action;
        bar->power_menu_confirm_hover = 0;
        pm_view_anim_to(bar, 1.0);
    } else {
        topbar_close_power_menu(bar);
        power_menu_perform(bar, action);
    }
    return true;
}

bool topbar_handle_motion(aurade_topbar_t *bar, double x, double y) {
    if (!bar || (bar->scene_buffer && !bar->scene_buffer->node.enabled)) return false;

    if (bar->res_menu_open) {
        int hit = res_menu_hit_test(bar, x, y);
        int hov = (hit >= 0) ? hit : -1;
        if (hov != bar->res_menu_hover) {
            bar->res_menu_hover = hov;
            res_menu_render(bar);
        }
    }

    if (bar->bat_menu_open) {
        int hit = bat_menu_hit_test(bar, x, y);
        int hov = (hit >= 0) ? hit : -1;
        if (hov != bar->bat_menu_hover) {
            bar->bat_menu_hover = hov;
            bat_menu_render(bar);
        }
    }

    if (bar->power_menu_state != POWER_MENU_CLOSED) {
        bool changed = false;
        if (bar->power_menu_state == POWER_MENU_OPEN) {
            int row = power_menu_row_at(bar, x, y);
            if (row != bar->power_menu_hover_row) {
                bar->power_menu_hover_row = row;
                changed = true;
            }
        } else {
            int button = power_menu_confirm_button_at(bar, x, y);
            if (button != bar->power_menu_confirm_hover) {
                bar->power_menu_confirm_hover = button;
                changed = true;
            }
        }
        if (changed) power_menu_render(bar);
    }

    double ly = y - (double)topbar_effective_y(bar);
    if (ly < -2.0 || ly > (double)bar->height + 2.0) {
        if (bar->hover_cc || bar->hover_sysmenu || bar->hover_rec || bar->hover_cpu_temp || bar->hover_clock || bar->hover_bat) {
            bar->hover_cc = false;
            bar->hover_sysmenu = false;
            bar->hover_rec = false;
            bar->hover_cpu_temp = false;
            bar->hover_clock = false;
            bar->hover_bat = false;
            topbar_render(bar);
        }
        return false;
    }

    bool cc = (x >= bar->cc_x && x <= bar->cc_x + bar->cc_w &&
               ly >= bar->cc_y && ly <= bar->cc_y + bar->cc_h);
    bool sysmenu = (x >= bar->sysmenu_x && x <= bar->sysmenu_x + bar->sysmenu_w &&
                    ly >= bar->sysmenu_y && ly <= bar->sysmenu_y + bar->sysmenu_h);
    bool rec = (bar->rec_w > 0 &&
                x >= bar->rec_x && x <= bar->rec_x + bar->rec_w &&
                ly >= bar->rec_y && ly <= bar->rec_y + bar->rec_h);
    bool temp = (bar->cpu_temp_w > 0 &&
                 x >= bar->cpu_temp_x && x <= bar->cpu_temp_x + bar->cpu_temp_w &&
                 ly >= bar->cpu_temp_y && ly <= bar->cpu_temp_y + bar->cpu_temp_h);
    bool clk = (bar->clock_w > 0 && x >= bar->clock_x && x <= bar->clock_x + bar->clock_w);
    bool bat = (bar->bat_w > 0 &&
                x >= bar->bat_x && x <= bar->bat_x + bar->bat_w &&
                ly >= bar->bat_y && ly <= bar->bat_y + bar->bat_h);

    if (cc != bar->hover_cc || sysmenu != bar->hover_sysmenu ||
        rec != bar->hover_rec || temp != bar->hover_cpu_temp ||
        clk != bar->hover_clock || bat != bar->hover_bat) {
        bar->hover_cc = cc;
        bar->hover_sysmenu = sysmenu;
        bar->hover_rec = rec;
        bar->hover_cpu_temp = temp;
        bar->hover_clock = clk;
        bar->hover_bat = bat;
        topbar_render(bar);
        return true;
    }

    if (bar->server->music_pill &&
        music_pill_get_pos(bar->server->music_pill) == MUSIC_PILL_POS_TOPBAR_CENTER) {
        if (music_pill_handle_topbar_motion(bar->server->music_pill, x, y)) {
            topbar_render(bar);
            return true;
        }
    }

    return false;
}

bool topbar_handle_click(aurade_topbar_t *bar, double x, double y) {
    if (!bar) return false;
    if (bar->scene_buffer && !bar->scene_buffer->node.enabled) return false;
    y -= (double)topbar_effective_y(bar);
    if (y < 0.0 || y > (double)bar->height) return false;

    // Music pill in topbar center
    if (bar->server->music_pill &&
        music_pill_get_pos(bar->server->music_pill) == MUSIC_PILL_POS_TOPBAR_CENTER) {
        if (music_pill_handle_topbar_click(bar->server->music_pill, x, y)) {
            topbar_render(bar);
            return true;
        }
    }

    // Processor temperature widget click -> Toggle Resources & Thermal popover
    if (bar->cpu_temp_w > 0 &&
        x >= bar->cpu_temp_x && x <= bar->cpu_temp_x + bar->cpu_temp_w &&
        y >= bar->cpu_temp_y && y <= bar->cpu_temp_y + bar->cpu_temp_h) {
        if (bar->res_menu_open) {
            topbar_close_res_menu(bar);
        } else {
            topbar_open_res_menu(bar);
        }
        return true;
    }

    // Screen recording pill click -> Stop recording
    if (bar->rec_w > 0 &&
        x >= bar->rec_x && x <= bar->rec_x + bar->rec_w &&
        y >= bar->rec_y && y <= bar->rec_y + bar->rec_h) {
        if (bar->server && bar->server->screenshot) {
            screenshot_stop_recording(bar->server->screenshot);
        }
        return true;
    }

    // Sun logo toggles the system power menu.
    if (bar->sysmenu_w > 0 &&
        x >= bar->sysmenu_x && x <= bar->sysmenu_x + bar->sysmenu_w &&
        y >= bar->sysmenu_y && y <= bar->sysmenu_y + bar->sysmenu_h) {
        if (bar->power_menu_state == POWER_MENU_CLOSED) {
            topbar_open_power_menu(bar);
        } else {
            topbar_close_power_menu(bar);
        }
        return true;
    }

    // Battery icon toggles Battery & Power Mode popover
    if (bar->bat_w > 0 &&
        x >= bar->bat_x && x <= bar->bat_x + bar->bat_w &&
        y >= bar->bat_y && y <= bar->bat_y + bar->bat_h) {
        if (bar->bat_menu_open) {
            topbar_close_bat_menu(bar);
        } else {
            topbar_open_bat_menu(bar);
        }
        return true;
    }

    // Control Center
    if (x >= bar->cc_x && x <= bar->cc_x + bar->cc_w &&
        y >= bar->cc_y && y <= bar->cc_y + bar->cc_h) {
        // Start a short way in and let the spring finish the drop-in, so the
        // panel scales and fades in instead of appearing fully formed.
        server_handle_gesture_begin(bar->server, ACTION_CONTROL_CENTER);
        server_handle_gesture_update(bar->server, -16.0, 0, 1.0);
        server_handle_gesture_end(bar->server, false, -500.0, 0);
        return true;
    }

    // Clock -> Toggle Notification Center with Calendar
    if (bar->clock_w > 0 && x >= bar->clock_x && x <= bar->clock_x + bar->clock_w) {
        if (bar->server && bar->server->notifications) {
            notifications_nc_toggle_calendar(bar->server->notifications);
        }
        return true;
    }

    return !topbar_is_merged(bar); // When merged with dock, let clicks pass through to dock icons.
}

void topbar_destroy(aurade_topbar_t *bar) {
    if (!bar) return;
    if (bar->res_poll_timer) wl_event_source_remove(bar->res_poll_timer);
    if (bar->res_anim_timer) wl_event_source_remove(bar->res_anim_timer);
    if (bar->blur_node) {
        wlr_scene_node_destroy(&bar->blur_node->node);
        bar->blur_node = NULL;
    }
    if (bar->power_menu_blur_node) {
        wlr_scene_node_destroy(&bar->power_menu_blur_node->node);
        bar->power_menu_blur_node = NULL;
    }
    if (bar->bat_menu_blur_node) {
        wlr_scene_node_destroy(&bar->bat_menu_blur_node->node);
        bar->bat_menu_blur_node = NULL;
    }
    if (bar->res_menu_blur_node) {
        wlr_scene_node_destroy(&bar->res_menu_blur_node->node);
        bar->res_menu_blur_node = NULL;
    }
    if (bar->res_menu_nvg_buf) {
        nvg_buffer_destroy(bar->res_menu_nvg_buf);
        bar->res_menu_nvg_buf = NULL;
    }
    if (bar->bat_menu_nvg_buf) {
        nvg_buffer_destroy(bar->bat_menu_nvg_buf);
        bar->bat_menu_nvg_buf = NULL;
    }
    if (bar->power_menu_nvg_buf) {
        nvg_buffer_destroy(bar->power_menu_nvg_buf);
        bar->power_menu_nvg_buf = NULL;
    }
    if (bar->nvg_buf) {
        nvg_buffer_destroy(bar->nvg_buf);
        bar->nvg_buf = NULL;
    }
    free(bar);
}
