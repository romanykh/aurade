#include "config.h"
#include <json.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <pwd.h>

bool shortcut_matches_event(const char *combo,
                            bool super, bool ctrl, bool alt, bool shift,
                            xkb_keysym_t sym, xkb_keysym_t latin_sym) {
    if (!combo || !*combo || strcasecmp(combo, "none") == 0) return false;

    char buf[128];
    strncpy(buf, combo, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';

    bool req_super = false;
    bool req_ctrl = false;
    bool req_alt = false;
    bool req_shift = false;
    char key_name[64] = "";

    char *saveptr = NULL;
    char *token = strtok_r(buf, "+- ", &saveptr);
    while (token) {
        while (*token == ' ' || *token == '\t') token++;
        char *end = token + strlen(token) - 1;
        while (end > token && (*end == ' ' || *end == '\t')) {
            *end = '\0';
            end--;
        }

        if (strcasecmp(token, "super") == 0 ||
            strcasecmp(token, "logo") == 0 ||
            strcasecmp(token, "win") == 0 ||
            strcasecmp(token, "mod4") == 0) {
            req_super = true;
        } else if (strcasecmp(token, "ctrl") == 0 ||
                   strcasecmp(token, "control") == 0) {
            req_ctrl = true;
        } else if (strcasecmp(token, "alt") == 0 ||
                   strcasecmp(token, "mod1") == 0) {
            req_alt = true;
        } else if (strcasecmp(token, "shift") == 0) {
            req_shift = true;
        } else if (*token) {
            strncpy(key_name, token, sizeof(key_name) - 1);
            key_name[sizeof(key_name) - 1] = '\0';
        }
        token = strtok_r(NULL, "+- ", &saveptr);
    }

    if (!key_name[0]) {
        if (req_super && !req_ctrl && !req_alt && !req_shift &&
            super && !ctrl && !alt && !shift &&
            (sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R)) {
            return true;
        }
        return false;
    }

    if (req_super != super || req_ctrl != ctrl || req_alt != alt || req_shift != shift) {
        return false;
    }

    xkb_keysym_t target_sym = xkb_keysym_from_name(key_name, XKB_KEYSYM_CASE_INSENSITIVE);
    if (target_sym == XKB_KEY_NoSymbol) {
        if (strcasecmp(key_name, "return") == 0 || strcasecmp(key_name, "enter") == 0) {
            target_sym = XKB_KEY_Return;
        } else if (strcasecmp(key_name, "space") == 0) {
            target_sym = XKB_KEY_space;
        } else if (strcasecmp(key_name, "tab") == 0) {
            target_sym = XKB_KEY_Tab;
        } else if (strcasecmp(key_name, "esc") == 0 || strcasecmp(key_name, "escape") == 0) {
            target_sym = XKB_KEY_Escape;
        } else if (strcasecmp(key_name, "backspace") == 0) {
            target_sym = XKB_KEY_BackSpace;
        } else if (strcasecmp(key_name, "del") == 0 || strcasecmp(key_name, "delete") == 0) {
            target_sym = XKB_KEY_Delete;
        } else if (strlen(key_name) == 1) {
            target_sym = (xkb_keysym_t)(unsigned char)key_name[0];
        }
    }

    if (target_sym == XKB_KEY_NoSymbol) return false;

    if (target_sym == sym || target_sym == latin_sym) return true;

    xkb_keysym_t target_low = xkb_keysym_to_lower(target_sym);
    xkb_keysym_t sym_low = xkb_keysym_to_lower(sym);
    if (target_low == sym_low) return true;

    if (latin_sym != XKB_KEY_NoSymbol) {
        xkb_keysym_t latin_low = xkb_keysym_to_lower(latin_sym);
        if (target_low == latin_low) return true;
    }

    if ((target_low == XKB_KEY_Return || target_sym == XKB_KEY_KP_Enter) &&
        (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter)) {
        return true;
    }
    if ((target_sym == XKB_KEY_Print || target_sym == XKB_KEY_Sys_Req) &&
        (sym == XKB_KEY_Print || sym == XKB_KEY_Sys_Req)) {
        return true;
    }
    if ((target_sym == XKB_KEY_equal || target_sym == XKB_KEY_plus) &&
        (sym == XKB_KEY_equal || sym == XKB_KEY_plus ||
         latin_sym == XKB_KEY_equal || latin_sym == XKB_KEY_plus)) {
        return true;
    }

    return false;
}

gesture_action_t action_from_string(const char *str) {
    gesture_action_t a = { .type = ACTION_NONE, .custom_cmd = "" };
    if (!str || !*str || strcmp(str, "none") == 0) return a;
    if (strcmp(str, "mission_control") == 0 || strcmp(str, "app_expose") == 0) a.type = ACTION_MISSION_CONTROL;
    else if (strcmp(str, "workspace_next") == 0 || strcmp(str, "next_space") == 0) a.type = ACTION_WORKSPACE_NEXT;
    else if (strcmp(str, "workspace_prev") == 0 || strcmp(str, "prev_space") == 0) a.type = ACTION_WORKSPACE_PREV;
    else if (strcmp(str, "launchpad") == 0) a.type = ACTION_LAUNCHPAD;
    else if (strcmp(str, "show_desktop") == 0) a.type = ACTION_SHOW_DESKTOP;
    else if (strcmp(str, "control_center") == 0) a.type = ACTION_CONTROL_CENTER;
    else if (strncmp(str, "custom:", 7) == 0) {
        a.type = ACTION_CUSTOM;
        strncpy(a.custom_cmd, str + 7, sizeof(a.custom_cmd) - 1);
    }
    return a;
}

const char *action_to_string(const gesture_action_t *action, char *buf, size_t buf_size) {
    if (!action) {
        snprintf(buf, buf_size, "none");
        return buf;
    }
    switch (action->type) {
        case ACTION_MISSION_CONTROL: snprintf(buf, buf_size, "mission_control"); break;
        case ACTION_APP_EXPOSE: snprintf(buf, buf_size, "app_expose"); break;
        case ACTION_WORKSPACE_NEXT: snprintf(buf, buf_size, "workspace_next"); break;
        case ACTION_WORKSPACE_PREV: snprintf(buf, buf_size, "workspace_prev"); break;
        case ACTION_LAUNCHPAD: snprintf(buf, buf_size, "launchpad"); break;
        case ACTION_SHOW_DESKTOP: snprintf(buf, buf_size, "show_desktop"); break;
        case ACTION_CONTROL_CENTER: snprintf(buf, buf_size, "control_center"); break;
        case ACTION_CUSTOM: snprintf(buf, buf_size, "custom:%s", action->custom_cmd); break;
        default: snprintf(buf, buf_size, "none"); break;
    }
    return buf;
}

aurade_config_t config_get_defaults(void) {
    aurade_config_t cfg = {
        // 3-finger gestures
        .swipe_up_3 = { .type = ACTION_MISSION_CONTROL },
        .swipe_down_3 = { .type = ACTION_MISSION_CONTROL },
        .swipe_left_3 = { .type = ACTION_WORKSPACE_NEXT },
        .swipe_right_3 = { .type = ACTION_WORKSPACE_PREV },
        .pinch_in_3 = { .type = ACTION_LAUNCHPAD },
        .pinch_out_3 = { .type = ACTION_SHOW_DESKTOP },

        // 4-finger gestures
        .swipe_up_4 = { .type = ACTION_MISSION_CONTROL },
        .swipe_down_4 = { .type = ACTION_MISSION_CONTROL },
        .swipe_left_4 = { .type = ACTION_WORKSPACE_NEXT },
        .swipe_right_4 = { .type = ACTION_WORKSPACE_PREV },
        .pinch_in_4 = { .type = ACTION_LAUNCHPAD },   // 4-finger pinch-in = Launchpad
        .pinch_out_4 = { .type = ACTION_LAUNCHPAD },  // 4-finger pinch-out = close Launchpad

        // Edge gestures
        .edge_swipe_right = { .type = ACTION_CONTROL_CENTER },
        .notif_center_left = false,

        // Physics
        .spring = spring_config_default(),
        .sensitivity = 1.0,
        .snap_threshold = 0.35,
        .flick_velocity_threshold = 700.0,
        .rubber_band_limit = 180.0,
        .deadzone_px = 40.0,
        .natural_scroll = true,
        .mouse_natural_scroll = false,
        .mouse_left_handed = false,
        .mouse_speed = 0.0,
        .disable_while_typing = false,
        .smooth_wheel_scroll = true,

        // Keyboard: auto-detect (see config.h)
        .kb_layout = "",
        .kb_variant = "",
        .kb_model = "",
        .kb_options = "",
        .clipboard_shortcut = "Super+V",
        .sc_switch_layout = "Super+Space",
        .sc_lock_screen = "Super+L",
        .sc_close_window = "Super+Q",
        .sc_minimize_window = "Super+M",
        .sc_maximize_window = "Super+F",
        .sc_toggle_floating = "Super+Shift+V",
        .sc_tile_left = "Super+Left",
        .sc_tile_right = "Super+Right",
        .sc_mission_control = "",
        .sc_launchpad = "",
        .sc_control_center = "Super+C",
        .sc_screenshot = "Print",
        .sc_screenshot_region = "Shift+Print",
        .sc_screen_record = "Super+Shift+R",
        .sc_volume_up = "Super+equal",
        .sc_volume_down = "Super+minus",
        .sc_volume_mute = "",
        .sc_brightness_up = "",
        .sc_brightness_down = "",

        // Dock
        .dock_enabled = true,
        .dock_autohide = false,
        .dock_intellihide = true,
        .dock_icon_size = 52,
        .dock_magnification = true,
        .dock_max_scale = 1.5,
        .dock_mag_radius = 130.0,
        .dock_theme = DOCK_THEME_MODERN,
        .dock_position = DOCK_POS_BOTTOM,
        .dock_opacity = 0.85,
        .dock_pinned_count = 1,
        .dock_pinned = {
            { "Launchpad", "" },
        },

        // Appearance
        .dark_mode = true,
        .wallpaper_path = "",
        .accent_color = "#007AFF",
        .tinted_icons = true,
        .custom_css_enabled = true,
        .cursor_theme = "",
        .cursor_size = 24,
        .window_opacity = 1.0,
        .window_rules_count = 0,

        // Music Pill / Dynamic Island
        .music_pill_enabled = true,
        .music_pill_position = "topbar_center",

        // Workspaces
        .num_workspaces = 4,
        .workspace_auto_focus = false,
        .tiling_enabled = false,
        .tiling_gap = 10,

        // Blur effects
        .blur_dock = true,
        .blur_control_center = true,
        .blur_power_menu = true,
        .blur_notifications = true,
        .blur_lockscreen = true,
        .blur_topbar = false,
        .blur_launchpad = true,
        .blur_workspace_overview = true,
        .blur_windows = false,
        .blur_strength = 1.0,
        .blur_radius = 3,
        .blur_passes = 2,
        .blur_saturation = 1.25,
        .blur_brightness = 1.02,
        .blur_contrast = 1.04,
        .blur_noise = 0.015,
        .liquid_glass = true,
        .glass_light = 1.00,
        .glass_bezel = 28.0,
        .glass_refraction = 22.0,

        // Per-element Blur, Liquid Glass & Opacity
        .glass_windows            = { .opacity = 1.00, .blur = 0.0, .liquid_glass = false },
        .glass_dock               = { .opacity = 0.85, .blur = 1.0, .liquid_glass = true },
        .glass_topbar             = { .opacity = 0.72, .blur = 0.0, .liquid_glass = false },
        .glass_control_center     = { .opacity = 0.85, .blur = 1.0, .liquid_glass = true },
        .glass_power_menu         = { .opacity = 0.85, .blur = 1.0, .liquid_glass = true },
        .glass_notifications      = { .opacity = 0.88, .blur = 1.0, .liquid_glass = true },
        .glass_notification_center= { .opacity = 0.84, .blur = 1.0, .liquid_glass = true },
        .glass_osd                = { .opacity = 0.85, .blur = 1.0, .liquid_glass = true },
        .glass_music_pill         = { .opacity = 0.85, .blur = 1.0, .liquid_glass = true },
        .glass_lockscreen         = { .opacity = 0.85, .blur = 1.0, .liquid_glass = false },
        .glass_launchpad          = { .opacity = 0.85, .blur = 1.0, .liquid_glass = false },
        .glass_workspace_overview = { .opacity = 0.85, .blur = 1.0, .liquid_glass = false },
        .glass_widgets            = { .opacity = 0.68, .blur = 1.0, .liquid_glass = true },

        // Topbar
        .topbar_cpu_temp = true,
        .topbar_battery_percent = false,
        .desktop_icons_enabled = true,
        .desktop_icon_size = 52,
        .launchpad_style = "window",
        .widgets_enabled = true,
        .widgets_count = 4,
        .widgets = {
            { .type = "batteries", .title = "Batteries", .command = "", .size = "medium", .x = 24, .y = 54, .interval_sec = 10, .enabled = true },
            { .type = "calendar",  .title = "Calendar",  .command = "", .size = "small",  .x = 404, .y = 54, .interval_sec = 60, .enabled = true },
            { .type = "clock",     .title = "Clock",     .command = "", .size = "small",  .x = 24, .y = 244, .interval_sec = 1, .enabled = true },
            { .type = "notes",     .title = "Quick Notes", .command = "", .size = "medium", .x = 214, .y = 244, .interval_sec = 10, .enabled = true },
        },
        .power_idle_dim_min = 5,
        .power_idle_lock_min = 5,
        .power_idle_suspend_min = 30,
        .power_low_battery_pct = 20,
        .power_lid_action = "suspend",
        .power_button_action = "poweroff",
        .power_button_command = "",
        .night_light = false,
        .night_light_temp = 3500,
        .ui_scale = 1.0,

        // Custom Shortcuts
        .custom_shortcuts_count = 1,
        .custom_shortcuts = {
            { .name = "Terminal", .combo = "Super+Return", .command = "foot" },
        },
    };
    return cfg;
}

static bool path_is_json(const char *path) {
    if (!path) return false;
    size_t len = strlen(path);
    return len >= 5 && strcasecmp(path + len - 5, ".json") == 0;
}

const char *config_get_default_path(void) {
    static char path[512];
    const char *home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : "/tmp";
    }
    snprintf(path, sizeof(path), "%s/.config/aurade/aurade.conf", home);
    return path;
}

