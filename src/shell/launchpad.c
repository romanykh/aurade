#include "launchpad.h"
#include "topbar.h"
#include <glib.h>
#include "dock.h"
#include "desktop_icons.h"
#include "wallpaper.h"
#include "topbar.h"
#include "notifications.h"
#include "../util/apps.h"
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
    double sort_x, sort_y, sort_w, sort_h;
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
    const style_rule_t *sr_lp = lp->server ? styles_get(lp->server->styles, "launchpad", STYLE_STATE_NORMAL) : NULL;
    bool css_window = sr_lp && (sr_lp->has_position || sr_lp->has_width || sr_lp->has_height);
    g->window_mode = lp_is_window_mode(lp) || css_window;

    if (g->window_mode) {
        double top_res = TOPBAR_HEIGHT + 16.0;
        double bot_res = 104.0;
        double avail_h = sh - top_res - bot_res;
        double pad = 20.0;
        double search_h = 36.0;
        double search_gap = 18.0;

        double max_w = (sr_lp && sr_lp->has_width) ? fmin((double)sr_lp->width, sw - 24.0) : fmin(860.0, sw - 72.0);
        double max_h = (sr_lp && sr_lp->has_height) ? fmin((double)sr_lp->height, sh - 60.0) : fmin(560.0, avail_h);
        if (max_w < 340.0) max_w = fmin(340.0, sw - 24.0);
        if (max_h < 240.0) max_h = fmin(240.0, sh - 60.0);

        int max_cols = (max_w < 430.0) ? 4 : ((max_w < 620.0) ? 5 : 6);
        int max_rows = 4;
        bool fixed_size = (sr_lp && (sr_lp->has_width || sr_lp->has_height)) || (lp->search_query[0] != '\0');

        int use_cols = max_cols;
        int use_rows = max_rows;
        double bottom_pad = pad;

        if (!fixed_size) {
            int cnt = lp->item_count > 0 ? lp->item_count : 1;
            use_cols = (cnt < max_cols) ? cnt : max_cols;
            if (use_cols < 3) use_cols = 3;
            use_rows = (cnt + use_cols - 1) / use_cols;
            if (use_rows < 1) use_rows = 1;
            if (use_rows > max_rows) use_rows = max_rows;
            bool has_pages = (cnt > use_cols * use_rows);
            bottom_pad = has_pages ? 34.0 : pad;

            double ideal_cw = fmin(132.0, (max_w - 2.0 * pad) / (double)use_cols);
            double ideal_ch = fmin(104.0, (max_h - pad - search_h - search_gap - bottom_pad) / (double)use_rows);
            if (ideal_cw < 84.0) ideal_cw = 84.0;
            if (ideal_ch < 84.0) ideal_ch = 84.0;

            g->win_w = floor(2.0 * pad + ideal_cw * (double)use_cols);
            g->win_h = floor(pad + search_h + search_gap + ideal_ch * (double)use_rows + bottom_pad);
            if (g->win_w > max_w) g->win_w = floor(max_w);
            if (g->win_h > max_h) g->win_h = floor(max_h);
        } else {
            g->win_w = floor(max_w);
            g->win_h = floor(max_h);
            bool has_pages = (lp->item_count > use_cols * use_rows);
            bottom_pad = has_pages ? 34.0 : pad;
        }

        g->win_x = floor((sw - g->win_w) * 0.5);
        g->win_y = floor(top_res + (avail_h - g->win_h) * 0.5);
        if (g->win_y < top_res) g->win_y = top_res;

        if (sr_lp && sr_lp->has_position) {
            double ml = sr_lp->has_margin_left ? (double)sr_lp->margin_left : 12.0;
            double mr = sr_lp->has_margin_right ? (double)sr_lp->margin_right : 12.0;
            double mt = sr_lp->has_margin_top ? (double)sr_lp->margin_top : 12.0;
            double mb = sr_lp->has_margin_bottom ? (double)sr_lp->margin_bottom : 72.0;
            if (sr_lp->position == STYLE_POS_BOTTOM_LEFT) {
                g->win_x = floor(ml);
                g->win_y = floor(sh - g->win_h - mb);
            } else if (sr_lp->position == STYLE_POS_BOTTOM_RIGHT) {
                g->win_x = floor(sw - g->win_w - mr);
                g->win_y = floor(sh - g->win_h - mb);
            } else if (sr_lp->position == STYLE_POS_TOP_LEFT) {
                g->win_x = floor(ml);
                g->win_y = floor(TOPBAR_HEIGHT + mt);
            } else if (sr_lp->position == STYLE_POS_TOP_RIGHT) {
                g->win_x = floor(sw - g->win_w - mr);
                g->win_y = floor(TOPBAR_HEIGHT + mt);
            }
            if (g->win_x < 6.0) g->win_x = 6.0;
            if (g->win_y < 6.0) g->win_y = 6.0;
            if (g->win_x + g->win_w > sw - 6.0) g->win_x = sw - g->win_w - 6.0;
            if (g->win_y + g->win_h > sh - 6.0) g->win_y = sh - g->win_h - 6.0;
        }

        g->search_h = search_h;
        g->search_x = g->win_x + pad;
        g->search_y = g->win_y + pad;
        g->sort_w = 54.0;
        g->sort_h = g->search_h;
        g->search_w = g->win_w - 2.0 * pad - g->sort_w - 10.0;
        g->sort_x = g->search_x + g->search_w + 10.0;
        g->sort_y = g->search_y;

        g->clear_r = 9.0;
        g->clear_x = g->search_x + g->search_w - 18.0;
        g->clear_y = g->search_y + g->search_h * 0.5;

        double eff_bottom_pad = (sr_lp && sr_lp->has_pad_bottom) ? (double)sr_lp->pad_bottom : bottom_pad;
        g->grid_x = g->win_x + pad;
        g->grid_y = g->search_y + g->search_h + search_gap;
        g->grid_w = g->win_w - 2.0 * pad;
        g->grid_h = g->win_h - (g->grid_y - g->win_y) - eff_bottom_pad;
        g->cols = use_cols;
        g->rows = use_rows;
        double eff_ch = g->grid_h / (double)use_rows;
        g->icon_sz = (eff_ch < 98.0) ? 48.0 : 54.0;
        g->dots_y = g->win_y + g->win_h - 17.0;

        g->apps_y = g->grid_y + 22.0;
        g->apps_h = 180.0;
        g->files_y = g->apps_y + g->apps_h + 24.0;
        g->files_row_h = 34.0;
        g->max_search_apps = 12;
        g->max_search_files = (int)((g->win_y + g->win_h - pad - g->files_y) / g->files_row_h);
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
        g->sort_w = 56.0;
        g->sort_h = g->search_h;
        g->sort_x = g->search_x + g->search_w + 10.0;
        g->sort_y = g->search_y;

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
            free(lp->items[i].folder);
            lp->items[i].folder = NULL;
        }
    }
    lp->item_count = 0;
}

static void lp_char_rank(gunichar ch, int *out_bucket, uint32_t *out_key) {
    ch = g_unichar_tolower(ch);
    if ((ch >= 'a' && ch <= 'z') || (ch >= 0x00C0u && ch <= 0x024Fu && g_unichar_isalpha(ch))) {
        *out_bucket = 0;
        *out_key = (uint32_t)ch;
        return;
    }
    if (ch >= 0x0400u && ch <= 0x04FFu) {
        *out_bucket = 1;
        uint32_t r = 1000u + (uint32_t)ch;
        switch (ch) {
            case 0x0430u: r = 10; break;  // а
            case 0x0431u: r = 20; break;  // б
            case 0x0432u: r = 30; break;  // в
            case 0x0433u: r = 40; break;  // г
            case 0x0491u: r = 45; break;  // ґ
            case 0x0434u: r = 50; break;  // д
            case 0x0435u: r = 60; break;  // е
            case 0x0454u: r = 65; break;  // є
            case 0x0451u: r = 67; break;  // ё
            case 0x0436u: r = 70; break;  // ж
            case 0x0437u: r = 80; break;  // з
            case 0x0438u: r = 90; break;  // и
            case 0x0456u: r = 95; break;  // і
            case 0x0457u: r = 97; break;  // ї
            case 0x0439u: r = 100; break; // й
            case 0x043Au: r = 110; break; // к
            case 0x043Bu: r = 120; break; // л
            case 0x043Cu: r = 130; break; // м
            case 0x043Du: r = 140; break; // н
            case 0x043Eu: r = 150; break; // о
            case 0x043Fu: r = 160; break; // п
            case 0x0440u: r = 170; break; // р
            case 0x0441u: r = 180; break; // с
            case 0x0442u: r = 190; break; // т
            case 0x0443u: r = 200; break; // у
            case 0x0444u: r = 210; break; // ф
            case 0x0445u: r = 220; break; // х
            case 0x0446u: r = 230; break; // ц
            case 0x0447u: r = 240; break; // ч
            case 0x0448u: r = 250; break; // ш
            case 0x0449u: r = 260; break; // щ
            case 0x044Au: r = 270; break; // ъ
            case 0x044Bu: r = 280; break; // ы
            case 0x044Cu: r = 290; break; // ь
            case 0x044Du: r = 300; break; // э
            case 0x044Eu: r = 310; break; // ю
            case 0x044Fu: r = 320; break; // я
            default: break;
        }
        *out_key = r;
        return;
    }
    if (ch >= '0' && ch <= '9') {
        *out_bucket = 2;
        *out_key = (uint32_t)ch;
        return;
    }
    *out_bucket = 3;
    *out_key = (uint32_t)ch;
}

static int lp_cmp_names(const char *a, const char *b) {
    const char *pa = a ? a : "";
    const char *pb = b ? b : "";
    while (*pa && *pb) {
        gunichar ca = g_utf8_get_char_validated(pa, -1);
        gunichar cb = g_utf8_get_char_validated(pb, -1);
        if (ca == (gunichar)-1 || ca == (gunichar)-2) ca = (unsigned char)*pa++;
        else pa = g_utf8_next_char(pa);
        if (cb == (gunichar)-1 || cb == (gunichar)-2) cb = (unsigned char)*pb++;
        else pb = g_utf8_next_char(pb);

        int ba = 0, bb = 0;
        uint32_t ka = 0, kb = 0;
        lp_char_rank(ca, &ba, &ka);
        lp_char_rank(cb, &bb, &kb);
        if (ba != bb) return (ba < bb) ? -1 : 1;
        if (ka != kb) return (ka < kb) ? -1 : 1;
    }
    if (*pa != *pb) return (*pa == '\0') ? -1 : 1;
    return strcmp(a ? a : "", b ? b : "");
}

static const char *lp_item_display_name(const lp_item_t *it) {
    if (!it) return "";
    if (it->type == LP_ITEM_FOLDER && it->folder) return it->folder->name;
    if (it->type == LP_ITEM_APP && it->app) return it->app->name;
    return "";
}

