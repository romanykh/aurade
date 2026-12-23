/*
 * AuraDE Control Center — a modular glass drawer.
 *
 * Layout follows the modular grid a modular grid: a 2×2
 * connectivity group and a Focus tile on the first row, full-width Display and
 * Sound sliders, a dynamic Now Playing tile, and three quiet shortcuts at the
 * bottom. The material adapts to the system appearance (light / dark glass),
 * every interactive region has hover and press feedback, and the drawer scales
 * and fades with the gesture progress instead of sliding as a rigid rectangle.
 */
#include "control_center.h"
#include "topbar.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <json-c/json.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <wayland-server-core.h>
#include <sys/eventfd.h>
#include <dirent.h>
#include <fcntl.h>
#include <gio/gio.h>
#include <time.h>

// ---------------------------------------------------------------------------
// Geometry
// ---------------------------------------------------------------------------

#define CC_WIDTH 340.0
#define CC_PAD 14.0
#define CC_RADIUS 24.0
#define CC_GAP 8.0
#define CC_SHADOW_PAD 24.0

#define CC_CONTENT_W (CC_WIDTH - 2.0 * CC_PAD)
#define CC_COL_W ((CC_CONTENT_W - CC_GAP) / 2.0)
#define CC_CARD_RADIUS 16.0
#define CC_FOOT_RADIUS 13.0

// Gap between the menu bar and the top of the panel, and from the screen edge.
#define CC_MARGIN_TOP 10.0
#define CC_MARGIN_RIGHT 10.0

// Maximum height allocated for the scene buffer to accommodate subpages
#define CC_MAX_PANEL_H 640.0

#define CC_FONT "Inter, Adwaita Sans, sans-serif"

#define CC_NP_INTERVAL 2000

// ---------------------------------------------------------------------------
// Colours
// ---------------------------------------------------------------------------

typedef struct {
    double r, g, b, a;
} cc_color_t;

typedef struct {
    cc_color_t panel_top, panel_bottom, border, highlight;
    cc_color_t card, card_hover, card_pressed, card_border;
    cc_color_t overlay;
    cc_color_t text, text_dim, text_faint, divider;
    cc_color_t track;
    cc_color_t fill, fill_text, fill_muted, badge_off, badge_off_glyph;
    cc_color_t accent, accent_blue, focus_top, focus_bottom;
    bool dark;
    double shadow;
} cc_theme_t;

typedef enum {
    CC_ICON_WIFI,
    CC_ICON_BLUETOOTH,
    CC_ICON_HOTSPOT,
    CC_ICON_MOON,
    CC_ICON_DND,
    CC_ICON_SUN,
    CC_ICON_SPEAKER,
    CC_ICON_AURA_CONNECT,
    CC_ICON_SCREEN_KEYBOARD,
    CC_ICON_DISPLAY_BADGE,
    CC_ICON_AIRPLAY_AUDIO,
    CC_ICON_USER_PROFILE,
    CC_ICON_ACCESSIBILITY,
    CC_ICON_GEAR,
    CC_ICON_SLIDERS,
    CC_ICON_NOTE,
    CC_ICON_PLAY,
    CC_ICON_PAUSE,
    CC_ICON_PREV,
    CC_ICON_NEXT,
    CC_ICON_AIRDROP = CC_ICON_HOTSPOT,
    CC_ICON_KBD_BRIGHTNESS = CC_ICON_AURA_CONNECT,
    CC_ICON_SCREEN_MIRROR = CC_ICON_SCREEN_KEYBOARD,
} cc_icon_kind_t;

static cc_color_t cc_rgba(double r, double g, double b, double a) {
    cc_color_t c = {r, g, b, a};
    return c;
}

static cc_color_t cc_fade(cc_color_t c, double k) {
    c.a *= k;
    return c;
}

static inline NVGcolor cc_nvg(cc_color_t c) {
    return nvgRGBAf((float)c.r, (float)c.g, (float)c.b, (float)c.a);
}

/* "#RRGGBB" (or "#RGB") -> components in [0,1]. */
static bool cc_hex_color(const char *text, double *r, double *g, double *b) {
    if (!text || text[0] != '#') return false;
    unsigned int v = 0;
    size_t len = strlen(text);
    if (len == 7) {
        if (sscanf(text + 1, "%6x", &v) != 1) return false;
        *r = ((v >> 16) & 0xFF) / 255.0;
        *g = ((v >> 8) & 0xFF) / 255.0;
        *b = (v & 0xFF) / 255.0;
        return true;
    }
    if (len == 4) {
        if (sscanf(text + 1, "%3x", &v) != 1) return false;
        *r = (((v >> 8) & 0xF) * 17) / 255.0;
        *g = (((v >> 4) & 0xF) * 17) / 255.0;
        *b = ((v & 0xF) * 17) / 255.0;
        return true;
    }
    return false;
}

static cc_theme_t cc_theme(bool dark, const char *accent) {
    cc_theme_t t = {0};
    double ar = 0.04, ag = 0.52, ab = 1.0;
    cc_hex_color(accent, &ar, &ag, &ab);
    t.accent_blue = cc_rgba(ar, ag, ab, 1.0);
    double fl_r = fmin(1.0, ar * 1.12 + 0.06);
    double fl_g = fmin(1.0, ag * 1.12 + 0.06);
    double fl_b = fmin(1.0, ab * 1.12 + 0.06);
    double fd_r = ar * 0.78;
    double fd_g = ag * 0.78;
    double fd_b = ab * 0.78;

    if (dark) {
        t.panel_top = cc_rgba(0.12, 0.14, 0.20, 0.42);
        t.panel_bottom = cc_rgba(0.06, 0.08, 0.12, 0.54);
        t.border = cc_rgba(1.0, 1.0, 1.0, 0.25);
        t.highlight = cc_rgba(1.0, 1.0, 1.0, 0.45);
        t.card = cc_rgba(1.0, 1.0, 1.0, 0.10);
        t.card_hover = cc_rgba(1.0, 1.0, 1.0, 0.18);
        t.card_pressed = cc_rgba(1.0, 1.0, 1.0, 0.06);
        t.card_border = cc_rgba(1.0, 1.0, 1.0, 0.24);
        t.overlay = cc_rgba(1.0, 1.0, 1.0, 0.10);
        t.text = cc_rgba(1.0, 1.0, 1.0, 0.98);
        t.text_dim = cc_rgba(0.88, 0.90, 0.95, 0.72);
        t.text_faint = cc_rgba(0.82, 0.84, 0.90, 0.48);
        t.divider = cc_rgba(1.0, 1.0, 1.0, 0.12);
        t.track = cc_rgba(1.0, 1.0, 1.0, 0.14);
        t.fill = cc_rgba(1.0, 1.0, 1.0, 1.0);
        t.fill_text = cc_rgba(0.10, 0.10, 0.13, 0.90);
        t.fill_muted = cc_rgba(0.82, 0.83, 0.88, 0.35);
        t.badge_off = cc_rgba(1.0, 1.0, 1.0, 0.14);
        t.badge_off_glyph = cc_rgba(1.0, 1.0, 1.0, 0.90);
        t.accent = cc_rgba(ar, ag, ab, 0.96);
        t.focus_top = cc_rgba(fl_r, fl_g, fl_b, 0.96);
        t.focus_bottom = cc_rgba(fd_r, fd_g, fd_b, 0.96);
        t.dark = true;
        t.shadow = 0.50;
    } else {
        t.panel_top = cc_rgba(0.96, 0.97, 0.99, 0.55);
        t.panel_bottom = cc_rgba(0.92, 0.94, 0.97, 0.68);
        t.border = cc_rgba(1.0, 1.0, 1.0, 0.85);
        t.highlight = cc_rgba(1.0, 1.0, 1.0, 0.95);
        t.card = cc_rgba(1.0, 1.0, 1.0, 0.45);
        t.card_hover = cc_rgba(1.0, 1.0, 1.0, 0.65);
        t.card_pressed = cc_rgba(1.0, 1.0, 1.0, 0.30);
        t.card_border = cc_rgba(1.0, 1.0, 1.0, 0.60);
        t.overlay = cc_rgba(0.0, 0.0, 0.0, 0.05);
        t.text = cc_rgba(0.08, 0.09, 0.12, 0.92);
        t.text_dim = cc_rgba(0.24, 0.26, 0.32, 0.68);
        t.text_faint = cc_rgba(0.30, 0.32, 0.38, 0.45);
        t.divider = cc_rgba(0.0, 0.0, 0.0, 0.08);
        t.track = cc_rgba(0.0, 0.0, 0.0, 0.12);
        t.fill = cc_rgba(1.0, 1.0, 1.0, 1.0);
        t.fill_text = cc_rgba(0.09, 0.09, 0.12, 0.90);
        t.fill_muted = cc_rgba(0.35, 0.37, 0.42, 0.25);
        t.badge_off = cc_rgba(0.0, 0.0, 0.0, 0.10);
        t.badge_off_glyph = cc_rgba(0.12, 0.13, 0.16, 0.85);
        t.accent = cc_rgba(ar, ag, ab, 0.95);
        t.focus_top = cc_rgba(fl_r, fl_g, fl_b, 0.95);
        t.focus_bottom = cc_rgba(fd_r, fd_g, fd_b, 0.95);
        t.dark = false;
        t.shadow = 0.28;
    }
    return t;
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

typedef struct {
    double x, y, w, h;
} cc_rect_t;

typedef struct {
    bool show_now_playing;
    bool css_grid_mode;
    bool floating_container;
    bool slider_thin;
    // Connectivity (left column)
    cc_rect_t conn;
    cc_rect_t wifi_row, wifi_badge;
    cc_rect_t bt_row, bt_badge;
    cc_rect_t hotspot_row, hotspot_badge;
    cc_rect_t airdrop_row, airdrop_badge;

    // Focus / DND (right column top)
    cc_rect_t focus, focus_badge;

    // Action tiles (right column bottom)
    cc_rect_t aura_connect_tile, aura_connect_badge;
    cc_rect_t screen_kbd_tile, screen_kbd_badge;
    cc_rect_t kbd_tile, kbd_badge;
    cc_rect_t mirror_tile, mirror_badge;
    cc_rect_t darkmode_tile;
    cc_rect_t screenshot_tile;

    // Display
    cc_rect_t display, display_track, display_detail;

    // Sound
    cc_rect_t sound, sound_track, sound_detail;

    // Now Playing
    cc_rect_t np;
    cc_rect_t np_prev, np_play, np_next;

    // Footer
    cc_rect_t footer;
    cc_rect_t footer_battery;
    cc_rect_t footer_user;
    cc_rect_t footer_accessibility;
    cc_rect_t footer_settings;

    // Legacy fields for compatibility
    cc_rect_t footer_appearance, footer_system;

    double panel_h;
} cc_layout_t;

static bool cc_is_dark(const aurade_control_center_t *cc) {
    return cc->dark_mode_available ? cc->dark_mode : true;
}

static uint64_t cc_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000);
}

static cc_rect_t cc_css_grid_rect(const aurade_styles_t *st, const char *sel,
                                  int def_col, int def_cspan, int def_row, int def_rspan,
                                  double pad, double gap, double cell_w, double row_h,
                                  double *max_bottom) {
    const style_rule_t *r = st ? styles_get(st, sel, STYLE_STATE_NORMAL) : NULL;
    if (r && r->has_display && r->display_none) {
        return (cc_rect_t){0, 0, 0, 0};
    }
    int col = (r && r->has_grid_col) ? r->grid_col : def_col;
    int cspan = (r && r->has_grid_col) ? r->grid_col_span : def_cspan;
    int row = (r && r->has_grid_row) ? r->grid_row : def_row;
    int rspan = (r && r->has_grid_row) ? r->grid_row_span : def_rspan;
    if (col < 1) col = 1;
    if (cspan < 1) cspan = 1;
    if (row < 1) row = 1;
    if (rspan < 1) rspan = 1;
    double x = pad + (col - 1) * (cell_w + gap);
    double y = pad + (row - 1) * (row_h + gap);
    double w = cspan * cell_w + (cspan - 1) * gap;
    double h = rspan * row_h + (rspan - 1) * gap;
    if (r && r->has_height && r->height > 12.0f) h = (double)r->height;
    if (max_bottom && y + h > *max_bottom) *max_bottom = y + h;
    return (cc_rect_t){x, y, w, h};
}

static bool cc_uses_css_grid(const aurade_control_center_t *cc) {
    if (!cc || !cc->server) return true;
    const aurade_styles_t *st = (cc->server->styles && cc->server->styles->enabled) ? cc->server->styles : NULL;
    if (!st) return true;
    const style_rule_t *sr_cc = styles_get(st, "control-center", STYLE_STATE_NORMAL);
    if (sr_cc && sr_cc->has_layout) {
        if (strcasecmp(sr_cc->layout, "classic") == 0 || strcasecmp(sr_cc->layout, "boxed") == 0)
            return false;
        if (strcasecmp(sr_cc->layout, "floating") == 0 ||
            strcasecmp(sr_cc->layout, "tahoe") == 0 ||
            strcasecmp(sr_cc->layout, "grid") == 0) {
            return true;
        }
    }
    static const char *const mods[] = {
        "cc-wifi", "cc-bluetooth", "cc-hotspot", "cc-media", "cc-dnd",
        "cc-connect", "cc-osk", "cc-display", "cc-sound", "cc-darkmode",
        "cc-battery", "cc-settings", "cc-screenshot", NULL
    };
    for (int i = 0; mods[i]; i++) {
        const style_rule_t *r = styles_get(st, mods[i], STYLE_STATE_NORMAL);
        if (r && (r->has_grid_col || r->has_grid_row)) return true;
    }
    // Boxed CSS themes (e.g. ChromeOS Quick Settings) that set an opaque control-center background
    // without requesting tahoe/grid layout keep the classic boxed container.
    if (sr_cc && sr_cc->has_bg && sr_cc->bg.a >= 0.05f) return false;
    return true;
}

static cc_layout_t cc_layout_for_page(const aurade_control_center_t *cc, cc_page_t page) {
    cc_layout_t L = {0};
    if (page == CC_PAGE_WIFI) {
        double y = CC_PAD + 38.0;
        if (!cc->wifi_enabled) {
            y += 74.0;
        } else {
            if (cc->password_prompt_open) y += 126.0;
            y += 24.0;
            int max_show = cc->password_prompt_open ? 5 : 8;
            int count = cc->wifi_count > 0 ? (cc->wifi_count > max_show ? max_show : cc->wifi_count) : 1;
            y += count * 38.0;
            y += 44.0;
        }
        y += CC_PAD;
        if (y < 120.0) y = 120.0;
        if (y > CC_MAX_PANEL_H) y = CC_MAX_PANEL_H;
        L.panel_h = y;
        return L;
    } else if (page == CC_PAGE_BLUETOOTH) {
        double y = CC_PAD + 38.0;
        if (!cc->bluetooth_enabled) {
            y += 74.0;
        } else {
            if (cc->bt_status_msg[0]) y += 26.0;
            y += 24.0;
            int count = cc->bt_count > 0 ? (cc->bt_count > 6 ? 6 : cc->bt_count) : 1;
            y += count * 42.0;
            if (cc->bt_codec_count > 0) {
                int rows = (cc->bt_codec_count + 2) / 3;
                y += 24.0 + rows * 28.0 + 6.0;
            }
            y += 44.0;
        }
        y += CC_PAD;
        if (y < 120.0) y = 120.0;
        if (y > CC_MAX_PANEL_H) y = CC_MAX_PANEL_H;
        L.panel_h = y;
        return L;
    } else if (page == CC_PAGE_SOUND) {
        double y = CC_PAD + 36.0;
        y += 56.0 + 10.0;
        if (cc->audio_app_count > 0) {
            int n_apps = cc->audio_app_count > 4 ? 4 : cc->audio_app_count;
            y += 20.0 + n_apps * 44.0 + 6.0;
        }
        y += 22.0 + (cc->audio_output_count > 0 ? (cc->audio_output_count > 4 ? 4 : cc->audio_output_count) * 32.0 : 32.0);
        y += 22.0 + (cc->audio_input_count > 0 ? (cc->audio_input_count > 3 ? 3 : cc->audio_input_count) * 32.0 : 32.0);
        y += 42.0;
        y += CC_PAD;
        if (y < 140.0) y = 140.0;
        if (y > CC_MAX_PANEL_H) y = CC_MAX_PANEL_H;
        L.panel_h = y;
        return L;
    }

    if (cc_uses_css_grid(cc)) {
        const aurade_styles_t *st = (cc->server && cc->server->styles && cc->server->styles->enabled)
                                    ? cc->server->styles : NULL;
        const style_rule_t *sr_cc = st ? styles_get(st, "control-center", STYLE_STATE_NORMAL) : NULL;
        const style_rule_t *sr_sl = st ? styles_get(st, "cc-slider", STYLE_STATE_NORMAL) : NULL;
        L.css_grid_mode = true;
        bool explicit_box = (sr_cc && ((sr_cc->has_bg && sr_cc->bg.a >= 0.02f) ||
            (sr_cc->has_layout && strcasecmp(sr_cc->layout, "grid") == 0)));
        L.floating_container = !explicit_box;
        L.slider_thin = (sr_sl && sr_sl->has_slider_style) ? sr_sl->slider_thin : false;

        int cols = (sr_cc && sr_cc->has_grid_cols) ? sr_cc->grid_cols : 4;
        double gap = (sr_cc && sr_cc->has_gap) ? (double)sr_cc->gap : 10.0;
        double pad = (sr_cc && sr_cc->has_pad_left) ? (double)sr_cc->pad_left : 14.0;
        double cell_w = (CC_WIDTH - pad * 2.0 - gap * (cols - 1)) / (double)cols;
        double row_h = cell_w;
        double max_b = pad;

        L.wifi_row = cc_css_grid_rect(st, "cc-wifi", 1, 2, 3, 1, pad, gap, cell_w, row_h, &max_b);
        if (L.wifi_row.w > 0) {
            double bsz = fmin(42.0, L.wifi_row.h - 18.0);
            L.wifi_badge = (cc_rect_t){L.wifi_row.x + 12.0, L.wifi_row.y + (L.wifi_row.h - bsz) * 0.5, bsz, bsz};
        }
        L.bt_row = cc_css_grid_rect(st, "cc-bluetooth", 3, 2, 3, 1, pad, gap, cell_w, row_h, &max_b);
        if (L.bt_row.w > L.bt_row.h * 1.25) {
            double bsz = fmin(42.0, L.bt_row.h - 18.0);
            L.bt_badge = (cc_rect_t){L.bt_row.x + 12.0, L.bt_row.y + (L.bt_row.h - bsz) * 0.5, bsz, bsz};
        } else {
            L.bt_badge = L.bt_row;
        }
        // Hotspot hidden by default in Tahoe layout; can still be enabled via CSS grid-column/grid-row
        const style_rule_t *sr_hs = st ? styles_get(st, "cc-hotspot", STYLE_STATE_NORMAL) : NULL;
        if (sr_hs && (sr_hs->has_grid_col || sr_hs->has_grid_row) && !(sr_hs->has_display && sr_hs->display_none)) {
            L.hotspot_row = cc_css_grid_rect(st, "cc-hotspot", 2, 1, 2, 1, pad, gap, cell_w, row_h, &max_b);
            L.hotspot_badge = L.hotspot_row;
        } else {
            L.hotspot_row = (cc_rect_t){0, 0, 0, 0};
            L.hotspot_badge = L.hotspot_row;
        }
        L.airdrop_row = L.hotspot_row;
        L.airdrop_badge = L.hotspot_badge;

        L.np = cc_css_grid_rect(st, "cc-media", 3, 2, 4, 2, pad, gap, cell_w, row_h, &max_b);
        L.show_now_playing = (L.np.w > 0 && L.np.h > 0);
        if (L.show_now_playing) {
            double by = L.np.y + L.np.h - 36.0;
            double cx = L.np.x + L.np.w * 0.5;
            L.np_prev = (cc_rect_t){cx - 52.0, by, 28.0, 28.0};
            L.np_play = (cc_rect_t){cx - 16.0, by - 2.0, 32.0, 32.0};
            L.np_next = (cc_rect_t){cx + 24.0, by, 28.0, 28.0};
        }

        L.focus = cc_css_grid_rect(st, "cc-dnd", 1, 2, 4, 1, pad, gap, cell_w, row_h, &max_b);
        if (L.focus.w > 0) {
            double bsz = fmin(40.0, L.focus.h - 20.0);
            L.focus_badge = (cc_rect_t){L.focus.x + 12.0, L.focus.y + (L.focus.h - bsz) * 0.5, bsz, bsz};
        }
        L.aura_connect_tile = cc_css_grid_rect(st, "cc-connect", 1, 1, 5, 1, pad, gap, cell_w, row_h, &max_b);
        L.aura_connect_badge = L.aura_connect_tile;
        L.screen_kbd_tile = cc_css_grid_rect(st, "cc-osk", 2, 1, 5, 1, pad, gap, cell_w, row_h, &max_b);
        L.screen_kbd_badge = L.screen_kbd_tile;

        L.display = cc_css_grid_rect(st, "cc-display", 1, 4, 1, 1, pad, gap, cell_w, row_h, &max_b);
        if (L.display.w > 0) {
            if (L.slider_thin) {
                L.display_track = (cc_rect_t){L.display.x + 42.0, L.display.y + L.display.h - 32.0, L.display.w - 84.0, 24.0};
                L.display_detail = (cc_rect_t){0, 0, 0, 0};
            } else {
                double det = 32.0;
                double tr_h = 32.0;
                double tr_y = L.display.y + (L.display.h - tr_h) * 0.5;
                L.display_track = (cc_rect_t){L.display.x + 14.0, tr_y, L.display.w - 28.0 - det - 10.0, tr_h};
                L.display_detail = (cc_rect_t){L.display.x + L.display.w - 14.0 - det, tr_y, det, det};
            }
        }

        L.sound = cc_css_grid_rect(st, "cc-sound", 1, 4, 2, 1, pad, gap, cell_w, row_h, &max_b);
        if (L.sound.w > 0) {
            if (L.slider_thin) {
                double det = 30.0;
                L.sound_detail = (cc_rect_t){L.sound.x + L.sound.w - 16.0 - det, L.sound.y + L.sound.h - 35.0, det, det};
                L.sound_track = (cc_rect_t){L.sound.x + 42.0, L.sound.y + L.sound.h - 32.0, L.sound.w - 84.0 - det - 12.0, 24.0};
            } else {
                double det = 32.0;
                double tr_h = 32.0;
                double tr_y = L.sound.y + (L.sound.h - tr_h) * 0.5;
                L.sound_track = (cc_rect_t){L.sound.x + 14.0, tr_y, L.sound.w - 28.0 - det - 10.0, tr_h};
                L.sound_detail = (cc_rect_t){L.sound.x + L.sound.w - 14.0 - det, tr_y, det, det};
            }
        }

        L.darkmode_tile = cc_css_grid_rect(st, "cc-darkmode", 1, 1, 6, 1, pad, gap, cell_w, row_h, &max_b);
        L.footer_battery = cc_css_grid_rect(st, "cc-battery", 2, 1, 6, 1, pad, gap, cell_w, row_h, &max_b);
        L.footer_settings = cc_css_grid_rect(st, "cc-settings", 3, 1, 6, 1, pad, gap, cell_w, row_h, &max_b);
        L.screenshot_tile = cc_css_grid_rect(st, "cc-screenshot", 4, 1, 6, 1, pad, gap, cell_w, row_h, &max_b);

        L.panel_h = max_b + pad;
        if (L.panel_h > CC_MAX_PANEL_H) L.panel_h = CC_MAX_PANEL_H;
        return L;
    }

    double y = CC_PAD;

    // Left column: Connectivity card (Wi-Fi, Bluetooth, AirDrop)
    L.conn = (cc_rect_t){CC_PAD, y, CC_COL_W, 152.0};
    double row_h = 152.0 / 3.0;
    L.wifi_row = (cc_rect_t){CC_PAD, y, CC_COL_W, row_h};
    L.wifi_badge = (cc_rect_t){CC_PAD + 10.0, y + (row_h - 30.0) / 2.0, 30.0, 30.0};

    L.bt_row = (cc_rect_t){CC_PAD, y + row_h, CC_COL_W, row_h};
    L.bt_badge = (cc_rect_t){CC_PAD + 10.0, y + row_h + (row_h - 30.0) / 2.0, 30.0, 30.0};

    L.hotspot_row = (cc_rect_t){CC_PAD, y + 2.0 * row_h, CC_COL_W, 152.0 - 2.0 * row_h};
    L.hotspot_badge = (cc_rect_t){CC_PAD + 10.0, y + 2.0 * row_h + (152.0 - 2.0 * row_h - 30.0) / 2.0, 30.0, 30.0};
    L.airdrop_row = L.hotspot_row;
    L.airdrop_badge = L.hotspot_badge;

    // Right column: Focus / DND on top, Action tiles below
    double rx = CC_PAD + CC_COL_W + CC_GAP;
    double dnd_h = 56.0;
    L.focus = (cc_rect_t){rx, y, CC_COL_W, dnd_h};
    L.focus_badge = (cc_rect_t){rx + 10.0, y + (dnd_h - 30.0) / 2.0, 30.0, 30.0};

    double tile_y = y + dnd_h + CC_GAP;
    double tile_w = (CC_COL_W - CC_GAP) / 2.0;
    double tile_h = 152.0 - dnd_h - CC_GAP;
    L.aura_connect_tile = (cc_rect_t){rx, tile_y, tile_w, tile_h};
    L.aura_connect_badge = (cc_rect_t){rx + (tile_w - 32.0) / 2.0, tile_y + 12.0, 32.0, 32.0};
    L.kbd_tile = L.aura_connect_tile;
    L.kbd_badge = L.aura_connect_badge;

    L.screen_kbd_tile = (cc_rect_t){rx + tile_w + CC_GAP, tile_y, tile_w, tile_h};
    L.screen_kbd_badge = (cc_rect_t){rx + tile_w + CC_GAP + (tile_w - 32.0) / 2.0, tile_y + 12.0, 32.0, 32.0};
    L.mirror_tile = L.screen_kbd_tile;
    L.mirror_badge = L.screen_kbd_badge;

    y += 152.0 + CC_GAP;

    // Display Card
    double slider_card_h = 68.0;
    L.display = (cc_rect_t){CC_PAD, y, CC_CONTENT_W, slider_card_h};
    double track_h = 28.0;
    double det_size = 28.0;
    double track_w = CC_CONTENT_W - 24.0 - det_size - 8.0;
    L.display_track = (cc_rect_t){CC_PAD + 12.0, y + 28.0, track_w, track_h};
    L.display_detail = (cc_rect_t){CC_PAD + CC_CONTENT_W - 12.0 - det_size, y + 28.0, det_size, det_size};

    y += slider_card_h + CC_GAP;

    // Sound Card
    L.sound = (cc_rect_t){CC_PAD, y, CC_CONTENT_W, slider_card_h};
    L.sound_track = (cc_rect_t){CC_PAD + 12.0, y + 28.0, track_w, track_h};
    L.sound_detail = (cc_rect_t){CC_PAD + CC_CONTENT_W - 12.0 - det_size, y + 28.0, det_size, det_size};

    y += slider_card_h + CC_GAP;

    // Now Playing Card
    L.show_now_playing = cc->np_available && cc->np_active;
    if (L.show_now_playing) {
        double np_h = 68.0;
        L.np = (cc_rect_t){CC_PAD, y, CC_CONTENT_W, np_h};
        double cy = L.np.y + np_h / 2.0;
        L.np_next = (cc_rect_t){L.np.x + L.np.w - 38.0, cy - 14.0, 28.0, 28.0};
        L.np_play = (cc_rect_t){L.np.x + L.np.w - 70.0, cy - 15.0, 30.0, 30.0};
        L.np_prev = (cc_rect_t){L.np.x + L.np.w - 100.0, cy - 14.0, 28.0, 28.0};
        y += np_h + CC_GAP;
    }

    // Footer
    double footer_h = 34.0;
    L.footer = (cc_rect_t){CC_PAD, y, CC_CONTENT_W, footer_h};
    L.footer_battery = (cc_rect_t){CC_PAD, y, 96.0, footer_h};
    L.footer_settings = (cc_rect_t){CC_PAD + CC_CONTENT_W - footer_h, y, footer_h, footer_h};
    L.footer_accessibility = (cc_rect_t){L.footer_settings.x - 38.0, y, footer_h, footer_h};
    L.footer_user = (cc_rect_t){L.footer_accessibility.x - 38.0, y, footer_h, footer_h};

    // Legacy aliases
    L.footer_appearance = L.footer_accessibility;
    L.footer_system = L.footer_settings;

    y += footer_h + CC_PAD;
    L.panel_h = y;
    return L;
}

static cc_layout_t cc_layout(const aurade_control_center_t *cc) {
    return cc_layout_for_page(cc, cc->current_page);
}

// ---------------------------------------------------------------------------
// Small drawing helpers
// ---------------------------------------------------------------------------

static bool cc_hit(double x, double y, cc_rect_t r) {
    return x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}

static inline bool cc_sub_hit(double x, double y, cc_sub_rect_t r) {
    return x >= r.x && x <= r.x + r.w && y >= r.y && y <= r.y + r.h;
}


// ---------------------------------------------------------------------------
// System state probes
// ---------------------------------------------------------------------------

static void run_cmd_async(const char *cmd) {
    if (!cmd || !*cmd) return;
    pid_t pid = fork();
    if (pid < 0) return;
    if (pid == 0) {
        pid_t gpid = fork();
        if (gpid == 0) {
            setsid();
            execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
            _exit(127);
        }
        _exit(gpid < 0 ? 1 : 0);
    }
    waitpid(pid, NULL, 0);
}

static int run_cmd_capture(const char *cmd, char *out, size_t max_size) {
    FILE *fp = popen(cmd, "r");
    if (!fp) return -1;
    size_t n = fread(out, 1, max_size - 1, fp);
    out[n] = '\0';
    pclose(fp);
    return (int)n;
}

static bool capture_command(const char *command, char *out, size_t size) {
    if (!out || size < 2) return false;
    out[0] = '\0';

    FILE *pipe = popen(command, "r");
    if (!pipe) return false;

    size_t n = fread(out, 1, size - 1, pipe);
    out[n] = '\0';
    int status = pclose(pipe);

    if (status != 0 || n == 0) return false;

    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' ' || out[n - 1] == '\t')) {
        out[--n] = '\0';
    }
    return true;
}

static int percent_before(const char *value, const char *end) {
    const char *p = end;
    while (p > value && (isdigit((unsigned char)p[-1]) || p[-1] == ' ')) p--;
    return atoi(p);
}

static void unquote(char *text) {
    if (!text) return;
    size_t len = strlen(text);
    if (len >= 2 && text[0] == '\'' && text[len - 1] == '\'') {
        memmove(text, text + 1, len - 2);
        text[len - 2] = '\0';
    }
}

static bool read_sysfs_brightness(double *out_br) {
    DIR *dir = opendir("/sys/class/backlight");
    if (!dir) return false;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        char b_path[512], m_path[512];
        snprintf(b_path, sizeof(b_path), "/sys/class/backlight/%s/brightness", entry->d_name);
        snprintf(m_path, sizeof(m_path), "/sys/class/backlight/%s/max_brightness", entry->d_name);
        FILE *fb = fopen(b_path, "r");
        FILE *fm = fopen(m_path, "r");
        if (fb && fm) {
            long cur = 0, max = 0;
            if (fscanf(fb, "%ld", &cur) == 1 && fscanf(fm, "%ld", &max) == 1 && max > 0) {
                fclose(fb);
                fclose(fm);
                closedir(dir);
                double val = (double)cur / (double)max;
                if (val < 0.01) val = 0.01;
                if (val > 1.0) val = 1.0;
                if (out_br) *out_br = val;
                return true;
            }
        }
        if (fb) fclose(fb);
        if (fm) fclose(fm);
    }
    closedir(dir);
    return false;
}