static void config_get_legacy_json_path(char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : "/tmp";
    }
    snprintf(out, cap, "%s/.config/aurade/config.json", home);
}

static void ensure_parent_dir(const char *file_path) {
    char dir[512];
    snprintf(dir, sizeof(dir), "%s", file_path);
    char *last_slash = strrchr(dir, '/');
    if (last_slash) {
        *last_slash = '\0';
        mkdir(dir, 0755);
    }
}

static void read_action(struct json_object *obj, const char *key, gesture_action_t *out) {
    struct json_object *val = NULL;
    if (json_object_object_get_ex(obj, key, &val)) {
        *out = action_from_string(json_object_get_string(val));
    }
}

static void read_string(struct json_object *obj, const char *key, char *out, size_t size) {
    struct json_object *val = NULL;
    if (json_object_object_get_ex(obj, key, &val)) {
        const char *s = json_object_get_string(val);
        if (s) snprintf(out, size, "%s", s);
    }
}

bool config_load(aurade_config_t *cfg, const char *path) {
    if (!cfg) return false;
    *cfg = config_get_defaults();

    if (!path) path = config_get_default_path();

    // New Hyprland-style .conf format (default)
    if (!path_is_json(path)) {
        if (access(path, F_OK) == 0) {
            return config_load_conf(cfg, path);
        }
        // Auto-migrate legacy ~/.config/aurade/config.json -> aurade.conf
        char legacy_json[512];
        config_get_legacy_json_path(legacy_json, sizeof(legacy_json));
        if (access(legacy_json, R_OK) == 0) {
            config_load(cfg, legacy_json);
            config_save_conf(cfg, path);
            fprintf(stderr, "[AuraDE] Migrated %s -> %s\n", legacy_json, path);
            return true;
        }
        // First run: write a nicely commented default aurade.conf
        config_save_conf(cfg, path);
        return true;
    }

    struct json_object *root = json_object_from_file(path);
    if (!root) {
        if (access(path, F_OK) == 0) return false;
        config_save(cfg, path);
        return true;
    }

    struct json_object *gestures = NULL;
    if (json_object_object_get_ex(root, "gestures", &gestures)) {
        read_action(gestures, "swipe_up_3", &cfg->swipe_up_3);
        read_action(gestures, "swipe_down_3", &cfg->swipe_down_3);
        read_action(gestures, "swipe_left_3", &cfg->swipe_left_3);
        read_action(gestures, "swipe_right_3", &cfg->swipe_right_3);
        read_action(gestures, "pinch_in_3", &cfg->pinch_in_3);
        read_action(gestures, "pinch_out_3", &cfg->pinch_out_3);

        read_action(gestures, "swipe_up_4", &cfg->swipe_up_4);
        read_action(gestures, "swipe_down_4", &cfg->swipe_down_4);
        read_action(gestures, "swipe_left_4", &cfg->swipe_left_4);
        read_action(gestures, "swipe_right_4", &cfg->swipe_right_4);
        read_action(gestures, "pinch_in_4", &cfg->pinch_in_4);
        read_action(gestures, "pinch_out_4", &cfg->pinch_out_4);

        read_action(gestures, "edge_swipe_right", &cfg->edge_swipe_right);
        struct json_object *v;
        if (json_object_object_get_ex(gestures, "notification_center_side", &v)) {
            const char *s = json_object_get_string(v);
            if (s) cfg->notif_center_left = (strcasecmp(s, "left") == 0);
        }
    }

    struct json_object *physics = NULL;
    if (json_object_object_get_ex(root, "physics", &physics)) {
        struct json_object *v;
        if (json_object_object_get_ex(physics, "stiffness", &v)) cfg->spring.stiffness = json_object_get_double(v);
        if (json_object_object_get_ex(physics, "damping", &v)) cfg->spring.damping = json_object_get_double(v);
        if (json_object_object_get_ex(physics, "mass", &v)) cfg->spring.mass = json_object_get_double(v);
        if (json_object_object_get_ex(physics, "sensitivity", &v)) cfg->sensitivity = json_object_get_double(v);
        if (json_object_object_get_ex(physics, "snap_threshold", &v)) cfg->snap_threshold = json_object_get_double(v);
        if (json_object_object_get_ex(physics, "flick_velocity_threshold", &v)) cfg->flick_velocity_threshold = json_object_get_double(v);
        if (json_object_object_get_ex(physics, "rubber_band_limit", &v)) cfg->rubber_band_limit = json_object_get_double(v);
        if (json_object_object_get_ex(physics, "deadzone_px", &v)) cfg->deadzone_px = json_object_get_double(v);
        if (json_object_object_get_ex(physics, "natural_scroll", &v)) cfg->natural_scroll = json_object_get_boolean(v);
        if (json_object_object_get_ex(physics, "mouse_natural_scroll", &v)) cfg->mouse_natural_scroll = json_object_get_boolean(v);
        if (json_object_object_get_ex(physics, "mouse_left_handed", &v)) cfg->mouse_left_handed = json_object_get_boolean(v);
        if (json_object_object_get_ex(physics, "mouse_speed", &v)) cfg->mouse_speed = json_object_get_double(v);
        if (json_object_object_get_ex(physics, "disable_while_typing", &v)) cfg->disable_while_typing = json_object_get_boolean(v);
        if (json_object_object_get_ex(physics, "smooth_wheel_scroll", &v)) cfg->smooth_wheel_scroll = json_object_get_boolean(v);
    }

    struct json_object *touchpad = NULL;
    if (json_object_object_get_ex(root, "touchpad", &touchpad)) {
        struct json_object *v;
        if (json_object_object_get_ex(touchpad, "disable_while_typing", &v)) cfg->disable_while_typing = json_object_get_boolean(v);
        if (json_object_object_get_ex(touchpad, "natural_scroll", &v)) cfg->natural_scroll = json_object_get_boolean(v);
    }

    struct json_object *keyboard = NULL;
    if (json_object_object_get_ex(root, "keyboard", &keyboard)) {
        read_string(keyboard, "layout", cfg->kb_layout, sizeof(cfg->kb_layout));
        read_string(keyboard, "variant", cfg->kb_variant, sizeof(cfg->kb_variant));
        read_string(keyboard, "model", cfg->kb_model, sizeof(cfg->kb_model));
        read_string(keyboard, "options", cfg->kb_options, sizeof(cfg->kb_options));
        read_string(keyboard, "clipboard_shortcut", cfg->clipboard_shortcut, sizeof(cfg->clipboard_shortcut));
        read_string(keyboard, "sc_switch_layout", cfg->sc_switch_layout, sizeof(cfg->sc_switch_layout));
        read_string(keyboard, "sc_lock_screen", cfg->sc_lock_screen, sizeof(cfg->sc_lock_screen));
        read_string(keyboard, "sc_close_window", cfg->sc_close_window, sizeof(cfg->sc_close_window));
        read_string(keyboard, "sc_minimize_window", cfg->sc_minimize_window, sizeof(cfg->sc_minimize_window));
        read_string(keyboard, "sc_maximize_window", cfg->sc_maximize_window, sizeof(cfg->sc_maximize_window));
        read_string(keyboard, "sc_toggle_floating", cfg->sc_toggle_floating, sizeof(cfg->sc_toggle_floating));
        read_string(keyboard, "sc_tile_left", cfg->sc_tile_left, sizeof(cfg->sc_tile_left));
        read_string(keyboard, "sc_tile_right", cfg->sc_tile_right, sizeof(cfg->sc_tile_right));
        read_string(keyboard, "sc_mission_control", cfg->sc_mission_control, sizeof(cfg->sc_mission_control));
        read_string(keyboard, "sc_launchpad", cfg->sc_launchpad, sizeof(cfg->sc_launchpad));
        read_string(keyboard, "sc_control_center", cfg->sc_control_center, sizeof(cfg->sc_control_center));
        read_string(keyboard, "sc_screenshot", cfg->sc_screenshot, sizeof(cfg->sc_screenshot));
        read_string(keyboard, "sc_screenshot_region", cfg->sc_screenshot_region, sizeof(cfg->sc_screenshot_region));
        read_string(keyboard, "sc_screen_record", cfg->sc_screen_record, sizeof(cfg->sc_screen_record));
        read_string(keyboard, "sc_volume_up", cfg->sc_volume_up, sizeof(cfg->sc_volume_up));
        read_string(keyboard, "sc_volume_down", cfg->sc_volume_down, sizeof(cfg->sc_volume_down));
        read_string(keyboard, "sc_volume_mute", cfg->sc_volume_mute, sizeof(cfg->sc_volume_mute));
        read_string(keyboard, "sc_brightness_up", cfg->sc_brightness_up, sizeof(cfg->sc_brightness_up));
        read_string(keyboard, "sc_brightness_down", cfg->sc_brightness_down, sizeof(cfg->sc_brightness_down));
    }

    struct json_object *dock = NULL;
    if (json_object_object_get_ex(root, "dock", &dock)) {
        struct json_object *v;
        if (json_object_object_get_ex(dock, "enabled", &v)) cfg->dock_enabled = json_object_get_boolean(v);
        if (json_object_object_get_ex(dock, "autohide", &v)) cfg->dock_autohide = json_object_get_boolean(v);
        if (json_object_object_get_ex(dock, "intellihide", &v)) cfg->dock_intellihide = json_object_get_boolean(v);
        if (json_object_object_get_ex(dock, "icon_size", &v)) cfg->dock_icon_size = json_object_get_int(v);
        if (json_object_object_get_ex(dock, "magnification", &v)) cfg->dock_magnification = json_object_get_boolean(v);
        if (json_object_object_get_ex(dock, "max_scale", &v)) cfg->dock_max_scale = json_object_get_double(v);
        if (json_object_object_get_ex(dock, "mag_radius", &v)) cfg->dock_mag_radius = json_object_get_double(v);
        if (json_object_object_get_ex(dock, "theme", &v)) {
            snprintf(cfg->dock_theme, sizeof(cfg->dock_theme), "%s", json_object_get_string(v));
        }
        if (json_object_object_get_ex(dock, "position", &v) && json_object_get_string(v)) {
            snprintf(cfg->dock_position, sizeof(cfg->dock_position), "%s", json_object_get_string(v));
        }
        if (json_object_object_get_ex(dock, "opacity", &v)) {
            double op = json_object_get_double(v);
            if (op < 0.0) op = 0.0;
            if (op > 1.0) op = 1.0;
            cfg->dock_opacity = op;
        }

        struct json_object *pinned = NULL;
        if (json_object_object_get_ex(dock, "pinned", &pinned) &&
            json_object_is_type(pinned, json_type_array)) {
            size_t n = json_object_array_length(pinned);
            if (n > 24) n = 24;
            cfg->dock_pinned_count = 0;
            for (size_t i = 0; i < n; i++) {
                struct json_object *entry = json_object_array_get_idx(pinned, i);
                if (json_object_is_type(entry, json_type_object)) {
                    struct json_object *n_obj = NULL, *e_obj = NULL;
                    json_object_object_get_ex(entry, "name", &n_obj);
                    json_object_object_get_ex(entry, "exec", &e_obj);
                    const char *n_str = n_obj ? json_object_get_string(n_obj) : "";
                    const char *e_str = e_obj ? json_object_get_string(e_obj) : "";
                    if (n_str && *n_str) {
                        snprintf(cfg->dock_pinned[cfg->dock_pinned_count].name,
                                 sizeof(cfg->dock_pinned[0].name), "%s", n_str);
                        snprintf(cfg->dock_pinned[cfg->dock_pinned_count].exec,
                                 sizeof(cfg->dock_pinned[0].exec), "%s", e_str ? e_str : "");
                        cfg->dock_pinned_count++;
                    }
                }
            }
        }
    }

    struct json_object *appr = NULL;
    if (json_object_object_get_ex(root, "appearance", &appr)) {
        struct json_object *v;
        if (json_object_object_get_ex(appr, "dark_mode", &v)) cfg->dark_mode = json_object_get_boolean(v);
        if (json_object_object_get_ex(appr, "wallpaper_path", &v)) strncpy(cfg->wallpaper_path, json_object_get_string(v), sizeof(cfg->wallpaper_path) - 1);
        if (json_object_object_get_ex(appr, "accent_color", &v)) strncpy(cfg->accent_color, json_object_get_string(v), sizeof(cfg->accent_color) - 1);
        if (json_object_object_get_ex(appr, "tinted_icons", &v)) cfg->tinted_icons = json_object_get_boolean(v);
        if (json_object_object_get_ex(appr, "custom_css", &v)) cfg->custom_css_enabled = json_object_get_boolean(v);
        if (json_object_object_get_ex(appr, "cursor_theme", &v)) strncpy(cfg->cursor_theme, json_object_get_string(v), sizeof(cfg->cursor_theme) - 1);
        if (json_object_object_get_ex(appr, "cursor_size", &v)) {
            int cs = json_object_get_int(v);
            if (cs >= 16 && cs <= 96) cfg->cursor_size = cs;
        }
        if (json_object_object_get_ex(appr, "window_opacity", &v)) {
            double op = json_object_get_double(v);
            if (op < 0.1) op = 0.1;
            if (op > 1.0) op = 1.0;
            cfg->window_opacity = op;
        } else if (json_object_object_get_ex(appr, "opacity", &v)) {
            double op = json_object_get_double(v);
            if (op < 0.1) op = 0.1;
            if (op > 1.0) op = 1.0;
            cfg->window_opacity = op;
        }

        cfg->window_rules_count = 0;
        struct json_object *wr = NULL;
        if (json_object_object_get_ex(appr, "window_rules", &wr) && json_object_is_type(wr, json_type_array)) {
            size_t n = json_object_array_length(wr);
            if (n > 64) n = 64;
            for (size_t i = 0; i < n; i++) {
                struct json_object *item = json_object_array_get_idx(wr, i);
                if (!json_object_is_type(item, json_type_object)) continue;
                struct json_object *a_obj = NULL, *t_obj = NULL, *o_obj = NULL;
                json_object_object_get_ex(item, "app_id", &a_obj);
                json_object_object_get_ex(item, "title", &t_obj);
                json_object_object_get_ex(item, "opacity", &o_obj);
                const char *a_str = a_obj ? json_object_get_string(a_obj) : "";
                const char *t_str = t_obj ? json_object_get_string(t_obj) : "";
                double op = o_obj ? json_object_get_double(o_obj) : 1.0;
                if (op < 0.10) op = 0.10;
                if (op > 1.0) op = 1.0;

                snprintf(cfg->window_rules[cfg->window_rules_count].app_id,
                         sizeof(cfg->window_rules[0].app_id), "%s", a_str ? a_str : "");
                snprintf(cfg->window_rules[cfg->window_rules_count].title,
                         sizeof(cfg->window_rules[0].title), "%s", t_str ? t_str : "");
                cfg->window_rules[cfg->window_rules_count].opacity = op;
                cfg->window_rules_count++;
            }
        }
        struct json_object *wo = NULL;
        if (json_object_object_get_ex(appr, "window_opacities", &wo) && json_object_is_type(wo, json_type_object)) {
            json_object_object_foreach(wo, key, val) {
                if (cfg->window_rules_count >= 64) break;
                double op = json_object_get_double(val);
                if (op < 0.10) op = 0.10;
                if (op > 1.0) op = 1.0;
                bool found = false;
                for (int i = 0; i < cfg->window_rules_count; i++) {
                    if (strcmp(cfg->window_rules[i].app_id, key) == 0 && cfg->window_rules[i].title[0] == '\0') {
                        cfg->window_rules[i].opacity = op;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    snprintf(cfg->window_rules[cfg->window_rules_count].app_id,
                             sizeof(cfg->window_rules[0].app_id), "%s", key);
                    cfg->window_rules[cfg->window_rules_count].title[0] = '\0';
                    cfg->window_rules[cfg->window_rules_count].opacity = op;
                    cfg->window_rules_count++;
                }
            }
        }
    }

    struct json_object *ws = NULL;
    if (json_object_object_get_ex(root, "workspaces", &ws)) {
        struct json_object *v;
        if (json_object_object_get_ex(ws, "count", &v)) {
            int c = json_object_get_int(v);
            if (c >= 1 && c <= 16) cfg->num_workspaces = c;
        }
        if (json_object_object_get_ex(ws, "auto_focus", &v)) {
            cfg->workspace_auto_focus = json_object_get_boolean(v);
        }
        if (json_object_object_get_ex(ws, "tiling", &v)) {
            cfg->tiling_enabled = json_object_get_boolean(v);
        }
        if (json_object_object_get_ex(ws, "tiling_gap", &v)) {
            int g = json_object_get_int(v);
            if (g < 0) g = 0;
            if (g > 48) g = 48;
            cfg->tiling_gap = g;
        }
    }

    struct json_object *tiling_obj = NULL;
    if (json_object_object_get_ex(root, "tiling", &tiling_obj)) {
        struct json_object *v;
        if (json_object_object_get_ex(tiling_obj, "enabled", &v)) {
            cfg->tiling_enabled = json_object_get_boolean(v);
        }
        if (json_object_object_get_ex(tiling_obj, "gap", &v)) {
            int g = json_object_get_int(v);
            if (g < 0) g = 0;
            if (g > 48) g = 48;
            cfg->tiling_gap = g;
        }
    }

    struct json_object *mp = NULL;
    if (json_object_object_get_ex(root, "music_pill", &mp)) {
        struct json_object *v;
        if (json_object_object_get_ex(mp, "enabled", &v)) cfg->music_pill_enabled = json_object_get_boolean(v);
        read_string(mp, "position", cfg->music_pill_position, sizeof(cfg->music_pill_position));
    }

    struct json_object *blur = NULL;
    if (json_object_object_get_ex(root, "blur", &blur)) {
        struct json_object *v;
        if (json_object_object_get_ex(blur, "liquid_glass", &v)) cfg->liquid_glass = json_object_get_boolean(v);
        else cfg->liquid_glass = true;

        if (json_object_object_get_ex(blur, "dock", &v)) cfg->blur_dock = json_object_get_boolean(v);
        else cfg->blur_dock = cfg->liquid_glass;
        if (cfg->liquid_glass) cfg->blur_dock = true;

        if (json_object_object_get_ex(blur, "control_center", &v)) cfg->blur_control_center = json_object_get_boolean(v);
        if (json_object_object_get_ex(blur, "power_menu", &v)) cfg->blur_power_menu = json_object_get_boolean(v);
        if (json_object_object_get_ex(blur, "notifications", &v)) cfg->blur_notifications = json_object_get_boolean(v);
        if (json_object_object_get_ex(blur, "lockscreen", &v)) cfg->blur_lockscreen = json_object_get_boolean(v);
        if (json_object_object_get_ex(blur, "topbar", &v)) cfg->blur_topbar = json_object_get_boolean(v);
        if (json_object_object_get_ex(blur, "launchpad", &v)) cfg->blur_launchpad = json_object_get_boolean(v);
        if (json_object_object_get_ex(blur, "workspace_overview", &v)) cfg->blur_workspace_overview = json_object_get_boolean(v);
        if (json_object_object_get_ex(blur, "windows", &v)) cfg->blur_windows = json_object_get_boolean(v);
        else if (json_object_object_get_ex(blur, "window", &v)) cfg->blur_windows = json_object_get_boolean(v);
        if (json_object_object_get_ex(blur, "strength", &v)) {
            double s = json_object_get_double(v);
            if (s >= 0.05 && s <= 3.0) cfg->blur_strength = s;
        } else {
            cfg->blur_strength = 1.0;
        }
        if (json_object_object_get_ex(blur, "radius", &v)) {
            int r = json_object_get_int(v);
            if (r >= 1 && r <= 12) cfg->blur_radius = r;
        }
        if (json_object_object_get_ex(blur, "passes", &v)) {
            int p = json_object_get_int(v);
            if (p >= 1 && p <= 6) cfg->blur_passes = p;
        }
        if (json_object_object_get_ex(blur, "saturation", &v)) {
            double sat = json_object_get_double(v);
            if (sat >= 0.2 && sat <= 3.0) cfg->blur_saturation = sat;
        }
        if (json_object_object_get_ex(blur, "glass_light", &v)) {
            double gl = json_object_get_double(v);
            if (gl >= 0.0 && gl <= 4.0) cfg->glass_light = gl;
        }
        if (json_object_object_get_ex(blur, "glass_bezel", &v)) {
            double gb = json_object_get_double(v);
            if (gb >= 4.0 && gb <= 64.0) cfg->glass_bezel = gb;
        }
        if (json_object_object_get_ex(blur, "glass_refraction", &v)) {
            double gr = json_object_get_double(v);
            if (gr >= 0.0 && gr <= 48.0) cfg->glass_refraction = gr;
        }
        if (json_object_object_get_ex(blur, "brightness", &v)) {
            double b = json_object_get_double(v);
            if (b >= 0.5 && b <= 2.0) cfg->blur_brightness = b;
        }
        if (json_object_object_get_ex(blur, "contrast", &v)) {
            double c = json_object_get_double(v);
            if (c >= 0.5 && c <= 2.0) cfg->blur_contrast = c;
        }
        if (json_object_object_get_ex(blur, "noise", &v)) {
            double n = json_object_get_double(v);
            if (n >= 0.0 && n <= 0.2) cfg->blur_noise = n;
        }

        double bs = (cfg->blur_strength > 0.05) ? cfg->blur_strength : 1.0;
        cfg->glass_windows             = (glass_element_t){ cfg->window_opacity, cfg->blur_windows ? bs : 0.0, cfg->liquid_glass && cfg->blur_windows };
        cfg->glass_dock                = (glass_element_t){ cfg->dock_opacity, cfg->blur_dock ? bs : 0.0, cfg->liquid_glass };
        cfg->glass_topbar              = (glass_element_t){ 0.72, cfg->blur_topbar ? bs : 0.0, false };
        cfg->glass_control_center      = (glass_element_t){ 0.85, cfg->blur_control_center ? bs : 0.0, cfg->liquid_glass };
        cfg->glass_power_menu          = (glass_element_t){ 0.85, cfg->blur_power_menu ? bs : 0.0, cfg->liquid_glass };
        cfg->glass_notifications       = (glass_element_t){ 0.88, cfg->blur_notifications ? bs : 0.0, cfg->liquid_glass };
        cfg->glass_notification_center = (glass_element_t){ 0.84, cfg->blur_notifications ? bs : 0.0, cfg->liquid_glass };
        cfg->glass_osd                 = (glass_element_t){ 0.85, (cfg->blur_notifications || cfg->blur_dock) ? bs : 0.0, cfg->liquid_glass };
        cfg->glass_music_pill          = (glass_element_t){ 0.85, cfg->blur_dock ? bs : 0.0, cfg->liquid_glass };
        cfg->glass_lockscreen          = (glass_element_t){ 0.85, cfg->blur_lockscreen ? bs : 0.0, false };
        cfg->glass_launchpad           = (glass_element_t){ 0.85, cfg->blur_launchpad ? bs : 0.0, false };
        cfg->glass_workspace_overview  = (glass_element_t){ 0.85, cfg->blur_workspace_overview ? bs : 0.0, false };
        cfg->glass_widgets             = (glass_element_t){ 0.68, bs, cfg->liquid_glass };

        struct json_object *elems = NULL;
        if (json_object_object_get_ex(blur, "elements", &elems)) {
            struct { const char *key; glass_element_t *dst; } map[] = {
                { "windows",             &cfg->glass_windows },
                { "dock",                &cfg->glass_dock },
                { "topbar",              &cfg->glass_topbar },
                { "control_center",      &cfg->glass_control_center },
                { "power_menu",          &cfg->glass_power_menu },
                { "notifications",       &cfg->glass_notifications },
                { "notification_center", &cfg->glass_notification_center },
                { "osd",                 &cfg->glass_osd },
                { "music_pill",          &cfg->glass_music_pill },
                { "lockscreen",          &cfg->glass_lockscreen },
                { "launchpad",           &cfg->glass_launchpad },
                { "workspace_overview",  &cfg->glass_workspace_overview },
                { "widgets",             &cfg->glass_widgets },
            };
            for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
                struct json_object *eo = NULL;
                if (!json_object_object_get_ex(elems, map[i].key, &eo)) continue;
                if (json_object_object_get_ex(eo, "opacity", &v)) {
                    double op = json_object_get_double(v);
                    if (op >= 0.0 && op <= 1.0) map[i].dst->opacity = op;
                }
                if (json_object_object_get_ex(eo, "blur", &v)) {
                    double b = json_object_get_double(v);
                    if (b >= 0.0 && b <= 3.0) map[i].dst->blur = b;
                }
                if (json_object_object_get_ex(eo, "liquid_glass", &v)) {
                    map[i].dst->liquid_glass = json_object_get_boolean(v);
                }
            }
        }
    }

    struct json_object *tb = NULL;
    if (json_object_object_get_ex(root, "topbar", &tb)) {
        struct json_object *v;
        if (json_object_object_get_ex(tb, "cpu_temp", &v)) cfg->topbar_cpu_temp = json_object_get_boolean(v);
        if (json_object_object_get_ex(tb, "battery_percent", &v)) cfg->topbar_battery_percent = json_object_get_boolean(v);
    }

    struct json_object *di_obj = NULL;
    if (json_object_object_get_ex(root, "desktop_icons", &di_obj) && json_object_is_type(di_obj, json_type_object)) {
        struct json_object *v = NULL;
        if (json_object_object_get_ex(di_obj, "enabled", &v)) cfg->desktop_icons_enabled = json_object_get_boolean(v);
        if (json_object_object_get_ex(di_obj, "icon_size", &v)) {
            int sz = json_object_get_int(v);
            if (sz >= 32 && sz <= 96) cfg->desktop_icon_size = sz;
        }
    }

    struct json_object *lp_obj = NULL;
    if (json_object_object_get_ex(root, "launchpad", &lp_obj) && json_object_is_type(lp_obj, json_type_object)) {
        struct json_object *v = NULL;
        if (json_object_object_get_ex(lp_obj, "style", &v)) {
            const char *s = json_object_get_string(v);
            if (s && (strcmp(s, "window") == 0 || strcmp(s, "fullscreen") == 0)) {
                snprintf(cfg->launchpad_style, sizeof(cfg->launchpad_style), "%s", s);
            }
        }
    }

    struct json_object *w_obj = NULL;
    if (json_object_object_get_ex(root, "widgets", &w_obj) && json_object_is_type(w_obj, json_type_object)) {
        struct json_object *v = NULL;
        if (json_object_object_get_ex(w_obj, "enabled", &v)) cfg->widgets_enabled = json_object_get_boolean(v);
        struct json_object *items_arr = NULL;
        if (json_object_object_get_ex(w_obj, "items", &items_arr) && json_object_is_type(items_arr, json_type_array)) {
            cfg->widgets_count = 0;
            int len = json_object_array_length(items_arr);
            if (len > MAX_DESKTOP_WIDGETS) len = MAX_DESKTOP_WIDGETS;
            for (int i = 0; i < len; i++) {
                struct json_object *it = json_object_array_get_idx(items_arr, i);
                if (!it || !json_object_is_type(it, json_type_object)) continue;
                int idx = cfg->widgets_count++;
                memset(&cfg->widgets[idx], 0, sizeof(cfg->widgets[idx]));
                cfg->widgets[idx].enabled = true;
                cfg->widgets[idx].interval_sec = 10;
                snprintf(cfg->widgets[idx].size, sizeof(cfg->widgets[idx].size), "small");
                struct json_object *fv = NULL;
                if (json_object_object_get_ex(it, "type", &fv)) {
                    const char *s = json_object_get_string(fv);
                    if (s) snprintf(cfg->widgets[idx].type, sizeof(cfg->widgets[idx].type), "%s", s);
                }
                if (json_object_object_get_ex(it, "title", &fv)) {
                    const char *s = json_object_get_string(fv);
                    if (s) snprintf(cfg->widgets[idx].title, sizeof(cfg->widgets[idx].title), "%s", s);
                }
                if (json_object_object_get_ex(it, "command", &fv)) {
                    const char *s = json_object_get_string(fv);
                    if (s) snprintf(cfg->widgets[idx].command, sizeof(cfg->widgets[idx].command), "%s", s);
                }
                if (json_object_object_get_ex(it, "size", &fv)) {
                    const char *s = json_object_get_string(fv);
                    if (s && *s) snprintf(cfg->widgets[idx].size, sizeof(cfg->widgets[idx].size), "%s", s);
                }
                if (json_object_object_get_ex(it, "x", &fv)) cfg->widgets[idx].x = json_object_get_int(fv);
                if (json_object_object_get_ex(it, "y", &fv)) cfg->widgets[idx].y = json_object_get_int(fv);
                if (json_object_object_get_ex(it, "interval_sec", &fv)) {
                    int iv = json_object_get_int(fv);
                    cfg->widgets[idx].interval_sec = iv > 0 ? iv : 10;
                }
                if (json_object_object_get_ex(it, "enabled", &fv)) cfg->widgets[idx].enabled = json_object_get_boolean(fv);
            }
        }
    }

    struct json_object *pwr = NULL;
    if (json_object_object_get_ex(root, "power", &pwr) && json_object_is_type(pwr, json_type_object)) {
        struct json_object *v = NULL;
        if (json_object_object_get_ex(pwr, "idle_dim_min", &v)) cfg->power_idle_dim_min = json_object_get_int(v);
        if (json_object_object_get_ex(pwr, "idle_lock_min", &v)) cfg->power_idle_lock_min = json_object_get_int(v);
        if (json_object_object_get_ex(pwr, "low_resources_mode", &v)) cfg->low_resources_mode = json_object_get_boolean(v);
        if (json_object_object_get_ex(pwr, "low_resources_auto_battery", &v)) cfg->low_resources_auto_battery = json_object_get_boolean(v);
        if (json_object_object_get_ex(pwr, "idle_suspend_min", &v)) cfg->power_idle_suspend_min = json_object_get_int(v);
        if (json_object_object_get_ex(pwr, "low_battery_pct", &v)) cfg->power_low_battery_pct = json_object_get_int(v);
        if (json_object_object_get_ex(pwr, "lid_action", &v)) {
            const char *s = json_object_get_string(v);
            if (s && *s) strncpy(cfg->power_lid_action, s, sizeof(cfg->power_lid_action) - 1);
        }
        if (json_object_object_get_ex(pwr, "button_action", &v)) {
            const char *s = json_object_get_string(v);
            if (s && *s) strncpy(cfg->power_button_action, s, sizeof(cfg->power_button_action) - 1);
        }
        if (json_object_object_get_ex(pwr, "button_command", &v)) {
            const char *s = json_object_get_string(v);
            if (s) strncpy(cfg->power_button_command, s, sizeof(cfg->power_button_command) - 1);
        }
    }

    struct json_object *disp = NULL;
    if (json_object_object_get_ex(root, "display", &disp) && json_object_is_type(disp, json_type_object)) {
        struct json_object *v = NULL;
        if (json_object_object_get_ex(disp, "night_light", &v)) cfg->night_light = json_object_get_boolean(v);
        if (json_object_object_get_ex(disp, "night_light_temp", &v)) {
            int t = json_object_get_int(v);
            if (t >= 1700 && t <= 6500) cfg->night_light_temp = t;
        }
        if (json_object_object_get_ex(disp, "ui_scale", &v)) {
            double s = json_object_get_double(v);
            if (s >= 0.5 && s <= 3.0) cfg->ui_scale = s;
        }
    }

    struct json_object *shortcuts_arr = NULL;
    if (json_object_object_get_ex(root, "custom_shortcuts", &shortcuts_arr) &&
        json_object_get_type(shortcuts_arr) == json_type_array) {
        cfg->custom_shortcuts_count = 0;
        int len = json_object_array_length(shortcuts_arr);
        if (len > MAX_CUSTOM_SHORTCUTS) len = MAX_CUSTOM_SHORTCUTS;
        for (int i = 0; i < len; i++) {
            struct json_object *item = json_object_array_get_idx(shortcuts_arr, i);
            if (!item || json_object_get_type(item) != json_type_object) continue;
            struct json_object *n = NULL, *k = NULL, *c = NULL;
            const char *name_s = json_object_object_get_ex(item, "name", &n) ? json_object_get_string(n) : "";
            const char *combo_s = json_object_object_get_ex(item, "combo", &k) ? json_object_get_string(k) : "";
            const char *cmd_s = json_object_object_get_ex(item, "command", &c) ? json_object_get_string(c) : "";
            if (combo_s && combo_s[0] && cmd_s && cmd_s[0]) {
                int idx = cfg->custom_shortcuts_count++;
                strncpy(cfg->custom_shortcuts[idx].name, (name_s && name_s[0]) ? name_s : cmd_s, sizeof(cfg->custom_shortcuts[0].name) - 1);
                strncpy(cfg->custom_shortcuts[idx].combo, combo_s, sizeof(cfg->custom_shortcuts[0].combo) - 1);
                strncpy(cfg->custom_shortcuts[idx].command, cmd_s, sizeof(cfg->custom_shortcuts[0].command) - 1);
            }
        }
    } else {
        cfg->custom_shortcuts_count = 1;
        snprintf(cfg->custom_shortcuts[0].name, sizeof(cfg->custom_shortcuts[0].name), "Terminal");
        snprintf(cfg->custom_shortcuts[0].combo, sizeof(cfg->custom_shortcuts[0].combo), "Super+Return");
        snprintf(cfg->custom_shortcuts[0].command, sizeof(cfg->custom_shortcuts[0].command), "foot");
    }

    json_object_put(root);
    return true;
}