static int lp_cmp_items_by_name(const void *a, const void *b) {
    return lp_cmp_names(lp_item_display_name((const lp_item_t *)a),
                        lp_item_display_name((const lp_item_t *)b));
}

static int lp_cmp_apps_by_name(const void *a, const void *b) {
    const desktop_app_t *const *da = (const desktop_app_t *const *)a;
    const desktop_app_t *const *db = (const desktop_app_t *const *)b;
    return lp_cmp_names((*da) ? (*da)->name : "", (*db) ? (*db)->name : "");
}

static void lp_sort_by_name(aurade_launchpad_t *lp) {
    if (!lp) return;
    if (lp->item_count > 1) {
        qsort(lp->items, (size_t)lp->item_count, sizeof(lp_item_t), lp_cmp_items_by_name);
    }
    for (int i = 0; i < lp->item_count; i++) {
        if (lp->items[i].type == LP_ITEM_FOLDER && lp->items[i].folder && lp->items[i].folder->app_count > 1) {
            qsort(lp->items[i].folder->apps, (size_t)lp->items[i].folder->app_count,
                  sizeof(desktop_app_t *), lp_cmp_apps_by_name);
        }
    }
}

void launchpad_load_layout(aurade_launchpad_t *lp) {
    if (!lp || !lp->server || !lp->server->apps) return;
    lp_free_folders(lp);
    lp->hidden_count = 0;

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
            if (strcmp(type_s, "hidden") == 0) {
                struct json_object *an = NULL, *ae = NULL;
                const char *nm = json_object_object_get_ex(obj, "name", &an) ? json_object_get_string(an) : "";
                const char *ex = json_object_object_get_ex(obj, "exec", &ae) ? json_object_get_string(ae) : "";
                if (lp->hidden_count < 128) {
                    snprintf(lp->hidden_names[lp->hidden_count], sizeof(lp->hidden_names[0]), "%s", nm ? nm : "");
                    snprintf(lp->hidden_execs[lp->hidden_count], sizeof(lp->hidden_execs[0]), "%s", ex ? ex : "");
                    lp->hidden_count++;
                }
                desktop_app_t *found = find_app_by_name_or_exec(lp, nm, ex);
                if (found) {
                    int aidx = (int)(found - apps->apps);
                    if (aidx >= 0 && aidx < apps->count) used[aidx] = true;
                }
            } else if (strcmp(type_s, "folder") == 0) {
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
    if (!root) {
        lp_sort_by_name(lp);
    }
    struct stat lst;
    lp->layout_mtime = (stat(path, &lst) == 0) ? lst.st_mtime : 0;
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
    for (int i = 0; i < lp->hidden_count; i++) {
        struct json_object *obj = json_object_new_object();
        json_object_object_add(obj, "type", json_object_new_string("hidden"));
        json_object_object_add(obj, "name", json_object_new_string(lp->hidden_names[i]));
        json_object_object_add(obj, "exec", json_object_new_string(lp->hidden_execs[i]));
        json_object_array_add(arr, obj);
    }
    json_object_to_file_ext(path, arr, JSON_C_TO_STRING_PRETTY);
    json_object_put(arr);
    struct stat lst;
    if (stat(path, &lst) == 0) lp->layout_mtime = lst.st_mtime;
}

static void lp_invalidate_page_cache(aurade_launchpad_t *lp) { (void)lp; }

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

    glass_element_t glp = lp->server ? lp->server->config.glass_launchpad : (glass_element_t){ 0.85, 1.0, false };
    if (lp->bg_scene_buffer) {
        wlr_scene_node_set_enabled(&lp->bg_scene_buffer->node, false);
    }

    if (!lp->win_blur_node) {
        lp->win_blur_node = wlr_scene_blur_create(lp->tree, g.window_mode ? (int)g.win_w : sw, g.window_mode ? (int)g.win_h : sh);
    }
    if (lp->win_blur_node) {
        if (g.window_mode) {
            wlr_scene_blur_set_size(lp->win_blur_node, (int)g.win_w, (int)g.win_h);
            wlr_scene_blur_set_corner_radius(lp->win_blur_node, (int)LP_WIN_RADIUS);
            wlr_scene_blur_set_liquid_glass(lp->win_blur_node, lp->server->config.liquid_glass);
            wlr_scene_blur_set_strength(lp->win_blur_node, (float)glp.blur);
            wlr_scene_node_set_position(&lp->win_blur_node->node, (int)g.win_x, (int)g.win_y);
            wlr_scene_node_set_enabled(&lp->win_blur_node->node, true);
        } else if (glp.blur > 0.01) {
            wlr_scene_blur_set_size(lp->win_blur_node, sw, sh);
            wlr_scene_blur_set_corner_radius(lp->win_blur_node, 0);
            wlr_scene_blur_set_liquid_glass(lp->win_blur_node, false);
            wlr_scene_blur_set_strength(lp->win_blur_node, (float)glp.blur);
            wlr_scene_node_set_position(&lp->win_blur_node->node, 0, 0);
            wlr_scene_node_set_enabled(&lp->win_blur_node->node, true);
        } else {
            wlr_scene_node_set_enabled(&lp->win_blur_node->node, false);
        }
    }

    int fg_w = g.window_mode ? ((int)ceil(g.win_w) + 32) : sw;
    int fg_h = g.window_mode ? ((int)ceil(g.win_h) + 32) : sh;
    int fg_x = g.window_mode ? ((int)floor(g.win_x) - 16) : 0;
    int fg_y = g.window_mode ? ((int)floor(g.win_y) - 16) : 0;

    if (!lp->fg_scene_buffer) {
        lp->fg_scene_buffer = wlr_scene_buffer_create(lp->tree, NULL);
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
    if (!lp->folder_scene_buffer) {
        lp->folder_scene_buffer = wlr_scene_buffer_create(lp->tree, NULL);
        wlr_scene_node_set_enabled(&lp->folder_scene_buffer->node, false);
    }
    if (lp->fg_scene_buffer) wlr_scene_node_raise_to_top(&lp->fg_scene_buffer->node);
    if (lp->folder_dim_rect) wlr_scene_node_raise_to_top(&lp->folder_dim_rect->node);
    if (lp->folder_scene_buffer) wlr_scene_node_raise_to_top(&lp->folder_scene_buffer->node);
}

static void nvg_lp_draw_app_icon(NVGcontext *vg, desktop_app_t *app, float cx, float cy, float sz, float alpha) {
    if (!app) return;
    int img = app->icon_surface ? nvg_icon_image_from_aura(vg, app->icon_surface) : 0;
    float x = cx - sz * 0.5f;
    float y = cy - sz * 0.5f;
    if (img > 0) {
        NVGpaint ip = nvgImagePattern(vg, x, y, sz, sz, 0.0f, img, alpha);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, sz, sz, sz * 0.22f);
        nvgFillPaint(vg, ip);
        nvgFill(vg);
    } else {
        NVGpaint bg = nvgLinearGradient(vg, x, y, x, y + sz,
                                        nvgRGBAf(0.28f, 0.44f, 0.86f, 0.94f * alpha),
                                        nvgRGBAf(0.18f, 0.26f, 0.54f, 0.94f * alpha));
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, sz, sz, sz * 0.24f);
        nvgFillPaint(vg, bg);
        nvgFill(vg);
        char init[2] = { app->name[0] ? app->name[0] : 'A', '\0' };
        nvg_draw_text(vg, init, sz * 0.42f, true, 1.0f, 1.0f, 1.0f, 0.96f * alpha, cx, cy, true, true);
    }
}

static void nvg_lp_draw_folder_icon(NVGcontext *vg, lp_folder_t *f, float cx, float cy, float sz, bool dark, float alpha) {
    if (!f) return;
    float x = cx - sz * 0.5f;
    float y = cy - sz * 0.5f;
    float r = sz * 0.24f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, sz, sz, r);
    nvgFillColor(vg, dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.14f * alpha) : nvgRGBAf(0.10f, 0.12f, 0.18f, 0.12f * alpha));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.24f : 0.45f) * alpha));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    float pad = sz * 0.13f;
    float inner = sz - pad * 2.0f;
    float gap = inner * 0.08f;
    float cell = (inner - gap * 2.0f) / 3.0f;
    int max_n = f->app_count < 9 ? f->app_count : 9;
    for (int i = 0; i < max_n; i++) {
        int rr = i / 3;
        int cc = i % 3;
        float icx = x + pad + cc * (cell + gap) + cell * 0.5f;
        float icy = y + pad + rr * (cell + gap) + cell * 0.5f;
        nvg_lp_draw_app_icon(vg, f->apps[i], icx, icy, cell, alpha);
    }
}

static void nvg_lp_draw_centered_label(NVGcontext *vg, const char *text, float size, bool bold,
                                       float r, float g, float b, float a,
                                       float cx, float y, float max_w, bool shadow) {
    if (!text || !*text) return;
    float tw = nvg_text_width(vg, text, size, bold);
    if (tw <= max_w) {
        if (shadow) {
            nvg_draw_text_shadowed(vg, text, size, bold, r, g, b, a, 0.55f * a, cx, y, true, true);
        } else {
            nvg_draw_text(vg, text, size, bold, r, g, b, a, cx, y, true, true);
        }
    } else {
        if (shadow) {
            nvg_draw_text_clamped(vg, text, size, bold, 0.0f, 0.0f, 0.0f, 0.55f * a,
                                  cx - max_w * 0.5f, y + 1.0f, max_w);
        }
        nvg_draw_text_clamped(vg, text, size, bold, r, g, b, a, cx - max_w * 0.5f, y, max_w);
    }
}

