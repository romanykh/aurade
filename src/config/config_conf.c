#include "config.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

// ---------------------------------------------------------------------------
// Helpers: trimming, hex-safe comment detection, path expansion, CSV split
// ---------------------------------------------------------------------------

static bool is_hex_digit(char c) {
    return (c >= '0' && c <= '9') ||
           (c >= 'a' && c <= 'f') ||
           (c >= 'A' && c <= 'F');
}

static bool is_hex_color_at(const char *s) {
    if (!s || s[0] != '#') return false;
    int n = 0;
    while (is_hex_digit(s[1 + n]) && n < 10) n++;
    if (n != 3 && n != 6 && n != 8) return false;
    char next = s[1 + n];
    return next == '\0' || isspace((unsigned char)next) || next == ',' || next == ';' || next == '"';
}

/* Returns pointer to the start of a '#' comment in `line` (or NULL).
 * Safely ignores '#' inside double quotes and hex colours like #007AFF. */
static const char *find_comment_start(const char *line) {
    bool in_quotes = false;
    for (size_t i = 0; line[i]; i++) {
        char c = line[i];
        if (c == '"' && (i == 0 || line[i - 1] != '\\')) {
            in_quotes = !in_quotes;
        } else if (c == '#' && !in_quotes) {
            if (i == 0) return line;
            if (isspace((unsigned char)line[i - 1]) && !is_hex_color_at(line + i)) {
                return line + i;
            }
        }
    }
    return NULL;
}

static void trim_inplace(char *s) {
    if (!s) return;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) s[--len] = '\0';
}

static void unquote_inplace(char *s) {
    trim_inplace(s);
    size_t len = strlen(s);
    if (len >= 2 && ((s[0] == '"' && s[len - 1] == '"') || (s[0] == '\'' && s[len - 1] == '\''))) {
        memmove(s, s + 1, len - 2);
        s[len - 2] = '\0';
    }
}

static void expand_tilde(const char *in, char *out, size_t cap) {
    if (!in || !*in) { out[0] = '\0'; return; }
    if (in[0] == '~' && (in[1] == '/' || in[1] == '\0')) {
        const char *home = getenv("HOME");
        if (home && *home) {
            snprintf(out, cap, "%s%s", home, in + 1);
            return;
        }
    }
    snprintf(out, cap, "%s", in);
}

/* Split comma-separated fields into up to `max_parts` trimmed pieces. */
static int split_csv(char *src, char **parts, int max_parts) {
    int n = 0;
    char *p = src;
    while (n < max_parts) {
        parts[n++] = p;
        char *comma = strchr(p, ',');
        if (!comma) break;
        *comma = '\0';
        p = comma + 1;
    }
    for (int i = 0; i < n; i++) {
        unquote_inplace(parts[i]);
    }
    return n;
}

static bool parse_bool_loose(const char *v, bool fallback) {
    if (!v || !*v) return fallback;
    if (!strcasecmp(v, "true") || !strcasecmp(v, "on") || !strcasecmp(v, "yes") || !strcmp(v, "1")) return true;
    if (!strcasecmp(v, "false") || !strcasecmp(v, "off") || !strcasecmp(v, "no") || !strcmp(v, "0")) return false;
    return fallback;
}

static void build_section_prefix(char stack[4][48], int depth, char *out, size_t cap) {
    out[0] = '\0';
    for (int i = 0; i < depth; i++) {
        if (i > 0) strncat(out, ".", cap - strlen(out) - 1);
        strncat(out, stack[i], cap - strlen(out) - 1);
    }
}

// ---------------------------------------------------------------------------
// Loader: Hyprland-style `section { key = value }` + `source = ...`
// ---------------------------------------------------------------------------

typedef struct {
    bool cleared_pins;
    bool cleared_binds;
    bool cleared_rules;
    bool cleared_widgets;
} conf_load_state_t;

