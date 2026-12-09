#define _GNU_SOURCE
#include "desktop_icons.h"
#include "clipboard_menu.h"
#include "widgets.h"
#include "topbar.h"
#include "../util/apps.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <json-c/json.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <xkbcommon/xkbcommon-keysyms.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DI_MAX_ITEMS       128
#define DI_DEFAULT_ICON_SZ 52.0
#define DI_PAD_X           18.0
#define DI_PAD_TOP         (TOPBAR_HEIGHT + 16.0)
#define DI_PAD_BOT         112.0
#define DI_FONT            "Inter, Noto Sans, sans-serif"

#define DI_MENU_W    210.0
#define DI_MENU_ROW  32.0

typedef enum {
    DI_KIND_FILE = 0,
    DI_KIND_DIR,
    DI_KIND_DESKTOP,
    DI_KIND_IMAGE,
} di_kind_t;

typedef struct {
    char filename[256];      // raw entry name in ~/Desktop
    char full_path[512];
    char label[256];         // display name (parsed Name= for .desktop)
    char exec_cmd[512];      // Exec= for .desktop
    char ext[16];            // lowercase extension for badge
    di_kind_t kind;
    int col, row;
    bool has_pos;
    bool selected;
    aura_image_t *icon;
} di_item_t;

struct aurade_desktop_icons {
    aurade_server_t *server;
    int screen_w, screen_h;
    char desktop_dir[512];
    char pos_file[512];

    nvg_buffer_t *buffer;
    struct wlr_scene_buffer *scene_buffer;
    struct wlr_scene_buffer *swipe_clone;
    float opacity;
    int swipe_x1, swipe_x2;
    bool swipe_has_second;

    // Context menu overlay
    bool ctx_open;
    int ctx_target;          // -1 = empty desktop, >=0 = item index
    double ctx_x, ctx_y;
    int ctx_hover;
    nvg_buffer_t *ctx_buffer;
    struct wlr_scene_buffer *ctx_scene;

    di_item_t items[DI_MAX_ITEMS];
    int count;

    int hovered;
    int selected;

    // Rubber-band (marquee) multi-selection
    bool marquee_pending;
    bool marquee_active;
    double marquee_start_x, marquee_start_y;
    double marquee_cur_x, marquee_cur_y;

    // Double-click tracking
    uint64_t last_click_ms;
    int last_click_idx;

    // Drag-and-drop state
    bool drag_pending;
    bool dragging;
    int drag_idx;
    int drop_target_idx;
    double drag_start_x, drag_start_y;
    double drag_cur_x, drag_cur_y;
    double drag_off_x, drag_off_y;
    nvg_buffer_t *drag_buffer;
    struct wlr_scene_buffer *drag_scene;

    // Live Wayland D&D target state (Desktop -> App)
    struct wlr_surface *dnd_surface;
    struct wl_resource *dnd_dd_res;
    struct wl_resource *dnd_offer;

    // Live inotify watch on ~/Desktop
    int inotify_fd;
    int watch_wd;
    struct wl_event_source *inotify_src;
};

static uint64_t di_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void di_resolve_paths(aurade_desktop_icons_t *di) {
    const char *home = getenv("HOME");
    if (!home || !*home) home = "/tmp";

    snprintf(di->pos_file, sizeof(di->pos_file), "%s/.config/aurade/desktop_positions.json", home);
    snprintf(di->desktop_dir, sizeof(di->desktop_dir), "%s/Desktop", home);

    // Check XDG user-dirs.dirs for localized Desktop folder (e.g. Стільниця)
    char ud_path[512];
    snprintf(ud_path, sizeof(ud_path), "%s/.config/user-dirs.dirs", home);
    FILE *f = fopen(ud_path, "r");
    if (f) {
        char line[512];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "XDG_DESKTOP_DIR=", 16) == 0) {
                char *val = line + 16;
                val[strcspn(val, "\r\n")] = '\0';
                if (*val == '"') val++;
                size_t l = strlen(val);
                if (l > 0 && val[l - 1] == '"') val[l - 1] = '\0';
                if (strncmp(val, "$HOME/", 6) == 0) {
                    snprintf(di->desktop_dir, sizeof(di->desktop_dir), "%s/%s", home, val + 6);
                } else if (val[0] == '/') {
                    snprintf(di->desktop_dir, sizeof(di->desktop_dir), "%s", val);
                }
                break;
            }
        }
        fclose(f);
    }

    mkdir(di->desktop_dir, 0755);
}

static double di_icon_sz(const aurade_desktop_icons_t *di) {
    if (!di || !di->server) return DI_DEFAULT_ICON_SZ;
    int sz = di->server->config.desktop_icon_size;
    if (sz < 32) sz = 32;
    if (sz > 96) sz = 96;
    return (double)sz;
}

static double di_cell_w(const aurade_desktop_icons_t *di) {
    return di_icon_sz(di) + 44.0;
}

static double di_cell_h(const aurade_desktop_icons_t *di) {
    return di_icon_sz(di) + 52.0;
}

static int di_max_cols(const aurade_desktop_icons_t *di) {
    int c = (int)((di->screen_w - 2.0 * DI_PAD_X) / di_cell_w(di));
    return c < 1 ? 1 : c;
}

static int di_max_rows(const aurade_desktop_icons_t *di) {
    int r = (int)((di->screen_h - DI_PAD_TOP - DI_PAD_BOT) / di_cell_h(di));
    return r < 1 ? 1 : r;
}

static void di_cell_rect(const aurade_desktop_icons_t *di, int col, int row,
                         double *ox, double *oy) {
    if (ox) *ox = DI_PAD_X + col * di_cell_w(di);
    if (oy) *oy = DI_PAD_TOP + row * di_cell_h(di);
}

static bool di_slot_blocked_by_widget(const aurade_desktop_icons_t *di, int col, int row) {
    if (!di || !di->server) return false;
    double cx = 0.0, cy = 0.0;
    di_cell_rect(di, col, row, &cx, &cy);
    return widgets_config_overlaps_rect(&di->server->config, cx, cy, di_cell_w(di), di_cell_h(di));
}

static bool di_slot_occupied(const aurade_desktop_icons_t *di, int col, int row, int skip_idx) {
    if (di_slot_blocked_by_widget(di, col, row)) return true;
    for (int i = 0; i < di->count; i++) {
        if (i == skip_idx || !di->items[i].has_pos) continue;
        if (di->items[i].col == col && di->items[i].row == row) return true;
    }
    return false;
}

static void di_find_free_slot(const aurade_desktop_icons_t *di, int *out_c, int *out_r) {
    int mc = di_max_cols(di);
    int mr = di_max_rows(di);
    // Column-major from top-left (classic desktop layout)
    for (int c = 0; c < mc; c++) {
        for (int r = 0; r < mr; r++) {
            if (!di_slot_occupied(di, c, r, -1)) {
                *out_c = c;
                *out_r = r;
                return;
            }
        }
    }
    *out_c = 0;
    *out_r = 0;
}

static void di_find_free_slot_near(const aurade_desktop_icons_t *di, int pref_c, int pref_r,
                                   int skip_idx, int *out_c, int *out_r) {
    int mc = di_max_cols(di);
    int mr = di_max_rows(di);
    int best_c = -1, best_r = -1;
    double best_dist = 1e18;
    for (int c = 0; c < mc; c++) {
        for (int r = 0; r < mr; r++) {
            if (di_slot_occupied(di, c, r, skip_idx)) continue;
            double dc = (double)(c - pref_c);
            double dr = (double)(r - pref_r);
            double dist = dc * dc + dr * dr;
            if (dist < best_dist) {
                best_dist = dist;
                best_c = c;
                best_r = r;
            }
        }
    }
    if (best_c >= 0) {
        *out_c = best_c;
        *out_r = best_r;
    } else {
        di_find_free_slot(di, out_c, out_r);
    }
}

static void di_save_positions(const aurade_desktop_icons_t *di) {
    struct json_object *root = json_object_new_object();
    for (int i = 0; i < di->count; i++) {
        if (!di->items[i].has_pos) continue;
        struct json_object *pos = json_object_new_object();
        json_object_object_add(pos, "col", json_object_new_int(di->items[i].col));
        json_object_object_add(pos, "row", json_object_new_int(di->items[i].row));
        json_object_object_add(root, di->items[i].filename, pos);
    }
    json_object_to_file_ext(di->pos_file, root, JSON_C_TO_STRING_PRETTY);
    json_object_put(root);
}