static void probe_worker_wifi(cc_probe_snapshot_t *snap, bool scan_details, bool force_rescan) {
    char out[1024];
    if (!capture_command("nmcli radio wifi 2>/dev/null", out, sizeof(out))) {
        snap->wifi_available = false;
        snap->wifi_enabled = false;
        snap->wifi_ssid[0] = '\0';
        return;
    }
    snap->wifi_available = true;
    snap->wifi_enabled = strncmp(out, "enabled", 7) == 0;
    snap->wifi_ssid[0] = '\0';
    if (!snap->wifi_enabled) return;

    // Fast active SSID check without scanning: nmcli -t -f TYPE,STATE,CONNECTION dev
    char dev_out[1024];
    if (capture_command("nmcli -t -f TYPE,STATE,CONNECTION dev 2>/dev/null", dev_out, sizeof(dev_out))) {
        char *line = dev_out;
        while (line && *line) {
            char *next = strchr(line, '\n');
            if (next) *next = '\0';
            if (strncmp(line, "wifi:connected:", 15) == 0) {
                snprintf(snap->wifi_ssid, sizeof(snap->wifi_ssid), "%s", line + 15);
                break;
            }
            line = next ? next + 1 : NULL;
        }
    }

    if (!scan_details) return;

    char cmd[128];
    snprintf(cmd, sizeof(cmd), "nmcli -t -f ACTIVE,SSID,SIGNAL,SECURITY dev wifi list %s 2>/dev/null",
             force_rescan ? "" : "--rescan no");
    char list_buf[16384] = {0};
    if (run_cmd_capture(cmd, list_buf, sizeof(list_buf)) <= 0) return;

    char *line = list_buf;
    while (line && *line && snap->wifi_count < 24) {
        char *next = strchr(line, '\n');
        if (next) *next = '\0';
        while (*line == ' ' || *line == '\t') line++;
        if (*line) {
            bool active = false;
            char *p = line;
            if (strncmp(p, "yes:", 4) == 0) {
                active = true;
                p += 4;
            } else if (strncmp(p, "no:", 3) == 0) {
                active = false;
                p += 3;
            } else {
                line = next ? next + 1 : NULL;
                continue;
            }

            char ssid[64] = {0};
            int s_idx = 0;
            while (*p && s_idx < (int)sizeof(ssid) - 1) {
                if (*p == '\\' && *(p + 1) == ':') {
                    p++;
                    ssid[s_idx++] = *p++;
                } else if (*p == ':') {
                    break;
                } else {
                    ssid[s_idx++] = *p++;
                }
            }
            ssid[s_idx] = '\0';

            if (ssid[0] != '\0' && strcmp(ssid, "--") != 0) {
                int sig = 0;
                bool sec_flag = false;
                if (*p == ':') {
                    p++;
                    sig = atoi(p);
                    char *colon_sec = strchr(p, ':');
                    if (colon_sec) {
                        char *security = colon_sec + 1;
                        sec_flag = (strstr(security, "WPA") != NULL ||
                                    strstr(security, "WEP") != NULL ||
                                    strstr(security, "802.1X") != NULL);
                    }
                }

                int found = -1;
                for (int i = 0; i < snap->wifi_count; i++) {
                    if (strcmp(snap->wifi_items[i].ssid, ssid) == 0) {
                        found = i;
                        break;
                    }
                }
                if (found >= 0) {
                    if (active) snap->wifi_items[found].active = true;
                    if (sig > snap->wifi_items[found].signal) snap->wifi_items[found].signal = sig;
                } else {
                    snprintf(snap->wifi_items[snap->wifi_count].ssid,
                             sizeof(snap->wifi_items[snap->wifi_count].ssid), "%s", ssid);
                    snap->wifi_items[snap->wifi_count].signal = sig;
                    snap->wifi_items[snap->wifi_count].secure = sec_flag;
                    snap->wifi_items[snap->wifi_count].active = active;
                    snap->wifi_count++;
                }
                if (active && snap->wifi_ssid[0] == '\0') {
                    snprintf(snap->wifi_ssid, sizeof(snap->wifi_ssid), "%s", ssid);
                }
            }
        }
        line = next ? next + 1 : NULL;
    }

    for (int i = 0; i < snap->wifi_count; i++) {
        if (snap->wifi_items[i].active) {
            if (i > 0) {
                cc_wifi_item_t tmp = snap->wifi_items[i];
                for (int j = i; j > 0; j--) snap->wifi_items[j] = snap->wifi_items[j - 1];
                snap->wifi_items[0] = tmp;
            }
            break;
        }
    }

    // Sort remaining non-active networks by signal descending
    int start_idx = (snap->wifi_count > 0 && snap->wifi_items[0].active) ? 1 : 0;
    for (int i = start_idx; i < snap->wifi_count - 1; i++) {
        for (int j = i + 1; j < snap->wifi_count; j++) {
            if (snap->wifi_items[j].signal > snap->wifi_items[i].signal) {
                cc_wifi_item_t tmp = snap->wifi_items[i];
                snap->wifi_items[i] = snap->wifi_items[j];
                snap->wifi_items[j] = tmp;
            }
        }
    }
}

static bool is_unnamed_bt_device(const char *name) {
    if (!name || !*name) return true;
    size_t len = strlen(name);
    if (len == 17) {
        bool all_mac = true;
        for (size_t i = 0; i < 17; i++) {
            if (i % 3 == 2) {
                if (name[i] != ':' && name[i] != '-') {
                    all_mac = false;
                    break;
                }
            } else if (!isxdigit((unsigned char)name[i])) {
                all_mac = false;
                break;
            }
        }
        if (all_mac) return true;
    }
    return false;
}

static void add_bt_lines_to_snap(cc_probe_snapshot_t *snap, char *buf,
                                 const char *conn_buf, bool skip_unnamed) {
    char *line = buf;
    while (line && *line && snap->bt_count < 15) {
        char *next = strchr(line, '\n');
        if (next) *next = '\0';
        if (strncmp(line, "Device ", 7) == 0) {
            char *mac = line + 7;
            char *space = strchr(mac, ' ');
            if (space) {
                *space = '\0';
                char *name = space + 1;
                while (*name == ' ') name++;
                if (!skip_unnamed || !is_unnamed_bt_device(name)) {
                    bool exists = false;
                    for (int i = 0; i < snap->bt_count; i++) {
                        if (strcmp(snap->bt_items[i].mac, mac) == 0) {
                            exists = true;
                            break;
                        }
                    }
                    if (!exists) {
                        snprintf(snap->bt_items[snap->bt_count].mac,
                                 sizeof(snap->bt_items[snap->bt_count].mac), "%s", mac);
                        snprintf(snap->bt_items[snap->bt_count].name,
                                 sizeof(snap->bt_items[snap->bt_count].name), "%s", name);
                        snap->bt_items[snap->bt_count].connected = (strstr(conn_buf, mac) != NULL);
                        snap->bt_count++;
                    }
                }
            }
        }
        line = next ? next + 1 : NULL;
    }
}

static void probe_worker_bluetooth(cc_probe_snapshot_t *snap, bool list_devices) {
    char pwr_buf[1024] = {0};
    int n = run_cmd_capture("bluetoothctl show 2>/dev/null", pwr_buf, sizeof(pwr_buf));
    if (n > 0) {
        snap->bluetooth_available = true;
        snap->bluetooth_enabled = (strstr(pwr_buf, "Powered: yes") != NULL);
    } else {
        char rf_buf[256] = {0};
        if (run_cmd_capture("rfkill list bluetooth 2>/dev/null", rf_buf, sizeof(rf_buf)) > 0) {
            snap->bluetooth_available = true;
            snap->bluetooth_enabled = (strstr(rf_buf, "Soft blocked: yes") == NULL);
        } else {
            snap->bluetooth_available = false;
            snap->bluetooth_enabled = false;
            snap->bluetooth_device[0] = '\0';
            return;
        }
    }
    snap->bluetooth_device[0] = '\0';
    if (!snap->bluetooth_enabled) return;

    char conn_buf[1024] = {0};
    if (run_cmd_capture("bluetoothctl devices Connected 2>/dev/null", conn_buf, sizeof(conn_buf)) > 0) {
        char *device = strstr(conn_buf, "Device ");
        if (device) {
            device += 7;
            char *space = strchr(device, ' ');
            if (space && space[1]) {
                char *name = space + 1;
                while (*name == ' ') name++;
                char *nl = strchr(name, '\n');
                size_t len = nl ? (size_t)(nl - name) : strlen(name);
                snprintf(snap->bluetooth_device, sizeof(snap->bluetooth_device), "%.*s", (int)len, name);
            }
        }
    }

    if (!list_devices) return;

    // 1. Always add Paired devices first so known headphones/mice/keyboards appear at the top
    char paired_buf[4096] = {0};
    if (run_cmd_capture("bluetoothctl devices Paired 2>/dev/null", paired_buf, sizeof(paired_buf)) > 0) {
        add_bt_lines_to_snap(snap, paired_buf, conn_buf, true);
    }

    // 2. Add any other discovered devices, filtering out unnamed MAC-only BLE beacons
    char dev_buf[8192] = {0};
    if (run_cmd_capture("bluetoothctl devices 2>/dev/null", dev_buf, sizeof(dev_buf)) > 0) {
        add_bt_lines_to_snap(snap, dev_buf, conn_buf, true);
    }

    int top = 0;
    for (int i = 0; i < snap->bt_count; i++) {
        if (snap->bt_items[i].connected) {
            if (i > top) {
                cc_bt_item_t tmp = snap->bt_items[i];
                for (int j = i; j > top; j--) snap->bt_items[j] = snap->bt_items[j - 1];
                snap->bt_items[top] = tmp;
            }
            top++;
        }
    }
}

static void probe_worker_dark_mode(cc_probe_snapshot_t *snap) {
    char out[256];
    if (capture_command("gsettings get org.gnome.desktop.interface color-scheme 2>/dev/null", out, sizeof(out))) {
        snap->dark_mode_available = true;
        snap->dark_mode = strstr(out, "dark") != NULL || strstr(out, "Dark") != NULL;
        return;
    }
    if (capture_command("gsettings get org.gnome.desktop.interface gtk-theme 2>/dev/null", out, sizeof(out))) {
        snap->dark_mode_available = true;
        snap->dark_mode = strstr(out, "Dark") != NULL || strstr(out, "dark") != NULL;
        return;
    }
    snap->dark_mode_available = false;
}

static void probe_worker_dnd(cc_probe_snapshot_t *snap) {
    char out[128];
    if (!capture_command("gsettings get org.gnome.desktop.notifications show-banners 2>/dev/null", out, sizeof(out))) {
        snap->dnd_available = false;
        return;
    }
    snap->dnd_available = true;
    snap->dnd_enabled = strstr(out, "false") != NULL;
}

static void probe_worker_brightness(cc_probe_snapshot_t *snap) {
    if (read_sysfs_brightness(&snap->brightness)) {
        snap->brightness_available = true;
        return;
    }
    char out[256];
    if (capture_command("brightnessctl -m 2>/dev/null", out, sizeof(out))) {
        char *pct = strchr(out, '%');
        if (pct) {
            int p = percent_before(out, pct);
            if (p < 1) p = 1;
            if (p > 100) p = 100;
            snap->brightness = p / 100.0;
            snap->brightness_available = true;
            return;
        }
    }
    snap->brightness_available = false;
}

static void probe_worker_volume(cc_probe_snapshot_t *snap, bool list_devices) {
    char out[512];
    if (capture_command("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", out, sizeof(out))) {
        double value = 0.0;
        if (sscanf(out, "Volume: %lf", &value) == 1) {
            if (value < 0.0) value = 0.0;
            if (value > 1.0) value = 1.0;
            snap->volume = value;
            snap->volume_muted = strstr(out, "[MUTED]") != NULL;
            snap->volume_uses_pactl = false;
            snap->volume_available = true;
            goto list_sound;
        }
    }

    if (capture_command("pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null", out, sizeof(out))) {
        char *pct = strchr(out, '%');
        if (pct) {
            int p = percent_before(out, pct);
            if (p < 0) p = 0;
            if (p > 100) p = 100;
            snap->volume = p / 100.0;
            snap->volume_uses_pactl = true;
            snap->volume_available = true;
            char mute_buf[128];
            if (capture_command("pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null", mute_buf, sizeof(mute_buf))) {
                snap->volume_muted = strstr(mute_buf, "yes") != NULL;
            } else {
                snap->volume_muted = false;
            }
            goto list_sound;
        }
    }

    snap->volume_available = false;
    snap->volume_muted = false;

list_sound:
    if (!list_devices) return;

    char def_sink[128] = {0};
    char def_source[128] = {0};
    run_cmd_capture("pactl get-default-sink 2>/dev/null", def_sink, sizeof(def_sink));
    run_cmd_capture("pactl get-default-source 2>/dev/null", def_source, sizeof(def_source));
    char *nl = strchr(def_sink, '\n'); if (nl) *nl = '\0';
    nl = strchr(def_source, '\n'); if (nl) *nl = '\0';

    char sinks_buf[16384] = {0};
    if (run_cmd_capture("pactl -f json list sinks 2>/dev/null", sinks_buf, sizeof(sinks_buf)) > 0) {
        struct json_object *root = json_tokener_parse(sinks_buf);
        if (root && json_object_is_type(root, json_type_array)) {
            int len = json_object_array_length(root);
            for (int i = 0; i < len && snap->audio_output_count < 10; i++) {
                struct json_object *obj = json_object_array_get_idx(root, i);
                struct json_object *jname = NULL, *jdesc = NULL;
                if (json_object_object_get_ex(obj, "name", &jname) &&
                    json_object_object_get_ex(obj, "description", &jdesc)) {
                    const char *name = json_object_get_string(jname);
                    const char *desc = json_object_get_string(jdesc);
                    if (name && strstr(name, ".monitor") == NULL) {
                        snprintf(snap->audio_outputs[snap->audio_output_count].name,
                                 sizeof(snap->audio_outputs[snap->audio_output_count].name), "%s", name);
                        snprintf(snap->audio_outputs[snap->audio_output_count].description,
                                 sizeof(snap->audio_outputs[snap->audio_output_count].description), "%s", desc ? desc : name);
                        snap->audio_outputs[snap->audio_output_count].is_default = (strcmp(name, def_sink) == 0);
                        snap->audio_output_count++;
                    }
                }
            }
            json_object_put(root);
        }
    }

    char sources_buf[16384] = {0};
    if (run_cmd_capture("pactl -f json list sources 2>/dev/null", sources_buf, sizeof(sources_buf)) > 0) {
        struct json_object *root = json_tokener_parse(sources_buf);
        if (root && json_object_is_type(root, json_type_array)) {
            int len = json_object_array_length(root);
            for (int i = 0; i < len && snap->audio_input_count < 10; i++) {
                struct json_object *obj = json_object_array_get_idx(root, i);
                struct json_object *jname = NULL, *jdesc = NULL, *jmon = NULL;
                if (json_object_object_get_ex(obj, "name", &jname) &&
                    json_object_object_get_ex(obj, "description", &jdesc)) {
                    const char *name = json_object_get_string(jname);
                    const char *desc = json_object_get_string(jdesc);
                    const char *mon = json_object_object_get_ex(obj, "monitor_source", &jmon)
                                      ? json_object_get_string(jmon) : NULL;

                    if (name && strstr(name, ".monitor") == NULL && (!mon || !*mon)) {
                        snprintf(snap->audio_inputs[snap->audio_input_count].name,
                                 sizeof(snap->audio_inputs[snap->audio_input_count].name), "%s", name);
                        snprintf(snap->audio_inputs[snap->audio_input_count].description,
                                 sizeof(snap->audio_inputs[snap->audio_input_count].description), "%s", desc ? desc : name);
                        snap->audio_inputs[snap->audio_input_count].is_default = (strcmp(name, def_source) == 0);
                        snap->audio_input_count++;
                    }
                }
            }
            json_object_put(root);
        }
    }

    char inputs_buf[32768] = {0};
    if (run_cmd_capture("pactl -f json list sink-inputs 2>/dev/null", inputs_buf, sizeof(inputs_buf)) > 0) {
        struct json_object *root = json_tokener_parse(inputs_buf);
        if (root && json_object_is_type(root, json_type_array)) {
            int len = json_object_array_length(root);
            for (int i = 0; i < len && snap->audio_app_count < 8; i++) {
                struct json_object *obj = json_object_array_get_idx(root, i);
                struct json_object *jidx = NULL, *jmute = NULL, *jvol = NULL, *jprops = NULL;
                if (!json_object_object_get_ex(obj, "index", &jidx)) continue;
                int s_idx = json_object_get_int(jidx);
                bool s_mute = json_object_object_get_ex(obj, "mute", &jmute) ? json_object_get_boolean(jmute) : false;

                int pct = 100;
                if (json_object_object_get_ex(obj, "volume", &jvol) && json_object_is_type(jvol, json_type_object)) {
                    json_object_object_foreach(jvol, ch_key, ch_val) {
                        (void)ch_key;
                        struct json_object *jpct = NULL;
                        if (ch_val && json_object_object_get_ex(ch_val, "value_percent", &jpct)) {
                            const char *ps = json_object_get_string(jpct);
                            if (ps) pct = atoi(ps);
                            break;
                        }
                    }
                }
                if (pct < 0) pct = 0;
                if (pct > 100) pct = 100;

                const char *app_name = NULL;
                if (json_object_object_get_ex(obj, "properties", &jprops) && json_object_is_type(jprops, json_type_object)) {
                    struct json_object *jn = NULL;
                    if (json_object_object_get_ex(jprops, "application.name", &jn)) app_name = json_object_get_string(jn);
                    if ((!app_name || !*app_name) && json_object_object_get_ex(jprops, "node.name", &jn)) app_name = json_object_get_string(jn);
                    if ((!app_name || !*app_name) && json_object_object_get_ex(jprops, "application.process.binary", &jn)) app_name = json_object_get_string(jn);
                }
                if (!app_name || !*app_name) app_name = "Application";

                cc_audio_app_t *a = &snap->audio_apps[snap->audio_app_count];
                a->index = s_idx;
                snprintf(a->name, sizeof(a->name), "%s", app_name);
                a->volume = pct / 100.0;
                a->muted = s_mute;
                snap->audio_app_count++;
            }
            json_object_put(root);
        }
    }
}

static void probe_worker_now_playing(cc_probe_snapshot_t *snap) {
    char out[1024];
    if (!capture_command("playerctl metadata --format "
                         "'{{status}}||{{artist}}||{{title}}' 2>/dev/null",
                         out, sizeof(out))) {
        snap->np_available = true;
        snap->np_active = false;
        snap->np_playing = false;
        snap->np_title[0] = '\0';
        snap->np_artist[0] = '\0';
        return;
    }
    char *nl = strchr(out, '\n'); if (nl) *nl = '\0';
    char *sep1 = strstr(out, "||");
    if (!sep1) return;
    *sep1 = '\0';
    char *artist = sep1 + 2;
    char *sep2 = strstr(artist, "||");
    if (!sep2) return;
    *sep2 = '\0';
    char *title = sep2 + 2;

    snap->np_available = true;
    snap->np_active = true;
    snap->np_playing = strcmp(out, "Playing") == 0;
    snprintf(snap->np_title, sizeof(snap->np_title), "%s", title);
    snprintf(snap->np_artist, sizeof(snap->np_artist), "%s", artist);
}

static void probe_worker_battery(cc_probe_snapshot_t *snap) {
    DIR *dir = opendir("/sys/class/power_supply");
    if (!dir) {
        snap->battery_available = false;
        return;
    }
    struct dirent *entry;
    bool found = false;
    while ((entry = readdir(dir)) != NULL) {
        if (strncmp(entry->d_name, "BAT", 3) != 0) continue;
        char cap_path[512], stat_path[512];
        snprintf(cap_path, sizeof(cap_path), "/sys/class/power_supply/%s/capacity", entry->d_name);
        snprintf(stat_path, sizeof(stat_path), "/sys/class/power_supply/%s/status", entry->d_name);
        FILE *fc = fopen(cap_path, "r");
        if (fc) {
            int cap = 0;
            if (fscanf(fc, "%d", &cap) == 1) {
                if (cap < 0) cap = 0;
                if (cap > 100) cap = 100;
                snap->battery_percent = cap;
                snap->battery_available = true;
                found = true;
            }
            fclose(fc);
        }
        FILE *fs = fopen(stat_path, "r");
        if (fs) {
            char stat[32] = {0};
            if (fscanf(fs, "%31s", stat) == 1) {
                snap->battery_charging = (strcmp(stat, "Charging") == 0);
            }
            fclose(fs);
        }
        if (found) break;
    }
    closedir(dir);
    if (!found) {
        snap->battery_available = false;
    }
}

static void probe_worker_hotspot(cc_probe_snapshot_t *snap) {
    snap->hotspot_available = snap->wifi_available;
    char out[1024];
    if (capture_command("nmcli -t -f NAME,TYPE connection show --active 2>/dev/null", out, sizeof(out))) {
        char *line = out;
        while (line && *line) {
            char *next = strchr(line, '\n');
            if (next) *next = '\0';
            if (strcasestr(line, "hotspot") != NULL) {
                snap->hotspot_enabled = true;
                break;
            }
            line = next ? next + 1 : NULL;
        }
    }
}

typedef struct {
    aurade_control_center_t *cc;
    cc_page_t page;
    bool scan_wifi;
} cc_probe_worker_args_t;

static void bt_codec_pretty_label(const char *profile, char *out, size_t out_sz) {
    if (!profile) { out[0] = '\0'; return; }
    if (strcmp(profile, "a2dp-sink-ldac") == 0) snprintf(out, out_sz, "LDAC");
    else if (strcmp(profile, "a2dp-sink-aptx_hd") == 0) snprintf(out, out_sz, "aptX HD");
    else if (strcmp(profile, "a2dp-sink-aptx_ll") == 0) snprintf(out, out_sz, "aptX LL");
    else if (strcmp(profile, "a2dp-sink-aptx") == 0) snprintf(out, out_sz, "aptX");
    else if (strcmp(profile, "a2dp-sink-aac") == 0) snprintf(out, out_sz, "AAC");
    else if (strcmp(profile, "a2dp-sink-sbc_xq") == 0) snprintf(out, out_sz, "SBC-XQ");
    else if (strcmp(profile, "a2dp-sink-sbc") == 0) snprintf(out, out_sz, "SBC");
    else if (strcmp(profile, "a2dp-sink") == 0) snprintf(out, out_sz, "A2DP");
    else if (strcmp(profile, "a2dp-auto-prefer-quality") == 0) snprintf(out, out_sz, "Auto HQ");
    else if (strcmp(profile, "a2dp-auto-prefer-latency") == 0) snprintf(out, out_sz, "Low Lat");
    else if (strncmp(profile, "a2dp-sink-opus", 14) == 0) snprintf(out, out_sz, "Opus");
    else if (strcmp(profile, "headset-head-unit-cvsd") == 0) snprintf(out, out_sz, "HFP CVSD");
    else if (strcmp(profile, "headset-head-unit-msbc") == 0) snprintf(out, out_sz, "HFP mSBC");
    else if (strcmp(profile, "headset-head-unit") == 0) snprintf(out, out_sz, "HFP / Mic");
    else snprintf(out, out_sz, "%s", profile);
}

static void probe_worker_bt_codecs(cc_probe_snapshot_t *snap) {
    snap->bt_codec_count = 0;
    snap->bt_codec_active = -1;
    snap->bt_codec_card[0] = '\0';
    snap->bt_codec_dev_name[0] = '\0';
    if (!snap->bluetooth_enabled) return;

    char buf[32768] = {0};
    if (run_cmd_capture("pactl -f json list cards 2>/dev/null", buf, sizeof(buf)) <= 0) return;

    struct json_object *root = json_tokener_parse(buf);
    if (!root || !json_object_is_type(root, json_type_array)) {
        if (root) json_object_put(root);
        return;
    }

    int len = json_object_array_length(root);
    for (int i = 0; i < len; i++) {
        struct json_object *card = json_object_array_get_idx(root, i);
        struct json_object *jname = NULL, *jactive = NULL, *jprofiles = NULL, *jprops = NULL;
        if (!json_object_object_get_ex(card, "name", &jname)) continue;
        const char *cname = json_object_get_string(jname);
        if (!cname || strncmp(cname, "bluez_card.", 11) != 0) continue;

        if (!json_object_object_get_ex(card, "profiles", &jprofiles) ||
            !json_object_is_type(jprofiles, json_type_object)) continue;

        const char *active_prof = json_object_object_get_ex(card, "active_profile", &jactive)
                                  ? json_object_get_string(jactive) : "";

        cc_bt_codec_t tmp[10];
        int cnt = 0;
        int act = -1;

        json_object_object_foreach(jprofiles, key, val) {
            if (!key || strcmp(key, "off") == 0) continue;
            struct json_object *javail = NULL;
            if (json_object_is_type(val, json_type_object) &&
                json_object_object_get_ex(val, "available", &javail)) {
                const char *av = json_object_get_string(javail);
                if (av && strcmp(av, "no") == 0) continue;
            }
            if (cnt < 10) {
                snprintf(tmp[cnt].profile, sizeof(tmp[cnt].profile), "%s", key);
                bt_codec_pretty_label(key, tmp[cnt].label, sizeof(tmp[cnt].label));
                memset(&tmp[cnt].rect, 0, sizeof(tmp[cnt].rect));
                if (active_prof && strcmp(key, active_prof) == 0) act = cnt;
                cnt++;
            }
        }

        if (cnt > 1) {
            snprintf(snap->bt_codec_card, sizeof(snap->bt_codec_card), "%s", cname);
            if (json_object_object_get_ex(card, "properties", &jprops) &&
                json_object_is_type(jprops, json_type_object)) {
                struct json_object *jdesc = NULL;
                if (json_object_object_get_ex(jprops, "device.description", &jdesc) ||
                    json_object_object_get_ex(jprops, "api.bluez5.name", &jdesc)) {
                    const char *dn = json_object_get_string(jdesc);
                    if (dn) snprintf(snap->bt_codec_dev_name, sizeof(snap->bt_codec_dev_name), "%s", dn);
                }
            }
            memcpy(snap->bt_codecs, tmp, sizeof(tmp));
            snap->bt_codec_count = cnt;
            snap->bt_codec_active = act;
            break;
        }
    }
    json_object_put(root);
}

static void *cc_probe_worker_thread(void *data) {
    cc_probe_worker_args_t *args = (cc_probe_worker_args_t *)data;
    aurade_control_center_t *cc = args->cc;
    cc_page_t page = args->page;
    bool scan_wifi = args->scan_wifi;
    free(args);

    cc_probe_snapshot_t snap;
    memset(&snap, 0, sizeof(snap));

    // Always pre-fetch Wi-Fi networks (--rescan no takes ~15ms) and Bluetooth devices (~15ms)
    // so opening Control Center or subpages is 100% instant with 0 latency.
    probe_worker_wifi(&snap, true, scan_wifi);
    probe_worker_bluetooth(&snap, true);
    probe_worker_bt_codecs(&snap);
    probe_worker_dark_mode(&snap);
    probe_worker_dnd(&snap);
    probe_worker_brightness(&snap);
    probe_worker_volume(&snap, page == CC_PAGE_SOUND);
    probe_worker_now_playing(&snap);
    probe_worker_battery(&snap);
    probe_worker_hotspot(&snap);

    pthread_mutex_lock(&cc->probe_mutex);
    cc->probe_result = snap;
    cc->probe_has_result = true;
    pthread_mutex_unlock(&cc->probe_mutex);

    uint64_t val = 1;
    ssize_t w = write(cc->probe_event_fd, &val, sizeof(val));
    (void)w;
    return NULL;
}

static void cc_trigger_async_refresh(aurade_control_center_t *cc, bool scan_wifi) {
    if (!cc || cc->probe_event_fd < 0) return;

    pthread_mutex_lock(&cc->probe_mutex);
    if (cc->probe_in_progress) {
        if (scan_wifi) cc->probe_wifi_scan_requested = true;
        pthread_mutex_unlock(&cc->probe_mutex);
        return;
    }
    cc->probe_in_progress = true;
    cc_probe_worker_args_t *args = malloc(sizeof(*args));
    if (!args) {
        cc->probe_in_progress = false;
        pthread_mutex_unlock(&cc->probe_mutex);
        return;
    }
    args->cc = cc;
    args->page = cc->current_page;
    args->scan_wifi = scan_wifi || cc->probe_wifi_scan_requested;
    cc->probe_wifi_scan_requested = false;
    pthread_mutex_unlock(&cc->probe_mutex);

    pthread_t th;
    if (pthread_create(&th, NULL, cc_probe_worker_thread, args) == 0) {
        pthread_detach(th);
    } else {
        free(args);
        pthread_mutex_lock(&cc->probe_mutex);
        cc->probe_in_progress = false;
        pthread_mutex_unlock(&cc->probe_mutex);
    }
}

static void cc_arm_anim(aurade_control_center_t *cc);

