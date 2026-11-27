#include "topbar.h"
#include "launchpad.h"
#include "control_center.h"
#include "../ext/extension.h"
#include "music_pill.h"
#include "notifications.h"
#include "screenshot.h"
#include "wallpaper.h"
#include <time.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <glob.h>

#define FONT_UI "Inter"

// system menu geometry. The menu lives in its own scene buffer parented to the
// overlay tree so it paints above windows, the dock, and other shell chrome.
#define POWER_MENU_BUFFER_W 288
#define POWER_MENU_BUFFER_H 256
#define POWER_MENU_PANEL_X 10.0
#define POWER_MENU_PANEL_Y 10.0
#define POWER_MENU_PANEL_W 268.0
#define POWER_MENU_PANEL_H 228.0
#define POWER_MENU_SCENE_X 4
#define POWER_MENU_SCENE_Y TOPBAR_HEIGHT
#define POWER_MENU_ROW_H 32.0
#define POWER_MENU_ITEM_COUNT 6
#define POWER_BUTTON_Y 160.0
#define POWER_BUTTON_W 96.0
#define POWER_BUTTON_H 34.0

static const double power_row_y[POWER_MENU_ITEM_COUNT] = { 18.0, 56.0, 88.0, 120.0, 152.0, 190.0 };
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

aurade_topbar_t *topbar_create(aurade_server_t *server) {
    aurade_topbar_t *bar = calloc(1, sizeof(*bar));
    bar->server = server;
    bar->width = server->screen_width > 0 ? server->screen_width : 1920;
    bar->height = TOPBAR_HEIGHT;
    strncpy(bar->active_app_title, "Finder", sizeof(bar->active_app_title) - 1);

    bar->buffer = cairo_buffer_create(bar->width, bar->height);
    bar->scene_buffer = wlr_scene_buffer_create(server->shell_tree, &bar->buffer->base);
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
    bar->power_menu_buffer = cairo_buffer_create(POWER_MENU_BUFFER_W, POWER_MENU_BUFFER_H);
    bar->power_menu_scene = wlr_scene_buffer_create(server->overlay_tree,
                                                    &bar->power_menu_buffer->base);
    wlr_scene_node_set_position(&bar->power_menu_scene->node,
                                POWER_MENU_SCENE_X, POWER_MENU_SCENE_Y);
    wlr_scene_node_set_enabled(&bar->power_menu_scene->node, false);

    bar->power_menu_blur_node = wlr_scene_blur_create(server->overlay_tree,
                                                      (int)POWER_MENU_PANEL_W,
                                                      (int)POWER_MENU_PANEL_H);
    if (bar->power_menu_blur_node) {
        wlr_scene_node_set_position(&bar->power_menu_blur_node->node,
                                    (int)(POWER_MENU_SCENE_X + POWER_MENU_PANEL_X),
                                    (int)(POWER_MENU_SCENE_Y + POWER_MENU_PANEL_Y));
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
    bar->bat_menu_buffer = cairo_buffer_create(BAT_MENU_BUFFER_W, BAT_MENU_BUFFER_H);
    bar->bat_menu_scene = wlr_scene_buffer_create(server->overlay_tree,
                                                  &bar->bat_menu_buffer->base);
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

    topbar_render(bar);
    return bar;
}

void topbar_resize(aurade_topbar_t *bar, int width) {
    if (!bar || bar->width == width) return;
    bar->width = width;
    cairo_buffer_resize(bar->buffer, width, bar->height);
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

void topbar_update_visibility(aurade_topbar_t *bar) {
    if (!bar || !bar->server || !bar->scene_buffer) return;
    aurade_server_t *server = bar->server;

    bool overlay_open = (server->launchpad && server->launchpad->active) ||
                        server->gesture_mode == GESTURE_MODE_MISSION_CONTROL ||
                        server->gesture_mode == GESTURE_MODE_LAUNCHPAD;

    bool has_fullscreen = false;
    if (!overlay_open) {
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
                has_fullscreen = true;
                break;
            }
        }
    }

    if (has_fullscreen) {
        topbar_close_power_menu(bar);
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
        int y = visible ? 0 : -bar->height;
        bar->hide_anim = visible ? 0.0 : 1.0;
        wlr_scene_node_set_position(&bar->scene_buffer->node, 0, y);
        wlr_scene_node_set_enabled(&bar->scene_buffer->node, visible);
        if (bar->blur_node) {
            wlr_scene_node_set_position(&bar->blur_node->node, 0, y);
            bool tb_blur = visible && (server->config.glass_topbar.blur > 0.01 || server->config.glass_topbar.liquid_glass);
            wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
        }
    }
}

void topbar_tick(aurade_topbar_t *bar, double dt) {
    if (!bar || !bar->server || !bar->scene_buffer || !bar->slide_animating) return;
    double target = bar->target_hidden ? 1.0 : 0.0;
    double alpha = 1.0 - exp(-15.0 * dt);
    if (alpha > 1.0) alpha = 1.0;
    bar->hide_anim += (target - bar->hide_anim) * alpha;

    if (fabs(target - bar->hide_anim) < 0.005) {
        bar->hide_anim = target;
        bar->slide_animating = false;
    }

    int y = (int)lround(-(double)bar->height * bar->hide_anim);
    bool visible = (bar->hide_anim < 0.995);

    wlr_scene_node_set_position(&bar->scene_buffer->node, 0, y);
    wlr_scene_node_set_enabled(&bar->scene_buffer->node, visible);
    if (bar->blur_node) {
        wlr_scene_node_set_position(&bar->blur_node->node, 0, y);
        bool tb_blur = visible && (bar->server->config.glass_topbar.blur > 0.01 || bar->server->config.glass_topbar.liquid_glass);
        wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
    }
}

bool topbar_is_visible(const aurade_topbar_t *bar) {
    return bar && !bar->target_hidden && bar->scene_buffer && bar->scene_buffer->node.enabled;
}


