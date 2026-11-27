#include "launchpad.h"
#include "dock.h"
#include "wallpaper.h"
#include "topbar.h"
#include "../util/apps.h"
#include <cairo.h>
#include <pango/pangocairo.h>
#include <json-c/json.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <ctype.h>
#include <dirent.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define LP_FONT              "Inter, SF Pro Display, Noto Sans, sans-serif"
#define LP_WIN_RADIUS        26.0
#define LP_FOLDER_RADIUS     22.0
#define LP_DRAG_THRESHOLD    8.0

static uint64_t lp_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static double ease_out_cubic(double t) {
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0;
    double inv = 1.0 - t;
    return 1.0 - inv * inv * inv;
}

static bool lp_is_window_mode(const aurade_launchpad_t *lp) {
    if (!lp || !lp->server) return true;
    return strcmp(lp->server->config.launchpad_style, "fullscreen") != 0;
}

static bool lp_is_dark(const aurade_launchpad_t *lp) {
    if (!lp || !lp->server) return true;
    return lp->server->config.dark_mode;
}

/* ---- Layout Geometry ---------------------------------------------- */

typedef struct {
    bool window_mode;
    double win_x, win_y, win_w, win_h;
    double search_x, search_y, search_w, search_h;
    double clear_x, clear_y, clear_r;
    double theme_x, theme_y, theme_w, theme_h;
    double grid_x, grid_y, grid_w, grid_h;
    int cols, rows, per_page;
    double cell_w, cell_h, icon_sz;
    double dots_y;
    // Search results layout
    bool has_calc;
    char calc_result[64];
    double calc_y, calc_h;
    double apps_y, apps_h;
    double files_y, files_row_h;
    int max_search_apps;
    int max_search_files;
} lp_geom_t;

typedef struct {
    const char *p;
    bool err;
    bool has_op;
} lp_math_parser_t;

static void lp_math_skip_ws(lp_math_parser_t *mp) {
    while (*mp->p == ' ' || *mp->p == '\t') mp->p++;
}

static double lp_math_parse_expr(lp_math_parser_t *mp);

static double lp_math_parse_primary(lp_math_parser_t *mp) {
    lp_math_skip_ws(mp);
    if (*mp->p == '(') {
        mp->p++;
        mp->has_op = true;
        double v = lp_math_parse_expr(mp);
        lp_math_skip_ws(mp);
        if (*mp->p == ')') mp->p++;
        else mp->err = true;
        return v;
    }
    if (isalpha((unsigned char)*mp->p)) {
        char id[16] = {0};
        size_t len = 0;
        while (isalpha((unsigned char)*mp->p) && len + 1 < sizeof(id)) {
            id[len++] = (char)tolower((unsigned char)*mp->p++);
        }
        if (strcmp(id, "pi") == 0) { mp->has_op = true; return M_PI; }
        if (strcmp(id, "e") == 0)  { mp->has_op = true; return M_E; }
        lp_math_skip_ws(mp);
        if (*mp->p != '(') { mp->err = true; return 0.0; }
        mp->p++;
        mp->has_op = true;
        double arg = lp_math_parse_expr(mp);
        lp_math_skip_ws(mp);
        if (*mp->p == ')') mp->p++;
        else { mp->err = true; return 0.0; }
        if (strcmp(id, "sqrt") == 0) { if (arg < 0.0) { mp->err = true; return 0.0; } return sqrt(arg); }
        if (strcmp(id, "abs") == 0)  return fabs(arg);
        if (strcmp(id, "sin") == 0)  return sin(arg);
        if (strcmp(id, "cos") == 0)  return cos(arg);
        if (strcmp(id, "tan") == 0)  return tan(arg);
        if (strcmp(id, "log") == 0)  { if (arg <= 0.0) { mp->err = true; return 0.0; } return log10(arg); }
        if (strcmp(id, "ln") == 0)   { if (arg <= 0.0) { mp->err = true; return 0.0; } return log(arg); }
        if (strcmp(id, "exp") == 0)  return exp(arg);
        mp->err = true;
        return 0.0;
    }
    if (isdigit((unsigned char)*mp->p) || *mp->p == '.' || *mp->p == ',') {
        char num[64];
        size_t n = 0;
        bool seen_dot = false;
        while ((isdigit((unsigned char)*mp->p) || *mp->p == '.' || *mp->p == ',') && n + 1 < sizeof(num)) {
            char c = *mp->p++;
            if (c == ',') c = '.';
            if (c == '.') {
                if (seen_dot) { mp->err = true; return 0.0; }
                seen_dot = true;
            }
            num[n++] = c;
        }
        num[n] = '\0';
        char *end = NULL;
        double v = strtod(num, &end);
        if (end == num) mp->err = true;
        return v;
    }
    mp->err = true;
    return 0.0;
}

static double lp_math_parse_unary(lp_math_parser_t *mp) {
    lp_math_skip_ws(mp);
    if (*mp->p == '+') { mp->p++; return lp_math_parse_unary(mp); }
    if (*mp->p == '-') { mp->p++; return -lp_math_parse_unary(mp); }
    return lp_math_parse_primary(mp);
}

static double lp_math_parse_pow(lp_math_parser_t *mp) {
    double base = lp_math_parse_unary(mp);
    lp_math_skip_ws(mp);
    if (*mp->p == '^') {
        mp->p++;
        mp->has_op = true;
        double exp_v = lp_math_parse_pow(mp);
        return pow(base, exp_v);
    }
    return base;
}

static double lp_math_parse_term(lp_math_parser_t *mp) {
    double v = lp_math_parse_pow(mp);
    while (!mp->err) {
        lp_math_skip_ws(mp);
        char op = *mp->p;
        if (op == '*' || op == '/' || op == '%') {
            mp->p++;
            mp->has_op = true;
            double r = lp_math_parse_pow(mp);
            if (op == '*') v *= r;
            else if (op == '/') {
                if (r == 0.0) { mp->err = true; return 0.0; }
                v /= r;
            } else {
                if (r == 0.0) { mp->err = true; return 0.0; }
                v = fmod(v, r);
            }
        } else {
            break;
        }
    }
    return v;
}

static double lp_math_parse_expr(lp_math_parser_t *mp) {
    double v = lp_math_parse_term(mp);
    while (!mp->err) {
        lp_math_skip_ws(mp);
        char op = *mp->p;
        if (op == '+' || op == '-') {
            mp->p++;
            mp->has_op = true;
            double r = lp_math_parse_term(mp);
            v = (op == '+') ? (v + r) : (v - r);
        } else {
            break;
        }
    }
    return v;
}

static bool lp_eval_math(const char *expr, char *out, size_t out_sz) {
    if (!expr || !*expr || !out || out_sz == 0) return false;
    lp_math_parser_t mp = { .p = expr, .err = false, .has_op = false };
    double val = lp_math_parse_expr(&mp);
    lp_math_skip_ws(&mp);
    if (*mp.p == '=') { mp.p++; lp_math_skip_ws(&mp); }
    if (mp.err || !mp.has_op || *mp.p != '\0' || !isfinite(val)) return false;
    if (fabs(val) < 1e-12) val = 0.0;
    snprintf(out, out_sz, "%.10g", val);
    return true;
}

void server_close_overlay(aurade_server_t *server);

static inline void lp_request_close(aurade_launchpad_t *lp) {
    if (!lp) return;
    if (lp->server) {
        server_close_overlay(lp->server);
    } else {
        launchpad_end(lp, false);
    }
}

static void lp_compute_geom(const aurade_launchpad_t *lp, lp_geom_t *g) {
    memset(g, 0, sizeof(*g));
    int sw = lp->screen_width > 0 ? lp->screen_width : 1920;
    int sh = lp->screen_height > 0 ? lp->screen_height : 1080;
    g->window_mode = lp_is_window_mode(lp);

    if (g->window_mode) {
        double top_res = TOPBAR_HEIGHT + 16.0;
        double bot_res = 104.0;
        double avail_h = sh - top_res - bot_res;
        g->win_w = fmin(880.0, sw - 72.0);
        g->win_h = fmin(580.0, avail_h);
        if (g->win_w < 520.0) g->win_w = sw - 24.0;
        if (g->win_h < 380.0) g->win_h = fmax(320.0, sh - 120.0);
        g->win_x = floor((sw - g->win_w) * 0.5);
        g->win_y = floor(top_res + (avail_h - g->win_h) * 0.5);
        if (g->win_y < top_res) g->win_y = top_res;

        g->search_h = 36.0;
        g->search_x = g->win_x + 22.0;
        g->search_y = g->win_y + 17.0;
        g->search_w = g->win_w - 44.0;

        g->clear_r = 9.0;
        g->clear_x = g->search_x + g->search_w - 18.0;
        g->clear_y = g->search_y + g->search_h * 0.5;

        g->grid_x = g->win_x + 24.0;
        g->grid_y = g->search_y + g->search_h + 22.0;
        g->grid_w = g->win_w - 48.0;
        g->grid_h = g->win_h - (g->grid_y - g->win_y) - 42.0;
        g->cols = 6;
        g->rows = 4;
        g->icon_sz = g->grid_h < 420.0 ? 48.0 : 54.0;
        g->dots_y = g->win_y + g->win_h - 20.0;

        g->apps_y = g->grid_y + 22.0;
        g->apps_h = 180.0;
        g->files_y = g->apps_y + g->apps_h + 24.0;
        g->files_row_h = 34.0;
        g->max_search_apps = 12;
        g->max_search_files = (int)((g->win_y + g->win_h - 18.0 - g->files_y) / g->files_row_h);
        if (g->max_search_files < 3) g->max_search_files = 3;
        if (g->max_search_files > LAUNCHPAD_MAX_FILE_RESULTS) g->max_search_files = LAUNCHPAD_MAX_FILE_RESULTS;
    } else {
        g->win_x = 0.0;
        g->win_y = 0.0;
        g->win_w = sw;
        g->win_h = sh;

        g->search_w = fmin(420.0, sw * 0.40);
        g->search_h = 40.0;
        g->search_x = (sw - g->search_w) * 0.5;
        g->search_y = 44.0;

        g->clear_r = 9.0;
        g->clear_x = g->search_x + g->search_w - 18.0;
        g->clear_y = g->search_y + g->search_h * 0.5;

        double pad_x = fmax(80.0, sw * 0.09);
        g->grid_x = pad_x;
        g->grid_y = 104.0;
        g->grid_w = sw - 2.0 * pad_x;
        g->grid_h = sh - g->grid_y - 134.0;
        g->cols = 7;
        g->rows = 5;
        g->icon_sz = (sh < 820) ? 58.0 : 68.0;
        g->dots_y = sh - 114.0;

        g->apps_y = 126.0;
        g->apps_h = 220.0;
        g->files_y = g->apps_y + g->apps_h + 30.0;
        g->files_row_h = 38.0;
        g->max_search_apps = 14;
        g->max_search_files = (int)((sh - 110.0 - g->files_y) / g->files_row_h);
        if (g->max_search_files < 4) g->max_search_files = 4;
        if (g->max_search_files > LAUNCHPAD_MAX_FILE_RESULTS) g->max_search_files = LAUNCHPAD_MAX_FILE_RESULTS;
    }

    if (lp->search_query[0] && lp_eval_math(lp->search_query, g->calc_result, sizeof(g->calc_result))) {
        g->has_calc = true;
        g->calc_y = g->grid_y + 20.0;
        g->calc_h = 54.0;
        if (g->window_mode) {
            g->apps_y = g->calc_y + g->calc_h + 34.0;
            g->apps_h = 96.0;
            g->max_search_apps = g->cols;
            g->files_y = g->apps_y + g->apps_h + 24.0;
            g->max_search_files = (int)((g->win_y + g->win_h - 18.0 - g->files_y) / g->files_row_h);
            if (g->max_search_files < 2) g->max_search_files = 2;
        } else {
            g->apps_y = g->calc_y + g->calc_h + 38.0;
            g->apps_h = 110.0;
            g->max_search_apps = g->cols;
            g->files_y = g->apps_y + g->apps_h + 28.0;
            g->max_search_files = (int)((sh - 110.0 - g->files_y) / g->files_row_h);
            if (g->max_search_files < 3) g->max_search_files = 3;
        }
        if (g->max_search_files > LAUNCHPAD_MAX_FILE_RESULTS) g->max_search_files = LAUNCHPAD_MAX_FILE_RESULTS;
    }

    g->per_page = g->cols * g->rows;
    g->cell_w = g->grid_w / g->cols;
    g->cell_h = g->grid_h / g->rows;
}

typedef struct {
    double win_x, win_y, win_w, win_h;
    double title_y;
    double grid_x, grid_y, grid_w, grid_h;
    int cols;
    double cell_w, cell_h, icon_sz;
    int content_rows;
    double max_scroll;
} lp_folder_geom_t;