static void di_load_positions(aurade_desktop_icons_t *di) {
    struct json_object *root = json_object_from_file(di->pos_file);
    int mc = di_max_cols(di);
    int mr = di_max_rows(di);

    if (root && json_object_is_type(root, json_type_object)) {
        for (int i = 0; i < di->count; i++) {
            struct json_object *pos = NULL;
            if (json_object_object_get_ex(root, di->items[i].filename, &pos) &&
                json_object_is_type(pos, json_type_object)) {
                struct json_object *jc = NULL, *jr = NULL;
                if (json_object_object_get_ex(pos, "col", &jc) &&
                    json_object_object_get_ex(pos, "row", &jr)) {
                    int c = json_object_get_int(jc);
                    int r = json_object_get_int(jr);
                    if (c >= 0 && c < mc && r >= 0 && r < mr && !di_slot_occupied(di, c, r, i)) {
                        di->items[i].col = c;
                        di->items[i].row = r;
                        di->items[i].has_pos = true;
                    }
                }
            }
        }
        json_object_put(root);
    }

    for (int i = 0; i < di->count; i++) {
        if (!di->items[i].has_pos) {
            di_find_free_slot(di, &di->items[i].col, &di->items[i].row);
            di->items[i].has_pos = true;
        }
    }
}

static void di_parse_desktop_file(const char *path, di_item_t *it) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    char line[512];
    bool in_entry = false;
    char icon_name[128] = {0};

    while (fgets(line, sizeof(line), f)) {
        line[strcspn(line, "\r\n")] = '\0';
        if (line[0] == '[') {
            in_entry = (strcmp(line, "[Desktop Entry]") == 0);
            continue;
        }
        if (!in_entry) continue;
        if (strncmp(line, "Name=", 5) == 0 && !it->label[0]) {
            snprintf(it->label, sizeof(it->label), "%s", line + 5);
        } else if (strncmp(line, "Icon=", 5) == 0 && !icon_name[0]) {
            snprintf(icon_name, sizeof(icon_name), "%s", line + 5);
        } else if (strncmp(line, "Exec=", 5) == 0 && !it->exec_cmd[0]) {
            // Strip desktop field codes (%u, %U, %f, %F, etc.)
            const char *src = line + 5;
            size_t o = 0;
            while (*src && o < sizeof(it->exec_cmd) - 1) {
                if (src[0] == '%' && src[1]) { src += 2; continue; }
                it->exec_cmd[o++] = *src++;
            }
            it->exec_cmd[o] = '\0';
        }
    }
    fclose(f);

    if (icon_name[0]) {
        it->icon = apps_load_icon(icon_name);
    }
}

static const char *di_icon_for_ext(const char *ext) {
    if (!ext || !*ext) return "text-x-generic";
    if (strcmp(ext, "pdf") == 0) return "application-pdf";
    if (strcmp(ext, "zip") == 0 || strcmp(ext, "tar") == 0 || strcmp(ext, "gz") == 0 ||
        strcmp(ext, "xz") == 0 || strcmp(ext, "7z") == 0 || strcmp(ext, "rar") == 0)
        return "package-x-generic";
    if (strcmp(ext, "mp4") == 0 || strcmp(ext, "mkv") == 0 || strcmp(ext, "webm") == 0 ||
        strcmp(ext, "mov") == 0)
        return "video-x-generic";
    if (strcmp(ext, "mp3") == 0 || strcmp(ext, "flac") == 0 || strcmp(ext, "ogg") == 0 ||
        strcmp(ext, "wav") == 0)
        return "audio-x-generic";
    if (strcmp(ext, "sh") == 0 || strcmp(ext, "py") == 0 || strcmp(ext, "c") == 0 ||
        strcmp(ext, "h") == 0 || strcmp(ext, "js") == 0 || strcmp(ext, "json") == 0)
        return "text-x-script";
    return "text-x-generic";
}

static int di_cmp_items(const void *a, const void *b) {
    const di_item_t *ia = a, *ib = b;
    if (ia->kind == DI_KIND_DIR && ib->kind != DI_KIND_DIR) return -1;
    if (ia->kind != DI_KIND_DIR && ib->kind == DI_KIND_DIR) return 1;
    return strcasecmp(ia->label, ib->label);
}

static void di_free_items(aurade_desktop_icons_t *di) {
    for (int i = 0; i < di->count; i++) {
        if (di->items[i].icon) {
            aura_image_unref(di->items[i].icon);
            di->items[i].icon = NULL;
        }
    }
    di->count = 0;
}

void desktop_icons_reload(aurade_desktop_icons_t *di) {
    if (!di) return;
    di_free_items(di);

    DIR *d = opendir(di->desktop_dir);
    if (!d) {
        desktop_icons_render(di);
        return;
    }

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL && di->count < DI_MAX_ITEMS) {
        if (ent->d_name[0] == '.') continue;

        di_item_t *it = &di->items[di->count];
        memset(it, 0, sizeof(*it));
        snprintf(it->filename, sizeof(it->filename), "%s", ent->d_name);
        snprintf(it->full_path, sizeof(it->full_path), "%s/%s", di->desktop_dir, ent->d_name);

        struct stat st;
        if (stat(it->full_path, &st) != 0) continue;

        const char *dot = strrchr(ent->d_name, '.');
        if (dot && dot[1] && strlen(dot + 1) < sizeof(it->ext)) {
            for (size_t k = 0; dot[1 + k] && k < sizeof(it->ext) - 1; k++) {
                it->ext[k] = (char)tolower((unsigned char)dot[1 + k]);
            }
        }

        if (S_ISDIR(st.st_mode)) {
            it->kind = DI_KIND_DIR;
            snprintf(it->label, sizeof(it->label), "%s", ent->d_name);
            it->icon = apps_load_icon("folder");
        } else if (strcmp(it->ext, "desktop") == 0) {
            it->kind = DI_KIND_DESKTOP;
            di_parse_desktop_file(it->full_path, it);
            if (!it->label[0]) {
                snprintf(it->label, sizeof(it->label), "%s", ent->d_name);
                char *extp = strstr(it->label, ".desktop");
                if (extp) *extp = '\0';
            }
        } else if (strcmp(it->ext, "png") == 0) {
            it->kind = DI_KIND_IMAGE;
            snprintf(it->label, sizeof(it->label), "%s", ent->d_name);
            aura_image_t *img = aura_image_from_file(it->full_path, 128, 128);
            if (img) {
                it->icon = img;
            } else {
                                it->kind = DI_KIND_FILE;
                it->icon = apps_load_icon("image-x-generic");
            }
        } else {
            it->kind = DI_KIND_FILE;
            snprintf(it->label, sizeof(it->label), "%s", ent->d_name);
            it->icon = apps_load_icon(di_icon_for_ext(it->ext));
        }
        di->count++;
    }
    closedir(d);

    qsort(di->items, (size_t)di->count, sizeof(di_item_t), di_cmp_items);
    di_load_positions(di);

    if (di->selected >= di->count) di->selected = -1;
    if (di->hovered >= di->count) di->hovered = -1;
    desktop_icons_render(di);
    if (di->server) schedule_all_outputs(di->server);
}

/* ---- Drawing ------------------------------------------------------- */

static void di_rrect(NVGcontext *vg, double x, double y, double w, double h, double r) {
    nvgBeginPath(vg);
    nvgRoundedRect(vg, (float)x, (float)y, (float)w, (float)h, (float)r);
}

static void draw_fallback_folder(NVGcontext *vg, double cx, double cy, double sz) {
    double x = cx - sz / 2.0, y = cy - sz * 0.40;
    double w = sz, h = sz * 0.80;
    di_rrect(vg, x + 2.0, y, w * 0.44, h * 0.30, 5.0);
    nvgFillColor(vg, nvgRGBAf(0.24f, 0.56f, 0.94f, 0.98f));
    nvgFill(vg);
    di_rrect(vg, x, y + h * 0.14, w, h * 0.86, 8.0);
    nvgFillPaint(vg, nvgLinearGradient(vg, 0, (float)(y + h * 0.14), 0, (float)(y + h),
                                       nvgRGBAf(0.42f, 0.74f, 1.0f, 0.98f),
                                       nvgRGBAf(0.22f, 0.52f, 0.92f, 0.98f)));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 0.28f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);
}