void topbar_render(aurade_topbar_t *bar) {
    if (!bar || !bar->buffer || !bar->buffer->cr) return;
    bar->needs_render = false;
    cairo_t *cr = bar->buffer->cr;
    int w = bar->width;
    int h = bar->height;

    cairo_buffer_clear(bar->buffer);

    glass_element_t gt = bar->server ? bar->server->config.glass_topbar : (glass_element_t){ 0.72, 0.0, false };
    if (bar->blur_node) {
        bool tb_blur = (gt.blur > 0.01 || gt.liquid_glass);
        wlr_scene_blur_set_strength(bar->blur_node, (float)gt.blur);
        wlr_scene_blur_set_liquid_glass(bar->blur_node, gt.liquid_glass);
        wlr_scene_node_set_enabled(&bar->blur_node->node, tb_blur);
    }

    // Topbar rendered as pure soft vignette shading ("просто затінення")
    double op_scale = gt.opacity / 0.72;
    if (op_scale < 0.0) op_scale = 0.0;
    if (op_scale > 1.4) op_scale = 1.4;
    cairo_pattern_t *bg = cairo_pattern_create_linear(0, 0, 0, h);
    cairo_pattern_add_color_stop_rgba(bg, 0.0, 0.0, 0.0, 0.0, 0.42 * op_scale);
    cairo_pattern_add_color_stop_rgba(bg, 0.55, 0.0, 0.0, 0.0, 0.18 * op_scale);
    cairo_pattern_add_color_stop_rgba(bg, 1.0, 0.0, 0.0, 0.0, 0.0);
    cairo_set_source(cr, bg);
    cairo_rectangle(cr, 0, 0, w, h);
    cairo_fill(cr);
    cairo_pattern_destroy(bg);


    // system menu glyph. Hover/open uses the same soft capsule as fluid.
    bar->sysmenu_x = 4.0;
    bar->sysmenu_y = 3.0;
    bar->sysmenu_w = 28.0;
    bar->sysmenu_h = h - 6.0;
    if (bar->hover_sysmenu || bar->power_menu_state != POWER_MENU_CLOSED) {
        draw_rounded_rect(cr, bar->sysmenu_x, bar->sysmenu_y, bar->sysmenu_w, bar->sysmenu_h, 5.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
        cairo_fill(cr);
    }
    draw_sun_logo(cr, 18.0, h / 2.0 + 1.0, 16.0, 0.94);

    // Right-hand status area, laid out from the clock inwards.
    time_t now = time(NULL);
    static time_t last_clock_sec = 0;
    static char cached_clock_str[64] = {0};
    static double cached_clock_w = 0.0;
    if (now != last_clock_sec || cached_clock_w <= 0.0) {
        last_clock_sec = now;
        struct tm tm;
        localtime_r(&now, &tm);
        strftime(cached_clock_str, sizeof(cached_clock_str), "%a %b %-d  %-I:%M %p", &tm);
        cached_clock_w = text_width(cr, cached_clock_str, FONT_UI, 12.5, true);
    }

    double clock_x = w - 14.0 - cached_clock_w;
    bar->clock_x = clock_x - 8.0;
    bar->clock_w = cached_clock_w + 16.0;
    bool cal_open = bar->server && notifications_nc_calendar_is_open(bar->server->notifications);
    if (bar->hover_clock || cal_open) {
        draw_rounded_rect(cr, bar->clock_x, 3.0, bar->clock_w, h - 6.0, (h - 6.0) / 2.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, cal_open ? 0.22 : 0.14);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, cal_open ? 0.22 : 0.12);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
    }
    draw_text(cr, cached_clock_str, FONT_UI, 12.5, true,
              1.0, 1.0, 1.0, (bar->hover_clock || cal_open) ? 1.0 : 0.92,
              clock_x, h / 2.0, false, true);

    double cursor_x = clock_x - 16.0;

    int capacity = 0;
    bool charging = false;
    bar->bat_w = 0.0;
    if (read_battery(&capacity, &charging)) {
        bool show_pct = bar->server && bar->server->config.topbar_battery_percent;
        char pct_str[12] = {0};
        double pct_w = 0.0;
        if (show_pct) {
            snprintf(pct_str, sizeof(pct_str), "%d%%", capacity);
            pct_w = text_width(cr, pct_str, FONT_UI, 11.5, true) + 5.0;
        }
        double bw = 23.0, bh = 11.0;
        double pill_w = bw + pct_w + 12.0;
        double pill_h = 18.0;
        cursor_x -= pill_w;
        bar->bat_x = cursor_x;
        bar->bat_y = (h - pill_h) / 2.0;
        bar->bat_w = pill_w;
        bar->bat_h = pill_h;

        if (bar->hover_bat || bar->bat_menu_open) {
            draw_rounded_rect(cr, bar->bat_x, bar->bat_y, pill_w, pill_h, pill_h / 2.0);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, bar->bat_menu_open ? 0.22 : 0.14);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, bar->bat_menu_open ? 0.24 : 0.14);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
        }

        double ix = bar->bat_x + 6.0;
        if (show_pct) {
            draw_text(cr, pct_str, FONT_UI, 11.5, true,
                      1.0, 1.0, 1.0, (bar->hover_bat || bar->bat_menu_open) ? 1.0 : 0.90,
                      ix, h / 2.0, false, true);
            ix += pct_w;
        }
        draw_battery_icon(cr, ix, (h - bh) / 2.0, bw, bh,
                          capacity / 100.0,
                          (bar->hover_bat || bar->bat_menu_open) ? 1.0 : 0.92,
                          charging);
        cursor_x -= 8.0;
    }

    // Control Center pill
    double cc_w = 30.0, cc_h = 17.0;
    cursor_x -= cc_w;
    bar->cc_x = cursor_x;
    bar->cc_y = (h - cc_h) / 2.0;
    bar->cc_w = cc_w;
    bar->cc_h = cc_h;

    draw_rounded_rect(cr, cursor_x, bar->cc_y, cc_w, cc_h, cc_h / 2.0);
    bool cc_open = bar->server && control_center_is_open(bar->server->control_center);
    if (bar->hover_cc || cc_open) {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.22);
    } else {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.12);
    }
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.18);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    draw_icon_tint(1.0, 1.0, 1.0);
    draw_control_center_icon(cr, cursor_x + cc_w / 2.0, h / 2.0, 15.0,
                             (bar->hover_cc || cc_open) ? 1.0 : 0.88);

    cursor_x -= 8.0;

    // Processor Temperature Widget (Average and Max)
    bool show_cpu = bar->server && bar->server->config.topbar_cpu_temp;
    if (show_cpu) {
        uint64_t now_ms = get_time_monotonic_ms();
        if (bar->last_temp_check_ms == 0 || (now_ms - bar->last_temp_check_ms >= 1000)) {
            bar->last_temp_check_ms = now_ms;
            double avg = 0.0, max = 0.0;
            if (read_cpu_temp(&avg, &max)) {
                bar->cached_cpu_avg = avg;
                bar->cached_cpu_max = max;
                bar->cpu_temp_valid = true;
            }
        }

        if (bar->cpu_temp_valid) {
            double avg = bar->cached_cpu_avg;
            double max = bar->cached_cpu_max;

            char str_avg_lbl[] = "avg ";
            char str_avg_val[16]; snprintf(str_avg_val, sizeof(str_avg_val), "%.0f°", avg);
            char str_sep[] = "  ";
            char str_max_lbl[] = "max ";
            char str_max_val[16]; snprintf(str_max_val, sizeof(str_max_val), "%.0f°", max);

            double icon_sz = 13.0;
            double pad_h = 7.0;
            double fsz = 11.0;

            double w_avg_lbl = text_width(cr, str_avg_lbl, FONT_UI, fsz, false);
            double w_avg_val = text_width(cr, str_avg_val, FONT_UI, fsz, true);
            double w_sep     = text_width(cr, str_sep,     FONT_UI, fsz, false);
            double w_max_lbl = text_width(cr, str_max_lbl, FONT_UI, fsz, false);
            double w_max_val = text_width(cr, str_max_val, FONT_UI, fsz, true);

            double content_w = icon_sz + 6.0 + w_avg_lbl + w_avg_val + w_sep + w_max_lbl + w_max_val;
            double pill_w = pad_h * 2.0 + content_w;
            double pill_h = 18.0;

            cursor_x -= pill_w;
            bar->cpu_temp_x = cursor_x;
            bar->cpu_temp_y = (h - pill_h) / 2.0;
            bar->cpu_temp_w = pill_w;
            bar->cpu_temp_h = pill_h;

            // Draw pill container
            draw_rounded_rect(cr, bar->cpu_temp_x, bar->cpu_temp_y, pill_w, pill_h, pill_h / 2.0);
            if (bar->hover_cpu_temp) {
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.20);
            } else {
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.10);
            }
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, bar->hover_cpu_temp ? 0.26 : 0.15);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);

            // Dynamic color tint based on temperature
            double tr = 1.0, tg = 1.0, tb = 1.0;
            if (max >= 80.0) { tr = 1.0; tg = 0.35; tb = 0.32; }
            else if (max >= 65.0) { tr = 1.0; tg = 0.80; tb = 0.35; }
            else { tr = 0.85; tg = 0.92; tb = 1.0; }

            // CPU Icon
            double icon_cx = bar->cpu_temp_x + pad_h + icon_sz / 2.0;
            double icon_cy = h / 2.0;
            draw_icon_tint(tr, tg, tb);
            draw_cpu_icon(cr, icon_cx, icon_cy, icon_sz, 0.95);

            // Text
            double tx = icon_cx + icon_sz / 2.0 + 6.0;
            draw_text(cr, str_avg_lbl, FONT_UI, fsz, false, 1.0, 1.0, 1.0, 0.60, tx, h / 2.0, false, true);
            tx += w_avg_lbl;
            draw_text(cr, str_avg_val, FONT_UI, fsz, true, 1.0, 1.0, 1.0, 0.95, tx, h / 2.0, false, true);
            tx += w_avg_val;
            draw_text(cr, str_sep, FONT_UI, fsz, false, 1.0, 1.0, 1.0, 0.40, tx, h / 2.0, false, true);
            tx += w_sep;
            draw_text(cr, str_max_lbl, FONT_UI, fsz, false, 1.0, 1.0, 1.0, 0.60, tx, h / 2.0, false, true);
            tx += w_max_lbl;
            draw_text(cr, str_max_val, FONT_UI, fsz, true, tr, tg, tb, 0.98, tx, h / 2.0, false, true);

            cursor_x -= 8.0;
        } else {
            bar->cpu_temp_w = 0;
            bar->cpu_temp_h = 0;
        }
    } else {
        bar->cpu_temp_w = 0;
        bar->cpu_temp_h = 0;
    }

    // Screen recording status pill
    bool is_rec = bar->server && screenshot_is_recording(bar->server->screenshot);
    if (is_rec) {
        uint32_t dur = screenshot_get_recording_duration_sec(bar->server->screenshot);
        uint32_t mins = dur / 60;
        uint32_t secs = dur % 60;
        char dur_str[32];
        snprintf(dur_str, sizeof(dur_str), "%02u:%02u", mins, secs);

        double dur_w = text_width(cr, dur_str, FONT_UI, 11.5, true);
        double rec_w = 8.0 + 8.0 + 5.0 + dur_w + 6.0 + 8.0 + 8.0;
        double rec_h = 20.0;
        cursor_x -= rec_w;
        bar->rec_x = cursor_x;
        bar->rec_y = (h - rec_h) / 2.0;
        bar->rec_w = rec_w;
        bar->rec_h = rec_h;

        // Pill container
        draw_rounded_rect(cr, bar->rec_x, bar->rec_y, bar->rec_w, bar->rec_h, rec_h / 2.0);
        if (bar->hover_rec) {
            cairo_set_source_rgba(cr, 0.90, 0.15, 0.15, 0.38);
        } else {
            cairo_set_source_rgba(cr, 0.85, 0.12, 0.12, 0.22);
        }
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1.0, 0.25, 0.25, 0.55);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        // Pulsing red recording dot
        struct timespec tms;
        clock_gettime(CLOCK_MONOTONIC, &tms);
        double t_sec = tms.tv_sec + tms.tv_nsec / 1e9;
        double pulse = 0.65 + 0.35 * sin(t_sec * 4.0);

        double dot_cx = bar->rec_x + 8.0 + 4.0;
        double dot_cy = h / 2.0;
        cairo_arc(cr, dot_cx, dot_cy, 4.0, 0, 2 * M_PI);
        cairo_set_source_rgba(cr, 1.0, 0.20, 0.20, pulse);
        cairo_fill(cr);

        // Duration string
        double text_x = dot_cx + 4.0 + 5.0;
        draw_text(cr, dur_str, FONT_UI, 11.5, true,
                  1.0, 1.0, 1.0, 0.95, text_x, h / 2.0, false, true);

        // Stop icon
        double stop_x = text_x + dur_w + 6.0;
        double stop_y = (h - 8.0) / 2.0;
        draw_rounded_rect(cr, stop_x, stop_y, 8.0, 8.0, 2.0);
        cairo_set_source_rgba(cr, 1.0, 0.35, 0.35, 0.95);
        cairo_fill(cr);
    } else {
        bar->rec_x = 0;
        bar->rec_y = 0;
        bar->rec_w = 0;
        bar->rec_h = 0;
        bar->hover_rec = false;
    }

    // Dynamic Island / Music Pill in topbar center
    if (bar->server->music_pill &&
        music_pill_get_pos(bar->server->music_pill) == MUSIC_PILL_POS_TOPBAR_CENTER) {
        music_pill_render_topbar(bar->server->music_pill, cr, w, h);
    }

    // Active application name clamped before the Dynamic Pill / right status area
    {
        double app_x = 36.0;
        double right_limit = (bar->rec_w > 0.0 && bar->rec_x < cursor_x) ? (bar->rec_x - 12.0) : (cursor_x - 14.0);
        if (bar->server->music_pill &&
            music_pill_get_pos(bar->server->music_pill) == MUSIC_PILL_POS_TOPBAR_CENTER &&
            bar->server->music_pill->active &&
            bar->server->music_pill->pill_w > 0.0) {
            double pill_left = bar->server->music_pill->pill_x - 14.0;
            if (pill_left < right_limit) right_limit = pill_left;
        }
        double max_app_w = right_limit - app_x;
        if (max_app_w > 24.0) {
            draw_text_clamped(cr, bar->active_app_title, FONT_UI, 13.0, true,
                              1.0, 1.0, 1.0, 0.96, app_x, h / 2.0, max_app_w);
        }
    }

    if (bar->server && bar->server->ext) {
        ext_manager_render_topbar(bar->server->ext, cr, w, h);
    }

    cairo_buffer_apply_to_scene(bar->buffer, bar->scene_buffer);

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