static void lp_folder_compute_geom(const aurade_launchpad_t *lp, const lp_folder_t *f, lp_folder_geom_t *fg) {
    memset(fg, 0, sizeof(*fg));
    int sw = lp->screen_width > 0 ? lp->screen_width : 1920;
    int sh = lp->screen_height > 0 ? lp->screen_height : 1080;

    fg->cols = 4;
    fg->win_w = fmin(580.0, sw - 48.0);
    fg->win_h = fmin(440.0, sh - 120.0);
    fg->win_x = (sw - fg->win_w) * 0.5;
    fg->win_y = (sh - fg->win_h) * 0.5;
    fg->title_y = fg->win_y + 18.0;

    fg->grid_x = fg->win_x + 24.0;
    fg->grid_y = fg->win_y + 62.0;
    fg->grid_w = fg->win_w - 48.0;
    fg->grid_h = fg->win_h - 82.0;
    fg->cell_w = fg->grid_w / fg->cols;
    fg->cell_h = 112.0;
    fg->icon_sz = 58.0;

    int count = f ? f->app_count : 0;
    fg->content_rows = (count + fg->cols - 1) / fg->cols;
    if (fg->content_rows < 1) fg->content_rows = 1;
    double total_h = fg->content_rows * fg->cell_h;
    fg->max_scroll = (total_h > fg->grid_h) ? (total_h - fg->grid_h) : 0.0;
}

/* ---- Background File Search --------------------------------------- */

static bool str_contains_ci(const char *hay, const char *needle) {
    if (!hay || !needle || !*needle) return true;
    return strcasestr(hay, needle) != NULL;
}

typedef struct {
    aurade_launchpad_t *lp;
    char query[64];
    uint64_t seq;
} file_search_job_t;

static void search_dir_recursive(const char *dir, const char *home, const char *query,
                                 int depth, lp_file_result_t *out, int *count, int max_out) {
    if (depth > 3 || *count >= max_out) return;
    DIR *d = opendir(dir);
    if (!d) return;

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && *count < max_out) {
        if (ent->d_name[0] == '.') continue;
        if (strcmp(ent->d_name, "node_modules") == 0 ||
            strcmp(ent->d_name, "__pycache__") == 0 ||
            strcmp(ent->d_name, "target") == 0) {
            continue;
        }

        char full[512];
        snprintf(full, sizeof(full), "%s/%s", dir, ent->d_name);
        struct stat st;
        if (lstat(full, &st) != 0) continue;
        bool is_dir = S_ISDIR(st.st_mode);

        if (str_contains_ci(ent->d_name, query)) {
            lp_file_result_t *res = &out[*count];
            snprintf(res->name, sizeof(res->name), "%s", ent->d_name);
            snprintf(res->full_path, sizeof(res->full_path), "%s", full);
            size_t hl = home ? strlen(home) : 0;
            if (home && hl > 0 && strncmp(full, home, hl) == 0) {
                snprintf(res->display_path, sizeof(res->display_path), "~%s", full + hl);
            } else {
                snprintf(res->display_path, sizeof(res->display_path), "%s", full);
            }
            res->is_dir = is_dir;
            (*count)++;
        }

        if (is_dir && *count < max_out) {
            search_dir_recursive(full, home, query, depth + 1, out, count, max_out);
        }
    }
    closedir(d);
}

static void *file_search_thread(void *arg) {
    file_search_job_t *job = arg;
    lp_file_result_t found[LAUNCHPAD_MAX_FILE_RESULTS];
    int count = 0;

    const char *home = getenv("HOME");
    if (home && *home && job->query[0]) {
        static const char *SUBDIRS[] = {
            "Desktop", "Documents", "Downloads", "Pictures", "Music", "Videos", NULL
        };
        for (int i = 0; SUBDIRS[i] && count < LAUNCHPAD_MAX_FILE_RESULTS; i++) {
            char sub[512];
            snprintf(sub, sizeof(sub), "%s/%s", home, SUBDIRS[i]);
            search_dir_recursive(sub, home, job->query, 0, found, &count, LAUNCHPAD_MAX_FILE_RESULTS);
        }
    }

    pthread_mutex_lock(&job->lp->file_lock);
    if (job->seq == job->lp->file_search_seq) {
        job->lp->file_count = count;
        for (int i = 0; i < count; i++) job->lp->file_results[i] = found[i];
        job->lp->needs_render = true;
    }
    pthread_mutex_unlock(&job->lp->file_lock);

    if (job->lp->server) schedule_all_outputs(job->lp->server);
    free(job);
    return NULL;
}

static void trigger_file_search(aurade_launchpad_t *lp) {
    pthread_mutex_lock(&lp->file_lock);
    lp->file_search_seq++;
    uint64_t seq = lp->file_search_seq;
    if (!lp->search_query[0]) {
        lp->file_count = 0;
        pthread_mutex_unlock(&lp->file_lock);
        return;
    }
    pthread_mutex_unlock(&lp->file_lock);

    file_search_job_t *job = calloc(1, sizeof(*job));
    if (!job) return;
    job->lp = lp;
    job->seq = seq;
    snprintf(job->query, sizeof(job->query), "%s", lp->search_query);

    pthread_t th;
    if (pthread_create(&th, NULL, file_search_thread, job) == 0) {
        pthread_detach(th);
    } else {
        free(job);
    }
}

/* ---- Text & Icon Drawing Helpers ---------------------------------- */

static void lp_draw_text(cairo_t *cr, const char *text, double size_px, bool bold,
                         double r, double g, double b, double a,
                         double x, double y, double max_w, PangoAlignment align, bool shadow) {
    if (!text) text = "";
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, LP_FONT);
    pango_font_description_set_weight(fd, bold ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_absolute_size(fd, size_px * PANGO_SCALE);
    pango_layout_set_font_description(layout, fd);
    pango_layout_set_text(layout, text, -1);
    if (max_w > 0) {
        pango_layout_set_width(layout, (int)(max_w * PANGO_SCALE));
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
        pango_layout_set_single_paragraph_mode(layout, TRUE);
    }
    pango_layout_set_alignment(layout, align);

    if (shadow) {
        cairo_save(cr);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.35 * a);
        cairo_move_to(cr, x, y + 1.0);
        pango_cairo_show_layout(cr, layout);
        cairo_new_path(cr);
        cairo_restore(cr);
    }

    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    cairo_new_path(cr);
    cairo_restore(cr);

    pango_font_description_free(fd);
    g_object_unref(layout);
}

static void lp_draw_app_icon(cairo_t *cr, desktop_app_t *app, double cx, double cy, double sz, double alpha) {
    if (app && app->icon_surface) {
        int iw = cairo_image_surface_get_width(app->icon_surface);
        int ih = cairo_image_surface_get_height(app->icon_surface);
        if (iw > 0 && ih > 0) {
            double sc = fmin(sz / iw, sz / ih);
            double dw = iw * sc;
            double dh = ih * sc;
            cairo_save(cr);
            cairo_translate(cr, cx - dw * 0.5, cy - dh * 0.5);
            cairo_scale(cr, sc, sc);
            cairo_set_source_surface(cr, app->icon_surface, 0, 0);
            cairo_paint_with_alpha(cr, alpha);
            cairo_restore(cr);
            return;
        }
    }

    // Fallback rounded app tile
    cairo_save(cr);
    draw_rounded_rect(cr, cx - sz * 0.5, cy - sz * 0.5, sz, sz, sz * 0.24);
    cairo_set_source_rgba(cr, 0.28, 0.56, 0.98, 0.88 * alpha);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1, 1, 1, 0.28 * alpha);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);
    cairo_restore(cr);

    char init[2] = { (app && app->name[0]) ? (char)toupper((unsigned char)app->name[0]) : 'A', '\0' };
    lp_draw_text(cr, init, sz * 0.44, true, 1, 1, 1, 0.96 * alpha,
                 cx - sz * 0.5, cy - sz * 0.26, sz, PANGO_ALIGN_CENTER, false);
}

static void lp_draw_folder_icon(cairo_t *cr, const lp_folder_t *f, double cx, double cy, double sz, bool dark, double alpha) {
    double x = cx - sz * 0.5;
    double y = cy - sz * 0.5;
    cairo_save(cr);
    draw_rounded_rect(cr, x, y, sz, sz, sz * 0.24);
    if (dark) cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.14 * alpha);
    else cairo_set_source_rgba(cr, 0.15, 0.18, 0.24, 0.12 * alpha);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, (dark ? 0.24 : 0.50) * alpha);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);
    cairo_restore(cr);

    if (!f) return;
    double pad = sz * 0.15;
    double gap = sz * 0.08;
    double mini = (sz - 2.0 * pad - gap) * 0.5;
    for (int i = 0; i < 4 && i < f->app_count; i++) {
        int col = i % 2;
        int row = i / 2;
        double mcx = x + pad + col * (mini + gap) + mini * 0.5;
        double mcy = y + pad + row * (mini + gap) + mini * 0.5;
        lp_draw_app_icon(cr, f->apps[i], mcx, mcy, mini, alpha);
    }
}

/* ---- Layout Persistence & Filtering ------------------------------- */

static desktop_app_t *find_app_by_name_or_exec(aurade_launchpad_t *lp, const char *name, const char *exec) {
    if (!lp || !lp->server || !lp->server->apps) return NULL;
    desktop_apps_t *apps = lp->server->apps;
    for (int i = 0; i < apps->count; i++) {
        if (exec && *exec && strcmp(apps->apps[i].exec, exec) == 0) return &apps->apps[i];
        if (name && *name && strcmp(apps->apps[i].name, name) == 0) return &apps->apps[i];
    }
    return NULL;
}

static void lp_layout_path(char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    snprintf(out, cap, "%s/.config/aurade/launchpad_layout.json", home);
}

static void lp_free_folders(aurade_launchpad_t *lp) {
    for (int i = 0; i < lp->item_count; i++) {
        if (lp->items[i].type == LP_ITEM_FOLDER && lp->items[i].folder) {
            if (lp->items[i].folder->preview_surface) {
                cairo_surface_destroy(lp->items[i].folder->preview_surface);
            }
            free(lp->items[i].folder);
            lp->items[i].folder = NULL;
        }
    }
    lp->item_count = 0;
}

void launchpad_load_layout(aurade_launchpad_t *lp) {
    if (!lp || !lp->server || !lp->server->apps) return;
    lp_free_folders(lp);

    desktop_apps_t *apps = lp->server->apps;
    bool *used = calloc((size_t)(apps->count > 0 ? apps->count : 1), sizeof(bool));

    char path[512];
    lp_layout_path(path, sizeof(path));
    struct json_object *root = json_object_from_file(path);
    if (root && json_object_is_type(root, json_type_array)) {
        int len = json_object_array_length(root);
        for (int i = 0; i < len && lp->item_count < LAUNCHPAD_MAX_ITEMS; i++) {
            struct json_object *obj = json_object_array_get_idx(root, i);
            if (!obj || !json_object_is_type(obj, json_type_object)) continue;
            struct json_object *vt = NULL;
            const char *type_s = json_object_object_get_ex(obj, "type", &vt) ? json_object_get_string(vt) : "";
            if (strcmp(type_s, "folder") == 0) {
                lp_folder_t *f = calloc(1, sizeof(*f));
                struct json_object *vn = NULL, *va = NULL;
                const char *fname = json_object_object_get_ex(obj, "name", &vn) ? json_object_get_string(vn) : "Folder";
                snprintf(f->name, sizeof(f->name), "%s", fname && *fname ? fname : "Folder");
                if (json_object_object_get_ex(obj, "apps", &va) && json_object_is_type(va, json_type_array)) {
                    int alen = json_object_array_length(va);
                    for (int j = 0; j < alen && f->app_count < LAUNCHPAD_MAX_FOLDER_ITEMS; j++) {
                        struct json_object *aobj = json_object_array_get_idx(va, j);
                        struct json_object *an = NULL, *ae = NULL;
                        const char *nm = json_object_object_get_ex(aobj, "name", &an) ? json_object_get_string(an) : "";
                        const char *ex = json_object_object_get_ex(aobj, "exec", &ae) ? json_object_get_string(ae) : "";
                        desktop_app_t *found = find_app_by_name_or_exec(lp, nm, ex);
                        if (found) {
                            int aidx = (int)(found - apps->apps);
                            if (aidx >= 0 && aidx < apps->count && !used[aidx]) {
                                used[aidx] = true;
                                f->apps[f->app_count++] = found;
                            }
                        }
                    }
                }
                if (f->app_count > 0) {
                    lp->items[lp->item_count++] = (lp_item_t){ .type = LP_ITEM_FOLDER, .folder = f };
                } else {
                    free(f);
                }
            } else {
                struct json_object *an = NULL, *ae = NULL;
                const char *nm = json_object_object_get_ex(obj, "name", &an) ? json_object_get_string(an) : "";
                const char *ex = json_object_object_get_ex(obj, "exec", &ae) ? json_object_get_string(ae) : "";
                desktop_app_t *found = find_app_by_name_or_exec(lp, nm, ex);
                if (found) {
                    int aidx = (int)(found - apps->apps);
                    if (aidx >= 0 && aidx < apps->count && !used[aidx]) {
                        used[aidx] = true;
                        lp->items[lp->item_count++] = (lp_item_t){ .type = LP_ITEM_APP, .app = found };
                    }
                }
            }
        }
    }
    if (root) json_object_put(root);

    // Append any newly installed apps not in saved layout
    for (int i = 0; i < apps->count && lp->item_count < LAUNCHPAD_MAX_ITEMS; i++) {
        if (!used[i]) {
            lp->items[lp->item_count++] = (lp_item_t){ .type = LP_ITEM_APP, .app = &apps->apps[i] };
        }
    }
    free(used);
}

