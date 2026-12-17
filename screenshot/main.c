#include <cairo.h>
#include <curl/curl.h>
#include <fcntl.h>
#include <gtk/gtk.h>
#include <gtk4-layer-shell.h>
#include <json-c/json.h>
#include <math.h>
#include <pango/pangocairo.h>
#include <pthread.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define SHOT_FONT "Inter"
#define SHOT_MAX_OCR_WORDS 512
#define SHOT_MAX_TEXT_BYTES 16384
#define SHOT_REC_STATE_PATH "/tmp/aurade-rec.state"
#define SHOT_LOCK_PATH "/tmp/aurade-screenshot.lock"

typedef enum {
    SHOT_MODE_STILL = 0,
    SHOT_MODE_VIDEO,
} shot_mode_t;

typedef enum {
    SHOT_TARGET_SELECTION = 0,
    SHOT_TARGET_FULLSCREEN,
} shot_target_t;

typedef enum {
    HANDLE_NONE = 0,
    HANDLE_NEW,
    HANDLE_MOVE,
    HANDLE_NW,
    HANDLE_NE,
    HANDLE_SW,
    HANDLE_SE,
    HANDLE_N,
    HANDLE_S,
    HANDLE_W,
    HANDLE_E,
} drag_handle_t;

typedef struct {
    char text[128];
    double x, y, w, h;
    int line_idx;
} shot_ocr_word_t;

#define SHOT_MAX_PINNED 4
#define SHOT_MAX_STROKES 128

typedef struct {
    double x, y;
} shot_pt_t;

typedef struct {
    shot_pt_t *pts;
    int count;
    int cap;
    double size;
    double r, g, b;
    bool is_arrow;
} shot_stroke_t;

typedef struct {
    double r, g, b;
} shot_rgb_t;

static const shot_rgb_t SHOT_BRUSH_COLORS[] = {
    { 1.00, 0.23, 0.19 }, // Red
    { 1.00, 0.84, 0.04 }, // Yellow
    { 0.19, 0.82, 0.35 }, // Green
    { 0.04, 0.52, 1.00 }, // Blue
    { 0.75, 0.35, 0.95 }, // Purple
    { 1.00, 1.00, 1.00 }, // White
    { 0.11, 0.11, 0.12 }, // Black
};
#define SHOT_BRUSH_COLOR_COUNT ((int)(sizeof(SHOT_BRUSH_COLORS) / sizeof(SHOT_BRUSH_COLORS[0])))

typedef struct {
    const char *code;
    const char *badge;
    const char *name;
} shot_lang_def_t;

static const shot_lang_def_t SHOT_LANGS[] = {
    { "uk",    "UK", "Ukrainian" },
    { "en",    "EN", "English" },
    { "pl",    "PL", "Polish" },
    { "de",    "DE", "German" },
    { "fr",    "FR", "French" },
    { "es",    "ES", "Spanish" },
    { "it",    "IT", "Italian" },
    { "pt",    "PT", "Portuguese" },
    { "nl",    "NL", "Dutch" },
    { "cs",    "CS", "Czech" },
    { "sk",    "SK", "Slovak" },
    { "ro",    "RO", "Romanian" },
    { "hu",    "HU", "Hungarian" },
    { "bg",    "BG", "Bulgarian" },
    { "hr",    "HR", "Croatian" },
    { "sr",    "SR", "Serbian" },
    { "el",    "EL", "Greek" },
    { "tr",    "TR", "Turkish" },
    { "sv",    "SV", "Swedish" },
    { "no",    "NO", "Norwegian" },
    { "da",    "DA", "Danish" },
    { "fi",    "FI", "Finnish" },
    { "lt",    "LT", "Lithuanian" },
    { "lv",    "LV", "Latvian" },
    { "et",    "ET", "Estonian" },
    { "ja",    "JA", "Japanese" },
    { "ko",    "KO", "Korean" },
    { "zh-CN", "ZH", "Chinese" },
    { "ar",    "AR", "Arabic" },
    { "hi",    "HI", "Hindi" },
    { "he",    "HE", "Hebrew" },
    { "ka",    "KA", "Georgian" },
};
#define SHOT_LANG_COUNT ((int)(sizeof(SHOT_LANGS) / sizeof(SHOT_LANGS[0])))

typedef struct {
    GtkApplication *app;
    GtkWidget *window;
    GtkWidget *darea;

    cairo_surface_t *freeze_surf;
    cairo_surface_t *freeze_surf_cursor;
    int freeze_w, freeze_h;
    int width, height;
    bool show_cursor;

    // AuraDE Liquid Glass parameters loaded from ~/.config/aurade/aurade.conf
    bool lg_enabled;
    double glass_light;
    double glass_bezel;
    double glass_refraction;

    // Freehand annotation / drawing state
    bool draw_mode;
    int draw_tool; // 0 = brush, 1 = arrow
    bool drawing_stroke;
    shot_stroke_t strokes[SHOT_MAX_STROKES];
    int stroke_count;
    int brush_color_idx;
    double brush_size;
    double dbar_x, dbar_y, dbar_w, dbar_h;
    int hover_draw_btn; // 20=brush, 21=arrow, 1..7 colors, 10=size-, 11=size+, 12=undo

    shot_mode_t mode;
    shot_target_t target;
    bool record_mic;
    bool record_sys_audio;

    // Selection box (widget logical coords)
    double sel_x, sel_y, sel_w, sel_h;
    bool has_selection;
    bool dragging;
    drag_handle_t active_handle;
    double drag_start_mouse_x, drag_start_mouse_y;
    double drag_start_box_x, drag_start_box_y, drag_start_box_w, drag_start_box_h;
    double cur_x, cur_y;

    // Toolbar
    double bar_x, bar_y, bar_w, bar_h;
    int hover_button;

    // OCR & Translation
    pthread_mutex_t ocr_lock;
    uint64_t job_seq;
    bool ocr_busy;
    bool ocr_done;
    char ocr_error[200];
    shot_ocr_word_t ocr_words[SHOT_MAX_OCR_WORDS];
    int ocr_word_count;
    char ocr_fallback_text[SHOT_MAX_TEXT_BYTES];

    // Word selection
    bool selecting_text;
    int sel_word_anchor;
    int sel_word_end;
    int hover_word_idx;

    // Contextual pill
    double ctx_x, ctx_y, ctx_w, ctx_h;
    int hover_ctx_btn;

    // Floating Translation Card
    bool tr_visible;
    bool tr_busy;
    char tr_target_lang[16];
    char tr_detected_src[16];
    char tr_source_text[SHOT_MAX_TEXT_BYTES];
    char tr_result_text[SHOT_MAX_TEXT_BYTES];
    char tr_error[200];
    double tr_scroll_y;
    double tr_max_scroll;
    double tr_x, tr_y, tr_w, tr_h;
    int hover_tr_btn;

    // Pinned languages & dropdown language menu
    char pinned_langs[SHOT_MAX_PINNED][16];
    int pinned_count;
    bool lang_menu_open;
    double lang_menu_x, lang_menu_y, lang_menu_w, lang_menu_h;
    double lang_menu_scroll_y, lang_menu_max_scroll;
    int hover_lang_row;
    bool hover_lang_pin;

    // Clipboard feedback
    uint64_t copied_until_ms;
    int copied_which;
    guint feedback_timer_id;
} shot_app_t;

static int clamp_int(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
static double clamp_double(double v, double lo, double hi) { return v < lo ? lo : (v > hi ? hi : v); }

static uint64_t get_time_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

static void queue_redraw(shot_app_t *st) {
    if (st && st->darea) gtk_widget_queue_draw(st->darea);
}

static gboolean redraw_idle_cb(gpointer data) {
    shot_app_t *st = data;
    queue_redraw(st);
    return G_SOURCE_REMOVE;
}

static void schedule_redraw_from_worker(shot_app_t *st) {
    g_idle_add(redraw_idle_cb, st);
}

static void set_cursor_name(shot_app_t *st, const char *name) {
    if (!st || !st->darea) return;
    GdkCursor *cur = gdk_cursor_new_from_name(name ? name : "default", NULL);
    gtk_widget_set_cursor(st->darea, cur);
    if (cur) g_object_unref(cur);
}

// ---------------------------------------------------------------------------
// CAIRO DRAWING HELPERS
// ---------------------------------------------------------------------------

static void draw_rounded_rect(cairo_t *cr, double x, double y, double w, double h, double r) {
    if (r > w * 0.5) r = w * 0.5;
    if (r > h * 0.5) r = h * 0.5;
    if (r < 0.0) r = 0.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -M_PI * 0.5, 0.0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0.0, M_PI * 0.5);
    cairo_arc(cr, x + r, y + h - r, r, M_PI * 0.5, M_PI);
    cairo_arc(cr, x + r, y + r, r, M_PI, M_PI * 1.5);
    cairo_close_path(cr);
}

static void draw_drop_shadow(cairo_t *cr, double x, double y, double w, double h,
                             double r, double spread, double alpha) {
    for (int i = 3; i >= 1; i--) {
        double s = spread * ((double)i / 3.0) * 0.45;
        draw_rounded_rect(cr, x - s, y - s * 0.5 + 4.0, w + s * 2.0, h + s * 1.6, r + s);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, alpha * 0.22);
        cairo_fill(cr);
    }
}

static void load_aurade_glass_prefs(shot_app_t *st) {
    st->lg_enabled = true;
    st->glass_light = 1.0;
    st->glass_bezel = 28.0;
    st->glass_refraction = 22.0;

    const char *home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : "/tmp";
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/.config/aurade/aurade.conf", home);
    FILE *fp = fopen(path, "r");
    if (!fp) return;

    char line[512];
    bool in_blur = false;
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\0' || *p == '\n') continue;
        if (strncmp(p, "blur", 4) == 0 && (p[4] == ' ' || p[4] == '\t' || p[4] == '{')) {
            in_blur = true;
            continue;
        }
        if (in_blur && *p == '}') {
            in_blur = false;
            continue;
        }
        if (!in_blur) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *key = p;
        char *ke = eq - 1;
        while (ke > key && (*ke == ' ' || *ke == '\t')) *ke-- = '\0';
        char *val = eq + 1;
        while (*val == ' ' || *val == '\t') val++;
        if (strcmp(key, "liquid_glass") == 0) {
            st->lg_enabled = (strncmp(val, "true", 4) == 0 || *val == '1');
        } else if (strcmp(key, "glass_light") == 0) {
            st->glass_light = clamp_double(atof(val), 0.0, 4.0);
        } else if (strcmp(key, "glass_bezel") == 0) {
            st->glass_bezel = clamp_double(atof(val), 4.0, 64.0);
        } else if (strcmp(key, "glass_refraction") == 0) {
            st->glass_refraction = clamp_double(atof(val), 0.0, 64.0);
        }
    }
    fclose(fp);
}

static inline uint32_t sample_rgb24_bilinear(const uint8_t *base, int stride, int sw, int sh, double fx, double fy) {
    if (fx < 0.0) fx = 0.0;
    if (fy < 0.0) fy = 0.0;
    if (fx > sw - 1.001) fx = sw - 1.001;
    if (fy > sh - 1.001) fy = sh - 1.001;
    int x0 = (int)fx, y0 = (int)fy;
    int x1 = x0 + 1 < sw ? x0 + 1 : x0;
    int y1 = y0 + 1 < sh ? y0 + 1 : y0;
    double tx = fx - x0, ty = fy - y0;
    const uint32_t *r0 = (const uint32_t *)(base + (size_t)y0 * (size_t)stride);
    const uint32_t *r1 = (const uint32_t *)(base + (size_t)y1 * (size_t)stride);
    uint32_t p00 = r0[x0], p10 = r0[x1], p01 = r1[x0], p11 = r1[x1];
    double w00 = (1.0 - tx) * (1.0 - ty);
    double w10 = tx * (1.0 - ty);
    double w01 = (1.0 - tx) * ty;
    double w11 = tx * ty;
    int rr = (int)(((p00 >> 16) & 0xFF) * w00 + ((p10 >> 16) & 0xFF) * w10 + ((p01 >> 16) & 0xFF) * w01 + ((p11 >> 16) & 0xFF) * w11);
    int gg = (int)(((p00 >> 8) & 0xFF) * w00 + ((p10 >> 8) & 0xFF) * w10 + ((p01 >> 8) & 0xFF) * w01 + ((p11 >> 8) & 0xFF) * w11);
    int bb = (int)((p00 & 0xFF) * w00 + (p10 & 0xFF) * w10 + (p01 & 0xFF) * w01 + (p11 & 0xFF) * w11);
    return 0xFF000000u | ((uint32_t)clamp_int(rr, 0, 255) << 16) |
           ((uint32_t)clamp_int(gg, 0, 255) << 8) | (uint32_t)clamp_int(bb, 0, 255);
}

static cairo_surface_t *active_freeze_surf(const shot_app_t *st);

static void draw_liquid_glass_pill(cairo_t *cr, const shot_app_t *st,
                                   double x, double y, double w, double h, double r) {
    draw_drop_shadow(cr, x, y + 2.0, w, h, r, 14.0, 0.30);

    double gl = st ? st->glass_light : 0.0;
    double gl_k = clamp_double(gl, 0.0, 4.0);

    // 1. Real optical Liquid Glass refraction (Snell's law + chromatic dispersion along curved bezel, zero blur)
    cairo_save(cr);
    draw_rounded_rect(cr, x, y, w, h, r);
    cairo_clip(cr);

    cairo_surface_t *src = active_freeze_surf(st);
    if (st && st->lg_enabled && src && st->width > 0 && st->height > 0 &&
        st->freeze_w > 0 && st->freeze_h > 0 && w >= 4.0 && h >= 4.0) {
        int iw = (int)ceil(w), ih = (int)ceil(h);
        cairo_surface_t *lens = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, iw, ih);
        if (lens && cairo_surface_status(lens) == CAIRO_STATUS_SUCCESS) {
            cairo_surface_flush(src);
            const uint8_t *sbase = cairo_image_surface_get_data(src);
            int sstride = cairo_image_surface_get_stride(src);
            int sw = st->freeze_w, sh = st->freeze_h;
            double sx = (double)sw / (double)st->width;
            double sy = (double)sh / (double)st->height;

            uint8_t *dbase = cairo_image_surface_get_data(lens);
            int dstride = cairo_image_surface_get_stride(lens);

            double half_w = w * 0.5, half_h = h * 0.5;
            double rad = fmin(r, fmin(half_w, half_h));
            double bx_sdf = half_w - rad, by_sdf = half_h - rad;
            double bz = fmin(fmax(st->glass_bezel, 4.0), fmin(half_w, half_h) * 0.48);
            double thickness = fmax(st->glass_refraction, 0.0);
            double disp_k = 0.055;
            double min_sx = (x + 1.0) * sx, max_sx = (x + w - 1.0) * sx;
            double min_sy = (y + 1.0) * sy, max_sy = (y + h - 1.0) * sy;

            for (int py = 0; py < ih; py++) {
                uint32_t *dst = (uint32_t *)(dbase + (size_t)py * (size_t)dstride);
                double ly = (double)py + 0.5;
                double p_y = ly - half_h;
                double abs_py = fabs(p_y);
                double q_y = abs_py - by_sdf;
                for (int px = 0; px < iw; px++) {
                    double lx = (double)px + 0.5;
                    double p_x = lx - half_w;
                    double abs_px = fabs(p_x);
                    double q_x = abs_px - bx_sdf;

                    double base_sx = (x + lx) * sx;
                    double base_sy = (y + ly) * sy;

                    // Fast interior path: no refraction needed far from bezel
                    if (abs_px < (half_w - bz) && abs_py < (half_h - bz)) {
                        dst[px] = sample_rgb24_bilinear(sbase, sstride, sw, sh, base_sx, base_sy);
                        continue;
                    }

                    double mx = q_x > 0.0 ? q_x : 0.0;
                    double my = q_y > 0.0 ? q_y : 0.0;
                    double dist_from_edge = hypot(mx, my) + fmin(fmax(q_x, q_y), 0.0) - rad;
                    double d_in = -dist_from_edge;
                    if (d_in <= 0.0 || d_in >= bz) {
                        dst[px] = sample_rgb24_bilinear(sbase, sstride, sw, sh, base_sx, base_sy);
                        continue;
                    }

                    double u = clamp_double(d_in / bz, 0.0, 1.0);
                    double sgx = p_x >= 0.0 ? 1.0 : -1.0;
                    double sgy = p_y >= 0.0 ? 1.0 : -1.0;
                    double mlen = hypot(mx, my);
                    double gx, gy;
                    if (mlen > 1e-4) {
                        gx = (mx / mlen) * sgx;
                        gy = (my / mlen) * sgy;
                    } else if (q_x > q_y) {
                        gx = sgx; gy = 0.0;
                    } else {
                        gx = 0.0; gy = sgy;
                    }

                    // Exact curved-glass Snell refraction (same optics as scenefx tex.frag)
                    double om = 1.0 - u;
                    double om3 = om * om * om;
                    double om4 = om * om3;
                    double base_term = fmax(1.0 - om4, 1e-3);
                    double root = sqrt(base_term);
                    double denom = sqrt(base_term * root);
                    double slope = fmin(om3 / fmax(denom, 1e-3), 4.5);

                    double nx = gx * slope, ny = gy * slope, nz = 1.0;
                    double nlen = sqrt(nx * nx + ny * ny + nz * nz);
                    nx /= nlen; ny /= nlen; nz /= nlen;

                    // refract(I=(0,0,-1), N, eta=1/1.5)
                    double eta = 1.0 / 1.5;
                    double ndoti = -nz;
                    double k = 1.0 - eta * eta * (1.0 - ndoti * ndoti);
                    double rdx = 0.0, rdy = 0.0, rdz = -1.0;
                    if (k >= 0.0) {
                        double c = eta * ndoti + sqrt(k);
                        rdx = -c * nx;
                        rdy = -c * ny;
                        rdz = -eta - c * nz;
                    }
                    double inv_z = 1.0 / fmax(-rdz, 0.2);
                    double dx_off = rdx * inv_z * thickness * sx;
                    double dy_off = rdy * inv_z * thickness * sy;

                    // Chromatic dispersion (R/G/B slightly separated like real glass)
                    uint32_t pr = sample_rgb24_bilinear(sbase, sstride, sw, sh,
                        clamp_double(base_sx + dx_off * (1.0 + disp_k), min_sx, max_sx),
                        clamp_double(base_sy + dy_off * (1.0 + disp_k), min_sy, max_sy));
                    uint32_t pg = sample_rgb24_bilinear(sbase, sstride, sw, sh,
                        clamp_double(base_sx + dx_off, min_sx, max_sx),
                        clamp_double(base_sy + dy_off, min_sy, max_sy));
                    uint32_t pb = sample_rgb24_bilinear(sbase, sstride, sw, sh,
                        clamp_double(base_sx + dx_off * (1.0 - disp_k), min_sx, max_sx),
                        clamp_double(base_sy + dy_off * (1.0 - disp_k), min_sy, max_sy));

                    double rr = (double)((pr >> 16) & 0xFF);
                    double gg = (double)((pg >> 8) & 0xFF);
                    double bb = (double)(pb & 0xFF);

                    // Subtle glass internal darkening + optional specular edge light scaled by glass_light
                    double inner_dark = 1.0 - 0.06 * exp(-d_in / (bz * 0.45));
                    rr *= inner_dark; gg *= inner_dark; bb *= inner_dark;

                    if (gl_k > 0.001) {
                        double facing = gx * (-0.55) + gy * (-0.83);
                        double spec = pow(fmax(facing, 0.0), 1.6) + 0.55 * pow(fmax(-facing, 0.0), 2.2);
                        double hair = exp(-d_in / 1.2);
                        double wide = exp(-d_in / 5.0);
                        double hi = (hair * (0.08 + 0.22 * spec) + wide * 0.025 * (0.12 + spec)) * 0.35 * gl_k * 255.0;
                        rr += hi; gg += hi; bb += hi;
                    }

                    dst[px] = 0xFF000000u |
                              ((uint32_t)clamp_int((int)lround(rr), 0, 255) << 16) |
                              ((uint32_t)clamp_int((int)lround(gg), 0, 255) << 8) |
                              (uint32_t)clamp_int((int)lround(bb), 0, 255);
                }
            }
            cairo_surface_mark_dirty(lens);
            cairo_set_source_surface(cr, lens, x, y);
            cairo_paint(cr);
            cairo_surface_destroy(lens);
        }
    }

    // 2. Clean translucent smoked glass tint (clear enough to see everything underneath)
    cairo_pattern_t *tint = cairo_pattern_create_linear(x, y, x, y + h);
    cairo_pattern_add_color_stop_rgba(tint, 0.0, 0.10, 0.12, 0.17, 0.26);
    cairo_pattern_add_color_stop_rgba(tint, 1.0, 0.04, 0.05, 0.09, 0.36);
    cairo_set_source(cr, tint);
    cairo_paint(cr);
    cairo_pattern_destroy(tint);

    // 3. Surface sheen bound directly to blur.glass_light (0.00 = completely off)
    if (gl_k > 0.001) {
        double sheen_a = fmin(0.45, 0.12 * gl_k);
        cairo_pattern_t *sheen = cairo_pattern_create_linear(x, y, x, y + h * 0.45);
        cairo_pattern_add_color_stop_rgba(sheen, 0.0, 1.0, 1.0, 1.0, sheen_a);
        cairo_pattern_add_color_stop_rgba(sheen, 1.0, 1.0, 1.0, 1.0, 0.0);
        cairo_set_source(cr, sheen);
        cairo_rectangle(cr, x, y, w, h * 0.45);
        cairo_fill(cr);
        cairo_pattern_destroy(sheen);
    }
    cairo_restore(cr);

    // 4. Edge rim bound directly to blur.glass_light (at 0.00 only a subtle 0.14 glass edge; scales up with glass_light)
    draw_rounded_rect(cr, x + 0.5, y + 0.5, w - 1.0, h - 1.0, r);
    if (gl_k > 0.001) {
        double top_a = fmin(0.85, 0.14 + 0.30 * gl_k);
        double mid_a = fmin(0.55, 0.08 + 0.10 * gl_k);
        double bot_a = fmin(0.68, 0.10 + 0.18 * gl_k);
        cairo_pattern_t *rim = cairo_pattern_create_linear(x, y, x + w * 0.35, y + h);
        cairo_pattern_add_color_stop_rgba(rim, 0.0, 1.0, 1.0, 1.0, top_a);
        cairo_pattern_add_color_stop_rgba(rim, 0.5, 1.0, 1.0, 1.0, mid_a);
        cairo_pattern_add_color_stop_rgba(rim, 1.0, 1.0, 1.0, 1.0, bot_a);
        cairo_set_source(cr, rim);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
        cairo_pattern_destroy(rim);
    } else {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
    }
}