static int cc_probe_event_handler(int fd, uint32_t mask, void *data) {
    (void)mask;
    aurade_control_center_t *cc = (aurade_control_center_t *)data;
    uint64_t val = 0;
    ssize_t r = read(fd, &val, sizeof(val));
    (void)r;

    if (!cc) return 0;

    cc_probe_snapshot_t snap;
    bool has_result = false;
    bool request_another = false;

    pthread_mutex_lock(&cc->probe_mutex);
    if (cc->probe_has_result) {
        snap = cc->probe_result;
        has_result = true;
        cc->probe_has_result = false;
    }
    cc->probe_in_progress = false;
    if (cc->probe_wifi_scan_requested) {
        request_another = true;
    }
    pthread_mutex_unlock(&cc->probe_mutex);

    if (has_result) {
        cc->wifi_enabled = snap.wifi_enabled;
        cc->wifi_available = snap.wifi_available;
        snprintf(cc->wifi_ssid, sizeof(cc->wifi_ssid), "%s",
                 snap.wifi_enabled ? snap.wifi_ssid : "");

        cc->bluetooth_enabled = snap.bluetooth_enabled;
        cc->bluetooth_available = snap.bluetooth_available;
        snprintf(cc->bluetooth_device, sizeof(cc->bluetooth_device), "%s",
                 snap.bluetooth_enabled ? snap.bluetooth_device : "");

        if (snap.dark_mode_available) {
            cc->dark_mode = snap.dark_mode;
            cc->dark_mode_available = true;
        }
        if (snap.dnd_available) {
            cc->dnd_enabled = snap.dnd_enabled;
            cc->dnd_available = true;
        }

        // Only update sliders if user is not actively dragging them
        if (cc->dragging != 1 && snap.brightness_available) {
            cc->brightness = snap.brightness;
            cc->brightness_available = true;
        }
        if (cc->dragging != 2 && snap.volume_available) {
            cc->volume = snap.volume;
            cc->volume_muted = snap.volume_muted;
            cc->volume_uses_pactl = snap.volume_uses_pactl;
            cc->volume_available = true;
        }

        cc->np_available = snap.np_available;
        cc->np_active = snap.np_active;
        cc->np_playing = snap.np_playing;
        snprintf(cc->np_title, sizeof(cc->np_title), "%s", snap.np_title);
        snprintf(cc->np_artist, sizeof(cc->np_artist), "%s", snap.np_artist);

        cc->battery_percent = snap.battery_percent;
        cc->battery_charging = snap.battery_charging;
        cc->battery_available = snap.battery_available;
        cc->hotspot_enabled = snap.hotspot_enabled;
        cc->hotspot_available = snap.hotspot_available;

        // Always update cached Wi-Fi and Bluetooth lists so subpages open in 0ms
        if (!snap.wifi_enabled) {
            cc->wifi_count = 0;
        } else if (snap.wifi_count > 0 || cc->wifi_count == 0) {
            cc->wifi_count = snap.wifi_count;
            memcpy(cc->wifi_items, snap.wifi_items, sizeof(cc->wifi_items));
        }

        if (!snap.bluetooth_enabled) {
            cc->bt_count = 0;
            cc->bt_codec_count = 0;
        } else {
            cc->bt_count = snap.bt_count;
            memcpy(cc->bt_items, snap.bt_items, sizeof(cc->bt_items));
            cc->bt_codec_count = snap.bt_codec_count;
            cc->bt_codec_active = snap.bt_codec_active;
            snprintf(cc->bt_codec_card, sizeof(cc->bt_codec_card), "%s", snap.bt_codec_card);
            snprintf(cc->bt_codec_dev_name, sizeof(cc->bt_codec_dev_name), "%s", snap.bt_codec_dev_name);
            memcpy(cc->bt_codecs, snap.bt_codecs, sizeof(cc->bt_codecs));
        }

        if (cc->current_page == CC_PAGE_SOUND || snap.audio_output_count > 0) {
            cc->audio_output_count = snap.audio_output_count;
            memcpy(cc->audio_outputs, snap.audio_outputs, sizeof(cc->audio_outputs));
            cc->audio_input_count = snap.audio_input_count;
            memcpy(cc->audio_inputs, snap.audio_inputs, sizeof(cc->audio_inputs));
            int drag_id = (cc->sub_dragging_app_idx >= 0 && cc->sub_dragging_app_idx < cc->audio_app_count)
                ? cc->audio_apps[cc->sub_dragging_app_idx].index : -1;
            double drag_vol = (drag_id >= 0) ? cc->audio_apps[cc->sub_dragging_app_idx].volume : 0.0;
            cc->audio_app_count = snap.audio_app_count;
            memcpy(cc->audio_apps, snap.audio_apps, sizeof(cc->audio_apps));
            if (drag_id >= 0) {
                for (int i = 0; i < cc->audio_app_count; i++) {
                    if (cc->audio_apps[i].index == drag_id) {
                        cc->audio_apps[i].volume = drag_vol;
                        cc->sub_dragging_app_idx = i;
                        break;
                    }
                }
            }
        }

        if (cc->active) {
            cc_arm_anim(cc);
            control_center_render(cc);
            if (cc->server) schedule_all_outputs(cc->server);
        } else {
            cc->needs_render = true;
        }
    }

    if (request_another) {
        cc_trigger_async_refresh(cc, true);
    }
    return 0;
}

static void refresh_wifi(aurade_control_center_t *cc) {
    cc_trigger_async_refresh(cc, false);
}

static void refresh_bluetooth(aurade_control_center_t *cc) {
    cc_trigger_async_refresh(cc, false);
}

static void refresh_sound(aurade_control_center_t *cc) {
    cc_trigger_async_refresh(cc, false);
}

static void cc_schedule_refresh(aurade_control_center_t *cc, int delay_ms);
static void cc_schedule_np(aurade_control_center_t *cc, int delay_ms);

static bool is_wifi_saved(const char *ssid) {
    if (!ssid || !*ssid) return false;
    char buf[4096] = {0};
    if (run_cmd_capture("nmcli -t -f NAME connection show 2>/dev/null", buf, sizeof(buf)) <= 0) {
        return false;
    }
    char *line = buf;
    while (line && *line) {
        char *next = strchr(line, '\n');
        if (next) *next = '\0';
        if (strcmp(line, ssid) == 0) return true;
        line = next ? next + 1 : NULL;
    }
    return false;
}

static void connect_to_wifi(aurade_control_center_t *cc, const char *ssid, const char *password) {
    if (!ssid || !*ssid) return;

    unlink("/tmp/aurade_wifi_status");
    unlink("/tmp/aurade_wifi_result");

    char cmd[512];
    if (password && *password) {
        char esc_pass[256] = {0};
        char esc_ssid[128] = {0};
        for (int i = 0, j = 0; password[i] && j < 250; i++) {
            if (password[i] == '"' || password[i] == '\\' || password[i] == '$') esc_pass[j++] = '\\';
            esc_pass[j++] = password[i];
        }
        for (int i = 0, j = 0; ssid[i] && j < 120; i++) {
            if (ssid[i] == '"' || ssid[i] == '\\' || ssid[i] == '$') esc_ssid[j++] = '\\';
            esc_ssid[j++] = ssid[i];
        }
        snprintf(cmd, sizeof(cmd),
            "(nmcli dev wifi connect \"%s\" password \"%s\" >/tmp/aurade_wifi_result 2>&1; echo $? >/tmp/aurade_wifi_status) &",
            esc_ssid, esc_pass);
    } else {
        char esc_ssid[128] = {0};
        for (int i = 0, j = 0; ssid[i] && j < 120; i++) {
            if (ssid[i] == '"' || ssid[i] == '\\' || ssid[i] == '$') esc_ssid[j++] = '\\';
            esc_ssid[j++] = ssid[i];
        }
        snprintf(cmd, sizeof(cmd),
            "(nmcli dev wifi connect \"%s\" >/tmp/aurade_wifi_result 2>&1; echo $? >/tmp/aurade_wifi_status) &",
            esc_ssid);
    }

    cc->wifi_connecting = true;
    snprintf(cc->connecting_ssid, sizeof(cc->connecting_ssid), "%s", ssid);
    snprintf(cc->wifi_status_msg, sizeof(cc->wifi_status_msg), "Connecting to %s…", ssid);
    run_cmd_async(cmd);
    cc_arm_anim(cc);
    control_center_render(cc);
    cc_schedule_refresh(cc, 350);
}

static void connect_to_bluetooth(aurade_control_center_t *cc, const char *mac,
                                 const char *name, bool disconnect) {
    if (!cc || !mac || !*mac) return;

    unlink("/tmp/aurade_bt_status");
    unlink("/tmp/aurade_bt_result");

    char cmd[640];
    if (disconnect) {
        snprintf(cmd, sizeof(cmd),
            "(bluetoothctl disconnect %s >/tmp/aurade_bt_result 2>&1; echo $? >/tmp/aurade_bt_status) &",
            mac);
    } else {
        snprintf(cmd, sizeof(cmd),
            "(bluetoothctl pairable on >/dev/null 2>&1; "
            "if bluetoothctl info %s 2>/dev/null | grep -q 'Paired: yes'; then "
            "bluetoothctl trust %s >/dev/null 2>&1; "
            "bluetoothctl --timeout 12 connect %s >/tmp/aurade_bt_result 2>&1; "
            "else "
            "bluetoothctl --agent NoInputNoOutput --timeout 15 pair %s >/tmp/aurade_bt_result 2>&1 && "
            "bluetoothctl trust %s >/dev/null 2>&1 && "
            "bluetoothctl --timeout 12 connect %s >/tmp/aurade_bt_result 2>&1; "
            "fi; "
            "echo $? >/tmp/aurade_bt_status) &",
            mac, mac, mac, mac, mac, mac);
    }

    cc->bt_connecting = true;
    cc->bt_disconnecting = disconnect;
    snprintf(cc->bt_connecting_mac, sizeof(cc->bt_connecting_mac), "%s", mac);
    snprintf(cc->bt_status_msg, sizeof(cc->bt_status_msg), "%s %s…",
             disconnect ? "Disconnecting" : "Connecting to",
             (name && *name) ? name : mac);

    run_cmd_async(cmd);
    cc_arm_anim(cc);
    control_center_render(cc);
    cc_schedule_refresh(cc, 350);
}

static void cc_refresh_all(aurade_control_center_t *cc) {
    if (!cc) return;
    cc_trigger_async_refresh(cc, false);
}

static int cc_refresh_timer_cb(void *data) {
    aurade_control_center_t *cc = data;

    if (cc->wifi_connecting) {
        FILE *fp = fopen("/tmp/aurade_wifi_status", "r");
        if (fp) {
            int exit_code = -1;
            if (fscanf(fp, "%d", &exit_code) == 1) {
                cc->wifi_connecting = false;
                if (exit_code == 0) {
                    cc->password_prompt_open = false;
                    if (cc->connecting_ssid[0]) {
                        snprintf(cc->wifi_ssid, sizeof(cc->wifi_ssid), "%s", cc->connecting_ssid);
                        for (int i = 0; i < cc->wifi_count; i++) {
                            cc->wifi_items[i].active = (strcmp(cc->wifi_items[i].ssid, cc->connecting_ssid) == 0);
                        }
                    }
                    cc->connecting_ssid[0] = '\0';
                    snprintf(cc->wifi_status_msg, sizeof(cc->wifi_status_msg), "Connected!");
                    cc_trigger_async_refresh(cc, false);
                } else {
                    char err[128] = {0};
                    FILE *rfp = fopen("/tmp/aurade_wifi_result", "r");
                    if (rfp) {
                        if (fgets(err, sizeof(err), rfp)) {
                            char *nl = strchr(err, '\n'); if (nl) *nl = '\0';
                        }
                        fclose(rfp);
                    }
                    if (strstr(err, "Secrets were required") != NULL ||
                        strstr(err, "secret") != NULL ||
                        strstr(err, "password") != NULL) {
                        if (!cc->password_prompt_open && cc->connecting_ssid[0]) {
                            cc->password_prompt_open = true;
                            cc->wifi_password[0] = '\0';
                            snprintf(cc->selected_ssid, sizeof(cc->selected_ssid), "%s", cc->connecting_ssid);
                            snprintf(cc->wifi_status_msg, sizeof(cc->wifi_status_msg), "Password required");
                        } else {
                            snprintf(cc->wifi_status_msg, sizeof(cc->wifi_status_msg), "Incorrect password");
                        }
                    } else if (err[0] != '\0') {
                        snprintf(cc->wifi_status_msg, sizeof(cc->wifi_status_msg), "%s", err);
                    } else {
                        snprintf(cc->wifi_status_msg, sizeof(cc->wifi_status_msg), "Connection failed");
                    }
                    cc->connecting_ssid[0] = '\0';
                }
            }
            fclose(fp);
            unlink("/tmp/aurade_wifi_status");
            unlink("/tmp/aurade_wifi_result");
            cc_arm_anim(cc);
            control_center_render(cc);
        }
    }

    if (cc->bt_connecting) {
        FILE *fp = fopen("/tmp/aurade_bt_status", "r");
        if (fp) {
            int exit_code = -1;
            if (fscanf(fp, "%d", &exit_code) == 1) {
                cc->bt_connecting = false;
                if (exit_code == 0) {
                    for (int i = 0; i < cc->bt_count; i++) {
                        if (strcmp(cc->bt_items[i].mac, cc->bt_connecting_mac) == 0) {
                            cc->bt_items[i].connected = !cc->bt_disconnecting;
                            if (!cc->bt_disconnecting) {
                                memcpy(cc->bluetooth_device, cc->bt_items[i].name, sizeof(cc->bluetooth_device));
                                cc->bluetooth_device[sizeof(cc->bluetooth_device) - 1] = '\0';
                            } else if (strcmp(cc->bluetooth_device, cc->bt_items[i].name) == 0) {
                                cc->bluetooth_device[0] = '\0';
                            }
                            break;
                        }
                    }
                    cc->bt_status_msg[0] = '\0';
                    cc_trigger_async_refresh(cc, false);
                } else {
                    if (cc->bt_disconnecting) {
                        snprintf(cc->bt_status_msg, sizeof(cc->bt_status_msg), "Failed to disconnect");
                    } else {
                        char res_buf[256] = {0};
                        FILE *rfp = fopen("/tmp/aurade_bt_result", "r");
                        if (rfp) {
                            size_t rn = fread(res_buf, 1, sizeof(res_buf) - 1, rfp);
                            res_buf[rn] = '\0';
                            fclose(rfp);
                        }
                        if (strstr(res_buf, "br-connection-refused") || strstr(res_buf, "Connection refused")) {
                            snprintf(cc->bt_status_msg, sizeof(cc->bt_status_msg),
                                     "Refused — put device in pairing mode or check multipoint");
                        } else {
                            snprintf(cc->bt_status_msg, sizeof(cc->bt_status_msg),
                                     "Connection failed — ensure device is in pairing mode");
                        }
                    }
                }
                cc->bt_connecting_mac[0] = '\0';
            }
            fclose(fp);
            unlink("/tmp/aurade_bt_status");
            unlink("/tmp/aurade_bt_result");
            cc_arm_anim(cc);
            control_center_render(cc);
        }
    }

    cc_trigger_async_refresh(cc, false);

    if (cc->wifi_connecting || cc->bt_connecting || cc->wifi_scanning || cc->bt_scanning) {
        cc_schedule_refresh(cc, 400);
    } else if (cc->active) {
        cc_schedule_refresh(cc, 2000);
    } else {
        // Control Center is closed: keep background cache warm with low overhead
        cc_schedule_refresh(cc, 30000);
    }
    return 0;
}

static void cc_schedule_refresh(aurade_control_center_t *cc, int delay_ms) {
    if (!cc || !cc->server || !cc->server->wl_display) return;

    if (!cc->refresh_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(cc->server->wl_display);
        cc->refresh_timer = wl_event_loop_add_timer(loop, cc_refresh_timer_cb, cc);
    }
    if (cc->refresh_timer) {
        wl_event_source_timer_update(cc->refresh_timer, delay_ms);
    }
}

static int cc_np_timer_cb(void *data) {
    aurade_control_center_t *cc = data;
    cc_trigger_async_refresh(cc, false);
    if (cc->active && cc->np_timer) {
        wl_event_source_timer_update(cc->np_timer, CC_NP_INTERVAL);
    }
    return 0;
}

static void cc_schedule_np(aurade_control_center_t *cc, int delay_ms) {
    if (!cc || !cc->np_available || !cc->server || !cc->server->wl_display) return;

    if (!cc->np_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(cc->server->wl_display);
        cc->np_timer = wl_event_loop_add_timer(loop, cc_np_timer_cb, cc);
    }
    if (cc->np_timer) {
        wl_event_source_timer_update(cc->np_timer, delay_ms);
    }
}

static void apply_dark_mode(aurade_control_center_t *cc, bool dark) {
    if (!cc->dark_mode_available) return;

    char theme[128] = {0};
    char target[160] = {0};

    if (capture_command("gsettings get org.gnome.desktop.interface gtk-theme 2>/dev/null",
                        theme, sizeof(theme))) {
        unquote(theme);
        const char *needle = dark ? "-Light" : "-Dark";
        const char *replacement = dark ? "-Dark" : "-Light";
        char *pos = strstr(theme, needle);
        if (pos) {
            snprintf(target, sizeof(target), "%.*s%s%s",
                     (int)(pos - theme), theme, replacement, pos + strlen(needle));
        }
    }

    app_launch_command(dark
        ? "gsettings set org.gnome.desktop.interface color-scheme 'prefer-dark'"
        : "gsettings set org.gnome.desktop.interface color-scheme 'prefer-light'");

    bool safe = target[0] != '\0';
    for (const char *p = target; safe && *p; p++) {
        if (!isalnum((unsigned char)*p) && strchr("._+-", *p) == NULL) safe = false;
    }
    if (safe) {
        const char *home = getenv("HOME");
        char theme_path[512] = "";
        bool found_theme = false;
        const char *roots[3] = { "/usr/share/themes", NULL, NULL };
        char user_themes[256] = "", local_themes[256] = "";
        if (home && *home) {
            snprintf(user_themes, sizeof(user_themes), "%s/.themes", home);
            snprintf(local_themes, sizeof(local_themes), "%s/.local/share/themes", home);
            roots[1] = user_themes;
            roots[2] = local_themes;
        }
        for (int r = 0; r < 3 && roots[r]; r++) {
            snprintf(theme_path, sizeof(theme_path), "%s/%s", roots[r], target);
            if (access(theme_path, R_OK) == 0) {
                found_theme = true;
                break;
            }
        }
        if (found_theme) {
            char command[384];
            snprintf(command, sizeof(command),
                     "gsettings set org.gnome.desktop.interface gtk-theme '%s'", target);
            app_launch_command(command);
        }
    }

    cc_schedule_refresh(cc, 250);
}

static void apply_dnd(aurade_control_center_t *cc, bool enabled) {
    if (!cc->dnd_available) return;
    app_launch_command(enabled
        ? "gsettings set org.gnome.desktop.notifications show-banners false"
        : "gsettings set org.gnome.desktop.notifications show-banners true");
    cc_schedule_refresh(cc, 200);
}

static void apply_wifi(aurade_control_center_t *cc, bool enabled) {
    if (!cc->wifi_available) return;
    app_launch_command(enabled ? "nmcli radio wifi on" : "nmcli radio wifi off");
    cc_schedule_refresh(cc, 700);
}

static void apply_bluetooth(aurade_control_center_t *cc, bool enabled) {
    if (!cc->bluetooth_available) return;
    app_launch_command(enabled
        ? "rfkill unblock bluetooth >/dev/null 2>&1; sleep 0.25; (bluetoothctl power on || (sleep 0.45 && bluetoothctl power on)) && bluetoothctl pairable on"
        : "bluetoothctl power off");
    cc_schedule_refresh(cc, enabled ? 1100 : 700);
}

static void cc_probe_backlight_sysfs(aurade_control_center_t *cc) {
    if (!cc || cc->br_sysfs_checked) return;
    cc->br_sysfs_checked = true;
    DIR *dir = opendir("/sys/class/backlight");
    if (!dir) return;
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        char b_path[512], m_path[512];
        snprintf(b_path, sizeof(b_path), "/sys/class/backlight/%s/brightness", entry->d_name);
        snprintf(m_path, sizeof(m_path), "/sys/class/backlight/%s/max_brightness", entry->d_name);
        FILE *fm = fopen(m_path, "r");
        if (!fm) continue;
        long max_v = 0;
        if (fscanf(fm, "%ld", &max_v) == 1 && max_v > 0) {
            snprintf(cc->br_dev_name, sizeof(cc->br_dev_name), "%s", entry->d_name);
            snprintf(cc->br_sysfs_path, sizeof(cc->br_sysfs_path), "%s", b_path);
            cc->br_sysfs_max = max_v;
            cc->br_sysfs_writable = (access(b_path, W_OK) == 0);
            fclose(fm);
            if (strncmp(entry->d_name, "acpi_video", 10) != 0) {
                break; // Prefer native GPU/panel backlight over acpi_video
            }
            continue;
        }
        fclose(fm);
    }
    closedir(dir);
}

static void apply_brightness_live(aurade_control_center_t *cc) {
    if (!cc || !cc->brightness_available) return;
    cc_probe_backlight_sysfs(cc);

    double br = cc->brightness;
    if (br < 0.01) br = 0.01;
    if (br > 1.0) br = 1.0;

    if (cc->br_sysfs_writable && cc->br_sysfs_max > 0) {
        long raw = lround(br * (double)cc->br_sysfs_max);
        if (raw < 1) raw = 1;
        if (raw > cc->br_sysfs_max) raw = cc->br_sysfs_max;
        int fd = open(cc->br_sysfs_path, O_WRONLY | O_CLOEXEC);
        if (fd >= 0) {
            char buf[32];
            int len = snprintf(buf, sizeof(buf), "%ld\n", raw);
            if (len > 0) {
                ssize_t w = write(fd, buf, (size_t)len);
                (void)w;
            }
            close(fd);
            return;
        }
        cc->br_sysfs_writable = false;
    }

    if (cc->br_dev_name[0] && cc->br_sysfs_max > 0) {
        static GDBusConnection *sys_bus = NULL;
        static bool bus_tried = false;
        if (!bus_tried) {
            bus_tried = true;
            sys_bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
        }
        if (sys_bus) {
            long raw = lround(br * (double)cc->br_sysfs_max);
            if (raw < 1) raw = 1;
            if (raw > cc->br_sysfs_max) raw = cc->br_sysfs_max;
            g_dbus_connection_call(sys_bus,
                "org.freedesktop.login1",
                "/org/freedesktop/login1/session/auto",
                "org.freedesktop.login1.Session",
                "SetBrightness",
                g_variant_new("(ssu)", "backlight", cc->br_dev_name, (guint32)raw),
                NULL, G_DBUS_CALL_FLAGS_NONE, -1, NULL, NULL, NULL);
            return;
        }
    }

    int pct = (int)lround(br * 100.0);
    if (pct < 1) pct = 1;
    if (pct > 100) pct = 100;
    char pct_arg[16];
    snprintf(pct_arg, sizeof(pct_arg), "%d%%", pct);
    char *argv[] = {"brightnessctl", "set", pct_arg, NULL};
    g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                  NULL, NULL, NULL, NULL);
}

static void apply_volume_live(aurade_control_center_t *cc) {
    if (!cc || !cc->volume_available) return;
    int pct = (int)lround(cc->volume * 100.0);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    static int s_last_live_vol_pct = -1;
    if (pct == s_last_live_vol_pct) return;
    s_last_live_vol_pct = pct;
    char pct_arg[16];
    snprintf(pct_arg, sizeof(pct_arg), "%d%%", pct);

    if (cc->volume_uses_pactl) {
        char *argv[] = {"pactl", "set-sink-volume", "@DEFAULT_SINK@", pct_arg, NULL};
        g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL);
    } else {
        char *argv[] = {"wpctl", "set-volume", "-l", "1.0", "@DEFAULT_AUDIO_SINK@", pct_arg, NULL};
        g_spawn_async(NULL, argv, NULL, G_SPAWN_SEARCH_PATH | G_SPAWN_STDOUT_TO_DEV_NULL | G_SPAWN_STDERR_TO_DEV_NULL,
                      NULL, NULL, NULL, NULL);
    }
}

static void apply_brightness(aurade_control_center_t *cc) {
    if (!cc->brightness_available) return;
    apply_brightness_live(cc);
    if (cc->server) {
        session_state_set_brightness(&cc->server->state, cc->brightness);
    }
    cc_schedule_refresh(cc, 300);
}

static void apply_volume(aurade_control_center_t *cc) {
    if (!cc->volume_available) return;
    int pct = (int)lround(cc->volume * 100.0);
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;

    char command[320];
    if (cc->volume_uses_pactl) {
        snprintf(command, sizeof(command),
                 "pactl set-sink-mute @DEFAULT_SINK@ 0; "
                 "pactl set-sink-volume @DEFAULT_SINK@ %d%%", pct);
    } else {
        snprintf(command, sizeof(command),
                 "wpctl set-mute @DEFAULT_AUDIO_SINK@ 0; "
                 "wpctl set-volume @DEFAULT_AUDIO_SINK@ %d%%", pct);
    }
    cc->volume_muted = false;
    app_launch_command(command);
    if (cc->server) {
        session_state_set_sink_volume(&cc->server->state, cc->server->current_audio_sink, cc->volume, false);
    }
    cc_schedule_refresh(cc, 220);
}

static void toggle_mute(aurade_control_center_t *cc) {
    if (!cc->volume_available) return;

    if (cc->volume_muted) {
        if (cc->volume < 0.02) cc->volume = 0.30;
        apply_volume(cc);
    } else {
        cc->volume_muted = true;
        if (cc->volume_uses_pactl) {
            app_launch_command("pactl set-sink-mute @DEFAULT_SINK@ 1");
        } else {
            app_launch_command("wpctl set-mute @DEFAULT_AUDIO_SINK@ 1");
        }
        if (cc->server) {
            session_state_set_sink_volume(&cc->server->state, cc->server->current_audio_sink, cc->volume, true);
        }
        cc_schedule_refresh(cc, 220);
    }
}

static void set_slider_from_x(aurade_control_center_t *cc, double panel_x, int slider) {
    cc_layout_t L = cc_layout(cc);
    cc_rect_t tr = slider == 1 ? L.display_track : L.sound_track;
    if (tr.w <= 0.0) return;

    double value = (panel_x - tr.x) / tr.w;
    if (value < 0.0) value = 0.0;
    if (value > 1.0) value = 1.0;

    if (slider == 1) {
        cc->brightness = value;
    } else {
        cc->volume = value;
    }
}

static void dismiss_control_center(aurade_control_center_t *cc) {
    if (!cc || !cc->server) return;
    server_handle_gesture_begin(cc->server, ACTION_CONTROL_CENTER);
    server_handle_gesture_update(cc->server, 350.0, 0, 1.0);
    server_handle_gesture_end(cc->server, false, 500.0, 0);
}

static void media_command(aurade_control_center_t *cc, const char *command) {
    app_launch_command(command);
    cc_schedule_np(cc, 250);
}

// ---------------------------------------------------------------------------
// Hit testing
// ---------------------------------------------------------------------------

static int cc_module_at(const cc_layout_t *L, double x, double y) {
    if (x < 0 || y < 0 || x > CC_WIDTH || y > L->panel_h) return CC_MODULE_NONE;

    if (L->css_grid_mode) {
        if (cc_hit(x, y, L->wifi_row)) {
            if (cc_hit(x, y, L->wifi_badge)) return CC_MODULE_WIFI_TOGGLE;
            return CC_MODULE_WIFI;
        }
        if (cc_hit(x, y, L->bt_row)) return CC_MODULE_BLUETOOTH;
        if (cc_hit(x, y, L->hotspot_row)) return CC_MODULE_HOTSPOT;
        if (cc_hit(x, y, L->focus)) return CC_MODULE_FOCUS;
        if (cc_hit(x, y, L->aura_connect_tile)) return CC_MODULE_AURA_CONNECT;
        if (cc_hit(x, y, L->screen_kbd_tile)) return CC_MODULE_SCREEN_KEYBOARD;
        if (cc_hit(x, y, L->display_detail)) return CC_MODULE_DISPLAY_DETAIL;
        if (cc_hit(x, y, L->display_track) || cc_hit(x, y, L->display)) return CC_MODULE_DISPLAY;
        if (cc_hit(x, y, L->sound_detail)) return CC_MODULE_SOUND_DETAIL;
        if (cc_hit(x, y, L->sound_track) || cc_hit(x, y, L->sound)) return CC_MODULE_SOUND;
        if (L->show_now_playing && cc_hit(x, y, L->np)) {
            if (cc_hit(x, y, L->np_prev)) return CC_MODULE_PREV;
            if (cc_hit(x, y, L->np_play)) return CC_MODULE_PLAY;
            if (cc_hit(x, y, L->np_next)) return CC_MODULE_NEXT;
            return CC_MODULE_NP_CARD;
        }
        if (cc_hit(x, y, L->darkmode_tile)) return CC_MODULE_DARK_MODE;
        if (cc_hit(x, y, L->footer_battery)) return CC_MODULE_BATTERY;
        if (cc_hit(x, y, L->footer_settings)) return CC_MODULE_SETTINGS;
        if (cc_hit(x, y, L->screenshot_tile)) return CC_MODULE_SCREENSHOT;
        return CC_MODULE_NONE;
    }

    if (cc_hit(x, y, L->conn)) {
        if (cc_hit(x, y, L->wifi_badge)) return CC_MODULE_WIFI_TOGGLE;
        if (cc_hit(x, y, L->wifi_row)) return CC_MODULE_WIFI;
        if (cc_hit(x, y, L->bt_badge)) return CC_MODULE_BLUETOOTH_TOGGLE;
        if (cc_hit(x, y, L->bt_row)) return CC_MODULE_BLUETOOTH;
        if (cc_hit(x, y, L->hotspot_badge) || cc_hit(x, y, L->hotspot_row)) return CC_MODULE_HOTSPOT;
        return CC_MODULE_NONE;
    }

    if (cc_hit(x, y, L->focus)) return CC_MODULE_FOCUS;

    if (cc_hit(x, y, L->aura_connect_tile)) return CC_MODULE_AURA_CONNECT;
    if (cc_hit(x, y, L->screen_kbd_tile)) return CC_MODULE_SCREEN_KEYBOARD;

    if (cc_hit(x, y, L->display_detail)) return CC_MODULE_DISPLAY_DETAIL;
    if (cc_hit(x, y, L->display_track) || cc_hit(x, y, L->display)) return CC_MODULE_DISPLAY;

    if (cc_hit(x, y, L->sound_detail)) return CC_MODULE_SOUND_DETAIL;
    if (cc_hit(x, y, L->sound_track) || cc_hit(x, y, L->sound)) return CC_MODULE_SOUND;

    if (L->show_now_playing && cc_hit(x, y, L->np)) {
        if (cc_hit(x, y, L->np_prev)) return CC_MODULE_PREV;
        if (cc_hit(x, y, L->np_play)) return CC_MODULE_PLAY;
        if (cc_hit(x, y, L->np_next)) return CC_MODULE_NEXT;
        return CC_MODULE_NP_CARD;
    }

    if (cc_hit(x, y, L->footer_battery)) return CC_MODULE_BATTERY;
    if (cc_hit(x, y, L->footer_settings)) return CC_MODULE_SETTINGS;

    return CC_MODULE_NONE;
}

static void cc_panel_origin(const aurade_control_center_t *cc, double *ox, double *oy) {
    double px = (cc->screen_width - CC_MARGIN_RIGHT) - CC_WIDTH;
    double py = TOPBAR_HEIGHT + CC_MARGIN_TOP;
    const style_rule_t *sr_cc = (cc && cc->server) ? styles_get(cc->server->styles, "control-center", STYLE_STATE_NORMAL) : NULL;
    bool topbar_bottom = (cc && cc->server && cc->server->topbar && topbar_is_bottom(cc->server->topbar));
    bool bottom = topbar_bottom;
    if (sr_cc && sr_cc->has_position) {
        if (sr_cc->position == STYLE_POS_BOTTOM_RIGHT || sr_cc->position == STYLE_POS_BOTTOM_LEFT || sr_cc->position == STYLE_POS_BOTTOM) {
            bottom = true;
        } else {
            bottom = false;
        }
        if (sr_cc->position == STYLE_POS_BOTTOM_LEFT || sr_cc->position == STYLE_POS_TOP_LEFT) {
            px = sr_cc->has_margin_left ? (double)sr_cc->margin_left : 12.0;
        } else if (sr_cc->has_margin_right) {
            px = (cc->screen_width - (double)sr_cc->margin_right) - CC_WIDTH;
        }
    } else if (sr_cc && sr_cc->has_margin_right) {
        px = (cc->screen_width - (double)sr_cc->margin_right) - CC_WIDTH;
    }
    if (bottom) {
        double ph = (cc->anim_panel_h > 100.0) ? cc->anim_panel_h : cc_layout(cc).panel_h;
        double mb = (sr_cc && sr_cc->has_margin_bottom) ? (double)sr_cc->margin_bottom : 72.0;
        py = cc->screen_height - ph - mb;
        if (py < 8.0) py = 8.0;
    } else {
        double top_off = topbar_bottom ? 0.0 : TOPBAR_HEIGHT;
        double mt = (sr_cc && sr_cc->has_margin_top) ? (double)sr_cc->margin_top : CC_MARGIN_TOP;
        py = top_off + mt;
    }
    if (ox) *ox = px;
    if (oy) *oy = py;
}

static void cc_to_panel_coords(const aurade_control_center_t *cc, double x, double y,
                               double *px, double *py) {
    double ox = 0.0, oy = 0.0;
    cc_panel_origin(cc, &ox, &oy);
    if (px) *px = x - ox;
    if (py) *py = y - oy;
}

// ---------------------------------------------------------------------------
// Public API
// ---------------------------------------------------------------------------

bool control_center_is_open(const aurade_control_center_t *cc) {
    return cc && cc->active;
}

int control_center_width(const aurade_control_center_t *cc) {
    (void)cc;
    return (int)lround(CC_WIDTH + 2.0 * CC_SHADOW_PAD);
}