void launchpad_save_layout(aurade_launchpad_t *lp) {
    if (!lp) return;
    char path[512];
    lp_layout_path(path, sizeof(path));

    struct json_object *arr = json_object_new_array();
    for (int i = 0; i < lp->item_count; i++) {
        struct json_object *obj = json_object_new_object();
        if (lp->items[i].type == LP_ITEM_FOLDER && lp->items[i].folder) {
            lp_folder_t *f = lp->items[i].folder;
            json_object_object_add(obj, "type", json_object_new_string("folder"));
            json_object_object_add(obj, "name", json_object_new_string(f->name));
            struct json_object *farr = json_object_new_array();
            for (int j = 0; j < f->app_count; j++) {
                struct json_object *a = json_object_new_object();
                json_object_object_add(a, "name", json_object_new_string(f->apps[j]->name));
                json_object_object_add(a, "exec", json_object_new_string(f->apps[j]->exec));
                json_object_array_add(farr, a);
            }
            json_object_object_add(obj, "apps", farr);
        } else if (lp->items[i].app) {
            json_object_object_add(obj, "type", json_object_new_string("app"));
            json_object_object_add(obj, "name", json_object_new_string(lp->items[i].app->name));
            json_object_object_add(obj, "exec", json_object_new_string(lp->items[i].app->exec));
        }
        json_object_array_add(arr, obj);
    }
    json_object_to_file_ext(path, arr, JSON_C_TO_STRING_PRETTY);
    json_object_put(arr);
}

static void lp_invalidate_page_cache(aurade_launchpad_t *lp) {
    if (!lp) return;
    for (int i = 0; i < 32; i++) {
        lp->page_cache_valid[i] = false;
    }
}

static void filter_items(aurade_launchpad_t *lp) {
    lp_invalidate_page_cache(lp);
    lp->filtered_count = 0;
    if (!lp->search_query[0]) {
        for (int i = 0; i < lp->item_count && lp->filtered_count < LAUNCHPAD_MAX_FILTERED; i++) {
            lp->filtered_items[lp->filtered_count++] = lp->items[i];
        }
    } else {
        for (int i = 0; i < lp->item_count && lp->filtered_count < LAUNCHPAD_MAX_FILTERED; i++) {
            if (lp->items[i].type == LP_ITEM_APP && lp->items[i].app) {
                if (str_contains_ci(lp->items[i].app->name, lp->search_query) ||
                    str_contains_ci(lp->items[i].app->exec, lp->search_query)) {
                    lp->filtered_items[lp->filtered_count++] = lp->items[i];
                }
            } else if (lp->items[i].type == LP_ITEM_FOLDER && lp->items[i].folder) {
                lp_folder_t *f = lp->items[i].folder;
                for (int j = 0; j < f->app_count && lp->filtered_count < LAUNCHPAD_MAX_FILTERED; j++) {
                    if (str_contains_ci(f->apps[j]->name, lp->search_query) ||
                        str_contains_ci(f->apps[j]->exec, lp->search_query)) {
                        lp->filtered_items[lp->filtered_count++] = (lp_item_t){
                            .type = LP_ITEM_APP, .app = f->apps[j]
                        };
                    }
                }
            }
        }
    }

    lp_geom_t g;
    lp_compute_geom(lp, &g);
    lp->total_pages = (lp->filtered_count + g.per_page - 1) / g.per_page;
    if (lp->total_pages < 1) lp->total_pages = 1;
    if (lp->current_page >= lp->total_pages) lp->current_page = lp->total_pages - 1;
    if (lp->current_page < 0) lp->current_page = 0;
    lp->target_page = lp->current_page;
    if (!lp->page_animating) lp->page_scroll = (double)lp->current_page;
}

/* ---- Scene Setup & Rendering -------------------------------------- */

static void launchpad_setup_scene(aurade_launchpad_t *lp) {
    if (!lp || !lp->server) return;
    int sw = lp->screen_width > 0 ? lp->screen_width : 1920;
    int sh = lp->screen_height > 0 ? lp->screen_height : 1080;

    if (!lp->tree) {
        lp->tree = wlr_scene_tree_create(lp->server->overlay_tree);
        wlr_scene_node_set_enabled(&lp->tree->node, false);
    }

    lp_geom_t g;
    lp_compute_geom(lp, &g);

    if (!lp->dim_rect) {
        float col[4] = { 0.0f, 0.0f, 0.0f, 0.30f };
        lp->dim_rect = wlr_scene_rect_create(lp->tree, sw, sh, col);
    }
    if (lp->dim_rect) {
        wlr_scene_rect_set_size(lp->dim_rect, sw, sh);
        wlr_scene_node_set_position(&lp->dim_rect->node, 0, 0);
        wlr_scene_node_set_enabled(&lp->dim_rect->node, g.window_mode);
    }

    struct wlr_buffer *bg_buf = (lp->server->wallpaper && lp->server->wallpaper->blurred_buffer)
                                ? &lp->server->wallpaper->blurred_buffer->base : NULL;
    bool use_bg = !g.window_mode && bg_buf != NULL && (lp->server->config.glass_launchpad.blur > 0.01);
    if (use_bg) {
        if (!lp->bg_scene_buffer) lp->bg_scene_buffer = wlr_scene_buffer_create(lp->tree, bg_buf);
        else wlr_scene_buffer_set_buffer(lp->bg_scene_buffer, bg_buf);
        if (lp->bg_scene_buffer) {
            wlr_scene_node_set_enabled(&lp->bg_scene_buffer->node, true);
            wlr_scene_buffer_set_dest_size(lp->bg_scene_buffer, sw, sh);
            wlr_scene_node_set_position(&lp->bg_scene_buffer->node, 0, 0);
        }
    } else if (lp->bg_scene_buffer) {
        wlr_scene_node_set_enabled(&lp->bg_scene_buffer->node, false);
    }

    if (!lp->win_blur_node) {
        lp->win_blur_node = wlr_scene_blur_create(lp->tree, (int)g.win_w, (int)g.win_h);
    }
    if (lp->win_blur_node) {
        if (g.window_mode) {
            wlr_scene_blur_set_size(lp->win_blur_node, (int)g.win_w, (int)g.win_h);
            wlr_scene_blur_set_corner_radius(lp->win_blur_node, (int)LP_WIN_RADIUS);
            wlr_scene_blur_set_liquid_glass(lp->win_blur_node, lp->server->config.liquid_glass);
            wlr_scene_node_set_position(&lp->win_blur_node->node, (int)g.win_x, (int)g.win_y);
            wlr_scene_node_set_enabled(&lp->win_blur_node->node, true);
        } else {
            wlr_scene_node_set_enabled(&lp->win_blur_node->node, false);
        }
    }

    int fg_w = g.window_mode ? ((int)ceil(g.win_w) + 32) : sw;
    int fg_h = g.window_mode ? ((int)ceil(g.win_h) + 32) : sh;
    int fg_x = g.window_mode ? ((int)floor(g.win_x) - 16) : 0;
    int fg_y = g.window_mode ? ((int)floor(g.win_y) - 16) : 0;

    struct wlr_buffer *fg_buf = lp->buffer ? &lp->buffer->base : NULL;
    if (!lp->fg_scene_buffer && fg_buf) {
        lp->fg_scene_buffer = wlr_scene_buffer_create(lp->tree, fg_buf);
    } else if (lp->fg_scene_buffer && fg_buf) {
        if (lp->buffer->size_changed) {
            wlr_scene_buffer_set_buffer(lp->fg_scene_buffer, NULL);
        }
        wlr_scene_buffer_set_buffer(lp->fg_scene_buffer, fg_buf);
    }
    if (lp->fg_scene_buffer) {
        wlr_scene_node_set_enabled(&lp->fg_scene_buffer->node, true);
        wlr_scene_buffer_set_dest_size(lp->fg_scene_buffer, fg_w, fg_h);
        wlr_scene_node_set_position(&lp->fg_scene_buffer->node, fg_x, fg_y);
    }

    if (!lp->folder_dim_rect) {
        float dcol[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        lp->folder_dim_rect = wlr_scene_rect_create(lp->tree, sw, sh, dcol);
        wlr_scene_node_set_enabled(&lp->folder_dim_rect->node, false);
    }
    if (!lp->folder_scene_buffer && lp->folder_buffer) {
        lp->folder_scene_buffer = wlr_scene_buffer_create(lp->tree, &lp->folder_buffer->base);
        wlr_scene_node_set_enabled(&lp->folder_scene_buffer->node, false);
    }
    if (lp->fg_scene_buffer) wlr_scene_node_raise_to_top(&lp->fg_scene_buffer->node);
    if (lp->folder_dim_rect) wlr_scene_node_raise_to_top(&lp->folder_dim_rect->node);
    if (lp->folder_scene_buffer) wlr_scene_node_raise_to_top(&lp->folder_scene_buffer->node);
}

static cairo_surface_t *lp_ensure_page_surface(aurade_launchpad_t *lp, int p, const lp_geom_t *g,
                                               bool dark, double tr, double tg, double tb) {
    if (p < 0 || p >= 32) return NULL;
    int cw = (int)ceil(g->grid_w) + 16;
    int ch = (int)ceil(g->grid_h) + 16;
    if (cw < 1) cw = 1;
    if (ch < 1) ch = 1;

    if (lp->page_cache_w != cw || lp->page_cache_h != ch ||
        lp->page_cache_window_mode != g->window_mode || lp->page_cache_dark != dark) {
        lp_invalidate_page_cache(lp);
        lp->page_cache_w = cw;
        lp->page_cache_h = ch;
        lp->page_cache_window_mode = g->window_mode;
        lp->page_cache_dark = dark;
    }

    if (lp->page_cache_valid[p] && lp->page_cache[p] &&
        cairo_image_surface_get_width(lp->page_cache[p]) == cw &&
        cairo_image_surface_get_height(lp->page_cache[p]) == ch) {
        return lp->page_cache[p];
    }

    if (!lp->page_cache[p] ||
        cairo_image_surface_get_width(lp->page_cache[p]) != cw ||
        cairo_image_surface_get_height(lp->page_cache[p]) != ch) {
        if (lp->page_cache[p]) cairo_surface_destroy(lp->page_cache[p]);
        lp->page_cache[p] = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, cw, ch);
    }

    cairo_t *pcr = cairo_create(lp->page_cache[p]);
    cairo_set_operator(pcr, CAIRO_OPERATOR_CLEAR);
    cairo_paint(pcr);
    cairo_set_operator(pcr, CAIRO_OPERATOR_OVER);
    cairo_translate(pcr, 8.0 - g->grid_x, 8.0 - g->grid_y);

    int start = p * g->per_page;
    int end = start + g->per_page;
    if (end > lp->filtered_count) end = lp->filtered_count;
    for (int idx = start; idx < end; idx++) {
        int local = idx - start;
        int row = local / g->cols;
        int col = local % g->cols;
        double cx = g->grid_x + (col + 0.5) * g->cell_w;
        double cy = g->grid_y + row * g->cell_h + g->cell_h * 0.42;
        double item_a = (lp->is_dragging && !lp->drag_from_folder && idx == lp->drag_source_idx) ? 0.16 : 1.0;
        if (lp->filtered_items[idx].type == LP_ITEM_FOLDER) {
            lp_draw_folder_icon(pcr, lp->filtered_items[idx].folder, cx, cy, g->icon_sz, dark, item_a);
            lp_draw_text(pcr, lp->filtered_items[idx].folder->name, 12.0, false, tr, tg, tb, 0.94 * item_a,
                         cx - g->cell_w * 0.46, cy + g->icon_sz * 0.5 + 10.0, g->cell_w * 0.92,
                         PANGO_ALIGN_CENTER, !g->window_mode);
        } else if (lp->filtered_items[idx].app) {
            lp_draw_app_icon(pcr, lp->filtered_items[idx].app, cx, cy, g->icon_sz, item_a);
            lp_draw_text(pcr, lp->filtered_items[idx].app->name, 12.0, false, tr, tg, tb, 0.94 * item_a,
                         cx - g->cell_w * 0.46, cy + g->icon_sz * 0.5 + 10.0, g->cell_w * 0.92,
                         PANGO_ALIGN_CENTER, !g->window_mode);
        }
    }
    cairo_destroy(pcr);
    lp->page_cache_valid[p] = true;
    return lp->page_cache[p];
}