static double text_width(cairo_t *cr, const char *text, const char *font, double size, bool bold) {
    if (!text || !*text) return 0.0;
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, font);
    pango_font_description_set_weight(fd, bold ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_absolute_size(fd, size * PANGO_SCALE);
    pango_layout_set_font_description(layout, fd);
    pango_layout_set_text(layout, text, -1);
    int w = 0, h = 0;
    pango_layout_get_pixel_size(layout, &w, &h);
    pango_font_description_free(fd);
    g_object_unref(layout);
    return (double)w;
}

static void draw_text(cairo_t *cr, const char *text, const char *font, double size, bool bold,
                      double r, double g, double b, double a,
                      double x, double y, bool center_x, bool center_y) {
    if (!text) return;
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, font);
    pango_font_description_set_weight(fd, bold ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_absolute_size(fd, size * PANGO_SCALE);
    pango_layout_set_font_description(layout, fd);
    pango_layout_set_text(layout, text, -1);
    int pw = 0, ph = 0;
    pango_layout_get_pixel_size(layout, &pw, &ph);
    double dx = center_x ? (x - pw * 0.5) : x;
    double dy = center_y ? (y - ph * 0.5) : y;

    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_move_to(cr, dx, dy);
    pango_cairo_show_layout(cr, layout);
    cairo_new_path(cr);
    cairo_restore(cr);

    pango_font_description_free(fd);
    g_object_unref(layout);
}

static void draw_camera_icon(cairo_t *cr, double cx, double cy, double sz,
                             double r, double g, double b, double a) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_set_line_width(cr, 1.5);
    draw_rounded_rect(cr, cx - sz * 0.48, cy - sz * 0.28, sz * 0.96, sz * 0.68, 3.0);
    cairo_stroke(cr);
    draw_rounded_rect(cr, cx - sz * 0.20, cy - sz * 0.46, sz * 0.40, sz * 0.20, 1.5);
    cairo_fill(cr);
    cairo_arc(cr, cx, cy + sz * 0.05, sz * 0.20, 0, 2 * M_PI);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void draw_video_camera_icon(cairo_t *cr, double cx, double cy, double sz,
                                   double r, double g, double b, double a) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    draw_rounded_rect(cr, cx - sz * 0.50, cy - sz * 0.32, sz * 0.62, sz * 0.64, 3.0);
    cairo_fill(cr);
    cairo_move_to(cr, cx + sz * 0.16, cy - sz * 0.12);
    cairo_line_to(cr, cx + sz * 0.48, cy - sz * 0.32);
    cairo_line_to(cr, cx + sz * 0.48, cy + sz * 0.32);
    cairo_line_to(cr, cx + sz * 0.16, cy + sz * 0.12);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void draw_monitor_icon(cairo_t *cr, double cx, double cy, double sz,
                              double r, double g, double b, double a) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_set_line_width(cr, 1.4);
    draw_rounded_rect(cr, cx - sz * 0.48, cy - sz * 0.44, sz * 0.96, sz * 0.64, 2.5);
    cairo_stroke(cr);
    cairo_rectangle(cr, cx - 1.2, cy + sz * 0.20, 2.4, sz * 0.18);
    cairo_fill(cr);
    draw_rounded_rect(cr, cx - sz * 0.28, cy + sz * 0.38, sz * 0.56, 1.8, 0.9);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void draw_crop_icon(cairo_t *cr, double cx, double cy, double sz,
                           double r, double g, double b, double a) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_set_line_width(cr, 1.6);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    double off = sz * 0.42, arm = sz * 0.24;
    cairo_move_to(cr, cx - off, cy - off + arm); cairo_line_to(cr, cx - off, cy - off); cairo_line_to(cr, cx - off + arm, cy - off); cairo_stroke(cr);
    cairo_move_to(cr, cx + off - arm, cy - off); cairo_line_to(cr, cx + off, cy - off); cairo_line_to(cr, cx + off, cy - off + arm); cairo_stroke(cr);
    cairo_move_to(cr, cx - off, cy + off - arm); cairo_line_to(cr, cx - off, cy + off); cairo_line_to(cr, cx - off + arm, cy + off); cairo_stroke(cr);
    cairo_move_to(cr, cx + off - arm, cy + off); cairo_line_to(cr, cx + off, cy + off); cairo_line_to(cr, cx + off, cy + off - arm); cairo_stroke(cr);
    cairo_restore(cr);
}

static void draw_mic_icon(cairo_t *cr, double cx, double cy, double sz, bool enabled) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, enabled ? 0.25 : 1.0, enabled ? 0.95 : 1.0, enabled ? 0.45 : 1.0, enabled ? 1.0 : 0.45);
    cairo_set_line_width(cr, 1.4);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    draw_rounded_rect(cr, cx - sz * 0.16, cy - sz * 0.44, sz * 0.32, sz * 0.52, sz * 0.16);
    cairo_fill(cr);
    cairo_arc(cr, cx, cy - sz * 0.12, sz * 0.28, 0, M_PI);
    cairo_stroke(cr);
    cairo_move_to(cr, cx, cy + sz * 0.16); cairo_line_to(cr, cx, cy + sz * 0.36); cairo_stroke(cr);
    cairo_move_to(cr, cx - sz * 0.22, cy + sz * 0.36); cairo_line_to(cr, cx + sz * 0.22, cy + sz * 0.36); cairo_stroke(cr);
    if (!enabled) {
        cairo_set_source_rgba(cr, 0.95, 0.25, 0.25, 0.90);
        cairo_set_line_width(cr, 1.6);
        cairo_move_to(cr, cx - sz * 0.38, cy - sz * 0.38);
        cairo_line_to(cr, cx + sz * 0.38, cy + sz * 0.38);
        cairo_stroke(cr);
    }
    cairo_restore(cr);
}

static void draw_sys_audio_icon(cairo_t *cr, double cx, double cy, double sz, bool enabled) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, enabled ? 0.28 : 1.0, enabled ? 0.65 : 1.0, 1.0, enabled ? 1.0 : 0.45);
    cairo_set_line_width(cr, 1.4);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_move_to(cr, cx - sz * 0.36, cy - sz * 0.14);
    cairo_line_to(cr, cx - sz * 0.18, cy - sz * 0.14);
    cairo_line_to(cr, cx + sz * 0.06, cy - sz * 0.34);
    cairo_line_to(cr, cx + sz * 0.06, cy + sz * 0.34);
    cairo_line_to(cr, cx - sz * 0.18, cy + sz * 0.14);
    cairo_line_to(cr, cx - sz * 0.36, cy + sz * 0.14);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_arc(cr, cx + sz * 0.06, cy, sz * 0.22, -M_PI / 3.5, M_PI / 3.5); cairo_stroke(cr);
    cairo_arc(cr, cx + sz * 0.06, cy, sz * 0.38, -M_PI / 3.5, M_PI / 3.5); cairo_stroke(cr);
    if (!enabled) {
        cairo_set_source_rgba(cr, 0.95, 0.25, 0.25, 0.90);
        cairo_set_line_width(cr, 1.6);
        cairo_move_to(cr, cx - sz * 0.38, cy - sz * 0.38);
        cairo_line_to(cr, cx + sz * 0.38, cy + sz * 0.38);
        cairo_stroke(cr);
    }
    cairo_restore(cr);
}

static void draw_close_cross(cairo_t *cr, double cx, double cy, double sz, double a) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, a);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    double off = sz * 0.30;
    cairo_move_to(cr, cx - off, cy - off); cairo_line_to(cr, cx + off, cy + off); cairo_stroke(cr);
    cairo_move_to(cr, cx + off, cy - off); cairo_line_to(cr, cx - off, cy + off); cairo_stroke(cr);
    cairo_restore(cr);
}

static void draw_text_scan_icon(cairo_t *cr, double cx, double cy, double sz,
                                double r, double g, double b, double a) {
    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    double off = sz * 0.44, arm = sz * 0.20;
    cairo_move_to(cr, cx - off, cy - off + arm); cairo_line_to(cr, cx - off, cy - off); cairo_line_to(cr, cx - off + arm, cy - off); cairo_stroke(cr);
    cairo_move_to(cr, cx + off - arm, cy - off); cairo_line_to(cr, cx + off, cy - off); cairo_line_to(cr, cx + off, cy - off + arm); cairo_stroke(cr);
    cairo_move_to(cr, cx - off, cy + off - arm); cairo_line_to(cr, cx - off, cy + off); cairo_line_to(cr, cx - off + arm, cy + off); cairo_stroke(cr);
    cairo_move_to(cr, cx + off - arm, cy + off); cairo_line_to(cr, cx + off, cy + off); cairo_line_to(cr, cx + off, cy + off - arm); cairo_stroke(cr);
    cairo_set_line_width(cr, 1.8);
    cairo_move_to(cr, cx - sz * 0.22, cy - sz * 0.18); cairo_line_to(cr, cx + sz * 0.22, cy - sz * 0.18);
    cairo_move_to(cr, cx, cy - sz * 0.18); cairo_line_to(cr, cx, cy + sz * 0.24);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void draw_translate_icon(cairo_t *cr, double cx, double cy, double sz,
                                double r, double g, double b, double a) {
    draw_text(cr, "文A", SHOT_FONT, sz * 0.72, true, r, g, b, a, cx, cy, true, true);
}

static void draw_cursor_icon(cairo_t *cr, double cx, double cy, double sz,
                             double r, double g, double b, double a) {
    double s = sz * 0.48;
    cairo_save(cr);
    cairo_translate(cr, cx - s * 0.45, cy - s * 0.85);
    cairo_move_to(cr, 0.0, 0.0);
    cairo_line_to(cr, 0.0, s * 1.55);
    cairo_line_to(cr, s * 0.42, s * 1.15);
    cairo_line_to(cr, s * 0.74, s * 1.75);
    cairo_line_to(cr, s * 1.00, s * 1.62);
    cairo_line_to(cr, s * 0.68, s * 1.02);
    cairo_line_to(cr, s * 1.22, s * 1.02);
    cairo_close_path(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void draw_brush_icon(cairo_t *cr, double cx, double cy, double sz,
                            double r, double g, double b, double a) {
    double s = sz * 0.42;
    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    cairo_rotate(cr, -M_PI / 4.0);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_set_line_width(cr, 1.5);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, -s * 0.65, -s * 0.34);
    cairo_line_to(cr,  s * 0.85, -s * 0.34);
    cairo_line_to(cr,  s * 0.85,  s * 0.34);
    cairo_line_to(cr, -s * 0.65,  s * 0.34);
    cairo_close_path(cr);
    cairo_stroke(cr);
    cairo_move_to(cr, -s * 0.65, -s * 0.34);
    cairo_line_to(cr, -s * 1.15,  0.0);
    cairo_line_to(cr, -s * 0.65,  s * 0.34);
    cairo_close_path(cr);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void draw_arrow_tool_icon(cairo_t *cr, double cx, double cy, double sz,
                                 double r, double g, double b, double a) {
    double s = sz * 0.42;
    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_set_line_width(cr, 1.7);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    // Shaft from bottom-left to top-right
    cairo_move_to(cr, cx - s * 0.85, cy + s * 0.85);
    cairo_line_to(cr, cx + s * 0.70, cy - s * 0.70);
    cairo_stroke(cr);
    // Arrowhead
    cairo_move_to(cr, cx + s * 0.05, cy - s * 0.85);
    cairo_line_to(cr, cx + s * 0.88, cy - s * 0.88);
    cairo_line_to(cr, cx + s * 0.85, cy - s * 0.05);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static void draw_undo_icon(cairo_t *cr, double cx, double cy, double sz,
                           double r, double g, double b, double a) {
    double s = sz * 0.38;
    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_set_line_width(cr, 1.7);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    cairo_move_to(cr, cx - s * 0.85, cy - s * 0.30);
    cairo_line_to(cr, cx + s * 0.25, cy - s * 0.30);
    cairo_arc(cr, cx + s * 0.25, cy + s * 0.35, s * 0.65, -M_PI * 0.5, M_PI * 0.5);
    cairo_line_to(cr, cx - s * 0.35, cy + s * 1.00);
    cairo_stroke(cr);
    cairo_move_to(cr, cx - s * 0.35, cy - s * 0.85);
    cairo_line_to(cr, cx - s * 0.95, cy - s * 0.30);
    cairo_line_to(cr, cx - s * 0.35, cy + s * 0.25);
    cairo_stroke(cr);
    cairo_restore(cr);
}

static cairo_surface_t *active_freeze_surf(const shot_app_t *st) {
    if (!st) return NULL;
    if (st->show_cursor && st->freeze_surf_cursor) return st->freeze_surf_cursor;
    return st->freeze_surf;
}

static void stroke_push_pt(shot_stroke_t *s, double x, double y) {
    if (!s) return;
    if (s->count > 0) {
        double dx = x - s->pts[s->count - 1].x;
        double dy = y - s->pts[s->count - 1].y;
        if (dx * dx + dy * dy < 2.25) return;
    }
    if (s->count >= s->cap) {
        int ncap = s->cap > 0 ? s->cap * 2 : 64;
        shot_pt_t *np = realloc(s->pts, (size_t)ncap * sizeof(shot_pt_t));
        if (!np) return;
        s->pts = np;
        s->cap = ncap;
    }
    s->pts[s->count].x = x;
    s->pts[s->count].y = y;
    s->count++;
}

static void undo_last_stroke(shot_app_t *st) {
    if (!st || st->stroke_count <= 0) return;
    st->stroke_count--;
    free(st->strokes[st->stroke_count].pts);
    st->strokes[st->stroke_count].pts = NULL;
    st->strokes[st->stroke_count].count = 0;
    st->strokes[st->stroke_count].cap = 0;
}

static void free_all_strokes(shot_app_t *st) {
    if (!st) return;
    for (int i = 0; i < st->stroke_count; i++) {
        free(st->strokes[i].pts);
        st->strokes[i].pts = NULL;
        st->strokes[i].count = 0;
        st->strokes[i].cap = 0;
    }
    st->stroke_count = 0;
}

static void draw_all_strokes(cairo_t *cr, const shot_app_t *st, double ox, double oy, double sx, double sy) {
    if (!st || st->stroke_count <= 0) return;
    double scale_w = (sx + sy) * 0.5;
    cairo_save(cr);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    for (int i = 0; i < st->stroke_count; i++) {
        const shot_stroke_t *s = &st->strokes[i];
        if (s->count <= 0) continue;
        cairo_set_source_rgba(cr, s->r, s->g, s->b, 0.96);
        if (s->is_arrow && s->count >= 2) {
            double x0 = s->pts[0].x * sx - ox, y0 = s->pts[0].y * sy - oy;
            double x1 = s->pts[1].x * sx - ox, y1 = s->pts[1].y * sy - oy;
            double dx = x1 - x0, dy = y1 - y0;
            double len = hypot(dx, dy);
            double lw = s->size * scale_w;
            if (len < 2.0) {
                cairo_arc(cr, x0, y0, lw * 0.5, 0, 2.0 * M_PI);
                cairo_fill(cr);
            } else {
                double ang = atan2(dy, dx);
                double head_len = fmax(13.0 * scale_w, lw * 3.2);
                if (head_len > len * 0.65) head_len = len * 0.65;
                double head_ang = 0.48;
                double sx1 = x1 - cos(ang) * (head_len * 0.72);
                double sy1 = y1 - sin(ang) * (head_len * 0.72);
                cairo_set_line_width(cr, lw);
                cairo_move_to(cr, x0, y0);
                cairo_line_to(cr, sx1, sy1);
                cairo_stroke(cr);
                // Crisp filled arrowhead
                cairo_move_to(cr, x1, y1);
                cairo_line_to(cr, x1 - head_len * cos(ang - head_ang), y1 - head_len * sin(ang - head_ang));
                cairo_line_to(cr, x1 - head_len * cos(ang + head_ang), y1 - head_len * sin(ang + head_ang));
                cairo_close_path(cr);
                cairo_fill(cr);
            }
        } else if (s->count == 1) {
            cairo_arc(cr, s->pts[0].x * sx - ox, s->pts[0].y * sy - oy,
                      (s->size * scale_w) * 0.5, 0, 2.0 * M_PI);
            cairo_fill(cr);
        } else {
            cairo_set_line_width(cr, s->size * scale_w);
            cairo_move_to(cr, s->pts[0].x * sx - ox, s->pts[0].y * sy - oy);
            for (int k = 1; k < s->count; k++) {
                cairo_line_to(cr, s->pts[k].x * sx - ox, s->pts[k].y * sy - oy);
            }
            cairo_stroke(cr);
        }
    }
    cairo_restore(cr);
}

// ---------------------------------------------------------------------------
// CLIPBOARD + ASYNC OCR (OFFLINE TESSERACT -> ONLINE FALLBACK) + TRANSLATION
// ---------------------------------------------------------------------------

static gboolean feedback_timer_cb(gpointer data) {
    shot_app_t *st = data;
    st->copied_which = 0;
    st->feedback_timer_id = 0;
    queue_redraw(st);
    return G_SOURCE_REMOVE;
}

static void copy_text_to_clipboard(shot_app_t *st, const char *text, int which_badge) {
    if (!st || !text || !*text) return;
    if (st->window) {
        GdkClipboard *cb = gtk_widget_get_clipboard(st->window);
        if (cb) gdk_clipboard_set_text(cb, text);
    }
    int pfd[2];
    if (pipe(pfd) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            dup2(pfd[0], STDIN_FILENO);
            close(pfd[0]);
            close(pfd[1]);
            execlp("wl-copy", "wl-copy", NULL);
            _exit(127);
        } else if (pid > 0) {
            close(pfd[0]);
            size_t len = strlen(text);
            size_t off = 0;
            while (off < len) {
                ssize_t w = write(pfd[1], text + off, len - off);
                if (w <= 0) break;
                off += (size_t)w;
            }
            close(pfd[1]);
        } else {
            close(pfd[0]);
            close(pfd[1]);
        }
    }
    st->copied_until_ms = get_time_ms() + 1600;
    st->copied_which = which_badge;
    if (st->feedback_timer_id) g_source_remove(st->feedback_timer_id);
    st->feedback_timer_id = g_timeout_add(1650, feedback_timer_cb, st);
}

static pthread_once_t g_curl_once = PTHREAD_ONCE_INIT;
static void init_curl_once(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }

typedef struct {
    char *data;
    size_t len;
} mem_buf_t;

static size_t curl_write_cb(void *contents, size_t size, size_t nmemb, void *userp) {
    size_t realsize = size * nmemb;
    mem_buf_t *mem = (mem_buf_t *)userp;
    if (mem->len + realsize > 4 * 1024 * 1024) return 0;
    char *ptr = realloc(mem->data, mem->len + realsize + 1);
    if (!ptr) return 0;
    mem->data = ptr;
    memcpy(mem->data + mem->len, contents, realsize);
    mem->len += realsize;
    mem->data[mem->len] = '\0';
    return realsize;
}

static cairo_status_t png_write_cb(void *closure, const unsigned char *data, unsigned int length) {
    mem_buf_t *mem = (mem_buf_t *)closure;
    if (mem->len + length > 8 * 1024 * 1024) return CAIRO_STATUS_WRITE_ERROR;
    char *ptr = realloc(mem->data, mem->len + length);
    if (!ptr) return CAIRO_STATUS_NO_MEMORY;
    mem->data = ptr;
    memcpy(mem->data + mem->len, data, length);
    mem->len += length;
    return CAIRO_STATUS_SUCCESS;
}

static bool has_tesseract_bin(void) {
    return system("command -v tesseract >/dev/null 2>&1") == 0;
}

static bool run_offline_tesseract(const char *png_buf, size_t png_len,
                                  int ow, int oh, double rx, double ry, double rw, double rh,
                                  shot_ocr_word_t *out_words, int *out_word_cnt,
                                  char *out_full_text, size_t full_cap) {
    if (!has_tesseract_bin()) return false;

    char tmp_png[128];
    snprintf(tmp_png, sizeof(tmp_png), "/tmp/aurade_ocr_%d.png", (int)getpid());
    FILE *fp = fopen(tmp_png, "wb");
    if (!fp) return false;
    fwrite(png_buf, 1, png_len, fp);
    fclose(fp);

    const char *lang_cmds[2] = { "eng+ukr", "eng" };
    bool ok = false;
    *out_word_cnt = 0;
    out_full_text[0] = '\0';

    for (int li = 0; li < 2 && !ok; li++) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd),
                 "tesseract '%s' stdout -l %s --psm 6 tsv 2>/dev/null",
                 tmp_png, lang_cmds[li]);
        FILE *pp = popen(cmd, "r");
        if (!pp) continue;

        char line[2048];
        int line_num_hdr = 0;
        size_t foff = 0;
        int prev_line_key = -1;
        bool saw_header = false;

        while (fgets(line, sizeof(line), pp)) {
            if (!saw_header) {
                saw_header = true;
                continue;
            }
            // TSV columns: level page_num block_num par_num line_num word_num left top width height conf text
            char *cols[12] = {0};
            int ci = 0;
            char *p = line;
            cols[ci++] = p;
            while (*p && ci < 12) {
                if (*p == '\t') {
                    *p = '\0';
                    cols[ci++] = p + 1;
                }
                p++;
            }
            if (ci < 12) continue;
            int level = atoi(cols[0]);
            if (level != 5) continue;
            char *wtxt = cols[11];
            size_t wl = strlen(wtxt);
            while (wl > 0 && (wtxt[wl - 1] == '\n' || wtxt[wl - 1] == '\r' || wtxt[wl - 1] == ' ')) {
                wtxt[--wl] = '\0';
            }
            if (wl == 0) continue;

            int lkey = atoi(cols[2]) * 10000 + atoi(cols[3]) * 100 + atoi(cols[4]);
            if (lkey != prev_line_key) {
                line_num_hdr++;
                prev_line_key = lkey;
            }
            double left_px = atof(cols[6]);
            double top_px  = atof(cols[7]);
            double wid_px  = atof(cols[8]);
            double hei_px  = atof(cols[9]);

            if (*out_word_cnt < SHOT_MAX_OCR_WORDS) {
                shot_ocr_word_t *dst = &out_words[(*out_word_cnt)++];
                snprintf(dst->text, sizeof(dst->text), "%s", wtxt);
                dst->x = rx + (left_px / (double)ow) * rw;
                dst->y = ry + (top_px / (double)oh) * rh;
                dst->w = fmax(4.0, (wid_px / (double)ow) * rw);
                dst->h = fmax(8.0, (hei_px / (double)oh) * rh);
                dst->line_idx = line_num_hdr;
            }

            if (foff + wl + 3 < full_cap) {
                if (foff > 0) {
                    bool same_line = (*out_word_cnt > 1 && out_words[*out_word_cnt - 2].line_idx == line_num_hdr);
                    out_full_text[foff++] = same_line ? ' ' : '\n';
                }
                memcpy(out_full_text + foff, wtxt, wl);
                foff += wl;
                out_full_text[foff] = '\0';
            }
            ok = true;
        }
        int rc = pclose(pp);
        if (rc != 0 && !ok) continue;
    }

    unlink(tmp_png);
    return ok;
}