int control_center_height(const aurade_control_center_t *cc) {
    if (!cc) return (int)lround(CC_MAX_PANEL_H + 2.0 * CC_SHADOW_PAD);
    if (cc->anim_panel_h > 100.0) {
        return (int)lround(cc->anim_panel_h + 2.0 * CC_SHADOW_PAD);
    }
    cc_layout_t L = cc_layout(cc);
    return (int)lround(L.panel_h + 2.0 * CC_SHADOW_PAD);
}

static bool playerctl_available(void) {
    return (access("/usr/bin/playerctl", X_OK) == 0 ||
            access("/bin/playerctl", X_OK) == 0 ||
            access("/usr/local/bin/playerctl", X_OK) == 0);
}

static int cc_anim_tick(void *data) {
    aurade_control_center_t *cc = data;
    if (!cc) return 0;

    bool more = false;
    uint64_t now = cc_now_ms();

    if (cc->wifi_scanning && now >= cc->wifi_scan_until_ms) {
        cc->wifi_scanning = false;
        cc_trigger_async_refresh(cc, false);
    }
    if (cc->bt_scanning && now >= cc->bt_scan_until_ms) {
        cc->bt_scanning = false;
        cc_trigger_async_refresh(cc, false);
    }

    // 1. Page transition animation
    if (cc->page_anim < 1.0) {
        cc->page_anim += 0.14;
        if (cc->page_anim >= 1.0) {
            cc->page_anim = 1.0;
            cc->prev_page = cc->current_page;
        } else {
            more = true;
        }
    }

    // 2. Smooth panel height morphing
    double target_h = cc_layout(cc).panel_h;
    if (cc->anim_panel_h <= 0.0) {
        cc->anim_panel_h = target_h;
    } else if (fabs(cc->anim_panel_h - target_h) > 0.6) {
        cc->anim_panel_h += (target_h - cc->anim_panel_h) * 0.30;
        more = true;
    } else {
        cc->anim_panel_h = target_h;
    }

    // 3. Toggle switch thumb animations
    double target_wifi_tog = cc->wifi_enabled ? 1.0 : 0.0;
    if (fabs(cc->wifi_toggle_pos - target_wifi_tog) > 0.01) {
        cc->wifi_toggle_pos += (target_wifi_tog - cc->wifi_toggle_pos) * 0.30;
        more = true;
    } else {
        cc->wifi_toggle_pos = target_wifi_tog;
    }

    double target_bt_tog = cc->bluetooth_enabled ? 1.0 : 0.0;
    if (fabs(cc->bt_toggle_pos - target_bt_tog) > 0.01) {
        cc->bt_toggle_pos += (target_bt_tog - cc->bt_toggle_pos) * 0.30;
        more = true;
    } else {
        cc->bt_toggle_pos = target_bt_tog;
    }

    // 4. Row hover fade animations
    for (int i = 0; i < 24; i++) {
        double target_a = (cc->sub_hover_row == i) ? 1.0 : 0.0;
        if (fabs(cc->row_hover_alpha[i] - target_a) > 0.02) {
            cc->row_hover_alpha[i] += (target_a - cc->row_hover_alpha[i]) * 0.34;
            more = true;
        } else {
            cc->row_hover_alpha[i] = target_a;
        }
    }

    // 5. Activity spinner rotation
    if (cc->wifi_connecting || cc->bt_connecting || cc->wifi_scanning || cc->bt_scanning) {
        cc->spinner_phase += 0.36;
        if (cc->spinner_phase > 2.0 * M_PI) cc->spinner_phase -= 2.0 * M_PI;
        more = true;
    }

    if (cc->active) {
        cc->needs_render = true;
        if (cc->server) schedule_all_outputs(cc->server);
    }

    if (more && cc->anim_timer) {
        wl_event_source_timer_update(cc->anim_timer, 16);
    }
    return 0;
}

static void cc_request_render(aurade_control_center_t *cc) {
    if (!cc) return;
    cc->needs_render = true;
    if (cc->server) schedule_all_outputs(cc->server);
}

static void cc_arm_anim(aurade_control_center_t *cc) {
    if (!cc || !cc->server || !cc->server->wl_display) return;
    if (!cc->anim_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(cc->server->wl_display);
        cc->anim_timer = wl_event_loop_add_timer(loop, cc_anim_tick, cc);
    }
    if (cc->anim_timer) {
        wl_event_source_timer_update(cc->anim_timer, 16);
    }
}

static void cc_navigate_to(aurade_control_center_t *cc, cc_page_t page) {
    if (!cc || cc->current_page == page) return;
    cc->prev_page = cc->current_page;
    cc->current_page = page;
    cc->page_anim = 0.0;
    cc->page_anim_dir = (page == CC_PAGE_MAIN) ? -1 : 1;
    cc->sub_hover_row = -1;
    cc->sub_hover_back = false;
    cc->sub_hover_toggle = false;
    cc->sub_hover_scan = false;
    cc->sub_hover_settings = false;
    for (int i = 0; i < 24; i++) cc->row_hover_alpha[i] = 0.0;
    cc_arm_anim(cc);
}

aurade_control_center_t *control_center_create(aurade_server_t *server) {
    aurade_control_center_t *cc = calloc(1, sizeof(*cc));
    if (!cc) return NULL;
    cc->server = server;
    cc->screen_width = server->screen_width > 0 ? server->screen_width : 1920;
    cc->screen_height = server->screen_height > 0 ? server->screen_height : 1080;
    cc->progress = 0.0;
    cc->active = false;
    cc->hover = CC_MODULE_NONE;
    cc->pressed = CC_MODULE_NONE;
    cc->sub_hover_row = -1;

    pthread_mutex_init(&cc->probe_mutex, NULL);
    cc->probe_event_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (cc->probe_event_fd >= 0 && server && server->wl_display) {
        struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
        cc->probe_event_source = wl_event_loop_add_fd(loop, cc->probe_event_fd, WL_EVENT_READABLE,
                                                      cc_probe_event_handler, cc);
    }

    cc->wifi_available = true;
    cc->bluetooth_available = true;
    cc->dark_mode_available = true;
    cc->dnd_available = true;
    cc->brightness_available = true;
    cc->volume_available = true;
    cc->wifi_enabled = true;
    cc->bluetooth_enabled = false;
    cc->dark_mode = true;
    cc->dnd_enabled = false;
    cc->brightness = 0.85;
    cc->volume = 0.70;
    cc->battery_percent = 100;
    cc->battery_charging = false;
    cc->battery_available = true;
    cc->hotspot_available = true;
    cc->hotspot_enabled = false;
    cc->aura_connect_enabled = true;
    cc->screen_keyboard_enabled = false;
    cc->wifi_ssid[0] = '\0';
    cc->bluetooth_device[0] = '\0';
    cc->np_available = playerctl_available();
    cc->sub_dragging_app_idx = -1;
    cc->sub_hover_app_mute = -1;

    // Fast direct sysfs read for initial brightness
    read_sysfs_brightness(&cc->brightness);

    // Populate initial Wi-Fi & Bluetooth state immediately (~25ms total) so Control Center
    // never shows placeholder text and has all connected devices & lists ready from frame 0.
    cc_probe_snapshot_t init_snap;
    memset(&init_snap, 0, sizeof(init_snap));
    probe_worker_wifi(&init_snap, true, false);
    probe_worker_bluetooth(&init_snap, true);
    probe_worker_battery(&init_snap);
    cc->wifi_available = init_snap.wifi_available;
    cc->wifi_enabled = init_snap.wifi_enabled;
    snprintf(cc->wifi_ssid, sizeof(cc->wifi_ssid), "%s", init_snap.wifi_ssid);
    cc->wifi_count = init_snap.wifi_count;
    memcpy(cc->wifi_items, init_snap.wifi_items, sizeof(cc->wifi_items));

    cc->bluetooth_available = init_snap.bluetooth_available;
    cc->bluetooth_enabled = init_snap.bluetooth_enabled;
    snprintf(cc->bluetooth_device, sizeof(cc->bluetooth_device), "%s", init_snap.bluetooth_device);
    cc->bt_count = init_snap.bt_count;
    memcpy(cc->bt_items, init_snap.bt_items, sizeof(cc->bt_items));

    if (init_snap.battery_available) {
        cc->battery_available = true;
        cc->battery_percent = init_snap.battery_percent;
        cc->battery_charging = init_snap.battery_charging;
    }

    cc->page_anim = 1.0;
    cc->prev_page = CC_PAGE_MAIN;
    cc->wifi_toggle_pos = cc->wifi_enabled ? 1.0 : 0.0;
    cc->bt_toggle_pos = cc->bluetooth_enabled ? 1.0 : 0.0;
    cc->anim_panel_h = cc_layout(cc).panel_h;

    if (nvg_renderer_available()) {
        cc->nvg_buf = nvg_buffer_create(control_center_width(cc),
                                        (int)lround(CC_MAX_PANEL_H + 2.0 * CC_SHADOW_PAD));
    }
    cc->scene_buffer = wlr_scene_buffer_create(server->overlay_tree, NULL);
    wlr_scene_node_set_enabled(&cc->scene_buffer->node, false);

    cc->blur_node = wlr_scene_blur_create(server->overlay_tree, (int)CC_WIDTH, (int)CC_MAX_PANEL_H);
    if (cc->blur_node) {
        wlr_scene_node_place_below(&cc->blur_node->node, &cc->scene_buffer->node);
        wlr_scene_node_set_enabled(&cc->blur_node->node, false);
        wlr_scene_blur_set_corner_radius(cc->blur_node, CC_RADIUS);
        wlr_scene_blur_set_liquid_glass(cc->blur_node, server->config.glass_control_center.liquid_glass);
    }
    for (int i = 0; i < CC_MAX_TILE_BLURS; i++) {
        cc->tile_blurs[i] = wlr_scene_blur_create(server->overlay_tree, 64, 64);
        if (cc->tile_blurs[i]) {
            wlr_scene_node_place_below(&cc->tile_blurs[i]->node, &cc->scene_buffer->node);
            wlr_scene_node_set_enabled(&cc->tile_blurs[i]->node, false);
            wlr_scene_blur_set_liquid_glass(cc->tile_blurs[i], server->config.glass_control_center.liquid_glass);
        }
    }

    control_center_render(cc);
    cc_schedule_refresh(cc, 100);
    return cc;
}

void control_center_resize(aurade_control_center_t *cc, int width, int height) {
    if (!cc) return;
    cc->screen_width = width;
    cc->screen_height = height;
    if (cc->active) control_center_update_progress(cc, cc->progress);
}

static void cc_apply_transform(aurade_control_center_t *cc, double p);

void control_center_begin(aurade_control_center_t *cc) {
    if (!cc) return;
    cc->active = true;
    cc->hover = CC_MODULE_NONE;
    cc->pressed = CC_MODULE_NONE;
    double target_h = cc_layout(cc).panel_h;
    if (cc->needs_render || fabs(cc->anim_panel_h - target_h) > 0.5) {
        cc->anim_panel_h = target_h;
        control_center_render(cc);
    } else {
        cc->anim_panel_h = target_h;
    }
    wlr_scene_node_set_enabled(&cc->scene_buffer->node, true);
    // Place the panel at progress 0 before the first frame so it can never
    // flash at the scene origin when a gesture starts.
    cc_apply_transform(cc, 0.0);
    if (cc->server && cc->server->topbar) topbar_render(cc->server->topbar);

    // Cached state is already rendered immediately; trigger background refresh
    // to catch any changes since the last background poll.
    cc_trigger_async_refresh(cc, false);
    cc_schedule_refresh(cc, 1500);
    cc_schedule_np(cc, 120);
}

/* Liquid droplet transform for Control Center anchored at the topbar icon.
 * Driven directly by the gesture/spring progress `p` (from server->config.spring),
 * so stiffness, damping and mass from System Settings -> Gestures -> Physics & Spring
 * control the motion naturally without artificial extra bounce. */
static void cc_apply_transform(aurade_control_center_t *cc, double p) {
    if (p < 0.0) p = 0.0;
    double p_clamped = p > 1.0 ? 1.0 : p;
    double overshoot = p > 1.0 ? (p - 1.0) : 0.0;
    if (overshoot > 0.15) overshoot = 0.15;

    const style_rule_t *sr_cc = (cc && cc->server) ? styles_get(cc->server->styles, "control-center", STYLE_STATE_NORMAL) : NULL;
    bool css_anim = sr_cc && (sr_cc->has_translate_y || sr_cc->has_translate_x || sr_cc->has_scale);
    bool settled_open = (fabs(p - 1.0) < 0.0005);
    double sy = settled_open ? 1.0 : (0.18 + 0.82 * pow(p_clamped, 0.80) + overshoot * 0.45);
    double sx = settled_open ? 1.0 : (0.28 + 0.72 * pow(p_clamped, 1.15) + overshoot * 0.35);
    double dy = settled_open ? 0.0 : (-12.0 * (1.0 - p_clamped) + overshoot * 6.0);
    double dx = 0.0;
    double extra_r = settled_open ? 0.0 : (22.0 * pow(1.0 - p_clamped, 1.5));
    if (css_anim && !settled_open) {
        double s0 = sr_cc->has_scale ? sr_cc->anim_scale : 0.92;
        if (s0 < 0.1) s0 = 0.1;
        double e = pow(p_clamped, 0.72);
        sx = sy = s0 + (1.0 - s0) * e + overshoot * 0.12;
        dy = sr_cc->has_translate_y ? (sr_cc->anim_ty * (1.0 - e)) : 0.0;
        dx = sr_cc->has_translate_x ? (sr_cc->anim_tx * (1.0 - e)) : 0.0;
        extra_r = 0.0;
    }

    double opacity = settled_open ? 1.0 : fmin(1.0, pow(p_clamped, 0.58) * 1.20);

    int bw = control_center_width(cc);
    int bh = (int)lround(CC_MAX_PANEL_H + 2.0 * CC_SHADOW_PAD);
    int dw = settled_open ? bw : (int)lround((double)bw * sx);
    int dh = settled_open ? bh : (int)lround((double)bh * sy);
    if (dw < 4) dw = 4;
    if (dh < 4) dh = 4;

    wlr_scene_buffer_set_dest_size(cc->scene_buffer, dw, dh);
    glass_element_t gcc = cc->server ? cc->server->config.glass_control_center : (glass_element_t){ 0.85, 1.0, true };
    double base_op = gcc.opacity;
    if (base_op < 0.05) base_op = 0.05;
    wlr_scene_buffer_set_opacity(cc->scene_buffer, (float)(opacity * base_op / 0.85 > 1.0 ? 1.0 : opacity * (base_op / 0.85)));

    double ox = 0.0, oy = 0.0;
    cc_panel_origin(cc, &ox, &oy);
    double rest_x = ox - CC_SHADOW_PAD;
    double rest_y = oy - CC_SHADOW_PAD;
    double anchor_x = (cc->server && cc->server->topbar && cc->server->topbar->cc_w > 0.0)
        ? (cc->server->topbar->cc_x + cc->server->topbar->cc_w * 0.5)
        : (cc->screen_width - CC_MARGIN_RIGHT - 28.0);
    double ax = (anchor_x - rest_x) / (double)bw;
    if (ax < 0.04) ax = 0.04;
    if (ax > 0.96) ax = 0.96;

    bool is_bottom_pos = (cc->server && cc->server->topbar && topbar_is_bottom(cc->server->topbar));
    if (sr_cc && sr_cc->has_position) {
        is_bottom_pos = (sr_cc->position == STYLE_POS_BOTTOM_RIGHT ||
                         sr_cc->position == STYLE_POS_BOTTOM_LEFT ||
                         sr_cc->position == STYLE_POS_BOTTOM);
    }

    double node_x = settled_open ? rest_x : (rest_x + ax * (double)bw * (1.0 - sx) + dx);
    double node_y;
    if (settled_open) {
        node_y = rest_y;
    } else if (is_bottom_pos || (css_anim && sr_cc->has_translate_y && sr_cc->anim_ty > 0.0)) {
        // Anchor to bottom edge of panel so it rises smoothly up from the bottom shelf
        double ph = (cc->anim_panel_h > 100.0) ? cc->anim_panel_h : (double)bh;
        node_y = rest_y + ph * (1.0 - sy) + (1.0 - opacity) * 20.0;
    } else {
        node_y = rest_y + dy;
    }
    wlr_scene_node_set_position(&cc->scene_buffer->node, (int)lround(node_x),
                                (int)lround(node_y));

    if (cc->blur_node) {
        int px = (int)lround(node_x + sx * CC_SHADOW_PAD);
        int py = (int)lround(node_y + sy * CC_SHADOW_PAD);
        int pw = settled_open ? (int)lround(CC_WIDTH) : (int)lround(CC_WIDTH * sx);
        int ph = settled_open ? (int)lround(cc->anim_panel_h) : (int)lround(cc->anim_panel_h * sy);
        if (pw < 4) pw = 4;
        if (ph < 4) ph = 4;
        int rad = settled_open ? (int)lround(CC_RADIUS) : (int)lround(CC_RADIUS * fmin(sx, sy) + extra_r);
        int max_r = (pw < ph ? pw : ph) / 2;
        if (rad > max_r) rad = max_r;
        if (rad < 0) rad = 0;

        wlr_scene_blur_set_size(cc->blur_node, pw, ph);
        wlr_scene_blur_set_corner_radius(cc->blur_node, rad);
        wlr_scene_node_set_position(&cc->blur_node->node, px, py);
        wlr_scene_blur_set_alpha(cc->blur_node, (float)opacity);
        wlr_scene_blur_set_liquid_glass(cc->blur_node, gcc.liquid_glass);
        bool cc_glass = (gcc.blur > 0.01 || gcc.liquid_glass);
        bool outer_blur = control_center_uses_outer_blur(cc);
        wlr_scene_blur_set_strength(cc->blur_node, (float)(gcc.blur * opacity));
        wlr_scene_node_set_enabled(&cc->blur_node->node,
                                   cc->active && (opacity > 0.05) && cc_glass && outer_blur);

        // Per-tile hardware Liquid Glass blur for floating CSS grid layouts (macOS 26 Tahoe)
        bool show_tile_blurs = cc->active && (opacity > 0.05) && cc_glass && !outer_blur;
        if (show_tile_blurs) {
            cc_layout_t L = cc_layout_for_page(cc, CC_PAGE_MAIN);
            const aurade_styles_t *st = cc->server ? cc->server->styles : NULL;
            struct { cc_rect_t r; const char *sel; float def_rad; } tiles[13] = {
                { L.wifi_row,          "cc-wifi",       (float)(L.wifi_row.h * 0.5) },
                { L.bt_row,            "cc-bluetooth",  (float)(fmin(L.bt_row.w, L.bt_row.h) * 0.5) },
                { L.hotspot_row,       "cc-hotspot",    (float)(L.hotspot_row.w * 0.5) },
                { L.np,                "cc-media",      26.0f },
                { L.focus,             "cc-dnd",        (float)(L.focus.h * 0.5) },
                { L.aura_connect_tile, "cc-connect",    (float)(L.aura_connect_tile.w * 0.5) },
                { L.screen_kbd_tile,   "cc-osk",        (float)(L.screen_kbd_tile.w * 0.5) },
                { L.display,           "cc-display",    (float)(L.display.h * 0.5) },
                { L.sound,             "cc-sound",      (float)(L.sound.h * 0.5) },
                { L.darkmode_tile,     "cc-darkmode",   (float)(L.darkmode_tile.w * 0.5) },
                { L.footer_battery,    "cc-battery",    (float)(L.footer_battery.w * 0.5) },
                { L.footer_settings,   "cc-settings",   (float)(L.footer_settings.w * 0.5) },
                { L.screenshot_tile,   "cc-screenshot", (float)(L.screenshot_tile.w * 0.5) },
            };
            for (int i = 0; i < CC_MAX_TILE_BLURS; i++) {
                struct wlr_scene_blur *tb = cc->tile_blurs[i];
                if (!tb) continue;
                if (i >= 13 || tiles[i].r.w <= 1.0 || tiles[i].r.h <= 1.0) {
                    wlr_scene_node_set_enabled(&tb->node, false);
                    continue;
                }
                const style_rule_t *tsr = st ? styles_get(st, tiles[i].sel, STYLE_STATE_NORMAL) : NULL;
                float tr = tiles[i].def_rad;
                if (tsr && tsr->has_border_radius) tr = tsr->border_radius;
                if (tsr && tsr->has_shape) {
                    if (strcasecmp(tsr->shape, "circle") == 0 || strcasecmp(tsr->shape, "pill") == 0) {
                        tr = (float)(fmin(tiles[i].r.w, tiles[i].r.h) * 0.5);
                    }
                }
                int tx = (int)lround(node_x + sx * (CC_SHADOW_PAD + tiles[i].r.x));
                int ty = (int)lround(node_y + sy * (CC_SHADOW_PAD + tiles[i].r.y));
                int tw = (int)lround(tiles[i].r.w * sx);
                int th = (int)lround(tiles[i].r.h * sy);
                if (tw < 4) tw = 4;
                if (th < 4) th = 4;
                int irad = (int)lround(tr * fmin(sx, sy));
                int mmax = (tw < th ? tw : th) / 2;
                if (irad > mmax) irad = mmax;
                if (irad < 0) irad = 0;
                wlr_scene_blur_set_size(tb, tw, th);
                wlr_scene_blur_set_corner_radius(tb, irad);
                wlr_scene_node_set_position(&tb->node, tx, ty);
                wlr_scene_blur_set_alpha(tb, (float)opacity);
                wlr_scene_blur_set_liquid_glass(tb, gcc.liquid_glass);
                wlr_scene_blur_set_strength(tb, (float)(gcc.blur * opacity));
                wlr_scene_node_set_enabled(&tb->node, true);
            }
        } else {
            for (int i = 0; i < CC_MAX_TILE_BLURS; i++) {
                if (cc->tile_blurs[i]) wlr_scene_node_set_enabled(&cc->tile_blurs[i]->node, false);
            }
        }
    }
}

bool control_center_uses_outer_blur(const aurade_control_center_t *cc) {
    if (!cc) return false;
    if (cc->current_page != CC_PAGE_MAIN) return true;
    cc_layout_t L = cc_layout_for_page(cc, CC_PAGE_MAIN);
    return !L.floating_container;
}

void control_center_update_progress(aurade_control_center_t *cc, double progress) {
    if (!cc || !cc->active) return;
    cc->progress = progress;

    if (progress <= 0.001) {
        wlr_scene_node_set_enabled(&cc->scene_buffer->node, false);
        wlr_scene_buffer_set_opacity(cc->scene_buffer, 1.0f);
        if (cc->blur_node) {
            wlr_scene_node_set_enabled(&cc->blur_node->node, false);
            wlr_scene_blur_set_alpha(cc->blur_node, 1.0f);
        }
        for (int i = 0; i < CC_MAX_TILE_BLURS; i++) {
            if (cc->tile_blurs[i]) {
                wlr_scene_node_set_enabled(&cc->tile_blurs[i]->node, false);
                wlr_scene_blur_set_alpha(cc->tile_blurs[i], 1.0f);
            }
        }
        cc->active = false;
        cc->hover = CC_MODULE_NONE;
        cc->pressed = CC_MODULE_NONE;
        cc->dragging = 0;
        if (cc->np_timer) wl_event_source_timer_update(cc->np_timer, 0);
        if (cc->server && cc->server->topbar) topbar_render(cc->server->topbar);
        return;
    }

    wlr_scene_node_set_enabled(&cc->scene_buffer->node, true);
    cc_apply_transform(cc, progress);
}

void control_center_end(aurade_control_center_t *cc, bool opened) {
    if (!cc) return;
    cc->active = opened;
    cc->progress = opened ? cc->progress : 0.0;

    if (!opened) {
        cc_schedule_refresh(cc, 3500);
        if (cc->np_timer) wl_event_source_timer_update(cc->np_timer, 0);
        if (cc->anim_timer) wl_event_source_timer_update(cc->anim_timer, 0);
        cc->hover = CC_MODULE_NONE;
        cc->pressed = CC_MODULE_NONE;
        cc->dragging = 0;
        cc->current_page = CC_PAGE_MAIN;
        cc->prev_page = CC_PAGE_MAIN;
        cc->page_anim = 1.0;
        cc->password_prompt_open = false;
        cc->wifi_password[0] = '\0';
        cc->wifi_status_msg[0] = '\0';
        cc->bt_status_msg[0] = '\0';
        cc->sub_dragging_slider = false;
        cc->sub_dragging_app_idx = -1;
        cc->sub_hover_app_mute = -1;
        cc->sub_hover_row = -1;
        cc->anim_panel_h = cc_layout(cc).panel_h;
        cc->dirty_slider = 0;
        cc->needs_render = true;
        wlr_scene_node_set_enabled(&cc->scene_buffer->node, false);
        wlr_scene_buffer_set_opacity(cc->scene_buffer, 1.0f);
        if (cc->blur_node) {
            wlr_scene_node_set_enabled(&cc->blur_node->node, false);
            wlr_scene_blur_set_alpha(cc->blur_node, 1.0f);
        }
        for (int i = 0; i < CC_MAX_TILE_BLURS; i++) {
            if (cc->tile_blurs[i]) {
                wlr_scene_node_set_enabled(&cc->tile_blurs[i]->node, false);
                wlr_scene_blur_set_alpha(cc->tile_blurs[i], 1.0f);
            }
        }
        if (cc->server && cc->server->topbar) topbar_render(cc->server->topbar);
    } else {
        cc_schedule_refresh(cc, 1500);
        cc_schedule_np(cc, 120);
    }
}

// ---------------------------------------------------------------------------
// GPU NanoVG Renderer for Control Center (exact visual parity)
// ---------------------------------------------------------------------------

static inline NVGcolor nvg_cc_col(cc_color_t c) {
    return nvgRGBAf((float)c.r, (float)c.g, (float)c.b, (float)c.a);
}

static void nvg_cc_card(NVGcontext *vg, cc_rect_t r, cc_color_t fill, cc_color_t border) {
    float x = (float)r.x, y = (float)r.y, w = (float)r.w, h = (float)r.h, rad = (float)CC_CARD_RADIUS;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, w, h, rad);
    nvgFillColor(vg, nvg_cc_col(fill));
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, rad - 0.5f);
    nvgStrokeColor(vg, nvg_cc_col(border));
    nvgStrokeWidth(vg, 0.8f);
    nvgStroke(vg);
}

static void nvg_cc_icon(NVGcontext *vg, cc_icon_kind_t kind, float cx, float cy, float size, cc_color_t c) {
    NVGcolor col = nvg_cc_col(c);
    switch (kind) {
        case CC_ICON_WIFI:            nvg_draw_wifi_icon(vg, cx, cy, size, col); break;
        case CC_ICON_BLUETOOTH:       nvg_draw_bluetooth_icon(vg, cx, cy, size, col); break;
        case CC_ICON_HOTSPOT:         nvg_draw_hotspot_icon(vg, cx, cy, size, col); break;
        case CC_ICON_MOON:            nvg_draw_moon_icon(vg, cx, cy, size, col); break;
        case CC_ICON_DND:             nvg_draw_half_circle_icon(vg, cx, cy, size, col); break;
        case CC_ICON_SUN:             nvg_draw_sun_icon(vg, cx, cy, size, col); break;
        case CC_ICON_SPEAKER:         nvg_draw_speaker_icon(vg, cx, cy, size, col); break;
        case CC_ICON_AURA_CONNECT:    nvg_draw_aura_connect_icon(vg, cx, cy, size, col); break;
        case CC_ICON_SCREEN_KEYBOARD: nvg_draw_screen_keyboard_icon(vg, cx, cy, size, col); break;
        case CC_ICON_DISPLAY_BADGE:   nvg_draw_display_badge_icon(vg, cx, cy, size, col); break;
        case CC_ICON_AIRPLAY_AUDIO:   nvg_draw_airplay_audio_icon(vg, cx, cy, size, col); break;
        case CC_ICON_USER_PROFILE:    nvg_draw_user_profile_icon(vg, cx, cy, size, col); break;
        case CC_ICON_ACCESSIBILITY:   nvg_draw_accessibility_icon(vg, cx, cy, size, col); break;
        case CC_ICON_GEAR:            nvg_draw_gear_icon(vg, cx, cy, size, col); break;
        case CC_ICON_SLIDERS:         nvg_draw_sliders_icon(vg, cx, cy, size, col); break;
        case CC_ICON_NOTE:            nvg_draw_music_note_icon(vg, cx, cy, size, col); break;
        case CC_ICON_PREV: {
            float sz = size * 0.45f;
            nvgFillColor(vg, col);
            nvgBeginPath(vg);
            nvgRect(vg, cx - sz * 0.85f, cy - sz * 0.7f, sz * 0.28f, sz * 1.4f);
            nvgFill(vg);
            nvgBeginPath(vg);
            nvgMoveTo(vg, cx + sz * 0.8f, cy - sz * 0.7f);
            nvgLineTo(vg, cx - sz * 0.35f, cy);
            nvgLineTo(vg, cx + sz * 0.8f, cy + sz * 0.7f);
            nvgClosePath(vg);
            nvgFill(vg);
            break;
        }
        case CC_ICON_PLAY: {
            float sz = size * 0.48f;
            nvgFillColor(vg, col);
            nvgBeginPath(vg);
            nvgMoveTo(vg, cx - sz * 0.55f, cy - sz * 0.72f);
            nvgLineTo(vg, cx + sz * 0.75f, cy);
            nvgLineTo(vg, cx - sz * 0.55f, cy + sz * 0.72f);
            nvgClosePath(vg);
            nvgFill(vg);
            break;
        }
        case CC_ICON_PAUSE: {
            float sz = size * 0.45f;
            nvgFillColor(vg, col);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, cx - sz * 0.65f, cy - sz * 0.7f, sz * 0.44f, sz * 1.4f, 1.5f);
            nvgRoundedRect(vg, cx + sz * 0.21f, cy - sz * 0.7f, sz * 0.44f, sz * 1.4f, 1.5f);
            nvgFill(vg);
            break;
        }
        case CC_ICON_NEXT: {
            float sz = size * 0.45f;
            nvgFillColor(vg, col);
            nvgBeginPath(vg);
            nvgMoveTo(vg, cx - sz * 0.8f, cy - sz * 0.7f);
            nvgLineTo(vg, cx + sz * 0.35f, cy);
            nvgLineTo(vg, cx - sz * 0.8f, cy + sz * 0.7f);
            nvgClosePath(vg);
            nvgFill(vg);
            nvgBeginPath(vg);
            nvgRect(vg, cx + sz * 0.55f, cy - sz * 0.7f, sz * 0.28f, sz * 1.4f);
            nvgFill(vg);
            break;
        }
        default: break;
    }
}

static void nvg_cc_spinner(NVGcontext *vg, float cx, float cy, float r, double phase, cc_color_t col) {
    nvgSave(vg);
    nvgLineCap(vg, NVG_ROUND);
    nvgStrokeWidth(vg, 1.6f);
    for (int i = 0; i < 8; i++) {
        float ang = (float)((2.0 * M_PI * i) / 8.0 + phase);
        float fade = (float)(i + 1) / 8.0f;
        float a = (float)col.a * (0.18f + 0.82f * fade * fade);
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx + cosf(ang) * r * 0.44f, cy + sinf(ang) * r * 0.44f);
        nvgLineTo(vg, cx + cosf(ang) * r * 0.96f, cy + sinf(ang) * r * 0.96f);
        nvgStrokeColor(vg, nvgRGBAf((float)col.r, (float)col.g, (float)col.b, a));
        nvgStroke(vg);
    }
    nvgRestore(vg);
}