void launchpad_render(aurade_launchpad_t *lp) {
    if (!lp || !lp->buffer || !lp->buffer->cr) return;
    lp->needs_render = false;
    int sw = lp->screen_width > 0 ? lp->screen_width : 1920;
    int sh = lp->screen_height > 0 ? lp->screen_height : 1080;

    lp_geom_t g;
    lp_compute_geom(lp, &g);
    int fg_w = g.window_mode ? ((int)ceil(g.win_w) + 32) : sw;
    int fg_h = g.window_mode ? ((int)ceil(g.win_h) + 32) : sh;
    double off_x = g.window_mode ? (floor(g.win_x) - 16.0) : 0.0;
    double off_y = g.window_mode ? (floor(g.win_y) - 16.0) : 0.0;

    if (lp->buffer->width != fg_w || lp->buffer->height != fg_h) {
        cairo_buffer_resize(lp->buffer, fg_w, fg_h);
    }

    bool dark = lp_is_dark(lp);

    // Text colors
    double tr = dark ? 1.0 : 0.10;
    double tg = dark ? 1.0 : 0.12;
    double tb = dark ? 1.0 : 0.16;

    cairo_t *cr = lp->buffer->cr;

    if (!lp->search_query[0]) {
        if (!lp->chrome_cache_valid || !lp->chrome_cache ||
            lp->chrome_cache_w != fg_w || lp->chrome_cache_h != fg_h ||
            lp->chrome_cache_window_mode != g.window_mode ||
            lp->chrome_cache_dark != dark ||
            lp->chrome_cache_hover_theme != lp->hover_theme_btn) {
            if (!lp->chrome_cache ||
                cairo_image_surface_get_width(lp->chrome_cache) != fg_w ||
                cairo_image_surface_get_height(lp->chrome_cache) != fg_h) {
                if (lp->chrome_cache) cairo_surface_destroy(lp->chrome_cache);
                lp->chrome_cache = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, fg_w, fg_h);
            }
            cairo_t *ccr = cairo_create(lp->chrome_cache);
            cairo_set_operator(ccr, CAIRO_OPERATOR_CLEAR);
            cairo_paint(ccr);
            cairo_set_operator(ccr, CAIRO_OPERATOR_OVER);
            cairo_translate(ccr, -off_x, -off_y);

            if (g.window_mode) {
                for (int s = 3; s >= 1; s--) {
                    draw_rounded_rect(ccr, g.win_x - s * 2.0, g.win_y - s + 4.0 * s,
                                      g.win_w + s * 4.0, g.win_h + s * 3.0, LP_WIN_RADIUS + s * 2.0);
                    cairo_set_source_rgba(ccr, 0, 0, 0, 0.11);
                    cairo_fill(ccr);
                }
                draw_rounded_rect(ccr, g.win_x, g.win_y, g.win_w, g.win_h, LP_WIN_RADIUS);
                cairo_pattern_t *pat = cairo_pattern_create_linear(g.win_x, g.win_y, g.win_x, g.win_y + g.win_h);
                if (dark) {
                    cairo_pattern_add_color_stop_rgba(pat, 0.0, 0.10, 0.11, 0.16, 0.72);
                    cairo_pattern_add_color_stop_rgba(pat, 0.5, 0.08, 0.09, 0.13, 0.76);
                    cairo_pattern_add_color_stop_rgba(pat, 1.0, 0.06, 0.07, 0.11, 0.82);
                } else {
                    cairo_pattern_add_color_stop_rgba(pat, 0.0, 0.99, 0.99, 1.0, 0.76);
                    cairo_pattern_add_color_stop_rgba(pat, 1.0, 0.92, 0.94, 0.98, 0.84);
                }
                cairo_set_source(ccr, pat);
                cairo_fill_preserve(ccr);
                cairo_pattern_destroy(pat);

                // Outer border + inner top specular rim
                cairo_set_source_rgba(ccr, 1.0, 1.0, 1.0, dark ? 0.20 : 0.75);
                cairo_set_line_width(ccr, 1.2);
                cairo_stroke(ccr);

                // Subtle hairline divider below search/header bar
                double div_y = g.search_y + g.search_h + 11.0;
                cairo_move_to(ccr, g.win_x + 22.0, div_y);
                cairo_line_to(ccr, g.win_x + g.win_w - 22.0, div_y);
                cairo_set_source_rgba(ccr, tr, tg, tb, dark ? 0.07 : 0.08);
                cairo_set_line_width(ccr, 1.0);
                cairo_stroke(ccr);
            } else {
                glass_element_t glp = lp->server ? lp->server->config.glass_launchpad : (glass_element_t){ 0.85, 1.0, false };
                if (!lp->server || glp.blur <= 0.01 || !lp->server->wallpaper || !lp->server->wallpaper->blurred_buffer) {
                    cairo_set_source_rgba(ccr, dark ? 0.04 : 0.86, dark ? 0.05 : 0.88, dark ? 0.09 : 0.93, glp.opacity);
                } else {
                    cairo_set_source_rgba(ccr, dark ? 0.02 : 0.95, dark ? 0.03 : 0.96, dark ? 0.06 : 0.98, dark ? 0.36 : 0.25);
                }
                cairo_paint(ccr);
            }

            draw_rounded_rect(ccr, g.search_x, g.search_y, g.search_w, g.search_h, g.search_h * 0.5);
            cairo_set_source_rgba(ccr, dark ? 1.0 : 0.10, dark ? 1.0 : 0.12, dark ? 1.0 : 0.18,
                                  dark ? 0.09 : 0.07);
            cairo_fill_preserve(ccr);
            cairo_set_source_rgba(ccr, dark ? 1.0 : 0.20, dark ? 1.0 : 0.25, dark ? 1.0 : 0.35, 0.18);
            cairo_set_line_width(ccr, 1.0);
            cairo_stroke(ccr);

            cairo_save(ccr);
            double mx = g.search_x + 18.0;
            double my = g.search_y + g.search_h * 0.5;
            cairo_new_sub_path(ccr);
            cairo_arc(ccr, mx - 1.5, my - 1.5, 5.5, 0, 2.0 * M_PI);
            cairo_move_to(ccr, mx + 2.5, my + 2.5);
            cairo_line_to(ccr, mx + 6.5, my + 6.5);
            cairo_set_source_rgba(ccr, tr, tg, tb, 0.55);
            cairo_set_line_width(ccr, 1.6);
            cairo_set_line_cap(ccr, CAIRO_LINE_CAP_ROUND);
            cairo_stroke(ccr);
            cairo_restore(ccr);

            lp_draw_text(ccr, "Search apps & files...", 13.5, false, tr, tg, tb, 0.48,
                         g.search_x + 34.0, g.search_y + (g.search_h - 16.5) * 0.5,
                         g.search_w - 50.0, PANGO_ALIGN_LEFT, false);

            cairo_destroy(ccr);
            lp->chrome_cache_valid = true;
            lp->chrome_cache_w = fg_w;
            lp->chrome_cache_h = fg_h;
            lp->chrome_cache_window_mode = g.window_mode;
            lp->chrome_cache_dark = dark;
            lp->chrome_cache_hover_theme = lp->hover_theme_btn;
        }

        cairo_save(cr);
        cairo_translate(cr, -off_x, -off_y);
        cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
        cairo_set_source_surface(cr, lp->chrome_cache, off_x, off_y);
        cairo_paint(cr);
        cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    } else {
        cairo_buffer_clear(lp->buffer);
        cairo_save(cr);
        cairo_translate(cr, -off_x, -off_y);

        // 1. Background / Window Container
        if (g.window_mode) {
            // Soft drop shadow
            for (int s = 3; s >= 1; s--) {
                draw_rounded_rect(cr, g.win_x - s * 2.0, g.win_y - s + 4.0 * s,
                                  g.win_w + s * 4.0, g.win_h + s * 3.0, LP_WIN_RADIUS + s * 2.0);
                cairo_set_source_rgba(cr, 0, 0, 0, 0.10);
                cairo_fill(cr);
            }
            draw_rounded_rect(cr, g.win_x, g.win_y, g.win_w, g.win_h, LP_WIN_RADIUS);
            cairo_pattern_t *pat = cairo_pattern_create_linear(g.win_x, g.win_y, g.win_x, g.win_y + g.win_h);
            if (dark) {
                cairo_pattern_add_color_stop_rgba(pat, 0.0, 0.11, 0.12, 0.16, 0.78);
                cairo_pattern_add_color_stop_rgba(pat, 1.0, 0.08, 0.09, 0.12, 0.84);
            } else {
                cairo_pattern_add_color_stop_rgba(pat, 0.0, 0.98, 0.98, 1.0, 0.80);
                cairo_pattern_add_color_stop_rgba(pat, 1.0, 0.93, 0.95, 0.98, 0.86);
            }
            cairo_set_source(cr, pat);
            cairo_fill_preserve(cr);
            cairo_pattern_destroy(pat);
            cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.16 : 0.65);
            cairo_set_line_width(cr, 1.2);
            cairo_stroke(cr);
        } else {
            glass_element_t glp = lp->server ? lp->server->config.glass_launchpad : (glass_element_t){ 0.85, 1.0, false };
            if (!lp->server || glp.blur <= 0.01 || !lp->server->wallpaper || !lp->server->wallpaper->blurred_buffer) {
                cairo_set_source_rgba(cr, dark ? 0.04 : 0.86, dark ? 0.05 : 0.88, dark ? 0.09 : 0.93, glp.opacity);
            } else {
                cairo_set_source_rgba(cr, dark ? 0.02 : 0.95, dark ? 0.03 : 0.96, dark ? 0.06 : 0.98, dark ? 0.36 : 0.25);
            }
            cairo_paint(cr);
        }

        // 2. Search Bar
        draw_rounded_rect(cr, g.search_x, g.search_y, g.search_w, g.search_h, g.search_h * 0.5);
        cairo_set_source_rgba(cr, dark ? 1.0 : 0.10, dark ? 1.0 : 0.12, dark ? 1.0 : 0.18,
                              dark ? 0.10 : 0.08);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, dark ? 1.0 : 0.20, dark ? 1.0 : 0.25, dark ? 1.0 : 0.35, 0.35);
        cairo_set_line_width(cr, 1.0);
        cairo_stroke(cr);

        // Search magnifying glass icon
        cairo_save(cr);
        double mx = g.search_x + 18.0;
        double my = g.search_y + g.search_h * 0.5;
        cairo_new_sub_path(cr);
        cairo_arc(cr, mx - 1.5, my - 1.5, 5.5, 0, 2.0 * M_PI);
        cairo_move_to(cr, mx + 2.5, my + 2.5);
        cairo_line_to(cr, mx + 6.5, my + 6.5);
        cairo_set_source_rgba(cr, tr, tg, tb, 0.55);
        cairo_set_line_width(cr, 1.6);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_stroke(cr);
        cairo_restore(cr);

        char qbuf[80];
        snprintf(qbuf, sizeof(qbuf), "%s|", lp->search_query);
        lp_draw_text(cr, qbuf, 14.0, false, tr, tg, tb, 0.96,
                     g.search_x + 34.0, g.search_y + (g.search_h - 17.0) * 0.5,
                     g.search_w - 64.0, PANGO_ALIGN_LEFT, false);

        // Clear button
        cairo_save(cr);
        cairo_new_sub_path(cr);
        cairo_arc(cr, g.clear_x, g.clear_y, g.clear_r, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, tr, tg, tb, lp->hover_clear_btn ? 0.28 : 0.15);
        cairo_fill(cr);
        cairo_move_to(cr, g.clear_x - 3.5, g.clear_y - 3.5);
        cairo_line_to(cr, g.clear_x + 3.5, g.clear_y + 3.5);
        cairo_move_to(cr, g.clear_x + 3.5, g.clear_y - 3.5);
        cairo_line_to(cr, g.clear_x - 3.5, g.clear_y + 3.5);
        cairo_set_source_rgba(cr, tr, tg, tb, 0.85);
        cairo_set_line_width(cr, 1.4);
        cairo_stroke(cr);
        cairo_restore(cr);
    }

    // 4. Content: Search Results (Calculator + Apps + Files) OR Paginated Grid
    if (lp->search_query[0]) {
        int calc_offset = g.has_calc ? 1 : 0;

        if (g.has_calc) {
            lp_draw_text(cr, "CALCULATOR", 11.0, true, tr, tg, tb, 0.52,
                         g.grid_x, g.grid_y, g.grid_w, PANGO_ALIGN_LEFT, false);
            bool csel = (lp->search_sel_idx == 0 || lp->search_sel_idx == -1);
            draw_rounded_rect(cr, g.grid_x, g.calc_y, g.grid_w, g.calc_h, 14.0);
            cairo_set_source_rgba(cr, 0.28, 0.56, 1.0, csel ? 0.26 : 0.14);
            cairo_fill_preserve(cr);
            cairo_set_source_rgba(cr, 0.45, 0.72, 1.0, csel ? 0.55 : 0.22);
            cairo_set_line_width(cr, 1.0);
            cairo_stroke(cr);

            // Badge '='
            draw_rounded_rect(cr, g.grid_x + 12.0, g.calc_y + (g.calc_h - 32.0) * 0.5, 32.0, 32.0, 9.0);
            cairo_set_source_rgba(cr, 0.22, 0.52, 0.98, 0.90);
            cairo_fill(cr);
            lp_draw_text(cr, "=", 18.0, true, 1.0, 1.0, 1.0, 0.98,
                         g.grid_x + 12.0, g.calc_y + (g.calc_h - 24.0) * 0.5, 32.0, PANGO_ALIGN_CENTER, false);

            char disp[160];
            snprintf(disp, sizeof(disp), "%s  =  %s", lp->search_query, g.calc_result);
            lp_draw_text(cr, disp, 16.5, true, tr, tg, tb, 0.98,
                         g.grid_x + 56.0, g.calc_y + (g.calc_h - 22.0) * 0.5, g.grid_w - 210.0, PANGO_ALIGN_LEFT, false);
            lp_draw_text(cr, "Enter or click to copy", 11.5, false, tr, tg, tb, 0.55,
                         g.grid_x + g.grid_w - 155.0, g.calc_y + (g.calc_h - 15.0) * 0.5, 143.0, PANGO_ALIGN_RIGHT, false);
        }

        // Section: APPS
        lp_draw_text(cr, "APPLICATIONS", 11.0, true, tr, tg, tb, 0.52,
                     g.grid_x, g.has_calc ? (g.apps_y - 20.0) : g.grid_y, g.grid_w, PANGO_ALIGN_LEFT, false);

        int shown_apps = lp->filtered_count;
        if (shown_apps > g.max_search_apps) shown_apps = g.max_search_apps;
        int cols = g.cols;
        double cw = g.grid_w / cols;
        double ch = 92.0;

        if (shown_apps == 0) {
            lp_draw_text(cr, "No matching apps", 13.0, false, tr, tg, tb, 0.45,
                         g.grid_x, g.apps_y + 20.0, g.grid_w, PANGO_ALIGN_LEFT, false);
        } else {
            for (int i = 0; i < shown_apps; i++) {
                int r = i / cols;
                int c = i % cols;
                double bx = g.grid_x + c * cw;
                double by = g.apps_y + r * ch;
                int gidx = calc_offset + i;
                bool sel = (gidx == lp->search_sel_idx || i == lp->hovered_index);
                if (sel) {
                    draw_rounded_rect(cr, bx + 4.0, by + 2.0, cw - 8.0, ch - 4.0, 14.0);
                    cairo_set_source_rgba(cr, 0.28, 0.56, 1.0, (gidx == lp->search_sel_idx) ? 0.34 : 0.18);
                    cairo_fill(cr);
                }
                double isz = sel ? 52.0 : 48.0;
                lp_draw_app_icon(cr, lp->filtered_items[i].app, bx + cw * 0.5, by + 34.0, isz, 1.0);
                lp_draw_text(cr, lp->filtered_items[i].app->name, 11.5, sel, tr, tg, tb, 0.94,
                             bx + 4.0, by + 66.0, cw - 8.0, PANGO_ALIGN_CENTER, !g.window_mode);
            }
        }

        // Section: FILES
        lp_draw_text(cr, "FILES & FOLDERS", 11.0, true, tr, tg, tb, 0.52,
                     g.grid_x, g.files_y - 20.0, g.grid_w, PANGO_ALIGN_LEFT, false);

        pthread_mutex_lock(&lp->file_lock);
        int fcnt = lp->file_count;
        if (fcnt > g.max_search_files) fcnt = g.max_search_files;
        if (fcnt == 0) {
            lp_draw_text(cr, "No matching files in ~/Desktop, ~/Documents, ~/Downloads...", 12.5,
                         false, tr, tg, tb, 0.42, g.grid_x, g.files_y + 6.0, g.grid_w, PANGO_ALIGN_LEFT, false);
        } else {
            for (int i = 0; i < fcnt; i++) {
                double ry = g.files_y + i * g.files_row_h;
                int global_idx = calc_offset + shown_apps + i;
                bool sel = (global_idx == lp->search_sel_idx || i == lp->hovered_file_idx);
                if (sel) {
                    draw_rounded_rect(cr, g.grid_x, ry, g.grid_w, g.files_row_h - 3.0, 10.0);
                    cairo_set_source_rgba(cr, 0.28, 0.56, 1.0, (global_idx == lp->search_sel_idx) ? 0.32 : 0.16);
                    cairo_fill(cr);
                }
                // File / folder badge
                cairo_save(cr);
                draw_rounded_rect(cr, g.grid_x + 8.0, ry + 6.0, 20.0, 20.0, 5.0);
                if (lp->file_results[i].is_dir) cairo_set_source_rgba(cr, 0.32, 0.68, 1.0, 0.88);
                else cairo_set_source_rgba(cr, tr, tg, tb, 0.22);
                cairo_fill(cr);
                cairo_restore(cr);

                lp_draw_text(cr, lp->file_results[i].name, 12.5, true, tr, tg, tb, 0.95,
                             g.grid_x + 36.0, ry + 8.0, g.grid_w * 0.42, PANGO_ALIGN_LEFT, false);
                lp_draw_text(cr, lp->file_results[i].display_path, 11.5, false, tr, tg, tb, 0.55,
                             g.grid_x + g.grid_w * 0.46, ry + 9.0, g.grid_w * 0.52 - 10.0, PANGO_ALIGN_RIGHT, false);
            }
        }
        pthread_mutex_unlock(&lp->file_lock);
    } else {
        // Paginated Grid of Apps & Folders
        cairo_save(cr);
        cairo_rectangle(cr, g.grid_x - 8.0, g.grid_y - 8.0, g.grid_w + 16.0, g.grid_h + 16.0);
        cairo_clip(cr);

        for (int p = 0; p < lp->total_pages; p++) {
            double page_off = ((double)p - lp->page_scroll) * (g.grid_w + 60.0);
            if (fabs(page_off) > g.grid_w + 80.0) continue;

            int start = p * g.per_page;
            int end = start + g.per_page;
            if (end > lp->filtered_count) end = lp->filtered_count;

            for (int idx = start; idx < end; idx++) {
                bool hov = (idx == lp->hovered_index);
                bool drop_tgt = (lp->is_dragging && idx == lp->drop_target_idx &&
                                 (lp->drop_action == DROP_TARGET_FOLDER_CREATE ||
                                  lp->drop_action == DROP_TARGET_FOLDER_INSERT));
                if (!hov && !drop_tgt) continue;
                int local = idx - start;
                int row = local / g.cols;
                int col = local % g.cols;
                double cx = g.grid_x + page_off + (col + 0.5) * g.cell_w;
                if (drop_tgt) {
                    double cy = g.grid_y + row * g.cell_h + g.cell_h * 0.42;
                    double rsz = g.icon_sz + 18.0;
                    draw_rounded_rect(cr, cx - rsz * 0.5, cy - rsz * 0.5, rsz, rsz, rsz * 0.24);
                    cairo_set_source_rgba(cr, 0.35, 0.65, 1.0, 0.22);
                    cairo_fill_preserve(cr);
                    cairo_set_source_rgba(cr, 0.45, 0.75, 1.0, 0.78);
                    cairo_set_line_width(cr, 1.8);
                    cairo_stroke(cr);
                } else {
                    draw_rounded_rect(cr, cx - g.cell_w * 0.44, g.grid_y + row * g.cell_h + 4.0,
                                      g.cell_w * 0.88, g.cell_h - 8.0, 16.0);
                    cairo_set_source_rgba(cr, tr, tg, tb, 0.11);
                    cairo_fill(cr);
                }
            }

            cairo_surface_t *ps = lp_ensure_page_surface(lp, p, &g, dark, tr, tg, tb);
            if (ps) {
                cairo_set_source_surface(cr, ps, g.grid_x + page_off - 8.0, g.grid_y - 8.0);
                cairo_paint(cr);
            }
        }
        cairo_restore(cr);

        // Page indicator dots (capsule for active page)
        if (lp->total_pages > 1) {
            double dot_gap = 15.0;
            double active_extra = 10.0;
            double total_dw = (lp->total_pages - 1) * dot_gap + active_extra;
            double sx = g.win_x + g.win_w * 0.5 - total_dw * 0.5;
            double xcur = sx;
            for (int p = 0; p < lp->total_pages; p++) {
                bool cur = (p == lp->current_page);
                double w = cur ? 16.0 : 6.0;
                double h = 6.0;
                cairo_save(cr);
                draw_rounded_rect(cr, xcur, g.dots_y - h * 0.5, w, h, h * 0.5);
                cairo_set_source_rgba(cr, tr, tg, tb, cur ? 0.90 : 0.28);
                cairo_fill(cr);
                cairo_restore(cr);
                xcur += w + (dot_gap - 6.0);
            }
        }
    }

    cairo_restore(cr);

    if (lp->fg_scene_buffer) {
        cairo_buffer_apply_to_scene(lp->buffer, lp->fg_scene_buffer);
    }
}