static bool run_online_ocr_engine(const char *png_buf, size_t png_len, const char *engine_str,
                                  int ow, int oh, double rx, double ry, double rw, double rh,
                                  shot_ocr_word_t *out_words, int *out_word_cnt,
                                  char *out_full_text, size_t full_cap, char *out_err, size_t err_cap) {
    CURL *curl = curl_easy_init();
    if (!curl) return false;

    struct curl_slist *headers = NULL;
    headers = curl_slist_append(headers, "apikey: helloworld");

    curl_mime *mime = curl_mime_init(curl);
    curl_mimepart *part = curl_mime_addpart(mime);
    curl_mime_name(part, "file");
    curl_mime_data(part, png_buf, png_len);
    curl_mime_filename(part, "capture.png");
    curl_mime_type(part, "image/png");

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "isOverlayRequired");
    curl_mime_data(part, "true", CURL_ZERO_TERMINATED);

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "OCREngine");
    curl_mime_data(part, engine_str, CURL_ZERO_TERMINATED);

    part = curl_mime_addpart(mime);
    curl_mime_name(part, "language");
    curl_mime_data(part, strcmp(engine_str, "2") == 0 ? "auto" : "eng", CURL_ZERO_TERMINATED);

    mem_buf_t resp = {0};
    curl_easy_setopt(curl, CURLOPT_URL, "https://api.ocr.space/parse/image");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_MIMEPOST, mime);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (X11; Linux x86_64) AuraDE/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 8L);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);

    curl_mime_free(mime);
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (res != CURLE_OK || http_code != 200 || !resp.data) {
        if (out_err && err_cap > 0) {
            snprintf(out_err, err_cap, "OCR HTTP %ld (%s)", http_code, curl_easy_strerror(res));
        }
        free(resp.data);
        return false;
    }

    bool ok = false;
    *out_word_cnt = 0;
    out_full_text[0] = '\0';
    size_t foff = 0;

    struct json_object *root = json_tokener_parse(resp.data);
    if (root) {
        struct json_object *err_flag = NULL, *pr_arr = NULL, *err_msg = NULL;
        bool is_err = json_object_object_get_ex(root, "IsErroredOnProcessing", &err_flag) &&
                      json_object_get_boolean(err_flag);
        if (is_err && json_object_object_get_ex(root, "ErrorMessage", &err_msg) && err_msg) {
            const char *emsg = NULL;
            if (json_object_is_type(err_msg, json_type_array) && json_object_array_length(err_msg) > 0) {
                emsg = json_object_get_string(json_object_array_get_idx(err_msg, 0));
            } else if (json_object_is_type(err_msg, json_type_string)) {
                emsg = json_object_get_string(err_msg);
            }
            if (emsg && out_err && err_cap > 0) snprintf(out_err, err_cap, "%s", emsg);
        }
        if (!is_err && json_object_object_get_ex(root, "ParsedResults", &pr_arr) &&
            pr_arr && json_object_is_type(pr_arr, json_type_array) &&
            json_object_array_length(pr_arr) > 0) {
            ok = true;
            struct json_object *pr0 = json_object_array_get_idx(pr_arr, 0);
            struct json_object *overlay = NULL, *lines = NULL, *pt = NULL;

            if (pr0 && json_object_object_get_ex(pr0, "TextOverlay", &overlay) && overlay &&
                json_object_object_get_ex(overlay, "Lines", &lines) && lines &&
                json_object_is_type(lines, json_type_array)) {
                int nlines = (int)json_object_array_length(lines);
                for (int l = 0; l < nlines; l++) {
                    struct json_object *lobj = json_object_array_get_idx(lines, l);
                    struct json_object *words = NULL;
                    if (!lobj || !json_object_object_get_ex(lobj, "Words", &words) ||
                        !words || !json_object_is_type(words, json_type_array)) continue;
                    int nwords = (int)json_object_array_length(words);
                    bool added_in_line = false;
                    for (int w = 0; w < nwords && *out_word_cnt < SHOT_MAX_OCR_WORDS; w++) {
                        struct json_object *wobj = json_object_array_get_idx(words, w);
                        if (!wobj) continue;
                        struct json_object *wt = NULL, *wl = NULL, *wtop = NULL, *ww = NULL, *wh = NULL;
                        const char *wstr = json_object_object_get_ex(wobj, "WordText", &wt) ? json_object_get_string(wt) : NULL;
                        if (!wstr || !*wstr) continue;
                        double left_px = json_object_object_get_ex(wobj, "Left", &wl) ? json_object_get_double(wl) : 0.0;
                        double top_px  = json_object_object_get_ex(wobj, "Top", &wtop) ? json_object_get_double(wtop) : 0.0;
                        double wid_px  = json_object_object_get_ex(wobj, "Width", &ww) ? json_object_get_double(ww) : 8.0;
                        double hei_px  = json_object_object_get_ex(wobj, "Height", &wh) ? json_object_get_double(wh) : 12.0;

                        shot_ocr_word_t *dst = &out_words[(*out_word_cnt)++];
                        snprintf(dst->text, sizeof(dst->text), "%s", wstr);
                        dst->x = rx + (left_px / (double)ow) * rw;
                        dst->y = ry + (top_px / (double)oh) * rh;
                        dst->w = fmax(4.0, (wid_px / (double)ow) * rw);
                        dst->h = fmax(8.0, (hei_px / (double)oh) * rh);
                        dst->line_idx = l;

                        if (foff + strlen(wstr) + 3 < full_cap) {
                            if (added_in_line) out_full_text[foff++] = ' ';
                            else if (foff > 0) out_full_text[foff++] = '\n';
                            size_t wl_len = strlen(wstr);
                            memcpy(out_full_text + foff, wstr, wl_len);
                            foff += wl_len;
                            out_full_text[foff] = '\0';
                        }
                        added_in_line = true;
                    }
                }
            }
            if (foff == 0 && pr0 && json_object_object_get_ex(pr0, "ParsedText", &pt) && pt) {
                const char *pts = json_object_get_string(pt);
                if (pts && *pts) {
                    snprintf(out_full_text, full_cap, "%s", pts);
                    size_t tl = strlen(out_full_text);
                    while (tl > 0 && (out_full_text[tl - 1] == '\r' || out_full_text[tl - 1] == '\n' || out_full_text[tl - 1] == ' ')) {
                        out_full_text[--tl] = '\0';
                    }
                }
            }
        }
        json_object_put(root);
    }
    free(resp.data);
    return ok;
}

static bool translate_single_req(const char *text, const char *tl,
                                 char *out_res, size_t out_cap,
                                 char *out_src, size_t src_cap) {
    pthread_once(&g_curl_once, init_curl_once);
    CURL *curl = curl_easy_init();
    if (!curl) return false;

    char *enc = curl_easy_escape(curl, text, 0);
    if (!enc) { curl_easy_cleanup(curl); return false; }

    char url[256];
    snprintf(url, sizeof(url),
             "https://clients5.google.com/translate_a/t?client=dict-chrome-ex&sl=auto&tl=%s", tl);

    size_t post_len = strlen(enc) + 8;
    char *post_body = malloc(post_len);
    if (!post_body) { curl_free(enc); curl_easy_cleanup(curl); return false; }
    snprintf(post_body, post_len, "q=%s", enc);
    curl_free(enc);

    mem_buf_t resp = {0};
    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_POST, 1L);
    curl_easy_setopt(curl, CURLOPT_POSTFIELDS, post_body);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "Mozilla/5.0 (X11; Linux x86_64) AuraDE/1.0");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, curl_write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &resp);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 12L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 6L);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);

    CURLcode res = curl_easy_perform(curl);
    long http_code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &http_code);
    free(post_body);
    curl_easy_cleanup(curl);

    bool ok = false;
    if (res == CURLE_OK && http_code == 200 && resp.data) {
        struct json_object *root = json_tokener_parse(resp.data);
        if (root && json_object_is_type(root, json_type_array) && json_object_array_length(root) > 0) {
            struct json_object *first = json_object_array_get_idx(root, 0);
            if (first && json_object_is_type(first, json_type_array) && json_object_array_length(first) > 0) {
                struct json_object *t0 = json_object_array_get_idx(first, 0);
                struct json_object *s0 = json_object_array_length(first) > 1 ? json_object_array_get_idx(first, 1) : NULL;
                const char *ts = t0 ? json_object_get_string(t0) : NULL;
                const char *ss = s0 ? json_object_get_string(s0) : NULL;
                if (ts && *ts) {
                    snprintf(out_res, out_cap, "%s", ts);
                    if (ss && out_src && src_cap > 0) snprintf(out_src, src_cap, "%s", ss);
                    ok = true;
                }
            } else if (first && json_object_is_type(first, json_type_string)) {
                const char *ts = json_object_get_string(first);
                if (ts && *ts) {
                    snprintf(out_res, out_cap, "%s", ts);
                    ok = true;
                }
            }
        }
        if (root) json_object_put(root);
    }
    free(resp.data);

    if (!ok) {
        CURL *c2 = curl_easy_init();
        if (c2) {
            char *enc2 = curl_easy_escape(c2, text, (int)(strlen(text) > 480 ? 480 : strlen(text)));
            if (enc2) {
                const char *fb_src = (strcmp(tl, "en") == 0) ? "uk" : "en";
                size_t ulen = strlen(enc2) + 128;
                char *u2 = malloc(ulen);
                if (u2) {
                    snprintf(u2, ulen, "https://api.mymemory.translated.net/get?q=%s&langpair=%s|%s",
                             enc2, fb_src, tl);
                    mem_buf_t r2 = {0};
                    curl_easy_setopt(c2, CURLOPT_URL, u2);
                    curl_easy_setopt(c2, CURLOPT_WRITEFUNCTION, curl_write_cb);
                    curl_easy_setopt(c2, CURLOPT_WRITEDATA, &r2);
                    curl_easy_setopt(c2, CURLOPT_TIMEOUT, 10L);
                    if (curl_easy_perform(c2) == CURLE_OK && r2.data) {
                        struct json_object *jr = json_tokener_parse(r2.data);
                        struct json_object *rd = NULL, *tt = NULL;
                        if (jr && json_object_object_get_ex(jr, "responseData", &rd) &&
                            rd && json_object_object_get_ex(rd, "translatedText", &tt)) {
                            const char *ts = json_object_get_string(tt);
                            if (ts && *ts) {
                                snprintf(out_res, out_cap, "%s", ts);
                                if (out_src && src_cap > 0) snprintf(out_src, src_cap, "%s", fb_src);
                                ok = true;
                            }
                        }
                        if (jr) json_object_put(jr);
                    }
                    free(r2.data);
                    free(u2);
                }
                curl_free(enc2);
            }
            curl_easy_cleanup(c2);
        }
    }
    return ok;
}

typedef struct {
    shot_app_t *st;
    uint64_t seq;
    cairo_surface_t *crop_surf;
    int pw, ph;
    double rx, ry, rw, rh;
    bool auto_translate;
    char target_lang[8];
} ocr_job_t;

typedef struct {
    shot_app_t *st;
    uint64_t seq;
    char text[SHOT_MAX_TEXT_BYTES];
    char target_lang[8];
    bool allow_auto_flip;
} tr_job_t;

static void *ocr_worker_fn(void *arg) {
    ocr_job_t *job = arg;
    pthread_once(&g_curl_once, init_curl_once);

    int ow = job->pw;
    int oh = job->ph;
    if (ow < 220 || oh < 64) {
        ow = job->pw * 2;
        oh = job->ph * 2;
    } else if (ow > 1400 || oh > 1400) {
        double sc = 1400.0 / (double)(ow > oh ? ow : oh);
        ow = (int)lround(ow * sc);
        oh = (int)lround(oh * sc);
        if (ow < 1) ow = 1;
        if (oh < 1) oh = 1;
    }

    mem_buf_t png_mem = {0};
    for (int attempt = 0; attempt < 4 && job->crop_surf; attempt++) {
        free(png_mem.data);
        png_mem.data = NULL;
        png_mem.len = 0;

        cairo_surface_t *send_surf = job->crop_surf;
        if (ow != job->pw || oh != job->ph) {
            send_surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, ow, oh);
            if (send_surf && cairo_surface_status(send_surf) == CAIRO_STATUS_SUCCESS) {
                cairo_t *scr = cairo_create(send_surf);
                cairo_scale(scr, (double)ow / (double)job->pw, (double)oh / (double)job->ph);
                cairo_set_source_surface(scr, job->crop_surf, 0, 0);
                cairo_pattern_set_filter(cairo_get_source(scr), CAIRO_FILTER_BILINEAR);
                cairo_paint(scr);
                cairo_destroy(scr);
            }
        }
        cairo_status_t cst = cairo_surface_write_to_png_stream(send_surf, png_write_cb, &png_mem);
        if (send_surf && send_surf != job->crop_surf) cairo_surface_destroy(send_surf);
        if (cst != CAIRO_STATUS_SUCCESS) {
            free(png_mem.data);
            png_mem.data = NULL;
            png_mem.len = 0;
            break;
        }
        if (png_mem.len <= 950 * 1024) break;
        ow = (int)lround(ow * 0.72);
        oh = (int)lround(oh * 0.72);
        if (ow < 32 || oh < 32) break;
    }
    if (job->crop_surf) cairo_surface_destroy(job->crop_surf);

    shot_ocr_word_t *tmp_words = calloc(SHOT_MAX_OCR_WORDS, sizeof(*tmp_words));
    char *full_text = calloc(1, SHOT_MAX_TEXT_BYTES);
    int wcnt = 0;
    bool ok = false;
    char err_msg[200] = "";

    if (png_mem.data && png_mem.len > 0 && tmp_words && full_text) {
        // 1. Offline Tesseract OCR if installed
        ok = run_offline_tesseract(png_mem.data, png_mem.len, ow, oh,
                                   job->rx, job->ry, job->rw, job->rh,
                                   tmp_words, &wcnt, full_text, SHOT_MAX_TEXT_BYTES);
        // 2. Online OCR fallback
        if (!ok || (wcnt == 0 && !full_text[0])) {
            ok = run_online_ocr_engine(png_mem.data, png_mem.len, "2", ow, oh,
                                       job->rx, job->ry, job->rw, job->rh,
                                       tmp_words, &wcnt, full_text, SHOT_MAX_TEXT_BYTES,
                                       err_msg, sizeof(err_msg));
            if (!ok || (wcnt == 0 && !full_text[0])) {
                ok = run_online_ocr_engine(png_mem.data, png_mem.len, "1", ow, oh,
                                           job->rx, job->ry, job->rw, job->rh,
                                           tmp_words, &wcnt, full_text, SHOT_MAX_TEXT_BYTES,
                                           err_msg, sizeof(err_msg));
            }
        }
    }
    free(png_mem.data);

    shot_app_t *st = job->st;
    bool do_tr = false;
    char tl[8] = "uk";

    pthread_mutex_lock(&st->ocr_lock);
    if (job->seq == st->job_seq) {
        st->ocr_busy = false;
        st->ocr_done = true;
        if (!ok) {
            snprintf(st->ocr_error, sizeof(st->ocr_error), "%s",
                     err_msg[0] ? err_msg : "OCR failed (install tesseract or check internet)");
            st->ocr_word_count = 0;
            st->ocr_fallback_text[0] = '\0';
            if (job->auto_translate) {
                st->tr_busy = false;
                snprintf(st->tr_error, sizeof(st->tr_error), "%s", st->ocr_error);
            }
        } else if (wcnt == 0 && (!full_text || !full_text[0])) {
            snprintf(st->ocr_error, sizeof(st->ocr_error), "No text detected in area");
            st->ocr_word_count = 0;
            st->ocr_fallback_text[0] = '\0';
            if (job->auto_translate) {
                st->tr_busy = false;
                snprintf(st->tr_error, sizeof(st->tr_error), "No text detected in selected area");
            }
        } else {
            st->ocr_error[0] = '\0';
            st->ocr_word_count = wcnt;
            if (wcnt > 0) memcpy(st->ocr_words, tmp_words, (size_t)wcnt * sizeof(*tmp_words));
            snprintf(st->ocr_fallback_text, sizeof(st->ocr_fallback_text), "%s", full_text ? full_text : "");
            if (job->auto_translate && full_text && full_text[0]) {
                do_tr = true;
                snprintf(tl, sizeof(tl), "%s", job->target_lang);
                snprintf(st->tr_source_text, sizeof(st->tr_source_text), "%s", full_text);
            }
        }
    }
    pthread_mutex_unlock(&st->ocr_lock);
    schedule_redraw_from_worker(st);

    if (do_tr && full_text && full_text[0]) {
        char *tr_out = calloc(1, SHOT_MAX_TEXT_BYTES);
        char det_src[16] = "auto";
        bool tr_ok = false;
        if (tr_out) {
            tr_ok = translate_single_req(full_text, tl, tr_out, SHOT_MAX_TEXT_BYTES, det_src, sizeof(det_src));
            if (tr_ok && strcmp(det_src, "uk") == 0 && strcmp(tl, "uk") == 0) {
                snprintf(tl, sizeof(tl), "en");
                tr_ok = translate_single_req(full_text, tl, tr_out, SHOT_MAX_TEXT_BYTES, det_src, sizeof(det_src));
            }
        }
        pthread_mutex_lock(&st->ocr_lock);
        if (job->seq == st->job_seq) {
            st->tr_busy = false;
            snprintf(st->tr_target_lang, sizeof(st->tr_target_lang), "%s", tl);
            if (tr_ok && tr_out && tr_out[0]) {
                st->tr_error[0] = '\0';
                snprintf(st->tr_detected_src, sizeof(st->tr_detected_src), "%s", det_src);
                snprintf(st->tr_result_text, sizeof(st->tr_result_text), "%s", tr_out);
            } else {
                snprintf(st->tr_error, sizeof(st->tr_error), "Translation failed (check internet)");
            }
        }
        pthread_mutex_unlock(&st->ocr_lock);
        free(tr_out);
        schedule_redraw_from_worker(st);
    }

    free(tmp_words);
    free(full_text);
    free(job);
    return NULL;
}