void launchpad_render(aurade_launchpad_t *lp) {
    if (!lp) return;
    lp->needs_render = false;
    int sw = lp->screen_width > 0 ? lp->screen_width : 1920;
    int sh = lp->screen_height > 0 ? lp->screen_height : 1080;

    lp_geom_t g;
    lp_compute_geom(lp, &g);
    int fg_w = g.window_mode ? ((int)ceil(g.win_w) + 32) : sw;
    int fg_h = g.window_mode ? ((int)ceil(g.win_h) + 32) : sh;
    double off_x = g.window_mode ? (floor(g.win_x) - 16.0) : 0.0;
    double off_y = g.window_mode ? (floor(g.win_y) - 16.0) : 0.0;

    bool dark = lp_is_dark(lp);

    if (nvg_renderer_available() && lp->fg_scene_buffer) {
        if (!lp->nvg_buf) {
            lp->nvg_buf = nvg_buffer_create(fg_w, fg_h);
        } else if (lp->nvg_buf->width != fg_w || lp->nvg_buf->height != fg_h) {
            nvg_buffer_resize(lp->nvg_buf, fg_w, fg_h);
        }
        if (g.window_mode && lp->active && lp->progress >= 0.99) {
            wlr_scene_buffer_set_dest_size(lp->fg_scene_buffer, fg_w, fg_h);
            wlr_scene_node_set_position(&lp->fg_scene_buffer->node, (int)off_x, (int)off_y);
            if (lp->win_blur_node) {
                wlr_scene_blur_set_size(lp->win_blur_node, (int)g.win_w, (int)g.win_h);
                wlr_scene_node_set_position(&lp->win_blur_node->node, (int)g.win_x, (int)g.win_y);
            }
        }
        NVGcontext *vg = lp->nvg_buf ? nvg_buffer_begin(lp->nvg_buf) : NULL;
        if (vg) {
            const style_rule_t *sr_lp = lp->server ? styles_get(lp->server->styles, "launchpad", STYLE_STATE_NORMAL) : NULL;
            const style_rule_t *sr_lps = lp->server ? styles_get(lp->server->styles, "launchpad-search", STYLE_STATE_NORMAL) : NULL;
            float tr = (sr_lp && sr_lp->has_color) ? sr_lp->color.r : (dark ? 1.0f : 0.10f);
            float tg = (sr_lp && sr_lp->has_color) ? sr_lp->color.g : (dark ? 1.0f : 0.12f);
            float tb = (sr_lp && sr_lp->has_color) ? sr_lp->color.b : (dark ? 1.0f : 0.16f);

            nvgSave(vg);
            nvgTranslate(vg, (float)-off_x, (float)-off_y);

            // 1. Background / Window container
            if (g.window_mode) {
                float win_r = (sr_lp && sr_lp->has_border_radius) ? sr_lp->border_radius : (float)LP_WIN_RADIUS;
                nvg_draw_drop_shadow(vg, (float)g.win_x, (float)g.win_y, (float)g.win_w, (float)g.win_h,
                                     win_r, 12.0f, 0.34f);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, (float)g.win_x, (float)g.win_y, (float)g.win_w, (float)g.win_h, win_r);
                if (sr_lp && sr_lp->has_bg_grad) {
                    nvgFillPaint(vg, nvgLinearGradient(vg, (float)g.win_x, (float)g.win_y,
                                                       (float)g.win_x, (float)(g.win_y + g.win_h),
                                                       nvgRGBAf(sr_lp->bg_grad_start.r, sr_lp->bg_grad_start.g,
                                                                sr_lp->bg_grad_start.b, sr_lp->bg_grad_start.a),
                                                       nvgRGBAf(sr_lp->bg_grad_end.r, sr_lp->bg_grad_end.g,
                                                                sr_lp->bg_grad_end.b, sr_lp->bg_grad_end.a)));
                } else if (sr_lp && sr_lp->has_bg) {
                    nvgFillColor(vg, nvgRGBAf(sr_lp->bg.r, sr_lp->bg.g, sr_lp->bg.b, sr_lp->bg.a));
                } else {
                    NVGpaint bg = nvgLinearGradient(vg, (float)g.win_x, (float)g.win_y,
                                                    (float)g.win_x, (float)(g.win_y + g.win_h),
                                                    dark ? nvgRGBAf(0.10f, 0.11f, 0.16f, 0.76f)
                                                         : nvgRGBAf(0.99f, 0.99f, 1.0f, 0.78f),
                                                    dark ? nvgRGBAf(0.06f, 0.07f, 0.11f, 0.84f)
                                                         : nvgRGBAf(0.92f, 0.94f, 0.98f, 0.85f));
                    nvgFillPaint(vg, bg);
                }
                nvgFill(vg);
                style_color_t lp_bd = (sr_lp && sr_lp->has_border_color) ? sr_lp->border_color : (style_color_t){1.0f, 1.0f, 1.0f, dark ? 0.20f : 0.72f};
                nvgStrokeColor(vg, nvgRGBAf(lp_bd.r, lp_bd.g, lp_bd.b, lp_bd.a));
                nvgStrokeWidth(vg, (sr_lp && sr_lp->has_border_width) ? sr_lp->border_width : 1.2f);
                nvgStroke(vg);

                if (!lp->search_query[0]) {
                    float div_y = (float)(g.search_y + g.search_h + 11.0);
                    nvgBeginPath(vg);
                    nvgMoveTo(vg, (float)(g.win_x + 22.0), div_y);
                    nvgLineTo(vg, (float)(g.win_x + g.win_w - 22.0), div_y);
                    nvgStrokeColor(vg, nvgRGBAf(tr, tg, tb, dark ? 0.07f : 0.08f));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);
                }
            } else {
                glass_element_t glp = lp->server ? lp->server->config.glass_launchpad : (glass_element_t){ 0.85, 1.0, false };
                nvgBeginPath(vg);
                nvgRect(vg, 0.0f, 0.0f, (float)sw, (float)sh);
                if (sr_lp && sr_lp->has_bg_grad) {
                    nvgFillPaint(vg, nvgLinearGradient(vg, 0, 0, 0, (float)sh,
                                                       nvgRGBAf(sr_lp->bg_grad_start.r, sr_lp->bg_grad_start.g,
                                                                sr_lp->bg_grad_start.b, sr_lp->bg_grad_start.a),
                                                       nvgRGBAf(sr_lp->bg_grad_end.r, sr_lp->bg_grad_end.g,
                                                                sr_lp->bg_grad_end.b, sr_lp->bg_grad_end.a)));
                } else if (sr_lp && sr_lp->has_bg) {
                    nvgFillColor(vg, nvgRGBAf(sr_lp->bg.r, sr_lp->bg.g, sr_lp->bg.b, sr_lp->bg.a));
                } else if (!lp->server || glp.blur <= 0.01) {
                    nvgFillColor(vg, nvgRGBAf(dark ? 0.04f : 0.86f, dark ? 0.05f : 0.88f, dark ? 0.09f : 0.93f, (float)glp.opacity));
                } else {
                    nvgFillColor(vg, nvgRGBAf(dark ? 0.02f : 0.95f, dark ? 0.03f : 0.96f, dark ? 0.06f : 0.98f, dark ? 0.50f : 0.34f));
                }
                nvgFill(vg);
            }

            // 2. Search Bar
            bool has_q = (lp->search_query[0] != '\0');
            float sr_r = (sr_lps && sr_lps->has_border_radius) ? sr_lps->border_radius : (float)(g.search_h * 0.5);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, (float)g.search_x, (float)g.search_y, (float)g.search_w, (float)g.search_h, sr_r);
            if (sr_lps && sr_lps->has_bg) {
                nvgFillColor(vg, nvgRGBAf(sr_lps->bg.r, sr_lps->bg.g, sr_lps->bg.b, sr_lps->bg.a));
            } else {
                nvgFillColor(vg, nvgRGBAf(dark ? 1.0f : 0.10f, dark ? 1.0f : 0.12f, dark ? 1.0f : 0.18f,
                                          dark ? (has_q ? 0.10f : 0.09f) : (has_q ? 0.08f : 0.07f)));
            }
            nvgFill(vg);
            if (sr_lps && sr_lps->has_border_color) {
                nvgStrokeColor(vg, nvgRGBAf(sr_lps->border_color.r, sr_lps->border_color.g,
                                            sr_lps->border_color.b, sr_lps->border_color.a));
            } else {
                nvgStrokeColor(vg, nvgRGBAf(dark ? 1.0f : 0.20f, dark ? 1.0f : 0.25f, dark ? 1.0f : 0.35f, has_q ? 0.35f : 0.18f));
            }
            nvgStrokeWidth(vg, (sr_lps && sr_lps->has_border_width) ? sr_lps->border_width : 1.0f);
            nvgStroke(vg);

            float mx = (float)(g.search_x + 18.0);
            float my = (float)(g.search_y + g.search_h * 0.5);
            nvg_draw_search_icon(vg, mx, my, 12.0f, nvgRGBAf(tr, tg, tb, 0.55f));

            if (!has_q) {
                nvg_draw_text_clamped(vg, "Search apps & files...", 13.5f, false, tr, tg, tb, 0.48f,
                                      (float)(g.search_x + 34.0), my, (float)(g.search_w - 50.0));
            } else {
                char qbuf[80];
                snprintf(qbuf, sizeof(qbuf), "%s|", lp->search_query);
                nvg_draw_text_clamped(vg, qbuf, 14.0f, false, tr, tg, tb, 0.96f,
                                      (float)(g.search_x + 34.0), my, (float)(g.search_w - 64.0));

                nvgBeginPath(vg);
                nvgCircle(vg, (float)g.clear_x, (float)g.clear_y, (float)g.clear_r);
                nvgFillColor(vg, nvgRGBAf(tr, tg, tb, lp->hover_clear_btn ? 0.28f : 0.15f));
                nvgFill(vg);
                nvgBeginPath(vg);
                nvgMoveTo(vg, (float)(g.clear_x - 3.5), (float)(g.clear_y - 3.5));
                nvgLineTo(vg, (float)(g.clear_x + 3.5), (float)(g.clear_y + 3.5));
                nvgMoveTo(vg, (float)(g.clear_x + 3.5), (float)(g.clear_y - 3.5));
                nvgLineTo(vg, (float)(g.clear_x - 3.5), (float)(g.clear_y + 3.5));
                nvgStrokeColor(vg, nvgRGBAf(tr, tg, tb, 0.85f));
                nvgStrokeWidth(vg, 1.4f);
                nvgStroke(vg);
            }

            // A-Z Sort Button next to Search Bar
            nvgBeginPath(vg);
            nvgRoundedRect(vg, (float)g.sort_x, (float)g.sort_y, (float)g.sort_w, (float)g.sort_h, (float)(g.sort_h * 0.5));
            nvgFillColor(vg, nvgRGBAf(dark ? 1.0f : 0.10f, dark ? 1.0f : 0.12f, dark ? 1.0f : 0.18f,
                                      dark ? (lp->hover_sort_btn ? 0.18f : 0.09f) : (lp->hover_sort_btn ? 0.14f : 0.07f)));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(dark ? 1.0f : 0.20f, dark ? 1.0f : 0.25f, dark ? 1.0f : 0.35f,
                                        lp->hover_sort_btn ? 0.40f : 0.18f));
            nvgStrokeWidth(vg, 1.0f);
            nvgStroke(vg);
            nvg_draw_text(vg, "A-Z", 12.0f, true, tr, tg, tb, lp->hover_sort_btn ? 0.98f : 0.78f,
                          (float)(g.sort_x + g.sort_w * 0.5), (float)(g.sort_y + g.sort_h * 0.5), true, true);

            // 3. Content
            if (has_q) {
                int calc_offset = g.has_calc ? 1 : 0;
                if (g.has_calc) {
                    nvg_draw_text(vg, "CALCULATOR", 11.0f, true, tr, tg, tb, 0.52f,
                                  (float)g.grid_x, (float)(g.grid_y + 6.0), false, true);
                    bool csel = (lp->search_sel_idx == 0 || lp->search_sel_idx == -1);
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, (float)g.grid_x, (float)g.calc_y, (float)g.grid_w, (float)g.calc_h, 14.0f);
                    nvgFillColor(vg, nvgRGBAf(0.28f, 0.56f, 1.0f, csel ? 0.26f : 0.14f));
                    nvgFill(vg);
                    nvgStrokeColor(vg, nvgRGBAf(0.45f, 0.72f, 1.0f, csel ? 0.55f : 0.22f));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);

                    float bx = (float)(g.grid_x + 12.0);
                    float by = (float)(g.calc_y + (g.calc_h - 32.0) * 0.5);
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, bx, by, 32.0f, 32.0f, 9.0f);
                    nvgFillColor(vg, nvgRGBAf(0.22f, 0.52f, 0.98f, 0.90f));
                    nvgFill(vg);
                    nvg_draw_text(vg, "=", 18.0f, true, 1.0f, 1.0f, 1.0f, 0.98f, bx + 16.0f, by + 16.0f, true, true);

                    char disp[160];
                    snprintf(disp, sizeof(disp), "%s  =  %s", lp->search_query, g.calc_result);
                    nvg_draw_text_clamped(vg, disp, 16.5f, true, tr, tg, tb, 0.98f,
                                          (float)(g.grid_x + 56.0), (float)(g.calc_y + g.calc_h * 0.5), (float)(g.grid_w - 210.0));
                    nvg_draw_text(vg, "Enter or click to copy", 11.5f, false, tr, tg, tb, 0.55f,
                                  (float)(g.grid_x + g.grid_w - 78.0), (float)(g.calc_y + g.calc_h * 0.5), true, true);
                }

                nvg_draw_text(vg, "APPLICATIONS", 11.0f, true, tr, tg, tb, 0.52f,
                              (float)g.grid_x, (float)((g.has_calc ? (g.apps_y - 20.0) : g.grid_y) + 6.0), false, true);

                int shown_apps = lp->filtered_count;
                if (shown_apps > g.max_search_apps) shown_apps = g.max_search_apps;
                int cols = g.cols;
                double cw = g.grid_w / cols;
                double ch = 92.0;

                if (shown_apps == 0) {
                    nvg_draw_text(vg, "No matching apps", 13.0f, false, tr, tg, tb, 0.45f,
                                  (float)g.grid_x, (float)(g.apps_y + 26.0), false, true);
                } else {
                    for (int i = 0; i < shown_apps; i++) {
                        int r = i / cols;
                        int c = i % cols;
                        float bx = (float)(g.grid_x + c * cw);
                        float by = (float)(g.apps_y + r * ch);
                        int gidx = calc_offset + i;
                        bool sel = (gidx == lp->search_sel_idx || i == lp->hovered_index);
                        if (sel) {
                            nvgBeginPath(vg);
                            nvgRoundedRect(vg, bx + 4.0f, by + 2.0f, (float)cw - 8.0f, (float)ch - 4.0f, 14.0f);
                            nvgFillColor(vg, nvgRGBAf(0.28f, 0.56f, 1.0f, (gidx == lp->search_sel_idx) ? 0.34f : 0.18f));
                            nvgFill(vg);
                        }
                        float isz = sel ? 52.0f : 48.0f;
                        nvg_lp_draw_app_icon(vg, lp->filtered_items[i].app, bx + (float)cw * 0.5f, by + 34.0f, isz, 1.0f);
                        nvg_lp_draw_centered_label(vg, lp->filtered_items[i].app->name, 11.5f, sel,
                                                   tr, tg, tb, 0.94f, bx + (float)cw * 0.5f, by + 74.0f,
                                                   (float)cw - 10.0f, !g.window_mode);
                    }
                }

                nvg_draw_text(vg, "FILES & FOLDERS", 11.0f, true, tr, tg, tb, 0.52f,
                              (float)g.grid_x, (float)(g.files_y - 14.0), false, true);

                pthread_mutex_lock(&lp->file_lock);
                int fcnt = lp->file_count;
                if (fcnt > g.max_search_files) fcnt = g.max_search_files;
                if (fcnt == 0) {
                    nvg_draw_text(vg, "No matching files in ~/Desktop, ~/Documents, ~/Downloads...", 12.5f,
                                  false, tr, tg, tb, 0.42f, (float)g.grid_x, (float)(g.files_y + 12.0), false, true);
                } else {
                    for (int i = 0; i < fcnt; i++) {
                        float ry = (float)(g.files_y + i * g.files_row_h);
                        int global_idx = calc_offset + shown_apps + i;
                        bool sel = (global_idx == lp->search_sel_idx || i == lp->hovered_file_idx);
                        if (sel) {
                            nvgBeginPath(vg);
                            nvgRoundedRect(vg, (float)g.grid_x, ry, (float)g.grid_w, (float)(g.files_row_h - 3.0), 10.0f);
                            nvgFillColor(vg, nvgRGBAf(0.28f, 0.56f, 1.0f, (global_idx == lp->search_sel_idx) ? 0.32f : 0.16f));
                            nvgFill(vg);
                        }
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, (float)(g.grid_x + 8.0), ry + 6.0f, 20.0f, 20.0f, 5.0f);
                        nvgFillColor(vg, lp->file_results[i].is_dir ? nvgRGBAf(0.32f, 0.68f, 1.0f, 0.88f)
                                                                    : nvgRGBAf(tr, tg, tb, 0.22f));
                        nvgFill(vg);

                        float row_cy = ry + (float)(g.files_row_h * 0.5) - 1.5f;
                        nvg_draw_text_clamped(vg, lp->file_results[i].name, 12.5f, true, tr, tg, tb, 0.95f,
                                              (float)(g.grid_x + 36.0), row_cy, (float)(g.grid_w * 0.42));
                        nvg_draw_text_clamped(vg, lp->file_results[i].display_path, 11.5f, false, tr, tg, tb, 0.55f,
                                              (float)(g.grid_x + g.grid_w * 0.48), row_cy, (float)(g.grid_w * 0.50 - 10.0));
                    }
                }
                pthread_mutex_unlock(&lp->file_lock);
            } else {
                // Paginated Grid of Apps & Folders (100% direct GPU rendering!)
                nvgSave(vg);
                nvgIntersectScissor(vg, (float)(g.grid_x - 8.0), (float)(g.grid_y - 8.0),
                                    (float)(g.grid_w + 16.0), (float)(g.grid_h + 16.0));

                for (int p = 0; p < lp->total_pages; p++) {
                    double page_off = ((double)p - lp->page_scroll) * (g.grid_w + 60.0);
                    if (fabs(page_off) > g.grid_w + 80.0) continue;

                    int start = p * g.per_page;
                    int end = start + g.per_page;
                    if (end > lp->filtered_count) end = lp->filtered_count;

                    for (int idx = start; idx < end; idx++) {
                        int local = idx - start;
                        int row = local / g.cols;
                        int col = local % g.cols;
                        float cx = (float)(g.grid_x + page_off + (col + 0.5) * g.cell_w);
                        float cy = (float)(g.grid_y + row * g.cell_h + g.cell_h * 0.42);
                        bool hov = (idx == lp->hovered_index);
                        bool drop_tgt = (lp->is_dragging && idx == lp->drop_target_idx &&
                                         (lp->drop_action == DROP_TARGET_FOLDER_CREATE ||
                                          lp->drop_action == DROP_TARGET_FOLDER_INSERT));
                        float item_a = (lp->is_dragging && !lp->drag_from_folder && idx == lp->drag_source_idx) ? 0.16f : 1.0f;

                        if (drop_tgt) {
                            float rsz = (float)(g.icon_sz + 18.0);
                            nvgBeginPath(vg);
                            nvgRoundedRect(vg, cx - rsz * 0.5f, cy - rsz * 0.5f, rsz, rsz, rsz * 0.24f);
                            nvgFillColor(vg, nvgRGBAf(0.35f, 0.65f, 1.0f, 0.22f));
                            nvgFill(vg);
                            nvgStrokeColor(vg, nvgRGBAf(0.45f, 0.75f, 1.0f, 0.78f));
                            nvgStrokeWidth(vg, 1.8f);
                            nvgStroke(vg);
                        } else if (hov) {
                            nvgBeginPath(vg);
                            nvgRoundedRect(vg, (float)(cx - g.cell_w * 0.44), (float)(g.grid_y + row * g.cell_h + 4.0),
                                           (float)(g.cell_w * 0.88), (float)(g.cell_h - 8.0), 16.0f);
                            nvgFillColor(vg, nvgRGBAf(tr, tg, tb, 0.11f));
                            nvgFill(vg);
                        }

                        lp_item_t *it = &lp->filtered_items[idx];
                        float isz = (float)g.icon_sz;
                        const char *label = "";
                        if (it->type == LP_ITEM_FOLDER && it->folder) {
                            nvg_lp_draw_folder_icon(vg, it->folder, cx, cy, isz, dark, item_a);
                            label = it->folder->name;
                        } else if (it->app) {
                            nvg_lp_draw_app_icon(vg, it->app, cx, cy, isz, item_a);
                            label = it->app->name;
                        }
                        float lbl_y = cy + isz * 0.5f + 15.0f;
                        nvg_lp_draw_centered_label(vg, label, 11.5f, false, tr, tg, tb, 0.94f * item_a,
                                                   cx, lbl_y, (float)(g.cell_w * 0.88), !g.window_mode);
                    }

                    // Draw Monet-colored vertical insertion bar for drag-and-drop reordering
                    if (lp->is_dragging && lp->drop_action == DROP_TARGET_REORDER &&
                        lp->drop_target_idx >= start && lp->drop_target_idx <= end && end > start) {
                        float acc_r = 0.28f, acc_g = 0.58f, acc_b = 1.0f;
                        nvg_get_accent_color(&acc_r, &acc_g, &acc_b);
                        float bx, by;
                        if (lp->drop_target_idx < end) {
                            int local = lp->drop_target_idx - start;
                            int row = local / g.cols;
                            int col = local % g.cols;
                            bx = (float)(g.grid_x + page_off + col * g.cell_w);
                            by = (float)(g.grid_y + row * g.cell_h + g.cell_h * 0.42 - g.icon_sz * 0.5);
                        } else {
                            int local = end - start - 1;
                            int row = local / g.cols;
                            int col = local % g.cols;
                            bx = (float)(g.grid_x + page_off + (col + 1) * g.cell_w);
                            by = (float)(g.grid_y + row * g.cell_h + g.cell_h * 0.42 - g.icon_sz * 0.5);
                        }
                        float bh = (float)g.icon_sz;
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, bx - 2.0f, by, 4.0f, bh, 2.0f);
                        nvgFillColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.95f));
                        nvgFill(vg);
                    }
                }
                nvgRestore(vg);

                if (lp->total_pages > 1) {
                    double dot_gap = 15.0;
                    double active_extra = 10.0;
                    double total_dw = (lp->total_pages - 1) * dot_gap + active_extra;
                    double xcur = g.win_x + g.win_w * 0.5 - total_dw * 0.5;
                    for (int p = 0; p < lp->total_pages; p++) {
                        bool cur = (p == lp->current_page);
                        float dw = cur ? 16.0f : 6.0f;
                        float dh = 6.0f;
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, (float)xcur, (float)(g.dots_y - dh * 0.5f), dw, dh, dh * 0.5f);
                        nvgFillColor(vg, nvgRGBAf(tr, tg, tb, cur ? 0.90f : 0.28f));
                        nvgFill(vg);
                        xcur += dw + (dot_gap - 6.0);
                    }
                }
            }

            {
                const style_rule_t *sr_lp_pwr = (lp->server && lp->server->styles)
                    ? styles_get(lp->server->styles, "launchpad-power", STYLE_STATE_NORMAL) : NULL;
                bool show_power = (g.window_mode && !lp->open_folder &&
                                   sr_lp_pwr && sr_lp_pwr->has_display && !sr_lp_pwr->display_none);
                if (show_power) {
                    /* Single Power Menu button in bottom-right of Launchpad (Lua-opt-in) */
                    float pbtn_r = 15.0f;
                    float px = (float)(g.win_x + g.win_w - 18.0 - pbtn_r);
                    float py = (float)(g.win_y + g.win_h - 24.0);
                    nvgBeginPath(vg);
                    nvgCircle(vg, px, py, pbtn_r);
                    nvgFillColor(vg, nvgRGBAf(tr, tg, tb, 0.11f));
                    nvgFill(vg);
                    nvgStrokeColor(vg, nvgRGBAf(tr, tg, tb, 0.20f));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);

                    NVGcolor ic = nvgRGBAf(tr, tg, tb, 0.90f);
                    nvgStrokeColor(vg, ic);
                    nvgStrokeWidth(vg, 1.6f);
                    nvgLineCap(vg, NVG_ROUND);
                    nvgBeginPath(vg);
                    nvgArc(vg, px, py + 0.5f, 5.5f, -0.95f, (float)(M_PI + 0.95f + 1.15f), NVG_CW);
                    nvgStroke(vg);
                    nvgBeginPath(vg);
                    nvgMoveTo(vg, px, py - 6.5f);
                    nvgLineTo(vg, px, py - 0.5f);
                    nvgStroke(vg);
                }
            }

            nvgRestore(vg);
            nvg_buffer_end(lp->nvg_buf, lp->fg_scene_buffer);
            return;
        }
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
    if (!lp) return;
    lp_folder_t *f = lp->open_folder ? lp->open_folder : lp->anim_folder;
    if (!f) {
        launchpad_update_folder_scene(lp);
        return;
    }

    lp_folder_geom_t fg;
    lp_folder_compute_geom(lp, f, &fg);
    int fw = (int)fg.win_w;
    int fh = (int)fg.win_h;
    bool dark = lp_is_dark(lp);

    if (nvg_renderer_available() && lp->folder_scene_buffer) {
        if (!lp->folder_nvg_buf) {
            lp->folder_nvg_buf = nvg_buffer_create(fw, fh);
        } else if (lp->folder_nvg_buf->width != fw || lp->folder_nvg_buf->height != fh) {
            nvg_buffer_resize(lp->folder_nvg_buf, fw, fh);
        }
        NVGcontext *vg = lp->folder_nvg_buf ? nvg_buffer_begin(lp->folder_nvg_buf) : NULL;
        if (vg) {
            float tr = dark ? 1.0f : 0.10f;
            float tg = dark ? 1.0f : 0.12f;
            float tb = dark ? 1.0f : 0.16f;

            nvgBeginPath(vg);
            nvgRoundedRect(vg, 0.5f, 0.5f, fw - 1.0f, fh - 1.0f, (float)LP_FOLDER_RADIUS);
            nvgFillColor(vg, nvgRGBAf(dark ? 0.14f : 0.96f, dark ? 0.15f : 0.97f, dark ? 0.20f : 0.99f, 0.92f));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.20f : 0.65f));
            nvgStrokeWidth(vg, 1.2f);
            nvgStroke(vg);

            if (lp->folder_renaming) {
                char buf[72];
                snprintf(buf, sizeof(buf), "%s|", lp->folder_rename_buf);
                nvg_lp_draw_centered_label(vg, buf, 18.0f, true, tr, tg, tb, 0.98f, fw * 0.5f, 30.0f, fw - 48.0f, false);
            } else {
                nvg_lp_draw_centered_label(vg, f->name, 18.0f, true, tr, tg, tb, 0.96f, fw * 0.5f, 30.0f, fw - 48.0f, false);
            }

            nvgSave(vg);
            nvgScissor(vg, 16.0f, 56.0f, fw - 32.0f, fh - 72.0f);
            for (int i = 0; i < f->app_count; i++) {
                int r = i / fg.cols;
                int c = i % fg.cols;
                float cx = (float)(24.0 + (c + 0.5) * fg.cell_w);
                float cy = (float)(62.0 + r * fg.cell_h + 44.0 - lp->folder_scroll_y);
                bool hov = (i == lp->hovered_folder_app_idx && !lp->is_dragging);
                float item_a = (lp->is_dragging && lp->drag_from_folder && i == lp->drag_source_idx) ? 0.16f : 1.0f;
                if (hov) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, (float)(cx - fg.cell_w * 0.44), cy - 38.0f, (float)(fg.cell_w * 0.88), (float)(fg.cell_h - 8.0), 14.0f);
                    nvgFillColor(vg, nvgRGBAf(tr, tg, tb, 0.12f));
                    nvgFill(vg);
                }
                nvg_lp_draw_app_icon(vg, f->apps[i], cx, cy, (float)(fg.icon_sz * (hov ? 1.07 : 1.0)), item_a);
                nvg_lp_draw_centered_label(vg, f->apps[i]->name, 11.5f, hov, tr, tg, tb, 0.94f * item_a,
                                           cx, (float)(cy + fg.icon_sz * 0.5 + 15.0), (float)(fg.cell_w * 0.92), false);
            }
            nvgRestore(vg);

            nvg_buffer_end(lp->folder_nvg_buf, lp->folder_scene_buffer);
            launchpad_update_folder_scene(lp);
        }
    }
}