/* ---- Folder Modal Rendering --------------------------------------- */

static void launchpad_update_folder_scene(aurade_launchpad_t *lp) {
    if (!lp || !lp->folder_scene_buffer || !lp->folder_dim_rect) return;
    double p = lp->folder_anim_progress;
    if (p <= 0.001 || (!lp->open_folder && !lp->folder_animating)) {
        wlr_scene_node_set_enabled(&lp->folder_dim_rect->node, false);
        wlr_scene_node_set_enabled(&lp->folder_scene_buffer->node, false);
        return;
    }

    int sw = lp->screen_width > 0 ? lp->screen_width : 1920;
    int sh = lp->screen_height > 0 ? lp->screen_height : 1080;
    float dcol[4] = { 0.0f, 0.0f, 0.0f, (float)(0.55 * p) };
    wlr_scene_rect_set_size(lp->folder_dim_rect, sw, sh);
    wlr_scene_rect_set_color(lp->folder_dim_rect, dcol);
    wlr_scene_node_set_enabled(&lp->folder_dim_rect->node, true);

    lp_folder_t *f = lp->open_folder ? lp->open_folder : lp->anim_folder;
    lp_folder_geom_t fg;
    lp_folder_compute_geom(lp, f, &fg);

    double sc = 0.86 + 0.14 * ease_out_cubic(p);
    int dw = (int)lround(fg.win_w * sc);
    int dh = (int)lround(fg.win_h * sc);
    if (dw < 1) dw = 1;
    if (dh < 1) dh = 1;
    int px = (int)lround(fg.win_x + (fg.win_w - dw) * 0.5);
    int py = (int)lround(fg.win_y + (fg.win_h - dh) * 0.5);

    wlr_scene_buffer_set_dest_size(lp->folder_scene_buffer, dw, dh);
    wlr_scene_buffer_set_opacity(lp->folder_scene_buffer, (float)p);
    wlr_scene_node_set_position(&lp->folder_scene_buffer->node, px, py);
    wlr_scene_node_set_enabled(&lp->folder_scene_buffer->node, true);
    wlr_scene_node_raise_to_top(&lp->folder_dim_rect->node);
    wlr_scene_node_raise_to_top(&lp->folder_scene_buffer->node);
}

static void launchpad_render_folder(aurade_launchpad_t *lp) {
    if (!lp || !lp->folder_buffer) return;
    lp_folder_t *f = lp->open_folder ? lp->open_folder : lp->anim_folder;
    if (!f) {
        launchpad_update_folder_scene(lp);
        return;
    }

    lp_folder_geom_t fg;
    lp_folder_compute_geom(lp, f, &fg);
    int fw = (int)fg.win_w;
    int fh = (int)fg.win_h;
    if (lp->folder_buffer->width != fw || lp->folder_buffer->height != fh) {
        cairo_buffer_resize(lp->folder_buffer, fw, fh);
    }

    bool dark = lp_is_dark(lp);
    double tr = dark ? 1.0 : 0.10;
    double tg = dark ? 1.0 : 0.12;
    double tb = dark ? 1.0 : 0.16;

    cairo_t *cr = lp->folder_buffer->cr;
    cairo_buffer_clear(lp->folder_buffer);

    draw_rounded_rect(cr, 0.5, 0.5, fw - 1.0, fh - 1.0, LP_FOLDER_RADIUS);
    cairo_set_source_rgba(cr, dark ? 0.14 : 0.96, dark ? 0.15 : 0.97, dark ? 0.20 : 0.99, 0.92);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.20 : 0.65);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);

    if (lp->folder_renaming) {
        char buf[72];
        snprintf(buf, sizeof(buf), "%s|", lp->folder_rename_buf);
        lp_draw_text(cr, buf, 18.0, true, tr, tg, tb, 0.98, 24.0, 18.0, fw - 48.0, PANGO_ALIGN_CENTER, false);
    } else {
        lp_draw_text(cr, f->name, 18.0, true, tr, tg, tb, 0.96, 24.0, 18.0, fw - 48.0, PANGO_ALIGN_CENTER, false);
    }

    // Clip grid inside folder
    cairo_save(cr);
    cairo_rectangle(cr, 16.0, 56.0, fw - 32.0, fh - 72.0);
    cairo_clip(cr);
    for (int i = 0; i < f->app_count; i++) {
        int r = i / fg.cols;
        int c = i % fg.cols;
        double cx = 24.0 + (c + 0.5) * fg.cell_w;
        double cy = 62.0 + r * fg.cell_h + 44.0 - lp->folder_scroll_y;
        bool hov = (i == lp->hovered_folder_app_idx && !lp->is_dragging);
        double item_a = (lp->is_dragging && lp->drag_from_folder && i == lp->drag_source_idx) ? 0.16 : 1.0;
        if (hov) {
            draw_rounded_rect(cr, cx - fg.cell_w * 0.44, cy - 38.0, fg.cell_w * 0.88, fg.cell_h - 8.0, 14.0);
            cairo_set_source_rgba(cr, tr, tg, tb, 0.12);
            cairo_fill(cr);
        }
        lp_draw_app_icon(cr, f->apps[i], cx, cy, fg.icon_sz * (hov ? 1.07 : 1.0), item_a);
        lp_draw_text(cr, f->apps[i]->name, 11.5, hov, tr, tg, tb, 0.94 * item_a,
                     cx - fg.cell_w * 0.46, cy + fg.icon_sz * 0.5 + 8.0, fg.cell_w * 0.92,
                     PANGO_ALIGN_CENTER, false);
    }
    cairo_restore(cr);

    cairo_buffer_apply_to_scene(lp->folder_buffer, lp->folder_scene_buffer);
    launchpad_update_folder_scene(lp);
}

/* ---- Drag Sprite -------------------------------------------------- */