static int power_menu_row_at(double x, double y) {
    double mx = x - POWER_MENU_SCENE_X;
    double my = y - POWER_MENU_SCENE_Y;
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

static int power_menu_confirm_button_at(double x, double y) {
    double mx = x - POWER_MENU_SCENE_X;
    double my = y - POWER_MENU_SCENE_Y;
    if (my < POWER_BUTTON_Y || my > POWER_BUTTON_Y + POWER_BUTTON_H) return 0;
    if (mx >= 30.0 && mx <= 30.0 + POWER_BUTTON_W) return 1;
    if (mx >= 162.0 && mx <= 162.0 + POWER_BUTTON_W) return 2;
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

static void draw_power_button(cairo_t *cr, double x, double y, double w, double h,
                              const char *label, bool primary, bool hover) {
    draw_rounded_rect(cr, x, y, w, h, 8.0);
    if (primary) {
        cairo_set_source_rgba(cr, hover ? 0.94 : 0.80, 0.20, 0.18, 0.96);
    } else {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, hover ? 0.24 : 0.12);
    }
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.18);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);

    draw_text(cr, label, FONT_UI, 12.5, true, 1.0, 1.0, 1.0, 0.96,
              x + w / 2.0, y + h / 2.0, true, true);
}

static void power_menu_render(aurade_topbar_t *bar) {
    if (!bar || !bar->power_menu_buffer || !bar->power_menu_buffer->cr) return;
    cairo_t *cr = bar->power_menu_buffer->cr;

    cairo_buffer_clear(bar->power_menu_buffer);
    if (bar->power_menu_state == POWER_MENU_CLOSED) {
        cairo_buffer_apply_to_scene(bar->power_menu_buffer, bar->power_menu_scene);
        return;
    }

    draw_drop_shadow(cr, POWER_MENU_PANEL_X, POWER_MENU_PANEL_Y,
                     POWER_MENU_PANEL_W, POWER_MENU_PANEL_H, 12.0, 10.0, 0.55);

    // 1. Refractive depth gradient body tint overlay (translucent)
    draw_rounded_rect(cr, POWER_MENU_PANEL_X, POWER_MENU_PANEL_Y,
                      POWER_MENU_PANEL_W, POWER_MENU_PANEL_H, 12.0);
    cairo_pattern_t *bg = cairo_pattern_create_linear(POWER_MENU_PANEL_X, POWER_MENU_PANEL_Y,
                                                      POWER_MENU_PANEL_X, POWER_MENU_PANEL_Y + POWER_MENU_PANEL_H);
    cairo_pattern_add_color_stop_rgba(bg, 0.0, 0.22, 0.20, 0.32, 0.30);
    cairo_pattern_add_color_stop_rgba(bg, 1.0, 0.10, 0.09, 0.18, 0.46);
    cairo_set_source(cr, bg);
    cairo_fill(cr);
    cairo_pattern_destroy(bg);

    // 2. Caustic surface sheen wash across top 35%
    cairo_save(cr);
    draw_rounded_rect(cr, POWER_MENU_PANEL_X, POWER_MENU_PANEL_Y,
                      POWER_MENU_PANEL_W, POWER_MENU_PANEL_H, 12.0);
    cairo_clip(cr);
    double sheen_h = POWER_MENU_PANEL_H * 0.35;
    double gl = cairo_buffer_get_glass_light();
    cairo_pattern_t *sheen = cairo_pattern_create_linear(POWER_MENU_PANEL_X, POWER_MENU_PANEL_Y,
                                                        POWER_MENU_PANEL_X, POWER_MENU_PANEL_Y + sheen_h);
    cairo_pattern_add_color_stop_rgba(sheen, 0.0, 1.0, 1.0, 1.0, 0.10 * gl);
    cairo_pattern_add_color_stop_rgba(sheen, 0.60, 1.0, 1.0, 1.0, 0.03 * gl);
    cairo_pattern_add_color_stop_rgba(sheen, 1.0, 1.0, 1.0, 1.0, 0.0);
    cairo_rectangle(cr, POWER_MENU_PANEL_X, POWER_MENU_PANEL_Y, POWER_MENU_PANEL_W, sheen_h);
    cairo_set_source(cr, sheen);
    cairo_fill(cr);
    cairo_pattern_destroy(sheen);
    cairo_restore(cr);

    // 3. Liquid Glass Refractive Edge Cushion ("заломлення світла по сторонах")
    draw_refractive_glass_rim(cr, POWER_MENU_PANEL_X, POWER_MENU_PANEL_Y,
                              POWER_MENU_PANEL_W, POWER_MENU_PANEL_H, 12.0, 0.70);

    if (bar->power_menu_state == POWER_MENU_OPEN) {
        for (int i = 0; i < POWER_MENU_ITEM_COUNT; i++) {
            double ry = power_row_y[i];

            if (i == bar->power_menu_hover_row) {
                draw_rounded_rect(cr, POWER_MENU_PANEL_X + 6.0, ry + 1.0,
                                  POWER_MENU_PANEL_W - 12.0, POWER_MENU_ROW_H - 2.0, 8.0);
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
                cairo_fill_preserve(cr);
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
                cairo_set_line_width(cr, 1.0);
                cairo_stroke(cr);
            }

            draw_text(cr, power_row_label[i], FONT_UI, 13.0, false,
                      1.0, 1.0, 1.0, i == bar->power_menu_hover_row ? 1.0 : 0.90,
                      POWER_MENU_PANEL_X + 16.0, ry + POWER_MENU_ROW_H / 2.0,
                      false, true);
        }

        double sep_ys[2] = { 52.0, 186.0 };
        for (int s = 0; s < 2; s++) {
            cairo_pattern_t *sp = cairo_pattern_create_linear(POWER_MENU_PANEL_X + 10.0, 0,
                                                              POWER_MENU_PANEL_X + POWER_MENU_PANEL_W - 10.0, 0);
            cairo_pattern_add_color_stop_rgba(sp, 0.0, 1.0, 1.0, 1.0, 0.0);
            cairo_pattern_add_color_stop_rgba(sp, 0.15, 1.0, 1.0, 1.0, 0.16);
            cairo_pattern_add_color_stop_rgba(sp, 0.85, 1.0, 1.0, 1.0, 0.16);
            cairo_pattern_add_color_stop_rgba(sp, 1.0, 1.0, 1.0, 1.0, 0.0);
            cairo_set_source(cr, sp);
            cairo_rectangle(cr, POWER_MENU_PANEL_X + 10.0, sep_ys[s],
                            POWER_MENU_PANEL_W - 20.0, 1.0);
            cairo_fill(cr);
            cairo_pattern_destroy(sp);
        }
    } else {
        power_action_t action = bar->power_menu_confirm;

        draw_text(cr, power_confirm_title(action), FONT_UI, 14.0, true,
                  1.0, 1.0, 1.0, 0.96,
                  POWER_MENU_PANEL_X + POWER_MENU_PANEL_W / 2.0, 44.0,
                  true, true);
        draw_text(cr, power_confirm_subtitle(action), FONT_UI, 11.5, false,
                  1.0, 1.0, 1.0, 0.62,
                  POWER_MENU_PANEL_X + POWER_MENU_PANEL_W / 2.0, 72.0,
                  true, true);

        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.10);
        cairo_rectangle(cr, POWER_MENU_PANEL_X + 8.0, 116.0,
                        POWER_MENU_PANEL_W - 16.0, 1.0);
        cairo_fill(cr);

        draw_power_button(cr, 30.0, POWER_BUTTON_Y, POWER_BUTTON_W, POWER_BUTTON_H,
                          "Cancel", false, bar->power_menu_confirm_hover == 1);
        draw_power_button(cr, 162.0, POWER_BUTTON_Y, POWER_BUTTON_W, POWER_BUTTON_H,
                          power_confirm_label(action), true,
                          bar->power_menu_confirm_hover == 2);
    }

    cairo_buffer_apply_to_scene(bar->power_menu_buffer, bar->power_menu_scene);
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