static void draw_fallback_file(NVGcontext *vg, double cx, double cy, double sz, const char *ext) {
    double w = sz * 0.76, h = sz * 0.94;
    double x = cx - w / 2.0, y = cy - h / 2.0;
    di_rrect(vg, x, y, w, h, 7.0);
    nvgFillPaint(vg, nvgLinearGradient(vg, 0, (float)y, 0, (float)(y + h),
                                       nvgRGBAf(0.96f, 0.97f, 0.99f, 0.96f),
                                       nvgRGBAf(0.84f, 0.87f, 0.92f, 0.96f)));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(0, 0, 0, 0.18f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    if (ext && ext[0]) {
        char up[8] = {0};
        for (int i = 0; i < 4 && ext[i]; i++) up[i] = (char)toupper((unsigned char)ext[i]);
        di_rrect(vg, x + 5.0, y + h - 18.0, w - 10.0, 13.0, 4.0);
        nvgFillColor(vg, nvgRGBAf(0.24f, 0.50f, 0.94f, 0.92f));
        nvgFill(vg);
        nvg_draw_text(vg, up, 8.5f, true, 1, 1, 1, 0.98f, (float)cx, (float)(y + h - 11.5), true, true);
    }
}

static void draw_item_at(NVGcontext *vg, const aurade_desktop_icons_t *di, const di_item_t *it,
                         double bx, double by, bool hovered, bool selected, double alpha) {
    double icon_sz = di_icon_sz(di);
    double cell_w = di_cell_w(di);
    double cell_h = di_cell_h(di);

    nvgSave(vg);

    if (selected || hovered) {
        di_rrect(vg, bx + 4.0, by + 2.0, cell_w - 8.0, cell_h - 4.0, 12.0);
        if (selected) nvgFillColor(vg, nvgRGBAf(0.28f, 0.56f, 1.0f, (float)(0.30 * alpha)));
        else nvgFillColor(vg, nvgRGBAf(1, 1, 1, (float)(0.12 * alpha)));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, (float)((selected ? 0.36 : 0.18) * alpha)));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    }

    double icx = bx + cell_w / 2.0;
    double icy = by + 8.0 + icon_sz / 2.0;

    nvgBeginPath(vg);
    nvgCircle(vg, (float)icx, (float)(icy + 3.0), (float)(icon_sz * 0.42));
    nvgFillColor(vg, nvgRGBAf(0, 0, 0, (float)(0.22 * alpha)));
    nvgFill(vg);

    int h_img = it->icon ? nvg_icon_image_from_aura(vg, it->icon) : 0;
    if (it->icon && h_img > 0 && it->icon->width > 0 && it->icon->height > 0) {
        int iw = it->icon->width, ih = it->icon->height;
        double sc = fmin(icon_sz / iw, icon_sz / ih);
        double dw = iw * sc, dh = ih * sc;
        double ix = icx - dw / 2.0, iy = icy - dh / 2.0;
        di_rrect(vg, ix, iy, dw, dh, it->kind == DI_KIND_IMAGE ? 6.0 : 0.0);
        nvgFillPaint(vg, nvgImagePattern(vg, (float)ix, (float)iy, (float)dw, (float)dh, 0,
                                         h_img, (float)alpha));
        nvgFill(vg);
        if (it->kind == DI_KIND_IMAGE) {
            di_rrect(vg, ix, iy, dw, dh, 6.0);
            nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, (float)(0.72 * alpha)));
            nvgStrokeWidth(vg, 1.5f);
            nvgStroke(vg);
        }
    } else if (it->kind == DI_KIND_DIR) {
        draw_fallback_folder(vg, icx, icy, icon_sz);
    } else {
        draw_fallback_file(vg, icx, icy, icon_sz, it->ext);
    }

    /* Label (single line, centered, ellipsized, with shadow) */
    double maxw = cell_w - 10.0;
    double tw = nvg_text_width(vg, it->label, 11.2f, selected);
    double lx = bx + 5.0 + (tw < maxw ? (maxw - tw) / 2.0 : 0.0);
    double ly = by + 13.0 + icon_sz + 7.0;
    nvg_draw_text_clamped(vg, it->label, 11.2f, selected, 0, 0, 0, (float)(0.72 * alpha),
                          (float)lx, (float)(ly + 1.2), (float)maxw);
    nvg_draw_text_clamped(vg, it->label, 11.2f, selected, 1, 1, 1, (float)(0.96 * alpha),
                          (float)lx, (float)ly, (float)maxw);
    nvgRestore(vg);
}

void desktop_icons_render(aurade_desktop_icons_t *di) {
    if (!di || !di->buffer) return;
    if (di->server && !di->server->config.desktop_icons_enabled) {
        if (di->scene_buffer) wlr_scene_node_set_enabled(&di->scene_buffer->node, false);
        if (di->swipe_clone) wlr_scene_node_set_enabled(&di->swipe_clone->node, false);
        return;
    }
    if (di->scene_buffer) {
        wlr_scene_buffer_set_opacity(di->scene_buffer, di->opacity);
        wlr_scene_node_set_enabled(&di->scene_buffer->node, di->opacity > 0.005f);
    }
    NVGcontext *vg = nvg_buffer_begin(di->buffer);
    if (!vg) return;

    for (int i = 0; i < di->count; i++) {
        if (di->dragging && i == di->drag_idx) continue;
        double bx, by;
        di_cell_rect(di, di->items[i].col, di->items[i].row, &bx, &by);
        bool is_drop = (di->dragging && i == di->drop_target_idx);
        draw_item_at(vg, di, &di->items[i], bx, by,
                     i == di->hovered || is_drop,
                     di->items[i].selected || i == di->selected || is_drop, 1.0);
    }

    if (di->marquee_active) {
        double x0 = fmin(di->marquee_start_x, di->marquee_cur_x);
        double y0 = fmin(di->marquee_start_y, di->marquee_cur_y);
        double mw = fabs(di->marquee_cur_x - di->marquee_start_x);
        double mh = fabs(di->marquee_cur_y - di->marquee_start_y);
        if (mw > 1.0 && mh > 1.0) {
            float ar = 0.28f, ag = 0.58f, ab = 1.0f;
            nvg_get_accent_color(&ar, &ag, &ab);
            di_rrect(vg, x0, y0, mw, mh, 6.0);
            nvgFillColor(vg, nvgRGBAf(ar, ag, ab, 0.20f));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(ar, ag, ab, 0.85f));
            nvgStrokeWidth(vg, 1.5f);
            nvgStroke(vg);
        }
    }

    nvg_buffer_end(di->buffer, di->scene_buffer);
    if (di->swipe_clone) {
        nvg_buffer_bind_scene(di->buffer, di->swipe_clone);
    }
}


/* ---- Context Menu -------------------------------------------------- */

static const char *CTX_ITEM_LABELS[] = {
    "Open",
    "Copy",
    "Open Desktop Folder",
    "Move to Trash",
};
#define CTX_ITEM_COUNT 4

static const char *CTX_BG_LABELS[] = {
    "Paste",
    "New Folder",
    "New Text File",
    "Open Desktop in Files",
    "Open Terminal Here",
    "Clean Up Icons",
    "Change Wallpaper...",
};
#define CTX_BG_COUNT 7

static bool di_clipboard_has_files(const aurade_desktop_icons_t *di);

static int ctx_row_count(const aurade_desktop_icons_t *di) {
    return (di->ctx_target >= 0) ? CTX_ITEM_COUNT : CTX_BG_COUNT;
}

static void di_ctx_render(aurade_desktop_icons_t *di) {
    if (!di || !di->ctx_buffer) return;

    if (!di->ctx_open) {
        wlr_scene_node_set_enabled(&di->ctx_scene->node, false);
        return;
    }

    NVGcontext *vg = nvg_buffer_begin(di->ctx_buffer);
    if (!vg) return;

    int rows = ctx_row_count(di);
    double w = DI_MENU_W;
    double h = 12.0 + rows * DI_MENU_ROW;

    di_rrect(vg, 4.0, 4.0, w - 8.0, h - 8.0, 12.0);
    nvgFillPaint(vg, nvgLinearGradient(vg, 0, 4.0f, 0, (float)(h - 4.0),
                                       nvgRGBAf(0.18f, 0.17f, 0.26f, 0.92f),
                                       nvgRGBAf(0.10f, 0.10f, 0.16f, 0.95f)));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 0.18f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    const char **labels = (di->ctx_target >= 0) ? CTX_ITEM_LABELS : CTX_BG_LABELS;
    bool can_paste = (di->ctx_target < 0) ? di_clipboard_has_files(di) : false;
    for (int i = 0; i < rows; i++) {
        double ry = 6.0 + i * DI_MENU_ROW;
        bool disabled = (di->ctx_target < 0 && i == 0 && !can_paste);
        if (i == di->ctx_hover && !disabled) {
            di_rrect(vg, 10.0, ry + 2.0, w - 20.0, DI_MENU_ROW - 4.0, 7.0);
            nvgFillColor(vg, nvgRGBAf(1, 1, 1, 0.16f));
            nvgFill(vg);
        }
        bool danger = (di->ctx_target >= 0 && i == 3);
        float alpha = disabled ? 0.38f : (i == di->ctx_hover ? 1.0f : 0.90f);
        nvg_draw_text(vg, labels[i], 12.5f, false,
                      1.0f, danger ? 0.45f : 1.0f, danger ? 0.42f : 1.0f,
                      alpha,
                      20.0f, (float)(ry + DI_MENU_ROW / 2.0), false, true);
    }

    nvg_buffer_end(di->ctx_buffer, di->ctx_scene);
    wlr_scene_node_set_position(&di->ctx_scene->node, (int)di->ctx_x, (int)di->ctx_y);
    wlr_scene_node_set_enabled(&di->ctx_scene->node, true);
    wlr_scene_node_raise_to_top(&di->ctx_scene->node);
}

static void di_open_item(aurade_desktop_icons_t *di, int idx) {
    if (idx < 0 || idx >= di->count) return;
    const di_item_t *it = &di->items[idx];
    if (it->kind == DI_KIND_DESKTOP && it->exec_cmd[0]) {
        app_launch_command(it->exec_cmd);
    } else {
        const char *argv[] = { "xdg-open", it->full_path, NULL };
        app_launch_argv(argv);
    }
}