static void add_action(struct json_object *obj, const char *key, const gesture_action_t *action) {
    char buf[320];
    json_object_object_add(obj, key, json_object_new_string(action_to_string(action, buf, sizeof(buf))));
}

bool config_save(const aurade_config_t *cfg, const char *path) {
    if (!cfg) return false;
    if (!path) path = config_get_default_path();
    ensure_parent_dir(path);

    if (!path_is_json(path)) {
        return config_save_conf(cfg, path);
    }

    struct json_object *root = json_object_new_object();

    struct json_object *gestures = json_object_new_object();
    add_action(gestures, "swipe_up_3", &cfg->swipe_up_3);
    add_action(gestures, "swipe_down_3", &cfg->swipe_down_3);
    add_action(gestures, "swipe_left_3", &cfg->swipe_left_3);
    add_action(gestures, "swipe_right_3", &cfg->swipe_right_3);
    add_action(gestures, "pinch_in_3", &cfg->pinch_in_3);
    add_action(gestures, "pinch_out_3", &cfg->pinch_out_3);

    add_action(gestures, "swipe_up_4", &cfg->swipe_up_4);
    add_action(gestures, "swipe_down_4", &cfg->swipe_down_4);
    add_action(gestures, "swipe_left_4", &cfg->swipe_left_4);
    add_action(gestures, "swipe_right_4", &cfg->swipe_right_4);
    add_action(gestures, "pinch_in_4", &cfg->pinch_in_4);
    add_action(gestures, "pinch_out_4", &cfg->pinch_out_4);

    add_action(gestures, "edge_swipe_right", &cfg->edge_swipe_right);
    json_object_object_add(gestures, "notification_center_side",
                           json_object_new_string(cfg->notif_center_left ? "left" : "right"));
    json_object_object_add(root, "gestures", gestures);

    struct json_object *physics = json_object_new_object();
    json_object_object_add(physics, "stiffness", json_object_new_double(cfg->spring.stiffness));
    json_object_object_add(physics, "damping", json_object_new_double(cfg->spring.damping));
    json_object_object_add(physics, "mass", json_object_new_double(cfg->spring.mass));
    json_object_object_add(physics, "sensitivity", json_object_new_double(cfg->sensitivity));
    json_object_object_add(physics, "snap_threshold", json_object_new_double(cfg->snap_threshold));
    json_object_object_add(physics, "flick_velocity_threshold", json_object_new_double(cfg->flick_velocity_threshold));
    json_object_object_add(physics, "rubber_band_limit", json_object_new_double(cfg->rubber_band_limit));
    json_object_object_add(physics, "deadzone_px", json_object_new_double(cfg->deadzone_px));
    json_object_object_add(physics, "natural_scroll", json_object_new_boolean(cfg->natural_scroll));
    json_object_object_add(physics, "mouse_natural_scroll", json_object_new_boolean(cfg->mouse_natural_scroll));
    json_object_object_add(physics, "mouse_left_handed", json_object_new_boolean(cfg->mouse_left_handed));
    json_object_object_add(physics, "mouse_speed", json_object_new_double(cfg->mouse_speed));
    json_object_object_add(physics, "disable_while_typing", json_object_new_boolean(cfg->disable_while_typing));
    json_object_object_add(physics, "smooth_wheel_scroll", json_object_new_boolean(cfg->smooth_wheel_scroll));
    json_object_object_add(root, "physics", physics);

    struct json_object *keyboard = json_object_new_object();
    json_object_object_add(keyboard, "layout", json_object_new_string(cfg->kb_layout));
    json_object_object_add(keyboard, "variant", json_object_new_string(cfg->kb_variant));
    json_object_object_add(keyboard, "model", json_object_new_string(cfg->kb_model));
    json_object_object_add(keyboard, "options", json_object_new_string(cfg->kb_options));
    json_object_object_add(keyboard, "clipboard_shortcut", json_object_new_string(cfg->clipboard_shortcut));
    json_object_object_add(keyboard, "sc_switch_layout", json_object_new_string(cfg->sc_switch_layout));
    json_object_object_add(keyboard, "sc_lock_screen", json_object_new_string(cfg->sc_lock_screen));
    json_object_object_add(keyboard, "sc_close_window", json_object_new_string(cfg->sc_close_window));
    json_object_object_add(keyboard, "sc_minimize_window", json_object_new_string(cfg->sc_minimize_window));
    json_object_object_add(keyboard, "sc_maximize_window", json_object_new_string(cfg->sc_maximize_window));
    json_object_object_add(keyboard, "sc_toggle_floating", json_object_new_string(cfg->sc_toggle_floating));
    json_object_object_add(keyboard, "sc_tile_left", json_object_new_string(cfg->sc_tile_left));
    json_object_object_add(keyboard, "sc_tile_right", json_object_new_string(cfg->sc_tile_right));
    json_object_object_add(keyboard, "sc_mission_control", json_object_new_string(cfg->sc_mission_control));
    json_object_object_add(keyboard, "sc_launchpad", json_object_new_string(cfg->sc_launchpad));
    json_object_object_add(keyboard, "sc_control_center", json_object_new_string(cfg->sc_control_center));
    json_object_object_add(keyboard, "sc_screenshot", json_object_new_string(cfg->sc_screenshot));
    json_object_object_add(keyboard, "sc_screenshot_region", json_object_new_string(cfg->sc_screenshot_region));
    json_object_object_add(keyboard, "sc_screen_record", json_object_new_string(cfg->sc_screen_record));
    json_object_object_add(keyboard, "sc_volume_up", json_object_new_string(cfg->sc_volume_up));
    json_object_object_add(keyboard, "sc_volume_down", json_object_new_string(cfg->sc_volume_down));
    json_object_object_add(keyboard, "sc_volume_mute", json_object_new_string(cfg->sc_volume_mute));
    json_object_object_add(keyboard, "sc_brightness_up", json_object_new_string(cfg->sc_brightness_up));
    json_object_object_add(keyboard, "sc_brightness_down", json_object_new_string(cfg->sc_brightness_down));
    json_object_object_add(root, "keyboard", keyboard);

    struct json_object *dock = json_object_new_object();
    json_object_object_add(dock, "enabled", json_object_new_boolean(cfg->dock_enabled));
    json_object_object_add(dock, "autohide", json_object_new_boolean(cfg->dock_autohide));
    json_object_object_add(dock, "intellihide", json_object_new_boolean(cfg->dock_intellihide));
    json_object_object_add(dock, "icon_size", json_object_new_int(cfg->dock_icon_size));
    json_object_object_add(dock, "magnification", json_object_new_boolean(cfg->dock_magnification));
    json_object_object_add(dock, "max_scale", json_object_new_double(cfg->dock_max_scale));
    json_object_object_add(dock, "mag_radius", json_object_new_double(cfg->dock_mag_radius));
    json_object_object_add(dock, "theme", json_object_new_string(cfg->dock_theme));
    json_object_object_add(dock, "position", json_object_new_string(cfg->dock_position[0] ? cfg->dock_position : DOCK_POS_BOTTOM));
    json_object_object_add(dock, "opacity", json_object_new_double(cfg->glass_dock.opacity));
    if (cfg->dock_pinned_count > 0) {
        struct json_object *pinned = json_object_new_array();
        for (int i = 0; i < cfg->dock_pinned_count; i++) {
            struct json_object *entry = json_object_new_object();
            json_object_object_add(entry, "name", json_object_new_string(cfg->dock_pinned[i].name));
            json_object_object_add(entry, "exec", json_object_new_string(cfg->dock_pinned[i].exec));
            json_object_array_add(pinned, entry);
        }
        json_object_object_add(dock, "pinned", pinned);
    }
    json_object_object_add(root, "dock", dock);

    struct json_object *appr = json_object_new_object();
    json_object_object_add(appr, "dark_mode", json_object_new_boolean(cfg->dark_mode));
    json_object_object_add(appr, "wallpaper_path", json_object_new_string(cfg->wallpaper_path));
    json_object_object_add(appr, "accent_color", json_object_new_string(cfg->accent_color));
    json_object_object_add(appr, "tinted_icons", json_object_new_boolean(cfg->tinted_icons));
    json_object_object_add(appr, "custom_css", json_object_new_boolean(cfg->custom_css_enabled));
    if (cfg->cursor_theme[0]) {
        json_object_object_add(appr, "cursor_theme", json_object_new_string(cfg->cursor_theme));
    }
    json_object_object_add(appr, "cursor_size", json_object_new_int(cfg->cursor_size > 0 ? cfg->cursor_size : 24));
    json_object_object_add(appr, "window_opacity", json_object_new_double(cfg->glass_windows.opacity));
    if (cfg->window_rules_count > 0) {
        struct json_object *rules_arr = json_object_new_array();
        struct json_object *op_obj = json_object_new_object();
        for (int i = 0; i < cfg->window_rules_count; i++) {
            struct json_object *rentry = json_object_new_object();
            json_object_object_add(rentry, "app_id", json_object_new_string(cfg->window_rules[i].app_id));
            if (cfg->window_rules[i].title[0]) {
                json_object_object_add(rentry, "title", json_object_new_string(cfg->window_rules[i].title));
            }
            json_object_object_add(rentry, "opacity", json_object_new_double(cfg->window_rules[i].opacity));
            json_object_array_add(rules_arr, rentry);

            if (cfg->window_rules[i].app_id[0] && !cfg->window_rules[i].title[0]) {
                json_object_object_add(op_obj, cfg->window_rules[i].app_id,
                                       json_object_new_double(cfg->window_rules[i].opacity));
            }
        }
        json_object_object_add(appr, "window_rules", rules_arr);
        json_object_object_add(appr, "window_opacities", op_obj);
    }
    json_object_object_add(root, "appearance", appr);

    struct json_object *ws = json_object_new_object();
    json_object_object_add(ws, "count", json_object_new_int(cfg->num_workspaces > 0 ? cfg->num_workspaces : 4));
    json_object_object_add(ws, "auto_focus", json_object_new_boolean(cfg->workspace_auto_focus));
    json_object_object_add(ws, "tiling", json_object_new_boolean(cfg->tiling_enabled));
    json_object_object_add(ws, "tiling_gap", json_object_new_int(cfg->tiling_gap));
    json_object_object_add(root, "workspaces", ws);

    struct json_object *mp = json_object_new_object();
    json_object_object_add(mp, "enabled", json_object_new_boolean(cfg->music_pill_enabled));
    json_object_object_add(mp, "position", json_object_new_string(cfg->music_pill_position[0] ? cfg->music_pill_position : "topbar_center"));
    json_object_object_add(root, "music_pill", mp);

    struct json_object *blur = json_object_new_object();
    json_object_object_add(blur, "dock", json_object_new_boolean(cfg->glass_dock.blur > 0.01 || cfg->glass_dock.liquid_glass));
    json_object_object_add(blur, "control_center", json_object_new_boolean(cfg->glass_control_center.blur > 0.01));
    json_object_object_add(blur, "power_menu", json_object_new_boolean(cfg->glass_power_menu.blur > 0.01));
    json_object_object_add(blur, "notifications", json_object_new_boolean(cfg->glass_notifications.blur > 0.01));
    json_object_object_add(blur, "lockscreen", json_object_new_boolean(cfg->glass_lockscreen.blur > 0.01));
    json_object_object_add(blur, "topbar", json_object_new_boolean(cfg->glass_topbar.blur > 0.01));
    json_object_object_add(blur, "launchpad", json_object_new_boolean(cfg->glass_launchpad.blur > 0.01));
    json_object_object_add(blur, "workspace_overview", json_object_new_boolean(cfg->glass_workspace_overview.blur > 0.01));
    json_object_object_add(blur, "windows", json_object_new_boolean(cfg->glass_windows.blur > 0.01));
    json_object_object_add(blur, "liquid_glass", json_object_new_boolean(cfg->glass_dock.liquid_glass || cfg->liquid_glass));
    json_object_object_add(blur, "strength", json_object_new_double(cfg->blur_strength > 0.05 ? cfg->blur_strength : 1.0));
    json_object_object_add(blur, "radius", json_object_new_int(cfg->blur_radius > 0 ? cfg->blur_radius : 3));
    json_object_object_add(blur, "passes", json_object_new_int(cfg->blur_passes > 0 ? cfg->blur_passes : 2));
    json_object_object_add(blur, "saturation", json_object_new_double(cfg->blur_saturation > 0.1 ? cfg->blur_saturation : 1.25));
    json_object_object_add(blur, "brightness", json_object_new_double(cfg->blur_brightness > 0.1 ? cfg->blur_brightness : 1.02));
    json_object_object_add(blur, "contrast", json_object_new_double(cfg->blur_contrast > 0.1 ? cfg->blur_contrast : 1.04));
    json_object_object_add(blur, "noise", json_object_new_double(cfg->blur_noise >= 0.0 ? cfg->blur_noise : 0.015));
    json_object_object_add(blur, "glass_light", json_object_new_double(cfg->glass_light >= 0.0 ? cfg->glass_light : 1.00));
    json_object_object_add(blur, "glass_bezel", json_object_new_double(cfg->glass_bezel >= 4.0 ? cfg->glass_bezel : 28.0));
    json_object_object_add(blur, "glass_refraction", json_object_new_double(cfg->glass_refraction >= 0.0 ? cfg->glass_refraction : 22.0));

    struct json_object *elems = json_object_new_object();
    struct { const char *key; const glass_element_t *src; } map[] = {
        { "windows",             &cfg->glass_windows },
        { "dock",                &cfg->glass_dock },
        { "topbar",              &cfg->glass_topbar },
        { "control_center",      &cfg->glass_control_center },
        { "power_menu",          &cfg->glass_power_menu },
        { "notifications",       &cfg->glass_notifications },
        { "notification_center", &cfg->glass_notification_center },
        { "osd",                 &cfg->glass_osd },
        { "music_pill",          &cfg->glass_music_pill },
        { "lockscreen",          &cfg->glass_lockscreen },
        { "launchpad",           &cfg->glass_launchpad },
        { "workspace_overview",  &cfg->glass_workspace_overview },
        { "widgets",             &cfg->glass_widgets },
    };
    for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
        struct json_object *eo = json_object_new_object();
        json_object_object_add(eo, "opacity", json_object_new_double(map[i].src->opacity));
        json_object_object_add(eo, "blur", json_object_new_double(map[i].src->blur));
        json_object_object_add(eo, "liquid_glass", json_object_new_boolean(map[i].src->liquid_glass));
        json_object_object_add(elems, map[i].key, eo);
    }
    json_object_object_add(blur, "elements", elems);
    json_object_object_add(root, "blur", blur);

    struct json_object *tb = json_object_new_object();
    json_object_object_add(tb, "cpu_temp", json_object_new_boolean(cfg->topbar_cpu_temp));
    json_object_object_add(tb, "battery_percent", json_object_new_boolean(cfg->topbar_battery_percent));
    json_object_object_add(root, "topbar", tb);

    struct json_object *di_obj = json_object_new_object();
    json_object_object_add(di_obj, "enabled", json_object_new_boolean(cfg->desktop_icons_enabled));
    json_object_object_add(di_obj, "icon_size", json_object_new_int(cfg->desktop_icon_size > 0 ? cfg->desktop_icon_size : 52));
    json_object_object_add(root, "desktop_icons", di_obj);

    struct json_object *lp_obj = json_object_new_object();
    json_object_object_add(lp_obj, "style", json_object_new_string(cfg->launchpad_style[0] ? cfg->launchpad_style : "window"));
    json_object_object_add(root, "launchpad", lp_obj);

    struct json_object *w_obj = json_object_new_object();
    json_object_object_add(w_obj, "enabled", json_object_new_boolean(cfg->widgets_enabled));
    struct json_object *w_arr = json_object_new_array();
    int wc = cfg->widgets_count;
    if (wc < 0) wc = 0;
    if (wc > MAX_DESKTOP_WIDGETS) wc = MAX_DESKTOP_WIDGETS;
    for (int i = 0; i < wc; i++) {
        struct json_object *it = json_object_new_object();
        json_object_object_add(it, "type", json_object_new_string(cfg->widgets[i].type));
        json_object_object_add(it, "title", json_object_new_string(cfg->widgets[i].title));
        json_object_object_add(it, "command", json_object_new_string(cfg->widgets[i].command));
        json_object_object_add(it, "size", json_object_new_string(cfg->widgets[i].size[0] ? cfg->widgets[i].size : "small"));
        json_object_object_add(it, "x", json_object_new_int(cfg->widgets[i].x));
        json_object_object_add(it, "y", json_object_new_int(cfg->widgets[i].y));
        json_object_object_add(it, "interval_sec", json_object_new_int(cfg->widgets[i].interval_sec > 0 ? cfg->widgets[i].interval_sec : 10));
        json_object_object_add(it, "enabled", json_object_new_boolean(cfg->widgets[i].enabled));
        json_object_array_add(w_arr, it);
    }
    json_object_object_add(w_obj, "items", w_arr);
    json_object_object_add(root, "widgets", w_obj);

    struct json_object *pwr = json_object_new_object();
    json_object_object_add(pwr, "idle_dim_min", json_object_new_int(cfg->power_idle_dim_min));
    json_object_object_add(pwr, "idle_lock_min", json_object_new_int(cfg->power_idle_lock_min));
    json_object_object_add(pwr, "low_resources_mode", json_object_new_boolean(cfg->low_resources_mode));
    json_object_object_add(pwr, "low_resources_auto_battery", json_object_new_boolean(cfg->low_resources_auto_battery));
    json_object_object_add(pwr, "idle_suspend_min", json_object_new_int(cfg->power_idle_suspend_min));
    json_object_object_add(pwr, "low_battery_pct", json_object_new_int(cfg->power_low_battery_pct));
    json_object_object_add(pwr, "lid_action", json_object_new_string(cfg->power_lid_action[0] ? cfg->power_lid_action : "suspend"));
    json_object_object_add(pwr, "button_action", json_object_new_string(cfg->power_button_action[0] ? cfg->power_button_action : "poweroff"));
    json_object_object_add(pwr, "button_command", json_object_new_string(cfg->power_button_command));
    json_object_object_add(root, "power", pwr);

    struct json_object *disp = json_object_new_object();
    json_object_object_add(disp, "night_light", json_object_new_boolean(cfg->night_light));
    json_object_object_add(disp, "night_light_temp", json_object_new_int(cfg->night_light_temp >= 1700 && cfg->night_light_temp <= 6500 ? cfg->night_light_temp : 3500));
    json_object_object_add(disp, "ui_scale", json_object_new_double(cfg->ui_scale >= 0.5 && cfg->ui_scale <= 3.0 ? cfg->ui_scale : 1.0));
    json_object_object_add(root, "display", disp);

    struct json_object *shortcuts_arr = json_object_new_array();
    for (int i = 0; i < cfg->custom_shortcuts_count; i++) {
        struct json_object *item = json_object_new_object();
        json_object_object_add(item, "name", json_object_new_string(cfg->custom_shortcuts[i].name));
        json_object_object_add(item, "combo", json_object_new_string(cfg->custom_shortcuts[i].combo));
        json_object_object_add(item, "command", json_object_new_string(cfg->custom_shortcuts[i].command));
        json_object_array_add(shortcuts_arr, item);
    }
    json_object_object_add(root, "custom_shortcuts", shortcuts_arr);

    int ret = json_object_to_file_ext(path, root, JSON_C_TO_STRING_PRETTY);
    json_object_put(root);
    return ret == 0;
}