/* ---- Drag Sprite -------------------------------------------------- */

static void launchpad_render_drag_preview(aurade_launchpad_t *lp, bool over_dock) {
    if (!lp || !lp->drag_scene_buffer) return;

    lp_geom_t g;
    lp_compute_geom(lp, &g);

    int dw = lp->drag_nvg_buf ? lp->drag_nvg_buf->width : 128;
    int dh = lp->drag_nvg_buf ? lp->drag_nvg_buf->height : 128;
    double cx = dw * 0.5;
    double cy = dh * 0.5;
    double sz = over_dock ? 58.0 : fmin(84.0, g.icon_sz * 1.18);

    if (nvg_renderer_available()) {
        if (!lp->drag_nvg_buf) {
            lp->drag_nvg_buf = nvg_buffer_create(dw, dh);
        }
        NVGcontext *vg = lp->drag_nvg_buf ? nvg_buffer_begin(lp->drag_nvg_buf) : NULL;
        if (vg) {
            float fcx = (float)cx, fcy = (float)cy, fsz = (float)sz;
            nvg_draw_drop_shadow(vg, fcx - fsz * 0.5f, fcy - fsz * 0.5f + 4.0f, fsz, fsz, fsz * 0.24f, 10.0f, 0.36f);

            nvgSave(vg);
            nvgTranslate(vg, fcx, fcy);
            if (!over_dock) nvgRotate(vg, -0.045f);
            nvgTranslate(vg, -fcx, -fcy);
            if (lp->dragged_folder) {
                nvg_lp_draw_folder_icon(vg, lp->dragged_folder, fcx, fcy, fsz, lp_is_dark(lp), 0.96f);
            } else if (lp->dragged_app) {
                nvg_lp_draw_app_icon(vg, lp->dragged_app, fcx, fcy, fsz, 0.96f);
            }
            nvgRestore(vg);

            if (over_dock && lp->dragged_app) {
                float bx = fcx + fsz * 0.36f;
                float by = fcy - fsz * 0.36f;
                nvgBeginPath(vg);
                nvgCircle(vg, bx, by, 10.0f);
                nvgFillColor(vg, nvgRGBAf(0.20f, 0.78f, 0.35f, 0.96f));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.90f));
                nvgStrokeWidth(vg, 1.5f);
                nvgStroke(vg);

                nvgBeginPath(vg);
                nvgMoveTo(vg, bx - 4.5f, by);
                nvgLineTo(vg, bx + 4.5f, by);
                nvgMoveTo(vg, bx, by - 4.5f);
                nvgLineTo(vg, bx, by + 4.5f);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.98f));
                nvgStrokeWidth(vg, 2.0f);
                nvgLineCap(vg, NVG_ROUND);
                nvgStroke(vg);
            }

            nvg_buffer_end(lp->drag_nvg_buf, lp->drag_scene_buffer);
            wlr_scene_node_set_position(&lp->drag_scene_buffer->node,
                                        (int)lround(lp->drag_x - cx),
                                        (int)lround(lp->drag_y - cy));
            wlr_scene_node_set_enabled(&lp->drag_scene_buffer->node, true);
            wlr_scene_node_raise_to_top(&lp->drag_scene_buffer->node);
        }
    }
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

    launchpad_setup_scene(lp);

    lp->drag_scene_buffer = wlr_scene_buffer_create(
        server->dock_tree ? server->dock_tree : server->overlay_tree, NULL);
    wlr_scene_node_set_enabled(&lp->drag_scene_buffer->node, false);

    lp->ctx_hover_idx = -1;
    lp->ctx_scene_buffer = wlr_scene_buffer_create(
        server->dock_tree ? server->dock_tree : server->overlay_tree, NULL);
    wlr_scene_node_set_enabled(&lp->ctx_scene_buffer->node, false);

    launchpad_load_layout(lp);
    filter_items(lp);
    return lp;
}