static void di_clear_selection(aurade_desktop_icons_t *di) {
    if (!di) return;
    for (int i = 0; i < di->count; i++) di->items[i].selected = false;
    di->selected = -1;
}

static void di_select_only(aurade_desktop_icons_t *di, int idx) {
    di_clear_selection(di);
    if (di && idx >= 0 && idx < di->count) {
        di->items[idx].selected = true;
        di->selected = idx;
    }
}

static bool di_ctrl_held(const aurade_desktop_icons_t *di) {
    if (!di || !di->server || !di->server->seat) return false;
    struct wlr_keyboard *kbd = wlr_seat_get_keyboard(di->server->seat);
    if (!kbd || !kbd->xkb_state) return false;
    return xkb_state_mod_name_is_active(kbd->xkb_state, XKB_MOD_NAME_CTRL,
                                        XKB_STATE_MODS_EFFECTIVE) > 0;
}

static void di_trash_item(aurade_desktop_icons_t *di, int idx) {
    if (!di || idx < 0 || idx >= di->count) return;
    if (di->items[idx].selected) {
        const char *argv[DI_MAX_ITEMS + 4];
        int argc = 0;
        argv[argc++] = "gio";
        argv[argc++] = "trash";
        argv[argc++] = "--";
        for (int i = 0; i < di->count && argc < DI_MAX_ITEMS + 3; i++) {
            if (di->items[i].selected) argv[argc++] = di->items[i].full_path;
        }
        argv[argc] = NULL;
        if (argc > 3) app_launch_argv(argv);
    } else {
        const char *argv[] = { "gio", "trash", "--", di->items[idx].full_path, NULL };
        app_launch_argv(argv);
    }
}

/* ---- Desktop Clipboard Copy & Paste -------------------------------- */

typedef struct {
    struct wlr_data_source base;
    char *path;
    char *uri_list;
    char *gnome_files;
} di_clip_source_t;

static void di_clip_write_all(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
}

static void di_clip_send(struct wlr_data_source *source, const char *mime_type, int32_t fd) {
    di_clip_source_t *ds = wl_container_of(source, ds, base);
    const char *payload = ds->path;
    if (mime_type) {
        if (strcmp(mime_type, "text/uri-list") == 0) payload = ds->uri_list;
        else if (strcmp(mime_type, "x-special/gnome-copied-files") == 0) payload = ds->gnome_files;
    }
    if (payload && payload[0]) {
        di_clip_write_all(fd, payload, strlen(payload));
    }
    close(fd);
}

static void di_clip_destroy(struct wlr_data_source *source) {
    di_clip_source_t *ds = wl_container_of(source, ds, base);
    free(ds->path);
    free(ds->uri_list);
    free(ds->gnome_files);
    free(ds);
}

static const struct wlr_data_source_impl di_clip_source_impl = {
    .send = di_clip_send,
    .destroy = di_clip_destroy,
};

static void di_clip_add_mime(struct wlr_data_source *source, const char *mime) {
    char **p = wl_array_add(&source->mime_types, sizeof(char *));
    if (p) *p = strdup(mime);
}

static void di_uri_encode_path(char *out, size_t cap, const char *path) {
    size_t o = 0;
    if (cap < 10) { if (cap > 0) out[0] = '\0'; return; }
    memcpy(out, "file://", 7);
    o = 7;
    for (size_t i = 0; path[i] && o + 4 < cap; i++) {
        unsigned char c = (unsigned char)path[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '/' || c == '-' ||
            c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            static const char hex[] = "0123456789ABCDEF";
            out[o++] = '%';
            out[o++] = hex[(c >> 4) & 0xF];
            out[o++] = hex[c & 0xF];
        }
    }
    out[o] = '\0';
}

static void di_copy_item(aurade_desktop_icons_t *di, int idx) {
    if (!di || !di->server || !di->server->seat) return;
    if (idx < 0 || idx >= di->count) return;

    const char *paths[DI_MAX_ITEMS];
    int pcount = 0;
    if (di->items[idx].selected) {
        for (int i = 0; i < di->count && pcount < DI_MAX_ITEMS; i++) {
            if (di->items[i].selected && di->items[i].full_path[0]) {
                paths[pcount++] = di->items[i].full_path;
            }
        }
    }
    if (pcount == 0 && di->items[idx].full_path[0]) {
        paths[pcount++] = di->items[idx].full_path;
    }
    if (pcount == 0) return;

    size_t text_cap = 16, uri_cap = 32, gnome_cap = 32;
    for (int i = 0; i < pcount; i++) {
        size_t l = strlen(paths[i]);
        text_cap += l + 2;
        uri_cap += l * 3 + 16;
        gnome_cap += l * 3 + 16;
    }

    di_clip_source_t *ds = calloc(1, sizeof(*ds));
    if (!ds) return;
    wlr_data_source_init(&ds->base, &di_clip_source_impl);
    ds->path = malloc(text_cap);
    ds->uri_list = malloc(uri_cap);
    ds->gnome_files = malloc(gnome_cap);
    if (!ds->path || !ds->uri_list || !ds->gnome_files) {
        free(ds->path); free(ds->uri_list); free(ds->gnome_files); free(ds);
        return;
    }

    size_t toff = 0, uoff = 0, goff = 0;
    memcpy(ds->gnome_files, "copy\n", 5);
    goff = 5;

    for (int i = 0; i < pcount; i++) {
        size_t pl = strlen(paths[i]);
        if (toff + pl + 2 < text_cap) {
            memcpy(ds->path + toff, paths[i], pl);
            toff += pl;
            if (i + 1 < pcount) ds->path[toff++] = '\n';
        }
        char uri[1600];
        di_uri_encode_path(uri, sizeof(uri), paths[i]);
        size_t ul = strlen(uri);
        if (uoff + ul + 3 < uri_cap) {
            memcpy(ds->uri_list + uoff, uri, ul);
            uoff += ul;
            ds->uri_list[uoff++] = '\r';
            ds->uri_list[uoff++] = '\n';
        }
        if (goff + ul + 2 < gnome_cap) {
            memcpy(ds->gnome_files + goff, uri, ul);
            goff += ul;
            if (i + 1 < pcount) ds->gnome_files[goff++] = '\n';
        }
    }
    ds->path[toff] = '\0';
    ds->uri_list[uoff] = '\0';
    ds->gnome_files[goff] = '\0';

    di_clip_add_mime(&ds->base, "text/uri-list");
    di_clip_add_mime(&ds->base, "x-special/gnome-copied-files");
    di_clip_add_mime(&ds->base, "text/plain;charset=utf-8");
    di_clip_add_mime(&ds->base, "text/plain");

    uint32_t serial = wl_display_next_serial(di->server->wl_display);
    wlr_seat_set_selection(di->server->seat, &ds->base, serial);
}

static const char *di_pick_clipboard_uri_mime(struct wlr_data_source *source) {
    if (!source) return NULL;
    char **mime_ptr;
    wl_array_for_each(mime_ptr, &source->mime_types) {
        if (*mime_ptr && strcmp(*mime_ptr, "text/uri-list") == 0) return "text/uri-list";
    }
    wl_array_for_each(mime_ptr, &source->mime_types) {
        if (*mime_ptr && strcmp(*mime_ptr, "x-special/gnome-copied-files") == 0) {
            return "x-special/gnome-copied-files";
        }
    }
    return NULL;
}

static bool di_clipboard_has_files(const aurade_desktop_icons_t *di) {
    if (!di || !di->server || !di->server->seat || !di->server->seat->selection_source) {
        return false;
    }
    return di_pick_clipboard_uri_mime(di->server->seat->selection_source) != NULL;
}

static void di_make_unique_dst(const char *dir, const char *base, bool is_dir,
                               char *dst, size_t cap) {
    snprintf(dst, cap, "%s/%s", dir, base);
    if (access(dst, F_OK) != 0) return;

    const char *dot = (!is_dir) ? strrchr(base, '.') : NULL;
    char stem[256] = "";
    const char *ext = "";
    if (dot && dot != base) {
        size_t slen = (size_t)(dot - base);
        if (slen >= sizeof(stem)) slen = sizeof(stem) - 1;
        memcpy(stem, base, slen);
        stem[slen] = '\0';
        ext = dot;
    } else {
        snprintf(stem, sizeof(stem), "%s", base);
    }

    for (int n = 1; n < 1000; n++) {
        if (n == 1) {
            snprintf(dst, cap, "%s/%s (copy)%s", dir, stem, ext);
        } else {
            snprintf(dst, cap, "%s/%s (copy %d)%s", dir, stem, n, ext);
        }
        if (access(dst, F_OK) != 0) return;
    }
}

static void di_paste_from_clipboard(aurade_desktop_icons_t *di);