static void *tr_worker_fn(void *arg) {
    tr_job_t *job = arg;
    char *tr_out = calloc(1, SHOT_MAX_TEXT_BYTES);
    char det_src[16] = "auto";
    char tl[8];
    snprintf(tl, sizeof(tl), "%s", job->target_lang);

    bool tr_ok = false;
    if (tr_out) {
        tr_ok = translate_single_req(job->text, tl, tr_out, SHOT_MAX_TEXT_BYTES, det_src, sizeof(det_src));
        if (tr_ok && job->allow_auto_flip && strcmp(det_src, "uk") == 0 && strcmp(tl, "uk") == 0) {
            snprintf(tl, sizeof(tl), "en");
            tr_ok = translate_single_req(job->text, tl, tr_out, SHOT_MAX_TEXT_BYTES, det_src, sizeof(det_src));
        }
    }

    shot_app_t *st = job->st;
    pthread_mutex_lock(&st->ocr_lock);
    if (job->seq == st->job_seq) {
        st->tr_busy = false;
        snprintf(st->tr_target_lang, sizeof(st->tr_target_lang), "%s", tl);
        if (tr_ok && tr_out && tr_out[0]) {
            st->tr_error[0] = '\0';
            snprintf(st->tr_detected_src, sizeof(st->tr_detected_src), "%s", det_src);
            snprintf(st->tr_result_text, sizeof(st->tr_result_text), "%s", tr_out);
        } else {
            snprintf(st->tr_error, sizeof(st->tr_error), "Translation failed (check internet)");
        }
    }
    pthread_mutex_unlock(&st->ocr_lock);

    free(tr_out);
    free(job);
    schedule_redraw_from_worker(st);
    return NULL;
}

static void reset_ocr_state(shot_app_t *st) {
    if (!st) return;
    pthread_mutex_lock(&st->ocr_lock);
    st->job_seq++;
    st->ocr_busy = false;
    st->ocr_done = false;
    st->ocr_error[0] = '\0';
    st->ocr_word_count = 0;
    st->ocr_fallback_text[0] = '\0';
    st->selecting_text = false;
    st->sel_word_anchor = -1;
    st->sel_word_end = -1;
    st->hover_word_idx = -1;
    st->tr_visible = false;
    st->tr_busy = false;
    st->tr_error[0] = '\0';
    st->tr_source_text[0] = '\0';
    st->tr_result_text[0] = '\0';
    st->tr_scroll_y = 0.0;
    st->tr_max_scroll = 0.0;
    st->ctx_w = 0.0;
    st->ctx_h = 0.0;
    st->tr_w = 0.0;
    st->tr_h = 0.0;
    pthread_mutex_unlock(&st->ocr_lock);
}

static size_t collect_text(shot_app_t *st, char *out, size_t cap, bool only_selected) {
    if (!out || cap == 0) return 0;
    out[0] = '\0';
    if (!st) return 0;

    size_t off = 0;
    pthread_mutex_lock(&st->ocr_lock);
    bool has_sub = (st->sel_word_anchor >= 0 && st->sel_word_end >= 0 && st->ocr_word_count > 0);
    if (only_selected && !has_sub) {
        pthread_mutex_unlock(&st->ocr_lock);
        return 0;
    }

    if (st->ocr_word_count > 0) {
        int lo = 0, hi = st->ocr_word_count - 1;
        if (has_sub) {
            lo = st->sel_word_anchor < st->sel_word_end ? st->sel_word_anchor : st->sel_word_end;
            hi = st->sel_word_anchor > st->sel_word_end ? st->sel_word_anchor : st->sel_word_end;
            lo = clamp_int(lo, 0, st->ocr_word_count - 1);
            hi = clamp_int(hi, 0, st->ocr_word_count - 1);
        }
        int prev_line = -1;
        for (int i = lo; i <= hi; i++) {
            const char *w = st->ocr_words[i].text;
            size_t wl = strlen(w);
            if (off + wl + 3 >= cap) break;
            if (off > 0) {
                out[off++] = (st->ocr_words[i].line_idx != prev_line) ? '\n' : ' ';
            }
            memcpy(out + off, w, wl);
            off += wl;
            out[off] = '\0';
            prev_line = st->ocr_words[i].line_idx;
        }
    } else if (st->ocr_fallback_text[0]) {
        snprintf(out, cap, "%s", st->ocr_fallback_text);
        off = strlen(out);
    }
    pthread_mutex_unlock(&st->ocr_lock);
    return off;
}

static void start_ocr(shot_app_t *st, bool auto_translate) {
    if (!st || !st->freeze_surf || st->width <= 0 || st->height <= 0) return;

    double rx = 0.0, ry = 0.0, rw = st->width, rh = st->height;
    if (st->target == SHOT_TARGET_SELECTION && st->has_selection &&
        st->sel_w >= 10.0 && st->sel_h >= 10.0) {
        rx = st->sel_x; ry = st->sel_y; rw = st->sel_w; rh = st->sel_h;
    }

    double sx = (double)st->freeze_w / (double)st->width;
    double sy = (double)st->freeze_h / (double)st->height;
    int px = clamp_int((int)floor(rx * sx), 0, st->freeze_w - 1);
    int py = clamp_int((int)floor(ry * sy), 0, st->freeze_h - 1);
    int pw = (int)ceil(rw * sx);
    int ph = (int)ceil(rh * sy);
    if (px + pw > st->freeze_w) pw = st->freeze_w - px;
    if (py + ph > st->freeze_h) ph = st->freeze_h - py;
    if (pw < 4 || ph < 4) return;

    cairo_surface_t *crop = cairo_image_surface_create(CAIRO_FORMAT_RGB24, pw, ph);
    if (!crop || cairo_surface_status(crop) != CAIRO_STATUS_SUCCESS) {
        if (crop) cairo_surface_destroy(crop);
        return;
    }
    cairo_t *cr = cairo_create(crop);
    cairo_set_source_surface(cr, st->freeze_surf, -px, -py);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_paint(cr);
    cairo_destroy(cr);

    ocr_job_t *job = calloc(1, sizeof(*job));
    if (!job) { cairo_surface_destroy(crop); return; }

    pthread_mutex_lock(&st->ocr_lock);
    st->job_seq++;
    job->st = st;
    job->seq = st->job_seq;
    job->crop_surf = crop;
    job->pw = pw; job->ph = ph;
    job->rx = rx; job->ry = ry; job->rw = rw; job->rh = rh;
    job->auto_translate = auto_translate;
    if (!st->tr_target_lang[0]) snprintf(st->tr_target_lang, sizeof(st->tr_target_lang), "uk");
    snprintf(job->target_lang, sizeof(job->target_lang), "%s", st->tr_target_lang);

    st->ocr_busy = true;
    st->ocr_done = false;
    st->ocr_error[0] = '\0';
    st->ocr_word_count = 0;
    st->ocr_fallback_text[0] = '\0';
    st->sel_word_anchor = -1;
    st->sel_word_end = -1;
    if (auto_translate) {
        st->tr_visible = true;
        st->tr_busy = true;
        st->tr_error[0] = '\0';
        st->tr_result_text[0] = '\0';
        st->tr_scroll_y = 0.0;
    }
    pthread_mutex_unlock(&st->ocr_lock);

    pthread_t th;
    if (pthread_create(&th, NULL, ocr_worker_fn, job) == 0) {
        pthread_detach(th);
    } else {
        cairo_surface_destroy(crop);
        free(job);
        st->ocr_busy = false;
        st->tr_busy = false;
    }
}

static void start_translate(shot_app_t *st, bool allow_auto_flip) {
    if (!st) return;
    char *buf = calloc(1, SHOT_MAX_TEXT_BYTES);
    if (!buf) return;
    size_t len = collect_text(st, buf, SHOT_MAX_TEXT_BYTES, false);
    if (len == 0) {
        free(buf);
        start_ocr(st, true);
        return;
    }

    tr_job_t *job = calloc(1, sizeof(*job));
    if (!job) { free(buf); return; }

    pthread_mutex_lock(&st->ocr_lock);
    st->job_seq++;
    job->st = st;
    job->seq = st->job_seq;
    snprintf(job->text, sizeof(job->text), "%s", buf);
    if (!st->tr_target_lang[0]) snprintf(st->tr_target_lang, sizeof(st->tr_target_lang), "uk");
    snprintf(job->target_lang, sizeof(job->target_lang), "%s", st->tr_target_lang);
    job->allow_auto_flip = allow_auto_flip;

    st->tr_visible = true;
    st->tr_busy = true;
    st->tr_error[0] = '\0';
    st->tr_scroll_y = 0.0;
    snprintf(st->tr_source_text, sizeof(st->tr_source_text), "%s", buf);
    pthread_mutex_unlock(&st->ocr_lock);
    free(buf);

    pthread_t th;
    if (pthread_create(&th, NULL, tr_worker_fn, job) == 0) {
        pthread_detach(th);
    } else {
        free(job);
        st->tr_busy = false;
    }
}

// ---------------------------------------------------------------------------
// SAVE SCREENSHOT & START VIDEO RECORDING
// ---------------------------------------------------------------------------

static void save_screenshot_and_quit(shot_app_t *st, int rx, int ry, int rw, int rh) {
    cairo_surface_t *src_surf = active_freeze_surf(st);
    if (!st || !src_surf || rw <= 0 || rh <= 0) return;

    double sx = (double)st->freeze_w / (double)st->width;
    double sy = (double)st->freeze_h / (double)st->height;
    int px = clamp_int((int)floor(rx * sx), 0, st->freeze_w - 1);
    int py = clamp_int((int)floor(ry * sy), 0, st->freeze_h - 1);
    int pw = (int)ceil(rw * sx);
    int ph = (int)ceil(rh * sy);
    if (px + pw > st->freeze_w) pw = st->freeze_w - px;
    if (py + ph > st->freeze_h) ph = st->freeze_h - py;
    if (pw <= 0 || ph <= 0) return;

    const char *home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pwu = getpwuid(getuid());
        home = pwu ? pwu->pw_dir : "/tmp";
    }
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/Pictures/Screenshots", home);
    mkdir(dir, 0755);

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char path[640];
    snprintf(path, sizeof(path), "%s/Screenshot_%04d-%02d-%02d_%02d-%02d-%02d-%d.png",
             dir, tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec, (int)getpid());

    cairo_surface_t *out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
    if (cairo_surface_status(out) == CAIRO_STATUS_SUCCESS) {
        cairo_t *cr = cairo_create(out);
        cairo_set_source_surface(cr, src_surf, -px, -py);
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_paint(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
        draw_all_strokes(cr, st, (double)px, (double)py, sx, sy);
        cairo_destroy(cr);
        if (cairo_surface_write_to_png(out, path) == CAIRO_STATUS_SUCCESS) {
            char cmd[2048];
            snprintf(cmd, sizeof(cmd),
                     "wl-copy --type image/png < '%s' 2>/dev/null || true; "
                     "notify-send -a 'Screenshot' -i '%s' 'Screenshot Saved' '%s' 2>/dev/null || true",
                     path, path, path);
            if (fork() == 0) {
                setsid();
                execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
                _exit(127);
            }
        }
    }
    if (out) cairo_surface_destroy(out);
    if (st->window) gtk_window_close(GTK_WINDOW(st->window));
}

static void start_video_and_quit(shot_app_t *st, int rx, int ry, int rw, int rh) {
    const char *home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pwu = getpwuid(getuid());
        home = pwu ? pwu->pw_dir : "/tmp";
    }
    char dir[512];
    snprintf(dir, sizeof(dir), "%s/Videos/Recordings", home);
    mkdir(dir, 0755);

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char filename[1024];
    snprintf(filename, sizeof(filename), "%s/Recording_%04d-%02d-%02d_%02d-%02d-%02d.mp4",
             dir, tm_now.tm_year + 1900, tm_now.tm_mon + 1, tm_now.tm_mday,
             tm_now.tm_hour, tm_now.tm_min, tm_now.tm_sec);

    char geom_str[64] = {0};
    if (rw > 0 && rh > 0 && (rw < st->width || rh < st->height || rx > 0 || ry > 0)) {
        int ew = (rw / 2) * 2;
        int eh = (rh / 2) * 2;
        if (ew < 2) ew = 2;
        if (eh < 2) eh = 2;
        snprintf(geom_str, sizeof(geom_str), "%d,%d %dx%d", rx, ry, ew, eh);
    }

    char audio_arg[300] = {0};
    if (st->record_mic && !st->record_sys_audio) {
        snprintf(audio_arg, sizeof(audio_arg), "-a");
    } else if (st->record_sys_audio) {
        char def_sink[192] = {0};
        FILE *fp = popen("pactl get-default-sink 2>/dev/null", "r");
        if (fp) {
            if (fgets(def_sink, sizeof(def_sink), fp)) def_sink[strcspn(def_sink, "\r\n")] = '\0';
            pclose(fp);
        }
        if (def_sink[0]) snprintf(audio_arg, sizeof(audio_arg), "--audio=%s.monitor", def_sink);
        else if (st->record_mic) snprintf(audio_arg, sizeof(audio_arg), "-a");
    }

    if (st->window) gtk_widget_set_visible(st->window, FALSE);

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        signal(SIGPIPE, SIG_IGN);
        int devnull = open("/dev/null", O_RDONLY);
        if (devnull >= 0) { dup2(devnull, STDIN_FILENO); if (devnull > 2) close(devnull); }
        int logfd = open("/tmp/aurade-rec.log", O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (logfd >= 0) {
            dup2(logfd, STDOUT_FILENO);
            dup2(logfd, STDERR_FILENO);
            if (logfd > 2) close(logfd);
        }

        long ncpus = sysconf(_SC_NPROCESSORS_ONLN);
        int enc_threads = (int)(ncpus > 0 ? ncpus / 2 : 2);
        if (enc_threads < 2) enc_threads = 2;
        if (enc_threads > 4) enc_threads = 4;
        char threads_param[32];
        snprintf(threads_param, sizeof(threads_param), "threads=%d", enc_threads);

        const char *argv[40];
        int argc = 0;
        argv[argc++] = "wf-recorder";
        argv[argc++] = "--no-dmabuf";
        if (geom_str[0]) { argv[argc++] = "-g"; argv[argc++] = geom_str; }
        if (audio_arg[0]) {
            if (strcmp(audio_arg, "-a") == 0) {
                argv[argc++] = "--audio-backend=pipewire";
            }
            argv[argc++] = audio_arg;
        }
        argv[argc++] = "-x"; argv[argc++] = "yuv420p";
        argv[argc++] = "-F"; argv[argc++] = "scale=in_range=full:out_color_matrix=bt709:out_range=tv,format=yuv420p";
        argv[argc++] = "-c"; argv[argc++] = "libx264";
        argv[argc++] = "-p"; argv[argc++] = "preset=ultrafast";
        argv[argc++] = "-p"; argv[argc++] = "tune=zerolatency";
        argv[argc++] = "-p"; argv[argc++] = "crf=22";
        argv[argc++] = "-p"; argv[argc++] = threads_param;
        argv[argc++] = "-p"; argv[argc++] = "color_range=tv";
        argv[argc++] = "-p"; argv[argc++] = "colorspace=bt709";
        argv[argc++] = "-p"; argv[argc++] = "color_primaries=bt709";
        argv[argc++] = "-p"; argv[argc++] = "color_trc=bt709";
        argv[argc++] = "-f"; argv[argc++] = filename;
        argv[argc] = NULL;
        execvp("wf-recorder", (char *const *)argv);
        _exit(127);
    } else if (pid > 0) {
        FILE *sf = fopen(SHOT_REC_STATE_PATH, "w");
        if (sf) {
            fprintf(sf, "%d\n%llu\n%s\n", (int)pid, (unsigned long long)get_time_ms(), filename);
            fclose(sf);
        }
    }
    if (st->window) gtk_window_close(GTK_WINDOW(st->window));
}

static void perform_action(shot_app_t *st) {
    int rx = 0, ry = 0, rw = st->width, rh = st->height;
    if (st->target == SHOT_TARGET_SELECTION) {
        if (!st->has_selection || st->sel_w < 10.0 || st->sel_h < 10.0) return;
        rx = (int)floor(st->sel_x);
        ry = (int)floor(st->sel_y);
        rw = (int)ceil(st->sel_w);
        rh = (int)ceil(st->sel_h);
    }
    rx = clamp_int(rx, 0, st->width - 1);
    ry = clamp_int(ry, 0, st->height - 1);
    if (rx + rw > st->width) rw = st->width - rx;
    if (ry + rh > st->height) rh = st->height - ry;

    if (st->mode == SHOT_MODE_VIDEO) {
        start_video_and_quit(st, rx, ry, rw, rh);
    } else {
        save_screenshot_and_quit(st, rx, ry, rw, rh);
    }
}

// ---------------------------------------------------------------------------
// HIT TESTING & RENDERING
// ---------------------------------------------------------------------------

static drag_handle_t get_handle_at(shot_app_t *st, double x, double y) {
    if (!st->has_selection || st->target != SHOT_TARGET_SELECTION ||
        st->sel_w < 10.0 || st->sel_h < 10.0) return HANDLE_NONE;
    double sx = st->sel_x, sy = st->sel_y, sw = st->sel_w, sh = st->sel_h, rad = 12.0;
    if (hypot(x - sx, y - sy) <= rad) return HANDLE_NW;
    if (hypot(x - (sx + sw), y - sy) <= rad) return HANDLE_NE;
    if (hypot(x - sx, y - (sy + sh)) <= rad) return HANDLE_SW;
    if (hypot(x - (sx + sw), y - (sy + sh)) <= rad) return HANDLE_SE;
    if (fabs(y - sy) <= 8.0 && x >= sx + rad && x <= sx + sw - rad) return HANDLE_N;
    if (fabs(y - (sy + sh)) <= 8.0 && x >= sx + rad && x <= sx + sw - rad) return HANDLE_S;
    if (fabs(x - sx) <= 8.0 && y >= sy + rad && y <= sy + sh - rad) return HANDLE_W;
    if (fabs(x - (sx + sw)) <= 8.0 && y >= sy + rad && y <= sy + sh - rad) return HANDLE_E;
    if (x >= sx && x <= sx + sw && y >= sy && y <= sy + sh) return HANDLE_MOVE;
    return HANDLE_NONE;
}

static void normalize_selection(shot_app_t *st) {
    if (st->sel_w < 0.0) { st->sel_x += st->sel_w; st->sel_w = fabs(st->sel_w); }
    if (st->sel_h < 0.0) { st->sel_y += st->sel_h; st->sel_h = fabs(st->sel_h); }
    st->sel_x = clamp_double(st->sel_x, 0.0, st->width);
    st->sel_y = clamp_double(st->sel_y, 0.0, st->height);
    if (st->sel_x + st->sel_w > st->width) st->sel_w = st->width - st->sel_x;
    if (st->sel_y + st->sel_h > st->height) st->sel_h = st->height - st->sel_y;
}

static int toolbar_button_at(shot_app_t *st, double x, double y) {
    if (st->bar_w <= 0.0 || x < st->bar_x || x > st->bar_x + st->bar_w ||
        y < st->bar_y || y > st->bar_y + st->bar_h) return 0;
    double cur_x = st->bar_x + 8.0;
    if (x >= cur_x && x <= cur_x + 42.0) return 1;
    if (x >= cur_x + 42.0 && x <= cur_x + 84.0) return 2;
    cur_x += 84.0 + 21.0;
    if (x >= cur_x && x <= cur_x + 34.0) return 3;
    if (x >= cur_x + 38.0 && x <= cur_x + 72.0) return 4;
    cur_x += 72.0 + 21.0;
    if (x >= cur_x && x <= cur_x + 34.0) return 5;
    cur_x += 34.0 + 4.0;
    if (x >= cur_x && x <= cur_x + 34.0) return 8;
    if (st->mode == SHOT_MODE_STILL) {
        cur_x += 34.0 + 4.0;
        if (x >= cur_x && x <= cur_x + 34.0) return 9;
        cur_x += 34.0 + 4.0;
        if (x >= cur_x && x <= cur_x + 34.0) return 10;
    }
    cur_x += 34.0 + 21.0;
    if (x >= cur_x && x <= cur_x + 102.0) return 6;
    cur_x += 102.0 + 8.0;
    if (x >= cur_x && x <= cur_x + 32.0) return 7;
    return 0;
}