static bool load_conf_recursive(aurade_config_t *cfg, const char *path,
                                conf_load_state_t *st, int depth) {
    if (!cfg || !path || depth > 8) return false;

    FILE *f = fopen(path, "r");
    if (!f) return false;

    char sec_stack[4][48];
    int sec_depth = 0;

    char raw[1024];
    while (fgets(raw, sizeof(raw), f)) {
        char line[1024];
        const char *cmt = find_comment_start(raw);
        if (cmt) {
            size_t n = (size_t)(cmt - raw);
            if (n >= sizeof(line)) n = sizeof(line) - 1;
            memcpy(line, raw, n);
            line[n] = '\0';
        } else {
            snprintf(line, sizeof(line), "%s", raw);
        }
        trim_inplace(line);
        if (!line[0]) continue;

        // Closing brace
        if (strcmp(line, "}") == 0) {
            if (sec_depth > 0) sec_depth--;
            continue;
        }

        // Opening section: `section {`
        size_t len = strlen(line);
        if (line[len - 1] == '{') {
            line[len - 1] = '\0';
            trim_inplace(line);
            if (line[0] && sec_depth < 4) {
                snprintf(sec_stack[sec_depth], sizeof(sec_stack[sec_depth]), "%s", line);
                sec_depth++;
            }
            continue;
        }

        // Key = Value
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq = '\0';
        char key[128], val[768];
        snprintf(key, sizeof(key), "%s", line);
        snprintf(val, sizeof(val), "%s", eq + 1);
        trim_inplace(key);
        unquote_inplace(val);
        if (!key[0]) continue;

        // 1. `source = path`
        if (strcasecmp(key, "source") == 0) {
            char inc_path[512];
            expand_tilde(val, inc_path, sizeof(inc_path));
            if (inc_path[0]) {
                load_conf_recursive(cfg, inc_path, st, depth + 1);
            }
            continue;
        }

        // 2. Repeatable list directives
        if (strcasecmp(key, "pin") == 0) {
            if (!st->cleared_pins) {
                cfg->dock_pinned_count = 0;
                st->cleared_pins = true;
            }
            if (val[0] && strcasecmp(val, "none") != 0 && cfg->dock_pinned_count < 24) {
                char buf[512];
                snprintf(buf, sizeof(buf), "%s", val);
                char *parts[2] = {0};
                int np = split_csv(buf, parts, 2);
                if (np >= 1 && parts[0][0]) {
                    int idx = cfg->dock_pinned_count++;
                    snprintf(cfg->dock_pinned[idx].name, sizeof(cfg->dock_pinned[idx].name), "%s", parts[0]);
                    snprintf(cfg->dock_pinned[idx].exec, sizeof(cfg->dock_pinned[idx].exec), "%s", np >= 2 ? parts[1] : "");
                }
            }
            continue;
        }

        if (strcasecmp(key, "bind") == 0) {
            if (!st->cleared_binds) {
                cfg->custom_shortcuts_count = 0;
                st->cleared_binds = true;
            }
            if (val[0] && strcasecmp(val, "none") != 0 && cfg->custom_shortcuts_count < MAX_CUSTOM_SHORTCUTS) {
                char buf[512];
                snprintf(buf, sizeof(buf), "%s", val);
                char *parts[3] = {0};
                int np = split_csv(buf, parts, 3);
                if (np == 2 && parts[0][0] && parts[1][0]) {
                    int idx = cfg->custom_shortcuts_count++;
                    snprintf(cfg->custom_shortcuts[idx].combo, sizeof(cfg->custom_shortcuts[idx].combo), "%s", parts[0]);
                    snprintf(cfg->custom_shortcuts[idx].name, sizeof(cfg->custom_shortcuts[idx].name), "%s", parts[1]);
                    snprintf(cfg->custom_shortcuts[idx].command, sizeof(cfg->custom_shortcuts[idx].command), "%s", parts[1]);
                } else if (np >= 3 && parts[0][0] && parts[2][0]) {
                    int idx = cfg->custom_shortcuts_count++;
                    snprintf(cfg->custom_shortcuts[idx].combo, sizeof(cfg->custom_shortcuts[idx].combo), "%s", parts[0]);
                    snprintf(cfg->custom_shortcuts[idx].name, sizeof(cfg->custom_shortcuts[idx].name), "%s", parts[1][0] ? parts[1] : parts[2]);
                    snprintf(cfg->custom_shortcuts[idx].command, sizeof(cfg->custom_shortcuts[idx].command), "%s", parts[2]);
                }
            }
            continue;
        }

        if (strcasecmp(key, "windowrule") == 0) {
            if (!st->cleared_rules) {
                cfg->window_rules_count = 0;
                st->cleared_rules = true;
            }
            if (val[0] && strcasecmp(val, "none") != 0 && cfg->window_rules_count < 64) {
                char buf[512];
                snprintf(buf, sizeof(buf), "%s", val);
                char *parts[3] = {0};
                int np = split_csv(buf, parts, 3);
                if (np == 2 && parts[0][0]) {
                    double op = atof(parts[1]);
                    if (op < 0.1) op = 0.1;
                    if (op > 1.0) op = 1.0;
                    int idx = cfg->window_rules_count++;
                    snprintf(cfg->window_rules[idx].app_id, sizeof(cfg->window_rules[idx].app_id), "%s", parts[0]);
                    cfg->window_rules[idx].title[0] = '\0';
                    cfg->window_rules[idx].opacity = op;
                } else if (np >= 3 && parts[0][0]) {
                    double op = atof(parts[2]);
                    if (op < 0.1) op = 0.1;
                    if (op > 1.0) op = 1.0;
                    int idx = cfg->window_rules_count++;
                    snprintf(cfg->window_rules[idx].app_id, sizeof(cfg->window_rules[idx].app_id), "%s", parts[0]);
                    snprintf(cfg->window_rules[idx].title, sizeof(cfg->window_rules[idx].title), "%s", parts[1]);
                    cfg->window_rules[idx].opacity = op;
                }
            }
            continue;
        }

        if (strcasecmp(key, "widget") == 0) {
            if (!st->cleared_widgets) {
                cfg->widgets_count = 0;
                st->cleared_widgets = true;
            }
            if (val[0] && strcasecmp(val, "none") != 0 && cfg->widgets_count < MAX_DESKTOP_WIDGETS) {
                char buf[512];
                snprintf(buf, sizeof(buf), "%s", val);
                char *parts[8] = {0};
                int np = split_csv(buf, parts, 8);
                if (np >= 4 && parts[0][0]) {
                    int idx = cfg->widgets_count++;
                    memset(&cfg->widgets[idx], 0, sizeof(cfg->widgets[idx]));
                    snprintf(cfg->widgets[idx].type, sizeof(cfg->widgets[idx].type), "%s", parts[0]);
                    snprintf(cfg->widgets[idx].size, sizeof(cfg->widgets[idx].size), "%s",
                             (parts[1][0] && strcmp(parts[1], "medium") == 0) ? "medium" : "small");
                    cfg->widgets[idx].x = atoi(parts[2]);
                    cfg->widgets[idx].y = atoi(parts[3]);
                    cfg->widgets[idx].enabled = (np >= 5) ? parse_bool_loose(parts[4], true) : true;
                    if (np >= 6) snprintf(cfg->widgets[idx].title, sizeof(cfg->widgets[idx].title), "%s", parts[5]);
                    if (np >= 7) snprintf(cfg->widgets[idx].command, sizeof(cfg->widgets[idx].command), "%s", parts[6]);
                    cfg->widgets[idx].interval_sec = (np >= 8 && atoi(parts[7]) > 0) ? atoi(parts[7]) : 5;
                }
            }
            continue;
        }

        // 3. Regular scalar key via dotted key name
        char full_key[192];
        if (sec_depth > 0 && !strchr(key, '.')) {
            char prefix[144];
            build_section_prefix(sec_stack, sec_depth, prefix, sizeof(prefix));
            snprintf(full_key, sizeof(full_key), "%s.%s", prefix, key);
        } else {
            snprintf(full_key, sizeof(full_key), "%s", key);
        }

        char err[128] = {0};
        if (!config_set_by_key(cfg, full_key, val, err, sizeof(err))) {
            // Friendly alias: `physics { stiffness = ... }` -> `gesture.spring.*`
            if (strncmp(full_key, "physics.", 8) == 0) {
                char alt[192];
                snprintf(alt, sizeof(alt), "gesture.spring.%s", full_key + 8);
                if (!config_set_by_key(cfg, alt, val, err, sizeof(err))) {
                    snprintf(alt, sizeof(alt), "gesture.%s", full_key + 8);
                    config_set_by_key(cfg, alt, val, err, sizeof(err));
                }
            }
        }
    }

    fclose(f);
    return true;
}