static void nvg_cc_checkmark(NVGcontext *vg, float cx, float cy, float size, cc_color_t col) {
    float s = size * 0.45f;
    nvgSave(vg);
    nvgStrokeColor(vg, nvg_cc_col(col));
    nvgStrokeWidth(vg, 1.8f);
    nvgLineCap(vg, NVG_ROUND);
    nvgLineJoin(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - s * 0.85f, cy);
    nvgLineTo(vg, cx - s * 0.20f, cy + s * 0.65f);
    nvgLineTo(vg, cx + s * 0.90f, cy - s * 0.60f);
    nvgStroke(vg);
    nvgRestore(vg);
}

static void nvg_cc_toggle_switch(NVGcontext *vg, float x, float y, float w, float h, double pos, bool hovered) {
    float p = (float)(pos < 0.0 ? 0.0 : (pos > 1.0 ? 1.0 : pos));
    float r = h * 0.5f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, w, h, r);
    float cr = (1.0f - p) * 0.35f + p * 0.16f;
    float cg = (1.0f - p) * 0.37f + p * 0.52f;
    float cb = (1.0f - p) * 0.42f + p * 0.98f;
    float ca = (1.0f - p) * (hovered ? 0.55f : 0.45f) + p * (hovered ? 1.0f : 0.92f);
    nvgFillColor(vg, nvgRGBAf(cr, cg, cb, ca));
    nvgFill(vg);
    float kr = r - 2.0f;
    float kx = x + r + p * (w - h);
    nvgBeginPath(vg);
    nvgCircle(vg, kx, y + r, kr);
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.98f));
    nvgFill(vg);
}

static void nvg_cc_back_button(NVGcontext *vg, float x, float y, float w, float h, bool hovered, const cc_theme_t *t) {
    if (hovered) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, w, h, 8.0f);
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.12f));
        nvgFill(vg);
    }
    nvg_draw_back_chevron_icon(vg, x + 10.0f, y + h * 0.5f, nvg_cc_col(t->text));
    nvg_draw_text(vg, "Back", 12.0f, false, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  x + 20.0f, y + h * 0.5f, false, true);
}

static void nvg_cc_scan_button(NVGcontext *vg, cc_sub_rect_t r, bool scanning, bool hovered, double phase, const cc_theme_t *t) {
    float cx = (float)(r.x + r.w * 0.5), cy = (float)(r.y + r.h * 0.5);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, (float)(r.w * 0.5));
    nvgFillColor(vg, t->dark
        ? nvgRGBAf(1.0f, 1.0f, 1.0f, hovered ? 0.18f : 0.08f)
        : nvgRGBAf(0.0f, 0.0f, 0.0f, hovered ? 0.14f : 0.06f));
    nvgFill(vg);
    if (scanning) {
        nvg_cc_spinner(vg, cx, cy, 6.0f, phase, t->text);
    } else {
        float rad = 5.5f;
        float start_a = 0.55f;
        float end_a = (float)(2.0 * M_PI) - 0.55f;
        float ex = cx + cosf(end_a) * rad;
        float ey = cy + sinf(end_a) * rad;
        nvgSave(vg);
        nvgStrokeColor(vg, nvg_cc_col(t->text));
        nvgStrokeWidth(vg, 1.6f);
        nvgLineCap(vg, NVG_ROUND);
        nvgLineJoin(vg, NVG_ROUND);
        nvgBeginPath(vg);
        nvgArc(vg, cx, cy, rad, start_a, end_a, NVG_CW);
        nvgStroke(vg);
        /* Crisp clockwise arrowhead at (ex, ey) */
        nvgBeginPath(vg);
        nvgMoveTo(vg, ex - 3.4f, ey + 0.6f);
        nvgLineTo(vg, ex + 0.2f, ey + 0.8f);
        nvgLineTo(vg, ex + 0.4f, ey - 2.9f);
        nvgStroke(vg);
        nvgRestore(vg);
    }
}

static void nvg_cc_panel(NVGcontext *vg, float w, float h, const cc_theme_t *t) {
    nvgBeginPath(vg);
    nvgRoundedRect(vg, 0.0f, 0.0f, w, h, (float)CC_RADIUS);
    nvgFillPaint(vg, nvgLinearGradient(vg, 0, 0, 0, h, nvg_cc_col(t->panel_top), nvg_cc_col(t->panel_bottom)));
    nvgFill(vg);

    float sheen_h = h * 0.35f;
    if (sheen_h > 90.0f) sheen_h = 90.0f;
    nvgSave(vg);
    nvgScissor(vg, 0.0f, 0.0f, w, sheen_h);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, 0.0f, 0.0f, w, h, (float)CC_RADIUS);
    nvgFillPaint(vg, nvgLinearGradient(vg, 0, 0, 0, sheen_h,
                                       nvgRGBAf(1.0f, 1.0f, 1.0f, (t->dark ? 0.14f : 0.28f) * 0.20f),
                                       nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f)));
    nvgFill(vg);
    nvgRestore(vg);

    nvg_draw_refractive_glass_rim(vg, 0.0f, 0.0f, w, h, (float)CC_RADIUS, t->dark ? 0.55f : 0.85f);
}

static void nvg_cc_draw_badge(NVGcontext *vg, cc_rect_t b, const cc_theme_t *t, bool on, bool available,
                              cc_icon_kind_t icon, float icon_sz) {
    float cx = (float)(b.x + b.w * 0.5), cy = (float)(b.y + b.h * 0.5), rad = (float)(b.w * 0.5);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, rad);
    if (!available) nvgFillColor(vg, nvg_cc_col(cc_fade(t->badge_off, 0.55)));
    else if (on) nvgFillColor(vg, nvg_cc_col(t->accent_blue));
    else nvgFillColor(vg, nvg_cc_col(t->badge_off));
    nvgFill(vg);

    if (on && available) {
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, rad - 0.5f);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.35f));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    } else {
        nvg_draw_refractive_glass_rim(vg, (float)b.x, (float)b.y, (float)b.w, (float)b.h, rad, 0.38f);
    }

    cc_color_t glyph = !available ? cc_fade(t->text_faint, 0.8)
                       : (on ? cc_rgba(1.0, 1.0, 1.0, 1.0) : t->badge_off_glyph);
    nvg_cc_icon(vg, icon, cx, cy, icon_sz, glyph);
}

static void nvg_cc_draw_conn_item(NVGcontext *vg, cc_rect_t row, cc_rect_t badge, const cc_theme_t *t,
                                  cc_icon_kind_t icon, const char *title, const char *status,
                                  bool enabled, bool available, bool busy, double spinner_phase,
                                  bool row_hover, bool pressed) {
    if (row_hover || pressed) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, (float)row.x + 4.0f, (float)row.y + 3.0f, (float)row.w - 8.0f, (float)row.h - 6.0f, 13.0f);
        nvgFillColor(vg, nvg_cc_col(pressed ? t->card_pressed : t->card_hover));
        nvgFill(vg);
    }
    nvg_cc_draw_badge(vg, badge, t, enabled, available, icon, 15.0f);

    float tx = (float)(badge.x + badge.w + 10.0);
    float max_w = (float)(row.x + row.w - tx - 18.0);
    cc_color_t tc = available ? t->text : cc_fade(t->text, 0.45);
    cc_color_t sc = busy ? cc_rgba(0.82, 0.85, 0.90, 0.94)
                         : (available ? t->text_dim : cc_fade(t->text_dim, 0.55));
    nvg_draw_text_clamped(vg, title, 12.0f, true, (float)tc.r, (float)tc.g, (float)tc.b, (float)tc.a,
                          tx, (float)(row.y + row.h * 0.5 - 7.0), max_w);
    nvg_draw_text_clamped(vg, status, 10.0f, false, (float)sc.r, (float)sc.g, (float)sc.b, (float)sc.a,
                          tx, (float)(row.y + row.h * 0.5 + 8.0), max_w);

    if (busy) {
        nvg_cc_spinner(vg, (float)(row.x + row.w - 13.0), (float)(row.y + row.h * 0.5), 6.0f,
                       spinner_phase, cc_rgba(0.82, 0.85, 0.90, 0.94));
    } else {
        nvg_draw_chevron_icon(vg, (float)(row.x + row.w - 12.0), (float)(row.y + row.h * 0.5),
                              nvg_cc_col(cc_fade(t->text_dim, 0.7)));
    }
}

static void nvg_cc_tahoe_glass_shape(NVGcontext *vg, cc_rect_t r, float rad,
                                     const style_rule_t *sr, const style_rule_t *sr_card,
                                     const cc_theme_t *t, bool hov, bool pre, bool active);

static void nvg_cc_draw_slider_card(NVGcontext *vg, cc_rect_t r, cc_rect_t tr, cc_rect_t det,
                                    const cc_theme_t *t, cc_icon_kind_t slider_icon,
                                    cc_icon_kind_t detail_icon, const char *title,
                                    double value, bool muted, bool available,
                                    bool det_hov, bool det_pre) {
    float card_r = (float)(r.h * 0.5);
    nvg_cc_tahoe_glass_shape(vg, r, card_r, NULL, NULL, t, false, false, false);

    if (title && *title) {
        nvg_draw_text(vg, title, 12.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                      (float)r.x + 18.0f, (float)r.y + 14.0f, false, true);
    }

    if (value < 0.0) value = 0.0;
    if (value > 1.0) value = 1.0;

    float tx = (float)tr.x, ty = (float)tr.y, tw = (float)tr.w, th = (float)tr.h;
    float cap_r = th * 0.5f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, tx, ty, tw, th, cap_r);
    nvgFillColor(vg, t->dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.14f) : nvgRGBAf(0.0f, 0.0f, 0.0f, 0.10f));
    nvgFill(vg);

    float min_knob_x = tx + 36.0f;
    float max_knob_x = tx + tw - cap_r;
    if (min_knob_x > max_knob_x) min_knob_x = tx + cap_r;
    float knob_cx = min_knob_x + (max_knob_x - min_knob_x) * (float)value;
    float knob_cy = ty + cap_r;
    float knob_r = cap_r - 2.0f;

    if (available && value > 0.001) {
        float fill_w = (knob_cx + cap_r) - tx;
        if (fill_w < th) fill_w = th;
        if (fill_w > tw) fill_w = tw;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, tx, ty, fill_w, th, cap_r);
        nvgFillColor(vg, muted
                         ? nvg_cc_col(t->fill_muted)
                         : (t->dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.88f)
                                    : nvgRGBAf(1.0f, 1.0f, 1.0f, 0.96f)));
        nvgFill(vg);
    }

    nvg_draw_refractive_glass_rim(vg, tx, ty, tw, th, cap_r, t->dark ? 0.34f : 0.48f);

    if (available) {
        nvgBeginPath(vg);
        nvgCircle(vg, knob_cx, knob_cy + 1.0f, knob_r);
        nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.16f));
        nvgFill(vg);

        nvgBeginPath(vg);
        nvgCircle(vg, knob_cx, knob_cy, knob_r);
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 1.0f));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.10f));
        nvgStrokeWidth(vg, 0.8f);
        nvgStroke(vg);
    }

    float icon_cx = tx + 16.0f;
    bool over_fill = available && (knob_cx > icon_cx + 8.0f) && !muted;
    cc_color_t on_fill = cc_rgba(0.10, 0.12, 0.14, 0.92);
    cc_color_t ic = !available ? cc_fade(t->text_faint, 0.8)
                    : (muted ? cc_fade(t->text_dim, 0.6)
                             : (over_fill ? on_fill : t->badge_off_glyph));
    nvg_cc_icon(vg, slider_icon, icon_cx, knob_cy, 16.0f, ic);

    float det_r = (float)(det.h * 0.5);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, (float)det.x, (float)det.y, (float)det.w, (float)det.h, det_r);
    nvgFillColor(vg, nvg_cc_col((det_hov || det_pre) ? (det_pre ? t->card_pressed : t->card_hover) : t->badge_off));
    nvgFill(vg);
    nvg_draw_refractive_glass_rim(vg, (float)det.x, (float)det.y, (float)det.w, (float)det.h, det_r,
                                  t->dark ? 0.36f : 0.50f);
    nvg_cc_icon(vg, detail_icon, (float)(det.x + det.w * 0.5), (float)(det.y + det.h * 0.5), 15.0f,
                det_hov ? t->text : t->badge_off_glyph);
}

static const char *cc_wifi_status(const aurade_control_center_t *cc) {
    if (!cc->wifi_available) return "Unavailable";
    if (!cc->wifi_enabled) return "Off";
    if (cc->wifi_connecting && cc->connecting_ssid[0]) return "Connecting…";
    if (cc->wifi_ssid[0]) return cc->wifi_ssid;
    return "Not Connected";
}

static const char *cc_bluetooth_status(const aurade_control_center_t *cc) {
    if (!cc->bluetooth_available) return "Unavailable";
    if (!cc->bluetooth_enabled) return "Off";
    if (cc->bt_connecting) return cc->bt_disconnecting ? "Disconnecting…" : "Connecting…";
    if (cc->bluetooth_device[0]) return cc->bluetooth_device;
    return "On";
}

static const char *cc_hotspot_status(const aurade_control_center_t *cc) {
    if (!cc->hotspot_available) return "Unavailable";
    if (cc->hotspot_enabled) return "On";
    return "Off";
}

static void nvg_cc_tahoe_glass_shape(NVGcontext *vg, cc_rect_t r, float rad,
                                     const style_rule_t *sr, const style_rule_t *sr_card,
                                     const cc_theme_t *t,
                                     bool hovered, bool pressed, bool solid_active) {
    float x = (float)r.x, y = (float)r.y, w = (float)r.w, h = (float)r.h;
    if (w <= 1.0f || h <= 1.0f) return;
    if (sr && sr->has_border_radius) rad = sr->border_radius;
    else if (sr_card && sr_card->has_border_radius) rad = sr_card->border_radius;
    if (sr && sr->has_shape) {
        if (strcasecmp(sr->shape, "circle") == 0 || strcasecmp(sr->shape, "pill") == 0) {
            rad = fminf(w, h) * 0.5f;
        }
    }
    if (rad > fminf(w, h) * 0.5f) rad = fminf(w, h) * 0.5f;

    nvg_draw_drop_shadow(vg, x, y + 2.0f, w, h, rad, 14.0f, solid_active ? 0.16f : 0.22f);

    const style_rule_t *bg_sr = (sr && (sr->has_bg || sr->has_bg_grad)) ? sr
                              : ((sr_card && (sr_card->has_bg || sr_card->has_bg_grad)) ? sr_card : NULL);

    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, w, h, rad);
    if (solid_active) {
        float dim = pressed ? 0.88f : (hovered ? 0.96f : 1.0f);
        nvgFillColor(vg, nvgRGBAf(dim, dim, dim, 0.96f));
    } else if (bg_sr && bg_sr->has_bg_grad) {
        nvgFillPaint(vg, nvgLinearGradient(vg, x, y, x, y + h,
                                           nvgRGBAf(bg_sr->bg_grad_start.r, bg_sr->bg_grad_start.g, bg_sr->bg_grad_start.b, bg_sr->bg_grad_start.a),
                                           nvgRGBAf(bg_sr->bg_grad_end.r, bg_sr->bg_grad_end.g, bg_sr->bg_grad_end.b, bg_sr->bg_grad_end.a)));
    } else if (bg_sr && bg_sr->has_bg) {
        float boost = pressed ? 0.12f : (hovered ? 0.06f : 0.0f);
        nvgFillColor(vg, nvgRGBAf(fminf(1.0f, bg_sr->bg.r + boost), fminf(1.0f, bg_sr->bg.g + boost),
                                  fminf(1.0f, bg_sr->bg.b + boost), fminf(1.0f, bg_sr->bg.a + boost * 0.5f)));
    } else {
        float alpha = pressed ? 0.44f : (hovered ? 0.38f : 0.34f);
        nvgFillColor(vg, t->dark ? nvgRGBAf(0.11f, 0.13f, 0.17f, alpha)
                                 : nvgRGBAf(0.95f, 0.96f, 0.99f, alpha + 0.14f));
    }
    nvgFill(vg);

    // Crisp Liquid Glass refractive rim (subtle diagonal specular highlight, no white fog cap)
    const style_rule_t *bd_sr = (sr && sr->has_border_color) ? sr
                              : ((sr_card && sr_card->has_border_color) ? sr_card : NULL);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, rad);
    if (bd_sr && !solid_active) {
        nvgStrokePaint(vg, nvgLinearGradient(vg, x, y, x + w * 0.35f, y + h,
                                             nvgRGBAf(bd_sr->border_color.r, bd_sr->border_color.g, bd_sr->border_color.b,
                                                      fminf(1.0f, bd_sr->border_color.a * 1.25f)),
                                             nvgRGBAf(bd_sr->border_color.r, bd_sr->border_color.g, bd_sr->border_color.b,
                                                      bd_sr->border_color.a * 0.35f)));
        nvgStrokeWidth(vg, bd_sr->has_border_width ? bd_sr->border_width : 1.0f);
    } else {
        nvgStrokePaint(vg, nvgLinearGradient(vg, x, y, x + w * 0.35f, y + h,
                                             nvgRGBAf(1.0f, 1.0f, 1.0f, solid_active ? 0.65f : 0.36f),
                                             nvgRGBAf(1.0f, 1.0f, 1.0f, solid_active ? 0.20f : 0.10f)));
        nvgStrokeWidth(vg, 1.0f);
    }
    nvgStroke(vg);
}

static void nvg_cc_draw_tahoe_slider(NVGcontext *vg, cc_rect_t card, cc_rect_t track, cc_rect_t detail,
                                     const style_rule_t *sr, const style_rule_t *sr_card,
                                     const cc_theme_t *t,
                                     cc_icon_kind_t icon_kind, cc_icon_kind_t detail_icon,
                                     const char *title, double value, bool muted, bool available,
                                     bool detail_hover, bool detail_press) {
    nvg_cc_tahoe_glass_shape(vg, card, 26.0f, sr, sr_card, t, false, false, false);
    float fg_r = t->dark ? 1.0f : 0.10f;
    float fg_g = t->dark ? 1.0f : 0.12f;
    float fg_b = t->dark ? 1.0f : 0.16f;
    nvg_draw_text(vg, title, 12.5f, true, fg_r, fg_g, fg_b, 0.94f,
                  (float)(card.x + 20.0), (float)(card.y + 18.0), false, true);

    double v = available ? value : 0.0;
    if (v < 0.0) v = 0.0;
    if (v > 1.0) v = 1.0;

    float cy = (float)(track.y + track.h * 0.5);
    float tx = (float)track.x;
    float tw = (float)track.w;
    float th = 4.5f;

    // Small icon left, larger icon right of track
    nvg_cc_icon(vg, icon_kind, (float)(card.x + 23.0), cy, 12.5f, cc_rgba(fg_r, fg_g, fg_b, muted ? 0.45 : 0.88));
    nvg_cc_icon(vg, icon_kind, (float)(tx + tw + 17.0), cy, 16.0f, cc_rgba(fg_r, fg_g, fg_b, muted ? 0.45 : 0.92));

    // Track background
    nvgBeginPath(vg);
    nvgRoundedRect(vg, tx, cy - th * 0.5f, tw, th, th * 0.5f);
    nvgFillColor(vg, t->dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.24f) : nvgRGBAf(0.0f, 0.0f, 0.0f, 0.16f));
    nvgFill(vg);

    // Filled track
    float fill_w = (float)(tw * v);
    if (fill_w > 1.0f && !muted) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, tx, cy - th * 0.5f, fill_w, th, th * 0.5f);
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.96f));
        nvgFill(vg);
    }

    // White circular knob
    float kx = tx + fill_w;
    float kr = 9.0f;
    nvg_draw_drop_shadow(vg, kx - kr, cy - kr + 1.0f, kr * 2.0f, kr * 2.0f, kr, 6.0f, 0.32f);
    nvgBeginPath(vg);
    nvgCircle(vg, kx, cy, kr);
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.98f));
    nvgFill(vg);

    if (detail.w > 1.0 && detail.h > 1.0) {
        float dcx = (float)(detail.x + detail.w * 0.5);
        float dcy = (float)(detail.y + detail.h * 0.5);
        float dr = (float)(detail.w * 0.5);
        nvgBeginPath(vg);
        nvgCircle(vg, dcx, dcy, dr);
        nvgFillColor(vg, t->dark
            ? nvgRGBAf(1.0f, 1.0f, 1.0f, detail_press ? 0.32f : (detail_hover ? 0.24f : 0.16f))
            : nvgRGBAf(0.0f, 0.0f, 0.0f, detail_press ? 0.18f : (detail_hover ? 0.12f : 0.08f)));
        nvgFill(vg);
        nvgStrokeColor(vg, t->dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.28f) : nvgRGBAf(0.0f, 0.0f, 0.0f, 0.14f));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
        nvg_cc_icon(vg, detail_icon, dcx, dcy, 14.0f, cc_rgba(fg_r, fg_g, fg_b, 0.94));
    }
}