static void launchpad_render_drag_preview(aurade_launchpad_t *lp, bool over_dock) {
    if (!lp || !lp->drag_buffer || !lp->drag_scene_buffer) return;
    cairo_t *cr = lp->drag_buffer->cr;
    cairo_buffer_clear(lp->drag_buffer);

    lp_geom_t g;
    lp_compute_geom(lp, &g);

    double cx = lp->drag_buffer->width * 0.5;
    double cy = lp->drag_buffer->height * 0.5;
    double sz = over_dock ? 58.0 : fmin(84.0, g.icon_sz * 1.18);

    // Soft floating shadow underneath lifted icon
    for (int s = 3; s >= 1; s--) {
        double ssz = sz + s * 3.0;
        draw_rounded_rect(cr, cx - ssz * 0.5, cy - ssz * 0.5 + 5.0 + s * 1.5, ssz, ssz, ssz * 0.24);
        cairo_set_source_rgba(cr, 0.0, 0.0, 0.0, 0.14);
        cairo_fill(cr);
    }

    cairo_save(cr);
    cairo_translate(cr, cx, cy);
    if (!over_dock) cairo_rotate(cr, -0.045);
    cairo_translate(cr, -cx, -cy);
    if (lp->dragged_folder) {
        lp_draw_folder_icon(cr, lp->dragged_folder, cx, cy, sz, lp_is_dark(lp), 0.96);
    } else if (lp->dragged_app) {
        lp_draw_app_icon(cr, lp->dragged_app, cx, cy, sz, 0.96);
    }
    cairo_restore(cr);

    // Green '+' badge when hovering over Dock to pin
    if (over_dock && lp->dragged_app) {
        double bx = cx + sz * 0.36;
        double by = cy - sz * 0.36;
        cairo_save(cr);
        cairo_new_sub_path(cr);
        cairo_arc(cr, bx, by, 10.0, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, 0.20, 0.78, 0.35, 0.96);
        cairo_fill_preserve(cr);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.90);
        cairo_set_line_width(cr, 1.5);
        cairo_stroke(cr);

        cairo_move_to(cr, bx - 4.5, by);
        cairo_line_to(cr, bx + 4.5, by);
        cairo_move_to(cr, bx, by - 4.5);
        cairo_line_to(cr, bx, by + 4.5);
        cairo_set_line_width(cr, 2.0);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_stroke(cr);
        cairo_restore(cr);
    }

    cairo_buffer_apply_to_scene(lp->drag_buffer, lp->drag_scene_buffer);
    wlr_scene_node_set_position(&lp->drag_scene_buffer->node,
                                (int)lround(lp->drag_x - cx),
                                (int)lround(lp->drag_y - cy));
    wlr_scene_node_set_enabled(&lp->drag_scene_buffer->node, true);
    wlr_scene_node_raise_to_top(&lp->drag_scene_buffer->node);
}

/* ---- Lifecycle & Animations --------------------------------------- */

aurade_launchpad_t *launchpad_create(aurade_server_t *server) {
    aurade_launchpad_t *lp = calloc(1, sizeof(*lp));
    if (!lp) return NULL;
    lp->server = server;
    lp->screen_width = server && server->screen_width > 0 ? server->screen_width : 1920;
    lp->screen_height = server && server->screen_height > 0 ? server->screen_height : 1080;
    lp->hovered_index = -1;
    lp->hovered_file_idx = -1;
    lp->hovered_folder_app_idx = -1;
    lp->search_sel_idx = -1;
    lp->drag_source_idx = -1;
    lp->drop_target_idx = -1;
    pthread_mutex_init(&lp->file_lock, NULL);

    lp->buffer = cairo_buffer_create(lp->screen_width, lp->screen_height);
    lp->folder_buffer = cairo_buffer_create(580, 440);
    lp->drag_buffer = cairo_buffer_create(128, 128);
    launchpad_setup_scene(lp);

    lp->drag_scene_buffer = wlr_scene_buffer_create(
        server->dock_tree ? server->dock_tree : server->overlay_tree, &lp->drag_buffer->base);
    wlr_scene_node_set_enabled(&lp->drag_scene_buffer->node, false);

    launchpad_load_layout(lp);
    filter_items(lp);
    return lp;
}

void launchpad_resize(aurade_launchpad_t *lp, int width, int height) {
    if (!lp || width <= 0 || height <= 0) return;
    if (lp->screen_width == width && lp->screen_height == height) return;
    lp->screen_width = width;
    lp->screen_height = height;
    cairo_buffer_resize(lp->buffer, width, height);
    launchpad_setup_scene(lp);
    if (lp->active) {
        launchpad_render(lp);
        if (lp->open_folder || lp->folder_animating) launchpad_render_folder(lp);
    }
}

void launchpad_begin(aurade_launchpad_t *lp) {
    if (!lp) return;
    lp->search_query[0] = '\0';
    lp->search_sel_idx = -1;
    lp->hovered_index = -1;
    lp->hovered_file_idx = -1;
    lp->open_folder = NULL;
    lp->anim_folder = NULL;
    lp->folder_renaming = false;
    lp->folder_anim_progress = 0.0;
    lp->folder_animating = false;

    pthread_mutex_lock(&lp->file_lock);
    lp->file_count = 0;
    pthread_mutex_unlock(&lp->file_lock);

    filter_items(lp);
    launchpad_setup_scene(lp);
    launchpad_update_folder_scene(lp);
    launchpad_render(lp);
    launchpad_update_progress(lp, 0.001);

    if (lp->server && lp->server->dock) dock_update_visibility(lp->server->dock);
}

void launchpad_update_progress(aurade_launchpad_t *lp, double progress) {
    if (!lp) return;
    lp->progress = progress;

    if (progress <= 0.001) {
        if (lp->tree) wlr_scene_node_set_enabled(&lp->tree->node, false);
        if (lp->drag_scene_buffer) wlr_scene_node_set_enabled(&lp->drag_scene_buffer->node, false);
        if (lp->server && lp->server->popup_tree) wlr_scene_node_set_enabled(&lp->server->popup_tree->node, true);
        lp->needs_render = false;
        return;
    }

    if (lp->tree) wlr_scene_node_set_enabled(&lp->tree->node, true);
    if (lp->server && lp->server->popup_tree) wlr_scene_node_set_enabled(&lp->server->popup_tree->node, false);

    double e = ease_out_cubic(progress);
    int sw = lp->screen_width > 0 ? lp->screen_width : 1920;
    int sh = lp->screen_height > 0 ? lp->screen_height : 1080;

    if (lp->dim_rect) {
        float col[4] = { 0.0f, 0.0f, 0.0f, (float)(0.30 * e) };
        wlr_scene_rect_set_color(lp->dim_rect, col);
    }
    if (lp->bg_scene_buffer) {
        wlr_scene_buffer_set_opacity(lp->bg_scene_buffer, (float)e);
    }
    lp_geom_t g;
    lp_compute_geom(lp, &g);
    double scale = g.window_mode ? (0.92 + 0.08 * e) : (1.06 - 0.06 * e);
    double cx = g.window_mode ? (g.win_x + g.win_w * 0.5) : (sw * 0.5);
    double cy = g.window_mode ? (g.win_y + g.win_h * 0.5) : (sh * 0.5);

    if (lp->fg_scene_buffer) {
        int bw = (lp->buffer && lp->buffer->width > 0) ? lp->buffer->width : sw;
        int bh = (lp->buffer && lp->buffer->height > 0) ? lp->buffer->height : sh;
        int dw = (int)lround(bw * scale);
        int dh = (int)lround(bh * scale);
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        wlr_scene_buffer_set_dest_size(lp->fg_scene_buffer, dw, dh);
        wlr_scene_buffer_set_opacity(lp->fg_scene_buffer, (float)e);
        wlr_scene_node_set_position(&lp->fg_scene_buffer->node,
                                    (int)lround(cx - dw * 0.5),
                                    (int)lround(cy - dh * 0.5));
    }
    if (lp->win_blur_node) {
        if (g.window_mode && e > 0.35) {
            int bdw = (int)lround(g.win_w * scale);
            int bdh = (int)lround(g.win_h * scale);
            if (bdw < 1) bdw = 1;
            if (bdh < 1) bdh = 1;
            wlr_scene_blur_set_size(lp->win_blur_node, bdw, bdh);
            wlr_scene_node_set_position(&lp->win_blur_node->node,
                                        (int)lround(cx - bdw * 0.5),
                                        (int)lround(cy - bdh * 0.5));
            wlr_scene_node_set_enabled(&lp->win_blur_node->node, true);
        } else {
            wlr_scene_node_set_enabled(&lp->win_blur_node->node, false);
        }
    }
}

void launchpad_end(aurade_launchpad_t *lp, bool opened) {
    if (!lp) return;
    lp->active = opened;
    if (!opened) {
        launchpad_cancel_drag(lp);
        lp->open_folder = NULL;
        lp->anim_folder = NULL;
        lp->folder_anim_progress = 0.0;
        lp->folder_animating = false;
        launchpad_update_folder_scene(lp);
        launchpad_update_progress(lp, 0.0);
        if (lp->server && lp->server->dock) dock_update_visibility(lp->server->dock);
        if (lp->server && lp->server->topbar) topbar_update_visibility(lp->server->topbar);
    } else {
        launchpad_update_progress(lp, 1.0);
        if (lp->server && lp->server->dock) dock_update_visibility(lp->server->dock);
        if (lp->server && lp->server->topbar) topbar_update_visibility(lp->server->topbar);
    }
}

void launchpad_switch_page(aurade_launchpad_t *lp, int new_page, bool animate) {
    if (!lp) return;
    if (new_page < 0) new_page = 0;
    if (new_page >= lp->total_pages) new_page = lp->total_pages - 1;
    lp->current_page = new_page;
    lp->target_page = new_page;
    if (!animate) {
        lp->page_scroll = (double)new_page;
        lp->page_animating = false;
        launchpad_render(lp);
        return;
    }
    spring_config_t cfg = { .mass = 1.0, .stiffness = 400.0, .damping = 0.90,
                            .velocity_threshold = 0.002, .position_threshold = 0.002 };
    spring_simulation_start(&lp->page_spring, &cfg, lp->page_scroll, (double)new_page, 0.0);
    lp->page_animating = true;
    if (lp->server) schedule_all_outputs(lp->server);
}

bool launchpad_is_animating(aurade_launchpad_t *lp) {
    return lp && (lp->page_animating || lp->folder_animating);
}

void launchpad_tick(aurade_launchpad_t *lp, double dt) {
    if (!lp) return;
    if (lp->page_animating) {
        bool act = spring_simulation_step(&lp->page_spring, dt);
        lp->page_scroll = lp->page_spring.current_pos;
        if (!act) {
            lp->page_scroll = (double)lp->target_page;
            lp->page_animating = false;
        }
        launchpad_render(lp);
    }
    if (lp->folder_animating) {
        bool act = spring_simulation_step(&lp->folder_spring, dt);
        lp->folder_anim_progress = lp->folder_spring.current_pos;
        if (lp->folder_anim_progress < 0.0) lp->folder_anim_progress = 0.0;
        if (lp->folder_anim_progress > 1.0) lp->folder_anim_progress = 1.0;
        if (!act) {
            lp->folder_anim_progress = lp->folder_anim_target;
            lp->folder_animating = false;
            if (lp->folder_anim_target <= 0.001) {
                lp->open_folder = NULL;
                lp->anim_folder = NULL;
            }
        }
        launchpad_update_folder_scene(lp);
    }
}

void launchpad_open_folder(aurade_launchpad_t *lp, lp_folder_t *folder, bool animate) {
    if (!lp || !folder) return;
    lp->open_folder = folder;
    lp->anim_folder = folder;
    lp->folder_renaming = false;
    lp->folder_scroll_y = 0.0;
    lp->hovered_folder_app_idx = -1;
    launchpad_render_folder(lp);
    if (!animate) {
        lp->folder_anim_progress = 1.0;
        lp->folder_animating = false;
        launchpad_update_folder_scene(lp);
    } else {
        spring_config_t cfg = { .mass = 1.0, .stiffness = 340.0, .damping = 0.85,
                                .velocity_threshold = 0.005, .position_threshold = 0.005 };
        spring_simulation_start(&lp->folder_spring, &cfg, lp->folder_anim_progress, 1.0, 0.0);
        lp->folder_anim_target = 1.0;
        lp->folder_animating = true;
        if (lp->server) schedule_all_outputs(lp->server);
    }
}

void launchpad_close_folder(aurade_launchpad_t *lp, bool animate) {
    if (!lp || (!lp->open_folder && !lp->anim_folder)) return;
    lp->folder_renaming = false;
    if (!animate) {
        lp->open_folder = NULL;
        lp->anim_folder = NULL;
        lp->folder_anim_progress = 0.0;
        lp->folder_animating = false;
        launchpad_update_folder_scene(lp);
    } else {
        spring_config_t cfg = { .mass = 1.0, .stiffness = 360.0, .damping = 0.88,
                                .velocity_threshold = 0.005, .position_threshold = 0.005 };
        spring_simulation_start(&lp->folder_spring, &cfg, lp->folder_anim_progress, 0.0, 0.0);
        lp->folder_anim_target = 0.0;
        lp->folder_animating = true;
        if (lp->server) schedule_all_outputs(lp->server);
    }
}

/* ---- Hit Testing & Input ------------------------------------------ */