bool config_load_conf(aurade_config_t *cfg, const char *path) {
    if (!cfg || !path) return false;
    conf_load_state_t st = {0};
    if (!load_conf_recursive(cfg, path, &st, 0)) return false;
    // Keep legacy window_opacity synced with glass_windows.opacity
    cfg->window_opacity = cfg->glass_windows.opacity;
    return true;
}

// ---------------------------------------------------------------------------
// Fresh template writer (beginner-friendly, clearly commented)
// ---------------------------------------------------------------------------

static void write_pins(FILE *f, const aurade_config_t *cfg) {
    for (int i = 0; i < cfg->dock_pinned_count; i++) {
        if (cfg->dock_pinned[i].exec[0]) {
            fprintf(f, "    pin = %s, %s\n", cfg->dock_pinned[i].name, cfg->dock_pinned[i].exec);
        } else {
            fprintf(f, "    pin = %s\n", cfg->dock_pinned[i].name);
        }
    }
}

static void write_widgets(FILE *f, const aurade_config_t *cfg) {
    for (int i = 0; i < cfg->widgets_count; i++) {
        const char *en = cfg->widgets[i].enabled ? "true" : "false";
        if (cfg->widgets[i].title[0] || cfg->widgets[i].command[0]) {
            fprintf(f, "    widget = %s, %s, %d, %d, %s, %s, %s, %d\n",
                    cfg->widgets[i].type, cfg->widgets[i].size,
                    cfg->widgets[i].x, cfg->widgets[i].y, en,
                    cfg->widgets[i].title, cfg->widgets[i].command,
                    cfg->widgets[i].interval_sec > 0 ? cfg->widgets[i].interval_sec : 5);
        } else {
            fprintf(f, "    widget = %s, %s, %d, %d, %s\n",
                    cfg->widgets[i].type, cfg->widgets[i].size,
                    cfg->widgets[i].x, cfg->widgets[i].y, en);
        }
    }
}

static void write_binds(FILE *f, const aurade_config_t *cfg) {
    for (int i = 0; i < cfg->custom_shortcuts_count; i++) {
        fprintf(f, "    bind = %s, %s, %s\n",
                cfg->custom_shortcuts[i].combo,
                cfg->custom_shortcuts[i].name,
                cfg->custom_shortcuts[i].command);
    }
}

static void write_windowrules(FILE *f, const aurade_config_t *cfg) {
    for (int i = 0; i < cfg->window_rules_count; i++) {
        if (cfg->window_rules[i].title[0]) {
            fprintf(f, "    windowrule = %s, %s, %.2f\n",
                    cfg->window_rules[i].app_id,
                    cfg->window_rules[i].title,
                    cfg->window_rules[i].opacity);
        } else {
            fprintf(f, "    windowrule = %s, %.2f\n",
                    cfg->window_rules[i].app_id,
                    cfg->window_rules[i].opacity);
        }
    }
}

static void write_glass_block(FILE *f, const char *name, glass_element_t g) {
    fprintf(f, "    %s {\n", name);
    fprintf(f, "        opacity = %.2f\n", g.opacity);
    fprintf(f, "        blur = %.2f\n", g.blur);
    fprintf(f, "        liquid_glass = %s\n", g.liquid_glass ? "true" : "false");
    fprintf(f, "    }\n");
}