static int drawbar_button_at(shot_app_t *st, double x, double y) {
    if (!st->draw_mode || st->mode != SHOT_MODE_STILL || st->dbar_w <= 0.0) return 0;
    if (x < st->dbar_x || x > st->dbar_x + st->dbar_w ||
        y < st->dbar_y || y > st->dbar_y + st->dbar_h) return 0;
    double cx = st->dbar_x + 8.0;
    if (x >= cx && x <= cx + 28.0) return 20;
    cx += 32.0;
    if (x >= cx && x <= cx + 28.0) return 21;
    cx += 28.0 + 17.0;
    for (int i = 0; i < SHOT_BRUSH_COLOR_COUNT; i++) {
        if (x >= cx && x <= cx + 24.0) return i + 1;
        cx += 28.0;
    }
    cx += 13.0;
    if (x >= cx && x <= cx + 28.0) return 10;
    cx += 28.0 + 40.0;
    if (x >= cx && x <= cx + 28.0) return 11;
    cx += 28.0 + 17.0;
    if (x >= cx && x <= st->dbar_x + st->dbar_w - 8.0) return 12;
    return -1;
}

static int ctx_button_at(shot_app_t *st, double x, double y) {
    if (st->ctx_w <= 0.0 || x < st->ctx_x || x > st->ctx_x + st->ctx_w ||
        y < st->ctx_y || y > st->ctx_y + st->ctx_h) return 0;
    pthread_mutex_lock(&st->ocr_lock);
    bool has_ocr = (st->ocr_done && (st->ocr_word_count > 0 || st->ocr_fallback_text[0]));
    pthread_mutex_unlock(&st->ocr_lock);
    double bx = st->ctx_x + 6.0;
    if (!has_ocr) {
        if (x >= bx && x <= bx + 98.0) return 1;
        bx += 102.0;
        if (x >= bx && x <= bx + 98.0) return 3;
        bx += 102.0;
        if (x >= bx && x <= bx + 64.0) return 4;
    } else {
        if (x >= bx && x <= bx + 82.0) return 1;
        bx += 86.0;
        if (x >= bx && x <= bx + 78.0) return 2;
        bx += 82.0;
        if (x >= bx && x <= bx + 98.0) return 3;
        bx += 102.0;
        if (x >= bx && x <= bx + 62.0) return 4;
    }
    return 0;
}

static const char *lang_badge_for_code(const char *code) {
    if (!code || !*code) return "?";
    for (int i = 0; i < SHOT_LANG_COUNT; i++) {
        if (strcmp(SHOT_LANGS[i].code, code) == 0) return SHOT_LANGS[i].badge;
    }
    return code;
}

static bool lang_is_pinned(const shot_app_t *st, const char *code) {
    if (!st || !code) return false;
    for (int i = 0; i < st->pinned_count; i++) {
        if (strcmp(st->pinned_langs[i], code) == 0) return true;
    }
    return false;
}

static void langs_prefs_path(char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || !*home) home = "/tmp";
    snprintf(out, cap, "%s/.config/aurade/screenshot_langs.json", home);
}

static void langs_save_prefs(const shot_app_t *st) {
    if (!st) return;
    const char *home = getenv("HOME");
    if (home && *home) {
        char dir[512];
        snprintf(dir, sizeof(dir), "%s/.config/aurade", home);
        g_mkdir_with_parents(dir, 0755);
    }
    char path[512];
    langs_prefs_path(path, sizeof(path));
    struct json_object *root = json_object_new_object();
    struct json_object *arr = json_object_new_array();
    for (int i = 0; i < st->pinned_count; i++) {
        json_object_array_add(arr, json_object_new_string(st->pinned_langs[i]));
    }
    json_object_object_add(root, "pinned", arr);
    json_object_object_add(root, "target", json_object_new_string(st->tr_target_lang));
    json_object_to_file_ext(path, root, JSON_C_TO_STRING_PRETTY);
    json_object_put(root);
}

static void langs_load_prefs(shot_app_t *st) {
    const char *defaults[SHOT_MAX_PINNED] = { "uk", "en", "pl", "de" };
    st->pinned_count = SHOT_MAX_PINNED;
    for (int i = 0; i < SHOT_MAX_PINNED; i++) {
        snprintf(st->pinned_langs[i], sizeof(st->pinned_langs[i]), "%s", defaults[i]);
    }
    snprintf(st->tr_target_lang, sizeof(st->tr_target_lang), "uk");

    char path[512];
    langs_prefs_path(path, sizeof(path));
    struct json_object *root = json_object_from_file(path);
    if (!root) return;

    struct json_object *arr = NULL;
    if (json_object_object_get_ex(root, "pinned", &arr) &&
        json_object_is_type(arr, json_type_array)) {
        int n = (int)json_object_array_length(arr);
        if (n > 0) {
            st->pinned_count = 0;
            for (int i = 0; i < n && st->pinned_count < SHOT_MAX_PINNED; i++) {
                struct json_object *el = json_object_array_get_idx(arr, i);
                const char *s = el ? json_object_get_string(el) : NULL;
                if (s && *s && !lang_is_pinned(st, s)) {
                    snprintf(st->pinned_langs[st->pinned_count++],
                             sizeof(st->pinned_langs[0]), "%s", s);
                }
            }
        }
    }
    struct json_object *tgt = NULL;
    if (json_object_object_get_ex(root, "target", &tgt)) {
        const char *s = json_object_get_string(tgt);
        if (s && *s) snprintf(st->tr_target_lang, sizeof(st->tr_target_lang), "%s", s);
    }
    json_object_put(root);
}

static void lang_toggle_pin(shot_app_t *st, const char *code) {
    if (!st || !code || !*code) return;
    int found = -1;
    for (int i = 0; i < st->pinned_count; i++) {
        if (strcmp(st->pinned_langs[i], code) == 0) { found = i; break; }
    }
    if (found >= 0) {
        if (st->pinned_count <= 1) return; // keep at least 1 pinned quick button
        for (int i = found; i < st->pinned_count - 1; i++) {
            snprintf(st->pinned_langs[i], sizeof(st->pinned_langs[i]), "%s", st->pinned_langs[i + 1]);
        }
        st->pinned_count--;
    } else {
        if (st->pinned_count < SHOT_MAX_PINNED) {
            snprintf(st->pinned_langs[st->pinned_count++], sizeof(st->pinned_langs[0]), "%s", code);
        } else {
            // Replace the last pinned slot that isn't the currently active language
            int victim = SHOT_MAX_PINNED - 1;
            if (strcmp(st->pinned_langs[victim], st->tr_target_lang) == 0 && victim > 0) {
                victim--;
            }
            snprintf(st->pinned_langs[victim], sizeof(st->pinned_langs[victim]), "%s", code);
        }
    }
    langs_save_prefs(st);
}

static void draw_star_icon(cairo_t *cr, double cx, double cy, double r, bool filled, double alpha) {
    cairo_new_path(cr);
    for (int i = 0; i < 10; i++) {
        double ang = -M_PI / 2.0 + i * (M_PI / 5.0);
        double rad = (i % 2 == 0) ? r : (r * 0.44);
        double px = cx + cos(ang) * rad;
        double py = cy + sin(ang) * rad;
        if (i == 0) cairo_move_to(cr, px, py);
        else cairo_line_to(cr, px, py);
    }
    cairo_close_path(cr);
    if (filled) {
        cairo_set_source_rgba(cr, 0.98, 0.78, 0.25, alpha);
        cairo_fill(cr);
    } else {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, alpha);
        cairo_set_line_width(cr, 1.2);
        cairo_stroke(cr);
    }
}

static int tr_button_at(shot_app_t *st, double x, double y) {
    if (!st->tr_visible || st->tr_w <= 0.0 ||
        x < st->tr_x || x > st->tr_x + st->tr_w ||
        y < st->tr_y || y > st->tr_y + st->tr_h) return 0;
    if (y >= st->tr_y + 6.0 && y <= st->tr_y + 36.0) {
        double lx_start = st->tr_x + 68.0;
        for (int li = 0; li < st->pinned_count; li++) {
            double lx = lx_start + li * 38.0;
            if (x >= lx && x <= lx + 34.0) return li + 1;
        }
        double mb_x = lx_start + st->pinned_count * 38.0;
        double mb_w = lang_is_pinned(st, st->tr_target_lang) ? 30.0 : 48.0;
        if (x >= mb_x && x <= mb_x + mb_w) return 7;
        double cp_x = st->tr_x + st->tr_w - 104.0;
        if (x >= cp_x && x <= cp_x + 64.0) return 5;
        double cl_cx = st->tr_x + st->tr_w - 22.0;
        if (hypot(x - cl_cx, y - (st->tr_y + 21.0)) <= 13.0) return 6;
    }
    return -1;
}

static int lang_menu_hit_at(const shot_app_t *st, double x, double y, bool *out_pin) {
    if (out_pin) *out_pin = false;
    if (!st || !st->lang_menu_open || st->lang_menu_w <= 0.0) return -1;
    if (x < st->lang_menu_x || x > st->lang_menu_x + st->lang_menu_w ||
        y < st->lang_menu_y || y > st->lang_menu_y + st->lang_menu_h) {
        return -1;
    }
    double rel_y = (y - (st->lang_menu_y + 8.0)) + st->lang_menu_scroll_y;
    if (rel_y < 0.0) return -1;
    int idx = (int)(rel_y / 30.0);
    if (idx < 0 || idx >= SHOT_LANG_COUNT) return -1;
    if (out_pin && x >= st->lang_menu_x + st->lang_menu_w - 36.0) {
        *out_pin = true;
    }
    return idx;
}

static int ocr_word_at(shot_app_t *st, double x, double y, bool nearest_fallback) {
    int found = -1;
    double best_d2 = 1e18;
    pthread_mutex_lock(&st->ocr_lock);
    if (st->ocr_done && st->ocr_word_count > 0) {
        for (int i = 0; i < st->ocr_word_count; i++) {
            const shot_ocr_word_t *w = &st->ocr_words[i];
            if (x >= w->x - 4.0 && x <= w->x + w->w + 4.0 &&
                y >= w->y - 4.0 && y <= w->y + w->h + 4.0) {
                found = i;
                break;
            }
            if (nearest_fallback) {
                double cx = clamp_double(x, w->x, w->x + w->w);
                double cy = clamp_double(y, w->y, w->y + w->h);
                double dx = x - cx, dy = (y - cy) * 2.5;
                double d2 = dx * dx + dy * dy;
                if (d2 < best_d2) { best_d2 = d2; found = i; }
            }
        }
    }
    pthread_mutex_unlock(&st->ocr_lock);
    return found;
}