static int hit_grid_item(const aurade_launchpad_t *lp, double x, double y) {
    lp_geom_t g;
    lp_compute_geom(lp, &g);

    if (lp->search_query[0]) {
        int shown = lp->filtered_count > g.max_search_apps ? g.max_search_apps : lp->filtered_count;
        double cw = g.grid_w / g.cols;
        double ch = 92.0;
        for (int i = 0; i < shown; i++) {
            double bx = g.grid_x + (i % g.cols) * cw;
            double by = g.apps_y + (i / g.cols) * ch;
            if (x >= bx && x <= bx + cw && y >= by && y <= by + ch) return i;
        }
        return -1;
    }

    if (x < g.grid_x || x > g.grid_x + g.grid_w || y < g.grid_y || y > g.grid_y + g.grid_h) return -1;
    int col = (int)((x - g.grid_x) / g.cell_w);
    int row = (int)((y - g.grid_y) / g.cell_h);
    if (col < 0 || col >= g.cols || row < 0 || row >= g.rows) return -1;
    int idx = lp->current_page * g.per_page + row * g.cols + col;
    return (idx >= 0 && idx < lp->filtered_count) ? idx : -1;
}

static int hit_file_row(const aurade_launchpad_t *lp, double x, double y) {
    if (!lp->search_query[0]) return -1;
    lp_geom_t g;
    lp_compute_geom(lp, &g);
    if (x < g.grid_x || x > g.grid_x + g.grid_w || y < g.files_y) return -1;
    int idx = (int)((y - g.files_y) / g.files_row_h);
    if (idx < 0 || idx >= g.max_search_files || idx >= lp->file_count) return -1;
    return idx;
}

static int hit_folder_app(const aurade_launchpad_t *lp, double x, double y) {
    lp_folder_t *f = lp->open_folder;
    if (!f) return -1;
    lp_folder_geom_t fg;
    lp_folder_compute_geom(lp, f, &fg);
    if (x < fg.grid_x || x > fg.grid_x + fg.grid_w || y < fg.grid_y || y > fg.grid_y + fg.grid_h) return -1;
    int col = (int)((x - fg.grid_x) / fg.cell_w);
    double ry = y - fg.grid_y + lp->folder_scroll_y;
    int row = (int)(ry / fg.cell_h);
    int idx = row * fg.cols + col;
    return (idx >= 0 && idx < f->app_count) ? idx : -1;
}

void launchpad_handle_axis(aurade_launchpad_t *lp, enum wl_pointer_axis orientation,
                           double delta, int32_t delta_discrete) {
    if (!lp || !lp->active) return;
    if (lp->open_folder) {
        if (orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
            lp_folder_geom_t fg;
            lp_folder_compute_geom(lp, lp->open_folder, &fg);
            lp->folder_scroll_y += delta;
            if (lp->folder_scroll_y < 0.0) lp->folder_scroll_y = 0.0;
            if (lp->folder_scroll_y > fg.max_scroll) lp->folder_scroll_y = fg.max_scroll;
            launchpad_render_folder(lp);
        }
        return;
    }
    if (lp->search_query[0]) return;

    uint64_t now = lp_now_ms();
    if (now - lp->last_scroll_time_ms < 180) {
        lp->scroll_accum_x = 0.0;
        return;
    }

    if (orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL) {
        if (delta_discrete != 0) {
            launchpad_switch_page(lp, lp->current_page + (delta_discrete > 0 ? 1 : -1), true);
            lp->last_scroll_time_ms = now;
            lp->scroll_accum_x = 0.0;
            return;
        }
        lp->scroll_accum_x += delta;
        if (fabs(lp->scroll_accum_x) >= 8.0) {
            launchpad_switch_page(lp, lp->current_page + (lp->scroll_accum_x > 0 ? 1 : -1), true);
            lp->last_scroll_time_ms = now;
            lp->scroll_accum_x = 0.0;
        }
    } else if (orientation == WL_POINTER_AXIS_VERTICAL_SCROLL && delta_discrete != 0) {
        launchpad_switch_page(lp, lp->current_page + (delta_discrete > 0 ? 1 : -1), true);
        lp->last_scroll_time_ms = now;
        lp->scroll_accum_x = 0.0;
    }
}

void launchpad_handle_motion(aurade_launchpad_t *lp, double x, double y) {
    if (!lp || !lp->active) return;

    if (lp->drag_candidate || lp->drag_folder_candidate || lp->is_dragging) {
        lp->drag_x = x;
        lp->drag_y = y;
        bool just_started = false;
        if (!lp->is_dragging && hypot(x - lp->drag_start_x, y - lp->drag_start_y) > LP_DRAG_THRESHOLD) {
            lp->is_dragging = true;
            lp->dragged_app = lp->drag_candidate;
            lp->dragged_folder = lp->drag_folder_candidate;
            just_started = true;
        }
        if (lp->is_dragging) {
            if (lp->drag_from_folder && lp->open_folder) {
                lp_folder_geom_t fg;
                lp_folder_compute_geom(lp, lp->open_folder, &fg);
                if (x < fg.win_x || x > fg.win_x + fg.win_w || y < fg.win_y || y > fg.win_y + fg.win_h) {
                    launchpad_close_folder(lp, true);
                    lp->open_folder = NULL;
                } else if (just_started) {
                    launchpad_render_folder(lp);
                }
            }

            bool over_dock = lp->server && lp->server->dock && dock_contains_point(lp->server->dock, x, y);
            lp->drag_over_dock = over_dock;

            int prev_target = lp->drop_target_idx;
            lp_drop_action_t prev_action = lp->drop_action;

            int hit = (over_dock || lp->open_folder) ? -1 : hit_grid_item(lp, x, y);
            if (hit >= 0 && (lp->drag_from_folder || hit != lp->drag_source_idx) && !lp->dragged_folder) {
                lp->drop_target_idx = hit;
                lp->drop_action = (lp->filtered_items[hit].type == LP_ITEM_FOLDER)
                                  ? DROP_TARGET_FOLDER_INSERT : DROP_TARGET_FOLDER_CREATE;
            } else {
                lp->drop_target_idx = -1;
                lp->drop_action = DROP_TARGET_NONE;
            }

            if (just_started || over_dock != lp->drag_preview_over_dock) {
                lp->drag_preview_over_dock = over_dock;
                launchpad_render_drag_preview(lp, over_dock);
            } else if (lp->drag_scene_buffer && lp->drag_buffer) {
                wlr_scene_node_set_position(&lp->drag_scene_buffer->node,
                                            (int)lround(x - lp->drag_buffer->width * 0.5),
                                            (int)lround(y - lp->drag_buffer->height * 0.5));
            }

            if (just_started && !lp->drag_from_folder) {
                lp->hovered_index = -1;
                lp_invalidate_page_cache(lp);
            }
            if ((just_started && !lp->drag_from_folder) ||
                lp->drop_target_idx != prev_target || lp->drop_action != prev_action) {
                launchpad_render(lp);
            }
        }
        return;
    }

    if (lp->open_folder) {
        int hf = hit_folder_app(lp, x, y);
        if (hf != lp->hovered_folder_app_idx) {
            lp->hovered_folder_app_idx = hf;
            launchpad_render_folder(lp);
        }
        return;
    }

    lp_geom_t g;
    lp_compute_geom(lp, &g);
    bool hc = (lp->search_query[0] && hypot(x - g.clear_x, y - g.clear_y) <= g.clear_r + 5.0);
    int hi = hit_grid_item(lp, x, y);
    int hf = hit_file_row(lp, x, y);
    if (hc != lp->hover_clear_btn ||
        hi != lp->hovered_index || hf != lp->hovered_file_idx) {
        lp->hover_clear_btn = hc;
        lp->hovered_index = hi;
        lp->hovered_file_idx = hf;
        launchpad_render(lp);
    }
}

bool launchpad_handle_press(aurade_launchpad_t *lp, double x, double y) {
    if (!lp || !lp->active) return false;

    if (lp->open_folder) {
        lp_folder_geom_t fg;
        lp_folder_compute_geom(lp, lp->open_folder, &fg);
        if (x < fg.win_x || x > fg.win_x + fg.win_w || y < fg.win_y || y > fg.win_y + fg.win_h) {
            launchpad_close_folder(lp, true);
            return true;
        }
        if (y >= fg.win_y + 12.0 && y <= fg.win_y + 52.0) {
            lp->folder_renaming = true;
            snprintf(lp->folder_rename_buf, sizeof(lp->folder_rename_buf), "%s", lp->open_folder->name);
            launchpad_render_folder(lp);
            return true;
        }
        int fa = hit_folder_app(lp, x, y);
        if (fa >= 0 && fa < lp->open_folder->app_count) {
            lp->drag_source_idx = fa;
            lp->drag_from_folder = true;
            lp->drag_source_folder = lp->open_folder;
            lp->drag_start_x = x;
            lp->drag_start_y = y;
            lp->drag_x = x;
            lp->drag_y = y;
            lp->drag_candidate = lp->open_folder->apps[fa];
            lp->drag_folder_candidate = NULL;
            return true;
        }
        return true;
    }

    lp_geom_t g;
    lp_compute_geom(lp, &g);

    // Click outside window card in Window mode closes Launchpad
    if (g.window_mode && (x < g.win_x || x > g.win_x + g.win_w || y < g.win_y || y > g.win_y + g.win_h)) {
        return false; // main.c closes overlay
    }

    // Clear search button
    if (lp->search_query[0] && hypot(x - g.clear_x, y - g.clear_y) <= g.clear_r + 5.0) {
        lp->search_query[0] = '\0';
        lp->search_sel_idx = -1;
        trigger_file_search(lp);
        filter_items(lp);
        launchpad_render(lp);
        return true;
    }

    // Search bar click
    if (x >= g.search_x && x <= g.search_x + g.search_w && y >= g.search_y && y <= g.search_y + g.search_h) {
        return true;
    }

    // Page dots click
    if (!lp->search_query[0] && lp->total_pages > 1 && fabs(y - g.dots_y) <= 14.0) {
        double dot_gap = 16.0;
        double sx = g.win_x + g.win_w * 0.5 - ((lp->total_pages - 1) * dot_gap) * 0.5;
        for (int p = 0; p < lp->total_pages; p++) {
            if (fabs(x - (sx + p * dot_gap)) <= 8.0) {
                launchpad_switch_page(lp, p, true);
                return true;
            }
        }
    }

    // Calculator result click (copy to clipboard & place result in search box)
    if (g.has_calc && x >= g.grid_x && x <= g.grid_x + g.grid_w &&
        y >= g.calc_y && y <= g.calc_y + g.calc_h) {
        const char *argv[] = { "wl-copy", g.calc_result, NULL };
        app_launch_argv(argv);
        snprintf(lp->search_query, sizeof(lp->search_query), "%s", g.calc_result);
        lp->search_sel_idx = 0;
        trigger_file_search(lp);
        filter_items(lp);
        launchpad_render(lp);
        return true;
    }

    // File search row click
    int fhit = hit_file_row(lp, x, y);
    if (fhit >= 0) {
        char fpath[512] = "";
        pthread_mutex_lock(&lp->file_lock);
        if (fhit < lp->file_count) snprintf(fpath, sizeof(fpath), "%s", lp->file_results[fhit].full_path);
        pthread_mutex_unlock(&lp->file_lock);
        if (fpath[0]) {
            const char *argv[] = { "xdg-open", fpath, NULL };
            app_launch_argv(argv);
            lp_request_close(lp);
        }
        return true;
    }

    int hit = hit_grid_item(lp, x, y);
    if (hit >= 0) {
        lp->drag_source_idx = hit;
        lp->drag_from_folder = false;
        lp->drag_start_x = x;
        lp->drag_start_y = y;
        lp->drag_x = x;
        lp->drag_y = y;
        if (lp->filtered_items[hit].type == LP_ITEM_FOLDER) {
            lp->drag_folder_candidate = lp->filtered_items[hit].folder;
            lp->drag_candidate = NULL;
        } else {
            lp->drag_candidate = lp->filtered_items[hit].app;
            lp->drag_folder_candidate = NULL;
        }
        return true;
    }

    return g.window_mode; // inside window card swallows click; fullscreen empty space closes via false
}

void launchpad_cancel_drag(aurade_launchpad_t *lp) {
    if (!lp) return;
    bool was_dragging = lp->is_dragging;
    lp->is_dragging = false;
    lp->drag_candidate = NULL;
    lp->drag_folder_candidate = NULL;
    lp->dragged_app = NULL;
    lp->dragged_folder = NULL;
    lp->drag_source_idx = -1;
    lp->drag_from_folder = false;
    lp->drag_source_folder = NULL;
    lp->drop_target_idx = -1;
    lp->drop_action = DROP_TARGET_NONE;
    lp->drag_over_dock = false;
    if (lp->drag_scene_buffer) wlr_scene_node_set_enabled(&lp->drag_scene_buffer->node, false);
    if (was_dragging) lp_invalidate_page_cache(lp);
}