static void pm_anim_apply(aurade_topbar_t *bar) {
    double t = bar->pm_anim;
    double e = 1.0 - pow(1.0 - t, 3.0);          // ease-out cubic
    double sc = 0.94 + 0.06 * e;
    double dy = -10.0 * (1.0 - e);
    (void)sc;
    if (bar->power_menu_scene) {
        wlr_scene_buffer_set_opacity(bar->power_menu_scene, (float)e);
        wlr_scene_node_set_position(&bar->power_menu_scene->node,
                                    POWER_MENU_SCENE_X, (int)(POWER_MENU_SCENE_Y + dy));
    }
    if (bar->power_menu_blur_node) {
        wlr_scene_node_set_position(&bar->power_menu_blur_node->node,
                                    (int)(POWER_MENU_SCENE_X + POWER_MENU_PANEL_X),
                                    (int)(POWER_MENU_SCENE_Y + POWER_MENU_PANEL_Y + dy));
        glass_element_t gp = bar->server ? bar->server->config.glass_power_menu : (glass_element_t){ 0.85, 1.0, true };
        wlr_scene_blur_set_strength(bar->power_menu_blur_node, (float)(gp.blur * e));
    }
}

static int pm_anim_tick(void *data) {
    aurade_topbar_t *bar = data;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    double dt = bar->pm_last_ms ? (double)(now - bar->pm_last_ms) : 16.0;
    bar->pm_last_ms = now;
    double dur = bar->pm_target ? 220.0 : 150.0;
    bar->pm_anim += (bar->pm_target ? 1.0 : -1.0) * dt / dur;
    bool done = false;
    if (bar->pm_anim >= 1.0) { bar->pm_anim = 1.0; done = true; }
    if (bar->pm_anim <= 0.0) { bar->pm_anim = 0.0; done = true; }
    pm_anim_apply(bar);
    if (done) {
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

static void pm_anim_to(aurade_topbar_t *bar, bool open) {
    bar->pm_target = open;
    if (!bar->server || !bar->server->wl_display) { bar->pm_anim = open ? 1.0 : 0.0; pm_anim_apply(bar); return; }
    if (!bar->pm_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(bar->server->wl_display);
        bar->pm_timer = wl_event_loop_add_timer(loop, pm_anim_tick, bar);
    }
    bar->pm_last_ms = 0;
    wl_event_source_timer_update(bar->pm_timer, 1);
}

static int bat_menu_hit_test(aurade_topbar_t *bar, double x, double y) {
    double mx = x - bar->bat_menu_x;
    double my = y - BAT_MENU_SCENE_Y;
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
    if (!bar || !bar->bat_menu_buffer || !bar->bat_menu_buffer->cr) return;
    cairo_t *cr = bar->bat_menu_buffer->cr;
    cairo_buffer_clear(bar->bat_menu_buffer);

    if (!bar->bat_menu_open && bar->bat_anim <= 0.005) {
        cairo_buffer_apply_to_scene(bar->bat_menu_buffer, bar->bat_menu_scene);
        return;
    }

    double px = BAT_MENU_PANEL_X, py = BAT_MENU_PANEL_Y;
    double pw = BAT_MENU_PANEL_W, ph = BAT_MENU_PANEL_H;

    draw_drop_shadow(cr, px, py, pw, ph, 14.0, 10.0, 0.55);

    // Translucent liquid-glass body
    draw_rounded_rect(cr, px, py, pw, ph, 14.0);
    cairo_pattern_t *bg = cairo_pattern_create_linear(px, py, px, py + ph);
    cairo_pattern_add_color_stop_rgba(bg, 0.0, 0.22, 0.20, 0.32, 0.42);
    cairo_pattern_add_color_stop_rgba(bg, 1.0, 0.10, 0.09, 0.18, 0.58);
    cairo_set_source(cr, bg);
    cairo_fill(cr);
    cairo_pattern_destroy(bg);

    // Top caustic sheen scaled by glass_light
    cairo_save(cr);
    draw_rounded_rect(cr, px, py, pw, ph, 14.0);
    cairo_clip(cr);
    double sheen_h = ph * 0.32;
    double gl = cairo_buffer_get_glass_light();
    cairo_pattern_t *sheen = cairo_pattern_create_linear(px, py, px, py + sheen_h);
    cairo_pattern_add_color_stop_rgba(sheen, 0.0, 1.0, 1.0, 1.0, 0.10 * gl);
    cairo_pattern_add_color_stop_rgba(sheen, 0.6, 1.0, 1.0, 1.0, 0.03 * gl);
    cairo_pattern_add_color_stop_rgba(sheen, 1.0, 1.0, 1.0, 1.0, 0.0);
    cairo_rectangle(cr, px, py, pw, sheen_h);
    cairo_set_source(cr, sheen);
    cairo_fill(cr);
    cairo_pattern_destroy(sheen);
    cairo_restore(cr);

    draw_refractive_glass_rim(cr, px, py, pw, ph, 14.0, 0.72);

    bat_details_t bd;
    read_battery_details(&bd);

    // Header: "Battery" + Percentage
    draw_text(cr, "Battery", FONT_UI, 14.0, true,
              1.0, 1.0, 1.0, 0.96, px + 16.0, py + 24.0, false, true);

    char pct[16];
    snprintf(pct, sizeof(pct), "%d%%", bd.found ? bd.capacity : 0);
    double pr = 1.0, pg = 1.0, pb = 1.0;
    if (bd.charging) { pr = 0.38; pg = 0.90; pb = 0.52; }
    else if (bd.found && bd.capacity <= 20) { pr = 1.0; pg = 0.38; pb = 0.34; }
    draw_text(cr, pct, FONT_UI, 15.5, true,
              pr, pg, pb, 0.98, px + pw - 16.0 - text_width(cr, pct, FONT_UI, 15.5, true),
              py + 24.0, false, true);

    // Charging tracking & telemetry line
    char info[96] = "Battery status unavailable";
    if (bd.found) {
        char tbuf[32] = {0};
        if (bd.time_min > 0) {
            int hrs = bd.time_min / 60;
            int mins = bd.time_min % 60;
            if (hrs > 0) snprintf(tbuf, sizeof(tbuf), " • %dh %dm %s", hrs, mins, bd.charging ? "to full" : "left");
            else snprintf(tbuf, sizeof(tbuf), " • %dm %s", mins, bd.charging ? "to full" : "left");
        }
        char wbuf[24] = {0};
        if (bd.power_w > 0.2) snprintf(wbuf, sizeof(wbuf), " • %.1f W", bd.power_w);

        if (bd.charging) {
            snprintf(info, sizeof(info), "Charging%s%s", wbuf, tbuf);
        } else if (strcmp(bd.status, "Full") == 0) {
            snprintf(info, sizeof(info), "Fully Charged • AC Power");
        } else if (strcmp(bd.status, "Not charging") == 0) {
            if (bd.charge_limit > 0) snprintf(info, sizeof(info), "AC Power • Limit %d%%", bd.charge_limit);
            else snprintf(info, sizeof(info), "Plugged In • Not Charging");
        } else {
            snprintf(info, sizeof(info), "On Battery%s%s", wbuf, tbuf);
        }
    }
    draw_text_clamped(cr, info, FONT_UI, 11.2, false,
                      1.0, 1.0, 1.0, 0.68, px + 16.0, py + 44.0, pw - 32.0);

    // Visual charge progress bar
    double bar_x = px + 16.0, bar_y = py + 58.0, bar_w = pw - 32.0, bar_h = 6.0;
    draw_rounded_rect(cr, bar_x, bar_y, bar_w, bar_h, 3.0);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
    cairo_fill(cr);
    double frac = bd.found ? (bd.capacity / 100.0) : 0.0;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    if (frac > 0.01) {
        draw_rounded_rect(cr, bar_x, bar_y, bar_w * frac, bar_h, 3.0);
        if (bd.charging) cairo_set_source_rgba(cr, 0.30, 0.86, 0.48, 0.95);
        else if (bd.capacity <= 20) cairo_set_source_rgba(cr, 1.0, 0.36, 0.32, 0.95);
        else cairo_set_source_rgba(cr, 0.34, 0.62, 1.0, 0.95);
        cairo_fill(cr);
    }

    // Divider 1
    cairo_pattern_t *sp1 = cairo_pattern_create_linear(px + 12.0, 0, px + pw - 12.0, 0);
    cairo_pattern_add_color_stop_rgba(sp1, 0.0, 1.0, 1.0, 1.0, 0.0);
    cairo_pattern_add_color_stop_rgba(sp1, 0.15, 1.0, 1.0, 1.0, 0.15);
    cairo_pattern_add_color_stop_rgba(sp1, 0.85, 1.0, 1.0, 1.0, 0.15);
    cairo_pattern_add_color_stop_rgba(sp1, 1.0, 1.0, 1.0, 1.0, 0.0);
    cairo_set_source(cr, sp1);
    cairo_rectangle(cr, px + 12.0, py + 76.0, pw - 24.0, 1.0);
    cairo_fill(cr);
    cairo_pattern_destroy(sp1);

    // Section header: Power Mode
    draw_text(cr, "POWER MODE", FONT_UI, 10.0, true,
              1.0, 1.0, 1.0, 0.48, px + 16.0, py + 92.0, false, true);

    static const char *mode_titles[3] = { "Power Saver", "Balanced", "Performance" };
    static const char *mode_subs[3]   = { "Extends battery life", "Standard efficiency", "Maximum speed" };

    for (int i = 0; i < 3; i++) {
        double ry = py + 104.0 + i * 38.0;
        bool active = (bar->bat_profile == i);
        bool hov = (bar->bat_menu_hover == i);

        if (active || hov) {
            draw_rounded_rect(cr, px + 10.0, ry, pw - 20.0, 34.0, 9.0);
            if (active) {
                cairo_set_source_rgba(cr, 0.28, 0.56, 1.0, hov ? 0.34 : 0.26);
            } else {
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.12);
            }
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, active ? 0.22 : 0.12);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
        }

        // Radio dot on left
        double rcx = px + 26.0, rcy = ry + 17.0;
        cairo_arc(cr, rcx, rcy, 6.0, 0, 2 * M_PI);
        if (active) {
            cairo_set_source_rgba(cr, 0.34, 0.64, 1.0, 0.98);
            cairo_fill(cr);
            cairo_arc(cr, rcx, rcy, 2.4, 0, 2 * M_PI);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.98);
            cairo_fill(cr);
        } else {
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.35);
            cairo_set_line_width(cr, 1.3);
            cairo_stroke(cr);
        }

        draw_text(cr, mode_titles[i], FONT_UI, 12.2, active,
                  1.0, 1.0, 1.0, active ? 1.0 : 0.90, px + 40.0, ry + 12.0, false, true);
        draw_text(cr, mode_subs[i], FONT_UI, 10.0, false,
                  1.0, 1.0, 1.0, 0.52, px + 40.0, ry + 25.0, false, true);
    }

    // Divider 2
    cairo_pattern_t *sp2 = cairo_pattern_create_linear(px + 12.0, 0, px + pw - 12.0, 0);
    cairo_pattern_add_color_stop_rgba(sp2, 0.0, 1.0, 1.0, 1.0, 0.0);
    cairo_pattern_add_color_stop_rgba(sp2, 0.15, 1.0, 1.0, 1.0, 0.15);
    cairo_pattern_add_color_stop_rgba(sp2, 0.85, 1.0, 1.0, 1.0, 0.15);
    cairo_pattern_add_color_stop_rgba(sp2, 1.0, 1.0, 1.0, 1.0, 0.0);
    cairo_set_source(cr, sp2);
    cairo_rectangle(cr, px + 12.0, py + 224.0, pw - 24.0, 1.0);
    cairo_fill(cr);
    cairo_pattern_destroy(sp2);

    // Footer: Battery & Power Settings...
    double fy = py + 232.0;
    if (bar->bat_menu_hover == 3) {
        draw_rounded_rect(cr, px + 10.0, fy, pw - 20.0, 32.0, 8.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
    }
    draw_text(cr, "Battery & Power Settings...", FONT_UI, 12.5, false,
              1.0, 1.0, 1.0, bar->bat_menu_hover == 3 ? 1.0 : 0.88,
              px + 18.0, fy + 16.0, false, true);

    cairo_buffer_apply_to_scene(bar->bat_menu_buffer, bar->bat_menu_scene);
}