void launchpad_resize(aurade_launchpad_t *lp, int width, int height) {
    if (!lp || width <= 0 || height <= 0) return;
    if (lp->screen_width == width && lp->screen_height == height) return;
    lp->screen_width = width;
    lp->screen_height = height;
    launchpad_setup_scene(lp);
    if (lp->active) {
        launchpad_render(lp);
        if (lp->open_folder || lp->folder_animating) launchpad_render_folder(lp);
    }
}

void launchpad_begin(aurade_launchpad_t *lp) {
    if (!lp) return;
    if (lp->server && lp->server->notifications && notifications_nc_is_open(lp->server->notifications)) {
        notifications_nc_close(lp->server->notifications);
    }
    lp->search_query[0] = '\0';
    lp->search_sel_idx = -1;
    lp->hovered_index = -1;
    lp->hovered_file_idx = -1;
    lp->open_folder = NULL;
    lp->anim_folder = NULL;
    lp->folder_renaming = false;
    lp->folder_anim_progress = 0.0;
    lp->folder_animating = false;
    launchpad_close_context_menu(lp);

    pthread_mutex_lock(&lp->file_lock);
    lp->file_count = 0;
    pthread_mutex_unlock(&lp->file_lock);

    if (lp->server) server_check_apps_changed(lp->server);
    {
        char lpath[512];
        lp_layout_path(lpath, sizeof(lpath));
        struct stat lst;
        if (stat(lpath, &lst) == 0 && lst.st_mtime != lp->layout_mtime) {
            launchpad_load_layout(lp);
        }
    }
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
        if (lp->ctx_scene_buffer) wlr_scene_node_set_enabled(&lp->ctx_scene_buffer->node, false);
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
    const style_rule_t *sr_lp = lp->server ? styles_get(lp->server->styles, "launchpad", STYLE_STATE_NORMAL) : NULL;
    bool custom_anim = sr_lp && ((sr_lp->has_layout && strcasecmp(sr_lp->layout, "fullscreen") == 0) ||
                                 sr_lp->has_translate_y || sr_lp->has_translate_x || sr_lp->has_scale);
    bool btn_anchored = g.window_mode && !custom_anim && sr_lp && sr_lp->has_position;

    double s0 = (custom_anim && sr_lp->has_scale) ? sr_lp->anim_scale
                : (btn_anchored ? 0.72 : (g.window_mode ? 0.92 : 1.06));
    if (s0 < 0.1) s0 = 0.1;
    double scale = s0 + (1.0 - s0) * e;
    double tx = (custom_anim && sr_lp->has_translate_x) ? (sr_lp->anim_tx * (1.0 - e)) : 0.0;
    double ty = (custom_anim && sr_lp->has_translate_y) ? (sr_lp->anim_ty * (1.0 - e)) : 0.0;
    bool bottom_anchor = g.window_mode && custom_anim && sr_lp->has_translate_y && sr_lp->anim_ty > 0.0;

    double cx = g.window_mode ? (g.win_x + g.win_w * 0.5) : (sw * 0.5);
    double cy = g.window_mode ? (g.win_y + g.win_h * 0.5) : (sh * 0.5);
    double ax = 0.5, ay = 0.5;
    if (btn_anchored) {
        if (sr_lp->position == STYLE_POS_BOTTOM_LEFT) {
            ax = 0.05; ay = 1.0;
            ty = 22.0 * (1.0 - e);
        } else if (sr_lp->position == STYLE_POS_BOTTOM_RIGHT) {
            ax = 0.95; ay = 1.0;
            ty = 22.0 * (1.0 - e);
        } else if (sr_lp->position == STYLE_POS_TOP_LEFT) {
            ax = 0.05; ay = 0.0;
            ty = -18.0 * (1.0 - e);
        } else if (sr_lp->position == STYLE_POS_TOP_RIGHT) {
            ax = 0.95; ay = 0.0;
            ty = -18.0 * (1.0 - e);
        }
    }

    if (lp->fg_scene_buffer) {
        int bw = (lp->nvg_buf && lp->nvg_buf->width > 0) ? lp->nvg_buf->width : sw;
        int bh = (lp->nvg_buf && lp->nvg_buf->height > 0) ? lp->nvg_buf->height : sh;
        int dw = (int)lround(bw * scale);
        int dh = (int)lround(bh * scale);
        if (dw < 1) dw = 1;
        if (dh < 1) dh = 1;
        double rest_x = cx - bw * 0.5;
        double rest_y = cy - bh * 0.5;
        double nx = rest_x + ax * (bw - dw) + tx;
        double ny = bottom_anchor ? (g.win_y + g.win_h + 16.0 - dh + ty) : (rest_y + ay * (bh - dh) + ty);
        wlr_scene_buffer_set_dest_size(lp->fg_scene_buffer, dw, dh);
        wlr_scene_buffer_set_opacity(lp->fg_scene_buffer, (float)e);
        wlr_scene_node_set_position(&lp->fg_scene_buffer->node,
                                    (int)lround(nx),
                                    (int)lround(ny));
    }
    if (lp->win_blur_node) {
        glass_element_t glp = lp->server ? lp->server->config.glass_launchpad : (glass_element_t){ 0.85, 1.0, false };
        if (g.window_mode && e > 0.35) {
            int bdw = (int)lround(g.win_w * scale);
            int bdh = (int)lround(g.win_h * scale);
            if (bdw < 1) bdw = 1;
            if (bdh < 1) bdh = 1;
            double bnx = cx - bdw * 0.5 + tx;
            double bny = bottom_anchor ? (g.win_y + g.win_h - bdh + ty) : (cy - bdh * 0.5 + ty);
            wlr_scene_blur_set_size(lp->win_blur_node, bdw, bdh);
            wlr_scene_blur_set_alpha(lp->win_blur_node, 1.0f);
            wlr_scene_node_set_position(&lp->win_blur_node->node,
                                        (int)lround(bnx),
                                        (int)lround(bny));
            wlr_scene_node_set_enabled(&lp->win_blur_node->node, true);
        } else if (!g.window_mode && glp.blur > 0.01 && e > 0.05) {
            wlr_scene_blur_set_size(lp->win_blur_node, sw, sh);
            wlr_scene_blur_set_corner_radius(lp->win_blur_node, 0);
            wlr_scene_blur_set_liquid_glass(lp->win_blur_node, false);
            wlr_scene_blur_set_strength(lp->win_blur_node, (float)glp.blur);
            wlr_scene_blur_set_alpha(lp->win_blur_node, (float)e);
            wlr_scene_node_set_position(&lp->win_blur_node->node, 0, 0);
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
        launchpad_close_context_menu(lp);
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

static void launchpad_check_drag_edge(aurade_launchpad_t *lp) {
    if (!lp || !lp->active || !lp->is_dragging || lp->open_folder ||
        lp->drag_over_dock || lp->search_query[0] || lp->total_pages <= 1) {
        if (lp) lp->drag_edge_dir = 0;
        return;
    }

    lp_geom_t g;
    lp_compute_geom(lp, &g);

    double left_zone, right_zone;
    bool in_y = true;
    if (g.window_mode) {
        left_zone = g.win_x + 56.0;
        right_zone = g.win_x + g.win_w - 56.0;
        in_y = (lp->drag_y >= g.win_y - 24.0 && lp->drag_y <= g.win_y + g.win_h + 24.0);
    } else {
        double margin = fmax(72.0, g.grid_x * 0.85);
        left_zone = margin;
        right_zone = g.win_w - margin;
    }

    int dir = 0;
    if (in_y) {
        if (lp->drag_x <= left_zone && lp->current_page > 0) {
            dir = -1;
        } else if (lp->drag_x >= right_zone && lp->current_page < lp->total_pages - 1) {
            dir = 1;
        }
    }

    lp->drag_edge_dir = dir;
    if (dir == 0) return;

    uint64_t now = lp_now_ms();
    if (lp->drag_edge_hover_time_ms == 0 || (now - lp->drag_edge_hover_time_ms) >= 500) {
        lp->drag_edge_hover_time_ms = now;
        lp->drop_target_idx = -1;
        lp->drop_action = DROP_TARGET_NONE;
        launchpad_switch_page(lp, lp->current_page + dir, true);
    } else if (lp->server) {
        schedule_all_outputs(lp->server);
    }
}

bool launchpad_is_animating(aurade_launchpad_t *lp) {
    return lp && (lp->page_animating || lp->folder_animating ||
                  (lp->is_dragging && lp->drag_edge_dir != 0));
}

void launchpad_tick(aurade_launchpad_t *lp, double dt) {
    if (!lp) return;
    if (lp->is_dragging && lp->drag_edge_dir != 0) {
        launchpad_check_drag_edge(lp);
    }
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

/* ---- Right-Click App Context Menu --------------------------------- */

#define LP_CTX_W      196.0
#define LP_CTX_ROW_H   32.0
#define LP_CTX_PAD      6.0
#define LP_CTX_SHADOW  14
#define LP_CTX_COUNT    4

static const char *const lp_ctx_labels[LP_CTX_COUNT] = {
    "Launch",
    "Add to Dock",
    "Add to Desktop",
    "Hide from Launchpad",
};

void launchpad_close_context_menu(aurade_launchpad_t *lp) {
    if (!lp) return;
    bool was_open = lp->ctx_open;
    lp->ctx_open = false;
    lp->ctx_app = NULL;
    lp->ctx_hover_idx = -1;
    if (lp->ctx_scene_buffer) {
        wlr_scene_node_set_enabled(&lp->ctx_scene_buffer->node, false);
    }
    if (was_open && lp->server) schedule_all_outputs(lp->server);
}

static void launchpad_render_context_menu(aurade_launchpad_t *lp) {
    if (!lp || !lp->ctx_open || !lp->ctx_scene_buffer || !nvg_renderer_available()) return;

    int bw = (int)lround(lp->ctx_w) + LP_CTX_SHADOW * 2;
    int bh = (int)lround(lp->ctx_h) + LP_CTX_SHADOW * 2;
    if (!lp->ctx_nvg_buf) {
        lp->ctx_nvg_buf = nvg_buffer_create(bw, bh);
    } else if (lp->ctx_nvg_buf->width != bw || lp->ctx_nvg_buf->height != bh) {
        nvg_buffer_resize(lp->ctx_nvg_buf, bw, bh);
    }
    if (!lp->ctx_nvg_buf) return;

    NVGcontext *vg = nvg_buffer_begin(lp->ctx_nvg_buf);
    if (!vg) return;

    bool dark = lp_is_dark(lp);
    float acc_r = 0.28f, acc_g = 0.58f, acc_b = 1.0f;
    nvg_get_accent_color(&acc_r, &acc_g, &acc_b);

    float fx = (float)LP_CTX_SHADOW;
    float fy = (float)LP_CTX_SHADOW;
    float fw = (float)lp->ctx_w;
    float fh = (float)lp->ctx_h;
    float r = 13.0f;

    nvg_draw_drop_shadow(vg, fx, fy + 2.0f, fw, fh, r, 12.0f, dark ? 0.48f : 0.24f);

    nvgBeginPath(vg);
    nvgRoundedRect(vg, fx, fy, fw, fh, r);
    nvgFillColor(vg, dark ? nvgRGBAf(0.13f, 0.14f, 0.18f, 0.96f)
                          : nvgRGBAf(0.96f, 0.97f, 0.99f, 0.96f));
    nvgFill(vg);
    nvgStrokeColor(vg, dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.16f)
                            : nvgRGBAf(0.0f, 0.0f, 0.0f, 0.12f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    float tr = dark ? 1.0f : 0.10f;
    float tg = dark ? 1.0f : 0.11f;
    float tb = dark ? 1.0f : 0.14f;

    for (int i = 0; i < LP_CTX_COUNT; i++) {
        float ry = fy + (float)LP_CTX_PAD + (float)i * (float)LP_CTX_ROW_H;
        bool hov = (i == lp->ctx_hover_idx);
        bool destructive = (i == 3);

        if (i == 3) {
            nvgBeginPath(vg);
            nvgMoveTo(vg, fx + 10.0f, ry - 0.5f);
            nvgLineTo(vg, fx + fw - 10.0f, ry - 0.5f);
            nvgStrokeColor(vg, dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.10f)
                                    : nvgRGBAf(0.0f, 0.0f, 0.0f, 0.08f));
            nvgStrokeWidth(vg, 1.0f);
            nvgStroke(vg);
        }

        if (hov) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx + 5.0f, ry + 2.0f, fw - 10.0f, (float)LP_CTX_ROW_H - 4.0f, 8.0f);
            if (destructive) {
                nvgFillColor(vg, nvgRGBAf(0.92f, 0.28f, 0.28f, 0.88f));
            } else {
                nvgFillColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.88f));
            }
            nvgFill(vg);
        }

        float lr = hov ? 1.0f : (destructive ? 0.96f : tr);
        float lg = hov ? 1.0f : (destructive ? 0.42f : tg);
        float lb = hov ? 1.0f : (destructive ? 0.42f : tb);
        nvg_draw_text(vg, lp_ctx_labels[i], 12.5f, hov, lr, lg, lb, 0.96f,
                      fx + 14.0f, ry + (float)(LP_CTX_ROW_H * 0.5), false, true);
    }

    nvg_buffer_end(lp->ctx_nvg_buf, lp->ctx_scene_buffer);
    wlr_scene_node_set_position(&lp->ctx_scene_buffer->node,
                                (int)lround(lp->ctx_x) - LP_CTX_SHADOW,
                                (int)lround(lp->ctx_y) - LP_CTX_SHADOW);
    wlr_scene_node_set_enabled(&lp->ctx_scene_buffer->node, true);
    wlr_scene_node_raise_to_top(&lp->ctx_scene_buffer->node);
    if (lp->server) schedule_all_outputs(lp->server);
}