static void nvg_cc_draw_grid_main(NVGcontext *vg, const cc_layout_t *L, const cc_theme_t *t,
                                  const aurade_control_center_t *cc) {
    const aurade_styles_t *st = (cc->server && cc->server->styles && cc->server->styles->enabled)
                                ? cc->server->styles : NULL;
    const style_rule_t *sr_card = st ? styles_get(st, "control-center-card", STYLE_STATE_NORMAL) : NULL;
    float fg_r = t->dark ? 1.0f : 0.08f;
    float fg_g = t->dark ? 1.0f : 0.10f;
    float fg_b = t->dark ? 1.0f : 0.14f;
    NVGcolor badge_off = t->dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.18f) : nvgRGBAf(0.0f, 0.0f, 0.0f, 0.09f);

    // 1. Wi-Fi Pill
    if (L->wifi_row.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-wifi", STYLE_STATE_NORMAL) : NULL;
        bool hov = (cc->hover == CC_MODULE_WIFI || cc->hover == CC_MODULE_WIFI_TOGGLE);
        bool prs = (cc->pressed == CC_MODULE_WIFI || cc->pressed == CC_MODULE_WIFI_TOGGLE);
        nvg_cc_tahoe_glass_shape(vg, L->wifi_row, (float)(L->wifi_row.h * 0.5), sr, sr_card, t, hov, prs, false);
        float bcx = (float)(L->wifi_badge.x + L->wifi_badge.w * 0.5);
        float bcy = (float)(L->wifi_badge.y + L->wifi_badge.h * 0.5);
        float br = (float)(L->wifi_badge.w * 0.5);
        nvgBeginPath(vg);
        nvgCircle(vg, bcx, bcy, br);
        if (cc->wifi_enabled) {
            NVGpaint bp = nvgLinearGradient(vg, bcx - br, bcy - br, bcx + br, bcy + br,
                                            nvgRGBAf(0.30f, 0.62f, 1.0f, 0.86f),
                                            nvgRGBAf(0.10f, 0.40f, 0.90f, 0.78f));
            nvgFillPaint(vg, bp);
        } else {
            nvgFillColor(vg, badge_off);
        }
        nvgFill(vg);
        nvg_draw_refractive_glass_rim(vg, bcx - br, bcy - br, br * 2.0f, br * 2.0f, br, 0.55f);
        cc_color_t ic = cc->wifi_enabled ? cc_rgba(1.0, 1.0, 1.0, 0.98) : cc_rgba(fg_r, fg_g, fg_b, 0.85);
        nvg_cc_icon(vg, CC_ICON_WIFI, bcx, bcy, 19.0f, ic);
        float tx = (float)(L->wifi_badge.x + L->wifi_badge.w + 10.0);
        float mw = (float)(L->wifi_row.x + L->wifi_row.w - tx - 14.0);
        nvg_draw_text_clamped(vg, "Wi-Fi", 13.0f, true, fg_r, fg_g, fg_b, 0.98f, tx, bcy - 8.0f, mw);
        nvg_draw_text_clamped(vg, cc_wifi_status(cc), 11.0f, false, fg_r, fg_g, fg_b, 0.84f, tx, bcy + 9.0f, mw);
    }

    // 2. Bluetooth Pill (2x1 like Wi-Fi) or Circle (1x1 if customized via CSS)
    if (L->bt_row.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-bluetooth", STYLE_STATE_NORMAL) : NULL;
        bool on = cc->bluetooth_enabled && cc->bluetooth_available;
        bool hov = (cc->hover == CC_MODULE_BLUETOOTH || cc->hover == CC_MODULE_BLUETOOTH_TOGGLE);
        bool prs = (cc->pressed == CC_MODULE_BLUETOOTH || cc->pressed == CC_MODULE_BLUETOOTH_TOGGLE);
        if (L->bt_row.w > L->bt_row.h * 1.25) {
            nvg_cc_tahoe_glass_shape(vg, L->bt_row, (float)(L->bt_row.h * 0.5), sr, sr_card, t, hov, prs, false);
            float bcx = (float)(L->bt_badge.x + L->bt_badge.w * 0.5);
            float bcy = (float)(L->bt_badge.y + L->bt_badge.h * 0.5);
            float br = (float)(L->bt_badge.w * 0.5);
            nvgBeginPath(vg);
            nvgCircle(vg, bcx, bcy, br);
            if (on) {
                NVGpaint bp = nvgLinearGradient(vg, bcx - br, bcy - br, bcx + br, bcy + br,
                                                nvgRGBAf(0.30f, 0.62f, 1.0f, 0.86f),
                                                nvgRGBAf(0.10f, 0.40f, 0.90f, 0.78f));
                nvgFillPaint(vg, bp);
            } else {
                nvgFillColor(vg, badge_off);
            }
            nvgFill(vg);
            nvg_draw_refractive_glass_rim(vg, bcx - br, bcy - br, br * 2.0f, br * 2.0f, br, 0.55f);
            cc_color_t ic = on ? cc_rgba(1.0, 1.0, 1.0, 0.98) : cc_rgba(fg_r, fg_g, fg_b, 0.85);
            nvg_cc_icon(vg, CC_ICON_BLUETOOTH, bcx, bcy, 19.0f, ic);
            float tx = (float)(L->bt_badge.x + L->bt_badge.w + 10.0);
            float mw = (float)(L->bt_row.x + L->bt_row.w - tx - 14.0);
            nvg_draw_text_clamped(vg, "Bluetooth", 13.0f, true, fg_r, fg_g, fg_b, 0.98f, tx, bcy - 8.0f, mw);
            nvg_draw_text_clamped(vg, cc_bluetooth_status(cc), 11.0f, false, fg_r, fg_g, fg_b, 0.84f, tx, bcy + 9.0f, mw);
        } else {
            nvg_cc_tahoe_glass_shape(vg, L->bt_row, (float)(L->bt_row.w * 0.5), sr, sr_card, t, hov, prs, on);
            nvg_cc_icon(vg, CC_ICON_BLUETOOTH, (float)(L->bt_row.x + L->bt_row.w * 0.5),
                        (float)(L->bt_row.y + L->bt_row.h * 0.5), 24.0f, on ? t->accent : cc_rgba(fg_r, fg_g, fg_b, 0.92));
        }
    }

    // 3. Hotspot Circle
    if (L->hotspot_row.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-hotspot", STYLE_STATE_NORMAL) : NULL;
        bool on = cc->hotspot_enabled;
        bool hov = (cc->hover == CC_MODULE_HOTSPOT);
        bool prs = (cc->pressed == CC_MODULE_HOTSPOT);
        nvg_cc_tahoe_glass_shape(vg, L->hotspot_row, (float)(L->hotspot_row.w * 0.5), sr, sr_card, t, hov, prs, on);
        nvg_cc_icon(vg, CC_ICON_HOTSPOT, (float)(L->hotspot_row.x + L->hotspot_row.w * 0.5),
                    (float)(L->hotspot_row.y + L->hotspot_row.h * 0.5), 24.0f, on ? t->accent : cc_rgba(fg_r, fg_g, fg_b, 0.92));
    }

    // 4. Media / Now Playing 2x2 Card
    if (L->show_now_playing && L->np.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-media", STYLE_STATE_NORMAL) : NULL;
        nvg_cc_tahoe_glass_shape(vg, L->np, 26.0f, sr, sr_card, t, false, false, false);
        cc_rect_t art = {L->np.x + 14.0, L->np.y + 14.0, 46.0, 46.0};
        nvgBeginPath(vg);
        nvgRoundedRect(vg, (float)art.x, (float)art.y, (float)art.w, (float)art.h, 12.0f);
        nvgFillPaint(vg, nvgLinearGradient(vg, (float)art.x, (float)art.y, (float)(art.x + art.w), (float)(art.y + art.h),
                                           nvg_cc_col(t->accent), nvgRGBAf(0.18f, 0.14f, 0.42f, 0.95f)));
        nvgFill(vg);
        nvg_cc_icon(vg, CC_ICON_NOTE, (float)(art.x + art.w * 0.5), (float)(art.y + art.h * 0.5), 22.0f, cc_rgba(1.0, 1.0, 1.0, 0.96));
        nvg_cc_icon(vg, CC_ICON_AIRPLAY_AUDIO, (float)(L->np.x + L->np.w - 22.0), (float)(L->np.y + 22.0), 16.0f, cc_rgba(fg_r, fg_g, fg_b, 0.58));

        float tx = (float)(L->np.x + 14.0);
        float mw = (float)(L->np.w - 28.0);
        nvg_draw_text_clamped(vg, cc->np_title[0] ? cc->np_title : "Not Playing", 13.0f, true,
                              fg_r, fg_g, fg_b, 0.96f, tx, (float)(art.y + art.h + 18.0), mw);
        nvg_draw_text_clamped(vg, cc->np_artist[0] ? cc->np_artist : "Music", 11.0f, false,
                              fg_r, fg_g, fg_b, 0.70f, tx, (float)(art.y + art.h + 34.0), mw);

        cc_rect_t mbtns[3] = { L->np_prev, L->np_play, L->np_next };
        cc_icon_kind_t micons[3] = { CC_ICON_PREV, cc->np_playing ? CC_ICON_PAUSE : CC_ICON_PLAY, CC_ICON_NEXT };
        cc_module_t mmods[3] = { CC_MODULE_PREV, CC_MODULE_PLAY, CC_MODULE_NEXT };
        float msizes[3] = { 16.0f, 20.0f, 16.0f };
        for (int i = 0; i < 3; i++) {
            bool h = cc->hover == (int)mmods[i], pr = cc->pressed == (int)mmods[i];
            float mcx = (float)(mbtns[i].x + mbtns[i].w * 0.5);
            float mcy = (float)(mbtns[i].y + mbtns[i].h * 0.5);
            if (h || pr) {
                nvgBeginPath(vg);
                nvgCircle(vg, mcx, mcy, (float)(mbtns[i].w * 0.55));
                nvgFillColor(vg, nvgRGBAf(fg_r, fg_g, fg_b, pr ? 0.22f : 0.14f));
                nvgFill(vg);
            }
            nvg_cc_icon(vg, micons[i], mcx, mcy, msizes[i], cc_rgba(fg_r, fg_g, fg_b, h ? 1.0 : 0.92));
        }
    }

    // 5. Focus / DND Pill
    if (L->focus.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-dnd", STYLE_STATE_NORMAL) : NULL;
        bool dnd_on = cc->dnd_enabled && cc->dnd_available;
        nvg_cc_tahoe_glass_shape(vg, L->focus, (float)(L->focus.h * 0.5), sr, sr_card, t,
                                 cc->hover == CC_MODULE_FOCUS, cc->pressed == CC_MODULE_FOCUS, false);
        float bcx = (float)(L->focus_badge.x + L->focus_badge.w * 0.5);
        float bcy = (float)(L->focus_badge.y + L->focus_badge.h * 0.5);
        float br = (float)(L->focus_badge.w * 0.5);
        nvgBeginPath(vg);
        nvgCircle(vg, bcx, bcy, br);
        nvgFillColor(vg, dnd_on ? nvgRGBAf(0.45f, 0.34f, 0.96f, 0.95f) : badge_off);
        nvgFill(vg);
        nvg_cc_icon(vg, CC_ICON_MOON, bcx, bcy, 18.0f, dnd_on ? cc_rgba(1.0, 1.0, 1.0, 0.96) : cc_rgba(fg_r, fg_g, fg_b, 0.92));
        float tx = (float)(L->focus_badge.x + L->focus_badge.w + 10.0);
        float mw = (float)(L->focus.x + L->focus.w - tx - 12.0);
        nvg_draw_text_clamped(vg, dnd_on ? "Focus On" : "Focus", 13.0f, true, fg_r, fg_g, fg_b, 0.95f, tx, bcy, mw);
    }

    // 6. Aura Connect Circle
    if (L->aura_connect_tile.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-connect", STYLE_STATE_NORMAL) : NULL;
        nvg_cc_tahoe_glass_shape(vg, L->aura_connect_tile, (float)(L->aura_connect_tile.w * 0.5), sr, sr_card, t,
                                 cc->hover == CC_MODULE_AURA_CONNECT, cc->pressed == CC_MODULE_AURA_CONNECT, false);
        nvg_cc_icon(vg, CC_ICON_AURA_CONNECT, (float)(L->aura_connect_tile.x + L->aura_connect_tile.w * 0.5),
                    (float)(L->aura_connect_tile.y + L->aura_connect_tile.h * 0.5), 22.0f, cc_rgba(fg_r, fg_g, fg_b, 0.95));
    }

    // 7. Screen Keyboard Circle
    if (L->screen_kbd_tile.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-osk", STYLE_STATE_NORMAL) : NULL;
        nvg_cc_tahoe_glass_shape(vg, L->screen_kbd_tile, (float)(L->screen_kbd_tile.w * 0.5), sr, sr_card, t,
                                 cc->hover == CC_MODULE_SCREEN_KEYBOARD, cc->pressed == CC_MODULE_SCREEN_KEYBOARD,
                                 cc->screen_keyboard_enabled);
        nvg_cc_icon(vg, CC_ICON_SCREEN_KEYBOARD, (float)(L->screen_kbd_tile.x + L->screen_kbd_tile.w * 0.5),
                    (float)(L->screen_kbd_tile.y + L->screen_kbd_tile.h * 0.5), 22.0f,
                    cc->screen_keyboard_enabled ? t->accent : cc_rgba(fg_r, fg_g, fg_b, 0.95));
    }

    // 8. Display & Sound Sliders
    if (L->display.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-display", STYLE_STATE_NORMAL) : NULL;
        if (L->slider_thin) {
            nvg_cc_draw_tahoe_slider(vg, L->display, L->display_track, L->display_detail, sr, sr_card, t,
                                     CC_ICON_SUN, CC_ICON_DISPLAY_BADGE, "Display",
                                     cc->brightness, false, cc->brightness_available,
                                     cc->hover == CC_MODULE_DISPLAY_DETAIL, cc->pressed == CC_MODULE_DISPLAY_DETAIL);
        } else {
            nvg_cc_draw_slider_card(vg, L->display, L->display_track, L->display_detail, t,
                                    CC_ICON_SUN, CC_ICON_DISPLAY_BADGE, NULL,
                                    cc->brightness, false, cc->brightness_available,
                                    cc->hover == CC_MODULE_DISPLAY_DETAIL, cc->pressed == CC_MODULE_DISPLAY_DETAIL);
        }
    }
    if (L->sound.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-sound", STYLE_STATE_NORMAL) : NULL;
        if (L->slider_thin) {
            nvg_cc_draw_tahoe_slider(vg, L->sound, L->sound_track, L->sound_detail, sr, sr_card, t,
                                     CC_ICON_SPEAKER, CC_ICON_AIRPLAY_AUDIO, "Sound",
                                     cc->volume, cc->volume_muted, cc->volume_available,
                                     cc->hover == CC_MODULE_SOUND_DETAIL, cc->pressed == CC_MODULE_SOUND_DETAIL);
        } else {
            nvg_cc_draw_slider_card(vg, L->sound, L->sound_track, L->sound_detail, t,
                                    CC_ICON_SPEAKER, CC_ICON_AIRPLAY_AUDIO, NULL,
                                    cc->volume, cc->volume_muted, cc->volume_available,
                                    cc->hover == CC_MODULE_SOUND_DETAIL, cc->pressed == CC_MODULE_SOUND_DETAIL);
        }
    }

    // 9. Bottom Row Quick Circles (Dark/Light, Battery, Settings, Screenshot)
    if (L->darkmode_tile.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-darkmode", STYLE_STATE_NORMAL) : NULL;
        nvg_cc_tahoe_glass_shape(vg, L->darkmode_tile, (float)(L->darkmode_tile.w * 0.5), sr, sr_card, t,
                                 cc->hover == CC_MODULE_DARK_MODE, cc->pressed == CC_MODULE_DARK_MODE, !t->dark);
        float cx = (float)(L->darkmode_tile.x + L->darkmode_tile.w * 0.5);
        float cy = (float)(L->darkmode_tile.y + L->darkmode_tile.h * 0.5);
        NVGcolor ic = !t->dark ? nvg_cc_col(t->accent) : nvgRGBAf(fg_r, fg_g, fg_b, 0.94f);
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, 10.0f);
        nvgStrokeColor(vg, ic);
        nvgStrokeWidth(vg, 1.8f);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgArc(vg, cx, cy, 10.0f, -NVG_PI * 0.5f, NVG_PI * 0.5f, NVG_CW);
        nvgClosePath(vg);
        nvgFillColor(vg, ic);
        nvgFill(vg);
    }

    if (L->footer_battery.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-battery", STYLE_STATE_NORMAL) : NULL;
        nvg_cc_tahoe_glass_shape(vg, L->footer_battery, (float)(L->footer_battery.w * 0.5), sr, sr_card, t,
                                 cc->hover == CC_MODULE_BATTERY, cc->pressed == CC_MODULE_BATTERY, false);
        float cx = (float)(L->footer_battery.x + L->footer_battery.w * 0.5);
        float cy = (float)(L->footer_battery.y + L->footer_battery.h * 0.5);
        int pct = cc->battery_available ? cc->battery_percent : 100;
        if (pct < 0) pct = 0;
        if (pct > 100) pct = 100;

        // Horizontal battery icon with live charge level and percentage inside
        float bw = 34.0f, bh = 18.0f, br = 4.5f;
        float bx = cx - bw * 0.5f - 1.5f;
        float by = cy - bh * 0.5f;

        // Outer translucent battery shell
        nvgBeginPath(vg);
        nvgRoundedRect(vg, bx, by, bw, bh, br);
        nvgFillColor(vg, t->dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.16f) : nvgRGBAf(0.0f, 0.0f, 0.0f, 0.12f));
        nvgFill(vg);

        // Positive terminal nub on the right
        nvgBeginPath(vg);
        nvgRoundedRect(vg, bx + bw + 1.5f, cy - 3.5f, 2.5f, 7.0f, 1.2f);
        nvgFillColor(vg, nvgRGBAf(fg_r, fg_g, fg_b, 0.55f));
        nvgFill(vg);

        // Proportional charge fill clipped cleanly inside the battery body
        float fill_w = (bw - 2.0f) * ((float)pct / 100.0f);
        if (fill_w > 1.0f) {
            NVGcolor fill_c;
            if (cc->battery_charging) {
                fill_c = nvgRGBAf(0.22f, 0.84f, 0.44f, 0.92f);
            } else if (pct <= 20) {
                fill_c = nvgRGBAf(0.95f, 0.28f, 0.26f, 0.92f);
            } else {
                fill_c = t->dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.88f) : nvgRGBAf(0.14f, 0.16f, 0.20f, 0.85f);
            }
            nvgSave(vg);
            nvgIntersectScissor(vg, bx + 1.0f, by + 1.0f, fill_w, bh - 2.0f);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, bx + 1.0f, by + 1.0f, bw - 2.0f, bh - 2.0f, br - 1.0f);
            nvgFillColor(vg, fill_c);
            nvgFill(vg);
            nvgRestore(vg);
        }

        // Crisp battery outline
        nvgBeginPath(vg);
        nvgRoundedRect(vg, bx + 0.5f, by + 0.5f, bw - 1.0f, bh - 1.0f, br);
        nvgStrokeColor(vg, nvgRGBAf(fg_r, fg_g, fg_b, 0.55f));
        nvgStrokeWidth(vg, 1.1f);
        nvgStroke(vg);

        // Percentage number centered right inside the battery icon with two-pass split contrast
        // (dark ink over the bright charge fill, crisp bright ink over the unfilled glass)
        char btxt[16];
        snprintf(btxt, sizeof(btxt), "%d", pct);
        float tx_c = bx + bw * 0.5f;
        float ty_c = cy + 0.3f;
        float fill_text_r = (t->dark || cc->battery_charging || pct <= 20) ? 0.06f : 1.0f;
        float fill_text_g = (t->dark || cc->battery_charging || pct <= 20) ? 0.08f : 1.0f;
        float fill_text_b = (t->dark || cc->battery_charging || pct <= 20) ? 0.11f : 1.0f;
        if (pct <= 20 && !cc->battery_charging) {
            fill_text_r = fill_text_g = fill_text_b = 1.0f;
        }

        if (fill_w > 0.5f) {
            nvgSave(vg);
            nvgIntersectScissor(vg, bx + 1.0f, by, fill_w, bh);
            nvg_draw_text(vg, btxt, 11.0f, true, fill_text_r, fill_text_g, fill_text_b, 0.98f, tx_c, ty_c, true, true);
            nvgRestore(vg);
        }
        float rem_w = (bw - 2.0f) - fill_w;
        if (rem_w > 0.5f) {
            nvgSave(vg);
            nvgIntersectScissor(vg, bx + 1.0f + fill_w, by, rem_w, bh);
            nvg_draw_text(vg, btxt, 11.0f, true, fg_r, fg_g, fg_b, 0.98f, tx_c, ty_c, true, true);
            nvgRestore(vg);
        }
    }

    if (L->footer_settings.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-settings", STYLE_STATE_NORMAL) : NULL;
        nvg_cc_tahoe_glass_shape(vg, L->footer_settings, (float)(L->footer_settings.w * 0.5), sr, sr_card, t,
                                 cc->hover == CC_MODULE_SETTINGS, cc->pressed == CC_MODULE_SETTINGS, false);
        nvg_cc_icon(vg, CC_ICON_GEAR, (float)(L->footer_settings.x + L->footer_settings.w * 0.5),
                    (float)(L->footer_settings.y + L->footer_settings.h * 0.5), 22.0f, cc_rgba(fg_r, fg_g, fg_b, 0.94));
    }

    if (L->screenshot_tile.w > 0) {
        const style_rule_t *sr = st ? styles_get(st, "cc-screenshot", STYLE_STATE_NORMAL) : NULL;
        nvg_cc_tahoe_glass_shape(vg, L->screenshot_tile, (float)(L->screenshot_tile.w * 0.5), sr, sr_card, t,
                                 cc->hover == CC_MODULE_SCREENSHOT, cc->pressed == CC_MODULE_SCREENSHOT, false);
        float cx = (float)(L->screenshot_tile.x + L->screenshot_tile.w * 0.5);
        float cy = (float)(L->screenshot_tile.y + L->screenshot_tile.h * 0.5);
        nvgStrokeColor(vg, nvgRGBAf(fg_r, fg_g, fg_b, 0.94f));
        nvgStrokeWidth(vg, 1.8f);
        nvgLineCap(vg, NVG_ROUND);
        // Viewfinder corners + center lens
        float s = 10.5f, arm = 4.0f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - s, cy - s + arm); nvgLineTo(vg, cx - s, cy - s); nvgLineTo(vg, cx - s + arm, cy - s);
        nvgMoveTo(vg, cx + s - arm, cy - s); nvgLineTo(vg, cx + s, cy - s); nvgLineTo(vg, cx + s, cy - s + arm);
        nvgMoveTo(vg, cx - s, cy + s - arm); nvgLineTo(vg, cx - s, cy + s); nvgLineTo(vg, cx - s + arm, cy + s);
        nvgMoveTo(vg, cx + s - arm, cy + s); nvgLineTo(vg, cx + s, cy + s); nvgLineTo(vg, cx + s, cy + s - arm);
        nvgStroke(vg);
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, 4.2f);
        nvgStroke(vg);
    }
}

static void nvg_cc_draw_main(NVGcontext *vg, const cc_layout_t *L, const cc_theme_t *t,
                             const aurade_control_center_t *cc) {
    if (L->css_grid_mode) {
        nvg_cc_draw_grid_main(vg, L, t, cc);
        return;
    }
    // Connectivity card
    nvg_cc_card(vg, L->conn, t->card, t->card_border);
    nvg_cc_draw_conn_item(vg, L->wifi_row, L->wifi_badge, t, CC_ICON_WIFI, "Wi-Fi", cc_wifi_status(cc),
                          cc->wifi_enabled, cc->wifi_available, cc->wifi_connecting, cc->spinner_phase,
                          cc->hover == CC_MODULE_WIFI || cc->hover == CC_MODULE_WIFI_TOGGLE,
                          cc->pressed == CC_MODULE_WIFI || cc->pressed == CC_MODULE_WIFI_TOGGLE);
    {
        float dx = (float)(L->conn.x + 14.0), dw = (float)(L->conn.w - 28.0);
        float y1 = (float)(L->wifi_row.y + L->wifi_row.h);
        float y2 = (float)(L->bt_row.y + L->bt_row.h);
        NVGcolor div_col = t->dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.08f) : nvgRGBAf(0.0f, 0.0f, 0.0f, 0.08f);
        nvgBeginPath(vg);
        nvgRect(vg, dx, floorf(y1) + 0.5f, dw, 1.0f);
        nvgRect(vg, dx, floorf(y2) + 0.5f, dw, 1.0f);
        nvgFillColor(vg, div_col);
        nvgFill(vg);
    }
    nvg_cc_draw_conn_item(vg, L->bt_row, L->bt_badge, t, CC_ICON_BLUETOOTH, "Bluetooth", cc_bluetooth_status(cc),
                          cc->bluetooth_enabled, cc->bluetooth_available, cc->bt_connecting, cc->spinner_phase,
                          cc->hover == CC_MODULE_BLUETOOTH || cc->hover == CC_MODULE_BLUETOOTH_TOGGLE,
                          cc->pressed == CC_MODULE_BLUETOOTH || cc->pressed == CC_MODULE_BLUETOOTH_TOGGLE);
    nvg_cc_draw_conn_item(vg, L->hotspot_row, L->hotspot_badge, t, CC_ICON_HOTSPOT, "Hotspot", cc_hotspot_status(cc),
                          cc->hotspot_enabled, cc->hotspot_available, false, 0.0,
                          cc->hover == CC_MODULE_HOTSPOT, cc->pressed == CC_MODULE_HOTSPOT);

    // Focus / Do Not Disturb
    bool dnd_on = cc->dnd_enabled && cc->dnd_available;
    nvg_cc_card(vg, L->focus,
                cc->hover == CC_MODULE_FOCUS ? t->card_hover : (cc->pressed == CC_MODULE_FOCUS ? t->card_pressed : t->card),
                t->card_border);
    nvg_cc_draw_badge(vg, L->focus_badge, t, dnd_on, true, CC_ICON_MOON, 15.0f);
    float ftx = (float)(L->focus_badge.x + L->focus_badge.w + 10.0);
    float fmw = (float)(L->focus.x + L->focus.w - ftx - 12.0);
    nvg_draw_text_clamped(vg, "Do Not Disturb", 12.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                          ftx, (float)(L->focus.y + L->focus.h * 0.5 - 7.0), fmw);
    nvg_draw_text_clamped(vg, dnd_on ? "On" : "Off", 10.0f, false, (float)t->text_dim.r, (float)t->text_dim.g, (float)t->text_dim.b, (float)t->text_dim.a,
                          ftx, (float)(L->focus.y + L->focus.h * 0.5 + 8.0), fmw);

    // Action tiles: Aura Connect & Screen Keyboard
    cc_rect_t act = L->aura_connect_tile;
    nvg_cc_card(vg, act,
                cc->hover == CC_MODULE_AURA_CONNECT ? t->card_hover : (cc->pressed == CC_MODULE_AURA_CONNECT ? t->card_pressed : t->card),
                t->card_border);
    nvg_cc_draw_badge(vg, L->aura_connect_badge, t, cc->aura_connect_enabled, true, CC_ICON_AURA_CONNECT, 16.0f);
    nvg_draw_text(vg, "Aura", 10.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(act.x + act.w * 0.5), (float)(act.y + 56.0), true, true);
    nvg_draw_text(vg, "Connect", 10.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(act.x + act.w * 0.5), (float)(act.y + 70.0), true, true);

    cc_rect_t skt = L->screen_kbd_tile;
    nvg_cc_card(vg, skt,
                cc->hover == CC_MODULE_SCREEN_KEYBOARD ? t->card_hover : (cc->pressed == CC_MODULE_SCREEN_KEYBOARD ? t->card_pressed : t->card),
                t->card_border);
    nvg_cc_draw_badge(vg, L->screen_kbd_badge, t, cc->screen_keyboard_enabled, true, CC_ICON_SCREEN_KEYBOARD, 16.0f);
    nvg_draw_text(vg, "Screen", 10.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(skt.x + skt.w * 0.5), (float)(skt.y + 56.0), true, true);
    nvg_draw_text(vg, "Keyboard", 10.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(skt.x + skt.w * 0.5), (float)(skt.y + 70.0), true, true);

    // Display & Sound sliders
    nvg_cc_draw_slider_card(vg, L->display, L->display_track, L->display_detail, t,
                            CC_ICON_SUN, CC_ICON_DISPLAY_BADGE, "Display",
                            cc->brightness, false, cc->brightness_available,
                            cc->hover == CC_MODULE_DISPLAY_DETAIL, cc->pressed == CC_MODULE_DISPLAY_DETAIL);
    nvg_cc_draw_slider_card(vg, L->sound, L->sound_track, L->sound_detail, t,
                            CC_ICON_SPEAKER, CC_ICON_AIRPLAY_AUDIO, "Sound",
                            cc->volume, cc->volume_muted, cc->volume_available,
                            cc->hover == CC_MODULE_SOUND_DETAIL, cc->pressed == CC_MODULE_SOUND_DETAIL);

    // Now Playing
    if (L->show_now_playing) {
        cc_rect_t np = L->np;
        nvg_cc_card(vg, np, t->card, t->card_border);
        cc_rect_t art = {np.x + 12.0, np.y + (np.h - 44.0) * 0.5, 44.0, 44.0};
        nvgBeginPath(vg);
        nvgRoundedRect(vg, (float)art.x, (float)art.y, (float)art.w, (float)art.h, 9.0f);
        nvgFillPaint(vg, nvgLinearGradient(vg, (float)art.x, (float)art.y, (float)(art.x + art.w), (float)(art.y + art.h),
                                           nvg_cc_col(t->focus_top), nvg_cc_col(t->focus_bottom)));
        nvgFill(vg);
        nvg_cc_icon(vg, CC_ICON_NOTE, (float)(art.x + art.w * 0.5), (float)(art.y + art.h * 0.5), 18.0f, cc_rgba(1.0, 1.0, 1.0, 0.95));

        float tx = (float)(art.x + art.w + 10.0);
        float tmax = (float)(L->np_prev.x - tx - 8.0);
        if (tmax < 40.0f) tmax = 40.0f;
        nvg_draw_text_clamped(vg, cc->np_title[0] ? cc->np_title : "Nothing Playing", 12.0f, true,
                              (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                              tx, (float)(np.y + np.h * 0.5 - 7.0), tmax);
        nvg_draw_text_clamped(vg, cc->np_artist[0] ? cc->np_artist : (cc->np_playing ? "" : "Paused"), 10.0f, false,
                              (float)t->text_dim.r, (float)t->text_dim.g, (float)t->text_dim.b, (float)t->text_dim.a,
                              tx, (float)(np.y + np.h * 0.5 + 8.0), tmax);

        cc_rect_t mbtns[3] = { L->np_prev, L->np_play, L->np_next };
        cc_icon_kind_t micons[3] = { CC_ICON_PREV, cc->np_playing ? CC_ICON_PAUSE : CC_ICON_PLAY, CC_ICON_NEXT };
        cc_module_t mmods[3] = { CC_MODULE_PREV, CC_MODULE_PLAY, CC_MODULE_NEXT };
        float msizes[3] = { 13.0f, 15.0f, 13.0f };
        for (int i = 0; i < 3; i++) {
            bool h = cc->hover == (int)mmods[i], pr = cc->pressed == (int)mmods[i];
            if (h || pr) {
                nvgBeginPath(vg);
                nvgCircle(vg, (float)(mbtns[i].x + mbtns[i].w * 0.5), (float)(mbtns[i].y + mbtns[i].h * 0.5), (float)(mbtns[i].w * 0.5));
                nvgFillColor(vg, nvg_cc_col(pr ? t->card_pressed : t->overlay));
                nvgFill(vg);
            }
            nvg_cc_icon(vg, micons[i], (float)(mbtns[i].x + mbtns[i].w * 0.5), (float)(mbtns[i].y + mbtns[i].h * 0.5),
                        msizes[i], cc_fade(t->text, h ? 1.0 : 0.88));
        }
    }

    // Footer
    cc_rect_t bat = L->footer_battery;
    int pct = cc->battery_available ? cc->battery_percent : 100;
    bool chg = cc->battery_available && cc->battery_charging;
    char bat_str[32];
    if (cc->battery_available && chg) snprintf(bat_str, sizeof(bat_str), "⚡ %d%%", pct);
    else snprintf(bat_str, sizeof(bat_str), "%d%%", pct);

    float bat_w = 22.0f, bat_h = 11.0f;
    float tw = nvg_text_width(vg, bat_str, 11.5f, true);
    float pill_w = 12.0f + bat_w + 8.0f + tw + 12.0f;
    if (pill_w < 78.0f) pill_w = 78.0f;
    bool bat_hov = (cc->hover == CC_MODULE_BATTERY);
    bool bat_pr  = (cc->pressed == CC_MODULE_BATTERY);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, (float)bat.x, (float)bat.y, pill_w, (float)bat.h, (float)(bat.h * 0.5));
    nvgFillColor(vg, nvg_cc_col(bat_pr ? t->card_pressed : (bat_hov ? t->card_hover : t->card)));
    nvgFill(vg);
    nvgStrokeColor(vg, nvg_cc_col(t->card_border));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    float bat_x = (float)bat.x + 12.0f, bat_y = (float)(bat.y + (bat.h - bat_h) * 0.5);
    nvg_draw_battery_icon(vg, bat_x, bat_y, bat_w, bat_h, pct, chg, nvg_cc_col(t->text));
    nvg_draw_text(vg, bat_str, 11.5f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  bat_x + bat_w + 8.0f, (float)(bat.y + bat.h * 0.5), false, true);

    cc_rect_t fbtns[1] = { L->footer_settings };
    cc_module_t fmods[1] = { CC_MODULE_SETTINGS };
    cc_icon_kind_t ficons[1] = { CC_ICON_GEAR };
    for (int i = 0; i < 1; i++) {
        bool fhov = (cc->hover == (int)fmods[i]);
        bool fpr  = (cc->pressed == (int)fmods[i]);
        float fcx = (float)(fbtns[i].x + fbtns[i].w * 0.5);
        float fcy = (float)(fbtns[i].y + fbtns[i].h * 0.5);
        float fr  = (float)(fbtns[i].w * 0.5);
        nvgBeginPath(vg);
        nvgCircle(vg, fcx, fcy, fr);
        nvgFillColor(vg, nvg_cc_col(fpr ? t->card_pressed : (fhov ? t->card_hover : t->card)));
        nvgFill(vg);
        nvgStrokeColor(vg, nvg_cc_col(t->card_border));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
        nvg_cc_icon(vg, ficons[i], fcx, fcy, 15.0f, t->text);
    }
}

static void nvg_cc_draw_wifi_page(NVGcontext *vg, const cc_theme_t *t, aurade_control_center_t *cc) {
    double cur_y = CC_PAD;
    cc->sub_back_rect = (cc_sub_rect_t){CC_PAD, cur_y, 64.0, 26.0};
    nvg_cc_back_button(vg, (float)cc->sub_back_rect.x, (float)cc->sub_back_rect.y,
                       (float)cc->sub_back_rect.w, (float)cc->sub_back_rect.h, cc->sub_hover_back, t);
    nvg_draw_text(vg, "Wi-Fi", 14.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(CC_WIDTH * 0.5), (float)(cur_y + 13.0), true, true);
    cc->sub_scan_rect = (cc_sub_rect_t){CC_WIDTH - CC_PAD - 70.0, cur_y + 1.0, 24.0, 24.0};
    if (cc->wifi_enabled) nvg_cc_scan_button(vg, cc->sub_scan_rect, cc->wifi_scanning, cc->sub_hover_scan, cc->spinner_phase, t);
    cc->sub_toggle_rect = (cc_sub_rect_t){CC_WIDTH - CC_PAD - 38.0, cur_y + 2.0, 38.0, 22.0};
    nvg_cc_toggle_switch(vg, (float)cc->sub_toggle_rect.x, (float)cc->sub_toggle_rect.y,
                         (float)cc->sub_toggle_rect.w, (float)cc->sub_toggle_rect.h, cc->wifi_toggle_pos, cc->sub_hover_toggle);
    cur_y += 38.0;

    if (!cc->wifi_enabled) {
        cc_rect_t off_card = {CC_PAD, cur_y, CC_CONTENT_W, 64.0};
        nvg_cc_card(vg, off_card, t->card, t->card_border);
        nvg_draw_text(vg, "Wi-Fi is turned off", 12.5f, false, (float)t->text_dim.r, (float)t->text_dim.g, (float)t->text_dim.b, (float)t->text_dim.a,
                      (float)(CC_WIDTH * 0.5), (float)(cur_y + 32.0), true, true);
        return;
    }

    if (cc->password_prompt_open) {
        double pw_card_h = 116.0;
        cc_rect_t pw_card = {CC_PAD, cur_y, CC_CONTENT_W, pw_card_h};
        nvg_cc_card(vg, pw_card, t->card_pressed, t->card_border);
        char prompt_title[96];
        snprintf(prompt_title, sizeof(prompt_title), "Enter password for \"%s\"", cc->selected_ssid);
        nvg_draw_text_clamped(vg, prompt_title, 11.5f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                              (float)(CC_PAD + 14.0), (float)(cur_y + 16.0), (float)(CC_CONTENT_W - 28.0));

        cc->pw_input_rect = (cc_sub_rect_t){CC_PAD + 12.0, cur_y + 30.0, CC_CONTENT_W - 24.0, 32.0};
        nvgBeginPath(vg);
        nvgRoundedRect(vg, (float)cc->pw_input_rect.x, (float)cc->pw_input_rect.y, (float)cc->pw_input_rect.w, (float)cc->pw_input_rect.h, 8.0f);
        nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.35f));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBAf(0.0f, 0.48f, 1.0f, 0.85f));
        nvgStrokeWidth(vg, 1.5f);
        nvgStroke(vg);

        if (cc->wifi_password[0] == '\0') {
            nvg_draw_text(vg, "Password", 12.0f, false, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)(t->text.a * 0.35),
                          (float)(cc->pw_input_rect.x + 10.0), (float)(cc->pw_input_rect.y + 16.0), false, true);
        } else {
            size_t plen = strlen(cc->wifi_password);
            char bullets[128] = {0};
            for (size_t b = 0; b < plen && b < 40; b++) strcat(bullets, "•");
            nvg_draw_text(vg, bullets, 15.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                          (float)(cc->pw_input_rect.x + 10.0), (float)(cc->pw_input_rect.y + 16.0), false, true);
            float bw = nvg_text_width(vg, bullets, 15.0f, true);
            nvgBeginPath(vg);
            nvgMoveTo(vg, (float)(cc->pw_input_rect.x + 10.0) + bw + 2.0f, (float)(cc->pw_input_rect.y + 8.0));
            nvgLineTo(vg, (float)(cc->pw_input_rect.x + 10.0) + bw + 2.0f, (float)(cc->pw_input_rect.y + 24.0));
            nvgStrokeColor(vg, nvgRGBAf(0.0f, 0.48f, 1.0f, 0.95f));
            nvgStrokeWidth(vg, 1.8f);
            nvgStroke(vg);
        }

        if (cc->wifi_status_msg[0]) {
            bool is_err = strstr(cc->wifi_status_msg, "fail") || strstr(cc->wifi_status_msg, "Incorrect") || strstr(cc->wifi_status_msg, "required");
            cc_color_t sc = is_err ? cc_rgba(1.0, 0.40, 0.40, 0.95) : cc_rgba(0.82, 0.85, 0.90, 0.94);
            nvg_draw_text_clamped(vg, cc->wifi_status_msg, 10.5f, false, (float)sc.r, (float)sc.g, (float)sc.b, (float)sc.a,
                                  (float)(CC_PAD + 14.0), (float)(cur_y + 86.0), (float)(CC_CONTENT_W - 148.0));
        }

        cc->pw_cancel_rect = (cc_sub_rect_t){CC_PAD + CC_CONTENT_W - 138.0, cur_y + 72.0, 62.0, 26.0};
        nvgBeginPath(vg);
        nvgRoundedRect(vg, (float)cc->pw_cancel_rect.x, (float)cc->pw_cancel_rect.y, (float)cc->pw_cancel_rect.w, (float)cc->pw_cancel_rect.h, 7.0f);
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, cc->sub_hover_cancel ? 0.20f : 0.10f));
        nvgFill(vg);
        nvg_draw_text(vg, "Cancel", 11.5f, false, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                      (float)(cc->pw_cancel_rect.x + cc->pw_cancel_rect.w * 0.5), (float)(cc->pw_cancel_rect.y + cc->pw_cancel_rect.h * 0.5), true, true);

        cc->pw_connect_rect = (cc_sub_rect_t){CC_PAD + CC_CONTENT_W - 68.0, cur_y + 72.0, 58.0, 26.0};
        nvgBeginPath(vg);
        nvgRoundedRect(vg, (float)cc->pw_connect_rect.x, (float)cc->pw_connect_rect.y, (float)cc->pw_connect_rect.w, (float)cc->pw_connect_rect.h, 7.0f);
        nvgFillColor(vg, nvgRGBAf(0.0f, 0.48f, 1.0f, cc->wifi_connecting ? 0.55f : (cc->sub_hover_connect ? 1.0f : 0.90f)));
        nvgFill(vg);
        if (cc->wifi_connecting) {
            nvg_cc_spinner(vg, (float)(cc->pw_connect_rect.x + cc->pw_connect_rect.w * 0.5),
                           (float)(cc->pw_connect_rect.y + cc->pw_connect_rect.h * 0.5), 6.5f, cc->spinner_phase, cc_rgba(1.0, 1.0, 1.0, 0.95));
        } else {
            nvg_draw_text(vg, "Join", 11.5f, true, 1.0f, 1.0f, 1.0f, 1.0f,
                          (float)(cc->pw_connect_rect.x + cc->pw_connect_rect.w * 0.5), (float)(cc->pw_connect_rect.y + cc->pw_connect_rect.h * 0.5), true, true);
        }
        cur_y += pw_card_h + 10.0;
    }

    nvg_draw_text(vg, cc->wifi_items[0].active ? "CONNECTED & AVAILABLE NETWORKS" : "AVAILABLE NETWORKS",
                  10.0f, true, (float)t->text_faint.r, (float)t->text_faint.g, (float)t->text_faint.b, (float)t->text_faint.a,
                  (float)(CC_PAD + 4.0), (float)(cur_y + 8.0), false, true);
    cur_y += 20.0;

    int max_show = cc->password_prompt_open ? 5 : 8;
    for (int i = 0; i < cc->wifi_count && i < max_show; i++) {
        double rh = 38.0;
        cc->wifi_items[i].y = cur_y;
        cc->wifi_items[i].h = rh;
        bool active = cc->wifi_items[i].active;
        bool is_conn = (cc->wifi_connecting && strcmp(cc->connecting_ssid, cc->wifi_items[i].ssid) == 0);
        float hov_a = (float)cc->row_hover_alpha[i];
        if (cc->sub_hover_row == i && hov_a < 0.25f) hov_a = 0.25f;

        if (hov_a > 0.01f || active || is_conn) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, (float)CC_PAD, (float)(cur_y + 1.0), (float)CC_CONTENT_W, (float)(rh - 2.0), 10.0f);
            nvgFillColor(vg, active ? nvgRGBAf(0.0f, 0.48f, 1.0f, 0.14f + 0.08f * hov_a)
                                    : nvgRGBAf(1.0f, 1.0f, 1.0f, 0.13f * hov_a));
            nvgFill(vg);
        }

        float bcx = (float)(CC_PAD + 18.0), bcy = (float)(cur_y + rh * 0.5);
        nvgBeginPath(vg);
        nvgCircle(vg, bcx, bcy, 12.5f);
        nvgFillColor(vg, nvg_cc_col((active || is_conn) ? t->accent_blue : t->badge_off));
        nvgFill(vg);
        nvg_draw_wifi_icon(vg, bcx, bcy, 13.0f, nvgRGBAf(1.0f, 1.0f, 1.0f, (active || is_conn) ? 1.0f : 0.88f));

        nvg_draw_text_clamped(vg, cc->wifi_items[i].ssid, 12.2f, active || is_conn,
                              (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                              (float)(CC_PAD + 38.0), (float)(cur_y + (active || is_conn ? 13.0 : rh * 0.5)),
                              (float)(CC_CONTENT_W - 108.0));
        if (is_conn || active) {
            nvg_draw_text(vg, is_conn ? "Connecting…" : "Connected", 9.8f, false, 0.82f, 0.85f, 0.90f, 0.94f,
                          (float)(CC_PAD + 38.0), (float)(cur_y + 27.0), false, true);
        }
        if (is_conn) {
            nvg_cc_spinner(vg, (float)(CC_PAD + CC_CONTENT_W - 18.0), bcy, 7.0f, cc->spinner_phase, cc_rgba(0.82, 0.85, 0.90, 0.94));
        } else if (active) {
            if (cc->wifi_items[i].secure) nvg_draw_lock_icon(vg, (float)(CC_PAD + CC_CONTENT_W - 36.0), bcy, 11.5f, nvg_cc_col(t->text_dim));
            nvg_cc_checkmark(vg, (float)(CC_PAD + CC_CONTENT_W - 16.0), bcy, 12.0f, cc_rgba(0.82, 0.85, 0.90, 0.94));
        } else if (hov_a > 0.05f) {
            float pw = 44.0f, ph = 22.0f;
            float px = (float)(CC_PAD + CC_CONTENT_W - pw - 8.0), py = bcy - ph * 0.5f;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, px, py, pw, ph, ph * 0.5f);
            nvgFillColor(vg, nvgRGBAf(0.0f, 0.48f, 1.0f, 0.85f * hov_a));
            nvgFill(vg);
            nvg_draw_text(vg, "Join", 10.5f, true, 1.0f, 1.0f, 1.0f, hov_a, px + pw * 0.5f, bcy, true, true);
            if (cc->wifi_items[i].secure) nvg_draw_lock_icon(vg, px - 12.0f, bcy, 11.5f, nvg_cc_col(t->text_dim));
        } else if (cc->wifi_items[i].secure) {
            nvg_draw_lock_icon(vg, (float)(CC_PAD + CC_CONTENT_W - 18.0), bcy, 11.5f, nvg_cc_col(t->text_dim));
        }
        cur_y += rh;
    }

    if (cc->wifi_count == 0) {
        if (cc->wifi_scanning) {
            nvg_cc_spinner(vg, (float)(CC_WIDTH * 0.5 - 56.0), (float)(cur_y + 18.0), 6.5f, cc->spinner_phase, cc_rgba(0.82, 0.85, 0.90, 0.94));
            nvg_draw_text(vg, "Scanning for networks…", 12.0f, false, (float)t->text_dim.r, (float)t->text_dim.g, (float)t->text_dim.b, (float)t->text_dim.a,
                          (float)(CC_WIDTH * 0.5 + 8.0), (float)(cur_y + 18.0), true, true);
        } else {
            nvg_draw_text(vg, "No Wi-Fi Networks Found", 12.0f, false, (float)t->text_dim.r, (float)t->text_dim.g, (float)t->text_dim.b, (float)t->text_dim.a,
                          (float)(CC_WIDTH * 0.5), (float)(cur_y + 18.0), true, true);
        }
        cur_y += 38.0;
    }

    cur_y += 6.0;
    cc->sub_settings_rect = (cc_sub_rect_t){CC_PAD, cur_y, CC_CONTENT_W, 32.0};
    nvgBeginPath(vg);
    nvgRoundedRect(vg, (float)cc->sub_settings_rect.x, (float)cc->sub_settings_rect.y, (float)cc->sub_settings_rect.w, (float)cc->sub_settings_rect.h, 8.0f);
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, cc->sub_hover_settings ? 0.16f : 0.08f));
    nvgFill(vg);
    nvg_draw_text(vg, "Wi-Fi Settings…", 11.5f, false, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(cc->sub_settings_rect.x + 12.0), (float)(cc->sub_settings_rect.y + cc->sub_settings_rect.h * 0.5), false, true);
    nvg_draw_chevron_icon(vg, (float)(cc->sub_settings_rect.x + cc->sub_settings_rect.w - 14.0),
                          (float)(cc->sub_settings_rect.y + cc->sub_settings_rect.h * 0.5), nvg_cc_col(t->text_dim));
}