const char *config_get_state_path(void) {
    static char path[512];
    const char *home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : "/tmp";
    }
    snprintf(path, sizeof(path), "%s/.config/aurade/state.json", home);
    return path;
}

void session_state_load(aurade_session_state_t *st) {
    if (!st) return;
    st->volume = 0.30;
    st->volume_muted = false;
    st->brightness = 0.60;
    st->sink_count = 0;

    const char *path = config_get_state_path();
    struct json_object *root = json_object_from_file(path);
    if (!root) return;

    struct json_object *val = NULL;
    if (json_object_object_get_ex(root, "volume", &val)) {
        double v = json_object_get_double(val);
        if (v >= 0.01 && v <= 1.0) st->volume = v;
    }
    if (json_object_object_get_ex(root, "volume_muted", &val)) {
        st->volume_muted = json_object_get_boolean(val);
    }
    if (json_object_object_get_ex(root, "brightness", &val)) {
        double b = json_object_get_double(val);
        if (b >= 0.01 && b <= 1.0) st->brightness = b;
    }

    struct json_object *sinks_obj = NULL;
    if (json_object_object_get_ex(root, "sinks", &sinks_obj) &&
        json_object_get_type(sinks_obj) == json_type_object) {
        json_object_object_foreach(sinks_obj, key, sink_val) {
            if (st->sink_count >= 32) break;
            if (!key || !*key) continue;
            strncpy(st->sinks[st->sink_count].name, key, sizeof(st->sinks[st->sink_count].name) - 1);
            if (json_object_get_type(sink_val) == json_type_double || json_object_get_type(sink_val) == json_type_int) {
                double sv = json_object_get_double(sink_val);
                if (sv < 0.01) sv = 0.01;
                if (sv > 1.0) sv = 1.0;
                st->sinks[st->sink_count].volume = sv;
                st->sinks[st->sink_count].muted = false;
                st->sink_count++;
            } else if (json_object_get_type(sink_val) == json_type_object) {
                struct json_object *sv_obj = NULL;
                double sv = 0.30;
                bool sm = false;
                if (json_object_object_get_ex(sink_val, "volume", &sv_obj)) {
                    sv = json_object_get_double(sv_obj);
                }
                if (json_object_object_get_ex(sink_val, "muted", &sv_obj)) {
                    sm = json_object_get_boolean(sv_obj);
                }
                if (sv < 0.01) sv = 0.01;
                if (sv > 1.0) sv = 1.0;
                st->sinks[st->sink_count].volume = sv;
                st->sinks[st->sink_count].muted = sm;
                st->sink_count++;
            }
        }
    }

    json_object_put(root);
}