static void lp_add_app_to_desktop(aurade_launchpad_t *lp, const desktop_app_t *app) {
    if (!app || !app->name[0] || !app->exec[0]) return;
    const char *home = getenv("HOME");
    if (!home || !home[0]) return;

    char desk_dir[512];
    snprintf(desk_dir, sizeof(desk_dir), "%s/Desktop", home);
    mkdir(desk_dir, 0755);

    char safe[128];
    size_t o = 0;
    for (size_t i = 0; app->name[i] && o + 1 < sizeof(safe); i++) {
        unsigned char c = (unsigned char)app->name[i];
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|') {
            safe[o++] = '_';
        } else {
            safe[o++] = (char)c;
        }
    }
    safe[o] = '\0';
    if (!safe[0]) snprintf(safe, sizeof(safe), "App");

    char path[680];
    snprintf(path, sizeof(path), "%s/%s.desktop", desk_dir, safe);
    FILE *fp = fopen(path, "w");
    if (!fp) return;
    fprintf(fp,
            "[Desktop Entry]\n"
            "Type=Application\n"
            "Name=%s\n"
            "Exec=%s\n"
            "Icon=%s\n"
            "Terminal=false\n",
            app->name, app->exec, app->icon_name[0] ? app->icon_name : "application-x-executable");
    fclose(fp);
    chmod(path, 0755);

    if (lp && lp->server && lp->server->desktop_icons) {
        desktop_icons_reload(lp->server->desktop_icons);
    }
}