static void nvg_cc_draw_bluetooth_page(NVGcontext *vg, const cc_theme_t *t, aurade_control_center_t *cc) {
    double cur_y = CC_PAD;
    cc->sub_back_rect = (cc_sub_rect_t){CC_PAD, cur_y, 64.0, 26.0};
    nvg_cc_back_button(vg, (float)cc->sub_back_rect.x, (float)cc->sub_back_rect.y,
                       (float)cc->sub_back_rect.w, (float)cc->sub_back_rect.h, cc->sub_hover_back, t);
    nvg_draw_text(vg, "Bluetooth", 14.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(CC_WIDTH * 0.5), (float)(cur_y + 13.0), true, true);
    cc->sub_scan_rect = (cc_sub_rect_t){CC_WIDTH - CC_PAD - 70.0, cur_y + 1.0, 24.0, 24.0};
    if (cc->bluetooth_enabled) nvg_cc_scan_button(vg, cc->sub_scan_rect, cc->bt_scanning, cc->sub_hover_scan, cc->spinner_phase, t);
    cc->sub_toggle_rect = (cc_sub_rect_t){CC_WIDTH - CC_PAD - 38.0, cur_y + 2.0, 38.0, 22.0};
    nvg_cc_toggle_switch(vg, (float)cc->sub_toggle_rect.x, (float)cc->sub_toggle_rect.y,
                         (float)cc->sub_toggle_rect.w, (float)cc->sub_toggle_rect.h, cc->bt_toggle_pos, cc->sub_hover_toggle);
    cur_y += 38.0;

    if (!cc->bluetooth_enabled) {
        cc_rect_t off_card = {CC_PAD, cur_y, CC_CONTENT_W, 64.0};
        nvg_cc_card(vg, off_card, t->card, t->card_border);
        nvg_draw_text(vg, "Bluetooth is turned off", 12.5f, false, (float)t->text_dim.r, (float)t->text_dim.g, (float)t->text_dim.b, (float)t->text_dim.a,
                      (float)(CC_WIDTH * 0.5), (float)(cur_y + 32.0), true, true);
        return;
    }

    if (cc->bt_status_msg[0]) {
        bool is_err = strstr(cc->bt_status_msg, "fail") || strstr(cc->bt_status_msg, "Failed");
        cc_color_t sc = is_err ? cc_rgba(1.0, 0.42, 0.42, 0.95) : cc_rgba(0.82, 0.85, 0.90, 0.94);
        nvg_draw_text_clamped(vg, cc->bt_status_msg, 10.5f, false, (float)sc.r, (float)sc.g, (float)sc.b, (float)sc.a,
                              (float)(CC_PAD + 4.0), (float)(cur_y + 10.0), (float)(CC_CONTENT_W - 8.0));
        cur_y += 24.0;
    }

    nvg_draw_text(vg, cc->bt_scanning ? "DEVICES (SCANNING…)" : "DEVICES",
                  10.0f, true, (float)t->text_faint.r, (float)t->text_faint.g, (float)t->text_faint.b, (float)t->text_faint.a,
                  (float)(CC_PAD + 4.0), (float)(cur_y + 8.0), false, true);
    cur_y += 20.0;

    for (int i = 0; i < cc->bt_count && i < 6; i++) {
        double rh = 42.0;
        cc->bt_items[i].y = cur_y;
        cc->bt_items[i].h = rh;
        bool conn = cc->bt_items[i].connected;
        bool busy = (cc->bt_connecting && strcmp(cc->bt_connecting_mac, cc->bt_items[i].mac) == 0);
        float hov_a = (float)cc->row_hover_alpha[i];
        if (cc->sub_hover_row == i && hov_a < 0.25f) hov_a = 0.25f;

        if (hov_a > 0.01f || conn || busy) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, (float)CC_PAD, (float)(cur_y + 1.0), (float)CC_CONTENT_W, (float)(rh - 2.0), 10.0f);
            nvgFillColor(vg, conn ? nvgRGBAf(0.0f, 0.48f, 1.0f, 0.14f + 0.08f * hov_a)
                                  : nvgRGBAf(1.0f, 1.0f, 1.0f, 0.13f * hov_a));
            nvgFill(vg);
        }

        float bcx = (float)(CC_PAD + 18.0), bcy = (float)(cur_y + rh * 0.5);
        nvgBeginPath(vg);
        nvgCircle(vg, bcx, bcy, 13.0f);
        nvgFillColor(vg, nvg_cc_col((conn || busy) ? t->accent_blue : t->badge_off));
        nvgFill(vg);
        nvg_draw_bluetooth_icon(vg, bcx, bcy, 14.0f, nvgRGBAf(1.0f, 1.0f, 1.0f, (conn || busy) ? 1.0f : 0.88f));

        nvg_draw_text_clamped(vg, cc->bt_items[i].name, 12.2f, conn || busy,
                              (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                              (float)(CC_PAD + 38.0), (float)(cur_y + 14.0), (float)(CC_CONTENT_W - 116.0));
        const char *sub_txt = busy ? (cc->bt_disconnecting ? "Disconnecting…" : "Connecting…") : (conn ? "Connected" : "Not Connected");
        cc_color_t sub_col = (conn || busy) ? cc_rgba(0.82, 0.85, 0.90, 0.94) : t->text_dim;
        nvg_draw_text(vg, sub_txt, 10.0f, false, (float)sub_col.r, (float)sub_col.g, (float)sub_col.b, (float)sub_col.a,
                      (float)(CC_PAD + 38.0), (float)(cur_y + 29.0), false, true);

        if (busy) {
            nvg_cc_spinner(vg, (float)(CC_PAD + CC_CONTENT_W - 18.0), bcy, 7.5f, cc->spinner_phase, cc_rgba(0.82, 0.85, 0.90, 0.94));
        } else if (hov_a > 0.05f) {
            const char *lbl = conn ? "Disconnect" : "Connect";
            float pw = conn ? 70.0f : 58.0f, ph = 22.0f;
            float px = (float)(CC_PAD + CC_CONTENT_W - pw - 8.0), py = bcy - ph * 0.5f;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, px, py, pw, ph, ph * 0.5f);
            nvgFillColor(vg, conn ? nvgRGBAf(1.0f, 0.35f, 0.35f, 0.25f * hov_a) : nvgRGBAf(0.0f, 0.48f, 1.0f, 0.85f * hov_a));
            nvgFill(vg);
            nvg_draw_text(vg, lbl, 10.2f, true, conn ? 1.0f : 1.0f, conn ? 0.55f : 1.0f, conn ? 0.55f : 1.0f, hov_a,
                          px + pw * 0.5f, bcy, true, true);
        } else if (conn) {
            nvg_cc_checkmark(vg, (float)(CC_PAD + CC_CONTENT_W - 16.0), bcy, 12.0f, cc_rgba(0.82, 0.85, 0.90, 0.94));
        }
        cur_y += rh;
    }

    if (cc->bt_count == 0) {
        if (cc->bt_scanning) {
            nvg_cc_spinner(vg, (float)(CC_WIDTH * 0.5 - 60.0), (float)(cur_y + 18.0), 6.5f, cc->spinner_phase, cc_rgba(0.82, 0.85, 0.90, 0.94));
            nvg_draw_text(vg, "Searching for devices…", 12.0f, false, (float)t->text_dim.r, (float)t->text_dim.g, (float)t->text_dim.b, (float)t->text_dim.a,
                          (float)(CC_WIDTH * 0.5 + 8.0), (float)(cur_y + 18.0), true, true);
        } else {
            nvg_draw_text(vg, "No Bluetooth Devices Found", 12.0f, false, (float)t->text_dim.r, (float)t->text_dim.g, (float)t->text_dim.b, (float)t->text_dim.a,
                          (float)(CC_WIDTH * 0.5), (float)(cur_y + 18.0), true, true);
        }
        cur_y += 38.0;
    }

    if (cc->bt_codec_count > 0) {
        cur_y += 6.0;
        char hdr[96];
        if (cc->bt_codec_dev_name[0]) snprintf(hdr, sizeof(hdr), "AUDIO CODEC · %s", cc->bt_codec_dev_name);
        else snprintf(hdr, sizeof(hdr), "AUDIO CODEC");
        nvg_draw_text_clamped(vg, hdr, 10.0f, true, (float)t->text_faint.r, (float)t->text_faint.g, (float)t->text_faint.b, (float)t->text_faint.a,
                              (float)(CC_PAD + 4.0), (float)(cur_y + 8.0), (float)(CC_CONTENT_W - 8.0));
        cur_y += 18.0;
        double gap = 6.0, pill_w = (CC_CONTENT_W - 2.0 * gap) / 3.0, pill_h = 24.0;
        for (int i = 0; i < cc->bt_codec_count; i++) {
            int col = i % 3, row = i / 3;
            double px = CC_PAD + col * (pill_w + gap), py = cur_y + row * (pill_h + 4.0);
            cc->bt_codecs[i].rect = (cc_sub_rect_t){px, py, pill_w, pill_h};
            bool ia = (i == cc->bt_codec_active), ih = (i == cc->bt_codec_hover);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, (float)px, (float)py, (float)pill_w, (float)pill_h, 7.0f);
            nvgFillColor(vg, ia ? nvg_cc_col(t->accent) : nvgRGBAf(1.0f, 1.0f, 1.0f, ih ? 0.18f : 0.08f));
            nvgFill(vg);
            cc_color_t tc = ia ? cc_rgba(1.0, 1.0, 1.0, 0.98) : t->text;
            nvg_draw_text(vg, cc->bt_codecs[i].label, 10.0f, ia, (float)tc.r, (float)tc.g, (float)tc.b, (float)tc.a,
                          (float)(px + pill_w * 0.5), (float)(py + pill_h * 0.5), true, true);
        }
        cur_y += ((cc->bt_codec_count + 2) / 3) * (pill_h + 4.0);
    }

    cur_y += 6.0;
    cc->sub_settings_rect = (cc_sub_rect_t){CC_PAD, cur_y, CC_CONTENT_W, 32.0};
    nvgBeginPath(vg);
    nvgRoundedRect(vg, (float)cc->sub_settings_rect.x, (float)cc->sub_settings_rect.y, (float)cc->sub_settings_rect.w, (float)cc->sub_settings_rect.h, 8.0f);
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, cc->sub_hover_settings ? 0.16f : 0.08f));
    nvgFill(vg);
    nvg_draw_text(vg, "Bluetooth Settings…", 11.5f, false, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(cc->sub_settings_rect.x + 12.0), (float)(cc->sub_settings_rect.y + cc->sub_settings_rect.h * 0.5), false, true);
    nvg_draw_chevron_icon(vg, (float)(cc->sub_settings_rect.x + cc->sub_settings_rect.w - 14.0),
                          (float)(cc->sub_settings_rect.y + cc->sub_settings_rect.h * 0.5), nvg_cc_col(t->text_dim));
}

static void nvg_cc_draw_sound_page(NVGcontext *vg, const cc_theme_t *t, aurade_control_center_t *cc) {
    double cur_y = CC_PAD;
    cc->sub_back_rect = (cc_sub_rect_t){CC_PAD, cur_y, 64.0, 26.0};
    nvg_cc_back_button(vg, (float)cc->sub_back_rect.x, (float)cc->sub_back_rect.y,
                       (float)cc->sub_back_rect.w, (float)cc->sub_back_rect.h, cc->sub_hover_back, t);
    nvg_draw_text(vg, "Sound", 14.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(CC_WIDTH * 0.5), (float)(cur_y + 13.0), true, true);
    cur_y += 36.0;

    double card_h = 56.0;
    cc_rect_t scard = {CC_PAD, cur_y, CC_CONTENT_W, card_h};
    nvg_cc_card(vg, scard, t->card, t->card_border);

    cc->sound_sub_mute_rect = (cc_sub_rect_t){CC_PAD + 10.0, cur_y + (card_h - 28.0) * 0.5, 28.0, 28.0};
    if (cc->sub_hover_mute) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, (float)cc->sound_sub_mute_rect.x, (float)cc->sound_sub_mute_rect.y, 28.0f, 28.0f, 6.0f);
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.14f));
        nvgFill(vg);
    }
    nvg_draw_speaker_icon(vg, (float)(cc->sound_sub_mute_rect.x + 14.0), (float)(cc->sound_sub_mute_rect.y + 14.0),
                          16.0f, nvgRGBAf(1.0f, 1.0f, 1.0f, cc->volume_muted ? 0.45f : 0.95f));

    cc->sound_sub_slider_rect = (cc_sub_rect_t){CC_PAD + 44.0, cur_y + (card_h - 18.0) * 0.5, CC_CONTENT_W - 90.0, 18.0};
    nvgBeginPath(vg);
    nvgRoundedRect(vg, (float)cc->sound_sub_slider_rect.x, (float)cc->sound_sub_slider_rect.y,
                   (float)cc->sound_sub_slider_rect.w, (float)cc->sound_sub_slider_rect.h, 9.0f);
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.15f));
    nvgFill(vg);
    double fill_p = cc->volume_muted ? 0.0 : cc->volume;
    if (fill_p < 0.0) fill_p = 0.0;
    if (fill_p > 1.0) fill_p = 1.0;
    if (fill_p > 0.01) {
        float fw = (float)(cc->sound_sub_slider_rect.w * fill_p);
        if (fw < (float)cc->sound_sub_slider_rect.h) fw = (float)cc->sound_sub_slider_rect.h;
        if (fw > (float)cc->sound_sub_slider_rect.w) fw = (float)cc->sound_sub_slider_rect.w;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, (float)cc->sound_sub_slider_rect.x, (float)cc->sound_sub_slider_rect.y,
                       fw, (float)cc->sound_sub_slider_rect.h, 9.0f);
        nvgFillColor(vg, nvg_cc_col(t->accent));
        nvgFill(vg);
    }
    char vol_str[16];
    if (cc->volume_muted) snprintf(vol_str, sizeof(vol_str), "Muted");
    else snprintf(vol_str, sizeof(vol_str), "%d%%", (int)lround(cc->volume * 100.0));
    nvg_draw_text(vg, vol_str, 11.0f, true, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(CC_PAD + CC_CONTENT_W - 14.0), (float)(cur_y + card_h * 0.5), true, true);
    cur_y += card_h + 10.0;

    if (cc->audio_app_count > 0) {
        nvg_draw_text(vg, "APPLICATIONS", 10.0f, true, (float)t->text_faint.r, (float)t->text_faint.g, (float)t->text_faint.b, (float)t->text_faint.a,
                      (float)(CC_PAD + 4.0), (float)(cur_y + 8.0), false, true);
        cur_y += 20.0;
        for (int i = 0; i < cc->audio_app_count && i < 4; i++) {
            cc_audio_app_t *app = &cc->audio_apps[i];
            double rh = 40.0;
            cc_rect_t acard = {CC_PAD, cur_y, CC_CONTENT_W, rh};
            nvg_cc_card(vg, acard, t->card, t->card_border);

            // Top row: app name + volume %
            nvg_draw_text_clamped(vg, app->name, 11.5f, true,
                                  (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                                  (float)(CC_PAD + 10.0), (float)(cur_y + 12.0), (float)(CC_CONTENT_W - 62.0));
            char avs[16];
            if (app->muted) snprintf(avs, sizeof(avs), "Muted");
            else snprintf(avs, sizeof(avs), "%d%%", (int)lround(app->volume * 100.0));
            nvg_draw_text(vg, avs, 10.5f, false, (float)t->text_dim.r, (float)t->text_dim.g, (float)t->text_dim.b, (float)t->text_dim.a,
                          (float)(CC_PAD + CC_CONTENT_W - 22.0), (float)(cur_y + 12.0), true, true);

            // Bottom row: mute icon + slider track
            app->mute_rect = (cc_sub_rect_t){CC_PAD + 6.0, cur_y + 20.0, 20.0, 18.0};
            if (cc->sub_hover_app_mute == i) {
                nvgBeginPath(vg);
                nvgRoundedRect(vg, (float)app->mute_rect.x, (float)app->mute_rect.y,
                               (float)app->mute_rect.w, (float)app->mute_rect.h, 5.0f);
                nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.14f));
                nvgFill(vg);
            }
            nvg_draw_speaker_icon(vg, (float)(app->mute_rect.x + 10.0), (float)(app->mute_rect.y + 9.0),
                                  11.5f, nvgRGBAf((float)t->text.r, (float)t->text.g, (float)t->text.b,
                                                  app->muted ? 0.38f : 0.90f));

            double sx = CC_PAD + 30.0;
            double sw = CC_CONTENT_W - 42.0;
            double sy = cur_y + 25.0;
            double sh = 8.0;
            // Generous vertical hit-box for easy dragging
            app->slider_rect = (cc_sub_rect_t){sx, cur_y + 20.0, sw, 18.0};

            nvgBeginPath(vg);
            nvgRoundedRect(vg, (float)sx, (float)sy, (float)sw, (float)sh, 4.0f);
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.16f));
            nvgFill(vg);

            double ap = app->muted ? 0.0 : app->volume;
            if (ap < 0.0) ap = 0.0;
            if (ap > 1.0) ap = 1.0;
            if (ap > 0.01) {
                nvgBeginPath(vg);
                nvgRoundedRect(vg, (float)sx, (float)sy, (float)(sw * ap), (float)sh, 4.0f);
                nvgFillColor(vg, nvg_cc_col(t->accent));
                nvgFill(vg);
            }
            // Small crisp thumb
            nvgBeginPath(vg);
            nvgCircle(vg, (float)(sx + sw * ap), (float)(sy + sh * 0.5), 5.0f);
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.96f));
            nvgFill(vg);

            cur_y += 44.0;
        }
        cur_y += 6.0;
    }

    nvg_draw_text(vg, "OUTPUT", 10.0f, true, (float)t->text_faint.r, (float)t->text_faint.g, (float)t->text_faint.b, (float)t->text_faint.a,
                  (float)(CC_PAD + 4.0), (float)(cur_y + 8.0), false, true);
    cur_y += 18.0;
    for (int i = 0; i < cc->audio_output_count && i < 4; i++) {
        cc->audio_outputs[i].y = cur_y;
        cc->audio_outputs[i].h = 32.0;
        if (cc->sub_hover_row == i) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, (float)CC_PAD, (float)cur_y, (float)CC_CONTENT_W, 32.0f, 8.0f);
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.12f));
            nvgFill(vg);
        }
        nvg_draw_speaker_icon(vg, (float)(CC_PAD + 16.0), (float)(cur_y + 16.0), 13.0f, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.90f));
        cc_color_t nc = cc->audio_outputs[i].is_default ? cc_rgba(0.90, 0.92, 0.96, 0.98) : t->text;
        nvg_draw_text_clamped(vg, cc->audio_outputs[i].description, 12.0f, cc->audio_outputs[i].is_default,
                              (float)nc.r, (float)nc.g, (float)nc.b, (float)nc.a,
                              (float)(CC_PAD + 34.0), (float)(cur_y + 16.0), (float)(CC_CONTENT_W - 60.0));
        if (cc->audio_outputs[i].is_default) nvg_cc_checkmark(vg, (float)(CC_PAD + CC_CONTENT_W - 16.0), (float)(cur_y + 16.0), 12.0f, cc_rgba(0.82, 0.85, 0.90, 0.94));
        cur_y += 32.0;
    }

    cur_y += 6.0;
    nvg_draw_text(vg, "INPUT", 10.0f, true, (float)t->text_faint.r, (float)t->text_faint.g, (float)t->text_faint.b, (float)t->text_faint.a,
                  (float)(CC_PAD + 4.0), (float)(cur_y + 8.0), false, true);
    cur_y += 18.0;
    for (int i = 0; i < cc->audio_input_count && i < 3; i++) {
        cc->audio_inputs[i].y = cur_y;
        cc->audio_inputs[i].h = 32.0;
        if (cc->sub_hover_row == 100 + i) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, (float)CC_PAD, (float)cur_y, (float)CC_CONTENT_W, 32.0f, 8.0f);
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.12f));
            nvgFill(vg);
        }
        nvg_cc_icon(vg, CC_ICON_MOON, (float)(CC_PAD + 16.0), (float)(cur_y + 16.0), 13.0f, cc_fade(t->text, 0.85));
        cc_color_t nc = cc->audio_inputs[i].is_default ? cc_rgba(0.90, 0.92, 0.96, 0.98) : t->text;
        nvg_draw_text_clamped(vg, cc->audio_inputs[i].description, 12.0f, cc->audio_inputs[i].is_default,
                              (float)nc.r, (float)nc.g, (float)nc.b, (float)nc.a,
                              (float)(CC_PAD + 34.0), (float)(cur_y + 16.0), (float)(CC_CONTENT_W - 60.0));
        if (cc->audio_inputs[i].is_default) nvg_cc_checkmark(vg, (float)(CC_PAD + CC_CONTENT_W - 16.0), (float)(cur_y + 16.0), 12.0f, cc_rgba(0.82, 0.85, 0.90, 0.94));
        cur_y += 32.0;
    }

    cur_y += 6.0;
    cc->sub_settings_rect = (cc_sub_rect_t){CC_PAD, cur_y, CC_CONTENT_W, 32.0};
    nvgBeginPath(vg);
    nvgRoundedRect(vg, (float)cc->sub_settings_rect.x, (float)cc->sub_settings_rect.y, (float)cc->sub_settings_rect.w, (float)cc->sub_settings_rect.h, 8.0f);
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, cc->sub_hover_settings ? 0.16f : 0.08f));
    nvgFill(vg);
    nvg_draw_text(vg, "Sound Settings…", 11.5f, false, (float)t->text.r, (float)t->text.g, (float)t->text.b, (float)t->text.a,
                  (float)(cc->sub_settings_rect.x + 12.0), (float)(cc->sub_settings_rect.y + cc->sub_settings_rect.h * 0.5), false, true);
}

static void nvg_cc_draw_page(NVGcontext *vg, cc_page_t page, const cc_theme_t *theme, aurade_control_center_t *cc) {
    cc_layout_t L = cc_layout_for_page(cc, page);
    if (page == CC_PAGE_WIFI) nvg_cc_draw_wifi_page(vg, theme, cc);
    else if (page == CC_PAGE_BLUETOOTH) nvg_cc_draw_bluetooth_page(vg, theme, cc);
    else if (page == CC_PAGE_SOUND) nvg_cc_draw_sound_page(vg, theme, cc);
    else nvg_cc_draw_main(vg, &L, theme, cc);
}

static bool cc_render_nvg(aurade_control_center_t *cc) {
    if (!cc || !cc->nvg_buf || !nvg_renderer_available()) return false;
    NVGcontext *vg = nvg_buffer_begin(cc->nvg_buf);
    if (!vg) return false;

    cc_layout_t L = cc_layout(cc);
    double panel_h = (cc->anim_panel_h > 100.0) ? cc->anim_panel_h : L.panel_h;
    bool dark = cc_is_dark(cc);
    const char *accent = (cc->server && cc->server->config.accent_color[0]) ? cc->server->config.accent_color : "";
    cc_theme_t theme = cc_theme(dark, accent[0] ? accent : NULL);

    const style_rule_t *sr_cc = cc->server ? styles_get(cc->server->styles, "control-center", STYLE_STATE_NORMAL) : NULL;
    const style_rule_t *sr_card = cc->server ? styles_get(cc->server->styles, "control-center-card", STYLE_STATE_NORMAL) : NULL;
    const style_rule_t *sr_act = cc->server ? styles_get(cc->server->styles, "control-center-active", STYLE_STATE_NORMAL) : NULL;
    if (sr_cc && sr_cc->has_bg_grad) {
        theme.panel_top = cc_rgba(sr_cc->bg_grad_start.r, sr_cc->bg_grad_start.g, sr_cc->bg_grad_start.b, sr_cc->bg_grad_start.a);
        theme.panel_bottom = cc_rgba(sr_cc->bg_grad_end.r, sr_cc->bg_grad_end.g, sr_cc->bg_grad_end.b, sr_cc->bg_grad_end.a);
    } else if (sr_cc && sr_cc->has_bg) {
        theme.panel_top = theme.panel_bottom = cc_rgba(sr_cc->bg.r, sr_cc->bg.g, sr_cc->bg.b, sr_cc->bg.a);
    }
    if (sr_cc && sr_cc->has_color) {
        theme.text = cc_rgba(sr_cc->color.r, sr_cc->color.g, sr_cc->color.b, sr_cc->color.a);
    }
    if (sr_card && sr_card->has_bg) {
        theme.card = cc_rgba(sr_card->bg.r, sr_card->bg.g, sr_card->bg.b, sr_card->bg.a);
    }
    if (sr_act && sr_act->has_bg) {
        theme.accent = theme.accent_blue = cc_rgba(sr_act->bg.r, sr_act->bg.g, sr_act->bg.b, sr_act->bg.a);
    }

    static double s_last_panel_h = 0.0;
    if (fabs(s_last_panel_h - panel_h) > 0.25) {
        s_last_panel_h = panel_h;
        if (cc->active) cc_apply_transform(cc, cc->progress);
    }

    bool hide_outer = (L.floating_container && cc->current_page == CC_PAGE_MAIN);
    if (!hide_outer) {
        nvg_draw_drop_shadow(vg, (float)CC_SHADOW_PAD, (float)CC_SHADOW_PAD, (float)CC_WIDTH, (float)panel_h,
                             (float)CC_RADIUS, 20.0f, (float)theme.shadow);
    }

    nvgSave(vg);
    nvgTranslate(vg, (float)CC_SHADOW_PAD, (float)CC_SHADOW_PAD);
    if (!hide_outer) {
        nvg_cc_panel(vg, (float)CC_WIDTH, (float)panel_h, &theme);
        nvgScissor(vg, 0.0f, 0.0f, (float)CC_WIDTH, (float)panel_h);
    }
    if (cc->page_anim < 0.999 && cc->prev_page != cc->current_page) {
        float p = (float)cc->page_anim;
        float ease = 1.0f - powf(1.0f - p, 3.0f);
        float shift = 36.0f * (float)cc->page_anim_dir;

        nvgSave(vg);
        nvgGlobalAlpha(vg, 1.0f - ease);
        nvgTranslate(vg, -shift * ease, 0.0f);
        nvg_cc_draw_page(vg, cc->prev_page, &theme, cc);
        nvgRestore(vg);

        nvgSave(vg);
        nvgGlobalAlpha(vg, ease);
        nvgTranslate(vg, shift * (1.0f - ease), 0.0f);
        nvg_cc_draw_page(vg, cc->current_page, &theme, cc);
        nvgRestore(vg);
    } else {
        nvg_cc_draw_page(vg, cc->current_page, &theme, cc);
    }
    nvgRestore(vg);

    cc->has_full_render = true;
    cc->dirty_slider = 0;
    int active_h = (int)ceil(panel_h + 2.0 * CC_SHADOW_PAD);
    if (active_h > cc->nvg_buf->height) active_h = cc->nvg_buf->height;
    if (active_h > 0 && active_h < cc->nvg_buf->height) {
        nvg_buffer_end_damage(cc->nvg_buf, cc->scene_buffer, 0, 0, cc->nvg_buf->width, active_h);
    } else {
        nvg_buffer_end(cc->nvg_buf, cc->scene_buffer);
    }
    return true;
}