static bool write_fresh_conf(const aurade_config_t *cfg, const char *tmp_path) {
    FILE *f = fopen(tmp_path, "w");
    if (!f) return false;

    char act[256];
    fprintf(f,
        "# ==============================================================================\n"
        "#  AuraDE Configuration  (~/.config/aurade/aurade.conf)\n"
        "# ==============================================================================\n"
        "#  Як редагувати:\n"
        "#    section {\n"
        "#        key = value\n"
        "#    }\n"
        "#  - Рядки з '#' — коментарі (можна писати і в кінці рядка після пробілу).\n"
        "#  - Перемикачі: true / false (також працюють on / off, yes / no, 1 / 0).\n"
        "#  - Зберігаєш файл -> AuraDE оновлюється наживо без перезапуску!\n"
        "#  - System Settings оновлює значення прямо на місці, не видаляючи твої коментарі.\n"
        "#  - Можна підключати додаткові файли:  source = ~/.config/aurade/custom.conf\n"
        "# ==============================================================================\n\n");

    fprintf(f, "appearance {\n");
    fprintf(f, "    dark_mode = %s                    # true = темна тема, false = світла\n", cfg->dark_mode ? "true" : "false");
    fprintf(f, "    accent_color = %s            # акцентний колір (#007AFF, #34C759, #AF52DE...)\n", cfg->accent_color[0] ? cfg->accent_color : "#007AFF");
    fprintf(f, "    tinted_icons = %s                 # тонувати іконки додатків акцентним кольором\n", cfg->tinted_icons ? "true" : "false");
    fprintf(f, "    custom_css = %s                   # застосовувати власні CSS-теми з ~/.config/aurade/configs/\n", cfg->custom_css_enabled ? "true" : "false");
    fprintf(f, "    wallpaper_path = %s               # шлях до шпалер (порожньо = вбудований градієнт)\n", cfg->wallpaper_path);
    fprintf(f, "    cursor_theme = %s                 # назва теми курсора\n", cfg->cursor_theme);
    fprintf(f, "    cursor_size = %d                  # розмір курсора (16..96)\n", cfg->cursor_size > 0 ? cfg->cursor_size : 24);
    fprintf(f, "    window_opacity = %.2f             # прозорість вікон (0.10..1.00)\n", cfg->glass_windows.opacity);
    fprintf(f, "}\n\n");

    fprintf(f, "dock {\n");
    fprintf(f, "    enabled = %s\n", cfg->dock_enabled ? "true" : "false");
    fprintf(f, "    autohide = %s                     # ховати док автоматично\n", cfg->dock_autohide ? "true" : "false");
    fprintf(f, "    intellihide = %s                  # ховати док, коли його перекриває вікно\n", cfg->dock_intellihide ? "true" : "false");
    fprintf(f, "    icon_size = %d                    # розмір іконок (16..128)\n", cfg->dock_icon_size);
    fprintf(f, "    magnification = %s                # збільшення іконок при наведенні\n", cfg->dock_magnification ? "true" : "false");
    fprintf(f, "    hover_highlight = %s              # підсвічування фону іконки при наведенні\n", cfg->dock_hover_highlight ? "true" : "false");
    fprintf(f, "    max_scale = %.2f                  # макс. масштаб збільшення (1.00..2.20)\n", cfg->dock_max_scale);
    fprintf(f, "    mag_radius = %.0f                 # радіус ефекту збільшення (40..300)\n", cfg->dock_mag_radius);
    fprintf(f, "    theme = %s                        # modern | table_3d | plank\n", cfg->dock_theme[0] ? cfg->dock_theme : "modern");
    fprintf(f, "    position = %s                     # bottom | left | right\n", cfg->dock_position[0] ? cfg->dock_position : "bottom");
    fprintf(f, "    opacity = %.2f                    # прозорість доку (0.00..1.00)\n", cfg->dock_opacity);
    fprintf(f, "    # Закріплені додатки:  pin = Назва, команда\n");
    write_pins(f, cfg);
    fprintf(f, "}\n\n");

    fprintf(f, "topbar {\n");
    fprintf(f, "    cpu_temp = %s                     # показувати температуру CPU\n", cfg->topbar_cpu_temp ? "true" : "false");
    fprintf(f, "    battery_percent = %s              # показувати відсоток батареї\n", cfg->topbar_battery_percent ? "true" : "false");
    fprintf(f, "}\n\n");

    fprintf(f, "music_pill {\n");
    fprintf(f, "    enabled = %s\n", cfg->music_pill_enabled ? "true" : "false");
    fprintf(f, "    position = %s                     # topbar_center | dock_left | dock_right | disabled\n",
            cfg->music_pill_position[0] ? cfg->music_pill_position : "topbar_center");
    fprintf(f, "}\n\n");

    fprintf(f, "launchpad {\n");
    fprintf(f, "    style = %s                        # window | fullscreen\n",
            cfg->launchpad_style[0] ? cfg->launchpad_style : "window");
    fprintf(f, "}\n\n");

    fprintf(f, "desktop_icons {\n");
    fprintf(f, "    enabled = %s\n", cfg->desktop_icons_enabled ? "true" : "false");
    fprintf(f, "    size = %d                         # 24..256 px\n", cfg->desktop_icon_size);
    fprintf(f, "}\n\n");

    fprintf(f, "widgets {\n");
    fprintf(f, "    enabled = %s\n", cfg->widgets_enabled ? "true" : "false");
    fprintf(f, "    # Формат:  widget = type, size(small|medium), x, y, enabled [, title, command, interval]\n");
    write_widgets(f, cfg);
    fprintf(f, "}\n\n");

    fprintf(f, "workspaces {\n");
    fprintf(f, "    count = %d                        # кількість робочих столів (1..16)\n", cfg->num_workspaces);
    fprintf(f, "    auto_focus = %s\n", cfg->workspace_auto_focus ? "true" : "false");
    fprintf(f, "}\n\n");

    fprintf(f, "tiling {\n");
    fprintf(f, "    enabled = %s                      # динамічний тайлінг вікон\n", cfg->tiling_enabled ? "true" : "false");
    fprintf(f, "    gap = %d                          # відступ між вікнами (0..64 px)\n", cfg->tiling_gap);
    fprintf(f, "}\n\n");

    fprintf(f, "input {\n");
    fprintf(f, "    natural_scroll = %s               # природний скрол на тачпаді\n", cfg->natural_scroll ? "true" : "false");
    fprintf(f, "    mouse_natural_scroll = %s         # природний скрол на мишці\n", cfg->mouse_natural_scroll ? "true" : "false");
    fprintf(f, "    mouse_left_handed = %s            # ліворукий режим мишки\n", cfg->mouse_left_handed ? "true" : "false");
    fprintf(f, "    mouse_speed = %.2f                # швидкість мишки (-1.0..1.0)\n", cfg->mouse_speed);
    fprintf(f, "    disable_while_typing = %s         # блокувати тачпад під час набору\n", cfg->disable_while_typing ? "true" : "false");
    fprintf(f, "    smooth_wheel_scroll = %s          # плавний кінетичний скрол колеса\n", cfg->smooth_wheel_scroll ? "true" : "false");
    fprintf(f, "}\n\n");

    fprintf(f, "keyboard {\n");
    fprintf(f, "    layout = %s                       # наприклад: us,ua\n", cfg->kb_layout);
    fprintf(f, "    variant = %s\n", cfg->kb_variant);
    fprintf(f, "    model = %s\n", cfg->kb_model);
    fprintf(f, "    options = %s                      # наприклад: grp:alt_shift_toggle\n", cfg->kb_options);
    fprintf(f, "    clipboard_shortcut = %s           # меню буфера обміну\n", cfg->clipboard_shortcut);
    fprintf(f, "    sc_switch_layout = %s\n", cfg->sc_switch_layout);
    fprintf(f, "    sc_lock_screen = %s\n", cfg->sc_lock_screen);
    fprintf(f, "    sc_close_window = %s\n", cfg->sc_close_window);
    fprintf(f, "    sc_minimize_window = %s\n", cfg->sc_minimize_window);
    fprintf(f, "    sc_maximize_window = %s\n", cfg->sc_maximize_window);
    fprintf(f, "    sc_toggle_floating = %s\n", cfg->sc_toggle_floating);
    fprintf(f, "    sc_tile_left = %s\n", cfg->sc_tile_left);
    fprintf(f, "    sc_tile_right = %s\n", cfg->sc_tile_right);
    fprintf(f, "    sc_mission_control = %s\n", cfg->sc_mission_control);
    fprintf(f, "    sc_launchpad = %s\n", cfg->sc_launchpad);
    fprintf(f, "    sc_control_center = %s\n", cfg->sc_control_center);
    fprintf(f, "    sc_screenshot = %s\n", cfg->sc_screenshot);
    fprintf(f, "    sc_screenshot_region = %s\n", cfg->sc_screenshot_region);
    fprintf(f, "    sc_screen_record = %s\n", cfg->sc_screen_record);
    fprintf(f, "    sc_volume_up = %s\n", cfg->sc_volume_up);
    fprintf(f, "    sc_volume_down = %s\n", cfg->sc_volume_down);
    fprintf(f, "    sc_volume_mute = %s\n", cfg->sc_volume_mute);
    fprintf(f, "    sc_brightness_up = %s\n", cfg->sc_brightness_up);
    fprintf(f, "    sc_brightness_down = %s\n", cfg->sc_brightness_down);
    fprintf(f, "}\n\n");

    fprintf(f, "gesture {\n");
    fprintf(f, "    # Дії: mission_control | app_expose | workspace_next | workspace_prev | launchpad | show_desktop | control_center | none | custom:<cmd>\n");
    fprintf(f, "    swipe_up_3 = %s\n", action_to_string(&cfg->swipe_up_3, act, sizeof(act)));
    fprintf(f, "    swipe_down_3 = %s\n", action_to_string(&cfg->swipe_down_3, act, sizeof(act)));
    fprintf(f, "    swipe_left_3 = %s\n", action_to_string(&cfg->swipe_left_3, act, sizeof(act)));
    fprintf(f, "    swipe_right_3 = %s\n", action_to_string(&cfg->swipe_right_3, act, sizeof(act)));
    fprintf(f, "    pinch_in_3 = %s\n", action_to_string(&cfg->pinch_in_3, act, sizeof(act)));
    fprintf(f, "    pinch_out_3 = %s\n", action_to_string(&cfg->pinch_out_3, act, sizeof(act)));
    fprintf(f, "    swipe_up_4 = %s\n", action_to_string(&cfg->swipe_up_4, act, sizeof(act)));
    fprintf(f, "    swipe_down_4 = %s\n", action_to_string(&cfg->swipe_down_4, act, sizeof(act)));
    fprintf(f, "    swipe_left_4 = %s\n", action_to_string(&cfg->swipe_left_4, act, sizeof(act)));
    fprintf(f, "    swipe_right_4 = %s\n", action_to_string(&cfg->swipe_right_4, act, sizeof(act)));
    fprintf(f, "    pinch_in_4 = %s\n", action_to_string(&cfg->pinch_in_4, act, sizeof(act)));
    fprintf(f, "    pinch_out_4 = %s\n", action_to_string(&cfg->pinch_out_4, act, sizeof(act)));
    fprintf(f, "    edge_swipe_right = %s\n", action_to_string(&cfg->edge_swipe_right, act, sizeof(act)));
    fprintf(f, "    notif_center_left = %s\n", cfg->notif_center_left ? "true" : "false");
    fprintf(f, "    sensitivity = %.2f                # чутливість жестів (0.3..3.0)\n", cfg->sensitivity);
    fprintf(f, "    snap_threshold = %.2f\n", cfg->snap_threshold);
    fprintf(f, "    flick_velocity_threshold = %.0f\n", cfg->flick_velocity_threshold);
    fprintf(f, "    rubber_band_limit = %.0f\n", cfg->rubber_band_limit);
    fprintf(f, "    deadzone_px = %.1f\n", cfg->deadzone_px);
    fprintf(f, "    spring {\n");
    fprintf(f, "        stiffness = %.0f              # жорсткість/швидкість анімацій (80..600)\n", cfg->spring.stiffness);
    fprintf(f, "        damping = %.2f                # плавність/пружність (0.40..1.30)\n", cfg->spring.damping);
    fprintf(f, "        mass = %.2f                   # інерція (0.50..3.00)\n", cfg->spring.mass);
    fprintf(f, "    }\n");
    fprintf(f, "}\n\n");

    fprintf(f, "blur {\n");
    fprintf(f, "    strength = %.2f                   # 0.00..2.00\n", cfg->blur_strength);
    fprintf(f, "    radius = %d                       # 0..64\n", cfg->blur_radius);
    fprintf(f, "    passes = %d                       # 0..8\n", cfg->blur_passes);
    fprintf(f, "    saturation = %.2f\n", cfg->blur_saturation);
    fprintf(f, "    brightness = %.2f\n", cfg->blur_brightness);
    fprintf(f, "    contrast = %.2f\n", cfg->blur_contrast);
    fprintf(f, "    noise = %.3f\n", cfg->blur_noise);
    fprintf(f, "    liquid_glass = %s\n", cfg->liquid_glass ? "true" : "false");
    fprintf(f, "    glass_light = %.2f\n", cfg->glass_light);
    fprintf(f, "    glass_bezel = %.1f\n", cfg->glass_bezel);
    fprintf(f, "    glass_refraction = %.1f\n", cfg->glass_refraction);
    fprintf(f, "}\n\n");

    fprintf(f, "glass {\n");
    write_glass_block(f, "windows", cfg->glass_windows);
    write_glass_block(f, "dock", cfg->glass_dock);
    write_glass_block(f, "topbar", cfg->glass_topbar);
    write_glass_block(f, "control_center", cfg->glass_control_center);
    write_glass_block(f, "power_menu", cfg->glass_power_menu);
    write_glass_block(f, "notifications", cfg->glass_notifications);
    write_glass_block(f, "notification_center", cfg->glass_notification_center);
    write_glass_block(f, "osd", cfg->glass_osd);
    write_glass_block(f, "music_pill", cfg->glass_music_pill);
    write_glass_block(f, "lockscreen", cfg->glass_lockscreen);
    write_glass_block(f, "launchpad", cfg->glass_launchpad);
    write_glass_block(f, "workspace_overview", cfg->glass_workspace_overview);
    write_glass_block(f, "widgets", cfg->glass_widgets);
    fprintf(f, "}\n\n");

    fprintf(f, "power {\n");
    fprintf(f, "    idle_dim_min = %d                 # хвилини до затемнення екрана (0 = вимк)\n", cfg->power_idle_dim_min);
    fprintf(f, "    idle_lock_min = %d                # хвилини до блокування\n", cfg->power_idle_lock_min);
    fprintf(f, "    idle_suspend_min = %d             # хвилини до сну\n", cfg->power_idle_suspend_min);
    fprintf(f, "    low_battery_pct = %d\n", cfg->power_low_battery_pct);
    fprintf(f, "    lid_action = %s                   # suspend | lock | nothing\n",
            cfg->power_lid_action[0] ? cfg->power_lid_action : "suspend");
    fprintf(f, "    button_action = %s                # poweroff | sleep | lock | power_menu | nothing | custom\n",
            cfg->power_button_action[0] ? cfg->power_button_action : "poweroff");
    fprintf(f, "    button_command = %s               # команда для button_action = custom\n",
            cfg->power_button_command);
    fprintf(f, "    low_resources_mode = %s           # вимкнути блюр і скло для економії ресурсів\n",
            cfg->low_resources_mode ? "true" : "false");
    fprintf(f, "    low_resources_auto_battery = %s   # автоматично вмикати на батареї\n",
            cfg->low_resources_auto_battery ? "true" : "false");
    fprintf(f, "}\n\n");

    fprintf(f, "display {\n");
    fprintf(f, "    night_light = %s                  # нічне світло\n", cfg->night_light ? "true" : "false");
    fprintf(f, "    night_light_temp = %d             # температура в Кельвінах (1700..6500)\n", cfg->night_light_temp);
    fprintf(f, "    ui_scale = %.2f                   # масштаб інтерфейсу (1.0, 1.25, 1.5, 2.0)\n",
            cfg->ui_scale >= 0.5 && cfg->ui_scale <= 3.0 ? cfg->ui_scale : 1.0);
    fprintf(f, "}\n\n");

    fprintf(f, "shortcuts {\n");
    fprintf(f, "    # Кастомні хоткеї:  bind = Super+Return, Terminal, kitty\n");
    write_binds(f, cfg);
    fprintf(f, "}\n\n");

    fprintf(f, "windowrules {\n");
    fprintf(f, "    # Правила прозорості вікон:  windowrule = app_id, 0.90\n");
    write_windowrules(f, cfg);
    fprintf(f, "}\n");

    fclose(f);
    return true;
}

