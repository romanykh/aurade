#include "config.h"

#include <ctype.h>
#include <dirent.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <stddef.h>

typedef enum { K_BOOL, K_INT, K_DOUBLE, K_STR, K_ACTION } key_type_t;

typedef struct {
    const char *key;
    key_type_t type;
    size_t off;
    size_t size;          // string buffer size
    double min, max;      // numeric range (min == max -> unchecked)
    const char *choices;  // for strings: "a|b|c" (NULL = free text)
} key_def_t;

#define F(f) offsetof(aurade_config_t, f)
#define KB(k, f)            { k, K_BOOL,   F(f), 0, 0, 0, NULL }
#define KI(k, f, lo, hi)    { k, K_INT,    F(f), 0, lo, hi, NULL }
#define KD(k, f, lo, hi)    { k, K_DOUBLE, F(f), 0, lo, hi, NULL }
#define KS(k, f, ch)        { k, K_STR,    F(f), sizeof(((aurade_config_t *)0)->f), 0, 0, ch }
#define KA(k, f)            { k, K_ACTION, F(f), 0, 0, 0, NULL }
#define KG(el)                                                              \
    KD("glass." #el ".opacity", glass_##el.opacity, 0.0, 1.0),              \
    KD("glass." #el ".blur", glass_##el.blur, 0.0, 2.0),                    \
    KB("glass." #el ".liquid_glass", glass_##el.liquid_glass)

static const key_def_t KEYS[] = {
    /* Gestures */
    KA("gesture.swipe_up_3", swipe_up_3), KA("gesture.swipe_down_3", swipe_down_3),
    KA("gesture.swipe_left_3", swipe_left_3), KA("gesture.swipe_right_3", swipe_right_3),
    KA("gesture.pinch_in_3", pinch_in_3), KA("gesture.pinch_out_3", pinch_out_3),
    KA("gesture.swipe_up_4", swipe_up_4), KA("gesture.swipe_down_4", swipe_down_4),
    KA("gesture.swipe_left_4", swipe_left_4), KA("gesture.swipe_right_4", swipe_right_4),
    KA("gesture.pinch_in_4", pinch_in_4), KA("gesture.pinch_out_4", pinch_out_4),
    KA("gesture.edge_swipe_right", edge_swipe_right),
    KB("gesture.notif_center_left", notif_center_left),
    KD("gesture.sensitivity", sensitivity, 0.3, 2.5),
    KD("gesture.snap_threshold", snap_threshold, 0.1, 0.7),
    KD("gesture.flick_velocity_threshold", flick_velocity_threshold, 150, 1500),
    KD("gesture.rubber_band_limit", rubber_band_limit, 30, 300),
    KD("gesture.deadzone_px", deadzone_px, 0, 64),
    KD("gesture.spring.stiffness", spring.stiffness, 80, 600),
    KD("gesture.spring.damping", spring.damping, 0.4, 1.3),
    KD("gesture.spring.mass", spring.mass, 0.5, 3.0),

    /* Input */
    KB("input.natural_scroll", natural_scroll),
    KB("input.mouse_natural_scroll", mouse_natural_scroll),
    KB("input.mouse_left_handed", mouse_left_handed),
    KD("input.mouse_speed", mouse_speed, -1.0, 1.0),
    KB("input.disable_while_typing", disable_while_typing),
    KB("input.smooth_wheel_scroll", smooth_wheel_scroll),
    KS("keyboard.layout", kb_layout, NULL), KS("keyboard.variant", kb_variant, NULL),
    KS("keyboard.model", kb_model, NULL), KS("keyboard.options", kb_options, NULL),
    KS("keyboard.clipboard_shortcut", clipboard_shortcut, NULL),
    KS("keyboard.sc_switch_layout", sc_switch_layout, NULL),
    KS("keyboard.sc_lock_screen", sc_lock_screen, NULL),
    KS("keyboard.sc_close_window", sc_close_window, NULL),
    KS("keyboard.sc_minimize_window", sc_minimize_window, NULL),
    KS("keyboard.sc_maximize_window", sc_maximize_window, NULL),
    KS("keyboard.sc_toggle_floating", sc_toggle_floating, NULL),
    KS("keyboard.sc_tile_left", sc_tile_left, NULL),
    KS("keyboard.sc_tile_right", sc_tile_right, NULL),
    KS("keyboard.sc_mission_control", sc_mission_control, NULL),
    KS("keyboard.sc_launchpad", sc_launchpad, NULL),
    KS("keyboard.sc_control_center", sc_control_center, NULL),
    KS("keyboard.sc_screenshot", sc_screenshot, NULL),
    KS("keyboard.sc_screenshot_region", sc_screenshot_region, NULL),
    KS("keyboard.sc_screen_record", sc_screen_record, NULL),
    KS("keyboard.sc_volume_up", sc_volume_up, NULL),
    KS("keyboard.sc_volume_down", sc_volume_down, NULL),
    KS("keyboard.sc_volume_mute", sc_volume_mute, NULL),
    KS("keyboard.sc_brightness_up", sc_brightness_up, NULL),
    KS("keyboard.sc_brightness_down", sc_brightness_down, NULL),

    /* Dock */
    KB("dock.enabled", dock_enabled), KB("dock.autohide", dock_autohide),
    KB("dock.intellihide", dock_intellihide), KI("dock.icon_size", dock_icon_size, 16, 128),
    KB("dock.magnification", dock_magnification),
    KB("dock.hover_highlight", dock_hover_highlight),
    KD("dock.max_scale", dock_max_scale, 1.0, 2.2), KD("dock.mag_radius", dock_mag_radius, 40, 300),
    KS("dock.theme", dock_theme, "modern|table_3d|plank"),
    KS("dock.position", dock_position, "bottom|left|right"),
    KD("dock.opacity", dock_opacity, 0.0, 1.0),

    /* Appearance */
    KB("appearance.dark_mode", dark_mode),
    KS("appearance.wallpaper_path", wallpaper_path, NULL),
    KS("appearance.accent_color", accent_color, NULL),
    KB("appearance.tinted_icons", tinted_icons),
    KB("appearance.custom_css", custom_css_enabled),
    KS("appearance.cursor_theme", cursor_theme, NULL),
    KI("appearance.cursor_size", cursor_size, 16, 96),
    KD("appearance.window_opacity", window_opacity, 0.1, 1.0),
    KB("music_pill.enabled", music_pill_enabled),
    KS("music_pill.position", music_pill_position, "topbar_center|dock_left|dock_right|disabled"),
    KS("launchpad.style", launchpad_style, "window|fullscreen"),
    KB("topbar.cpu_temp", topbar_cpu_temp), KB("topbar.battery_percent", topbar_battery_percent),
    KB("desktop_icons.enabled", desktop_icons_enabled), KI("desktop_icons.size", desktop_icon_size, 24, 256),
    KB("widgets.enabled", widgets_enabled),

    /* Workspaces */
    KI("workspaces.count", num_workspaces, 1, 16), KB("workspaces.auto_focus", workspace_auto_focus),
    KB("tiling.enabled", tiling_enabled), KI("tiling.gap", tiling_gap, 0, 64),

    /* Blur & Glass */
    KB("blur.dock", blur_dock), KB("blur.control_center", blur_control_center),
    KB("blur.power_menu", blur_power_menu), KB("blur.notifications", blur_notifications),
    KB("blur.lockscreen", blur_lockscreen), KB("blur.topbar", blur_topbar),
    KB("blur.launchpad", blur_launchpad), KB("blur.workspace_overview", blur_workspace_overview),
    KB("blur.windows", blur_windows),
    KD("blur.strength", blur_strength, 0.0, 2.0), KI("blur.radius", blur_radius, 0, 64),
    KI("blur.passes", blur_passes, 0, 8), KD("blur.saturation", blur_saturation, 0.0, 4.0),
    KD("blur.brightness", blur_brightness, 0.0, 3.0), KD("blur.contrast", blur_contrast, 0.0, 3.0),
    KD("blur.noise", blur_noise, 0.0, 1.0),
    KB("blur.liquid_glass", liquid_glass), KD("blur.glass_light", glass_light, 0.0, 4.0),
    KD("blur.glass_bezel", glass_bezel, 4.0, 64.0), KD("blur.glass_refraction", glass_refraction, 0.0, 48.0),
    KG(windows), KG(dock), KG(topbar), KG(control_center), KG(power_menu), KG(notifications),
    KG(notification_center), KG(osd), KG(music_pill), KG(lockscreen), KG(launchpad),
    KG(workspace_overview), KG(widgets),

    /* Power */
    KI("power.idle_dim_min", power_idle_dim_min, 0, 600),
    KI("power.idle_lock_min", power_idle_lock_min, 0, 600),
    KI("power.idle_suspend_min", power_idle_suspend_min, 0, 1440),
    KI("power.low_battery_pct", power_low_battery_pct, 1, 100),
    KS("power.lid_action", power_lid_action, "suspend|lock|nothing"),
    KS("power.button_action", power_button_action, "poweroff|sleep|lock|power_menu|nothing|custom"),
    KS("power.button_command", power_button_command, NULL),
    KB("power.low_resources_mode", low_resources_mode),
    KB("power.low_resources_auto_battery", low_resources_auto_battery),

    /* Display */
    KB("display.night_light", night_light),
    KI("display.night_light_temp", night_light_temp, 1700, 6500),
    KD("display.ui_scale", ui_scale, 0.5, 3.0),
};

static const size_t N_KEYS = sizeof(KEYS) / sizeof(KEYS[0]);

static const key_def_t *find_key(const char *key) {
    if (!key) return NULL;
    for (size_t i = 0; i < N_KEYS; i++) {
        if (strcmp(KEYS[i].key, key) == 0) return &KEYS[i];
    }
    return NULL;
}

static void set_err(char *err, size_t n, const char *fmt, const char *a) {
    if (err && n) snprintf(err, n, fmt, a ? a : "");
}

static bool parse_bool(const char *v, bool *out) {
    if (!v) return false;
    if (!strcasecmp(v, "true") || !strcasecmp(v, "on") || !strcasecmp(v, "yes") || !strcmp(v, "1")) { *out = true; return true; }
    if (!strcasecmp(v, "false") || !strcasecmp(v, "off") || !strcasecmp(v, "no") || !strcmp(v, "0")) { *out = false; return true; }
    return false;
}

static bool choice_ok(const char *choices, const char *v) {
    if (!choices) return true;
    size_t vl = strlen(v);
    const char *p = choices;
    while (*p) {
        const char *e = strchr(p, '|');
        size_t l = e ? (size_t)(e - p) : strlen(p);
        if (l == vl && strncmp(p, v, l) == 0) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

bool config_set_by_key(aurade_config_t *cfg, const char *key, const char *value,
                       char *err, size_t err_size) {
    const key_def_t *k = find_key(key);
    if (!k) { set_err(err, err_size, "unknown key '%s'", key); return false; }
    if (!value) { set_err(err, err_size, "missing value for '%s'", key); return false; }
    char *base = (char *)cfg;
    char *end = NULL;

    switch (k->type) {
    case K_BOOL: {
        bool b;
        if (!parse_bool(value, &b)) { set_err(err, err_size, "'%s' is not a boolean (true/false/on/off)", value); return false; }
        *(bool *)(base + k->off) = b;
        return true;
    }
    case K_INT:
    case K_DOUBLE: {
        double d = strtod(value, &end);
        if (end == value || *end != '\0') { set_err(err, err_size, "'%s' is not a number", value); return false; }
        if (k->min != k->max && (d < k->min || d > k->max)) {
            if (err && err_size) snprintf(err, err_size, "value out of range [%g, %g]", k->min, k->max);
            return false;
        }
        if (k->type == K_INT) *(int *)(base + k->off) = (int)(d < 0 ? d - 0.5 : d + 0.5);
        else *(double *)(base + k->off) = d;
        return true;
    }
    case K_STR:
        if (!choice_ok(k->choices, value)) {
            if (err && err_size) snprintf(err, err_size, "invalid value; allowed: %s", k->choices);
            return false;
        }
        if (strlen(value) >= k->size) { set_err(err, err_size, "value too long for '%s'", key); return false; }
        snprintf(base + k->off, k->size, "%s", value);
        return true;
    case K_ACTION:
        *(gesture_action_t *)(base + k->off) = action_from_string(value);
        return true;
    }
    return false;
}

static void format_value(const aurade_config_t *cfg, const key_def_t *k, char *out, size_t n) {
    const char *base = (const char *)cfg;
    switch (k->type) {
    case K_BOOL: snprintf(out, n, "%s", *(const bool *)(base + k->off) ? "true" : "false"); break;
    case K_INT: snprintf(out, n, "%d", *(const int *)(base + k->off)); break;
    case K_DOUBLE: snprintf(out, n, "%g", *(const double *)(base + k->off)); break;
    case K_STR: snprintf(out, n, "%s", base + k->off); break;
    case K_ACTION: {
        char buf[300];
        const char *s = action_to_string((const gesture_action_t *)(base + k->off), buf, sizeof(buf));
        snprintf(out, n, "%s", s ? s : "none");
        break;
    }
    }
}

bool config_get_by_key(const aurade_config_t *cfg, const char *key, char *out, size_t out_size) {
    const key_def_t *k = find_key(key);
    if (!k) return false;
    format_value(cfg, k, out, out_size);
    return true;
}

void config_list_keys(const aurade_config_t *cfg,
                      void (*cb)(const char *key, const char *value, const char *type, void *ud), void *ud) {
    static const char *const TYPES[] = { "bool", "int", "double", "string", "action" };
    char buf[320];
    for (size_t i = 0; i < N_KEYS; i++) {
        format_value(cfg, &KEYS[i], buf, sizeof(buf));
        cb(KEYS[i].key, buf, TYPES[KEYS[i].type], ud);
    }
}

bool config_on_battery(void) {
    DIR *d = opendir("/sys/class/power_supply");
    if (!d) return false;
    bool discharging = false;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (strncmp(e->d_name, "BAT", 3) != 0) continue;
        char path[300], st[64] = {0};
        snprintf(path, sizeof(path), "/sys/class/power_supply/%s/status", e->d_name);
        FILE *f = fopen(path, "r");
        if (!f) continue;
        if (fgets(st, sizeof(st), f) && strncmp(st, "Discharging", 11) == 0) discharging = true;
        fclose(f);
    }
    closedir(d);
    return discharging;
}

bool config_low_resources_active(const aurade_config_t *cfg) {
    if (!cfg) return false;
    return cfg->low_resources_mode || (cfg->low_resources_auto_battery && config_on_battery());
}

void config_apply_low_resources(aurade_config_t *cfg) {
    if (!config_low_resources_active(cfg)) return;
    glass_element_t *els[] = {
        &cfg->glass_windows, &cfg->glass_dock, &cfg->glass_topbar, &cfg->glass_control_center,
        &cfg->glass_power_menu, &cfg->glass_notifications, &cfg->glass_notification_center,
        &cfg->glass_osd, &cfg->glass_music_pill, &cfg->glass_lockscreen, &cfg->glass_launchpad,
        &cfg->glass_workspace_overview, &cfg->glass_widgets,
    };
    for (size_t i = 0; i < sizeof(els) / sizeof(els[0]); i++) {
        els[i]->opacity = 1.0;
        els[i]->blur = 0.0;
        els[i]->liquid_glass = false;
    }
    cfg->liquid_glass = false;
    cfg->blur_dock = cfg->blur_control_center = cfg->blur_power_menu = cfg->blur_notifications = false;
    cfg->blur_lockscreen = cfg->blur_topbar = cfg->blur_launchpad = false;
    cfg->blur_workspace_overview = cfg->blur_windows = false;
    cfg->dock_opacity = 1.0;
    cfg->window_opacity = 1.0;
    for (int i = 0; i < cfg->window_rules_count && i < 64; i++) cfg->window_rules[i].opacity = 1.0;
}