static void di_create_unique(aurade_desktop_icons_t *di, bool is_dir) {
    char path[600];
    for (int n = 1; n < 100; n++) {
        if (is_dir) {
            if (n == 1) snprintf(path, sizeof(path), "%s/New Folder", di->desktop_dir);
            else snprintf(path, sizeof(path), "%s/New Folder %d", di->desktop_dir, n);
        } else {
            if (n == 1) snprintf(path, sizeof(path), "%s/New File.txt", di->desktop_dir);
            else snprintf(path, sizeof(path), "%s/New File %d.txt", di->desktop_dir, n);
        }
        if (access(path, F_OK) != 0) {
            if (is_dir) mkdir(path, 0755);
            else { FILE *f = fopen(path, "w"); if (f) fclose(f); }
            break;
        }
    }
}

static void di_cleanup_arrange(aurade_desktop_icons_t *di) {
    for (int i = 0; i < di->count; i++) di->items[i].has_pos = false;
    for (int i = 0; i < di->count; i++) {
        di_find_free_slot(di, &di->items[i].col, &di->items[i].row);
        di->items[i].has_pos = true;
    }
    di_save_positions(di);
    desktop_icons_render(di);
}

void desktop_icons_close_context_menu(aurade_desktop_icons_t *di) {
    if (!di || !di->ctx_open) return;
    di->ctx_open = false;
    di->ctx_hover = -1;
    if (di->ctx_scene) wlr_scene_node_set_enabled(&di->ctx_scene->node, false);
}

bool desktop_icons_context_menu_open(const aurade_desktop_icons_t *di) {
    return di && di->ctx_open;
}

bool desktop_icons_is_dragging(const aurade_desktop_icons_t *di) {
    return di && (di->dragging || di->drag_pending || di->marquee_pending || di->marquee_active);
}

/* ---- Input Handling ------------------------------------------------ */

static int di_hit_item(const aurade_desktop_icons_t *di, double lx, double ly) {
    double cell_w = di_cell_w(di);
    double cell_h = di_cell_h(di);
    for (int i = di->count - 1; i >= 0; i--) {
        double bx, by;
        di_cell_rect(di, di->items[i].col, di->items[i].row, &bx, &by);
        if (lx >= bx + 4.0 && lx <= bx + cell_w - 4.0 &&
            ly >= by + 2.0 && ly <= by + cell_h - 2.0) {
            return i;
        }
    }
    return -1;
}

static void di_uri_encode(char *dst, size_t cap, const char *path) {
    static const char hex[] = "0123456789ABCDEF";
    size_t o = 0;
    const char *pfx = "file://";
    while (*pfx && o < cap - 1) dst[o++] = *pfx++;
    for (const unsigned char *p = (const unsigned char *)path; *p && o < cap - 4; p++) {
        unsigned char c = *p;
        if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
            (c >= '0' && c <= '9') || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            dst[o++] = (char)c;
        } else {
            dst[o++] = '%';
            dst[o++] = hex[c >> 4];
            dst[o++] = hex[c & 0x0F];
        }
    }
    dst[o] = '\0';
}

typedef struct {
    char full_path[512];
    char uri[1536];
} di_offer_data_t;

static void di_offer_accept(struct wl_client *c, struct wl_resource *r,
                            uint32_t serial, const char *mime) {
    (void)c; (void)r; (void)serial; (void)mime;
}

static void di_offer_receive(struct wl_client *c, struct wl_resource *r,
                             const char *mime, int32_t fd) {
    (void)c;
    di_offer_data_t *d = wl_resource_get_user_data(r);
    if (d) {
        char payload[2048];
        int len = 0;
        if (mime && strcmp(mime, "text/uri-list") == 0) {
            len = snprintf(payload, sizeof(payload), "%s\r\n", d->uri);
        } else if (mime && strcmp(mime, "x-special/gnome-copied-files") == 0) {
            len = snprintf(payload, sizeof(payload), "copy\n%s", d->uri);
        } else {
            len = snprintf(payload, sizeof(payload), "%s", d->full_path);
        }
        if (len > 0) {
            ssize_t w = write(fd, payload, (size_t)len);
            (void)w;
        }
    }
    close(fd);
}

static void di_offer_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void di_offer_finish(struct wl_client *c, struct wl_resource *r) {
    (void)c; (void)r;
}

static void di_offer_set_actions(struct wl_client *c, struct wl_resource *r,
                                 uint32_t dnd_actions, uint32_t preferred_action) {
    (void)c; (void)r; (void)dnd_actions; (void)preferred_action;
}

static const struct wl_data_offer_interface di_offer_impl = {
    .accept = di_offer_accept,
    .receive = di_offer_receive,
    .destroy = di_offer_destroy,
    .finish = di_offer_finish,
    .set_actions = di_offer_set_actions,
};

static void di_offer_res_destroy(struct wl_resource *r) {
    di_offer_data_t *d = wl_resource_get_user_data(r);
    free(d);
}

static void di_render_drag_sprite(aurade_desktop_icons_t *di) {
    if (!di || !di->drag_buffer) return;
    NVGcontext *vg = nvg_buffer_begin(di->drag_buffer);
    if (!vg) return;
    if (di->drag_idx >= 0 && di->drag_idx < di->count) {
        draw_item_at(vg, di, &di->items[di->drag_idx], 0, 0, true, true, 0.88);
    }
    nvg_buffer_end(di->drag_buffer, di->drag_scene);
    wlr_scene_node_set_enabled(&di->drag_scene->node, true);
    wlr_scene_node_raise_to_top(&di->drag_scene->node);
}

static void di_dnd_leave(aurade_desktop_icons_t *di) {
    if (!di) return;
    if (di->dnd_dd_res) {
        wl_data_device_send_leave(di->dnd_dd_res);
    }
    di->dnd_surface = NULL;
    di->dnd_dd_res = NULL;
    di->dnd_offer = NULL;
}