static void lp_hide_app_from_launchpad(aurade_launchpad_t *lp, desktop_app_t *app) {
    if (!lp || !app) return;

    bool already = false;
    for (int i = 0; i < lp->hidden_count; i++) {
        if ((app->exec[0] && strcmp(lp->hidden_execs[i], app->exec) == 0) ||
            (app->name[0] && strcmp(lp->hidden_names[i], app->name) == 0)) {
            already = true;
            break;
        }
    }
    if (!already && lp->hidden_count < 128) {
        snprintf(lp->hidden_names[lp->hidden_count], sizeof(lp->hidden_names[0]), "%s", app->name);
        snprintf(lp->hidden_execs[lp->hidden_count], sizeof(lp->hidden_execs[0]), "%s", app->exec);
        lp->hidden_count++;
    }

    // Remove from top-level items or from any folder containing it
    for (int i = 0; i < lp->item_count; i++) {
        if (lp->items[i].type == LP_ITEM_APP && lp->items[i].app == app) {
            for (int j = i; j < lp->item_count - 1; j++) lp->items[j] = lp->items[j + 1];
            lp->item_count--;
            i--;
        } else if (lp->items[i].type == LP_ITEM_FOLDER && lp->items[i].folder) {
            lp_folder_t *f = lp->items[i].folder;
            for (int k = 0; k < f->app_count; k++) {
                if (f->apps[k] == app) {
                    for (int m = k; m < f->app_count - 1; m++) f->apps[m] = f->apps[m + 1];
                    f->app_count--;
                    k--;
                }
            }
            if (f->app_count <= 1) {
                if (lp->open_folder == f) launchpad_close_folder(lp, false);
                if (f->app_count == 1) {
                    desktop_app_t *rem = f->apps[0];
                    free(f);
                    lp->items[i] = (lp_item_t){ .type = LP_ITEM_APP, .app = rem };
                } else {
                    free(f);
                    for (int j = i; j < lp->item_count - 1; j++) lp->items[j] = lp->items[j + 1];
                    lp->item_count--;
                    i--;
                }
            }
        }
    }

    launchpad_save_layout(lp);
    filter_items(lp);
    launchpad_render(lp);
    if (lp->open_folder) launchpad_render_folder(lp);
}

static int lp_ctx_hit_row(const aurade_launchpad_t *lp, double x, double y) {
    if (!lp || !lp->ctx_open) return -1;
    if (x < lp->ctx_x || x > lp->ctx_x + lp->ctx_w ||
        y < lp->ctx_y + LP_CTX_PAD || y > lp->ctx_y + lp->ctx_h - LP_CTX_PAD) {
        return -1;
    }
    int row = (int)((y - (lp->ctx_y + LP_CTX_PAD)) / LP_CTX_ROW_H);
    return (row >= 0 && row < LP_CTX_COUNT) ? row : -1;
}

bool launchpad_handle_context_click(aurade_launchpad_t *lp, double x, double y) {
    if (!lp || !lp->active) return false;
    if (lp->is_dragging) launchpad_cancel_drag(lp);

    desktop_app_t *app = NULL;
    if (lp->open_folder) {
        int fa = hit_folder_app(lp, x, y);
        if (fa >= 0 && fa < lp->open_folder->app_count) {
            app = lp->open_folder->apps[fa];
        }
    } else {
        int hit = hit_grid_item(lp, x, y);
        if (hit >= 0 && hit < lp->filtered_count &&
            lp->filtered_items[hit].type == LP_ITEM_APP && lp->filtered_items[hit].app) {
            app = lp->filtered_items[hit].app;
        }
    }

    if (!app) {
        if (lp->ctx_open) {
            launchpad_close_context_menu(lp);
            return true;
        }
        return false;
    }

    int sw = lp->screen_width > 0 ? lp->screen_width : 1920;
    int sh = lp->screen_height > 0 ? lp->screen_height : 1080;
    double mw = LP_CTX_W;
    double mh = LP_CTX_PAD * 2.0 + LP_CTX_ROW_H * LP_CTX_COUNT;
    double mx = x;
    double my = y;
    if (mx + mw > sw - 10.0) mx = sw - mw - 10.0;
    if (my + mh > sh - 10.0) my = sh - mh - 10.0;
    if (mx < 10.0) mx = 10.0;
    if (my < 10.0) my = 10.0;

    lp->ctx_open = true;
    lp->ctx_app = app;
    lp->ctx_x = mx;
    lp->ctx_y = my;
    lp->ctx_w = mw;
    lp->ctx_h = mh;
    lp->ctx_hover_idx = -1;
    launchpad_render_context_menu(lp);
    return true;
}