void control_center_render(aurade_control_center_t *cc) {
    if (!cc) return;
    cc->needs_render = false;
    cc_render_nvg(cc);
}

bool control_center_is_animating(const aurade_control_center_t *cc) {
    if (!cc || !cc->active) return false;
    if (cc->page_anim < 0.999) return true;
    double target_h = cc_layout(cc).panel_h;
    if (fabs(cc->anim_panel_h - target_h) > 0.5) return true;
    double wt = cc->wifi_enabled ? 1.0 : 0.0;
    double bt = cc->bluetooth_enabled ? 1.0 : 0.0;
    if (fabs(cc->wifi_toggle_pos - wt) > 0.005) return true;
    if (fabs(cc->bt_toggle_pos - bt) > 0.005) return true;
    if ((cc->current_page == CC_PAGE_WIFI && (cc->wifi_scanning || cc->wifi_connecting)) ||
        (cc->current_page == CC_PAGE_BLUETOOTH && (cc->bt_scanning || cc->bt_connecting))) {
        return true;
    }
    return false;
}

void control_center_tick(aurade_control_center_t *cc, double dt) {
    if (!cc || !cc->active || dt <= 0.0) return;
    bool changed = false;

    if (cc->page_anim < 1.0) {
        cc->page_anim += dt * 4.5;
        if (cc->page_anim >= 1.0) {
            cc->page_anim = 1.0;
            cc->prev_page = cc->current_page;
        }
        changed = true;
    }

    double target_h = cc_layout(cc).panel_h;
    if (fabs(cc->anim_panel_h - target_h) > 0.5) {
        double k = 1.0 - exp(-dt * 18.0);
        cc->anim_panel_h += (target_h - cc->anim_panel_h) * k;
        if (fabs(cc->anim_panel_h - target_h) <= 0.5) cc->anim_panel_h = target_h;
        changed = true;
    }

    double wt = cc->wifi_enabled ? 1.0 : 0.0;
    if (fabs(cc->wifi_toggle_pos - wt) > 0.005) {
        double k = 1.0 - exp(-dt * 20.0);
        cc->wifi_toggle_pos += (wt - cc->wifi_toggle_pos) * k;
        if (fabs(cc->wifi_toggle_pos - wt) <= 0.005) cc->wifi_toggle_pos = wt;
        changed = true;
    }

    double bt = cc->bluetooth_enabled ? 1.0 : 0.0;
    if (fabs(cc->bt_toggle_pos - bt) > 0.005) {
        double k = 1.0 - exp(-dt * 20.0);
        cc->bt_toggle_pos += (bt - cc->bt_toggle_pos) * k;
        if (fabs(cc->bt_toggle_pos - bt) <= 0.005) cc->bt_toggle_pos = bt;
        changed = true;
    }

    if ((cc->current_page == CC_PAGE_WIFI && (cc->wifi_scanning || cc->wifi_connecting)) ||
        (cc->current_page == CC_PAGE_BLUETOOTH && (cc->bt_scanning || cc->bt_connecting))) {
        cc->spinner_phase += dt * 6.0;
        if (cc->spinner_phase > 2.0 * M_PI) cc->spinner_phase -= 2.0 * M_PI;
        changed = true;
    }

    if (changed) {
        cc->needs_render = true;
    }
}

static bool cc_handle_subpage_click(aurade_control_center_t *cc, double px, double py) {
    if (!cc) return false;

    if (cc_sub_hit(px, py, cc->sub_back_rect)) {
        cc->password_prompt_open = false;
        cc->wifi_status_msg[0] = '\0';
        cc->bt_status_msg[0] = '\0';
        cc_navigate_to(cc, CC_PAGE_MAIN);
        cc_refresh_all(cc);
        control_center_render(cc);
        return true;
    }

    if (cc_sub_hit(px, py, cc->sub_scan_rect)) {
        if (cc->current_page == CC_PAGE_WIFI && cc->wifi_enabled) {
            cc->wifi_scanning = true;
            cc->wifi_scan_until_ms = cc_now_ms() + 3000;
            run_cmd_async("nmcli dev wifi rescan 2>/dev/null");
            cc_trigger_async_refresh(cc, true);
            cc_arm_anim(cc);
            cc_schedule_refresh(cc, 600);
            control_center_render(cc);
            return true;
        } else if (cc->current_page == CC_PAGE_BLUETOOTH && cc->bluetooth_enabled) {
            cc->bt_scanning = true;
            cc->bt_scan_until_ms = cc_now_ms() + 8000;
            run_cmd_async("bluetoothctl --timeout 8 scan on >/dev/null 2>&1");
            cc_trigger_async_refresh(cc, false);
            cc_arm_anim(cc);
            cc_schedule_refresh(cc, 600);
            control_center_render(cc);
            return true;
        }
    }

    if (cc_sub_hit(px, py, cc->sub_toggle_rect)) {
        if (cc->current_page == CC_PAGE_WIFI) {
            cc->wifi_enabled = !cc->wifi_enabled;
            if (!cc->wifi_enabled) cc->wifi_ssid[0] = '\0';
            apply_wifi(cc, cc->wifi_enabled);
            refresh_wifi(cc);
            cc_arm_anim(cc);
        } else if (cc->current_page == CC_PAGE_BLUETOOTH) {
            cc->bluetooth_enabled = !cc->bluetooth_enabled;
            if (!cc->bluetooth_enabled) cc->bluetooth_device[0] = '\0';
            apply_bluetooth(cc, cc->bluetooth_enabled);
            refresh_bluetooth(cc);
            cc_arm_anim(cc);
        }
        control_center_render(cc);
        return true;
    }

    if (cc_sub_hit(px, py, cc->sub_settings_rect)) {
        if (cc->current_page == CC_PAGE_WIFI) {
            app_launch_settings("wifi");
        } else if (cc->current_page == CC_PAGE_BLUETOOTH) {
            app_launch_settings("bluetooth");
        } else if (cc->current_page == CC_PAGE_SOUND) {
            app_launch_settings("sound");
        }
        dismiss_control_center(cc);
        return true;
    }

    if (cc->current_page == CC_PAGE_WIFI) {
        if (cc->password_prompt_open) {
            if (cc_sub_hit(px, py, cc->pw_cancel_rect)) {
                cc->password_prompt_open = false;
                cc->wifi_status_msg[0] = '\0';
                cc_arm_anim(cc);
                control_center_render(cc);
                return true;
            }
            if (cc_sub_hit(px, py, cc->pw_connect_rect)) {
                connect_to_wifi(cc, cc->selected_ssid, cc->wifi_password);
                return true;
            }
            if (cc_sub_hit(px, py, cc->pw_input_rect)) {
                return true;
            }
        }

        int max_show = cc->password_prompt_open ? 5 : 8;
        for (int i = 0; i < cc->wifi_count && i < max_show; i++) {
            if (py >= cc->wifi_items[i].y && py <= cc->wifi_items[i].y + cc->wifi_items[i].h) {
                const char *ssid = cc->wifi_items[i].ssid;
                if (cc->wifi_items[i].active) {
                    return true;
                }
                if (!cc->wifi_items[i].secure || is_wifi_saved(ssid)) {
                    connect_to_wifi(cc, ssid, NULL);
                    return true;
                } else {
                    cc->password_prompt_open = true;
                    cc->wifi_password[0] = '\0';
                    snprintf(cc->selected_ssid, sizeof(cc->selected_ssid), "%s", ssid);
                    cc->wifi_status_msg[0] = '\0';
                    cc_arm_anim(cc);
                    control_center_render(cc);
                    return true;
                }
            }
        }
    }

    if (cc->current_page == CC_PAGE_BLUETOOTH) {
        for (int i = 0; i < cc->bt_codec_count; i++) {
            if (cc_sub_hit(px, py, cc->bt_codecs[i].rect)) {
                if (cc->bt_codec_card[0]) {
                    char cmd[256];
                    snprintf(cmd, sizeof(cmd), "pactl set-card-profile \"%s\" \"%s\" 2>/dev/null",
                             cc->bt_codec_card, cc->bt_codecs[i].profile);
                    run_cmd_async(cmd);
                    cc->bt_codec_active = i;
                    cc_schedule_refresh(cc, 400);
                    control_center_render(cc);
                }
                return true;
            }
        }
        for (int i = 0; i < cc->bt_count && i < 6; i++) {
            if (py >= cc->bt_items[i].y && py <= cc->bt_items[i].y + cc->bt_items[i].h) {
                connect_to_bluetooth(cc, cc->bt_items[i].mac, cc->bt_items[i].name,
                                     cc->bt_items[i].connected);
                return true;
            }
        }
    }

    if (cc->current_page == CC_PAGE_SOUND) {
        if (cc_sub_hit(px, py, cc->sound_sub_mute_rect)) {
            toggle_mute(cc);
            control_center_render(cc);
            return true;
        }
        if (cc_sub_hit(px, py, cc->sound_sub_slider_rect)) {
            cc->sub_dragging_slider = true;
            double p = (px - cc->sound_sub_slider_rect.x) / cc->sound_sub_slider_rect.w;
            if (p < 0.0) p = 0.0;
            if (p > 1.0) p = 1.0;
            cc->volume = p;
            apply_volume(cc);
            control_center_render(cc);
            return true;
        }
        for (int i = 0; i < cc->audio_app_count && i < 4; i++) {
            cc_audio_app_t *app = &cc->audio_apps[i];
            if (cc_sub_hit(px, py, app->mute_rect)) {
                app->muted = !app->muted;
                char cmd[128];
                snprintf(cmd, sizeof(cmd), "pactl set-sink-input-mute %d %d", app->index, app->muted ? 1 : 0);
                run_cmd_async(cmd);
                control_center_render(cc);
                return true;
            }
            if (cc_sub_hit(px, py, app->slider_rect)) {
                cc->sub_dragging_app_idx = i;
                double p = (px - app->slider_rect.x) / app->slider_rect.w;
                if (p < 0.0) p = 0.0;
                if (p > 1.0) p = 1.0;
                app->volume = p;
                app->muted = false;
                char cmd[128];
                snprintf(cmd, sizeof(cmd), "pactl set-sink-input-mute %d 0 && pactl set-sink-input-volume %d %d%%",
                         app->index, app->index, (int)lround(p * 100.0));
                run_cmd_async(cmd);
                control_center_render(cc);
                return true;
            }
        }
        for (int i = 0; i < cc->audio_output_count && i < 4; i++) {
            if (py >= cc->audio_outputs[i].y && py <= cc->audio_outputs[i].y + cc->audio_outputs[i].h) {
                char cmd[256];
                snprintf(cmd, sizeof(cmd), "pactl set-default-sink \"%s\"", cc->audio_outputs[i].name);
                run_cmd_async(cmd);
                refresh_sound(cc);
                control_center_render(cc);
                return true;
            }
        }
        for (int i = 0; i < cc->audio_input_count && i < 3; i++) {
            if (py >= cc->audio_inputs[i].y && py <= cc->audio_inputs[i].y + cc->audio_inputs[i].h) {
                char cmd[256];
                snprintf(cmd, sizeof(cmd), "pactl set-default-source \"%s\"", cc->audio_inputs[i].name);
                run_cmd_async(cmd);
                refresh_sound(cc);
                control_center_render(cc);
                return true;
            }
        }
    }

    return true;
}

static void cc_handle_subpage_motion(aurade_control_center_t *cc, double px, double py) {
    if (!cc) return;

    if (cc->sub_dragging_slider && cc->current_page == CC_PAGE_SOUND) {
        double p = (px - cc->sound_sub_slider_rect.x) / cc->sound_sub_slider_rect.w;
        if (p < 0.0) p = 0.0;
        if (p > 1.0) p = 1.0;
        if (fabs(cc->volume - p) < 0.002) return;
        cc->volume = p;
        uint64_t now = cc_now_ms();
        if (now - cc->last_drag_apply_ms >= 65) {
            cc->last_drag_apply_ms = now;
            apply_volume_live(cc);
        }
        cc_request_render(cc);
        return;
    }

    if (cc->sub_dragging_app_idx >= 0 && cc->sub_dragging_app_idx < cc->audio_app_count &&
        cc->current_page == CC_PAGE_SOUND) {
        cc_audio_app_t *app = &cc->audio_apps[cc->sub_dragging_app_idx];
        double p = (px - app->slider_rect.x) / app->slider_rect.w;
        if (p < 0.0) p = 0.0;
        if (p > 1.0) p = 1.0;
        if (fabs(app->volume - p) < 0.002) return;
        app->volume = p;
        app->muted = false;
        uint64_t now = cc_now_ms();
        if (now - cc->last_drag_apply_ms >= 45) {
            cc->last_drag_apply_ms = now;
            char cmd[128];
            snprintf(cmd, sizeof(cmd), "pactl set-sink-input-volume %d %d%%",
                     app->index, (int)lround(p * 100.0));
            run_cmd_async(cmd);
        }
        cc_request_render(cc);
        return;
    }

    int old_row = cc->sub_hover_row;
    int old_codec_hover = cc->bt_codec_hover;
    int old_app_mute = cc->sub_hover_app_mute;
    bool old_back = cc->sub_hover_back;
    bool old_toggle = cc->sub_hover_toggle;
    bool old_scan = cc->sub_hover_scan;
    bool old_settings = cc->sub_hover_settings;
    bool old_cancel = cc->sub_hover_cancel;
    bool old_connect = cc->sub_hover_connect;
    bool old_mute = cc->sub_hover_mute;

    cc->sub_hover_row = -1;
    cc->bt_codec_hover = -1;
    cc->sub_hover_app_mute = -1;
    cc->sub_hover_back = cc_sub_hit(px, py, cc->sub_back_rect);
    cc->sub_hover_toggle = cc_sub_hit(px, py, cc->sub_toggle_rect);
    cc->sub_hover_scan = cc_sub_hit(px, py, cc->sub_scan_rect);
    cc->sub_hover_settings = cc_sub_hit(px, py, cc->sub_settings_rect);
    cc->sub_hover_cancel = false;
    cc->sub_hover_connect = false;
    cc->sub_hover_mute = false;

    bool in_panel_x = (px >= 0.0 && px <= (double)CC_WIDTH);

    if (cc->current_page == CC_PAGE_WIFI) {
        if (cc->password_prompt_open) {
            cc->sub_hover_cancel = cc_sub_hit(px, py, cc->pw_cancel_rect);
            cc->sub_hover_connect = cc_sub_hit(px, py, cc->pw_connect_rect);
        }
        int max_show = cc->password_prompt_open ? 5 : 8;
        if (in_panel_x) {
            for (int i = 0; i < cc->wifi_count && i < max_show; i++) {
                if (py >= cc->wifi_items[i].y && py <= cc->wifi_items[i].y + cc->wifi_items[i].h) {
                    cc->sub_hover_row = i;
                    break;
                }
            }
        }
    } else if (cc->current_page == CC_PAGE_BLUETOOTH) {
        if (in_panel_x) {
            for (int i = 0; i < cc->bt_count && i < 6; i++) {
                if (py >= cc->bt_items[i].y && py <= cc->bt_items[i].y + cc->bt_items[i].h) {
                    cc->sub_hover_row = i;
                    break;
                }
            }
        }
        for (int i = 0; i < cc->bt_codec_count; i++) {
            if (cc_sub_hit(px, py, cc->bt_codecs[i].rect)) {
                cc->bt_codec_hover = i;
                break;
            }
        }
    } else if (cc->current_page == CC_PAGE_SOUND) {
        cc->sub_hover_mute = cc_sub_hit(px, py, cc->sound_sub_mute_rect);
        for (int i = 0; i < cc->audio_app_count && i < 4; i++) {
            if (cc_sub_hit(px, py, cc->audio_apps[i].mute_rect)) {
                cc->sub_hover_app_mute = i;
                break;
            }
        }
        if (in_panel_x) {
            for (int i = 0; i < cc->audio_output_count && i < 4; i++) {
                if (py >= cc->audio_outputs[i].y && py <= cc->audio_outputs[i].y + cc->audio_outputs[i].h) {
                    cc->sub_hover_row = i;
                    break;
                }
            }
            if (cc->sub_hover_row == -1) {
                for (int i = 0; i < cc->audio_input_count && i < 3; i++) {
                    if (py >= cc->audio_inputs[i].y && py <= cc->audio_inputs[i].y + cc->audio_inputs[i].h) {
                        cc->sub_hover_row = 100 + i;
                        break;
                    }
                }
            }
        }
    }

    if (old_row != cc->sub_hover_row || old_codec_hover != cc->bt_codec_hover ||
        old_app_mute != cc->sub_hover_app_mute || old_back != cc->sub_hover_back ||
        old_toggle != cc->sub_hover_toggle || old_scan != cc->sub_hover_scan ||
        old_settings != cc->sub_hover_settings || old_cancel != cc->sub_hover_cancel ||
        old_connect != cc->sub_hover_connect || old_mute != cc->sub_hover_mute) {
        cc_arm_anim(cc);
        cc_request_render(cc);
    }
}

bool control_center_handle_click(aurade_control_center_t *cc, double x, double y) {
    if (!cc || !cc->active || cc->progress < 0.5) return false;

    cc_layout_t L = cc_layout(cc);
    double panel_h = (cc->anim_panel_h > 100.0) ? cc->anim_panel_h : L.panel_h;
    double px = 0.0, py = 0.0;
    cc_to_panel_coords(cc, x, y, &px, &py);

    if (px < 0.0 || py < 0.0 || px > CC_WIDTH || py > panel_h) {
        dismiss_control_center(cc);
        return true;
    }

    if (cc->current_page != CC_PAGE_MAIN) {
        return cc_handle_subpage_click(cc, px, py);
    }

    int module = cc_module_at(&L, px, py);
    cc->pressed = module;
    cc->hover = module;

    switch (module) {
        case CC_MODULE_WIFI_TOGGLE:
            if (cc->wifi_available) {
                cc->wifi_enabled = !cc->wifi_enabled;
                if (!cc->wifi_enabled) cc->wifi_ssid[0] = '\0';
                apply_wifi(cc, cc->wifi_enabled);
                cc_arm_anim(cc);
            }
            break;
        case CC_MODULE_WIFI:
            cc->password_prompt_open = false;
            cc->wifi_status_msg[0] = '\0';
            cc_navigate_to(cc, CC_PAGE_WIFI);
            // Cached networks render in 0ms; start background rescan silently
            run_cmd_async("nmcli dev wifi rescan 2>/dev/null");
            refresh_wifi(cc);
            break;
        case CC_MODULE_BLUETOOTH_TOGGLE:
            if (cc->bluetooth_available) {
                cc->bluetooth_enabled = !cc->bluetooth_enabled;
                if (!cc->bluetooth_enabled) cc->bluetooth_device[0] = '\0';
                apply_bluetooth(cc, cc->bluetooth_enabled);
                cc_arm_anim(cc);
            }
            break;
        case CC_MODULE_BLUETOOTH:
            cc->bt_status_msg[0] = '\0';
            cc_navigate_to(cc, CC_PAGE_BLUETOOTH);
            refresh_bluetooth(cc);
            break;
        case CC_MODULE_HOTSPOT:
            if (!cc->hotspot_enabled) {
                run_cmd_async("nmcli dev wifi hotspot 2>/dev/null");
                cc->hotspot_enabled = true;
            } else {
                run_cmd_async("nmcli con down Hotspot 2>/dev/null || nmcli connection down id Hotspot 2>/dev/null");
                cc->hotspot_enabled = false;
            }
            break;
        case CC_MODULE_FOCUS:
            if (cc->dnd_available) {
                cc->dnd_enabled = !cc->dnd_enabled;
                apply_dnd(cc, cc->dnd_enabled);
            }
            break;
        case CC_MODULE_AURA_CONNECT:
            cc->aura_connect_enabled = true;
            app_launch_aura_connect();
            dismiss_control_center(cc);
            return true;
        case CC_MODULE_SCREEN_KEYBOARD:
            cc->screen_keyboard_enabled = !cc->screen_keyboard_enabled;
            if (cc->screen_keyboard_enabled) {
                run_cmd_async("wvkbd-mobintl 2>/dev/null || onboard 2>/dev/null");
            } else {
                run_cmd_async("pkill -x wvkbd-mobintl 2>/dev/null || pkill -x onboard 2>/dev/null");
            }
            break;
        case CC_MODULE_DISPLAY_DETAIL:
            app_launch_settings("displays");
            dismiss_control_center(cc);
            return true;
        case CC_MODULE_DISPLAY:
            if (cc->brightness_available) {
                cc->dragging = 1;
                set_slider_from_x(cc, px, 1);
            }
            break;
        case CC_MODULE_SOUND_DETAIL:
            cc_navigate_to(cc, CC_PAGE_SOUND);
            refresh_sound(cc);
            break;
        case CC_MODULE_SOUND:
            if (cc->volume_available) {
                cc->dragging = 2;
                set_slider_from_x(cc, px, 2);
            }
            break;
        case CC_MODULE_PREV:
            media_command(cc, "playerctl previous");
            break;
        case CC_MODULE_PLAY:
            media_command(cc, "playerctl play-pause");
            break;
        case CC_MODULE_NEXT:
            media_command(cc, "playerctl next");
            break;
        case CC_MODULE_BATTERY:
            app_launch_settings("power");
            dismiss_control_center(cc);
            return true;
        case CC_MODULE_DARK_MODE:
            cc->dark_mode = !cc->dark_mode;
            cc->dark_mode_available = true;
            if (cc->server) {
                cc->server->config.dark_mode = cc->dark_mode;
                config_save(&cc->server->config, NULL);
            }
            run_cmd_async(cc->dark_mode
                ? "gsettings set org.gnome.desktop.interface color-scheme 'prefer-dark' 2>/dev/null"
                : "gsettings set org.gnome.desktop.interface color-scheme 'prefer-light' 2>/dev/null");
            control_center_render(cc);
            if (cc->server) schedule_all_outputs(cc->server);
            return true;
        case CC_MODULE_SCREENSHOT:
            // Hide Control Center instantly (no closing animation) so it never appears in the screenshot
            if (cc->server) {
                cc->server->gesture_animating = false;
                cc->server->gesture_in_progress = false;
                cc->server->gesture_is_closing = false;
                cc->server->gesture_mode = GESTURE_MODE_IDLE;
                cc->server->gesture_progress = 0.0;
            }
            control_center_update_progress(cc, 0.0);
            if (cc->server) schedule_all_outputs(cc->server);
            run_cmd_async("sleep 0.06 && aurade-screenshot 2>/dev/null");
            return true;
        case CC_MODULE_USER:
            app_launch_settings("user");
            dismiss_control_center(cc);
            return true;
        case CC_MODULE_ACCESSIBILITY:
            if (cc->dark_mode_available) {
                cc->dark_mode = !cc->dark_mode;
                apply_dark_mode(cc, cc->dark_mode);
            }
            break;
        case CC_MODULE_SETTINGS:
            app_launch_settings(NULL);
            dismiss_control_center(cc);
            return true;
        default:
            break;
    }

    control_center_render(cc);
    return true;
}

void control_center_handle_motion(aurade_control_center_t *cc, double x, double y) {
    if (!cc || !cc->active) return;

    if (cc->current_page != CC_PAGE_MAIN) {
        double px = 0.0, py = 0.0;
        cc_to_panel_coords(cc, x, y, &px, &py);
        cc_handle_subpage_motion(cc, px, py);
        return;
    }

    if (cc->dragging != 0) {
        double px = 0.0;
        cc_to_panel_coords(cc, x, y, &px, NULL);
        double prev_val = (cc->dragging == 1) ? cc->brightness : cc->volume;
        set_slider_from_x(cc, px, cc->dragging);
        double cur_val = (cc->dragging == 1) ? cc->brightness : cc->volume;
        if (fabs(cur_val - prev_val) < 0.002) return;

        uint64_t now = cc_now_ms();
        if (cc->dragging == 1) {
            if (cc->br_sysfs_writable || now - cc->last_drag_apply_ms >= 25) {
                cc->last_drag_apply_ms = now;
                apply_brightness_live(cc);
            }
        } else {
            cc->volume_muted = false;
            if (now - cc->last_drag_apply_ms >= 65) {
                cc->last_drag_apply_ms = now;
                apply_volume_live(cc);
            }
        }
        if (!cc->needs_render && cc->has_full_render) {
            cc->dirty_slider = cc->dragging;
        }
        cc_request_render(cc);
        return;
    }

    cc_layout_t L = cc_layout(cc);
    double px = 0.0, py = 0.0;
    cc_to_panel_coords(cc, x, y, &px, &py);
    int module = cc_module_at(&L, px, py);

    if (module != cc->hover) {
        cc->hover = module;
        cc->dirty_slider = 0;
        cc_request_render(cc);
    }
}

void control_center_handle_release(aurade_control_center_t *cc, double x, double y) {
    if (!cc) return;
    cc->pressed = CC_MODULE_NONE;
    cc->last_drag_apply_ms = 0;

    if (cc->sub_dragging_slider) {
        cc->sub_dragging_slider = false;
        apply_volume(cc);
        control_center_render(cc);
        return;
    }

    if (cc->sub_dragging_app_idx >= 0 && cc->sub_dragging_app_idx < cc->audio_app_count) {
        cc_audio_app_t *app = &cc->audio_apps[cc->sub_dragging_app_idx];
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "pactl set-sink-input-volume %d %d%%",
                 app->index, (int)lround(app->volume * 100.0));
        run_cmd_async(cmd);
        cc->sub_dragging_app_idx = -1;
        control_center_render(cc);
        return;
    }
    cc->sub_dragging_app_idx = -1;

    if (cc->dragging == 1) {
        double px = 0.0;
        cc_to_panel_coords(cc, x, y, &px, NULL);
        set_slider_from_x(cc, px, 1);
        apply_brightness(cc);
    } else if (cc->dragging == 2) {
        double px = 0.0;
        cc_to_panel_coords(cc, x, y, &px, NULL);
        set_slider_from_x(cc, px, 2);
        apply_volume(cc);
    }
    cc->dragging = 0;
    control_center_render(cc);
}

bool control_center_handle_key(aurade_control_center_t *cc, uint32_t keyval, bool pressed) {
    if (!cc || !cc->active || !pressed) return false;

    if (keyval == XKB_KEY_Escape) {
        if (cc->password_prompt_open) {
            cc->password_prompt_open = false;
            cc->wifi_status_msg[0] = '\0';
            cc_arm_anim(cc);
            control_center_render(cc);
            return true;
        }
        if (cc->current_page != CC_PAGE_MAIN) {
            cc_navigate_to(cc, CC_PAGE_MAIN);
            cc_refresh_all(cc);
            control_center_render(cc);
            return true;
        }
        dismiss_control_center(cc);
        return true;
    }

    if (cc->current_page == CC_PAGE_WIFI && cc->password_prompt_open) {
        if (keyval == XKB_KEY_Return || keyval == XKB_KEY_KP_Enter) {
            connect_to_wifi(cc, cc->selected_ssid, cc->wifi_password);
            return true;
        }
        if (keyval == XKB_KEY_BackSpace) {
            size_t len = strlen(cc->wifi_password);
            if (len > 0) {
                cc->wifi_password[len - 1] = '\0';
                control_center_render(cc);
            }
            return true;
        }

        char buf[8] = {0};
        int n = xkb_keysym_to_utf8(keyval, buf, sizeof(buf));
        if (n > 0 && (unsigned char)buf[0] >= 32 && (unsigned char)buf[0] != 127) {
            size_t len = strlen(cc->wifi_password);
            if (len + (size_t)n < sizeof(cc->wifi_password) - 1) {
                strcat(cc->wifi_password, buf);
                control_center_render(cc);
            }
            return true;
        }
        return true;
    }

    return false;
}

const char *control_center_cursor(aurade_control_center_t *cc, double x, double y) {
    if (!cc || !cc->active) return "default";
    cc_layout_t L = cc_layout(cc);
    double px = 0.0, py = 0.0;
    cc_to_panel_coords(cc, x, y, &px, &py);

    if (cc->current_page != CC_PAGE_MAIN) {
        if (cc->password_prompt_open && cc_sub_hit(px, py, cc->pw_input_rect)) {
            return "text";
        }
        if (cc_sub_hit(px, py, cc->sub_back_rect) ||
            cc_sub_hit(px, py, cc->sub_toggle_rect) ||
            cc_sub_hit(px, py, cc->sub_scan_rect) ||
            cc_sub_hit(px, py, cc->sub_settings_rect) ||
            cc->sub_hover_row != -1 ||
            (cc->password_prompt_open && (cc_sub_hit(px, py, cc->pw_cancel_rect) || cc_sub_hit(px, py, cc->pw_connect_rect))) ||
            (cc->current_page == CC_PAGE_SOUND && cc_sub_hit(px, py, cc->sound_sub_mute_rect))) {
            return "pointer";
        }
        return "default";
    }

    return cc_module_at(&L, px, py) != CC_MODULE_NONE ? "pointer" : "default";
}

void control_center_destroy(aurade_control_center_t *cc) {
    if (!cc) return;
    if (cc->anim_timer) {
        wl_event_source_remove(cc->anim_timer);
        cc->anim_timer = NULL;
    }
    if (cc->refresh_timer) {
        wl_event_source_remove(cc->refresh_timer);
        cc->refresh_timer = NULL;
    }
    if (cc->np_timer) {
        wl_event_source_remove(cc->np_timer);
        cc->np_timer = NULL;
    }
    if (cc->probe_event_source) {
        wl_event_source_remove(cc->probe_event_source);
        cc->probe_event_source = NULL;
    }
    if (cc->probe_event_fd >= 0) {
        close(cc->probe_event_fd);
        cc->probe_event_fd = -1;
    }
    pthread_mutex_destroy(&cc->probe_mutex);
    if (cc->blur_node) {
        wlr_scene_node_destroy(&cc->blur_node->node);
        cc->blur_node = NULL;
    }
    for (int i = 0; i < CC_MAX_TILE_BLURS; i++) {
        if (cc->tile_blurs[i]) {
            wlr_scene_node_destroy(&cc->tile_blurs[i]->node);
            cc->tile_blurs[i] = NULL;
        }
    }
    free(cc);
}

void control_center_sync_audio(aurade_control_center_t *cc, double volume, bool muted) {
    if (!cc) return;
    cc->volume = volume;
    cc->volume_muted = muted;
    cc->volume_available = true;
    if (control_center_is_open(cc)) {
        control_center_render(cc);
    }
}

void control_center_sync_brightness(aurade_control_center_t *cc, double brightness) {
    if (!cc) return;
    cc->brightness = brightness;
    cc->brightness_available = true;
    if (control_center_is_open(cc)) {
        control_center_render(cc);
    }
}