static void bat_anim_apply(aurade_topbar_t *bar) {
    double t = bar->bat_anim;
    double e = 1.0 - pow(1.0 - t, 3.0);
    double dy = -10.0 * (1.0 - e);
    if (bar->bat_menu_scene) {
        wlr_scene_buffer_set_opacity(bar->bat_menu_scene, (float)e);
        wlr_scene_node_set_position(&bar->bat_menu_scene->node,
                                    bar->bat_menu_x, (int)(BAT_MENU_SCENE_Y + dy));
    }
    if (bar->bat_menu_blur_node) {
        wlr_scene_node_set_position(&bar->bat_menu_blur_node->node,
                                    (int)(bar->bat_menu_x + BAT_MENU_PANEL_X),
                                    (int)(BAT_MENU_SCENE_Y + BAT_MENU_PANEL_Y + dy));
        glass_element_t gp = bar->server ? bar->server->config.glass_power_menu : (glass_element_t){ 0.85, 1.0, true };
        wlr_scene_blur_set_strength(bar->bat_menu_blur_node, (float)(gp.blur * e));
    }
}

static int bat_anim_tick(void *data) {
    aurade_topbar_t *bar = data;
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now = (uint64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
    double dt = bar->bat_last_ms ? (double)(now - bar->bat_last_ms) : 16.0;
    bar->bat_last_ms = now;
    double dur = bar->bat_target ? 220.0 : 150.0;
    bar->bat_anim += (bar->bat_target ? 1.0 : -1.0) * dt / dur;
    bool done = false;
    if (bar->bat_anim >= 1.0) { bar->bat_anim = 1.0; done = true; }
    if (bar->bat_anim <= 0.0) { bar->bat_anim = 0.0; done = true; }
    bat_anim_apply(bar);
    if (done) {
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

static void topbar_open_power_menu(aurade_topbar_t *bar) {
    if (bar->bat_menu_open) topbar_close_bat_menu(bar);
    bar->power_menu_state = POWER_MENU_OPEN;
    bar->power_menu_confirm = POWER_ACTION_NONE;
    bar->power_menu_hover_row = -1;
    bar->power_menu_confirm_hover = 0;
    bar->hover_sysmenu = true;

    wlr_scene_node_set_enabled(&bar->power_menu_scene->node, true);
    wlr_scene_node_raise_to_top(&bar->power_menu_scene->node);
    if (bar->power_menu_blur_node) {
        wlr_scene_node_set_position(&bar->power_menu_blur_node->node,
                                    (int)(POWER_MENU_SCENE_X + POWER_MENU_PANEL_X),
                                    (int)(POWER_MENU_SCENE_Y + POWER_MENU_PANEL_Y));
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
    return bar && (bar->power_menu_state != POWER_MENU_CLOSED || bar->bat_menu_open);
}

void topbar_close_power_menu(aurade_topbar_t *bar) {
    if (!bar) return;
    if (bar->bat_menu_open) topbar_close_bat_menu(bar);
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
        int button = power_menu_confirm_button_at(x, y);
        if (button == 1) {
            // Back to the menu instead of closing everything.
            bar->power_menu_state = POWER_MENU_OPEN;
            bar->power_menu_confirm = POWER_ACTION_NONE;
            bar->power_menu_confirm_hover = 0;
            bar->power_menu_hover_row = -1;
            power_menu_render(bar);
        } else if (button == 2) {
            power_action_t action = bar->power_menu_confirm;
            topbar_close_power_menu(bar);
            power_menu_perform(bar, action);
        } else {
            topbar_close_power_menu(bar);
        }
        return true;
    }

    int row = power_menu_row_at(x, y);
    if (row < 0) {
        topbar_close_power_menu(bar);
        return true;
    }

    power_action_t action = power_row_action[row];
    if (action == POWER_ACTION_RESTART || action == POWER_ACTION_SHUTDOWN ||
        action == POWER_ACTION_LOGOUT) {
        bar->power_menu_state = POWER_MENU_CONFIRM;
        bar->power_menu_confirm = action;
        bar->power_menu_confirm_hover = 0;
        power_menu_render(bar);
    } else {
        topbar_close_power_menu(bar);
        power_menu_perform(bar, action);
    }
    return true;
}

bool topbar_handle_motion(aurade_topbar_t *bar, double x, double y) {
    if (!bar || (bar->scene_buffer && !bar->scene_buffer->node.enabled)) return false;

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
            int row = power_menu_row_at(x, y);
            if (row != bar->power_menu_hover_row) {
                bar->power_menu_hover_row = row;
                changed = true;
            }
        } else {
            int button = power_menu_confirm_button_at(x, y);
            if (button != bar->power_menu_confirm_hover) {
                bar->power_menu_confirm_hover = button;
                changed = true;
            }
        }
        if (changed) power_menu_render(bar);
    }

    if (y > bar->height + 2.0) {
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
               y >= bar->cc_y && y <= bar->cc_y + bar->cc_h);
    bool sysmenu = (x >= bar->sysmenu_x && x <= bar->sysmenu_x + bar->sysmenu_w &&
                    y >= bar->sysmenu_y && y <= bar->sysmenu_y + bar->sysmenu_h);
    bool rec = (bar->rec_w > 0 &&
                x >= bar->rec_x && x <= bar->rec_x + bar->rec_w &&
                y >= bar->rec_y && y <= bar->rec_y + bar->rec_h);
    bool temp = (bar->cpu_temp_w > 0 &&
                 x >= bar->cpu_temp_x && x <= bar->cpu_temp_x + bar->cpu_temp_w &&
                 y >= bar->cpu_temp_y && y <= bar->cpu_temp_y + bar->cpu_temp_h);
    bool clk = (bar->clock_w > 0 && x >= bar->clock_x && x <= bar->clock_x + bar->clock_w);
    bool bat = (bar->bat_w > 0 &&
                x >= bar->bat_x && x <= bar->bat_x + bar->bat_w &&
                y >= bar->bat_y && y <= bar->bat_y + bar->bat_h);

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
    if (!bar || y > bar->height) return false;
    if (bar->scene_buffer && !bar->scene_buffer->node.enabled) return false;

    // Music pill in topbar center
    if (bar->server->music_pill &&
        music_pill_get_pos(bar->server->music_pill) == MUSIC_PILL_POS_TOPBAR_CENTER) {
        if (music_pill_handle_topbar_click(bar->server->music_pill, x, y)) {
            topbar_render(bar);
            return true;
        }
    }

    // Processor temperature widget click -> Open System Monitor
    if (bar->cpu_temp_w > 0 &&
        x >= bar->cpu_temp_x && x <= bar->cpu_temp_x + bar->cpu_temp_w &&
        y >= bar->cpu_temp_y && y <= bar->cpu_temp_y + bar->cpu_temp_h) {
        app_launch_command("gnome-system-monitor 2>/dev/null || x-terminal-emulator -e htop 2>/dev/null &");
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
    if (x >= bar->sysmenu_x && x <= bar->sysmenu_x + bar->sysmenu_w &&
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

    return true; // The menu bar itself never forwards clicks to windows.
}

void topbar_destroy(aurade_topbar_t *bar) {
    if (!bar) return;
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
    if (bar->bat_menu_buffer) wlr_buffer_drop(&bar->bat_menu_buffer->base);
    if (bar->power_menu_buffer) wlr_buffer_drop(&bar->power_menu_buffer->base);
    if (bar->buffer) wlr_buffer_drop(&bar->buffer->base);
    free(bar);
}