int launchpad_handle_release(aurade_launchpad_t *lp, double x, double y) {
    if (!lp || !lp->active) return 0;

    if (lp->is_dragging) {
        if (lp->drag_from_folder && lp->drag_source_folder && lp->dragged_app) {
            if (lp->open_folder == lp->drag_source_folder) {
                launchpad_cancel_drag(lp);
                launchpad_render_folder(lp);
                return 1;
            }

            lp_folder_t *sf = lp->drag_source_folder;
            desktop_app_t *moved_app = lp->dragged_app;
            int f_src_idx = lp->drag_source_idx;

            // Resolve drop target before mutating lp->items
            lp_folder_t *dst_folder = NULL;
            desktop_app_t *dst_app = NULL;
            int dst = lp->drop_target_idx;
            if (!lp->drag_over_dock && dst >= 0 && dst < lp->item_count && !lp->search_query[0]) {
                if (lp->items[dst].type == LP_ITEM_FOLDER && lp->items[dst].folder != sf) {
                    dst_folder = lp->items[dst].folder;
                } else if (lp->items[dst].type == LP_ITEM_APP) {
                    dst_app = lp->items[dst].app;
                }
            }

            // Remove moved_app from source folder
            if (f_src_idx >= 0 && f_src_idx < sf->app_count && sf->apps[f_src_idx] == moved_app) {
                for (int i = f_src_idx; i < sf->app_count - 1; i++) sf->apps[i] = sf->apps[i + 1];
                sf->app_count--;
            } else {
                for (int i = 0; i < sf->app_count; i++) {
                    if (sf->apps[i] == moved_app) {
                        for (int j = i; j < sf->app_count - 1; j++) sf->apps[j] = sf->apps[j + 1];
                        sf->app_count--;
                        break;
                    }
                }
            }

            // Find source folder in lp->items and dissolve if <= 1 app remains
            int sf_item_idx = -1;
            for (int i = 0; i < lp->item_count; i++) {
                if (lp->items[i].type == LP_ITEM_FOLDER && lp->items[i].folder == sf) {
                    sf_item_idx = i;
                    break;
                }
            }
            if (sf_item_idx >= 0) {
                if (sf->app_count == 1) {
                    desktop_app_t *rem = sf->apps[0];
                    if (sf->preview_surface) cairo_surface_destroy(sf->preview_surface);
                    free(sf);
                    lp->items[sf_item_idx] = (lp_item_t){ .type = LP_ITEM_APP, .app = rem };
                } else if (sf->app_count <= 0) {
                    if (sf->preview_surface) cairo_surface_destroy(sf->preview_surface);
                    free(sf);
                    for (int i = sf_item_idx; i < lp->item_count - 1; i++) lp->items[i] = lp->items[i + 1];
                    lp->item_count--;
                }
            }

            if (lp->drag_over_dock && lp->server && lp->server->dock) {
                dock_pin_app(lp->server->dock, moved_app->name, moved_app->exec,
                             moved_app->icon_name, moved_app->icon_surface);
            }

            if (dst_folder && dst_folder->app_count < LAUNCHPAD_MAX_FOLDER_ITEMS) {
                dst_folder->apps[dst_folder->app_count++] = moved_app;
            } else if (dst_app) {
                for (int i = 0; i < lp->item_count; i++) {
                    if (lp->items[i].type == LP_ITEM_APP && lp->items[i].app == dst_app) {
                        lp_folder_t *nf = calloc(1, sizeof(*nf));
                        snprintf(nf->name, sizeof(nf->name), "Folder");
                        nf->apps[0] = dst_app;
                        nf->apps[1] = moved_app;
                        nf->app_count = 2;
                        lp->items[i] = (lp_item_t){ .type = LP_ITEM_FOLDER, .folder = nf };
                        break;
                    }
                }
            } else if (lp->item_count < LAUNCHPAD_MAX_ITEMS) {
                lp->items[lp->item_count++] = (lp_item_t){ .type = LP_ITEM_APP, .app = moved_app };
            }

            launchpad_save_layout(lp);
            filter_items(lp);
            launchpad_cancel_drag(lp);
            launchpad_render(lp);
            return 1;
        }

        if (lp->drag_over_dock && lp->dragged_app && lp->server && lp->server->dock) {
            dock_pin_app(lp->server->dock, lp->dragged_app->name, lp->dragged_app->exec,
                         lp->dragged_app->icon_name, lp->dragged_app->icon_surface);
            launchpad_cancel_drag(lp);
            launchpad_render(lp);
            return 1;
        }
        if (lp->drop_target_idx >= 0 && lp->drop_target_idx < lp->item_count &&
            lp->drag_source_idx >= 0 && lp->drag_source_idx < lp->item_count &&
            lp->dragged_app && !lp->search_query[0]) {
            int src = lp->drag_source_idx;
            int dst = lp->drop_target_idx;
            if (lp->items[dst].type == LP_ITEM_FOLDER && lp->items[dst].folder) {
                lp_folder_t *f = lp->items[dst].folder;
                if (f->app_count < LAUNCHPAD_MAX_FOLDER_ITEMS) {
                    f->apps[f->app_count++] = lp->dragged_app;
                    for (int i = src; i < lp->item_count - 1; i++) lp->items[i] = lp->items[i + 1];
                    lp->item_count--;
                    launchpad_save_layout(lp);
                    filter_items(lp);
                }
            } else if (lp->items[dst].type == LP_ITEM_APP && lp->items[dst].app && src != dst) {
                lp_folder_t *f = calloc(1, sizeof(*f));
                snprintf(f->name, sizeof(f->name), "Folder");
                f->apps[0] = lp->items[dst].app;
                f->apps[1] = lp->dragged_app;
                f->app_count = 2;
                lp->items[dst] = (lp_item_t){ .type = LP_ITEM_FOLDER, .folder = f };
                for (int i = src; i < lp->item_count - 1; i++) lp->items[i] = lp->items[i + 1];
                lp->item_count--;
                launchpad_save_layout(lp);
                filter_items(lp);
            }
        }
        launchpad_cancel_drag(lp);
        launchpad_render(lp);
        return 1;
    }

    bool had_cand = (lp->drag_candidate != NULL || lp->drag_folder_candidate != NULL);
    int src = lp->drag_source_idx;
    bool from_folder = lp->drag_from_folder;
    lp_folder_t *src_folder = lp->drag_source_folder;
    launchpad_cancel_drag(lp);
    if (had_cand && from_folder && src_folder && src >= 0 && src < src_folder->app_count) {
        app_launch_command(src_folder->apps[src]->exec);
        lp_request_close(lp);
        return 1;
    }
    if (had_cand && !from_folder && src >= 0 && src < lp->filtered_count) {
        if (lp->filtered_items[src].type == LP_ITEM_FOLDER) {
            launchpad_open_folder(lp, lp->filtered_items[src].folder, true);
        } else if (lp->filtered_items[src].app) {
            app_launch_command(lp->filtered_items[src].app->exec);
            lp_request_close(lp);
        }
        return 1;
    }
    (void)x; (void)y;
    return 0;
}

bool launchpad_handle_click(aurade_launchpad_t *lp, double x, double y) {
    if (!launchpad_handle_press(lp, x, y)) return false;
    launchpad_handle_release(lp, x, y);
    return true;
}

bool launchpad_handle_key(aurade_launchpad_t *lp, uint32_t keyval, bool pressed) {
    if (!lp || !lp->active || !pressed) return false;

    if (lp->open_folder) {
        if (lp->folder_renaming) {
            if (keyval == XKB_KEY_Return || keyval == XKB_KEY_KP_Enter) {
                if (lp->folder_rename_buf[0]) {
                    snprintf(lp->open_folder->name, sizeof(lp->open_folder->name), "%s", lp->folder_rename_buf);
                    launchpad_save_layout(lp);
                    lp_invalidate_page_cache(lp);
                    launchpad_render(lp);
                }
                lp->folder_renaming = false;
                launchpad_render_folder(lp);
                return true;
            }
            if (keyval == XKB_KEY_Escape) {
                lp->folder_renaming = false;
                launchpad_render_folder(lp);
                return true;
            }
            if (keyval == XKB_KEY_BackSpace) {
                size_t l = strlen(lp->folder_rename_buf);
                if (l > 0) lp->folder_rename_buf[l - 1] = '\0';
                launchpad_render_folder(lp);
                return true;
            }
            uint32_t cp = xkb_keysym_to_utf32(keyval);
            if (cp >= 32) {
                size_t l = strlen(lp->folder_rename_buf);
                if (l + 4 < sizeof(lp->folder_rename_buf)) {
                    gchar gbuf[8];
                    int gl = g_unichar_to_utf8((gunichar)cp, gbuf);
                    if (gl > 0) {
                        memcpy(lp->folder_rename_buf + l, gbuf, (size_t)gl);
                        lp->folder_rename_buf[l + gl] = '\0';
                        launchpad_render_folder(lp);
                    }
                }
            }
            return true;
        }
        if (keyval == XKB_KEY_Escape) {
            launchpad_close_folder(lp, true);
            return true;
        }
        return true;
    }

    if (keyval == XKB_KEY_Escape) {
        if (lp->search_query[0]) {
            lp->search_query[0] = '\0';
            lp->search_sel_idx = -1;
            trigger_file_search(lp);
            filter_items(lp);
            launchpad_render(lp);
            return true;
        }
        lp_request_close(lp);
        return true;
    }

    if (lp->search_query[0]) {
        lp_geom_t g;
        lp_compute_geom(lp, &g);
        int calc_offset = g.has_calc ? 1 : 0;
        int shown_apps = lp->filtered_count > g.max_search_apps ? g.max_search_apps : lp->filtered_count;
        int fcnt = lp->file_count > g.max_search_files ? g.max_search_files : lp->file_count;
        int total_res = calc_offset + shown_apps + fcnt;

        if (keyval == XKB_KEY_Down) {
            if (total_res > 0) {
                lp->search_sel_idx = (lp->search_sel_idx + 1) % total_res;
                launchpad_render(lp);
            }
            return true;
        }
        if (keyval == XKB_KEY_Up) {
            if (total_res > 0) {
                lp->search_sel_idx = (lp->search_sel_idx <= 0) ? (total_res - 1) : (lp->search_sel_idx - 1);
                launchpad_render(lp);
            }
            return true;
        }
        if (keyval == XKB_KEY_Return || keyval == XKB_KEY_KP_Enter) {
            int sel = (lp->search_sel_idx >= 0 && lp->search_sel_idx < total_res) ? lp->search_sel_idx : 0;
            if (g.has_calc && sel == 0) {
                const char *argv[] = { "wl-copy", g.calc_result, NULL };
                app_launch_argv(argv);
                snprintf(lp->search_query, sizeof(lp->search_query), "%s", g.calc_result);
                lp->search_sel_idx = 0;
                trigger_file_search(lp);
                filter_items(lp);
                launchpad_render(lp);
                return true;
            }
            int app_idx = sel - calc_offset;
            if (app_idx >= 0 && app_idx < shown_apps && lp->filtered_items[app_idx].app) {
                app_launch_command(lp->filtered_items[app_idx].app->exec);
                lp_request_close(lp);
            } else if (app_idx >= shown_apps && app_idx - shown_apps < fcnt) {
                char fpath[512] = "";
                pthread_mutex_lock(&lp->file_lock);
                int fi = app_idx - shown_apps;
                if (fi < lp->file_count) snprintf(fpath, sizeof(fpath), "%s", lp->file_results[fi].full_path);
                pthread_mutex_unlock(&lp->file_lock);
                if (fpath[0]) {
                    const char *argv[] = { "xdg-open", fpath, NULL };
                    app_launch_argv(argv);
                    lp_request_close(lp);
                }
            }
            return true;
        }
    } else {
        if (keyval == XKB_KEY_Left) { launchpad_switch_page(lp, lp->current_page - 1, true); return true; }
        if (keyval == XKB_KEY_Right) { launchpad_switch_page(lp, lp->current_page + 1, true); return true; }
    }

    if (keyval == XKB_KEY_BackSpace) {
        size_t l = strlen(lp->search_query);
        if (l > 0) {
            do { l--; } while (l > 0 && (((unsigned char)lp->search_query[l]) & 0xC0) == 0x80);
            lp->search_query[l] = '\0';
            lp->search_sel_idx = lp->search_query[0] ? 0 : -1;
            trigger_file_search(lp);
            filter_items(lp);
            launchpad_render(lp);
        }
        return true;
    }

    uint32_t cp = xkb_keysym_to_utf32(keyval);
    if (cp >= 32) {
        size_t l = strlen(lp->search_query);
        if (l + 4 < sizeof(lp->search_query)) {
            gchar gbuf[8];
            int gl = g_unichar_to_utf8((gunichar)cp, gbuf);
            if (gl > 0) {
                memcpy(lp->search_query + l, gbuf, (size_t)gl);
                lp->search_query[l + gl] = '\0';
                lp->search_sel_idx = 0;
                trigger_file_search(lp);
                filter_items(lp);
                launchpad_render(lp);
            }
        }
        return true;
    }
    return false;
}

void launchpad_refresh(aurade_launchpad_t *lp) {
    if (!lp) return;
    launchpad_load_layout(lp);
    filter_items(lp);
    if (lp->active) {
        launchpad_setup_scene(lp);
        launchpad_render(lp);
        if (lp->open_folder) launchpad_render_folder(lp);
    }
}

void launchpad_destroy(aurade_launchpad_t *lp) {
    if (!lp) return;
    lp_free_folders(lp);
    for (int i = 0; i < 32; i++) {
        if (lp->page_cache[i]) {
            cairo_surface_destroy(lp->page_cache[i]);
            lp->page_cache[i] = NULL;
        }
    }
    if (lp->chrome_cache) cairo_surface_destroy(lp->chrome_cache);
    if (lp->folder_bg_cache) cairo_surface_destroy(lp->folder_bg_cache);
    if (lp->tree) wlr_scene_node_destroy(&lp->tree->node);
    if (lp->drag_scene_buffer) wlr_scene_node_destroy(&lp->drag_scene_buffer->node);
    if (lp->buffer) wlr_buffer_drop(&lp->buffer->base);
    if (lp->folder_buffer) wlr_buffer_drop(&lp->folder_buffer->base);
    if (lp->drag_buffer) wlr_buffer_drop(&lp->drag_buffer->base);
    pthread_mutex_destroy(&lp->file_lock);
    free(lp);
}