static void on_draw(GtkDrawingArea *area, cairo_t *cr, int width, int height, gpointer data) {
    (void)area;
    shot_app_t *st = data;
    st->width = width;
    st->height = height;

    // 0. Frozen desktop background (with or without cursor) + live annotation strokes
    cairo_surface_t *bg_surf = active_freeze_surf(st);
    if (bg_surf && st->freeze_w > 0 && st->freeze_h > 0) {
        cairo_save(cr);
        cairo_scale(cr, (double)width / (double)st->freeze_w, (double)height / (double)st->freeze_h);
        cairo_set_source_surface(cr, bg_surf, 0, 0);
        cairo_paint(cr);
        cairo_restore(cr);
    }
    draw_all_strokes(cr, st, 0.0, 0.0, 1.0, 1.0);

    // 1. Dark overlay mask with cutout
    if (st->target == SHOT_TARGET_SELECTION && st->has_selection &&
        st->sel_w >= 2.0 && st->sel_h >= 2.0) {
        cairo_save(cr);
        cairo_rectangle(cr, 0, 0, width, height);
        cairo_rectangle(cr, st->sel_x + st->sel_w, st->sel_y, -st->sel_w, st->sel_h);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.42);
        cairo_fill(cr);
        cairo_restore(cr);

        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.50);
        cairo_set_line_width(cr, 2.5);
        cairo_rectangle(cr, st->sel_x, st->sel_y, st->sel_w, st->sel_h);
        cairo_stroke(cr);

        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.96);
        cairo_set_line_width(cr, 1.5);
        cairo_rectangle(cr, st->sel_x, st->sel_y, st->sel_w, st->sel_h);
        cairo_stroke(cr);

        double h_sz = 8.0, half_h = 4.0;
        double corners[4][2] = {
            { st->sel_x, st->sel_y },
            { st->sel_x + st->sel_w, st->sel_y },
            { st->sel_x, st->sel_y + st->sel_h },
            { st->sel_x + st->sel_w, st->sel_y + st->sel_h },
        };
        for (int i = 0; i < 4; i++) {
            draw_rounded_rect(cr, corners[i][0] - half_h, corners[i][1] - half_h, h_sz, h_sz, 2.0);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.70);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
        }

        double edges[4][2] = {
            { st->sel_x + st->sel_w / 2.0, st->sel_y },
            { st->sel_x + st->sel_w / 2.0, st->sel_y + st->sel_h },
            { st->sel_x, st->sel_y + st->sel_h / 2.0 },
            { st->sel_x + st->sel_w, st->sel_y + st->sel_h / 2.0 },
        };
        for (int i = 0; i < 4; i++) {
            double ew = (i < 2) ? 14.0 : 6.0;
            double eh = (i < 2) ? 6.0 : 14.0;
            draw_rounded_rect(cr, edges[i][0] - ew / 2.0, edges[i][1] - eh / 2.0, ew, eh, 2.0);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 1.0);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.70);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);
        }

        char dim_str[64];
        snprintf(dim_str, sizeof(dim_str), "%d × %d", (int)lround(st->sel_w), (int)lround(st->sel_h));
        double tw = text_width(cr, dim_str, SHOT_FONT, 11.5, false);
        double tag_w = tw + 18.0, tag_h = 22.0;
        double tag_x = st->sel_x + 4.0, tag_y = st->sel_y - tag_h - 6.0;
        if (tag_y < 10.0) tag_y = st->sel_y + 8.0;
        if (tag_x + tag_w > width - 10.0) tag_x = width - tag_w - 10.0;
        draw_rounded_rect(cr, tag_x, tag_y, tag_w, tag_h, 6.0);
        cairo_set_source_rgba(cr, 0.08, 0.09, 0.12, 0.88);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.15);
        cairo_set_line_width(cr, 0.8);
        cairo_stroke(cr);
        draw_text(cr, dim_str, SHOT_FONT, 11.5, false, 1.0, 1.0, 1.0, 0.95,
                  tag_x + 9.0, tag_y + tag_h / 2.0, false, true);
    } else if (st->target == SHOT_TARGET_FULLSCREEN) {
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.16);
        cairo_paint(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.90);
        cairo_set_line_width(cr, 2.0);
        cairo_rectangle(cr, 1.0, 1.0, width - 2.0, height - 2.0);
        cairo_stroke(cr);
    } else {
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.35);
        cairo_paint(cr);
        const char *hint = (st->mode == SHOT_MODE_VIDEO) ?
            "Drag to select a recording area  •  Esc to cancel" :
            "Drag to select an area  •  T: Text  •  Y: Translate  •  Esc to cancel";
        double tw = text_width(cr, hint, SHOT_FONT, 14.0, true);
        double hbx = (width - tw - 36.0) / 2.0, hby = 46.0;
        draw_rounded_rect(cr, hbx, hby, tw + 36.0, 34.0, 10.0);
        cairo_set_source_rgba(cr, 0.07, 0.08, 0.11, 0.85);
        cairo_fill(cr);
        draw_text(cr, hint, SHOT_FONT, 14.0, true, 1.0, 1.0, 1.0, 0.95,
                  width / 2.0, hby + 17.0, true, true);
    }

    // 1b. Live Text Word Boxes & OCR Status
    st->ctx_w = 0.0; st->ctx_h = 0.0;
    st->tr_w = 0.0;  st->tr_h = 0.0;
    uint64_t now_ms = get_time_ms();
    bool show_copied_ocr = (st->copied_which == 1 && now_ms < st->copied_until_ms);
    bool show_copied_tr  = (st->copied_which == 2 && now_ms < st->copied_until_ms);

    pthread_mutex_lock(&st->ocr_lock);
    if (st->mode == SHOT_MODE_STILL && st->ocr_done && st->ocr_word_count > 0) {
        int lo = -1, hi = -1;
        if (st->sel_word_anchor >= 0 && st->sel_word_end >= 0) {
            lo = st->sel_word_anchor < st->sel_word_end ? st->sel_word_anchor : st->sel_word_end;
            hi = st->sel_word_anchor > st->sel_word_end ? st->sel_word_anchor : st->sel_word_end;
        }
        for (int i = 0; i < st->ocr_word_count; i++) {
            const shot_ocr_word_t *w = &st->ocr_words[i];
            bool is_sel = (lo >= 0 && i >= lo && i <= hi);
            bool is_hov = (i == st->hover_word_idx);
            draw_rounded_rect(cr, w->x - 2.5, w->y - 1.5, w->w + 5.0, w->h + 3.0, 3.5);
            if (is_sel) {
                cairo_set_source_rgba(cr, 0.16, 0.52, 1.0, 0.44);
                cairo_fill_preserve(cr);
                cairo_set_source_rgba(cr, 0.48, 0.76, 1.0, 0.90);
                cairo_set_line_width(cr, 1.1);
                cairo_stroke(cr);
            } else if (is_hov) {
                cairo_set_source_rgba(cr, 0.25, 0.62, 1.0, 0.24);
                cairo_fill_preserve(cr);
                cairo_set_source_rgba(cr, 0.55, 0.80, 1.0, 0.55);
                cairo_set_line_width(cr, 1.0);
                cairo_stroke(cr);
            } else {
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14);
                cairo_fill_preserve(cr);
                cairo_set_source_rgba(cr, 0.45, 0.75, 1.0, 0.36);
                cairo_set_line_width(cr, 0.8);
                cairo_stroke(cr);
            }
        }
    }

    if (st->mode == SHOT_MODE_STILL && (st->ocr_busy || st->ocr_error[0])) {
        const char *st_msg = st->ocr_busy ? "Recognizing text..." : st->ocr_error;
        double st_tw = text_width(cr, st_msg, SHOT_FONT, 12.5, true);
        double st_w = st_tw + 28.0, st_h = 30.0;
        double ref_cx = (st->has_selection && st->sel_w >= 10.0) ? (st->sel_x + st->sel_w * 0.5) : (width * 0.5);
        double ref_y  = (st->has_selection && st->sel_w >= 10.0) ? (st->sel_y - st_h - 8.0) : 52.0;
        if (ref_y < 12.0) ref_y = (st->has_selection ? st->sel_y + 10.0 : 52.0);
        double st_x = clamp_double(ref_cx - st_w * 0.5, 12.0, width - st_w - 12.0);
        draw_rounded_rect(cr, st_x, ref_y, st_w, st_h, 15.0);
        cairo_set_source_rgba(cr, 0.08, 0.09, 0.13, 0.92);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, st->ocr_busy ? 0.35 : 0.95, st->ocr_busy ? 0.68 : 0.35, st->ocr_busy ? 1.0 : 0.35, 0.55);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);
        draw_text(cr, st_msg, SHOT_FONT, 12.5, true, 1.0, 1.0, 1.0, 0.95,
                  st_x + st_w * 0.5, ref_y + st_h * 0.5, true, true);
    }
    pthread_mutex_unlock(&st->ocr_lock);

    // 2. Bottom Floating Control Bar
    double bw = (st->mode == SHOT_MODE_STILL) ? 525.0 : 449.0, bh = 48.0;
    double bx = (width - bw) / 2.0;
    double by = height - bh - 104.0;
    st->bar_x = bx; st->bar_y = by; st->bar_w = bw; st->bar_h = bh;

    draw_liquid_glass_pill(cr, st, bx, by, bw, bh, 24.0);

    double cur_x = bx + 8.0;
    double mode_seg_w = 84.0, seg_h = 32.0, seg_y = by + (bh - seg_h) / 2.0;
    draw_rounded_rect(cr, cur_x, seg_y, mode_seg_w, seg_h, 16.0);
    cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.28);
    cairo_fill(cr);

    double btn1_x = cur_x + 2.0, btn2_x = cur_x + 42.0, btn_w = 40.0, btn_h = 28.0, btn_y = seg_y + 2.0;
    draw_rounded_rect(cr, st->mode == SHOT_MODE_STILL ? btn1_x : btn2_x, btn_y, btn_w, btn_h, 14.0);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.24);
    cairo_fill(cr);
    if (st->hover_button == 1 && st->mode != SHOT_MODE_STILL) {
        draw_rounded_rect(cr, btn1_x, btn_y, btn_w, btn_h, 14.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.12); cairo_fill(cr);
    }
    if (st->hover_button == 2 && st->mode != SHOT_MODE_VIDEO) {
        draw_rounded_rect(cr, btn2_x, btn_y, btn_w, btn_h, 14.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.12); cairo_fill(cr);
    }
    draw_camera_icon(cr, btn1_x + btn_w / 2.0, btn_y + btn_h / 2.0, 16.0, 1, 1, 1, st->mode == SHOT_MODE_STILL ? 1.0 : 0.62);
    draw_video_camera_icon(cr, btn2_x + btn_w / 2.0, btn_y + btn_h / 2.0, 16.0, 1, 1, 1, st->mode == SHOT_MODE_VIDEO ? 1.0 : 0.62);

    cur_x += mode_seg_w + 10.0;
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
    cairo_rectangle(cr, cur_x, by + 12.0, 1.0, 24.0); cairo_fill(cr);
    cur_x += 11.0;

    double tw_btn = 34.0, t1_x = cur_x, t2_x = cur_x + 38.0;
    draw_rounded_rect(cr, st->target == SHOT_TARGET_FULLSCREEN ? t1_x : t2_x, seg_y, tw_btn, seg_h, 10.0);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.22); cairo_fill(cr);
    if (st->hover_button == 3 && st->target != SHOT_TARGET_FULLSCREEN) {
        draw_rounded_rect(cr, t1_x, seg_y, tw_btn, seg_h, 10.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.12); cairo_fill(cr);
    } else if (st->hover_button == 4 && st->target != SHOT_TARGET_SELECTION) {
        draw_rounded_rect(cr, t2_x, seg_y, tw_btn, seg_h, 10.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.12); cairo_fill(cr);
    }
    draw_monitor_icon(cr, t1_x + tw_btn / 2.0, seg_y + seg_h / 2.0, 18.0, 1, 1, 1, st->target == SHOT_TARGET_FULLSCREEN ? 1.0 : 0.65);
    draw_crop_icon(cr, t2_x + tw_btn / 2.0, seg_y + seg_h / 2.0, 18.0, 1, 1, 1, st->target == SHOT_TARGET_SELECTION ? 1.0 : 0.65);

    cur_x += 72.0 + 10.0;
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
    cairo_rectangle(cr, cur_x, by + 12.0, 1.0, 24.0); cairo_fill(cr);
    cur_x += 11.0;

    double mic_x = cur_x, sys_x = cur_x + 38.0;
    if (st->mode == SHOT_MODE_STILL) {
        bool ocr_act = (st->ocr_busy || (st->ocr_done && st->ocr_word_count > 0));
        if (st->hover_button == 5) {
            draw_rounded_rect(cr, mic_x, seg_y, 34.0, seg_h, 8.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.14); cairo_fill(cr);
        }
        if (ocr_act) {
            draw_rounded_rect(cr, mic_x, seg_y, 34.0, seg_h, 8.0);
            cairo_set_source_rgba(cr, 0.20, 0.56, 1.0, 0.26); cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0.42, 0.75, 1.0, 0.55); cairo_set_line_width(cr, 1.0); cairo_stroke(cr);
        }
        draw_text_scan_icon(cr, mic_x + 17.0, seg_y + seg_h / 2.0, 16.0, ocr_act ? 0.55 : 1.0, ocr_act ? 0.85 : 1.0, 1.0, ocr_act ? 1.0 : 0.82);

        if (st->hover_button == 8) {
            draw_rounded_rect(cr, sys_x, seg_y, 34.0, seg_h, 8.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.14); cairo_fill(cr);
        }
        if (st->tr_visible) {
            draw_rounded_rect(cr, sys_x, seg_y, 34.0, seg_h, 8.0);
            cairo_set_source_rgba(cr, 0.46, 0.36, 0.98, 0.28); cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0.65, 0.56, 1.0, 0.55); cairo_set_line_width(cr, 1.0); cairo_stroke(cr);
        }
        draw_translate_icon(cr, sys_x + 17.0, seg_y + seg_h / 2.0, 16.0, st->tr_visible ? 0.75 : 1.0, st->tr_visible ? 0.70 : 1.0, 1.0, st->tr_visible ? 1.0 : 0.82);

        double cur_btn_x = cur_x + 76.0;
        if (st->hover_button == 9) {
            draw_rounded_rect(cr, cur_btn_x, seg_y, 34.0, seg_h, 8.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.14); cairo_fill(cr);
        }
        if (st->show_cursor) {
            draw_rounded_rect(cr, cur_btn_x, seg_y, 34.0, seg_h, 8.0);
            cairo_set_source_rgba(cr, 0.18, 0.56, 0.98, 0.28); cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0.45, 0.76, 1.0, 0.58); cairo_set_line_width(cr, 1.0); cairo_stroke(cr);
        }
        draw_cursor_icon(cr, cur_btn_x + 17.0, seg_y + seg_h / 2.0, 16.0,
                         st->show_cursor ? 0.58 : 1.0, st->show_cursor ? 0.85 : 1.0, 1.0, st->show_cursor ? 1.0 : 0.80);

        double draw_btn_x = cur_x + 114.0;
        if (st->hover_button == 10) {
            draw_rounded_rect(cr, draw_btn_x, seg_y, 34.0, seg_h, 8.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.14); cairo_fill(cr);
        }
        if (st->draw_mode) {
            const shot_rgb_t *bc = &SHOT_BRUSH_COLORS[clamp_int(st->brush_color_idx, 0, SHOT_BRUSH_COLOR_COUNT - 1)];
            draw_rounded_rect(cr, draw_btn_x, seg_y, 34.0, seg_h, 8.0);
            cairo_set_source_rgba(cr, bc->r, bc->g, bc->b, 0.28); cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, bc->r, bc->g, bc->b, 0.72); cairo_set_line_width(cr, 1.0); cairo_stroke(cr);
        }
        draw_brush_icon(cr, draw_btn_x + 17.0, seg_y + seg_h / 2.0, 16.0,
                        1.0, 1.0, 1.0, st->draw_mode ? 1.0 : 0.82);
    } else {
        if (st->hover_button == 5) { draw_rounded_rect(cr, mic_x, seg_y, 34.0, seg_h, 8.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.12); cairo_fill(cr); }
        if (st->record_mic) { draw_rounded_rect(cr, mic_x, seg_y, 34.0, seg_h, 8.0); cairo_set_source_rgba(cr, 0.18, 0.82, 0.40, 0.22); cairo_fill(cr); }
        draw_mic_icon(cr, mic_x + 17.0, seg_y + seg_h / 2.0, 16.0, st->record_mic);
        if (st->hover_button == 8) { draw_rounded_rect(cr, sys_x, seg_y, 34.0, seg_h, 8.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.12); cairo_fill(cr); }
        if (st->record_sys_audio) { draw_rounded_rect(cr, sys_x, seg_y, 34.0, seg_h, 8.0); cairo_set_source_rgba(cr, 0.18, 0.56, 0.98, 0.22); cairo_fill(cr); }
        draw_sys_audio_icon(cr, sys_x + 17.0, seg_y + seg_h / 2.0, 16.0, st->record_sys_audio);
    }

    cur_x += (st->mode == SHOT_MODE_STILL ? 148.0 : 72.0) + 10.0;
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
    cairo_rectangle(cr, cur_x, by + 12.0, 1.0, 24.0); cairo_fill(cr);
    cur_x += 11.0;

    double act_w = 102.0, act_x = cur_x;
    bool can_act = (st->target != SHOT_TARGET_SELECTION || (st->has_selection && st->sel_w >= 10.0 && st->sel_h >= 10.0));
    draw_rounded_rect(cr, act_x, seg_y, act_w, seg_h, 16.0);
    if (st->mode == SHOT_MODE_STILL) {
        cairo_set_source_rgba(cr, can_act ? (st->hover_button == 6 ? 0.14 : 0.10) : 0.24,
                              can_act ? (st->hover_button == 6 ? 0.50 : 0.44) : 0.30,
                              can_act ? (st->hover_button == 6 ? 1.00 : 0.96) : 0.42, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 1, 1, can_act ? 0.28 : 0.14); cairo_set_line_width(cr, 1.0); cairo_stroke(cr);
        draw_text(cr, "Capture", SHOT_FONT, 12.5, true, 1, 1, 1, can_act ? 1.0 : 0.62, act_x + act_w / 2.0, seg_y + seg_h / 2.0, true, true);
    } else {
        cairo_set_source_rgba(cr, can_act ? (st->hover_button == 6 ? 0.94 : 0.86) : 0.42,
                              can_act ? 0.15 : 0.20,
                              can_act ? 0.15 : 0.22, 1.0);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1, 0.40, 0.40, can_act ? 0.40 : 0.15); cairo_set_line_width(cr, 1.0); cairo_stroke(cr);
        cairo_arc(cr, act_x + 24.0, seg_y + seg_h / 2.0, 4.5, 0, 2 * M_PI);
        cairo_set_source_rgba(cr, 1, 1, 1, can_act ? 1.0 : 0.55); cairo_fill(cr);
        draw_text(cr, "Record", SHOT_FONT, 12.5, true, 1, 1, 1, can_act ? 1.0 : 0.62, act_x + 58.0, seg_y + seg_h / 2.0, true, true);
    }

    cur_x += act_w + 8.0;
    double close_cx = cur_x + 16.0, close_cy = seg_y + seg_h / 2.0;
    cairo_arc(cr, close_cx, close_cy, 16.0, 0, 2 * M_PI);
    cairo_set_source_rgba(cr, 1, 1, 1, st->hover_button == 7 ? 0.22 : 0.08);
    cairo_fill(cr);
    draw_close_cross(cr, close_cx, close_cy, 13.0, st->hover_button == 7 ? 1.0 : 0.78);

    // 2b. Floating Liquid Glass Draw Sub-Toolbar (exact symmetric 8px outer padding)
    st->dbar_w = 0.0; st->dbar_h = 0.0;
    if (st->mode == SHOT_MODE_STILL && st->draw_mode) {
        double dw = 487.0, dh = 44.0;
        double dx = (width - dw) / 2.0;
        double dy = by - dh - 10.0;
        st->dbar_x = dx; st->dbar_y = dy; st->dbar_w = dw; st->dbar_h = dh;

        draw_liquid_glass_pill(cr, st, dx, dy, dw, dh, 22.0);

        double cx = dx + 8.0;
        double mid_y = dy + dh * 0.5;

        // Brush tool button (20)
        draw_rounded_rect(cr, cx, dy + 8.0, 28.0, 28.0, 14.0);
        if (st->draw_tool == 0) {
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.24); cairo_fill(cr);
        } else if (st->hover_draw_btn == 20) {
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.12); cairo_fill(cr);
        }
        draw_brush_icon(cr, cx + 14.0, mid_y, 15.0, 1.0, 1.0, 1.0, st->draw_tool == 0 ? 1.0 : 0.65);
        cx += 32.0;

        // Arrow tool button (21)
        draw_rounded_rect(cr, cx, dy + 8.0, 28.0, 28.0, 14.0);
        if (st->draw_tool == 1) {
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.24); cairo_fill(cr);
        } else if (st->hover_draw_btn == 21) {
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.12); cairo_fill(cr);
        }
        draw_arrow_tool_icon(cr, cx + 14.0, mid_y, 15.0, 1.0, 1.0, 1.0, st->draw_tool == 1 ? 1.0 : 0.65);
        cx += 28.0;

        // Divider
        cx += 8.0;
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
        cairo_rectangle(cr, cx, dy + 11.0, 1.0, dh - 22.0); cairo_fill(cr);
        cx += 9.0;

        for (int i = 0; i < SHOT_BRUSH_COLOR_COUNT; i++) {
            const shot_rgb_t *c = &SHOT_BRUSH_COLORS[i];
            bool sel = (st->brush_color_idx == i);
            bool hov = (st->hover_draw_btn == i + 1);
            double scx = cx + 12.0;
            if (sel || hov) {
                cairo_arc(cr, scx, mid_y, 11.0, 0, 2.0 * M_PI);
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, sel ? 0.92 : 0.35);
                cairo_set_line_width(cr, sel ? 1.8 : 1.1);
                cairo_stroke(cr);
            }
            cairo_arc(cr, scx, mid_y, sel ? 7.8 : 8.2, 0, 2.0 * M_PI);
            cairo_set_source_rgba(cr, c->r, c->g, c->b, 1.0);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.24);
            cairo_set_line_width(cr, 0.8);
            cairo_stroke(cr);
            cx += 28.0;
        }

        // Divider
        cx += 4.0;
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
        cairo_rectangle(cr, cx, dy + 11.0, 1.0, dh - 22.0); cairo_fill(cr);
        cx += 9.0;

        // Brush size minus (-)
        draw_rounded_rect(cr, cx, dy + 8.0, 28.0, 28.0, 14.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, st->hover_draw_btn == 10 ? 0.22 : 0.10);
        cairo_fill(cr);
        draw_text(cr, "−", SHOT_FONT, 15.0, true, 1.0, 1.0, 1.0, 0.94, cx + 14.0, mid_y, true, true);
        cx += 28.0;

        // Live brush size value
        char sz_txt[16];
        snprintf(sz_txt, sizeof(sz_txt), "%dpx", (int)lround(st->brush_size));
        draw_text(cr, sz_txt, SHOT_FONT, 11.5, true, 1.0, 1.0, 1.0, 0.92, cx + 20.0, mid_y, true, true);
        cx += 40.0;

        // Brush size plus (+)
        draw_rounded_rect(cr, cx, dy + 8.0, 28.0, 28.0, 14.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, st->hover_draw_btn == 11 ? 0.22 : 0.10);
        cairo_fill(cr);
        draw_text(cr, "+", SHOT_FONT, 15.0, true, 1.0, 1.0, 1.0, 0.94, cx + 14.0, mid_y, true, true);
        cx += 28.0;

        // Divider
        cx += 8.0;
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.16);
        cairo_rectangle(cr, cx, dy + 11.0, 1.0, dh - 22.0); cairo_fill(cr);
        cx += 9.0;

        // Undo ("Назад") pill (concentric 14px radius)
        bool can_undo = (st->stroke_count > 0);
        double uw = 72.0;
        draw_rounded_rect(cr, cx, dy + 8.0, uw, 28.0, 14.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, can_undo ? (st->hover_draw_btn == 12 ? 0.24 : 0.12) : 0.05);
        cairo_fill(cr);
        draw_undo_icon(cr, cx + 18.0, mid_y, 14.0, 1.0, 1.0, 1.0, can_undo ? 0.95 : 0.35);
        draw_text(cr, "Undo", SHOT_FONT, 11.5, true, 1.0, 1.0, 1.0, can_undo ? 0.95 : 0.35, cx + 48.0, mid_y, true, true);
    }

    // 3. Contextual Action Pill
    pthread_mutex_lock(&st->ocr_lock);
    bool has_ocr_text = (st->ocr_done && (st->ocr_word_count > 0 || st->ocr_fallback_text[0]));
    if (st->mode == SHOT_MODE_STILL && !st->dragging &&
        ((st->target == SHOT_TARGET_SELECTION && st->has_selection && st->sel_w >= 14.0 && st->sel_h >= 14.0) || has_ocr_text)) {
        double ch = 36.0, cw = has_ocr_text ? 344.0 : 276.0;
        double ref_right = (st->has_selection && st->sel_w >= 14.0) ? (st->sel_x + st->sel_w) : (width * 0.5 + cw * 0.5);
        double ref_bot   = (st->has_selection && st->sel_w >= 14.0) ? (st->sel_y + st->sel_h + 10.0) : 54.0;
        if (ref_bot + ch > by - 10.0) ref_bot = (st->has_selection ? st->sel_y - ch - 10.0 : by - ch - 14.0);
        if (ref_bot < 12.0) ref_bot = 12.0;
        double cx = clamp_double(ref_right - cw, 12.0, width - cw - 12.0);
        double cy = clamp_double(ref_bot, 12.0, height - ch - 12.0);
        st->ctx_x = cx; st->ctx_y = cy; st->ctx_w = cw; st->ctx_h = ch;

        draw_liquid_glass_pill(cr, st, cx, cy, cw, ch, 18.0);

        double bx_cur = cx + 6.0, by_btn = cy + 4.0, bh_btn = 28.0;
        if (!has_ocr_text) {
            double w1 = 98.0, w3 = 98.0, w4 = 64.0;
            if (st->hover_ctx_btn == 1) { draw_rounded_rect(cr, bx_cur, by_btn, w1, bh_btn, 14.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.14); cairo_fill(cr); }
            draw_text(cr, "T  Select Text", SHOT_FONT, 11.5, true, 1, 1, 1, 0.94, bx_cur + w1 * 0.5, cy + ch * 0.5, true, true);
            bx_cur += w1 + 4.0;
            if (st->hover_ctx_btn == 3) { draw_rounded_rect(cr, bx_cur, by_btn, w3, bh_btn, 14.0); cairo_set_source_rgba(cr, 0.45, 0.36, 0.98, 0.30); cairo_fill(cr); }
            draw_text(cr, "文A  Translate", SHOT_FONT, 11.5, true, 0.80, 0.76, 1.0, 0.96, bx_cur + w3 * 0.5, cy + ch * 0.5, true, true);
            bx_cur += w3 + 4.0;
            draw_rounded_rect(cr, bx_cur, by_btn, w4, bh_btn, 14.0);
            cairo_set_source_rgba(cr, 0.14, 0.48, 0.98, st->hover_ctx_btn == 4 ? 0.95 : 0.80); cairo_fill(cr);
            draw_text(cr, "Save", SHOT_FONT, 11.5, true, 1, 1, 1, 0.98, bx_cur + w4 * 0.5, cy + ch * 0.5, true, true);
        } else {
            double w1 = 82.0, w2 = 78.0, w3 = 98.0, w4 = 62.0;
            draw_rounded_rect(cr, bx_cur, by_btn, w1, bh_btn, 14.0);
            if (show_copied_ocr) {
                cairo_set_source_rgba(cr, 0.18, 0.78, 0.42, 0.34); cairo_fill(cr);
                draw_text(cr, "Copied!", SHOT_FONT, 11.5, true, 0.45, 0.98, 0.62, 1.0, bx_cur + w1 * 0.5, cy + ch * 0.5, true, true);
            } else {
                cairo_set_source_rgba(cr, 0.18, 0.52, 1.0, st->hover_ctx_btn == 1 ? 0.42 : 0.24); cairo_fill(cr);
                draw_text(cr, "Copy Text", SHOT_FONT, 11.5, true, 1, 1, 1, 0.96, bx_cur + w1 * 0.5, cy + ch * 0.5, true, true);
            }
            bx_cur += w1 + 4.0;
            if (st->hover_ctx_btn == 2) { draw_rounded_rect(cr, bx_cur, by_btn, w2, bh_btn, 14.0); cairo_set_source_rgba(cr, 1, 1, 1, 0.14); cairo_fill(cr); }
            draw_text(cr, "Select All", SHOT_FONT, 11.5, true, 1, 1, 1, 0.88, bx_cur + w2 * 0.5, cy + ch * 0.5, true, true);
            bx_cur += w2 + 4.0;
            draw_rounded_rect(cr, bx_cur, by_btn, w3, bh_btn, 14.0);
            cairo_set_source_rgba(cr, 0.45, 0.36, 0.98, st->hover_ctx_btn == 3 ? 0.42 : 0.24); cairo_fill(cr);
            draw_text(cr, "文A  Translate", SHOT_FONT, 11.5, true, 0.85, 0.82, 1.0, 0.98, bx_cur + w3 * 0.5, cy + ch * 0.5, true, true);
            bx_cur += w3 + 4.0;
            draw_rounded_rect(cr, bx_cur, by_btn, w4, bh_btn, 14.0);
            cairo_set_source_rgba(cr, 1, 1, 1, st->hover_ctx_btn == 4 ? 0.22 : 0.12); cairo_fill(cr);
            draw_text(cr, "Save", SHOT_FONT, 11.5, true, 1, 1, 1, 0.92, bx_cur + w4 * 0.5, cy + ch * 0.5, true, true);
        }
    }

    // 4. Floating Glass Translation Card
    if (st->mode == SHOT_MODE_STILL && st->tr_visible) {
        double tw_card = 430.0;
        const char *body_txt = st->tr_busy ? "Translating via internet..." :
                               (st->tr_error[0] ? st->tr_error : st->tr_result_text);
        if (!body_txt || !*body_txt) body_txt = "No translation";

        PangoLayout *playout = pango_cairo_create_layout(cr);
        PangoFontDescription *pfd = pango_font_description_new();
        pango_font_description_set_family(pfd, SHOT_FONT);
        pango_font_description_set_absolute_size(pfd, 13.5 * PANGO_SCALE);
        pango_layout_set_font_description(playout, pfd);
        pango_layout_set_width(playout, (int)((tw_card - 32.0) * PANGO_SCALE));
        pango_layout_set_wrap(playout, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_spacing(playout, 3 * PANGO_SCALE);
        pango_layout_set_text(playout, body_txt, -1);

        int pw_ink = 0, ph_ink = 0;
        pango_layout_get_pixel_size(playout, &pw_ink, &ph_ink);
        double body_vis_h = clamp_double((double)ph_ink + 24.0, 76.0, 260.0);
        double th_card = 44.0 + body_vis_h;
        st->tr_max_scroll = fmax(0.0, (double)ph_ink + 24.0 - body_vis_h);
        st->tr_scroll_y = clamp_double(st->tr_scroll_y, 0.0, st->tr_max_scroll);

        double tx_card = (width - tw_card) * 0.5, ty_card = 96.0;
        if (st->has_selection && st->sel_w >= 14.0) {
            if (st->sel_x + st->sel_w + 16.0 + tw_card <= width - 12.0) {
                tx_card = st->sel_x + st->sel_w + 16.0; ty_card = st->sel_y;
            } else if (st->sel_x - 16.0 - tw_card >= 12.0) {
                tx_card = st->sel_x - 16.0 - tw_card; ty_card = st->sel_y;
            } else {
                tx_card = st->sel_x + (st->sel_w - tw_card) * 0.5;
                ty_card = (st->ctx_h > 0 ? st->ctx_y + st->ctx_h + 10.0 : st->sel_y + st->sel_h + 12.0);
            }
        }
        double max_ty = by - th_card - 14.0;
        if (max_ty < 44.0) max_ty = height - th_card - 16.0;
        tx_card = clamp_double(tx_card, 14.0, width - tw_card - 14.0);
        ty_card = clamp_double(ty_card, 44.0, fmax(44.0, max_ty));
        st->tr_x = tx_card; st->tr_y = ty_card; st->tr_w = tw_card; st->tr_h = th_card;

        draw_drop_shadow(cr, tx_card, ty_card, tw_card, th_card, 18.0, 16.0, 0.52);
        draw_rounded_rect(cr, tx_card, ty_card, tw_card, th_card, 18.0);
        cairo_set_source_rgba(cr, 0.09, 0.10, 0.15, 0.96); cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 0.58, 0.62, 1.0, 0.30); cairo_set_line_width(cr, 1.1); cairo_stroke(cr);

        cairo_set_source_rgba(cr, 1, 1, 1, 0.10);
        cairo_rectangle(cr, tx_card + 14.0, ty_card + 42.0, tw_card - 28.0, 1.0); cairo_fill(cr);

        char src_lbl[32];
        snprintf(src_lbl, sizeof(src_lbl), "%s →", st->tr_detected_src[0] ? st->tr_detected_src : "auto");
        for (int c = 0; src_lbl[c] && src_lbl[c] != ' '; c++) {
            if (src_lbl[c] >= 'a' && src_lbl[c] <= 'z') src_lbl[c] = (char)(src_lbl[c] - 32);
        }
        draw_text(cr, src_lbl, SHOT_FONT, 11.0, true, 0.72, 0.78, 0.95, 0.85, tx_card + 14.0, ty_card + 21.0, false, true);

        double lx_start = tx_card + 68.0;
        for (int li = 0; li < st->pinned_count; li++) {
            double lx = lx_start + li * 38.0;
            bool is_cur = (strcmp(st->tr_target_lang, st->pinned_langs[li]) == 0);
            draw_rounded_rect(cr, lx, ty_card + 9.0, 34.0, 24.0, 8.0);
            if (is_cur) {
                cairo_set_source_rgba(cr, 0.35, 0.52, 1.0, 0.45); cairo_fill_preserve(cr);
                cairo_set_source_rgba(cr, 0.58, 0.76, 1.0, 0.75); cairo_set_line_width(cr, 1.0); cairo_stroke(cr);
            } else if (st->hover_tr_btn == (li + 1)) {
                cairo_set_source_rgba(cr, 1, 1, 1, 0.14); cairo_fill(cr);
            }
            draw_text(cr, lang_badge_for_code(st->pinned_langs[li]), SHOT_FONT, 11.0, true,
                      1, 1, 1, is_cur ? 1.0 : 0.68, lx + 17.0, ty_card + 21.0, true, true);
        }

        bool cur_is_pinned = lang_is_pinned(st, st->tr_target_lang);
        double mb_x = lx_start + st->pinned_count * 38.0;
        double mb_w = cur_is_pinned ? 30.0 : 48.0;
        draw_rounded_rect(cr, mb_x, ty_card + 9.0, mb_w, 24.0, 8.0);
        if (!cur_is_pinned) {
            cairo_set_source_rgba(cr, 0.35, 0.52, 1.0, 0.45); cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0.58, 0.76, 1.0, 0.75); cairo_set_line_width(cr, 1.0); cairo_stroke(cr);
            char mb_lbl[24];
            snprintf(mb_lbl, sizeof(mb_lbl), "%s ▾", lang_badge_for_code(st->tr_target_lang));
            draw_text(cr, mb_lbl, SHOT_FONT, 10.5, true, 1, 1, 1, 1.0,
                      mb_x + mb_w * 0.5, ty_card + 21.0, true, true);
        } else {
            cairo_set_source_rgba(cr, 1, 1, 1, (st->hover_tr_btn == 7 || st->lang_menu_open) ? 0.20 : 0.10);
            cairo_fill(cr);
            draw_text(cr, "▾", SHOT_FONT, 12.0, true, 1, 1, 1, 0.85,
                      mb_x + mb_w * 0.5, ty_card + 21.0, true, true);
        }

        double cp_x = tx_card + tw_card - 104.0, cp_w = 64.0;
        draw_rounded_rect(cr, cp_x, ty_card + 9.0, cp_w, 24.0, 8.0);
        if (show_copied_tr) {
            cairo_set_source_rgba(cr, 0.18, 0.78, 0.42, 0.36); cairo_fill(cr);
            draw_text(cr, "Copied!", SHOT_FONT, 11.0, true, 0.48, 0.98, 0.65, 1.0, cp_x + cp_w * 0.5, ty_card + 21.0, true, true);
        } else {
            cairo_set_source_rgba(cr, 1, 1, 1, st->hover_tr_btn == 5 ? 0.22 : 0.12); cairo_fill(cr);
            draw_text(cr, "Copy", SHOT_FONT, 11.0, true, 1, 1, 1, 0.92, cp_x + cp_w * 0.5, ty_card + 21.0, true, true);
        }

        double cl_cx = tx_card + tw_card - 22.0, cl_cy = ty_card + 21.0;
        if (st->hover_tr_btn == 6) {
            cairo_arc(cr, cl_cx, cl_cy, 11.0, 0, 2.0 * M_PI);
            cairo_set_source_rgba(cr, 1, 1, 1, 0.18); cairo_fill(cr);
        }
        draw_close_cross(cr, cl_cx, cl_cy, 12.0, st->hover_tr_btn == 6 ? 1.0 : 0.72);

        cairo_save(cr);
        cairo_rectangle(cr, tx_card + 12.0, ty_card + 44.0, tw_card - 24.0, body_vis_h - 6.0);
        cairo_clip(cr);
        if (st->tr_busy) cairo_set_source_rgba(cr, 0.75, 0.82, 1.0, 0.85);
        else if (st->tr_error[0]) cairo_set_source_rgba(cr, 1.0, 0.55, 0.55, 0.95);
        else cairo_set_source_rgba(cr, 0.96, 0.97, 1.0, 0.98);
        cairo_move_to(cr, tx_card + 16.0, ty_card + 52.0 - st->tr_scroll_y);
        pango_cairo_show_layout(cr, playout);
        cairo_new_path(cr);
        cairo_restore(cr);

        if (st->tr_max_scroll > 1.0) {
            double track_h = body_vis_h - 16.0;
            double thumb_h = fmax(20.0, track_h * (body_vis_h / (body_vis_h + st->tr_max_scroll)));
            double thumb_y = ty_card + 50.0 + (st->tr_scroll_y / st->tr_max_scroll) * (track_h - thumb_h);
            draw_rounded_rect(cr, tx_card + tw_card - 7.0, thumb_y, 3.5, thumb_h, 1.8);
            cairo_set_source_rgba(cr, 1, 1, 1, 0.30); cairo_fill(cr);
        }
        pango_font_description_free(pfd);
        g_object_unref(playout);

        // Dropdown language menu (with pin stars)
        if (st->lang_menu_open) {
            double mw = 236.0;
            double mh = fmin(290.0, 16.0 + SHOT_LANG_COUNT * 30.0);
            double mx = clamp_double(mb_x - 32.0, 12.0, width - mw - 12.0);
            double my = ty_card + 38.0;
            if (my + mh > height - 14.0 && ty_card - mh - 6.0 >= 12.0) {
                my = ty_card - mh - 6.0;
            }
            st->lang_menu_x = mx; st->lang_menu_y = my;
            st->lang_menu_w = mw; st->lang_menu_h = mh;
            st->lang_menu_max_scroll = fmax(0.0, (SHOT_LANG_COUNT * 30.0 + 16.0) - mh);
            st->lang_menu_scroll_y = clamp_double(st->lang_menu_scroll_y, 0.0, st->lang_menu_max_scroll);

            draw_drop_shadow(cr, mx, my, mw, mh, 14.0, 14.0, 0.55);
            draw_rounded_rect(cr, mx, my, mw, mh, 14.0);
            cairo_set_source_rgba(cr, 0.08, 0.09, 0.14, 0.98); cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0.58, 0.65, 1.0, 0.32); cairo_set_line_width(cr, 1.0); cairo_stroke(cr);

            cairo_save(cr);
            cairo_rectangle(cr, mx + 2.0, my + 6.0, mw - 4.0, mh - 12.0);
            cairo_clip(cr);
            for (int i = 0; i < SHOT_LANG_COUNT; i++) {
                double ry = my + 8.0 + i * 30.0 - st->lang_menu_scroll_y;
                if (ry + 30.0 < my || ry > my + mh) continue;
                bool is_cur = (strcmp(st->tr_target_lang, SHOT_LANGS[i].code) == 0);
                bool is_pin = lang_is_pinned(st, SHOT_LANGS[i].code);
                bool is_hov = (st->hover_lang_row == i);

                if (is_cur || is_hov) {
                    draw_rounded_rect(cr, mx + 6.0, ry + 1.0, mw - 12.0, 28.0, 7.0);
                    cairo_set_source_rgba(cr, is_cur ? 0.35 : 1.0,
                                          is_cur ? 0.52 : 1.0,
                                          1.0,
                                          is_cur ? 0.32 : 0.11);
                    cairo_fill(cr);
                }

                draw_rounded_rect(cr, mx + 12.0, ry + 5.0, 30.0, 20.0, 5.0);
                cairo_set_source_rgba(cr, 1, 1, 1, is_cur ? 0.20 : 0.09); cairo_fill(cr);
                draw_text(cr, SHOT_LANGS[i].badge, SHOT_FONT, 10.0, true, 1, 1, 1,
                          is_cur ? 1.0 : 0.78, mx + 27.0, ry + 15.0, true, true);

                draw_text(cr, SHOT_LANGS[i].name, SHOT_FONT, 12.0, is_cur, 1, 1, 1,
                          is_cur ? 1.0 : 0.88, mx + 50.0, ry + 15.0, false, true);

                double star_cx = mx + mw - 22.0, star_cy = ry + 15.0;
                if (is_hov && st->hover_lang_pin) {
                    cairo_arc(cr, star_cx, star_cy, 11.0, 0, 2.0 * M_PI);
                    cairo_set_source_rgba(cr, 1, 1, 1, 0.14); cairo_fill(cr);
                }
                draw_star_icon(cr, star_cx, star_cy, 6.2, is_pin,
                               is_pin ? 0.95 : ((is_hov && st->hover_lang_pin) ? 0.80 : 0.35));
            }
            cairo_restore(cr);

            if (st->lang_menu_max_scroll > 1.0) {
                double track_h = mh - 20.0;
                double thumb_h = fmax(24.0, track_h * (mh / (mh + st->lang_menu_max_scroll)));
                double thumb_y = my + 10.0 + (st->lang_menu_scroll_y / st->lang_menu_max_scroll) * (track_h - thumb_h);
                draw_rounded_rect(cr, mx + mw - 6.0, thumb_y, 3.0, thumb_h, 1.5);
                cairo_set_source_rgba(cr, 1, 1, 1, 0.28); cairo_fill(cr);
            }
        }
    }
    pthread_mutex_unlock(&st->ocr_lock);
}