// ---------------------------------------------------------------------------
// In-place comment-preserving patcher when saving over an existing aurade.conf
// ---------------------------------------------------------------------------

typedef struct {
    char keys[256][96];
    int count;
} key_set_t;

static bool key_set_has(const key_set_t *s, const char *k) {
    for (int i = 0; i < s->count; i++) {
        if (strcmp(s->keys[i], k) == 0) return true;
    }
    return false;
}

static void key_set_add(key_set_t *s, const char *k) {
    if (s->count >= 256 || key_set_has(s, k)) return;
    snprintf(s->keys[s->count++], sizeof(s->keys[0]), "%s", k);
}

typedef struct {
    FILE *out;
    const char *prefix;
    const key_set_t *seen;
    key_set_t *added;
    int indent;
} emit_missing_ctx_t;

static void emit_missing_cb(const char *key, const char *value, const char *type, void *ud) {
    (void)type;
    emit_missing_ctx_t *ctx = ud;
    size_t plen = strlen(ctx->prefix);
    if (strncmp(key, ctx->prefix, plen) != 0 || key[plen] != '.') return;
    const char *sub = key + plen + 1;
    if (strchr(sub, '.')) return; // belongs to a deeper nested block
    if (key_set_has(ctx->seen, key)) return;
    // Skip legacy duplicate blur.* booleans (superseded by glass.*)
    if (strcmp(ctx->prefix, "blur") == 0 &&
        (strcmp(sub, "dock") == 0 || strcmp(sub, "control_center") == 0 ||
         strcmp(sub, "power_menu") == 0 || strcmp(sub, "notifications") == 0 ||
         strcmp(sub, "lockscreen") == 0 || strcmp(sub, "topbar") == 0 ||
         strcmp(sub, "launchpad") == 0 || strcmp(sub, "workspace_overview") == 0 ||
         strcmp(sub, "windows") == 0)) {
        return;
    }
    for (int i = 0; i < ctx->indent; i++) fputc(' ', ctx->out);
    fprintf(ctx->out, "%s = %s\n", sub, value);
    key_set_add(ctx->added, key);
}