void desktop_icons_update_dnd(aurade_desktop_icons_t *di, double lx, double ly,
                              struct wlr_surface *surface, double sx, double sy,
                              uint32_t time_msec) {
    (void)lx; (void)ly;
    if (!di || !di->dragging || !di->server || !di->server->seat) return;
    if (di->drag_idx < 0 || di->drag_idx >= di->count) return;

    if (surface != di->dnd_surface) {
        di_dnd_leave(di);
        if (surface && surface->resource) {
            struct wl_client *client = wl_resource_get_client(surface->resource);
            struct wlr_seat_client *sc = wlr_seat_client_for_wl_client(di->server->seat, client);
            if (sc && !wl_list_empty(&sc->data_devices)) {
                struct wl_resource *dd_res = wl_resource_from_link(sc->data_devices.next);
                uint32_t ver = (uint32_t)wl_resource_get_version(dd_res);
                struct wl_resource *offer = wl_resource_create(client, &wl_data_offer_interface, ver, 0);
                if (offer) {
                    di_offer_data_t *od = calloc(1, sizeof(*od));
                    if (od) {
                        snprintf(od->full_path, sizeof(od->full_path), "%s", di->items[di->drag_idx].full_path);
                        di_uri_encode(od->uri, sizeof(od->uri), od->full_path);
                        wl_resource_set_implementation(offer, &di_offer_impl, od, di_offer_res_destroy);

                        wl_data_device_send_data_offer(dd_res, offer);
                        wl_data_offer_send_offer(offer, "text/uri-list");
                        wl_data_offer_send_offer(offer, "x-special/gnome-copied-files");
                        wl_data_offer_send_offer(offer, "text/plain;charset=utf-8");
                        wl_data_offer_send_offer(offer, "text/plain");
                        if (ver >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION) {
                            wl_data_offer_send_source_actions(offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                            wl_data_offer_send_action(offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                        }
                        uint32_t serial = wl_display_next_serial(di->server->wl_display);
                        wl_data_device_send_enter(dd_res, serial, surface->resource,
                                                  wl_fixed_from_double(sx), wl_fixed_from_double(sy), offer);
                        di->dnd_surface = surface;
                        di->dnd_dd_res = dd_res;
                        di->dnd_offer = offer;
                    } else {
                        wl_resource_destroy(offer);
                    }
                }
            }
        }
    } else if (surface && di->dnd_dd_res) {
        wl_data_device_send_motion(di->dnd_dd_res, time_msec,
                                   wl_fixed_from_double(sx), wl_fixed_from_double(sy));
    }
}

void desktop_icons_drop_on_surface(aurade_desktop_icons_t *di,
                                   struct wlr_surface *surface, double sx, double sy) {
    if (!di) return;
    if (di->marquee_pending || di->marquee_active) {
        di->marquee_pending = false;
        di->marquee_active = false;
        desktop_icons_render(di);
        if (di->server) schedule_all_outputs(di->server);
        return;
    }
    if (!di->dragging || di->drag_idx < 0 || di->drag_idx >= di->count) {
        desktop_icons_cancel_drag(di);
        return;
    }
    if (surface && surface != di->dnd_surface) {
        desktop_icons_update_dnd(di, 0, 0, surface, sx, sy, (uint32_t)di_now_ms());
    }
    if (di->dnd_dd_res) {
        wl_data_device_send_drop(di->dnd_dd_res);
        wl_data_device_send_leave(di->dnd_dd_res);
        di->dnd_surface = NULL;
        di->dnd_dd_res = NULL;
        di->dnd_offer = NULL;
    }
    desktop_icons_cancel_drag(di);
}

typedef struct {
    aurade_desktop_icons_t *di;
    int fd;
    struct wl_event_source *src;
    char buf[4096];
    size_t len;
} di_ext_drop_t;

static void di_uri_decode(char *dst, size_t cap, const char *src, size_t slen) {
    size_t o = 0;
    for (size_t i = 0; i < slen && o < cap - 1; i++) {
        if (src[i] == '%' && i + 2 < slen &&
            isxdigit((unsigned char)src[i + 1]) && isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = { src[i + 1], src[i + 2], '\0' };
            char ch = (char)strtol(hex, NULL, 16);
            if (ch == '\0') break; // reject NUL-byte injection
            dst[o++] = ch;
            i += 2;
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

static int on_ext_drop_readable(int fd, uint32_t mask, void *data) {
    (void)mask;
    di_ext_drop_t *ed = data;
    ssize_t n = read(fd, ed->buf + ed->len, sizeof(ed->buf) - 1 - ed->len);
    if (n > 0) {
        ed->len += (size_t)n;
        return 0;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        return 0;
    }

    ed->buf[ed->len] = '\0';
    char *p = ed->buf;
    while (*p) {
        char *nl = strpbrk(p, "\r\n");
        size_t l = nl ? (size_t)(nl - p) : strlen(p);
        if (l > 7 && strncmp(p, "file://", 7) == 0) {
            const char *uri_path = p + 7;
            size_t uri_len = l - 7;
            if (uri_len > 9 && strncmp(uri_path, "localhost/", 10) == 0) {
                uri_path += 9;
                uri_len -= 9;
            }
            char src_path[512];
            di_uri_decode(src_path, sizeof(src_path), uri_path, uri_len);
            const char *base = strrchr(src_path, '/');
            if (base && base[1] &&
                strcmp(base + 1, ".") != 0 && strcmp(base + 1, "..") != 0) {
                struct stat st;
                bool is_dir = (stat(src_path, &st) == 0 && S_ISDIR(st.st_mode));
                char dst_path[1024];
                di_make_unique_dst(ed->di->desktop_dir, base + 1, is_dir, dst_path, sizeof(dst_path));
                const char *argv[] = { "cp", "-r", "--", src_path, dst_path, NULL };
                app_launch_argv(argv);
            }
        }
        if (!nl) break;
        p = nl + 1;
        while (*p == '\r' || *p == '\n') p++;
    }

    wl_event_source_remove(ed->src);
    close(fd);
    free(ed);
    return 0;
}

static void di_paste_from_clipboard(aurade_desktop_icons_t *di) {
    if (!di || !di->server || !di->server->seat) return;
    struct wlr_data_source *source = di->server->seat->selection_source;
    const char *mime = di_pick_clipboard_uri_mime(source);
    if (!source || !mime) return;

    int fds[2];
    if (pipe(fds) != 0) return;
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    di_ext_drop_t *ed = calloc(1, sizeof(*ed));
    if (!ed) { close(fds[0]); close(fds[1]); return; }
    ed->di = di;
    ed->fd = fds[0];
    struct wl_event_loop *loop = wl_display_get_event_loop(di->server->wl_display);
    ed->src = wl_event_loop_add_fd(loop, fds[0], WL_EVENT_READABLE | WL_EVENT_HANGUP,
                                   on_ext_drop_readable, ed);
    wlr_data_source_send(source, mime, fds[1]);
}

void desktop_icons_receive_external_drop(aurade_desktop_icons_t *di,
                                         struct wlr_data_source *source,
                                         double lx, double ly) {
    (void)lx; (void)ly;
    if (!di || !di->server || !source) return;
    int fds[2];
    if (pipe(fds) != 0) return;
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    di_ext_drop_t *ed = calloc(1, sizeof(*ed));
    if (!ed) { close(fds[0]); close(fds[1]); return; }
    ed->di = di;
    ed->fd = fds[0];
    struct wl_event_loop *loop = wl_display_get_event_loop(di->server->wl_display);
    ed->src = wl_event_loop_add_fd(loop, fds[0], WL_EVENT_READABLE, on_ext_drop_readable, ed);

    wlr_data_source_send(source, "text/uri-list", fds[1]);
}

static void di_move_into_folder(aurade_desktop_icons_t *di, int src_idx, int dir_idx) {
    if (src_idx < 0 || src_idx >= di->count || dir_idx < 0 || dir_idx >= di->count) return;
    if (src_idx == dir_idx || di->items[dir_idx].kind != DI_KIND_DIR) return;

    char dst[1024];
    snprintf(dst, sizeof(dst), "%s/%s",
             di->items[dir_idx].full_path, di->items[src_idx].filename);
    if (access(dst, F_OK) == 0) return; // avoid overwriting existing file

    if (rename(di->items[src_idx].full_path, dst) != 0) {
        const char *argv[] = { "mv", "--", di->items[src_idx].full_path, dst, NULL };
        app_launch_argv(argv);
    }
}

void desktop_icons_cancel_drag(aurade_desktop_icons_t *di) {
    if (!di) return;
    di_dnd_leave(di);
    if (di->drag_scene) wlr_scene_node_set_enabled(&di->drag_scene->node, false);
    if (!di->dragging && !di->drag_pending) return;
    di->dragging = false;
    di->drag_pending = false;
    di->drag_idx = -1;
    di->drop_target_idx = -1;
    desktop_icons_render(di);
    if (di->server) schedule_all_outputs(di->server);
}

bool desktop_icons_handle_motion(aurade_desktop_icons_t *di, double lx, double ly) {
    if (!di || (di->server && !di->server->config.desktop_icons_enabled)) return false;

    if (di->ctx_open) {
        int rows = ctx_row_count(di);
        double h = 12.0 + rows * DI_MENU_ROW;
        int hov = -1;
        if (lx >= di->ctx_x + 4.0 && lx <= di->ctx_x + DI_MENU_W - 4.0 &&
            ly >= di->ctx_y + 6.0 && ly <= di->ctx_y + h - 6.0) {
            hov = (int)((ly - (di->ctx_y + 6.0)) / DI_MENU_ROW);
            if (hov < 0 || hov >= rows) hov = -1;
        }
        if (hov != di->ctx_hover) {
            di->ctx_hover = hov;
            di_ctx_render(di);
        }
        return true;
    }

    if (di->marquee_pending || di->marquee_active) {
        di->marquee_cur_x = lx;
        di->marquee_cur_y = ly;
        if (di->marquee_pending && hypot(lx - di->marquee_start_x, ly - di->marquee_start_y) >= 4.0) {
            di->marquee_pending = false;
            di->marquee_active = true;
        }
        if (di->marquee_active) {
            double x0 = fmin(di->marquee_start_x, di->marquee_cur_x);
            double y0 = fmin(di->marquee_start_y, di->marquee_cur_y);
            double x1 = fmax(di->marquee_start_x, di->marquee_cur_x);
            double y1 = fmax(di->marquee_start_y, di->marquee_cur_y);
            double cw = di_cell_w(di), ch = di_cell_h(di);
            int first_sel = -1;
            for (int i = 0; i < di->count; i++) {
                double bx, by;
                di_cell_rect(di, di->items[i].col, di->items[i].row, &bx, &by);
                bool hits = (bx + cw >= x0 && bx <= x1 && by + ch >= y0 && by <= y1);
                di->items[i].selected = hits;
                if (hits && first_sel < 0) first_sel = i;
            }
            di->selected = first_sel;
            desktop_icons_render(di);
            if (di->server) schedule_all_outputs(di->server);
        }
        return true;
    }

    if (di->drag_pending || di->dragging) {
        di->drag_cur_x = lx;
        di->drag_cur_y = ly;
        if (di->drag_pending && hypot(lx - di->drag_start_x, ly - di->drag_start_y) >= 6.0) {
            di->drag_pending = false;
            di->dragging = true;
            di_render_drag_sprite(di);
            desktop_icons_render(di);
            if (di->server) schedule_all_outputs(di->server);
        }
        if (di->dragging) {
            if (di->drag_scene) {
                wlr_scene_node_set_position(&di->drag_scene->node,
                                            (int)(lx - di->drag_off_x),
                                            (int)(ly - di->drag_off_y));
            }
            if (di->server && di->server->clipboard_menu &&
                clipboard_menu_is_open(di->server->clipboard_menu)) {
                bool over_cb = clipboard_menu_contains(di->server->clipboard_menu, lx, ly);
                clipboard_menu_set_drag_hover(di->server->clipboard_menu, over_cb);
            }
            int hit = di_hit_item(di, lx, ly);
            int new_drop = (hit >= 0 && hit != di->drag_idx && di->items[hit].kind == DI_KIND_DIR) ? hit : -1;
            if (new_drop != di->drop_target_idx) {
                di->drop_target_idx = new_drop;
                desktop_icons_render(di);
                if (di->server) schedule_all_outputs(di->server);
            }
        }
        return true;
    }

    int h = di_hit_item(di, lx, ly);
    if (h != di->hovered) {
        di->hovered = h;
        desktop_icons_render(di);
        if (di->server) schedule_all_outputs(di->server);
    }
    return false;
}

bool desktop_icons_handle_button(aurade_desktop_icons_t *di, double lx, double ly,
                                 uint32_t button, bool pressed) {
    if (!di || (di->server && !di->server->config.desktop_icons_enabled)) return false;

    if (di->ctx_open) {
        if (!pressed) return true;
        int rows = ctx_row_count(di);
        double h = 12.0 + rows * DI_MENU_ROW;
        if (lx >= di->ctx_x + 4.0 && lx <= di->ctx_x + DI_MENU_W - 4.0 &&
            ly >= di->ctx_y + 6.0 && ly <= di->ctx_y + h - 6.0) {
            int r = (int)((ly - (di->ctx_y + 6.0)) / DI_MENU_ROW);
            int tgt = di->ctx_target;
            desktop_icons_close_context_menu(di);
            if (tgt >= 0) {
                if (r == 0) di_open_item(di, tgt);
                else if (r == 1) di_copy_item(di, tgt);
                else if (r == 2) {
                    const char *argv[] = { "xdg-open", di->desktop_dir, NULL };
                    app_launch_argv(argv);
                } else if (r == 3) di_trash_item(di, tgt);
            } else {
                if (r == 0) {
                    if (di_clipboard_has_files(di)) di_paste_from_clipboard(di);
                } else if (r == 1) di_create_unique(di, true);
                else if (r == 2) di_create_unique(di, false);
                else if (r == 3) {
                    const char *argv[] = { "xdg-open", di->desktop_dir, NULL };
                    app_launch_argv(argv);
                } else if (r == 4) {
                    const char *argv[] = { "sh", "-c", "kitty || foot || alacritty || gnome-terminal || x-terminal-emulator", NULL };
                    app_launch_argv_in_dir(argv, di->desktop_dir);
                } else if (r == 5) di_cleanup_arrange(di);
                else if (r == 6) app_launch_settings("appearance");
            }
            return true;
        }
        desktop_icons_close_context_menu(di);
        return true;
    }

    if (!pressed) {
        if (di->marquee_pending || di->marquee_active) {
            di->marquee_pending = false;
            di->marquee_active = false;
            desktop_icons_render(di);
            if (di->server) schedule_all_outputs(di->server);
            return true;
        }
        if (di->drag_scene) wlr_scene_node_set_enabled(&di->drag_scene->node, false);
        di_dnd_leave(di);
        if (di->dragging && di->drag_idx >= 0 && di->drag_idx < di->count) {
            if (di->server && di->server->clipboard_menu &&
                clipboard_menu_is_open(di->server->clipboard_menu) &&
                clipboard_menu_contains(di->server->clipboard_menu, lx, ly)) {
                if (di->items[di->drag_idx].selected) {
                    for (int i = 0; i < di->count; i++) {
                        if (di->items[i].selected) {
                            clipboard_menu_add_file(di->server->clipboard_menu, di->items[i].full_path);
                        }
                    }
                } else {
                    clipboard_menu_add_file(di->server->clipboard_menu, di->items[di->drag_idx].full_path);
                }
                clipboard_menu_set_drag_hover(di->server->clipboard_menu, false);
                di->dragging = false;
                di->drag_pending = false;
                di->drag_idx = -1;
                di->drop_target_idx = -1;
                desktop_icons_render(di);
                schedule_all_outputs(di->server);
                return true;
            }
            if (di->server && di->server->clipboard_menu &&
                clipboard_menu_is_open(di->server->clipboard_menu)) {
                clipboard_menu_set_drag_hover(di->server->clipboard_menu, false);
            }
            int hit = di_hit_item(di, lx, ly);
            if (hit >= 0 && hit != di->drag_idx && di->items[hit].kind == DI_KIND_DIR) {
                di_move_into_folder(di, di->drag_idx, hit);
            } else {
                double cw = di_cell_w(di), ch = di_cell_h(di);
                double cx = lx - di->drag_off_x + cw / 2.0;
                double cy = ly - di->drag_off_y + ch / 2.0;
                int col = (int)floor((cx - DI_PAD_X) / cw);
                int row = (int)floor((cy - DI_PAD_TOP) / ch);
                int mc = di_max_cols(di), mr = di_max_rows(di);
                if (col < 0) col = 0;
                if (col >= mc) col = mc - 1;
                if (row < 0) row = 0;
                if (row >= mr) row = mr - 1;
                if (!di_slot_occupied(di, col, row, di->drag_idx)) {
                    di->items[di->drag_idx].col = col;
                    di->items[di->drag_idx].row = row;
                    di_save_positions(di);
                }
            }
            di->dragging = false;
            di->drag_pending = false;
            di->drag_idx = -1;
            di->drop_target_idx = -1;
            desktop_icons_render(di);
            if (di->server) schedule_all_outputs(di->server);
            return true;
        }
        di->drag_pending = false;
        di->drag_idx = -1;
        di->drop_target_idx = -1;
        return false;
    }

    int hit = di_hit_item(di, lx, ly);

    if (button == BTN_RIGHT) {
        if (hit >= 0) {
            if (!di->items[hit].selected) di_select_only(di, hit);
        } else {
            di_clear_selection(di);
        }
        di->ctx_target = hit;
        di->ctx_open = true;
        di->ctx_hover = -1;
        int rows = ctx_row_count(di);
        double mh = 12.0 + rows * DI_MENU_ROW;
        di->ctx_x = lx;
        di->ctx_y = ly;
        if (di->ctx_x + DI_MENU_W > di->screen_w - 6.0) di->ctx_x = di->screen_w - DI_MENU_W - 6.0;
        if (di->ctx_y + mh > di->screen_h - 6.0) di->ctx_y = di->screen_h - mh - 6.0;
        desktop_icons_render(di);
        di_ctx_render(di);
        if (di->server) schedule_all_outputs(di->server);
        return true;
    }

    if (button == BTN_LEFT) {
        if (hit >= 0) {
            uint64_t now = di_now_ms();
            if (hit == di->last_click_idx && (now - di->last_click_ms) < 420) {
                di->last_click_ms = 0;
                di->last_click_idx = -1;
                di_open_item(di, hit);
                return true;
            }
            di->last_click_ms = now;
            di->last_click_idx = hit;
            if (di_ctrl_held(di)) {
                di->items[hit].selected = !di->items[hit].selected;
                di->selected = di->items[hit].selected ? hit : -1;
                if (di->selected < 0) {
                    for (int i = 0; i < di->count; i++) {
                        if (di->items[i].selected) { di->selected = i; break; }
                    }
                }
            } else if (!di->items[hit].selected) {
                di_select_only(di, hit);
            } else {
                di->selected = hit;
            }

            double bx, by;
            di_cell_rect(di, di->items[hit].col, di->items[hit].row, &bx, &by);
            di->drag_pending = true;
            di->drag_idx = hit;
            di->drag_start_x = lx;
            di->drag_start_y = ly;
            di->drag_cur_x = lx;
            di->drag_cur_y = ly;
            di->drag_off_x = lx - bx;
            di->drag_off_y = ly - by;

            desktop_icons_render(di);
            if (di->server) schedule_all_outputs(di->server);
            return true;
        } else {
            di_clear_selection(di);
            di->marquee_pending = true;
            di->marquee_active = false;
            di->marquee_start_x = lx;
            di->marquee_start_y = ly;
            di->marquee_cur_x = lx;
            di->marquee_cur_y = ly;
            desktop_icons_render(di);
            if (di->server) schedule_all_outputs(di->server);
            return true;
        }
    }
    return false;
}

bool desktop_icons_handle_key(aurade_desktop_icons_t *di, uint32_t sym,
                              uint32_t latin_sym, bool ctrl, bool pressed) {
    if (!di || !pressed || (di->server && !di->server->config.desktop_icons_enabled)) return false;
    if (di->ctx_open && sym == XKB_KEY_Escape) {
        desktop_icons_close_context_menu(di);
        return true;
    }
    if (!di->server || !di->server->focused_view) {
        if (ctrl && (sym == XKB_KEY_a || sym == XKB_KEY_A ||
                     latin_sym == XKB_KEY_a || latin_sym == XKB_KEY_A)) {
            for (int i = 0; i < di->count; i++) di->items[i].selected = true;
            di->selected = di->count > 0 ? 0 : -1;
            desktop_icons_render(di);
            if (di->server) schedule_all_outputs(di->server);
            return true;
        }
        if (ctrl && (sym == XKB_KEY_v || sym == XKB_KEY_V ||
                     latin_sym == XKB_KEY_v || latin_sym == XKB_KEY_V)) {
            if (di_clipboard_has_files(di)) {
                di_paste_from_clipboard(di);
                return true;
            }
        }
        if (di->selected >= 0 && di->selected < di->count) {
            if (ctrl && (sym == XKB_KEY_c || sym == XKB_KEY_C ||
                         latin_sym == XKB_KEY_c || latin_sym == XKB_KEY_C)) {
                di_copy_item(di, di->selected);
                return true;
            }
            if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
                di_open_item(di, di->selected);
                return true;
            }
            if (sym == XKB_KEY_Delete) {
                di_trash_item(di, di->selected);
                return true;
            }
        }
    }
    return false;
}

/* ---- inotify live watch -------------------------------------------- */

static int on_desktop_inotify(int fd, uint32_t mask, void *data) {
    (void)mask;
    aurade_desktop_icons_t *di = data;
    char buf[4096];
    while (read(fd, buf, sizeof(buf)) > 0) {}
    desktop_icons_reload(di);
    return 0;
}

/* ---- Lifecycle ----------------------------------------------------- */

aurade_desktop_icons_t *desktop_icons_create(aurade_server_t *server) {
    aurade_desktop_icons_t *di = calloc(1, sizeof(*di));
    if (!di) return NULL;
    di->server = server;
    di->screen_w = server->screen_width > 0 ? server->screen_width : 1920;
    di->screen_h = server->screen_height > 0 ? server->screen_height : 1080;
    di->hovered = -1;
    di->selected = -1;
    di->drag_idx = -1;
    di->last_click_idx = -1;
    di->ctx_target = -1;
    di->ctx_hover = -1;
    di->inotify_fd = -1;
    di->watch_wd = -1;
    di->opacity = 1.0f;

    di_resolve_paths(di);

    di->buffer = nvg_buffer_create(di->screen_w, di->screen_h);
    di->scene_buffer = wlr_scene_buffer_create(server->wallpaper_tree, NULL);
    wlr_scene_node_set_position(&di->scene_buffer->node, 0, 0);
    di->swipe_clone = wlr_scene_buffer_create(server->wallpaper_tree, NULL);
    if (di->swipe_clone) {
        wlr_scene_node_set_position(&di->swipe_clone->node, 0, 0);
        wlr_scene_node_set_enabled(&di->swipe_clone->node, false);
    }

    di->ctx_buffer = nvg_buffer_create((int)DI_MENU_W, (int)(12.0 + CTX_BG_COUNT * DI_MENU_ROW));
    di->ctx_scene = wlr_scene_buffer_create(server->overlay_tree, NULL);
    wlr_scene_node_set_enabled(&di->ctx_scene->node, false);

    di->drag_buffer = nvg_buffer_create((int)di_cell_w(di), (int)di_cell_h(di));
    di->drag_scene = wlr_scene_buffer_create(server->drag_tree, NULL);
    wlr_scene_node_set_enabled(&di->drag_scene->node, false);

    di->inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (di->inotify_fd >= 0) {
        di->watch_wd = inotify_add_watch(di->inotify_fd, di->desktop_dir,
                                         IN_CREATE | IN_DELETE | IN_MOVED_FROM | IN_MOVED_TO | IN_CLOSE_WRITE);
        struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
        di->inotify_src = wl_event_loop_add_fd(loop, di->inotify_fd, WL_EVENT_READABLE, on_desktop_inotify, di);
    }

    desktop_icons_reload(di);
    return di;
}

void desktop_icons_set_opacity(aurade_desktop_icons_t *di, float opacity) {
    if (!di) return;
    if (opacity < 0.0f) opacity = 0.0f;
    if (opacity > 1.0f) opacity = 1.0f;
    di->opacity = opacity;
    bool enabled = !di->server || di->server->config.desktop_icons_enabled;
    bool show = enabled && (opacity > 0.005f);
    if (di->scene_buffer) {
        wlr_scene_buffer_set_opacity(di->scene_buffer, opacity);
        wlr_scene_node_set_enabled(&di->scene_buffer->node, show);
    }
    if (di->swipe_clone) {
        wlr_scene_buffer_set_opacity(di->swipe_clone, opacity);
        wlr_scene_node_set_enabled(&di->swipe_clone->node, show && di->swipe_has_second);
    }
}

void desktop_icons_set_swipe_offset(aurade_desktop_icons_t *di, int x1, bool has_second, int x2) {
    if (!di || !di->scene_buffer) return;
    di->swipe_x1 = x1;
    di->swipe_has_second = has_second;
    di->swipe_x2 = x2;
    wlr_scene_node_set_position(&di->scene_buffer->node, x1, 0);
    if (di->swipe_clone) {
        bool enabled = !di->server || di->server->config.desktop_icons_enabled;
        bool show = enabled && (di->opacity > 0.005f) && has_second && di->buffer && di->buffer->tex != 0;
        if (show) {
            wlr_scene_buffer_set_opacity(di->swipe_clone, di->opacity);
            wlr_scene_node_set_position(&di->swipe_clone->node, x2, 0);
            wlr_scene_node_set_enabled(&di->swipe_clone->node, true);
        } else {
            wlr_scene_node_set_enabled(&di->swipe_clone->node, false);
        }
    }
}

void desktop_icons_reflow_around_widgets(aurade_desktop_icons_t *di) {
    if (!di || !di->server) return;
    int mc = di_max_cols(di);
    int mr = di_max_rows(di);
    bool moved = false;
    for (int i = 0; i < di->count; i++) {
        if (!di->items[i].has_pos) continue;
        bool oob = (di->items[i].col < 0 || di->items[i].col >= mc ||
                    di->items[i].row < 0 || di->items[i].row >= mr);
        if (oob || di_slot_blocked_by_widget(di, di->items[i].col, di->items[i].row)) {
            int pref_c = di->items[i].col;
            int pref_r = di->items[i].row;
            if (pref_c < 0) pref_c = 0;
            if (pref_c >= mc) pref_c = mc - 1;
            if (pref_r < 0) pref_r = 0;
            if (pref_r >= mr) pref_r = mr - 1;
            int nc = pref_c, nr = pref_r;
            di_find_free_slot_near(di, pref_c, pref_r, i, &nc, &nr);
            if (nc != di->items[i].col || nr != di->items[i].row) {
                di->items[i].col = nc;
                di->items[i].row = nr;
                moved = true;
            }
        }
    }
    if (moved) {
        di_save_positions(di);
        desktop_icons_render(di);
        schedule_all_outputs(di->server);
    }
}

void desktop_icons_apply_config(aurade_desktop_icons_t *di) {
    if (!di) return;
    bool enabled = !di->server || di->server->config.desktop_icons_enabled;
    if (!enabled) {
        desktop_icons_close_context_menu(di);
        desktop_icons_cancel_drag(di);
        if (di->scene_buffer) wlr_scene_node_set_enabled(&di->scene_buffer->node, false);
        if (di->swipe_clone) wlr_scene_node_set_enabled(&di->swipe_clone->node, false);
        if (di->buffer) nvg_buffer_resize(di->buffer, 1, 1);
        if (di->server) schedule_all_outputs(di->server);
        return;
    }
    if (di->buffer && (di->buffer->width != di->screen_w || di->buffer->height != di->screen_h)) {
        nvg_buffer_resize(di->buffer, di->screen_w, di->screen_h);
    }
    int cw = (int)di_cell_w(di);
    int ch = (int)di_cell_h(di);
    if (di->drag_buffer && (di->drag_buffer->width != cw || di->drag_buffer->height != ch)) {
        nvg_buffer_resize(di->drag_buffer, cw, ch);
    }
    if (di->scene_buffer) {
        wlr_scene_buffer_set_opacity(di->scene_buffer, di->opacity);
        wlr_scene_node_set_enabled(&di->scene_buffer->node, di->opacity > 0.005f);
    }
    desktop_icons_reflow_around_widgets(di);
    desktop_icons_render(di);
    if (di->server) schedule_all_outputs(di->server);
}

void desktop_icons_resize(aurade_desktop_icons_t *di, int width, int height) {
    if (!di || width <= 0 || height <= 0) return;
    if (di->screen_w == width && di->screen_h == height) return;
    di->screen_w = width;
    di->screen_h = height;
    nvg_buffer_resize(di->buffer, width, height);
    desktop_icons_reflow_around_widgets(di);
    desktop_icons_render(di);
}

void desktop_icons_destroy(aurade_desktop_icons_t *di) {
    if (!di) return;
    if (di->inotify_src) wl_event_source_remove(di->inotify_src);
    if (di->inotify_fd >= 0) close(di->inotify_fd);
    di_free_items(di);
    if (di->swipe_clone) wlr_scene_node_destroy(&di->swipe_clone->node);
    if (di->drag_buffer) nvg_buffer_destroy(di->drag_buffer);
    if (di->ctx_buffer) nvg_buffer_destroy(di->ctx_buffer);
    if (di->buffer) nvg_buffer_destroy(di->buffer);
    free(di);
}