// ---------------------------------------------------------------------------
// GTK4 INPUT CONTROLLERS
// ---------------------------------------------------------------------------

static void copy_current_ocr(shot_app_t *st) {
    char *buf = calloc(1, SHOT_MAX_TEXT_BYTES);
    if (!buf) return;
    if (collect_text(st, buf, SHOT_MAX_TEXT_BYTES, false) > 0) {
        copy_text_to_clipboard(st, buf, 1);
        queue_redraw(st);
    }
    free(buf);
}

static void on_motion(GtkEventControllerMotion *ctrl, double x, double y, gpointer data) {
    (void)ctrl;
    shot_app_t *st = data;
    st->cur_x = clamp_double(x, 0.0, st->width - 1.0);
    st->cur_y = clamp_double(y, 0.0, st->height - 1.0);

    if (st->drawing_stroke && st->stroke_count > 0) {
        shot_stroke_t *s = &st->strokes[st->stroke_count - 1];
        if (s->is_arrow) {
            if (s->count < 2) {
                stroke_push_pt(s, st->cur_x, st->cur_y);
            } else {
                s->pts[1].x = st->cur_x;
                s->pts[1].y = st->cur_y;
            }
        } else {
            stroke_push_pt(s, st->cur_x, st->cur_y);
        }
        set_cursor_name(st, "crosshair");
        queue_redraw(st);
        return;
    }

    if (st->selecting_text) {
        int nw = ocr_word_at(st, st->cur_x, st->cur_y, true);
        if (nw >= 0 && nw != st->sel_word_end) {
            st->sel_word_end = nw;
            queue_redraw(st);
        }
        set_cursor_name(st, "text");
        return;
    }

    if (st->dragging) {
        if (st->active_handle == HANDLE_NEW) {
            st->sel_x = fmin(st->drag_start_mouse_x, st->cur_x);
            st->sel_y = fmin(st->drag_start_mouse_y, st->cur_y);
            st->sel_w = fabs(st->cur_x - st->drag_start_mouse_x);
            st->sel_h = fabs(st->cur_y - st->drag_start_mouse_y);
            st->has_selection = (st->sel_w >= 4.0 && st->sel_h >= 4.0);
        } else {
            double dx = st->cur_x - st->drag_start_mouse_x;
            double dy = st->cur_y - st->drag_start_mouse_y;
            switch (st->active_handle) {
                case HANDLE_MOVE:
                    st->sel_x = clamp_double(st->drag_start_box_x + dx, 0.0, st->width - st->sel_w);
                    st->sel_y = clamp_double(st->drag_start_box_y + dy, 0.0, st->height - st->sel_h);
                    break;
                case HANDLE_NW: {
                    double r = st->drag_start_box_x + st->drag_start_box_w, b = st->drag_start_box_y + st->drag_start_box_h;
                    st->sel_x = clamp_double(st->drag_start_box_x + dx, 0.0, r - 10.0);
                    st->sel_y = clamp_double(st->drag_start_box_y + dy, 0.0, b - 10.0);
                    st->sel_w = r - st->sel_x; st->sel_h = b - st->sel_y;
                    break;
                }
                case HANDLE_NE: {
                    double l = st->drag_start_box_x, b = st->drag_start_box_y + st->drag_start_box_h;
                    st->sel_y = clamp_double(st->drag_start_box_y + dy, 0.0, b - 10.0);
                    st->sel_w = clamp_double(st->drag_start_box_w + dx, 10.0, st->width - l);
                    st->sel_h = b - st->sel_y;
                    break;
                }
                case HANDLE_SW: {
                    double r = st->drag_start_box_x + st->drag_start_box_w, t = st->drag_start_box_y;
                    st->sel_x = clamp_double(st->drag_start_box_x + dx, 0.0, r - 10.0);
                    st->sel_w = r - st->sel_x;
                    st->sel_h = clamp_double(st->drag_start_box_h + dy, 10.0, st->height - t);
                    break;
                }
                case HANDLE_SE:
                    st->sel_w = clamp_double(st->drag_start_box_w + dx, 10.0, st->width - st->sel_x);
                    st->sel_h = clamp_double(st->drag_start_box_h + dy, 10.0, st->height - st->sel_y);
                    break;
                case HANDLE_N: {
                    double b = st->drag_start_box_y + st->drag_start_box_h;
                    st->sel_y = clamp_double(st->drag_start_box_y + dy, 0.0, b - 10.0);
                    st->sel_h = b - st->sel_y;
                    break;
                }
                case HANDLE_S:
                    st->sel_h = clamp_double(st->drag_start_box_h + dy, 10.0, st->height - st->sel_y);
                    break;
                case HANDLE_W: {
                    double r = st->drag_start_box_x + st->drag_start_box_w;
                    st->sel_x = clamp_double(st->drag_start_box_x + dx, 0.0, r - 10.0);
                    st->sel_w = r - st->sel_x;
                    break;
                }
                case HANDLE_E:
                    st->sel_w = clamp_double(st->drag_start_box_w + dx, 10.0, st->width - st->sel_x);
                    break;
                default: break;
            }
        }
        queue_redraw(st);
        return;
    }

    int prev_tr = st->hover_tr_btn, prev_ctx = st->hover_ctx_btn;
    int prev_bar = st->hover_button, prev_wrd = st->hover_word_idx;
    int prev_lrow = st->hover_lang_row, prev_dbar = st->hover_draw_btn;
    bool prev_lpin = st->hover_lang_pin;

    bool mpin = false;
    int lrow = lang_menu_hit_at(st, x, y, &mpin);
    st->hover_lang_row = lrow;
    st->hover_lang_pin = mpin;

    int tb_tr = (lrow >= 0) ? 0 : tr_button_at(st, x, y);
    st->hover_tr_btn = tb_tr > 0 ? tb_tr : 0;
    st->hover_ctx_btn = (lrow >= 0 || tb_tr != 0) ? 0 : ctx_button_at(st, x, y);
    int dbtn = (lrow >= 0 || tb_tr != 0 || st->hover_ctx_btn != 0) ? 0 : drawbar_button_at(st, x, y);
    st->hover_draw_btn = dbtn > 0 ? dbtn : 0;
    st->hover_button  = (lrow >= 0 || tb_tr != 0 || st->hover_ctx_btn != 0 || dbtn != 0) ? 0 : toolbar_button_at(st, x, y);
    st->hover_word_idx = (lrow >= 0 || tb_tr != 0 || st->hover_ctx_btn != 0 || dbtn != 0 || st->hover_button != 0 || st->draw_mode)
                         ? -1 : ocr_word_at(st, x, y, false);

    if (prev_tr != st->hover_tr_btn || prev_ctx != st->hover_ctx_btn ||
        prev_bar != st->hover_button || prev_wrd != st->hover_word_idx ||
        prev_lrow != st->hover_lang_row || prev_lpin != st->hover_lang_pin ||
        prev_dbar != st->hover_draw_btn) {
        queue_redraw(st);
    }

    if (lrow >= 0 || tb_tr != 0 || st->hover_ctx_btn != 0 || dbtn != 0 || st->hover_button != 0) set_cursor_name(st, "default");
    else if (st->draw_mode) set_cursor_name(st, "crosshair");
    else if (st->hover_word_idx >= 0) set_cursor_name(st, "text");
    else if (st->target == SHOT_TARGET_SELECTION && st->has_selection &&
             get_handle_at(st, x, y) == HANDLE_MOVE && !st->ocr_done) set_cursor_name(st, "grab");
    else set_cursor_name(st, "crosshair");
}