void session_state_save(const aurade_session_state_t *st) {
    if (!st) return;
    const char *path = config_get_state_path();
    ensure_parent_dir(path);

    struct json_object *root = json_object_new_object();
    json_object_object_add(root, "volume", json_object_new_double(st->volume));
    json_object_object_add(root, "volume_muted", json_object_new_boolean(st->volume_muted));
    json_object_object_add(root, "brightness", json_object_new_double(st->brightness));

    struct json_object *sinks_obj = json_object_new_object();
    for (int i = 0; i < st->sink_count; i++) {
        struct json_object *s_entry = json_object_new_object();
        json_object_object_add(s_entry, "volume", json_object_new_double(st->sinks[i].volume));
        json_object_object_add(s_entry, "muted", json_object_new_boolean(st->sinks[i].muted));
        json_object_object_add(sinks_obj, st->sinks[i].name, s_entry);
    }
    json_object_object_add(root, "sinks", sinks_obj);

    char tmp_path[540];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", path);
    if (json_object_to_file_ext(tmp_path, root, JSON_C_TO_STRING_PRETTY) == 0) {
        rename(tmp_path, path);
    }
    json_object_put(root);
}

double session_state_get_sink_volume(const aurade_session_state_t *st, const char *sink_name, double fallback) {
    if (!st || !sink_name || !*sink_name) return fallback;
    for (int i = 0; i < st->sink_count; i++) {
        if (strcmp(st->sinks[i].name, sink_name) == 0) {
            return st->sinks[i].volume;
        }
    }
    return fallback;
}

void session_state_set_sink_volume(aurade_session_state_t *st, const char *sink_name, double volume, bool muted) {
    if (!st) return;
    if (volume < 0.01) volume = 0.01;
    if (volume > 1.0) volume = 1.0;
    st->volume = volume;
    st->volume_muted = muted;

    if (sink_name && *sink_name) {
        int found = -1;
        for (int i = 0; i < st->sink_count; i++) {
            if (strcmp(st->sinks[i].name, sink_name) == 0) {
                found = i;
                break;
            }
        }
        if (found >= 0) {
            st->sinks[found].volume = volume;
            st->sinks[found].muted = muted;
        } else if (st->sink_count < 32) {
            strncpy(st->sinks[st->sink_count].name, sink_name, sizeof(st->sinks[st->sink_count].name) - 1);
            st->sinks[st->sink_count].volume = volume;
            st->sinks[st->sink_count].muted = muted;
            st->sink_count++;
        }
    }
    session_state_save(st);
}

void session_state_set_brightness(aurade_session_state_t *st, double brightness) {
    if (!st) return;
    if (brightness < 0.01) brightness = 0.01;
    if (brightness > 1.0) brightness = 1.0;
    st->brightness = brightness;
    session_state_save(st);
}