static bool patch_existing_conf(const aurade_config_t *cfg, const char *path, const char *tmp_path) {
    FILE *in = fopen(path, "r");
    if (!in) return write_fresh_conf(cfg, tmp_path);

    FILE *out = fopen(tmp_path, "w");
    if (!out) { fclose(in); return false; }

    char sec_stack[4][48];
    int sec_depth = 0;
    key_set_t seen = {0};

    bool emitted_pins = false, skipping_pins = false;
    bool emitted_binds = false, skipping_binds = false;
    bool emitted_rules = false, skipping_rules = false;
    bool emitted_widgets = false, skipping_widgets = false;

    char raw[1024];
    while (fgets(raw, sizeof(raw), in)) {
        size_t rlen = strlen(raw);
        while (rlen > 0 && (raw[rlen - 1] == '\n' || raw[rlen - 1] == '\r')) raw[--rlen] = '\0';

        // Capture leading indentation
        size_t indent_len = 0;
        while (raw[indent_len] == ' ' || raw[indent_len] == '\t') indent_len++;

        // Split code part vs inline comment
        const char *cmt = find_comment_start(raw);
        char code[1024];
        char comment_part[512] = "";
        if (cmt) {
            size_t cn = (size_t)(cmt - raw);
            if (cn >= sizeof(code)) cn = sizeof(code) - 1;
            memcpy(code, raw, cn);
            code[cn] = '\0';
            snprintf(comment_part, sizeof(comment_part), "%s", cmt);
        } else {
            snprintf(code, sizeof(code), "%s", raw);
        }

        char trimmed[1024];
        snprintf(trimmed, sizeof(trimmed), "%s", code);
        trim_inplace(trimmed);

        // Pure comment or blank line: keep verbatim!
        if (!trimmed[0]) {
            skipping_pins = skipping_binds = skipping_rules = skipping_widgets = false;
            fprintf(out, "%s\n", raw);
            continue;
        }

        // Closing brace `}`
        if (strcmp(trimmed, "}") == 0) {
            skipping_pins = skipping_binds = skipping_rules = skipping_widgets = false;
            if (sec_depth > 0) {
                char prefix[144];
                build_section_prefix(sec_stack, sec_depth, prefix, sizeof(prefix));

                // Emit any new scalar keys belonging to this section that weren't in the file yet
                emit_missing_ctx_t mctx = {
                    .out = out, .prefix = prefix, .seen = &seen, .added = &seen,
                    .indent = sec_depth * 4
                };
                config_list_keys(cfg, emit_missing_cb, &mctx);

                // Emit list items if this is their home section and they weren't emitted yet
                if (strcmp(prefix, "dock") == 0 && !emitted_pins) {
                    write_pins(out, cfg);
                    emitted_pins = true;
                } else if (strcmp(prefix, "widgets") == 0 && !emitted_widgets) {
                    write_widgets(out, cfg);
                    emitted_widgets = true;
                } else if (strcmp(prefix, "shortcuts") == 0 && !emitted_binds) {
                    write_binds(out, cfg);
                    emitted_binds = true;
                } else if (strcmp(prefix, "windowrules") == 0 && !emitted_rules) {
                    write_windowrules(out, cfg);
                    emitted_rules = true;
                }
                sec_depth--;
            }
            fprintf(out, "%s\n", raw);
            continue;
        }

        // Opening section `name {`
        size_t tlen = strlen(trimmed);
        if (trimmed[tlen - 1] == '{') {
            skipping_pins = skipping_binds = skipping_rules = skipping_widgets = false;
            char sname[64];
            snprintf(sname, sizeof(sname), "%.*s", (int)(tlen - 1), trimmed);
            trim_inplace(sname);
            if (sname[0] && sec_depth < 4) {
                snprintf(sec_stack[sec_depth], sizeof(sec_stack[sec_depth]), "%s", sname);
                sec_depth++;
            }
            fprintf(out, "%s\n", raw);
            continue;
        }

        // Key = Value line
        char *eq = strchr(trimmed, '=');
        if (!eq) {
            fprintf(out, "%s\n", raw);
            continue;
        }
        *eq = '\0';
        char key[128];
        snprintf(key, sizeof(key), "%s", trimmed);
        trim_inplace(key);

        // Repeatable list directives: replace block in-place cleanly
        if (strcasecmp(key, "pin") == 0) {
            if (!emitted_pins) { write_pins(out, cfg); emitted_pins = true; }
            skipping_pins = true;
            continue;
        }
        if (strcasecmp(key, "widget") == 0) {
            if (!emitted_widgets) { write_widgets(out, cfg); emitted_widgets = true; }
            skipping_widgets = true;
            continue;
        }
        if (strcasecmp(key, "bind") == 0) {
            if (!emitted_binds) { write_binds(out, cfg); emitted_binds = true; }
            skipping_binds = true;
            continue;
        }
        if (strcasecmp(key, "windowrule") == 0) {
            if (!emitted_rules) { write_windowrules(out, cfg); emitted_rules = true; }
            skipping_rules = true;
            continue;
        }
        (void)skipping_pins; (void)skipping_binds; (void)skipping_rules; (void)skipping_widgets;

        // `source = ...` or other directives: keep verbatim!
        if (strcasecmp(key, "source") == 0) {
            fprintf(out, "%s\n", raw);
            continue;
        }

        // Resolve full dotted key
        char full_key[192];
        if (sec_depth > 0 && !strchr(key, '.')) {
            char prefix[144];
            build_section_prefix(sec_stack, sec_depth, prefix, sizeof(prefix));
            snprintf(full_key, sizeof(full_key), "%s.%s", prefix, key);
        } else {
            snprintf(full_key, sizeof(full_key), "%s", key);
        }

        char new_val[512];
        if (config_get_by_key(cfg, full_key, new_val, sizeof(new_val))) {
            key_set_add(&seen, full_key);
            // Preserve exact leading indentation and any inline `# comment`!
            if (comment_part[0]) {
                fprintf(out, "%.*s%s = %s  %s\n",
                        (int)indent_len, raw, key, new_val, comment_part);
            } else {
                fprintf(out, "%.*s%s = %s\n",
                        (int)indent_len, raw, key, new_val);
            }
        } else {
            // Unknown/custom user key: preserve verbatim!
            fprintf(out, "%s\n", raw);
        }
    }

    // If any list had items but its section wasn't present in the file, append it
    if (!emitted_pins && cfg->dock_pinned_count > 0) {
        fprintf(out, "\ndock {\n"); write_pins(out, cfg); fprintf(out, "}\n");
    }
    if (!emitted_widgets && cfg->widgets_count > 0) {
        fprintf(out, "\nwidgets {\n"); write_widgets(out, cfg); fprintf(out, "}\n");
    }
    if (!emitted_binds && cfg->custom_shortcuts_count > 0) {
        fprintf(out, "\nshortcuts {\n"); write_binds(out, cfg); fprintf(out, "}\n");
    }
    if (!emitted_rules && cfg->window_rules_count > 0) {
        fprintf(out, "\nwindowrules {\n"); write_windowrules(out, cfg); fprintf(out, "}\n");
    }

    fclose(in);
    fclose(out);
    return true;
}

bool config_save_conf(const aurade_config_t *cfg, const char *path) {
    if (!cfg || !path) return false;

    // Ensure ~/.config/aurade directory exists
    const char *home = getenv("HOME");
    if (home && *home) {
        char dir[512];
        snprintf(dir, sizeof(dir), "%s/.config", home);
        mkdir(dir, 0755);
        snprintf(dir, sizeof(dir), "%s/.config/aurade", home);
        mkdir(dir, 0755);
    }

    char tmp_path[600];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d", path, (int)getpid());

    bool ok;
    if (access(path, F_OK) == 0) {
        ok = patch_existing_conf(cfg, path, tmp_path);
    } else {
        ok = write_fresh_conf(cfg, tmp_path);
    }
    if (!ok) {
        unlink(tmp_path);
        return false;
    }
    if (rename(tmp_path, path) != 0) {
        unlink(tmp_path);
        return false;
    }
    return true;
}