void launchpad_handle_motion(aurade_launchpad_t *lp, double x, double y) {
    if (!lp || !lp->active) return;

    if (lp->server && lp->server->topbar && topbar_power_menu_is_open(lp->server->topbar)) {
        if (lp->hovered_index != -1 || lp->hovered_file_idx != -1) {
            lp->hovered_index = -1;
            lp->hovered_file_idx = -1;
            launchpad_render(lp);
        }
        topbar_handle_motion(lp->server->topbar, x, y);
        return;
    }

    if (lp->ctx_open) {
        int r = lp_ctx_hit_row(lp, x, y);
        if (r != lp->ctx_hover_idx) {
            lp->ctx_hover_idx = r;
            launchpad_render_context_menu(lp);
        }
        return;
    }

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

            bool can_pin_to_dock = (lp->dragged_app != NULL && lp->server && lp->server->dock &&
                                    !dock_is_app_pinned(lp->server->dock, lp->dragged_app) &&
                                    (lp->server->dock->item_count < 24 || dock_has_app(lp->server->dock, lp->dragged_app)));
            bool over_dock = can_pin_to_dock && dock_contains_point(lp->server->dock, x, y);
            lp->drag_over_dock = over_dock;
            if (lp->server && lp->server->dock) {
                dock_set_external_drag(lp->server->dock, over_dock, x);
            }

            launchpad_check_drag_edge(lp);

            int prev_target = lp->drop_target_idx;
            lp_drop_action_t prev_action = lp->drop_action;

            lp->drop_target_idx = -1;
            lp->drop_action = DROP_TARGET_NONE;

            if (!over_dock && !lp->open_folder && !lp->search_query[0]) {
                lp_geom_t g;
                lp_compute_geom(lp, &g);
                if (x >= g.grid_x && x <= g.grid_x + g.grid_w &&
                    y >= g.grid_y && y <= g.grid_y + g.grid_h) {
                    int col = (int)((x - g.grid_x) / g.cell_w);
                    int row = (int)((y - g.grid_y) / g.cell_h);
                    if (col < 0) col = 0;
                    if (col >= g.cols) col = g.cols - 1;
                    if (row < 0) row = 0;
                    if (row >= g.rows) row = g.rows - 1;

                    int cell_idx = lp->current_page * g.per_page + row * g.cols + col;
                    double cell_cx = g.grid_x + (col + 0.5) * g.cell_w;
                    double icon_cy = g.grid_y + row * g.cell_h + g.cell_h * 0.42;

                    if (cell_idx < lp->filtered_count) {
                        bool in_center = hypot(x - cell_cx, y - icon_cy) < g.icon_sz * 0.34;
                        if (in_center && !lp->dragged_folder &&
                            (lp->drag_from_folder || cell_idx != lp->drag_source_idx)) {
                            lp->drop_target_idx = cell_idx;
                            lp->drop_action = (lp->filtered_items[cell_idx].type == LP_ITEM_FOLDER)
                                              ? DROP_TARGET_FOLDER_INSERT : DROP_TARGET_FOLDER_CREATE;
                        } else {
                            int ins = (x < cell_cx) ? cell_idx : (cell_idx + 1);
                            if (lp->drag_from_folder ||
                                (ins != lp->drag_source_idx && ins != lp->drag_source_idx + 1)) {
                                lp->drop_target_idx = ins;
                                lp->drop_action = DROP_TARGET_REORDER;
                            }
                        }
                    } else if (lp->filtered_count > 0) {
                        int ins = lp->filtered_count;
                        if (lp->drag_from_folder || lp->drag_source_idx != ins - 1) {
                            lp->drop_target_idx = ins;
                            lp->drop_action = DROP_TARGET_REORDER;
                        }
                    }
                }
            }

            if (just_started || over_dock != lp->drag_preview_over_dock) {
                lp->drag_preview_over_dock = over_dock;
                launchpad_render_drag_preview(lp, over_dock);
            } else if (lp->drag_scene_buffer) {
                int dw = lp->drag_nvg_buf ? lp->drag_nvg_buf->width : 128;
                int dh = lp->drag_nvg_buf ? lp->drag_nvg_buf->height : 128;
                wlr_scene_node_set_position(&lp->drag_scene_buffer->node,
                                            (int)lround(x - dw * 0.5),
                                            (int)lround(y - dh * 0.5));
            }

            if (just_started && !lp->drag_from_folder) {
                lp->hovered_index = -1;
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
    bool hs = (x >= g.sort_x && x <= g.sort_x + g.sort_w && y >= g.sort_y && y <= g.sort_y + g.sort_h);
    int hi = hit_grid_item(lp, x, y);
    int hf = hit_file_row(lp, x, y);
    if (hc != lp->hover_clear_btn || hs != lp->hover_sort_btn ||
        hi != lp->hovered_index || hf != lp->hovered_file_idx) {
        lp->hover_clear_btn = hc;
        lp->hover_sort_btn = hs;
        lp->hovered_index = hi;
        lp->hovered_file_idx = hf;
        launchpad_render(lp);
    }
}

bool launchpad_handle_press(aurade_launchpad_t *lp, double x, double y) {
    if (!lp || !lp->active) return false;

    if (lp->ctx_open) {
        int row = lp_ctx_hit_row(lp, x, y);
        desktop_app_t *app = lp->ctx_app;
        launchpad_close_context_menu(lp);
        if (row >= 0 && app) {
            if (row == 0) {
                app_launch_command(app->exec);
                lp_request_close(lp);
            } else if (row == 1) {
                if (lp->server && lp->server->dock &&
                    !dock_is_app_pinned(lp->server->dock, app)) {
                    dock_pin_app_at(lp->server->dock, app->name, app->exec,
                                    app->icon_name, app->icon_surface, -1);
                }
            } else if (row == 2) {
                lp_add_app_to_desktop(lp, app);
            } else if (row == 3) {
                lp_hide_app_from_launchpad(lp, app);
            }
        }
        return true;
    }

    /* Power Menu button click in Launchpad (Lua-opt-in via launchpad-power) */
    {
        const style_rule_t *sr_lp_pwr = (lp->server && lp->server->styles)
            ? styles_get(lp->server->styles, "launchpad-power", STYLE_STATE_NORMAL) : NULL;
        lp_geom_t g;
        lp_compute_geom(lp, &g);
        if (g.window_mode && !lp->open_folder &&
            sr_lp_pwr && sr_lp_pwr->has_display && !sr_lp_pwr->display_none) {
            double pbtn_r = 15.0;
            double px = g.win_x + g.win_w - 18.0 - pbtn_r;
            double py = g.win_y + g.win_h - 24.0;
            if (hypot(x - px, y - py) <= pbtn_r + 4.0) {
                if (lp->server && lp->server->topbar) {
                    if (topbar_power_menu_is_open(lp->server->topbar)) {
                        topbar_close_power_menu(lp->server->topbar);
                    } else {
                        topbar_open_power_menu_at(lp->server->topbar, (int)px, (int)py);
                    }
                }
                return true;
            }
        }
    }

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

    // A-Z Sort button click
    if (x >= g.sort_x && x <= g.sort_x + g.sort_w && y >= g.sort_y && y <= g.sort_y + g.sort_h) {
        lp_sort_by_name(lp);
        launchpad_save_layout(lp);
        filter_items(lp);
        launchpad_switch_page(lp, 0, true);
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
    if (lp->server && lp->server->dock) {
        dock_set_external_drag(lp->server->dock, false, 0.0);
    }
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
    lp->drag_edge_dir = 0;
    lp->drag_edge_hover_time_ms = 0;
    if (lp->drag_scene_buffer) wlr_scene_node_set_enabled(&lp->drag_scene_buffer->node, false);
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
            int reorder_ins = -1;
            int dst = lp->drop_target_idx;
            if (!lp->drag_over_dock && !lp->search_query[0]) {
                if (lp->drop_action == DROP_TARGET_REORDER && dst >= 0 && dst <= lp->item_count) {
                    reorder_ins = dst;
                } else if (dst >= 0 && dst < lp->item_count) {
                    if (lp->items[dst].type == LP_ITEM_FOLDER && lp->items[dst].folder != sf) {
                        dst_folder = lp->items[dst].folder;
                    } else if (lp->items[dst].type == LP_ITEM_APP) {
                        dst_app = lp->items[dst].app;
                    }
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
                    free(sf);
                    lp->items[sf_item_idx] = (lp_item_t){ .type = LP_ITEM_APP, .app = rem };
                } else if (sf->app_count <= 0) {
                    free(sf);
                    for (int i = sf_item_idx; i < lp->item_count - 1; i++) lp->items[i] = lp->items[i + 1];
                    lp->item_count--;
                    if (reorder_ins > sf_item_idx) reorder_ins--;
                }
            }

            if (lp->drag_over_dock && lp->server && lp->server->dock) {
                dock_pin_app_at(lp->server->dock, moved_app->name, moved_app->exec,
                                moved_app->icon_name, moved_app->icon_surface, -1);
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
                if (reorder_ins >= 0 && reorder_ins <= lp->item_count) {
                    if (reorder_ins < lp->item_count) {
                        memmove(&lp->items[reorder_ins + 1], &lp->items[reorder_ins],
                                (size_t)(lp->item_count - reorder_ins) * sizeof(lp_item_t));
                    }
                    lp->items[reorder_ins] = (lp_item_t){ .type = LP_ITEM_APP, .app = moved_app };
                    lp->item_count++;
                } else {
                    lp->items[lp->item_count++] = (lp_item_t){ .type = LP_ITEM_APP, .app = moved_app };
                }
            }

            launchpad_save_layout(lp);
            filter_items(lp);
            launchpad_cancel_drag(lp);
            launchpad_render(lp);
            return 1;
        }

        if (lp->drag_over_dock && lp->dragged_app && lp->server && lp->server->dock) {
            dock_pin_app_at(lp->server->dock, lp->dragged_app->name, lp->dragged_app->exec,
                            lp->dragged_app->icon_name, lp->dragged_app->icon_surface, -1);
            launchpad_cancel_drag(lp);
            launchpad_render(lp);
            return 1;
        }
        if (lp->drop_action == DROP_TARGET_REORDER &&
            lp->drop_target_idx >= 0 && lp->drop_target_idx <= lp->item_count &&
            lp->drag_source_idx >= 0 && lp->drag_source_idx < lp->item_count &&
            (lp->dragged_app || lp->dragged_folder) && !lp->search_query[0]) {
            int src = lp->drag_source_idx;
            int ins = lp->drop_target_idx;
            if (ins > src) ins--;
            if (ins < 0) ins = 0;
            if (ins >= lp->item_count) ins = lp->item_count - 1;
            if (ins != src) {
                lp_item_t moved = lp->items[src];
                if (src < ins) {
                    memmove(&lp->items[src], &lp->items[src + 1],
                            (size_t)(ins - src) * sizeof(lp_item_t));
                } else {
                    memmove(&lp->items[ins + 1], &lp->items[ins],
                            (size_t)(src - ins) * sizeof(lp_item_t));
                }
                lp->items[ins] = moved;
                launchpad_save_layout(lp);
                filter_items(lp);
            }
        } else if ((lp->drop_action == DROP_TARGET_FOLDER_INSERT ||
                    lp->drop_action == DROP_TARGET_FOLDER_CREATE) &&
                   lp->drop_target_idx >= 0 && lp->drop_target_idx < lp->item_count &&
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

    if (lp->ctx_open) {
        if (keyval == XKB_KEY_Escape) {
            launchpad_close_context_menu(lp);
            return true;
        }
        launchpad_close_context_menu(lp);
    }

    if (lp->open_folder) {
        if (lp->folder_renaming) {
            if (keyval == XKB_KEY_Return || keyval == XKB_KEY_KP_Enter) {
                if (lp->folder_rename_buf[0]) {
                    snprintf(lp->open_folder->name, sizeof(lp->open_folder->name), "%s", lp->folder_rename_buf);
                    launchpad_save_layout(lp);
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
    if (lp->tree) wlr_scene_node_destroy(&lp->tree->node);
    if (lp->drag_scene_buffer) wlr_scene_node_destroy(&lp->drag_scene_buffer->node);
    if (lp->ctx_scene_buffer) wlr_scene_node_destroy(&lp->ctx_scene_buffer->node);
    if (lp->nvg_buf) {
        nvg_buffer_destroy(lp->nvg_buf);
        lp->nvg_buf = NULL;
    }
    if (lp->folder_nvg_buf) {
        nvg_buffer_destroy(lp->folder_nvg_buf);
        lp->folder_nvg_buf = NULL;
    }
    if (lp->drag_nvg_buf) {
        nvg_buffer_destroy(lp->drag_nvg_buf);
        lp->drag_nvg_buf = NULL;
    }
    if (lp->ctx_nvg_buf) {
        nvg_buffer_destroy(lp->ctx_nvg_buf);
        lp->ctx_nvg_buf = NULL;
    }
    pthread_mutex_destroy(&lp->file_lock);
    free(lp);
}