static void on_pressed(GtkGestureClick *gest, int n_press, double x, double y, gpointer data) {
    (void)n_press;
    shot_app_t *st = data;
    guint button = gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(gest));
    if (button == GDK_BUTTON_SECONDARY) {
        if (st->window) gtk_window_close(GTK_WINDOW(st->window));
        return;
    }
    if (button != GDK_BUTTON_PRIMARY) return;

    if (st->lang_menu_open) {
        bool hit_pin = false;
        int lrow = lang_menu_hit_at(st, x, y, &hit_pin);
        if (lrow >= 0) {
            if (hit_pin) {
                lang_toggle_pin(st, SHOT_LANGS[lrow].code);
            } else {
                snprintf(st->tr_target_lang, sizeof(st->tr_target_lang), "%s", SHOT_LANGS[lrow].code);
                langs_save_prefs(st);
                st->lang_menu_open = false;
                start_translate(st, false);
            }
            queue_redraw(st);
            return;
        }
        int tbtn_menu = tr_button_at(st, x, y);
        if (tbtn_menu != 7) {
            st->lang_menu_open = false;
            queue_redraw(st);
            if (tbtn_menu == 0) return;
        }
    }

    int tbtn = tr_button_at(st, x, y);
    if (tbtn != 0) {
        if (tbtn >= 1 && tbtn <= st->pinned_count) {
            snprintf(st->tr_target_lang, sizeof(st->tr_target_lang), "%s", st->pinned_langs[tbtn - 1]);
            langs_save_prefs(st);
            st->lang_menu_open = false;
            start_translate(st, false);
            queue_redraw(st);
        } else if (tbtn == 7) {
            st->lang_menu_open = !st->lang_menu_open;
            queue_redraw(st);
        } else if (tbtn == 5) {
            pthread_mutex_lock(&st->ocr_lock);
            char *cp = strdup(st->tr_result_text);
            pthread_mutex_unlock(&st->ocr_lock);
            if (cp && *cp) { copy_text_to_clipboard(st, cp, 2); queue_redraw(st); }
            free(cp);
        } else if (tbtn == 6) {
            st->lang_menu_open = false;
            st->tr_visible = false;
            queue_redraw(st);
        }
        return;
    }

    int cbtn = ctx_button_at(st, x, y);
    if (cbtn != 0) {
        pthread_mutex_lock(&st->ocr_lock);
        bool has_ocr = (st->ocr_done && (st->ocr_word_count > 0 || st->ocr_fallback_text[0]));
        int wcnt = st->ocr_word_count;
        pthread_mutex_unlock(&st->ocr_lock);
        if (cbtn == 1) {
            if (!has_ocr) { start_ocr(st, false); queue_redraw(st); }
            else copy_current_ocr(st);
        } else if (cbtn == 2 && wcnt > 0) {
            st->sel_word_anchor = 0; st->sel_word_end = wcnt - 1;
            queue_redraw(st);
        } else if (cbtn == 3) {
            start_translate(st, true); queue_redraw(st);
        } else if (cbtn == 4) {
            perform_action(st);
        }
        return;
    }

    int dbtn = drawbar_button_at(st, x, y);
    if (dbtn != 0) {
        if (dbtn == 20) {
            st->draw_tool = 0;
        } else if (dbtn == 21) {
            st->draw_tool = 1;
        } else if (dbtn >= 1 && dbtn <= SHOT_BRUSH_COLOR_COUNT) {
            st->brush_color_idx = dbtn - 1;
        } else if (dbtn == 10) {
            st->brush_size = clamp_double(st->brush_size - 2.0, 2.0, 28.0);
        } else if (dbtn == 11) {
            st->brush_size = clamp_double(st->brush_size + 2.0, 2.0, 28.0);
        } else if (dbtn == 12) {
            undo_last_stroke(st);
        }
        queue_redraw(st);
        return;
    }

    int btn = toolbar_button_at(st, x, y);
    if (btn != 0) {
        switch (btn) {
            case 1: st->mode = SHOT_MODE_STILL; break;
            case 2: reset_ocr_state(st); st->draw_mode = false; st->mode = SHOT_MODE_VIDEO; break;
            case 3: reset_ocr_state(st); st->target = SHOT_TARGET_FULLSCREEN; break;
            case 4: reset_ocr_state(st); st->target = SHOT_TARGET_SELECTION; break;
            case 5:
                if (st->mode == SHOT_MODE_VIDEO) st->record_mic = !st->record_mic;
                else { st->draw_mode = false; start_ocr(st, false); }
                break;
            case 8:
                if (st->mode == SHOT_MODE_VIDEO) st->record_sys_audio = !st->record_sys_audio;
                else { st->draw_mode = false; start_translate(st, true); }
                break;
            case 9:
                st->show_cursor = !st->show_cursor;
                break;
            case 10:
                st->draw_mode = !st->draw_mode;
                break;
            case 6:
                perform_action(st);
                return;
            case 7:
                if (st->window) gtk_window_close(GTK_WINDOW(st->window));
                return;
        }
        queue_redraw(st);
        return;
    }

    if (st->mode == SHOT_MODE_STILL && st->draw_mode) {
        if (st->stroke_count < SHOT_MAX_STROKES) {
            shot_stroke_t *s = &st->strokes[st->stroke_count++];
            memset(s, 0, sizeof(*s));
            const shot_rgb_t *c = &SHOT_BRUSH_COLORS[clamp_int(st->brush_color_idx, 0, SHOT_BRUSH_COLOR_COUNT - 1)];
            s->r = c->r; s->g = c->g; s->b = c->b;
            s->size = st->brush_size > 1.0 ? st->brush_size : 5.0;
            s->is_arrow = (st->draw_tool == 1);
            stroke_push_pt(s, x, y);
            if (s->is_arrow) {
                if (s->cap < 2) {
                    shot_pt_t *np = realloc(s->pts, 2 * sizeof(shot_pt_t));
                    if (np) { s->pts = np; s->cap = 2; }
                }
                if (s->pts && s->cap >= 2) {
                    s->pts[1].x = x; s->pts[1].y = y;
                    s->count = 2;
                }
            }
            st->drawing_stroke = true;
            set_cursor_name(st, "crosshair");
            queue_redraw(st);
        }
        return;
    }

    int widx = ocr_word_at(st, x, y, false);
    if (widx >= 0) {
        st->selecting_text = true;
        st->sel_word_anchor = widx;
        st->sel_word_end = widx;
        set_cursor_name(st, "text");
        queue_redraw(st);
        return;
    }

    if (st->ocr_done && st->ocr_word_count > 0 && st->has_selection &&
        x >= st->sel_x + 12.0 && x <= st->sel_x + st->sel_w - 12.0 &&
        y >= st->sel_y + 12.0 && y <= st->sel_y + st->sel_h - 12.0) {
        st->sel_word_anchor = -1;
        st->sel_word_end = -1;
        queue_redraw(st);
        return;
    }

    if (st->target == SHOT_TARGET_FULLSCREEN) {
        if (st->ocr_done && st->ocr_word_count > 0) {
            st->sel_word_anchor = -1; st->sel_word_end = -1;
            queue_redraw(st);
            return;
        }
        perform_action(st);
        return;
    }

    if (st->target == SHOT_TARGET_SELECTION) {
        reset_ocr_state(st);
        drag_handle_t handle = get_handle_at(st, x, y);
        if (handle != HANDLE_NONE) {
            st->active_handle = handle; st->dragging = true;
            st->drag_start_mouse_x = x; st->drag_start_mouse_y = y;
            st->drag_start_box_x = st->sel_x; st->drag_start_box_y = st->sel_y;
            st->drag_start_box_w = st->sel_w; st->drag_start_box_h = st->sel_h;
            if (handle == HANDLE_MOVE) set_cursor_name(st, "grabbing");
        } else {
            st->sel_x = x; st->sel_y = y; st->sel_w = 0; st->sel_h = 0;
            st->has_selection = false; st->active_handle = HANDLE_NEW; st->dragging = true;
            st->drag_start_mouse_x = x; st->drag_start_mouse_y = y;
            st->drag_start_box_x = x; st->drag_start_box_y = y;
            st->drag_start_box_w = 0; st->drag_start_box_h = 0;
            set_cursor_name(st, "crosshair");
        }
        queue_redraw(st);
    }
}

static void on_released(GtkGestureClick *gest, int n_press, double x, double y, gpointer data) {
    (void)gest; (void)n_press; (void)x; (void)y;
    shot_app_t *st = data;
    if (st->drawing_stroke) {
        st->drawing_stroke = false;
        queue_redraw(st);
        return;
    }
    if (st->selecting_text) {
        st->selecting_text = false;
        queue_redraw(st);
        return;
    }
    if (st->dragging) {
        st->dragging = false;
        st->active_handle = HANDLE_NONE;
        normalize_selection(st);
        st->has_selection = (st->sel_w >= 10.0 && st->sel_h >= 10.0);
        if (!st->has_selection) { st->sel_w = 0; st->sel_h = 0; }
        queue_redraw(st);
    }
}

static gboolean on_scroll(GtkEventControllerScroll *ctrl, double dx, double dy, gpointer data) {
    (void)ctrl; (void)dx;
    shot_app_t *st = data;
    if (st->lang_menu_open && st->lang_menu_max_scroll > 0.5 &&
        st->cur_x >= st->lang_menu_x && st->cur_x <= st->lang_menu_x + st->lang_menu_w &&
        st->cur_y >= st->lang_menu_y && st->cur_y <= st->lang_menu_y + st->lang_menu_h) {
        st->lang_menu_scroll_y = clamp_double(st->lang_menu_scroll_y + dy * 28.0, 0.0, st->lang_menu_max_scroll);
        queue_redraw(st);
        return TRUE;
    }
    if (st->tr_visible && st->tr_max_scroll > 0.5 &&
        st->cur_x >= st->tr_x && st->cur_x <= st->tr_x + st->tr_w &&
        st->cur_y >= st->tr_y && st->cur_y <= st->tr_y + st->tr_h) {
        st->tr_scroll_y = clamp_double(st->tr_scroll_y + dy * 28.0, 0.0, st->tr_max_scroll);
        queue_redraw(st);
        return TRUE;
    }
    if (st->mode == SHOT_MODE_STILL && st->draw_mode) {
        st->brush_size = clamp_double(st->brush_size - dy * 1.5, 2.0, 28.0);
        queue_redraw(st);
        return TRUE;
    }
    return FALSE;
}

static gboolean on_key_pressed(GtkEventControllerKey *ctrl, guint keyval, guint keycode,
                               GdkModifierType state, gpointer data) {
    (void)ctrl; (void)keycode;
    shot_app_t *st = data;
    bool mod_ctrl = (state & GDK_CONTROL_MASK) != 0;

    if (mod_ctrl && (keyval == GDK_KEY_z || keyval == GDK_KEY_Z)) {
        undo_last_stroke(st);
        queue_redraw(st);
        return TRUE;
    }
    if (mod_ctrl && (keyval == GDK_KEY_c || keyval == GDK_KEY_C)) {
        if (st->ocr_done && (st->ocr_word_count > 0 || st->ocr_fallback_text[0])) {
            copy_current_ocr(st);
        } else if (st->tr_visible && st->tr_result_text[0]) {
            pthread_mutex_lock(&st->ocr_lock);
            char *cp = strdup(st->tr_result_text);
            pthread_mutex_unlock(&st->ocr_lock);
            if (cp) { copy_text_to_clipboard(st, cp, 2); free(cp); queue_redraw(st); }
        }
        return TRUE;
    }
    if (mod_ctrl && (keyval == GDK_KEY_a || keyval == GDK_KEY_A)) {
        if (st->ocr_done && st->ocr_word_count > 0) {
            st->sel_word_anchor = 0; st->sel_word_end = st->ocr_word_count - 1;
            queue_redraw(st);
        }
        return TRUE;
    }
    if (keyval == GDK_KEY_Escape) {
        if (st->lang_menu_open) { st->lang_menu_open = false; queue_redraw(st); return TRUE; }
        if (st->tr_visible) { st->tr_visible = false; queue_redraw(st); return TRUE; }
        if (st->window) gtk_window_close(GTK_WINDOW(st->window));
        return TRUE;
    }
    if (keyval == GDK_KEY_Return || keyval == GDK_KEY_KP_Enter || keyval == GDK_KEY_space) {
        perform_action(st);
        return TRUE;
    }
    if (st->mode == SHOT_MODE_STILL && (keyval == GDK_KEY_t || keyval == GDK_KEY_T)) {
        start_ocr(st, false); queue_redraw(st); return TRUE;
    }
    if (st->mode == SHOT_MODE_STILL && (keyval == GDK_KEY_y || keyval == GDK_KEY_Y || keyval == GDK_KEY_g || keyval == GDK_KEY_G)) {
        start_translate(st, true); queue_redraw(st); return TRUE;
    }
    if (st->mode == SHOT_MODE_STILL && st->draw_mode && !mod_ctrl && (keyval == GDK_KEY_a || keyval == GDK_KEY_A)) {
        st->draw_tool = (st->draw_tool == 1) ? 0 : 1; queue_redraw(st); return TRUE;
    }
    if (st->mode == SHOT_MODE_STILL && (keyval == GDK_KEY_b || keyval == GDK_KEY_B || keyval == GDK_KEY_d || keyval == GDK_KEY_D)) {
        st->draw_mode = !st->draw_mode; queue_redraw(st); return TRUE;
    }
    if (st->mode == SHOT_MODE_STILL && !mod_ctrl && (keyval == GDK_KEY_c || keyval == GDK_KEY_C)) {
        st->show_cursor = !st->show_cursor; queue_redraw(st); return TRUE;
    }
    if (st->mode == SHOT_MODE_STILL && st->draw_mode && keyval == GDK_KEY_bracketleft) {
        st->brush_size = clamp_double(st->brush_size - 2.0, 2.0, 28.0); queue_redraw(st); return TRUE;
    }
    if (st->mode == SHOT_MODE_STILL && st->draw_mode && keyval == GDK_KEY_bracketright) {
        st->brush_size = clamp_double(st->brush_size + 2.0, 2.0, 28.0); queue_redraw(st); return TRUE;
    }
    if (keyval == GDK_KEY_1) { st->mode = SHOT_MODE_STILL; queue_redraw(st); return TRUE; }
    if (keyval == GDK_KEY_2) { reset_ocr_state(st); st->mode = SHOT_MODE_VIDEO; queue_redraw(st); return TRUE; }
    if (st->mode == SHOT_MODE_VIDEO && (keyval == GDK_KEY_m || keyval == GDK_KEY_a)) {
        st->record_mic = !st->record_mic; queue_redraw(st); return TRUE;
    }
    if (st->mode == SHOT_MODE_VIDEO && keyval == GDK_KEY_s) {
        st->record_sys_audio = !st->record_sys_audio; queue_redraw(st); return TRUE;
    }
    return TRUE;
}

static void on_activate(GtkApplication *app, gpointer data) {
    shot_app_t *st = data;
    st->app = app;

    GtkWidget *win = gtk_application_window_new(app);
    st->window = win;
    gtk_window_set_title(GTK_WINDOW(win), "AuraDE Screenshot");
    gtk_window_set_decorated(GTK_WINDOW(win), FALSE);

    if (gtk_layer_is_supported()) {
        gtk_layer_init_for_window(GTK_WINDOW(win));
        gtk_layer_set_layer(GTK_WINDOW(win), GTK_LAYER_SHELL_LAYER_OVERLAY);
        gtk_layer_set_namespace(GTK_WINDOW(win), "aurade-screenshot");
        gtk_layer_set_exclusive_zone(GTK_WINDOW(win), -1);
        gtk_layer_set_keyboard_mode(GTK_WINDOW(win), GTK_LAYER_SHELL_KEYBOARD_MODE_EXCLUSIVE);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_TOP, TRUE);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_BOTTOM, TRUE);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_LEFT, TRUE);
        gtk_layer_set_anchor(GTK_WINDOW(win), GTK_LAYER_SHELL_EDGE_RIGHT, TRUE);
    } else {
        if (st->freeze_w > 0 && st->freeze_h > 0) {
            gtk_window_set_default_size(GTK_WINDOW(win), st->freeze_w, st->freeze_h);
        }
        gtk_window_fullscreen(GTK_WINDOW(win));
    }

    GtkWidget *darea = gtk_drawing_area_new();
    st->darea = darea;
    gtk_widget_set_hexpand(darea, TRUE);
    gtk_widget_set_vexpand(darea, TRUE);
    gtk_drawing_area_set_draw_func(GTK_DRAWING_AREA(darea), on_draw, st, NULL);

    GtkEventController *motion = gtk_event_controller_motion_new();
    g_signal_connect(motion, "motion", G_CALLBACK(on_motion), st);
    gtk_widget_add_controller(darea, motion);

    GtkGesture *click = gtk_gesture_click_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
    g_signal_connect(click, "pressed", G_CALLBACK(on_pressed), st);
    g_signal_connect(click, "released", G_CALLBACK(on_released), st);
    gtk_widget_add_controller(darea, GTK_EVENT_CONTROLLER(click));

    GtkEventController *scroll = gtk_event_controller_scroll_new(GTK_EVENT_CONTROLLER_SCROLL_VERTICAL);
    g_signal_connect(scroll, "scroll", G_CALLBACK(on_scroll), st);
    gtk_widget_add_controller(darea, scroll);

    GtkEventController *key = gtk_event_controller_key_new();
    g_signal_connect(key, "key-pressed", G_CALLBACK(on_key_pressed), st);
    gtk_widget_add_controller(win, key);

    gtk_window_set_child(GTK_WINDOW(win), darea);
    set_cursor_name(st, "crosshair");
    gtk_window_present(GTK_WINDOW(win));
}

static bool ppm_read_token(FILE *fp, char *buf, size_t cap) {
    int c;
    size_t n = 0;
    while ((c = fgetc(fp)) != EOF) {
        if (c == '#') {
            while ((c = fgetc(fp)) != EOF && c != '\n') {}
            continue;
        }
        if (c != ' ' && c != '\n' && c != '\r' && c != '\t') break;
    }
    if (c == EOF) return false;
    do {
        if (n + 1 < cap) buf[n++] = (char)c;
        c = fgetc(fp);
    } while (c != EOF && c != ' ' && c != '\n' && c != '\r' && c != '\t');
    buf[n] = '\0';
    return n > 0;
}

static cairo_surface_t *capture_freeze_surface_ppm(bool include_cursor) {
    FILE *fp = popen(include_cursor ? "grim -c -t ppm - 2>/dev/null" : "grim -t ppm - 2>/dev/null", "r");
    if (!fp) return NULL;

    char magic[16] = {0}, w_s[32] = {0}, h_s[32] = {0}, max_s[32] = {0};
    if (!ppm_read_token(fp, magic, sizeof(magic)) || strcmp(magic, "P6") != 0 ||
        !ppm_read_token(fp, w_s, sizeof(w_s)) ||
        !ppm_read_token(fp, h_s, sizeof(h_s)) ||
        !ppm_read_token(fp, max_s, sizeof(max_s))) {
        pclose(fp);
        return NULL;
    }

    int w = atoi(w_s);
    int h = atoi(h_s);
    int maxv = atoi(max_s);
    if (w <= 0 || h <= 0 || w > 16384 || h > 16384 || maxv != 255) {
        pclose(fp);
        return NULL;
    }

    size_t row_rgb = (size_t)w * 3;
    uint8_t *rgb = malloc(row_rgb);
    cairo_surface_t *surf = cairo_image_surface_create(CAIRO_FORMAT_RGB24, w, h);
    if (!rgb || !surf || cairo_surface_status(surf) != CAIRO_STATUS_SUCCESS) {
        free(rgb);
        if (surf) cairo_surface_destroy(surf);
        pclose(fp);
        return NULL;
    }

    cairo_surface_flush(surf);
    uint8_t *dst_base = cairo_image_surface_get_data(surf);
    int stride = cairo_image_surface_get_stride(surf);
    bool ok = true;
    for (int y = 0; y < h; y++) {
        if (fread(rgb, 1, row_rgb, fp) != row_rgb) {
            ok = false;
            break;
        }
        uint32_t *dst = (uint32_t *)(dst_base + (size_t)y * (size_t)stride);
        const uint8_t *src = rgb;
        for (int x = 0; x < w; x++) {
            dst[x] = ((uint32_t)src[0] << 16) | ((uint32_t)src[1] << 8) | (uint32_t)src[2];
            src += 3;
        }
    }
    free(rgb);
    pclose(fp);

    if (!ok) {
        cairo_surface_destroy(surf);
        return NULL;
    }
    cairo_surface_mark_dirty(surf);
    return surf;
}

int main(int argc, char **argv) {
    bool arg_video = false;
    bool arg_full = false;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--video") == 0 || strcmp(argv[i], "-v") == 0) arg_video = true;
        else if (strcmp(argv[i], "--full") == 0 || strcmp(argv[i], "-f") == 0) arg_full = true;
    }

    if (arg_full) {
        const char *home = getenv("HOME");
        if (!home || !*home) home = "/tmp";
        char cmd[1024];
        snprintf(cmd, sizeof(cmd),
                 "d='%s/Pictures/Screenshots'; mkdir -p \"$d\"; "
                 "f=\"$d/Screenshot_$(date '+%%Y-%%m-%%d_%%H-%%M-%%S')-$$.png\"; "
                 "grim \"$f\" && (wl-copy --type image/png < \"$f\" 2>/dev/null || true) && "
                 "(notify-send -a 'Screenshot' -i \"$f\" 'Screenshot Saved' \"$f\" 2>/dev/null || true)",
                 home);
        return system(cmd) == 0 ? 0 : 1;
    }

    int lock_fd = open(SHOT_LOCK_PATH, O_CREAT | O_RDWR, 0600);
    if (lock_fd >= 0 && flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        close(lock_fd);
        return 0;
    }

    shot_app_t st = {0};
    st.mode = arg_video ? SHOT_MODE_VIDEO : SHOT_MODE_STILL;
    st.target = SHOT_TARGET_SELECTION;
    st.record_mic = true;
    st.sel_word_anchor = -1;
    st.sel_word_end = -1;
    st.hover_word_idx = -1;
    st.hover_lang_row = -1;
    st.brush_size = 5.0;
    st.brush_color_idx = 0;
    langs_load_prefs(&st);
    load_aurade_glass_prefs(&st);
    pthread_mutex_init(&st.ocr_lock, NULL);

    // Freeze desktop BEFORE mapping the overlay window via raw PPM pipe (both without and with cursor).
    st.freeze_surf = capture_freeze_surface_ppm(false);
    st.freeze_surf_cursor = capture_freeze_surface_ppm(true);
    if (st.freeze_surf && cairo_surface_status(st.freeze_surf) == CAIRO_STATUS_SUCCESS) {
        st.freeze_w = cairo_image_surface_get_width(st.freeze_surf);
        st.freeze_h = cairo_image_surface_get_height(st.freeze_surf);
    } else {
        if (st.freeze_surf) cairo_surface_destroy(st.freeze_surf);
        st.freeze_surf = NULL;
    }
    if (st.freeze_surf_cursor && cairo_surface_status(st.freeze_surf_cursor) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(st.freeze_surf_cursor);
        st.freeze_surf_cursor = NULL;
    }

    GtkApplication *app = gtk_application_new("org.aurade.Screenshot", G_APPLICATION_NON_UNIQUE);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), &st);
    int status = g_application_run(G_APPLICATION(app), 0, NULL);
    g_object_unref(app);

    if (st.feedback_timer_id) g_source_remove(st.feedback_timer_id);
    free_all_strokes(&st);
    if (st.freeze_surf) cairo_surface_destroy(st.freeze_surf);
    if (st.freeze_surf_cursor) cairo_surface_destroy(st.freeze_surf_cursor);
    pthread_mutex_destroy(&st.ocr_lock);
    if (lock_fd >= 0) { flock(lock_fd, LOCK_UN); close(lock_fd); }
    return status;
}
