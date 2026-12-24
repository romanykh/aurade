#include "mission_control.h"
#include "topbar.h"
#include "dock.h"
#include "widgets.h"
#include "desktop_icons.h"
#include "notifications.h"
#include "music_pill.h"
#include "../shell/wallpaper.h"
#include "../util/apps.h"
#include "../window/xdg_shell.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <time.h>
#include <drm_fourcc.h>
#include <wlr/render/wlr_texture.h>
#include <wlr/types/wlr_buffer.h>

#define MC_FONT "Inter, Adwaita Sans, sans-serif"

static double mc_ease_out_cubic(double p) {
    if (p <= 0.0) return 0.0;
    if (p >= 1.0) return 1.0;
    double inv = 1.0 - p;
    return 1.0 - inv * inv * inv;
}

typedef struct {
    double r, g, b, a;
} mc_rgba_t;

typedef struct {
    mc_rgba_t panel_top, panel_bottom;
    mc_rgba_t border, highlight;
    mc_rgba_t text, text_dim;
    mc_rgba_t accent;
    bool dark;
} mc_theme_t;

static mc_theme_t mc_get_theme(const aurade_mission_control_t *mc) {
    bool dark = (mc && mc->server) ? mc->server->config.dark_mode : true;
    mc_theme_t t = {0};
    float ar = 0.0f, ag = 0.48f, ab = 1.0f;
    nvg_get_accent_color(&ar, &ag, &ab);
    t.dark = dark;
    t.accent = (mc_rgba_t){ar, ag, ab, 1.0};

    if (dark) {
        t.panel_top    = (mc_rgba_t){0.17, 0.19, 0.23, 0.88};
        t.panel_bottom = (mc_rgba_t){0.10, 0.11, 0.14, 0.94};
        t.border       = (mc_rgba_t){1.00, 1.00, 1.00, 0.15};
        t.highlight    = (mc_rgba_t){1.00, 1.00, 1.00, 0.22};
        t.text         = (mc_rgba_t){1.00, 1.00, 1.00, 0.96};
        t.text_dim     = (mc_rgba_t){0.84, 0.86, 0.90, 0.65};
    } else {
        t.panel_top    = (mc_rgba_t){0.96, 0.96, 0.98, 0.88};
        t.panel_bottom = (mc_rgba_t){0.88, 0.89, 0.92, 0.94};
        t.border       = (mc_rgba_t){1.00, 1.00, 1.00, 0.65};
        t.highlight    = (mc_rgba_t){1.00, 1.00, 1.00, 0.90};
        t.text         = (mc_rgba_t){0.10, 0.10, 0.12, 0.94};
        t.text_dim     = (mc_rgba_t){0.34, 0.36, 0.40, 0.75};
    }
    return t;
}

typedef struct {
    double bar_x, bar_y, bar_w, bar_h;
    double thumb_w, thumb_h, gap;
    double pad_x, pad_top, pad_bottom;
    double label_gap, label_h;
    double plus_cx, plus_cy, plus_r;
    double tray_x, tray_y, tray_w, tray_h;
    double plus_sz;
} mc_bar_geom_t;

static void mc_compute_bar_geom(const aurade_mission_control_t *mc, mc_bar_geom_t *g, double p) {
    int num_ws = (mc && mc->server && mc->server->num_workspaces > 0)
                 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
    int screen_w = (mc && mc->screen_width > 0) ? mc->screen_width : 1920;
    int screen_h = (mc && mc->screen_height > 0) ? mc->screen_height : 1080;

    double gap = 14.0;
    double pad_top = 22.0;
    double pad_bottom = 22.0;
    double label_gap = 0.0;
    double label_h = 0.0;
    double plus_sz = 42.0;
    double plus_gap = 14.0;
    double tray_pad_x = 14.0;
    double tray_pad_top = 14.0;
    double tray_pad_bottom = 14.0;

    double aspect = (double)screen_h / (double)screen_w;
    if (aspect <= 0.1 || aspect > 2.0) aspect = 0.5625;

    double thumb_h = 74.0;
    double thumb_w = round(thumb_h / aspect);

    double max_avail_w = (double)screen_w - 140.0 - plus_sz - plus_gap - tray_pad_x * 2.0;
    if (thumb_w * num_ws + gap * (num_ws - 1) > max_avail_w) {
        thumb_w = (max_avail_w - gap * (num_ws - 1)) / (double)num_ws;
        if (thumb_w < 56.0) thumb_w = 56.0;
        thumb_h = round(thumb_w * aspect);
    }

    double total_thumbs = thumb_w * num_ws + gap * (num_ws - 1);
    double tray_w = total_thumbs + plus_gap + plus_sz + tray_pad_x * 2.0;
    double tray_x = ((double)screen_w - tray_w) / 2.0;

    g->thumb_w = thumb_w;
    g->thumb_h = thumb_h;
    g->gap = gap;
    g->pad_x = tray_x + tray_pad_x;
    g->pad_top = pad_top;
    g->pad_bottom = pad_bottom;
    g->label_gap = label_gap;
    g->label_h = label_h;
    g->tray_x = tray_x;
    g->tray_y = pad_top - tray_pad_top;
    g->tray_w = tray_w;
    g->tray_h = tray_pad_top + thumb_h + label_gap + label_h + tray_pad_bottom;
    g->bar_w = (double)screen_w;
    g->bar_h = pad_top + thumb_h + label_gap + label_h + pad_bottom;
    g->bar_x = 0.0;
    g->bar_y = (p - 1.0) * g->bar_h;

    g->plus_sz = plus_sz;
    g->plus_cx = g->pad_x + total_thumbs + plus_gap + plus_sz * 0.5;
    g->plus_cy = pad_top + thumb_h * 0.5;
    g->plus_r = plus_sz * 0.5;
}

/*
 * Query the authoritative visible window geometry (excluding CSD shadow margins).
 */
static void mc_query_view_geometry(aurade_view_t *view, int *out_w, int *out_h) {
    int vw = view ? view->width : 0;
    int vh = view ? view->height : 0;

    if (view && view->xdg_toplevel && view->xdg_toplevel->base) {
        struct wlr_box geo = view->xdg_toplevel->base->geometry;
        if (geo.width > 0 && geo.height > 0) {
            vw = geo.width;
            vh = geo.height;
        } else if (view->xdg_toplevel->base->surface) {
            int sw = view->xdg_toplevel->base->surface->current.width;
            int sh = view->xdg_toplevel->base->surface->current.height;
            if (vw <= 0 && sw > 0) vw = sw;
            if (vh <= 0 && sh > 0) vh = sh;
        }
    } else if (view && view->xwayland_surface) {
        if (view->xwayland_surface->width > 0 && view->xwayland_surface->height > 0) {
            vw = view->xwayland_surface->width;
            vh = view->xwayland_surface->height;
        }
    }

    if (out_w) *out_w = vw;
    if (out_h) *out_h = vh;
}

#include "../window/workspace.h"

static inline double mc_lerp(double a, double b, double t) {
    return a + (b - a) * t;
}

/*
 * Single source of truth for a slot's current integer rectangle and scale.
 * - out_local_x: X relative to the slot's workspace_trees[s->workspace]
 * - out_screen_x: X on screen (including workspace carousel offset + ws_slide_offset)
 */
static void mc_slot_current_rect(aurade_mission_control_t *mc, int idx, double ep,
                                 int *out_local_x, int *out_screen_x, int *out_y,
                                 int *out_w, int *out_h, double *out_scale) {
    mc_window_slot_t *s = &mc->slots[idx];
    if (s->view) {
        int live_w = 0, live_h = 0;
        mc_query_view_geometry(s->view, &live_w, &live_h);
        if (live_w > 0 && live_h > 0 &&
            (fabs(s->orig_w - live_w) > 0.5 || fabs(s->orig_h - live_h) > 0.5)) {
            s->orig_w = (double)live_w;
            s->orig_h = (double)live_h;
            s->target_w = round(s->orig_w * s->scale);
            s->target_h = round(s->orig_h * s->scale);
        }
    }

    int cur_ws = (mc && mc->server) ? mc->server->current_workspace : 0;
    int screen_w = (mc && mc->screen_width > 0) ? mc->screen_width : 1920;
    double ws_dx = (double)(s->workspace - cur_ws) * (double)screen_w + mc->ws_slide_offset;

    double cur_scale = (1.0 - ep) * 1.0 + ep * s->scale;
    double fx_local = (1.0 - ep) * s->orig_x + ep * s->target_x;
    double fy = (1.0 - ep) * s->orig_y + ep * s->target_y;

    if (s->is_closing) {
        double p = fmin(1.0, fmax(0.0, s->close_progress));
        double ct = p * p; /* ease-in: accelerates smoothly off-screen */
        cur_scale = s->close_start_scale * (1.0 - 0.08 * ct);
        double sw = (double)(mc->screen_width > 0 ? mc->screen_width : 1920);
        double sh = (double)(mc->screen_height > 0 ? mc->screen_height : 1080);
        double start_w = s->orig_w * s->close_start_scale;
        double start_h = s->orig_h * s->close_start_scale;
        double start_cx = s->close_start_x + start_w * 0.5;
        double start_cy = s->close_start_y + start_h * 0.5;

        double d_left = start_cx;
        double d_right = sw - start_cx;
        double d_top = start_cy;
        double d_bottom = sh - start_cy;

        double end_x = s->close_start_x;
        double end_y = s->close_start_y;
        double min_d = d_left;
        int dir = 0; /* 0=left, 1=right, 2=top, 3=bottom */
        if (d_right < min_d)  { min_d = d_right;  dir = 1; }
        if (d_top < min_d)    { min_d = d_top;    dir = 2; }
        if (d_bottom < min_d) { min_d = d_bottom; dir = 3; }

        if (dir == 0)      end_x = -start_w - 60.0;
        else if (dir == 1) end_x = sw + 60.0;
        else if (dir == 2) end_y = -start_h - 60.0;
        else               end_y = sh + 60.0;

        fx_local = mc_lerp(s->close_start_x, end_x, ct);
        fy = mc_lerp(s->close_start_y, end_y, ct);
    } else if (s->is_appearing) {
        double at = mc_ease_out_cubic(fmin(1.0, s->appear_progress));
        double target_sc = cur_scale;
        cur_scale = target_sc * (0.78 + 0.22 * at);
        fx_local = s->target_x + (s->orig_w * (target_sc - cur_scale)) / 2.0;
        fy = s->target_y + (s->orig_h * (target_sc - cur_scale)) / 2.0 + 14.0 * (1.0 - at);
    } else if (s->is_relayout) {
        double rt = mc_ease_out_cubic(fmin(1.0, s->relayout_progress));
        cur_scale = mc_lerp(s->from_scale, s->scale, rt);
        fx_local = mc_lerp(s->from_x, s->target_x, rt);
        fy = mc_lerp(s->from_y, s->target_y, rt);
    }

    int local_rx = (int)round(fx_local);
    int screen_rx = (int)round(fx_local + ws_dx);
    int ry = (int)round(fy);
    int rw = (int)round(s->orig_w * cur_scale);
    int rh = (int)round(s->orig_h * cur_scale);
    if (rw < 1) rw = 1;
    if (rh < 1) rh = 1;

    if (out_local_x) *out_local_x = local_rx;
    if (out_screen_x) *out_screen_x = screen_rx;
    if (out_y) *out_y = ry;
    if (out_w) *out_w = rw;
    if (out_h) *out_h = rh;
    if (out_scale) *out_scale = cur_scale;
}

static const char *mc_view_app_id(const aurade_view_t *v) {
    if (!v) return NULL;
    if (v->xdg_toplevel && v->xdg_toplevel->app_id) {
        return v->xdg_toplevel->app_id;
    }
    if (v->xwayland_surface) {
        return v->xwayland_surface->class ? v->xwayland_surface->class
                                          : v->xwayland_surface->instance;
    }
    return NULL;
}

static const char *mc_view_title(const aurade_view_t *v) {
    if (!v) return "Window";
    if (v->xdg_toplevel && v->xdg_toplevel->title && *v->xdg_toplevel->title) {
        return v->xdg_toplevel->title;
    }
    if (v->xwayland_surface && v->xwayland_surface->title && *v->xwayland_surface->title) {
        return v->xwayland_surface->title;
    }
    const char *app_id = mc_view_app_id(v);
    return (app_id && *app_id) ? app_id : "Window";
}

static void mc_compute_layout(aurade_mission_control_t *mc) {
    if (!mc || mc->slot_count <= 0) return;

    mc_bar_geom_t bar;
    mc_compute_bar_geom(mc, &bar, 1.0);

    double avail_x = mc->screen_width * 0.035;
    double avail_w = mc->screen_width * 0.93;
    double avail_y = bar.bar_h + 14.0;
    double avail_h = mc->screen_height - avail_y - 36.0;
    if (avail_w < 300.0) avail_w = 300.0;
    if (avail_h < 220.0) avail_h = 220.0;

    int num_ws = (mc->server && mc->server->num_workspaces > 0)
                 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;

    double label_reserve = 36.0;

    for (int ws = 0; ws < num_ws; ws++) {
        int ws_indices[MC_MAX_SLOTS];
        int n = 0;
        for (int i = 0; i < mc->slot_count; i++) {
            if (mc->slots[i].workspace == ws && !mc->slots[i].is_closing) {
                ws_indices[n++] = i;
            }
        }
        if (n <= 0) continue;

        int cols = 1;
        if (n == 2) cols = 2;
        else if (n == 3 || n == 4) cols = 2;
        else if (n <= 9) cols = 3;
        else cols = 4;

        int rows = (n + cols - 1) / cols;

        double gap_x = (n <= 2) ? 36.0 : 28.0;
        double gap_y = (rows <= 1) ? 0.0 : 32.0;

        double cell_w = (avail_w - gap_x * (cols - 1)) / (double)cols;
        double cell_h = (avail_h - gap_y * (rows - 1)) / (double)rows;

        double max_scale_cap = (n == 1) ? 0.78 : (n == 2 ? 0.68 : 0.62);
        double fit_ratio_w = (n == 1) ? 0.82 : 0.96;
        double fit_ratio_h = (n == 1) ? 0.88 : (n == 2 ? 0.92 : 0.94);

        double total_grid_h = rows * cell_h + (rows - 1) * gap_y;
        double start_y = avail_y + (avail_h - total_grid_h) / 2.0;

        for (int r = 0; r < rows; r++) {
            int in_row = (r == rows - 1) ? (n - r * cols) : cols;
            double row_w = 0.0;

            for (int c = 0; c < in_row; c++) {
                int idx = ws_indices[r * cols + c];
                mc_window_slot_t *s = &mc->slots[idx];
                double ow = s->orig_w > 0.0 ? s->orig_w : 800.0;
                double oh = s->orig_h > 0.0 ? s->orig_h : 600.0;

                double max_w = (n == 1) ? (avail_w * fit_ratio_w) : (cell_w * fit_ratio_w);
                double max_h = (n == 1) ? ((avail_h - label_reserve) * fit_ratio_h)
                                        : ((cell_h - label_reserve) * fit_ratio_h);

                double sc = fmin(max_w / ow, max_h / oh);
                if (sc > max_scale_cap) sc = max_scale_cap;
                if (sc < 0.12) sc = 0.12;

                double tw = round(ow * sc);
                double th = round(oh * sc);

                s->scale = sc;
                s->target_w = tw;
                s->target_h = th;
                row_w += tw;
            }

            row_w += gap_x * (in_row - 1);
            double cur_x = avail_x + (avail_w - row_w) / 2.0;
            double row_cy = start_y + r * (cell_h + gap_y) + (cell_h - label_reserve) / 2.0;

            for (int c = 0; c < in_row; c++) {
                int idx = ws_indices[r * cols + c];
                mc_window_slot_t *s = &mc->slots[idx];
                s->target_x = round(cur_x);
                s->target_y = round(row_cy - s->target_h / 2.0);
                cur_x += s->target_w + gap_x;
            }
        }
    }
}

static void mc_init_slot_metadata(aurade_mission_control_t *mc) {
    if (!mc) return;

    for (int i = 0; i < mc->slot_count; i++) {
        mc_window_slot_t *s = &mc->slots[i];
        aurade_view_t *v = s->view;
        if (!v) continue;

        const char *app_id = mc_view_app_id(v);
        desktop_app_t *app = (mc->server && mc->server->apps) ? apps_find(mc->server->apps, app_id) : NULL;
        s->app = NULL; // Always resolved live on render so apps_reload cannot dangle it

        const char *title = (app && *app->name) ? app->name : mc_view_title(v);
        snprintf(s->display_title, sizeof(s->display_title), "%s", title ? title : "Window");
        s->title_width = (double)(strlen(s->display_title) * 8.0);
        s->badge_w = s->title_width + 24.0;
    }
}

static void mc_collect_workspace_slots(aurade_mission_control_t *mc) {
    if (!mc || !mc->server) return;
    mc->slot_count = 0;

    aurade_view_t *view;
    wl_list_for_each(view, &mc->server->views, link) {
        if (view->minimized) continue;
        if (mc->slot_count >= MC_MAX_SLOTS) break;

        int vw = 0, vh = 0;
        mc_query_view_geometry(view, &vw, &vh);
        if (vw < 60 || vh <= 0) continue;

        view->width = vw;
        view->height = vh;

        mc_window_slot_t *s = &mc->slots[mc->slot_count++];
        memset(s, 0, sizeof(*s));
        s->view = view;
        s->workspace = view->workspace;
        s->orig_x = (double)view->x;
        s->orig_y = (double)view->y;
        s->orig_w = (double)vw;
        s->orig_h = (double)vh;
        s->scale = 1.0;
    }

    if (mc->slot_count > 0) {
        mc_compute_layout(mc);
        mc_init_slot_metadata(mc);
    }
}

static void mc_start_relayout_animation(aurade_mission_control_t *mc, int workspace) {
    if (!mc) return;
    double ep = mc_ease_out_cubic(mc->progress);
    for (int i = 0; i < mc->slot_count; i++) {
        mc_window_slot_t *s = &mc->slots[i];
        if (s->workspace != workspace || s->is_closing) continue;
        int local_rx = 0, ry = 0;
        double cur_scale = 1.0;
        mc_slot_current_rect(mc, i, ep, &local_rx, NULL, &ry, NULL, NULL, &cur_scale);
        s->from_x = (double)local_rx;
        s->from_y = (double)ry;
        s->from_scale = cur_scale;
        s->is_relayout = true;
        s->relayout_progress = 0.0;
    }
    mc_compute_layout(mc);
    mc_init_slot_metadata(mc);
    mc->spaces_bar_dirty = true;
    schedule_all_outputs(mc->server);
}

static void mc_restore_slots_to_desktop(aurade_mission_control_t *mc) {
    if (!mc) return;
    for (int i = 0; i < mc->slot_count; i++) {
        aurade_view_t *view = mc->slots[i].view;
        if (!view || !view->scene_tree) continue;
        view->x = (int)round(mc->slots[i].orig_x);
        view->y = (int)round(mc->slots[i].orig_y);
        view->width = (int)round(mc->slots[i].orig_w);
        view->height = (int)round(mc->slots[i].orig_h);
        wlr_scene_node_set_position(&view->scene_tree->node, view->x, view->y);
        view_set_scale(view, 1.0, 1.0);
        view_set_opacity(view, 1.0f);
    }
    if (mc->server) {
        mc->server->workspace_offset = 0.0;
        server_update_workspace_positions(mc->server);
    }
}

static void mc_apply_slots_scene_state(aurade_mission_control_t *mc, double ep) {
    if (!mc) return;
    if (mc->server) {
        mc->server->workspace_offset = (ep > 0.05) ? mc->ws_slide_offset : 0.0;
        server_update_workspace_positions(mc->server);
    }
    for (int i = 0; i < mc->slot_count; i++) {
        aurade_view_t *view = mc->slots[i].view;
        if (!view || !view->scene_tree) continue;
        if (mc->is_dragging && mc->dragged_view == view) continue;
        if (mc->drop_anim.active && mc->drop_anim.view == view) continue;

        int local_rx = 0, ry = 0, rw = 0, rh = 0;
        double cur_scale = 1.0;
        mc_slot_current_rect(mc, i, ep, &local_rx, NULL, &ry, &rw, &rh, &cur_scale);

        if (view->scene_tree->node.x != local_rx || view->scene_tree->node.y != ry) {
            wlr_scene_node_set_position(&view->scene_tree->node, local_rx, ry);
        }
        if (fabs(view->current_scale - cur_scale) > 0.0005) {
            view_set_scale(view, cur_scale, cur_scale);
        }

        float want_alpha = 1.0f;
        if (mc->slots[i].is_closing) {
            double ct = mc_ease_out_cubic(fmin(1.0, mc->slots[i].close_progress));
            want_alpha = (float)fmax(0.0, 1.0 - ct);
        } else if (mc->slots[i].is_appearing) {
            double at = mc_ease_out_cubic(fmin(1.0, mc->slots[i].appear_progress));
            want_alpha = (float)at;
        }
        if (fabs(view->anim_alpha - want_alpha) > 0.002) {
            view_set_opacity(view, want_alpha);
        }
    }
}

void mission_control_forget_view(aurade_mission_control_t *mc, aurade_view_t *view) {
    if (!mc || !view) return;
    if (mc->drop_anim.active && mc->drop_anim.view == view) {
        mc->drop_anim.active = false;
        mc->drop_anim.view = NULL;
    }
    int removed_ws = -1;
    for (int i = 0; i < mc->slot_count; i++) {
        if (mc->slots[i].view != view) continue;
        removed_ws = mc->slots[i].workspace;
        for (int j = i; j < mc->slot_count - 1; j++) {
            mc->slots[j] = mc->slots[j + 1];
        }
        mc->slot_count--;
        if (mc->hovered_view == view) mc->hovered_view = NULL;
        if (mc->hovered_close_view == view) mc->hovered_close_view = NULL;
        if (mc->dragged_view == view) {
            mc->dragged_view = NULL;
            mc->is_dragging = false;
        }
        i--;
    }
    if (removed_ws >= 0 && removed_ws < MAX_WORKSPACES) {
        bool any_left = false;
        for (int i = 0; i < mc->slot_count; i++) {
            if (mc->slots[i].workspace == removed_ws) {
                any_left = true;
                break;
            }
        }
        if (!any_left) {
            mc->empty_delay[removed_ws] = 1.0;
            mc->empty_alpha[removed_ws] = 0.0;
        }
    }
    mc->spaces_bar_dirty = true;
    if (mc->active || mc->progress > 0.001) {
        mission_control_render(mc);
        if (mc->server) schedule_all_outputs(mc->server);
    }
}

void mission_control_notify_view_mapped(aurade_mission_control_t *mc, aurade_view_t *view) {
    if (!mc || !view || (!mc->active && mc->progress <= 0.001)) return;

    // Cancel normal map pop animation so it doesn't overwrite Mission Control scaling/position
    view->anim_type = VIEW_ANIM_NONE;

    double p = mc->progress > 1.0 ? 1.0 : mc->progress;
    double ep = mc_ease_out_cubic(p);

    // Snapshot current positions/scales of existing slots so they reflow smoothly
    typedef struct {
        aurade_view_t *v;
        double x, y, sc;
    } prev_slot_t;
    prev_slot_t prev[MC_MAX_SLOTS];
    int prev_count = 0;
    for (int i = 0; i < mc->slot_count && prev_count < MC_MAX_SLOTS; i++) {
        if (!mc->slots[i].view || mc->slots[i].is_closing) continue;
        int local_rx = 0, ry = 0;
        double cur_scale = 1.0;
        mc_slot_current_rect(mc, i, ep, &local_rx, NULL, &ry, NULL, NULL, &cur_scale);
        prev[prev_count++] = (prev_slot_t){
            .v = mc->slots[i].view,
            .x = (double)local_rx,
            .y = (double)ry,
            .sc = cur_scale,
        };
    }

    mc_collect_workspace_slots(mc);

    for (int i = 0; i < mc->slot_count; i++) {
        mc_window_slot_t *s = &mc->slots[i];
        if (s->view == view) {
            s->is_appearing = true;
            s->appear_progress = 0.0;
            continue;
        }
        for (int k = 0; k < prev_count; k++) {
            if (prev[k].v == s->view) {
                if (fabs(prev[k].x - s->target_x) > 0.5 ||
                    fabs(prev[k].y - s->target_y) > 0.5 ||
                    fabs(prev[k].sc - s->scale) > 0.002) {
                    s->from_x = prev[k].x;
                    s->from_y = prev[k].y;
                    s->from_scale = prev[k].sc;
                    s->is_relayout = true;
                    s->relayout_progress = 0.0;
                }
                break;
            }
        }
    }

    mc_apply_slots_scene_state(mc, ep);
    mc->spaces_bar_dirty = true;
    mc->needs_render = true;
    mission_control_render(mc);
    if (mc->server) schedule_all_outputs(mc->server);
}

aurade_mission_control_t *mission_control_create(aurade_server_t *server) {
    aurade_mission_control_t *mc = calloc(1, sizeof(*mc));
    if (!mc) return NULL;
    mc->server = server;
    mc->screen_width = 1920;
    mc->screen_height = 1080;
    mc->progress = 0.0;
    mc->active = false;
    mc->drag_target_workspace = -1;
    mc->hovered_workspace = -1;

    mc->scene_buffer = wlr_scene_buffer_create(server->overlay_tree, NULL);
    wlr_scene_node_set_enabled(&mc->scene_buffer->node, false);

    mc->spaces_blur = wlr_scene_blur_create(server->overlay_tree, 64, 64);
    if (mc->spaces_blur) {
        wlr_scene_node_place_below(&mc->spaces_blur->node, &mc->scene_buffer->node);
        wlr_scene_node_set_enabled(&mc->spaces_blur->node, false);
        wlr_scene_blur_set_corner_radius(mc->spaces_blur, 22);
    }
    mc->empty_blur = wlr_scene_blur_create(server->overlay_tree, 284, 94);
    if (mc->empty_blur) {
        wlr_scene_node_place_below(&mc->empty_blur->node, &mc->scene_buffer->node);
        wlr_scene_node_set_enabled(&mc->empty_blur->node, false);
        wlr_scene_blur_set_corner_radius(mc->empty_blur, 22);
    }
    mc->hovered_ws_close = -1;
    mc->hovered_plus = false;
    mc->is_dragging_ws = false;
    mc->ws_drag_candidate = -1;
    mc->ws_close_candidate = -1;
    mc->plus_candidate = false;
    mc->drag_ws = -1;
    mc->ws_drag_target = -1;

    return mc;
}

void mission_control_resize(aurade_mission_control_t *mc, int width, int height) {
    if (!mc) return;
    mc->screen_width = width;
    mc->screen_height = height;
    if (mc->active || mc->progress > 0.001) {
        if (mc->nvg_buf) nvg_buffer_resize(mc->nvg_buf, width, height);
    }
    mc->spaces_bar_dirty = true;
    if (mc->active || mc->progress > 0.001) {
        mission_control_render(mc);
        if (mc->server) schedule_all_outputs(mc->server);
    }
}

bool mission_control_is_animating(const aurade_mission_control_t *mc) {
    if (!mc || !mc->active) return false;
    if (mc->ws_animating) return true;
    if (mc->drop_anim.active) return true;
    if (mc->ws_bar_anim.active) return true;
    for (int i = 0; i < mc->slot_count; i++) {
        if (mc->slots[i].is_closing || mc->slots[i].is_relayout || mc->slots[i].is_appearing) return true;
    }
    for (int w = 0; w < MAX_WORKSPACES; w++) {
        if (mc->empty_delay[w] > 0.0 || mc->empty_alpha[w] < 0.999) return true;
    }
    return false;
}

void mission_control_begin(aurade_mission_control_t *mc) {
    if (!mc || !mc->server) return;
    for (int w = 0; w < MAX_WORKSPACES; w++) {
        mc->empty_delay[w] = 0.0;
        mc->empty_alpha[w] = 1.0;
    }
    if (mc->server->notifications && notifications_nc_is_open(mc->server->notifications)) {
        notifications_nc_close(mc->server->notifications);
    }
    if (mc->server->music_pill && music_pill_is_expanded(mc->server->music_pill)) {
        music_pill_collapse(mc->server->music_pill);
    }

    // Settle any in-progress workspace transition
    if (mc->server->workspace_animating || mc->server->workspace_offset != 0.0) {
        int screen_w = mc->server->screen_width > 0 ? mc->server->screen_width : 1920;
        double p = mc->server->current_workspace - mc->server->workspace_offset / (double)screen_w;
        int target = (int)round(p);
        int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
        if (target < 0) target = 0;
        if (target >= num_ws) target = num_ws - 1;

        mc->server->current_workspace = target;
        mc->server->workspace_animating = false;
        mc->server->workspace_offset = 0.0;
        server_update_workspace_positions(mc->server);
    }

    // Settle any active window open/minimize/geometry animations across all workspaces
    aurade_view_t *v;
    wl_list_for_each(v, &mc->server->views, link) {
        if (!v->minimized && v->anim_type != VIEW_ANIM_NONE) {
            v->anim_type = VIEW_ANIM_NONE;
            wlr_scene_node_set_position(&v->scene_tree->node, v->x, v->y);
            view_set_scale(v, 1.0, 1.0);
            view_set_opacity(v, 1.0f);
        }
    }

    mc->active = true;
    mc->progress = 0.0;
    mc->slot_count = 0;
    mc->hovered_view = NULL;
    mc->hovered_close_view = NULL;
    mc->hovered_workspace = -1;
    mc->hovered_ws_close = -1;
    mc->hovered_plus = false;
    mc->mouse_pressed = false;
    mc->is_dragging = false;
    mc->dragged_view = NULL;
    mc->drag_target_workspace = -1;
    mc->is_dragging_ws = false;
    mc->ws_drag_candidate = -1;
    mc->ws_close_candidate = -1;
    mc->plus_candidate = false;
    mc->drag_ws = -1;
    mc->ws_drag_target = -1;
    mc->ws_drag_start_x = mc->ws_drag_start_y = 0.0;
    mc->ws_drag_current_x = mc->ws_drag_current_y = 0.0;
    mc->drop_anim.active = false;
    mc->drop_anim.view = NULL;
    mc->ws_bar_anim.active = false;
    mc->ws_bar_anim.type = WS_BAR_ANIM_NONE;
    mc->spaces_bar_dirty = true;
    mc->ws_animating = false;
    mc->ws_gesture_active = false;
    mc->ws_gesture_base_offset = 0.0;
    mc->ws_slide_offset = 0.0;
    mc->scroll_accum_x = 0.0;
    mc->last_scroll_time_ms = 0;

    server_dismiss_popups(mc->server);
    if (mc->server->dock && dock_context_menu_is_open(mc->server->dock)) {
        dock_close_context_menu(mc->server->dock);
    }
    if (mc->server->popup_tree) {
        wlr_scene_node_set_enabled(&mc->server->popup_tree->node, false);
    }
    if (mc->server->topbar) {
        topbar_close_power_menu(mc->server->topbar);
        if (mc->server->topbar->scene_buffer) {
            wlr_scene_node_set_enabled(&mc->server->topbar->scene_buffer->node, false);
        }
        if (mc->server->topbar->blur_node) {
            wlr_scene_node_set_enabled(&mc->server->topbar->blur_node->node, false);
        }
    }
    if (mc->server->dock) {
        if (dock_context_menu_is_open(mc->server->dock)) {
            dock_close_context_menu(mc->server->dock);
        }
        dock_set_mc_progress(mc->server->dock, 0.0);
    }

    if (mc->server && mc->server->widgets) {
        widgets_unfocus(mc->server->widgets);
    }
    if (mc->server && mc->server->desktop_icons) {
        desktop_icons_close_context_menu(mc->server->desktop_icons);
    }

    wlr_scene_node_set_enabled(&mc->scene_buffer->node, true);

    // Pre-cache downscaled wallpaper thumbnail for Spaces bar

    mc_collect_workspace_slots(mc);
    mc_apply_slots_scene_state(mc, 0.0);
    mission_control_render(mc);
}

void mission_control_update_progress(aurade_mission_control_t *mc, double progress) {
    if (!mc || !mc->active) return;
    mc->progress = progress;

    if (progress <= 0.001) {
        if (mc->server && mc->server->wallpaper) {
            wallpaper_set_overview_blur(mc->server->wallpaper, 0.0);
        }
        if (mc->server && mc->server->widgets) {
            widgets_set_opacity(mc->server->widgets, 1.0f);
        }
        if (mc->server && mc->server->desktop_icons) {
            desktop_icons_set_opacity(mc->server->desktop_icons, 1.0f);
        }
        if (mc->server && mc->server->popup_tree) {
            wlr_scene_node_set_enabled(&mc->server->popup_tree->node, true);
        }
        mc_restore_slots_to_desktop(mc);
        wlr_scene_node_set_enabled(&mc->scene_buffer->node, false);
        if (mc->spaces_blur) wlr_scene_node_set_enabled(&mc->spaces_blur->node, false);
        if (mc->empty_blur) wlr_scene_node_set_enabled(&mc->empty_blur->node, false);
        mc->needs_render = false;
        server_update_workspace_positions(mc->server);
        if (mc->server && !mc->server->gesture_in_progress && !mc->server->gesture_animating) {
            mc->active = false;
            mc->server->gesture_mode = GESTURE_MODE_IDLE;
        }
        if (mc->server && mc->server->topbar) {
            topbar_set_mc_progress(mc->server->topbar, 0.0);
            topbar_update_visibility(mc->server->topbar);
        }
        if (mc->server && mc->server->dock) {
            dock_set_mc_progress(mc->server->dock, 0.0);
            dock_update_visibility(mc->server->dock);
        }
        return;
    }

    wlr_scene_node_set_enabled(&mc->scene_buffer->node, true);
    if (mc->server && mc->server->wallpaper && (mc->server->config.glass_workspace_overview.blur > 0.01)) {
        wallpaper_set_overview_blur(mc->server->wallpaper, progress);
    }

    double ep = mc_ease_out_cubic(progress);
    float desktop_alpha = (float)(1.0 - ep);
    if (mc->server && mc->server->topbar) {
        topbar_set_mc_progress(mc->server->topbar, ep);
    }
    if (mc->server && mc->server->dock) {
        dock_set_mc_progress(mc->server->dock, ep);
    }
    if (mc->server && mc->server->widgets) {
        widgets_set_opacity(mc->server->widgets, desktop_alpha);
    }
    if (mc->server && mc->server->desktop_icons) {
        desktop_icons_set_opacity(mc->server->desktop_icons, desktop_alpha);
    }
    mc_apply_slots_scene_state(mc, ep);
    mc->needs_render = true;
}

void mission_control_end(aurade_mission_control_t *mc, bool opened) {
    if (!mc) return;
    mc->active = opened;
    if (!opened) {
        mc->ws_animating = false;
        mc->ws_gesture_active = false;
        mc->ws_gesture_base_offset = 0.0;
        mc->ws_slide_offset = 0.0;
        mc->scroll_accum_x = 0.0;
        if (mc->is_dragging && mc->dragged_view) {
            wlr_scene_node_reparent(&mc->dragged_view->scene_tree->node,
                                     mc->server->workspace_trees[mc->dragged_view->workspace]);
            mc->is_dragging = false;
            mc->dragged_view = NULL;
        }
        if (mc->drop_anim.active) {
            aurade_view_t *dv = mc->drop_anim.view;
            if (dv && dv->scene_tree) {
                dv->workspace = mc->drop_anim.to_workspace;
                wlr_scene_node_reparent(&dv->scene_tree->node,
                                        mc->server->workspace_trees[dv->workspace]);
                view_set_scale(dv, 1.0, 1.0);
                view_set_opacity(dv, 1.0f);
            }
            mc->drop_anim.active = false;
            mc->drop_anim.view = NULL;
        }
        if (mc->ws_bar_anim.active) {
            if (mc->ws_bar_anim.type == WS_BAR_ANIM_DELETE) {
                server_delete_workspace(mc->server, mc->ws_bar_anim.index);
            }
            mc->ws_bar_anim.active = false;
            mc->ws_bar_anim.type = WS_BAR_ANIM_NONE;
        }
        for (int i = 0; i < mc->slot_count; i++) {
            if (mc->slots[i].is_closing && mc->slots[i].view) {
                view_set_opacity(mc->slots[i].view, 1.0f);
                view_close(mc->slots[i].view);
                mc->slots[i].is_closing = false;
            }
            mc->slots[i].is_relayout = false;
        }
        mc->is_dragging_ws = false;
        mc->drag_ws = -1;
        mc->ws_drag_candidate = -1;
        mc->ws_drag_target = -1;
        mc->ws_close_candidate = -1;
        mc->plus_candidate = false;
        if (mc->server && mc->server->widgets) {
            widgets_set_opacity(mc->server->widgets, 1.0f);
        }
        if (mc->server && mc->server->desktop_icons) {
            desktop_icons_set_opacity(mc->server->desktop_icons, 1.0f);
        }
        if (mc->server && mc->server->dock) {
            dock_set_mc_progress(mc->server->dock, 0.0);
            dock_update_visibility(mc->server->dock);
        }
        if (mc->server && mc->server->popup_tree) {
            wlr_scene_node_set_enabled(&mc->server->popup_tree->node, true);
        }
        mc->progress = 0.0;
        if (mc->server && mc->server->wallpaper) {
            wallpaper_set_overview_blur(mc->server->wallpaper, 0.0);
        }
        mc_restore_slots_to_desktop(mc);
        wlr_scene_node_set_enabled(&mc->scene_buffer->node, false);
        if (mc->spaces_blur) wlr_scene_node_set_enabled(&mc->spaces_blur->node, false);
        if (mc->empty_blur) wlr_scene_node_set_enabled(&mc->empty_blur->node, false);
        mc->needs_render = false;
        server_update_workspace_positions(mc->server);
        if (mc->server && mc->server->topbar) {
            topbar_set_mc_progress(mc->server->topbar, 0.0);
            topbar_update_visibility(mc->server->topbar);
        }
    } else {
        if (mc->server && mc->server->topbar) {
            topbar_set_mc_progress(mc->server->topbar, 1.0);
        }
        if (mc->server && mc->server->dock) {
            dock_set_mc_progress(mc->server->dock, 1.0);
        }
        if (mc->server && mc->server->widgets) {
            widgets_set_opacity(mc->server->widgets, 0.0f);
        }
        if (mc->server && mc->server->desktop_icons) {
            desktop_icons_set_opacity(mc->server->desktop_icons, 0.0f);
        }
    }
}

bool mission_control_handle_press(aurade_mission_control_t *mc, double x, double y) {
    if (!mc || !mc->active || mc->progress < 0.4) return false;
    mc->mouse_pressed = true;
    mc->is_dragging = false;
    mc->dragged_view = NULL;
    mc->drag_target_workspace = -1;
    mc->is_dragging_ws = false;
    mc->ws_drag_candidate = -1;
    mc->ws_close_candidate = -1;
    mc->plus_candidate = false;
    mc->drag_start_x = x;
    mc->drag_start_y = y;

    double ep = mc_ease_out_cubic(mc->progress);

    // 1. Check close button on any visible slot (only when window is hovered)
    for (int i = 0; i < mc->slot_count; i++) {
        if (mc->slots[i].is_closing) continue;
        if (mc->drop_anim.active && mc->drop_anim.view == mc->slots[i].view) continue;
        if (mc->slots[i].view != mc->hovered_view) continue;
        int rx = 0, ry = 0, rw = 0, rh = 0;
        mc_slot_current_rect(mc, i, ep, NULL, &rx, &ry, &rw, &rh, NULL);
        if (rx + rw < 0 || rx > mc->screen_width) continue;
        double btn_x = rx + 16.0;
        double btn_y = ry + 16.0;
        if (hypot(x - btn_x, y - btn_y) <= 16.0) {
            return true;
        }
    }

    // 2. Check window slot body for drag or click (including app icon & title below)
    for (int i = 0; i < mc->slot_count; i++) {
        if (mc->slots[i].is_closing) continue;
        if (mc->drop_anim.active && mc->drop_anim.view == mc->slots[i].view) continue;
        int rx = 0, ry = 0, rw = 0, rh = 0;
        mc_slot_current_rect(mc, i, ep, NULL, &rx, &ry, &rw, &rh, NULL);
        if (rx + rw < 0 || rx > mc->screen_width) continue;
        if (x >= rx && x <= rx + rw && y >= ry && y <= ry + rh + 42.0) {
            mc->drag_slot = i;
            mc->dragged_view = mc->slots[i].view;
            mc->drag_offset_x = x - rx;
            mc->drag_offset_y = y - ry;
            return true;
        }
    }

    // 3. Spaces bar check
    mc_bar_geom_t bar;
    mc_compute_bar_geom(mc, &bar, 1.0);
    if (y >= bar.bar_y && y <= bar.bar_y + bar.bar_h) {
        if (mc->ws_bar_anim.active) return true;
        int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;

        // Plus button: add desktop
        if (hypot(x - bar.plus_cx, y - (bar.bar_y + bar.plus_cy)) <= bar.plus_r + 6.0) {
            mc->plus_candidate = true;
            return true;
        }

        // Workspace close button '✕' candidate
        if (num_ws > 1) {
            for (int i = 0; i < num_ws; i++) {
                double sx = bar.pad_x + i * (bar.thumb_w + bar.gap);
                double sy = bar.bar_y + bar.pad_top;
                if (hypot(x - (sx + 12.0), y - (sy + 12.0)) <= 14.0) {
                    mc->ws_close_candidate = i;
                    return true;
                }
            }
        }

        // Workspace thumbnail (drag candidate or click candidate)
        for (int i = 0; i < num_ws; i++) {
            double sx = bar.pad_x + i * (bar.thumb_w + bar.gap);
            double sy = bar.bar_y + bar.pad_top;
            if (x >= sx - 4.0 && x <= sx + bar.thumb_w + 4.0 &&
                y >= sy - 4.0 && y <= sy + bar.thumb_h + bar.label_gap + bar.label_h + 6.0) {
                mc->ws_drag_candidate = i;
                mc->ws_drag_start_x = x;
                mc->ws_drag_start_y = y;
                mc->ws_drag_current_x = x;
                mc->ws_drag_current_y = y;
                mc->is_dragging_ws = false;
                mc->drag_ws = i;
                mc->ws_drag_target = i;
                return true;
            }
        }
        return true;
    }

    return true;
}

void mission_control_handle_motion(aurade_mission_control_t *mc, double x, double y) {
    if (!mc || !mc->active || mc->progress < 0.4) return;

    double ep = mc_ease_out_cubic(mc->progress);

    // Dragging a window slot
    if (mc->mouse_pressed && mc->dragged_view) {
        if (!mc->is_dragging && hypot(x - mc->drag_start_x, y - mc->drag_start_y) > 6.0) {
            mc->is_dragging = true;
            wlr_scene_node_reparent(&mc->dragged_view->scene_tree->node, mc->server->dock_tree);
            wlr_scene_node_raise_to_top(&mc->dragged_view->scene_tree->node);
            view_set_opacity(mc->dragged_view, 0.92f);
            mc->needs_render = true;
        }

        if (mc->is_dragging) {
            int win_x = (int)round(x - mc->drag_offset_x);
            int win_y = (int)round(y - mc->drag_offset_y);
            wlr_scene_node_set_position(&mc->dragged_view->scene_tree->node, win_x, win_y);

            mc_bar_geom_t bar;
            mc_compute_bar_geom(mc, &bar, 1.0);
            int prev_target = mc->drag_target_workspace;
            mc->drag_target_workspace = -1;

            if (y >= bar.bar_y && y <= bar.bar_y + bar.bar_h + 12.0) {
                int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
                for (int i = 0; i < num_ws; i++) {
                    double sx = bar.bar_x + bar.pad_x + i * (bar.thumb_w + bar.gap);
                    if (x >= sx - 4.0 && x <= sx + bar.thumb_w + 4.0) {
                        mc->drag_target_workspace = i;
                        break;
                    }
                }
            }

            if (mc->drag_target_workspace != prev_target) {
                mc->spaces_bar_dirty = true;
                mc->needs_render = true;
            }
            schedule_all_outputs(mc->server);
            return;
        }
    }

    // Dragging a desktop thumbnail in Spaces bar
    if (mc->mouse_pressed && mc->ws_drag_candidate >= 0) {
        if (!mc->is_dragging_ws && hypot(x - mc->ws_drag_start_x, y - mc->ws_drag_start_y) > 6.0) {
            mc->is_dragging_ws = true;
            mc->drag_ws = mc->ws_drag_candidate;
        }

        if (mc->is_dragging_ws) {
            mc->ws_drag_current_x = x;
            mc->ws_drag_current_y = y;
            mc_bar_geom_t bar;
            mc_compute_bar_geom(mc, &bar, 1.0);
            int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;

            double step = bar.thumb_w + bar.gap;
            int target = (int)round((x - bar.pad_x - bar.thumb_w / 2.0) / step);
            if (target < 0) target = 0;
            if (target >= num_ws) target = num_ws - 1;

            if (target != mc->ws_drag_target) {
                mc->ws_drag_target = target;
            }
            mc->spaces_bar_dirty = true;
            mission_control_render(mc);
            schedule_all_outputs(mc->server);
            return;
        }
    }

    int prev_ws_hover = mc->hovered_workspace;
    int prev_ws_close = mc->hovered_ws_close;
    bool prev_hover_plus = mc->hovered_plus;

    mc->hovered_workspace = -1;
    mc->hovered_ws_close = -1;
    mc->hovered_plus = false;

    mc_bar_geom_t bar;
    mc_compute_bar_geom(mc, &bar, 1.0);
    int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;

    if (y >= bar.bar_y && y <= bar.bar_y + bar.bar_h) {
        if (hypot(x - bar.plus_cx, y - (bar.bar_y + bar.plus_cy)) <= bar.plus_r + 6.0) {
            mc->hovered_plus = true;
        } else {
            for (int i = 0; i < num_ws; i++) {
                double sx = bar.pad_x + i * (bar.thumb_w + bar.gap);
                double sy = bar.bar_y + bar.pad_top;
                if (num_ws > 1 && hypot(x - (sx + 12.0), y - (sy + 12.0)) <= 14.0) {
                    mc->hovered_ws_close = i;
                    mc->hovered_workspace = i;
                    break;
                }
                if (x >= sx - 4.0 && x <= sx + bar.thumb_w + 4.0 &&
                    y >= sy - 4.0 && y <= sy + bar.thumb_h + bar.label_gap + bar.label_h + 6.0) {
                    mc->hovered_workspace = i;
                    break;
                }
            }
        }
    }

    aurade_view_t *prev_close = mc->hovered_close_view;
    aurade_view_t *prev_hover = mc->hovered_view;
    mc->hovered_close_view = NULL;
    mc->hovered_view = NULL;

    for (int i = 0; i < mc->slot_count; i++) {
        if (mc->slots[i].is_closing) continue;
        if (mc->drop_anim.active && mc->drop_anim.view == mc->slots[i].view) continue;
        int rx = 0, ry = 0, rw = 0, rh = 0;
        mc_slot_current_rect(mc, i, ep, NULL, &rx, &ry, &rw, &rh, NULL);
        if (rx + rw < 0 || rx > mc->screen_width) continue;
        double btn_x = rx + 16.0;
        double btn_y = ry + 16.0;
        if (mc->slots[i].view == prev_hover && hypot(x - btn_x, y - btn_y) <= 16.0) {
            mc->hovered_close_view = mc->slots[i].view;
            mc->hovered_view = mc->slots[i].view;
            break;
        }
        if (x >= rx && x <= rx + rw && y >= ry && y <= ry + rh + 42.0) {
            mc->hovered_view = mc->slots[i].view;
            break;
        }
    }

    if (mc->hovered_workspace != prev_ws_hover ||
        mc->hovered_ws_close != prev_ws_close ||
        mc->hovered_plus != prev_hover_plus) {
        mc->spaces_bar_dirty = true;
    }
    if (mc->hovered_view != prev_hover ||
        mc->hovered_close_view != prev_close ||
        mc->hovered_workspace != prev_ws_hover ||
        mc->hovered_ws_close != prev_ws_close ||
        mc->hovered_plus != prev_hover_plus) {
        mission_control_render(mc);
        schedule_all_outputs(mc->server);
    }
}

bool mission_control_handle_release(aurade_mission_control_t *mc, double x, double y) {
    if (!mc || !mc->active || mc->progress < 0.4) return false;
    if (!mc->mouse_pressed) return false;

    bool was_dragging = mc->is_dragging;
    aurade_view_t *dragged = mc->dragged_view;
    int target_ws = mc->drag_target_workspace;
    int drag_slot = mc->drag_slot;

    mc->mouse_pressed = false;
    mc->is_dragging = false;
    mc->dragged_view = NULL;
    mc->drag_target_workspace = -1;

    double ep = mc_ease_out_cubic(mc->progress);

    // A. Dragging window slot release
    if (was_dragging && dragged) {
        if (target_ws >= 0 && target_ws != dragged->workspace) {
            int old_ws = dragged->workspace;
            mc_bar_geom_t bar;
            mc_compute_bar_geom(mc, &bar, 1.0);
            double sx = bar.bar_x + bar.pad_x + target_ws * (bar.thumb_w + bar.gap);
            double sy = bar.bar_y + bar.pad_top;

            double scr_w = (double)(mc->screen_width > 0 ? mc->screen_width : 1920);
            double thumb_scale = bar.thumb_w / scr_w;
            double win_thumb_w = (double)dragged->width * thumb_scale;
            double win_thumb_h = (double)dragged->height * thumb_scale;

            double s_scale = (dragged->current_scale > 0.01) ? dragged->current_scale : 0.35;
            if (drag_slot >= 0 && drag_slot < mc->slot_count && mc->slots[drag_slot].view == dragged) {
                if (mc->slots[drag_slot].scale > 0.01) s_scale = mc->slots[drag_slot].scale;
            }

            mc->drop_anim.active = true;
            mc->drop_anim.is_return = false;
            mc->drop_anim.view = dragged;
            mc->drop_anim.from_workspace = old_ws;
            mc->drop_anim.to_workspace = target_ws;
            mc->drop_anim.progress = 0.0;
            mc->drop_anim.start_x = (double)round(x - mc->drag_offset_x);
            mc->drop_anim.start_y = (double)round(y - mc->drag_offset_y);
            mc->drop_anim.target_x = sx + (bar.thumb_w - win_thumb_w) / 2.0;
            mc->drop_anim.target_y = sy + (bar.thumb_h - win_thumb_h) / 2.0;
            mc->drop_anim.start_scale = s_scale;
            mc->drop_anim.target_scale = thumb_scale;

            wlr_scene_node_reparent(&dragged->scene_tree->node, mc->server->dock_tree);
            wlr_scene_node_raise_to_top(&dragged->scene_tree->node);

            dragged->workspace = target_ws;
            dragged->tile_order = ++mc->server->next_view_id;
            if (drag_slot >= 0 && drag_slot < mc->slot_count && mc->slots[drag_slot].view == dragged) {
                mc->slots[drag_slot].workspace = target_ws;
            }

            if (mc->server->config.tiling_enabled) {
                workspace_relayout_tiling(mc->server, old_ws);
                for (int i = 0; i < mc->slot_count; i++) {
                    aurade_view_t *sv = mc->slots[i].view;
                    if (!sv || sv->workspace != old_ws) continue;
                    if (sv->anim_type == VIEW_ANIM_GEOMETRY) {
                        view_anim_settle(sv);
                    }
                    mc->slots[i].orig_x = (double)sv->x;
                    mc->slots[i].orig_y = (double)sv->y;
                    mc->slots[i].orig_w = (double)sv->width;
                    mc->slots[i].orig_h = (double)sv->height;
                }
            }
            mc_start_relayout_animation(mc, old_ws);
            mc->needs_render = true;
            schedule_all_outputs(mc->server);
            return true;
        } else {
            // Smooth return flight back to slot!
            int target_rx = 0, target_ry = 0;
            double target_scale = 1.0;
            if (drag_slot >= 0 && drag_slot < mc->slot_count && mc->slots[drag_slot].view == dragged) {
                mc_slot_current_rect(mc, drag_slot, ep, NULL, &target_rx, &target_ry, NULL, NULL, &target_scale);
            } else {
                target_rx = (int)round(dragged->x);
                target_ry = (int)round(dragged->y);
            }

            double s_scale = (dragged->current_scale > 0.01) ? dragged->current_scale : target_scale;

            mc->drop_anim.active = true;
            mc->drop_anim.is_return = true;
            mc->drop_anim.view = dragged;
            mc->drop_anim.from_workspace = dragged->workspace;
            mc->drop_anim.to_workspace = dragged->workspace;
            mc->drop_anim.progress = 0.0;
            mc->drop_anim.start_x = (double)round(x - mc->drag_offset_x);
            mc->drop_anim.start_y = (double)round(y - mc->drag_offset_y);
            mc->drop_anim.target_x = (double)target_rx;
            mc->drop_anim.target_y = (double)target_ry;
            mc->drop_anim.start_scale = s_scale;
            mc->drop_anim.target_scale = target_scale;

            wlr_scene_node_reparent(&dragged->scene_tree->node, mc->server->dock_tree);
            wlr_scene_node_raise_to_top(&dragged->scene_tree->node);

            mc->needs_render = true;
            schedule_all_outputs(mc->server);
            return true;
        }
    }

    // B. Dragging desktop thumbnail release (reorder desktops)
    if (mc->is_dragging_ws) {
        int from_ws = mc->drag_ws;
        int to_ws = mc->ws_drag_target;
        int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;

        mc->is_dragging_ws = false;
        mc->ws_drag_candidate = -1;
        mc->drag_ws = -1;
        mc->ws_drag_target = -1;

        if (from_ws != to_ws && from_ws >= 0 && to_ws >= 0 && from_ws < num_ws && to_ws < num_ws) {
            server_reorder_workspace(mc->server, from_ws, to_ws);
            mc_collect_workspace_slots(mc);
            mc_apply_slots_scene_state(mc, ep);
        }

        mc->spaces_bar_dirty = true;
        mission_control_render(mc);
        schedule_all_outputs(mc->server);
        return true;
    }

    // 1. Close button click on window slot (only when close button was hovered)
    for (int i = 0; i < mc->slot_count; i++) {
        aurade_view_t *view = mc->slots[i].view;
        if (!view || view != mc->hovered_view) continue;
        if (mc->slots[i].is_closing) continue;
        int rx = 0, ry = 0, rw = 0, rh = 0;
        mc_slot_current_rect(mc, i, ep, NULL, &rx, &ry, &rw, &rh, NULL);
        if (rx + rw < 0 || rx > mc->screen_width) continue;
        double btn_x = rx + 16.0;
        double btn_y = ry + 16.0;
        if (hypot(x - btn_x, y - btn_y) <= 16.0) {
            int local_rx = 0, ry_pos = 0;
            double cur_scale = 1.0;
            mc_slot_current_rect(mc, i, ep, &local_rx, NULL, &ry_pos, NULL, NULL, &cur_scale);
            mc->slots[i].close_start_x = (double)local_rx;
            mc->slots[i].close_start_y = (double)ry_pos;
            mc->slots[i].close_start_scale = cur_scale;
            mc->slots[i].is_closing = true;
            mc->slots[i].close_sent = false;
            mc->slots[i].close_progress = 0.0;
            mc->slots[i].close_wait_time = 0.0;
            mc->hovered_view = NULL;
            mc->hovered_close_view = NULL;

            mc_start_relayout_animation(mc, mc->slots[i].workspace);
            mission_control_render(mc);
            schedule_all_outputs(mc->server);
            return true;
        }
    }

    // 2. Spaces bar click (desktop close button, plus button, or desktop thumbnail switch)
    if (mc->ws_close_candidate >= 0) {
        int close_idx = mc->ws_close_candidate;
        mc->ws_close_candidate = -1;
        mc->ws_drag_candidate = -1;
        mc->plus_candidate = false;
        int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
        mc_bar_geom_t bar;
        mc_compute_bar_geom(mc, &bar, 1.0);
        double sx = bar.pad_x + close_idx * (bar.thumb_w + bar.gap);
        double sy = bar.bar_y + bar.pad_top;
        if (hypot(x - (sx + 12.0), y - (sy + 12.0)) <= 16.0 && num_ws > 1 && !mc->ws_bar_anim.active) {
            mc->ws_bar_anim.active = true;
            mc->ws_bar_anim.type = WS_BAR_ANIM_DELETE;
            mc->ws_bar_anim.index = close_idx;
            mc->ws_bar_anim.progress = 0.0;
            mc->hovered_workspace = -1;
            mc->hovered_ws_close = -1;
            mc->spaces_bar_dirty = true;
            mission_control_render(mc);
            schedule_all_outputs(mc->server);
            return true;
        }
    }

    if (mc->plus_candidate) {
        mc->plus_candidate = false;
        mc->ws_drag_candidate = -1;
        mc->ws_close_candidate = -1;
        mc_bar_geom_t bar;
        mc_compute_bar_geom(mc, &bar, 1.0);
        int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
        if (hypot(x - bar.plus_cx, y - (bar.bar_y + bar.plus_cy)) <= bar.plus_r + 6.0 && !mc->ws_bar_anim.active) {
            if (num_ws < MAX_WORKSPACES) {
                int new_idx = num_ws;
                server_set_num_workspaces(mc->server, num_ws + 1);
                mc->ws_bar_anim.active = true;
                mc->ws_bar_anim.type = WS_BAR_ANIM_ADD;
                mc->ws_bar_anim.index = new_idx;
                mc->ws_bar_anim.progress = 0.0;
                mc->spaces_bar_dirty = true;
                mc_collect_workspace_slots(mc);
                mc_apply_slots_scene_state(mc, ep);
                mission_control_render(mc);
                schedule_all_outputs(mc->server);
            }
            return true;
        }
    }

    if (mc->ws_drag_candidate >= 0) {
        int clicked_ws = mc->ws_drag_candidate;
        mc->ws_drag_candidate = -1;
        mc->ws_close_candidate = -1;
        mc->plus_candidate = false;
        if (mc->ws_bar_anim.active) return true;
        int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
        if (clicked_ws >= 0 && clicked_ws < num_ws) {
            if (clicked_ws != mc->server->current_workspace) {
                mission_control_switch_workspace(mc, clicked_ws);
            } else {
                server_close_overlay(mc->server);
            }
            return true;
        }
    }

    // 3. Window thumbnail click (including icon and label) -> focus & exit Mission Control
    for (int i = 0; i < mc->slot_count; i++) {
        if (mc->slots[i].is_closing) continue;
        if (mc->drop_anim.active && mc->drop_anim.view == mc->slots[i].view) continue;
        int rx = 0, ry = 0, rw = 0, rh = 0;
        mc_slot_current_rect(mc, i, ep, NULL, &rx, &ry, &rw, &rh, NULL);
        if (rx + rw < 0 || rx > mc->screen_width) continue;
        if (x >= rx && x <= rx + rw && y >= ry && y <= ry + rh + 42.0) {
            aurade_view_t *clicked = mc->slots[i].view;
            if (clicked) {
                if (clicked->workspace != mc->server->current_workspace) {
                    server_switch_workspace(mc->server, clicked->workspace, false);
                }
                view_focus(clicked);
            }
            server_close_overlay(mc->server);
            return true;
        }
    }

    // 4. Empty background click -> close Mission Control
    server_close_overlay(mc->server);
    return true;
}

bool mission_control_handle_click(aurade_mission_control_t *mc, double x, double y) {
    return mission_control_handle_release(mc, x, y);
}

void mission_control_switch_workspace(aurade_mission_control_t *mc, int new_workspace) {
    if (!mc || !mc->active || mc->progress < 0.4) return;
    int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
    if (new_workspace < 0 || new_workspace >= num_ws) return;
    if (new_workspace == mc->server->current_workspace && fabs(mc->ws_slide_offset) < 0.5) return;

    int cur_ws = mc->server->current_workspace;
    int screen_w = mc->screen_width > 0 ? mc->screen_width : 1920;
    double start_offset = mc->ws_slide_offset + (double)(new_workspace - cur_ws) * (double)screen_w;

    if (mc->is_dragging && mc->dragged_view) {
        wlr_scene_node_reparent(&mc->dragged_view->scene_tree->node,
                                mc->server->workspace_trees[mc->dragged_view->workspace]);
        mc->is_dragging = false;
        mc->dragged_view = NULL;
    }

    mc->server->current_workspace = new_workspace;
    mc->hovered_view = NULL;
    mc->hovered_close_view = NULL;
    mc->hovered_workspace = -1;
    mc->mouse_pressed = false;
    mc->is_dragging = false;
    mc->dragged_view = NULL;
    mc->drag_target_workspace = -1;
    mc->spaces_bar_dirty = true;
    mc->ws_gesture_active = false;

    spring_config_t spring = {
        .stiffness = 380.0,
        .damping = 1.05,
        .mass = 1.0,
        .velocity_threshold = 0.5,
        .position_threshold = 0.2,
    };
    if (mc->server && mc->server->config.spring.stiffness > 10.0) {
        spring = mc->server->config.spring;
        spring.position_threshold = 0.5;
        spring.velocity_threshold = 1.0;
    }

    spring_simulation_start(&mc->ws_spring, &spring, start_offset, 0.0, 0.0);
    mc->ws_slide_offset = start_offset;
    mc->ws_animating = true;

    double ep = mc_ease_out_cubic(mc->progress);
    mc_apply_slots_scene_state(mc, ep);
    mission_control_render(mc);
    schedule_all_outputs(mc->server);
}

void mission_control_ws_gesture_begin(aurade_mission_control_t *mc) {
    if (!mc || !mc->active || !mc->server) return;

    int screen_w = mc->screen_width > 0 ? mc->screen_width : 1920;
    int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;

    if (mc->ws_animating) {
        mc->ws_animating = false;
        double p = mc->server->current_workspace - mc->ws_slide_offset / (double)screen_w;
        int anchor = (int)round(p);
        if (anchor < 0) anchor = 0;
        if (anchor >= num_ws) anchor = num_ws - 1;
        if (anchor != mc->server->current_workspace) {
            mc->ws_slide_offset += (double)(anchor - mc->server->current_workspace) * (double)screen_w;
            mc->server->current_workspace = anchor;
            mc->spaces_bar_dirty = true;
        }
    }

    mc->ws_gesture_active = true;
    mc->ws_gesture_base_offset = mc->ws_slide_offset;
}

void mission_control_ws_gesture_update(aurade_mission_control_t *mc, double delta_x) {
    if (!mc || !mc->active || !mc->ws_gesture_active || !mc->server) return;

    int screen_w = mc->screen_width > 0 ? mc->screen_width : 1920;
    int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
    double sens = mc->server->config.sensitivity > 0.0 ? mc->server->config.sensitivity : 1.0;
    double eff_sens = fmax(sens, 0.85);
    double gain = 2.6;
    double ref_to_screen = (double)screen_w / 1920.0;

    double offset = mc->ws_gesture_base_offset + delta_x * eff_sens * gain * ref_to_screen;

    double max_offset = (double)mc->server->current_workspace * (double)screen_w;
    double min_offset = (double)(mc->server->current_workspace - (num_ws - 1)) * (double)screen_w;
    double limit = mc->server->config.rubber_band_limit > 10.0 ? mc->server->config.rubber_band_limit : 300.0;

    if (offset > max_offset) {
        offset = max_offset + rubber_band_calculate(offset - max_offset, limit);
    } else if (offset < min_offset) {
        offset = min_offset + rubber_band_calculate(offset - min_offset, limit);
    }

    mc->ws_slide_offset = offset;
    double ep = mc_ease_out_cubic(mc->progress);
    mc_apply_slots_scene_state(mc, ep);
    mc->needs_render = true;
    schedule_all_outputs(mc->server);
}

void mission_control_ws_gesture_end(aurade_mission_control_t *mc, bool cancelled, double velocity_x) {
    if (!mc || !mc->active || !mc->server) return;
    mc->ws_gesture_active = false;

    int screen_w = mc->screen_width > 0 ? mc->screen_width : 1920;
    int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
    double sens = mc->server->config.sensitivity > 0.0 ? mc->server->config.sensitivity : 1.0;
    double eff_sens = fmax(sens, 0.85);
    double gain = 2.6;
    double ref_to_screen = (double)screen_w / 1920.0;

    double offset = mc->ws_slide_offset;
    double p = mc->server->current_workspace - offset / (double)screen_w;
    int lower = (int)floor(p);
    int upper = lower + 1;

    double ws_flick_px = 420.0;
    double ws_snap = fmin(mc->server->config.snap_threshold > 0.0 ? mc->server->config.snap_threshold : 0.16, 0.18);

    int target_workspace = mc->server->current_workspace;
    if (cancelled) {
        // Spring back to anchored workspace
    } else if (velocity_x < -ws_flick_px) {
        target_workspace = upper;
    } else if (velocity_x > ws_flick_px) {
        target_workspace = lower;
    } else if (p >= mc->server->current_workspace) {
        if (p - mc->server->current_workspace >= ws_snap) {
            target_workspace = mc->server->current_workspace + 1;
        }
    } else {
        if (mc->server->current_workspace - p >= ws_snap) {
            target_workspace = mc->server->current_workspace - 1;
        }
    }

    if (target_workspace > mc->server->current_workspace + 1) {
        target_workspace = mc->server->current_workspace + 1;
    }
    if (target_workspace < mc->server->current_workspace - 1) {
        target_workspace = mc->server->current_workspace - 1;
    }
    if (target_workspace < 0) target_workspace = 0;
    if (target_workspace >= num_ws) target_workspace = num_ws - 1;

    int diff = target_workspace - mc->server->current_workspace;
    double new_offset = offset + (double)diff * (double)screen_w;
    mc->server->current_workspace = target_workspace;
    mc->ws_slide_offset = new_offset;
    mc->spaces_bar_dirty = true;

    double offset_velocity = velocity_x * eff_sens * gain * ref_to_screen;

    spring_config_t spring = {
        .stiffness = 380.0,
        .damping = 1.05,
        .mass = 1.0,
        .velocity_threshold = 1.0,
        .position_threshold = 0.5,
    };
    if (mc->server->config.spring.stiffness > 10.0) {
        spring = mc->server->config.spring;
        spring.position_threshold = 0.5;
        spring.velocity_threshold = 1.0;
    }

    spring_simulation_start(&mc->ws_spring, &spring, new_offset, 0.0, offset_velocity);
    mc->ws_animating = true;

    double ep = mc_ease_out_cubic(mc->progress);
    mc_apply_slots_scene_state(mc, ep);
    mission_control_render(mc);
    schedule_all_outputs(mc->server);
}

void mission_control_tick(aurade_mission_control_t *mc, double dt) {
    if (!mc || !mc->active) return;
    double ep = mc_ease_out_cubic(mc->progress);

    if (mc->ws_animating) {
        bool active = spring_simulation_step(&mc->ws_spring, dt);
        mc->ws_slide_offset = mc->ws_spring.current_pos;
        if (!active) {
            mc->ws_slide_offset = 0.0;
            mc->ws_animating = false;
        }
    }

    if (mc->ws_bar_anim.active) {
        mc->ws_bar_anim.progress += dt / 0.26;
        mc->spaces_bar_dirty = true;
        if (mc->ws_bar_anim.progress >= 1.0) {
            if (mc->ws_bar_anim.type == WS_BAR_ANIM_DELETE) {
                int del_idx = mc->ws_bar_anim.index;
                mc->ws_bar_anim.active = false;
                mc->ws_bar_anim.type = WS_BAR_ANIM_NONE;
                server_delete_workspace(mc->server, del_idx);
                mc_collect_workspace_slots(mc);
            } else {
                mc->ws_bar_anim.active = false;
                mc->ws_bar_anim.type = WS_BAR_ANIM_NONE;
            }
        }
    }

    if (mc->drop_anim.active) {
        mc->drop_anim.progress += dt / 0.26;
        double t = mc_ease_out_cubic(fmin(1.0, mc->drop_anim.progress));
        aurade_view_t *dv = mc->drop_anim.view;
        if (dv && dv->scene_tree) {
            double cur_x = mc_lerp(mc->drop_anim.start_x, mc->drop_anim.target_x, t);
            double cur_y = mc_lerp(mc->drop_anim.start_y, mc->drop_anim.target_y, t);
            double cur_scale = mc_lerp(mc->drop_anim.start_scale, mc->drop_anim.target_scale, t);
            wlr_scene_node_set_position(&dv->scene_tree->node, (int)round(cur_x), (int)round(cur_y));
            view_set_scale(dv, cur_scale, cur_scale);
            if (!mc->drop_anim.is_return) {
                view_set_opacity(dv, (float)fmax(0.0, 1.0 - t));
            } else {
                view_set_opacity(dv, (float)mc_lerp(0.92, 1.0, t));
            }
        }
        if (mc->drop_anim.progress >= 1.0) {
            int to_ws = mc->drop_anim.to_workspace;
            bool was_return = mc->drop_anim.is_return;
            mc->drop_anim.active = false;
            mc->drop_anim.view = NULL;

            if (dv && dv->scene_tree) {
                wlr_scene_node_reparent(&dv->scene_tree->node,
                                        mc->server->workspace_trees[to_ws]);
                view_set_opacity(dv, 1.0f);
                if (!was_return) {
                    view_set_scale(dv, 1.0, 1.0);
                    wlr_scene_node_set_position(&dv->scene_tree->node, dv->x, dv->y);
                } else {
                    int slot_idx = -1;
                    for (int s = 0; s < mc->slot_count; s++) {
                        if (mc->slots[s].view == dv) {
                            slot_idx = s;
                            break;
                        }
                    }
                    int local_rx = (int)round(dv->x);
                    int local_ry = (int)round(dv->y);
                    double final_scale = mc->drop_anim.target_scale;
                    if (slot_idx >= 0) {
                        mc_slot_current_rect(mc, slot_idx, ep, &local_rx, NULL, &local_ry, NULL, NULL, &final_scale);
                    }
                    wlr_scene_node_set_position(&dv->scene_tree->node, local_rx, local_ry);
                    view_set_scale(dv, final_scale, final_scale);
                }
            }

            if (!was_return) {
                if (mc->server->config.tiling_enabled) {
                    workspace_relayout_tiling(mc->server, to_ws);
                }
                mc_collect_workspace_slots(mc);
                mc->spaces_bar_dirty = true;
                mc_apply_slots_scene_state(mc, ep);
            }
        }
    }

    for (int i = 0; i < mc->slot_count; i++) {
        mc_window_slot_t *s = &mc->slots[i];
        if (s->is_closing) {
            if (s->close_progress < 1.0) {
                s->close_progress += dt / 0.28;
                if (s->close_progress >= 1.0) {
                    s->close_progress = 1.0;
                    if (!s->close_sent && s->view) {
                        s->close_sent = true;
                        view_close(s->view);
                    }
                }
            } else {
                /* Wait briefly at opacity 0 for the client to unmap cleanly;
                 * if it refuses to close (e.g. unsaved prompt or hung app),
                 * smoothly restore it back into the grid. */
                s->close_wait_time += dt;
                if (s->close_wait_time >= 0.35) {
                    aurade_view_t *v = s->view;
                    int ws = s->workspace;
                    s->is_closing = false;
                    s->close_sent = false;
                    s->close_progress = 0.0;
                    s->close_wait_time = 0.0;
                    s->is_appearing = true;
                    s->appear_progress = 0.0;
                    if (v) view_set_opacity(v, 1.0f);
                    mc_start_relayout_animation(mc, ws);
                    continue;
                }
            }
        }
        if (s->is_appearing) {
            s->appear_progress += dt / 0.32;
            if (s->appear_progress >= 1.0) {
                s->is_appearing = false;
                s->appear_progress = 1.0;
            }
        }
        if (s->is_relayout) {
            s->relayout_progress += dt / 0.42;
            if (s->relayout_progress >= 1.0) {
                s->is_relayout = false;
                s->relayout_progress = 1.0;
            }
        }
    }

    for (int w = 0; w < MAX_WORKSPACES; w++) {
        if (mc->empty_delay[w] > 0.0) {
            mc->empty_delay[w] -= dt;
            if (mc->empty_delay[w] < 0.0) mc->empty_delay[w] = 0.0;
        } else if (mc->empty_alpha[w] < 1.0) {
            mc->empty_alpha[w] += dt / 0.30;
            if (mc->empty_alpha[w] > 1.0) mc->empty_alpha[w] = 1.0;
        }
    }

    mc_apply_slots_scene_state(mc, ep);
    mc->needs_render = true;
    schedule_all_outputs(mc->server);
}

void mission_control_handle_axis(aurade_mission_control_t *mc, enum wl_pointer_axis orientation,
                                 double delta, int32_t delta_discrete) {
    (void)orientation;
    if (!mc || !mc->server || !mc->active || mc->is_dragging) return;

    int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
    if (num_ws <= 1) return;

    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    uint64_t now_ms = (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;

    static uint64_t last_switch_ms = 0;
    static double scroll_accum = 0.0;

    if (now_ms - last_switch_ms < 120) {
        return;
    }

    int dir = 0;
    if (delta_discrete != 0) {
        dir = (delta_discrete > 0) ? 1 : -1;
        scroll_accum = 0.0;
    } else if (fabs(delta) > 0.001) {
        scroll_accum += delta;
        if (fabs(scroll_accum) >= 35.0) {
            dir = (scroll_accum > 0.0) ? 1 : -1;
            scroll_accum = 0.0;
        }
    }

    if (dir != 0) {
        int cur = mc->server->current_workspace;
        int target = cur + dir;
        if (target < 0) target = 0;
        if (target >= num_ws) target = num_ws - 1;
        if (target != cur) {
            last_switch_ms = now_ms;
            mission_control_switch_workspace(mc, target);
        }
    }
}




static void nvg_mc_paint_wallpaper(NVGcontext *vg, aurade_mission_control_t *mc,
                                   float x, float y, float w, float h, float alpha) {
    aura_image_t *wp_img = (mc && mc->server && mc->server->wallpaper) ? mc->server->wallpaper->image : NULL;
    int img = wp_img ? nvg_image_from_aura(vg, wp_img) : 0;
    if (img > 0) {
        NVGpaint ip = nvgImagePattern(vg, x, y, w, h, 0.0f, img, alpha);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, w, h, 5.0f);
        nvgFillPaint(vg, ip);
        nvgFill(vg);
    } else {
        NVGpaint bg = nvgLinearGradient(vg, x, y, x + w, y + h,
                                        nvgRGBAf(0.10f, 0.14f, 0.28f, alpha),
                                        nvgRGBAf(0.24f, 0.14f, 0.34f, alpha));
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, w, h, 5.0f);
        nvgFillPaint(vg, bg);
        nvgFill(vg);
    }
}

static aura_image_t *mc_downscale_buffer(const uint8_t *src, uint32_t fmt,
                                         int src_w, int src_h, size_t src_stride,
                                         int crop_x, int crop_y, int crop_w, int crop_h) {
    if (!src || src_w <= 0 || src_h <= 0) return NULL;
    bool is_argb = (fmt == DRM_FORMAT_ARGB8888);
    bool is_xrgb = (fmt == DRM_FORMAT_XRGB8888);
    bool is_abgr = (fmt == DRM_FORMAT_ABGR8888);
    bool is_xbgr = (fmt == DRM_FORMAT_XBGR8888);
    if (!is_argb && !is_xrgb && !is_abgr && !is_xbgr) return NULL;

    if (crop_w <= 0 || crop_h <= 0) {
        crop_x = 0; crop_y = 0; crop_w = src_w; crop_h = src_h;
    } else {
        if (crop_x < 0) { crop_w += crop_x; crop_x = 0; }
        if (crop_y < 0) { crop_h += crop_y; crop_y = 0; }
        if (crop_x + crop_w > src_w) crop_w = src_w - crop_x;
        if (crop_y + crop_h > src_h) crop_h = src_h - crop_y;
        if (crop_w <= 0 || crop_h <= 0) {
            crop_x = 0; crop_y = 0; crop_w = src_w; crop_h = src_h;
        }
    }

    const int max_dim = 256;
    int dst_w = crop_w, dst_h = crop_h;
    if (dst_w > max_dim || dst_h > max_dim) {
        if (dst_w >= dst_h) {
            dst_h = (int)((double)crop_h * max_dim / (double)crop_w);
            dst_w = max_dim;
        } else {
            dst_w = (int)((double)crop_w * max_dim / (double)crop_h);
            dst_h = max_dim;
        }
    }
    if (dst_w < 1) dst_w = 1;
    if (dst_h < 1) dst_h = 1;

    aura_image_t *img = aura_image_create(dst_w, dst_h);
    if (!img) return NULL;

    double step_x = (double)crop_w / (double)dst_w;
    double step_y = (double)crop_h / (double)dst_h;
    bool opaque = (is_xrgb || is_xbgr);
    bool swap_rb = (is_abgr || is_xbgr);

    for (int y = 0; y < dst_h; y++) {
        int sy0 = crop_y + (int)(y * step_y);
        int sy1 = crop_y + (int)((y + 0.5) * step_y);
        if (sy0 >= src_h) sy0 = src_h - 1;
        if (sy1 >= src_h) sy1 = src_h - 1;
        uint8_t *drow = img->rgba + (size_t)y * (size_t)dst_w * 4;
        const uint8_t *srow0 = src + (size_t)sy0 * src_stride;
        const uint8_t *srow1 = src + (size_t)sy1 * src_stride;

        for (int x = 0; x < dst_w; x++) {
            int sx0 = crop_x + (int)(x * step_x);
            int sx1 = crop_x + (int)((x + 0.5) * step_x);
            if (sx0 >= src_w) sx0 = src_w - 1;
            if (sx1 >= src_w) sx1 = src_w - 1;

            const uint8_t *p00 = srow0 + (size_t)sx0 * 4;
            const uint8_t *p01 = srow0 + (size_t)sx1 * 4;
            const uint8_t *p10 = srow1 + (size_t)sx0 * 4;
            const uint8_t *p11 = srow1 + (size_t)sx1 * 4;

            uint32_t c0 = ((uint32_t)p00[0] + p01[0] + p10[0] + p11[0]) >> 2;
            uint32_t c1 = ((uint32_t)p00[1] + p01[1] + p10[1] + p11[1]) >> 2;
            uint32_t c2 = ((uint32_t)p00[2] + p01[2] + p10[2] + p11[2]) >> 2;
            uint32_t a = opaque ? 255 : (((uint32_t)p00[3] + p01[3] + p10[3] + p11[3]) >> 2);

            /* memory order of ARGB8888 is B,G,R,A; ABGR8888 is R,G,B,A */
            uint32_t r = swap_rb ? c0 : c2;
            uint32_t b = swap_rb ? c2 : c0;
            if (a > 0 && a < 255) {
                r = r * 255 / a; if (r > 255) r = 255;
                c1 = c1 * 255 / a; if (c1 > 255) c1 = 255;
                b = b * 255 / a; if (b > 255) b = 255;
            }
            drow[x * 4 + 0] = (uint8_t)r;
            drow[x * 4 + 1] = (uint8_t)c1;
            drow[x * 4 + 2] = (uint8_t)b;
            drow[x * 4 + 3] = (uint8_t)a;
        }
    }
    return img;
}

typedef struct {
    struct wlr_surface *root;
    struct wlr_surface *best_sub;
    int best_area;
} mc_subsurface_pick_t;

static void mc_pick_subsurface_cb(struct wlr_surface *surface, int sx, int sy, void *data) {
    (void)sx; (void)sy;
    mc_subsurface_pick_t *pick = data;
    if (!surface || surface == pick->root) return;
    int w = surface->current.width;
    int h = surface->current.height;
    if (w <= 0 || h <= 0) return;
    if (!surface->buffer && !wlr_surface_get_texture(surface)) return;
    int area = w * h;
    if (area > pick->best_area) {
        pick->best_area = area;
        pick->best_sub = surface;
    }
}

static aura_image_t *mc_get_view_thumb(aurade_view_t *v) {
    if (!v) return NULL;
    struct wlr_surface *surf = NULL;
    int crop_x = 0, crop_y = 0, crop_w = 0, crop_h = 0;
    if (v->xdg_toplevel && v->xdg_toplevel->base) {
        surf = v->xdg_toplevel->base->surface;
        crop_x = v->xdg_toplevel->base->geometry.x;
        crop_y = v->xdg_toplevel->base->geometry.y;
        crop_w = v->xdg_toplevel->base->geometry.width;
        crop_h = v->xdg_toplevel->base->geometry.height;
    } else if (v->xwayland_surface) {
        surf = v->xwayland_surface->surface;
    }

    if (!surf) return v->thumb_surface;

    // Apps like Firefox (WebRender) render their real content in a Wayland
    // subsurface while keeping the root xdg_surface as a blank/gray backdrop.
    // If a child subsurface covers most of the window, capture it instead.
    struct wlr_surface *cap_surf = surf;
    int root_w = crop_w > 0 ? crop_w : surf->current.width;
    int root_h = crop_h > 0 ? crop_h : surf->current.height;
    int root_area = (root_w > 0 && root_h > 0) ? (root_w * root_h) : 0;
    mc_subsurface_pick_t pick = { .root = surf, .best_sub = NULL, .best_area = 0 };
    wlr_surface_for_each_surface(surf, mc_pick_subsurface_cb, &pick);
    if (pick.best_sub && (root_area == 0 || pick.best_area >= root_area / 2)) {
        cap_surf = pick.best_sub;
        crop_x = 0; crop_y = 0; crop_w = 0; crop_h = 0;
    }

    if (v->thumb_surface && !v->thumb_dirty && v->thumb_seq == cap_surf->current.seq) {
        return v->thumb_surface;
    }

    aura_image_t *next_thumb = NULL;

    if (cap_surf->buffer) {
        void *src_data = NULL;
        uint32_t fmt = 0;
        size_t src_stride = 0;
        if (wlr_buffer_begin_data_ptr_access(&cap_surf->buffer->base,
                WLR_BUFFER_DATA_PTR_ACCESS_READ, &src_data, &fmt, &src_stride)) {
            next_thumb = mc_downscale_buffer(
                (const uint8_t *)src_data, fmt,
                cap_surf->buffer->base.width, cap_surf->buffer->base.height, src_stride,
                crop_x, crop_y, crop_w, crop_h);
            wlr_buffer_end_data_ptr_access(&cap_surf->buffer->base);
        }
    }

    if (!next_thumb) {
        struct wlr_texture *tex = wlr_surface_get_texture(cap_surf);
        if (tex && tex->width > 0 && tex->height > 0) {
            uint32_t raw_stride = (uint32_t)tex->width * 4;
            uint8_t *raw = malloc((size_t)raw_stride * (size_t)tex->height);
            if (raw) {
                struct wlr_texture_read_pixels_options opts = {
                    .data = raw,
                    .format = DRM_FORMAT_ARGB8888,
                    .stride = raw_stride,
                };
                if (wlr_texture_read_pixels(tex, &opts)) {
                    next_thumb = mc_downscale_buffer(
                        raw, DRM_FORMAT_ARGB8888,
                        (int)tex->width, (int)tex->height, raw_stride,
                        crop_x, crop_y, crop_w, crop_h);
                }
                free(raw);
            }
        }
    }

    if (next_thumb) {
        if (v->thumb_surface) aura_image_unref(v->thumb_surface);
        v->thumb_surface = next_thumb;
        v->thumb_seq = cap_surf->current.seq;
        v->thumb_dirty = false;
    }
    return v->thumb_surface;
}

static void nvg_mc_draw_mini_windows(NVGcontext *vg, aurade_mission_control_t *mc, int ws,
                                     float sx, float sy, float tw, float th, float alpha) {
    if (!mc || !mc->server || mc->screen_width <= 0 || mc->screen_height <= 0) return;
    bool dark = mc->server->config.dark_mode;

    aurade_view_t *ws_views[MC_MAX_SLOTS];
    int ws_count = 0;
    aurade_view_t *view;
    wl_list_for_each(view, &mc->server->views, link) {
        if (view->workspace != ws || view->minimized) continue;
        int vw = 0, vh = 0;
        mc_query_view_geometry(view, &vw, &vh);
        if (vw < 40 || vh < 40) continue;
        if (ws_count < MC_MAX_SLOTS) ws_views[ws_count++] = view;
    }
    if (ws_count == 0) return;

    float scale_x = tw / (float)mc->screen_width;
    float scale_y = th / (float)mc->screen_height;

    for (int i = ws_count - 1; i >= 0; i--) {
        aurade_view_t *v = ws_views[i];
        int vw = 0, vh = 0;
        mc_query_view_geometry(v, &vw, &vh);
        double vx = (double)v->x, vy = (double)v->y;

        if (ws == mc->server->current_workspace) {
            for (int k = 0; k < mc->slot_count; k++) {
                if (mc->slots[k].view == v) {
                    vx = mc->slots[k].orig_x;
                    vy = mc->slots[k].orig_y;
                    vw = (int)mc->slots[k].orig_w;
                    vh = (int)mc->slots[k].orig_h;
                    break;
                }
            }
        }

        float wx = sx + (float)vx * scale_x;
        float wy = sy + (float)vy * scale_y;
        float ww = (float)vw * scale_x;
        float wh = (float)vh * scale_y;
        if (ww < 14.0f) ww = 14.0f;
        if (wh < 10.0f) wh = 10.0f;
        float r = fminf(3.5f, fminf(ww, wh) * 0.14f);
        if (r < 2.0f) r = 2.0f;

        nvgBeginPath(vg);
        nvgRoundedRect(vg, wx, wy + 1.2f, ww, wh, r);
        nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.45f * alpha));
        nvgFill(vg);

        aura_image_t *thumb = v->thumb_surface;
        int timg = thumb ? nvg_image_from_aura(vg, thumb) : 0;
        if (timg > 0) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, wx, wy, ww, wh, r);
            nvgFillColor(vg, dark ? nvgRGBAf(0.10f, 0.11f, 0.14f, 0.95f * alpha)
                                  : nvgRGBAf(0.92f, 0.93f, 0.95f, 0.95f * alpha));
            nvgFill(vg);

            NVGpaint ip = nvgImagePattern(vg, wx, wy, ww, wh, 0.0f, timg, alpha);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, wx, wy, ww, wh, r);
            nvgFillPaint(vg, ip);
            nvgFill(vg);

            nvgBeginPath(vg);
            nvgRoundedRect(vg, wx + 0.5f, wy + 0.5f, ww - 1.0f, wh - 1.0f, r);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.22f : 0.30f) * alpha));
            nvgStrokeWidth(vg, 0.8f);
            nvgStroke(vg);
            continue;
        }

        NVGpaint pat = dark
            ? nvgLinearGradient(vg, wx, wy, wx, wy + wh,
                                nvgRGBAf(0.18f, 0.20f, 0.24f, 0.95f * alpha),
                                nvgRGBAf(0.11f, 0.12f, 0.15f, 0.98f * alpha))
            : nvgLinearGradient(vg, wx, wy, wx, wy + wh,
                                nvgRGBAf(0.96f, 0.96f, 0.98f, 0.95f * alpha),
                                nvgRGBAf(0.88f, 0.89f, 0.92f, 0.98f * alpha));
        nvgBeginPath(vg);
        nvgRoundedRect(vg, wx, wy, ww, wh, r);
        nvgFillPaint(vg, pat);
        nvgFill(vg);

        float tb_h = fmaxf(3.5f, fminf(7.5f, wh * 0.22f));
        nvgSave(vg);
        nvgIntersectScissor(vg, wx, wy, ww, tb_h);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, wx, wy, ww, wh, r);
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.07f : 0.05f) * alpha));
        nvgFill(vg);
        nvgRestore(vg);

        if (ww >= 22.0f && wh >= 14.0f) {
            float dot_r = fmaxf(0.7f, fminf(1.2f, tb_h * 0.20f));
            float dot_y = wy + tb_h * 0.5f;
            float dot_x = wx + 3.0f;
            float sp = dot_r * 2.0f + 1.8f;
            const float cols[3][3] = {{1.0f, 0.36f, 0.33f}, {1.0f, 0.74f, 0.18f}, {0.16f, 0.80f, 0.25f}};
            for (int c = 0; c < 3; c++) {
                nvgBeginPath(vg);
                nvgCircle(vg, dot_x + sp * c, dot_y, dot_r);
                nvgFillColor(vg, nvgRGBAf(cols[c][0], cols[c][1], cols[c][2], 0.90f * alpha));
                nvgFill(vg);
            }
        }

        const char *app_id = mc_view_app_id(v);
        desktop_app_t *app = mc->server->apps ? apps_find(mc->server->apps, app_id) : NULL;
        float icon_sz = fmaxf(8.0f, fminf(18.0f, fminf(ww * 0.50f, (wh - tb_h) * 0.70f)));
        int aimg = (app && app->icon_surface) ? nvg_icon_image_from_aura(vg, app->icon_surface) : 0;
        if (aimg > 0) {
            float ix = wx + ww * 0.5f - icon_sz * 0.5f;
            float iy = wy + tb_h + (wh - tb_h) * 0.5f - icon_sz * 0.5f;
            NVGpaint ap = nvgImagePattern(vg, ix, iy, icon_sz, icon_sz, 0.0f, aimg, alpha);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, ix, iy, icon_sz, icon_sz, icon_sz * 0.22f);
            nvgFillPaint(vg, ap);
            nvgFill(vg);
        }

        nvgBeginPath(vg);
        nvgRoundedRect(vg, wx + 0.5f, wy + 0.5f, ww - 1.0f, wh - 1.0f, r);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.20f : 0.28f) * alpha));
        nvgStrokeWidth(vg, 0.8f);
        nvgStroke(vg);
    }
}

static void nvg_mc_draw_spaces_bar(NVGcontext *vg, aurade_mission_control_t *mc,
                                   const mc_bar_geom_t *bar, float alpha) {
    if (!vg || !mc || !bar) return;
    nvgSave(vg);
    nvgTranslate(vg, 0.0f, (float)bar->bar_y);
    float bw = (float)bar->bar_w;
    float bh = (float)bar->bar_h;
    bool dark = mc->server ? mc->server->config.dark_mode : true;
    float ar = 0.0f, ag = 0.48f, ab = 1.0f;
    nvg_get_accent_color(&ar, &ag, &ab);

    // Subtle top atmospheric scrim so the floating spaces tray stays legible over bright wallpapers
    NVGpaint top_scrim = nvgLinearGradient(vg, 0.0f, 0.0f, 0.0f, bh + 34.0f,
                                           nvgRGBAf(0.02f, 0.03f, 0.05f, (dark ? 0.44f : 0.28f) * alpha),
                                           nvgRGBAf(0.02f, 0.03f, 0.05f, 0.0f));
    nvgBeginPath(vg);
    nvgRect(vg, 0.0f, 0.0f, bw, bh + 34.0f);
    nvgFillPaint(vg, top_scrim);
    nvgFill(vg);

    int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
    const double plus_gap = 14.0;
    const double tray_pad_x = 14.0;
    double anim_t = 0.0;
    double adj_total = 0.0, adj_tray_w = 0.0, adj_tray_x = 0.0, adj_pad_x = 0.0, adj_plus_cx = 0.0;
    double tray_x = bar->tray_x;
    double tray_w = bar->tray_w;
    double plus_cx = bar->plus_cx;

    if (mc->ws_bar_anim.active && num_ws > 1) {
        anim_t = mc_ease_out_cubic(fmin(1.0, mc->ws_bar_anim.progress));
        adj_total = bar->thumb_w * (num_ws - 1) + bar->gap * (num_ws - 2);
        adj_tray_w = adj_total + plus_gap + bar->plus_sz + tray_pad_x * 2.0;
        adj_tray_x = ((double)mc->screen_width - adj_tray_w) / 2.0;
        adj_pad_x = adj_tray_x + tray_pad_x;
        adj_plus_cx = adj_pad_x + adj_total + plus_gap + bar->plus_sz * 0.5;
        if (mc->ws_bar_anim.type == WS_BAR_ANIM_ADD) {
            tray_x = mc_lerp(adj_tray_x, bar->tray_x, anim_t);
            tray_w = mc_lerp(adj_tray_w, bar->tray_w, anim_t);
            plus_cx = mc_lerp(adj_plus_cx, bar->plus_cx, anim_t);
        } else if (mc->ws_bar_anim.type == WS_BAR_ANIM_DELETE) {
            tray_x = mc_lerp(bar->tray_x, adj_tray_x, anim_t);
            tray_w = mc_lerp(bar->tray_w, adj_tray_w, anim_t);
            plus_cx = mc_lerp(bar->plus_cx, adj_plus_cx, anim_t);
        }
    }

    // Centered floating Liquid Glass spaces tray
    float tx = (float)tray_x;
    float ty = (float)bar->tray_y;
    float tw = (float)tray_w;
    float th = (float)bar->tray_h;
    float tr = 22.0f;

    bool use_lg = mc->server && (mc->server->config.liquid_glass ||
                                 mc->server->config.glass_workspace_overview.liquid_glass ||
                                 mc->server->config.glass_dock.liquid_glass);
    float blur_str = 1.0f;
    if (mc->server) {
        if (mc->server->config.glass_workspace_overview.blur > 0.01)
            blur_str = (float)mc->server->config.glass_workspace_overview.blur;
        else if (mc->server->config.glass_dock.blur > 0.01)
            blur_str = (float)mc->server->config.glass_dock.blur;
    }
    bool has_spaces_blur = false;
    if (mc->spaces_blur) {
        int bx = (int)round(tx);
        int by = (int)round(bar->bar_y + ty);
        int bw_i = (int)round(tw);
        int bh_i = (int)round(th);
        if (alpha > 0.02f && bw_i > 4 && bh_i > 4 && (blur_str > 0.01f || use_lg)) {
            wlr_scene_node_place_below(&mc->spaces_blur->node, &mc->scene_buffer->node);
            wlr_scene_node_set_position(&mc->spaces_blur->node, bx, by);
            wlr_scene_blur_set_size(mc->spaces_blur, bw_i, bh_i);
            wlr_scene_blur_set_corner_radius(mc->spaces_blur, (int)roundf(tr));
            wlr_scene_blur_set_liquid_glass(mc->spaces_blur, use_lg);
            wlr_scene_blur_set_strength(mc->spaces_blur, blur_str * alpha);
            wlr_scene_node_set_enabled(&mc->spaces_blur->node, true);
            has_spaces_blur = true;
        } else {
            wlr_scene_node_set_enabled(&mc->spaces_blur->node, false);
        }
    }

    float tray_fill_alpha = has_spaces_blur
        ? (dark ? 0.24f : 0.42f)
        : (dark ? 0.72f : 0.78f);
    nvg_draw_drop_shadow(vg, tx, ty, tw, th, tr, 18.0f, 0.34f * alpha);
    nvg_draw_glass_panel(vg, tx, ty, tw, th, tr,
                         dark ? 0.12f : 0.94f,
                         dark ? 0.13f : 0.95f,
                         dark ? 0.18f : 0.98f,
                         tray_fill_alpha * alpha);

    NVGpaint sheen = nvgLinearGradient(vg, tx, ty, tx, ty + th * 0.55f,
                                       nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.08f : 0.22f) * alpha),
                                       nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f));
    nvgBeginPath(vg);
    nvgRoundedRect(vg, tx + 1.0f, ty + 1.0f, tw - 2.0f, th * 0.55f, tr - 1.0f);
    nvgFillPaint(vg, sheen);
    nvgFill(vg);

    nvg_draw_refractive_glass_rim(vg, tx, ty, tw, th, tr, (dark ? 0.55f : 0.75f) * alpha);

    for (int i = 0; i < num_ws; i++) {
        double sx = bar->pad_x + i * (bar->thumb_w + bar->gap);
        double sy = bar->pad_top;
        double card_scale = 1.0;
        double card_alpha = 1.0;

        if (mc->ws_bar_anim.active && num_ws > 1) {
            if (mc->ws_bar_anim.type == WS_BAR_ANIM_ADD) {
                if (i == mc->ws_bar_anim.index) { card_scale = mc_lerp(0.3, 1.0, anim_t); card_alpha = anim_t; }
                else sx = mc_lerp(adj_pad_x + i * (bar->thumb_w + bar->gap), sx, anim_t);
            } else if (mc->ws_bar_anim.type == WS_BAR_ANIM_DELETE) {
                if (i == mc->ws_bar_anim.index) { card_scale = mc_lerp(1.0, 0.3, anim_t); card_alpha = fmax(0.0, 1.0 - anim_t); }
                else if (i < mc->ws_bar_anim.index) sx = mc_lerp(sx, adj_pad_x + i * (bar->thumb_w + bar->gap), anim_t);
                else sx = mc_lerp(sx, adj_pad_x + (i - 1) * (bar->thumb_w + bar->gap), anim_t);
            }
        }
        if (card_alpha <= 0.001) continue;
        float ca = (float)card_alpha * alpha;
        float fx = (float)sx, fy = (float)sy, fw = (float)bar->thumb_w, fh = (float)bar->thumb_h;
        float cr = 8.0f;

        bool is_active = (i == mc->server->current_workspace);
        bool is_drag_target = (mc->is_dragging && mc->drag_target_workspace == i);
        bool is_ws_hover = (mc->hovered_workspace == i && !is_drag_target);
        bool is_reorder_source = (mc->is_dragging_ws && mc->drag_ws == i);
        bool is_reorder_target = (mc->is_dragging_ws && mc->ws_drag_target == i);

        if (is_reorder_source) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx, fy, fw, fh, cr);
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.06f * ca));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.28f * ca));
            nvgStrokeWidth(vg, 1.2f);
            nvgStroke(vg);
            continue;
        }

        nvgSave(vg);
        if (fabs(card_scale - 1.0) > 0.001) {
            nvgTranslate(vg, fx + fw * 0.5f, fy + fh * 0.5f);
            nvgScale(vg, (float)card_scale, (float)card_scale);
            nvgTranslate(vg, -(fx + fw * 0.5f), -(fy + fh * 0.5f));
        }

        nvg_draw_drop_shadow(vg, fx, fy, fw, fh, cr, 8.0f, (is_active ? 0.36f : 0.24f) * ca);

        nvgSave(vg);
        nvgIntersectScissor(vg, fx, fy, fw, fh);
        nvg_mc_paint_wallpaper(vg, mc, fx, fy, fw, fh, 0.96f * ca);
        if (!is_active && !is_drag_target && !is_reorder_target) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx, fy, fw, fh, cr);
            nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, (is_ws_hover ? 0.06f : 0.20f) * ca));
            nvgFill(vg);
        }
        nvg_mc_draw_mini_windows(vg, mc, i, fx, fy, fw, fh, ca);

        NVGpaint card_glint = nvgLinearGradient(vg, fx, fy, fx, fy + fh * 0.35f,
                                                nvgRGBAf(1.0f, 1.0f, 1.0f, (is_active ? 0.14f : 0.08f) * ca),
                                                nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f));
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh * 0.35f, cr);
        nvgFillPaint(vg, card_glint);
        nvgFill(vg);
        nvgRestore(vg);

        if (is_reorder_target || is_drag_target) {
            float br_r = ar + (1.0f - ar) * 0.25f;
            float br_g = ag + (1.0f - ag) * 0.25f;
            float br_b = ab + (1.0f - ab) * 0.25f;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx - 2.0f, fy - 2.0f, fw + 4.0f, fh + 4.0f, cr + 2.0f);
            nvgStrokeColor(vg, nvgRGBAf(br_r, br_g, br_b, 0.28f * ca));
            nvgStrokeWidth(vg, 4.5f);
            nvgStroke(vg);

            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx - 1.0f, fy - 1.0f, fw + 2.0f, fh + 2.0f, cr + 1.0f);
            nvgStrokeColor(vg, nvgRGBAf(br_r, br_g, br_b, ca));
            nvgStrokeWidth(vg, 2.5f);
            nvgStroke(vg);
        } else if (is_active) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx - 2.0f, fy - 2.0f, fw + 4.0f, fh + 4.0f, cr + 2.0f);
            nvgStrokeColor(vg, nvgRGBAf(ar, ag, ab, 0.25f * ca));
            nvgStrokeWidth(vg, 4.0f);
            nvgStroke(vg);

            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx - 1.0f, fy - 1.0f, fw + 2.0f, fh + 2.0f, cr + 1.0f);
            nvgStrokeColor(vg, nvgRGBAf(ar, ag, ab, ca));
            nvgStrokeWidth(vg, 2.2f);
            nvgStroke(vg);
        } else if (is_ws_hover) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx - 0.5f, fy - 0.5f, fw + 1.0f, fh + 1.0f, cr + 0.5f);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.58f * ca));
            nvgStrokeWidth(vg, 1.5f);
            nvgStroke(vg);
        } else {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx + 0.5f, fy + 0.5f, fw - 1.0f, fh - 1.0f, cr);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.18f * ca));
            nvgStrokeWidth(vg, 1.0f);
            nvgStroke(vg);
        }

        if (num_ws > 1 && !mc->is_dragging_ws && (is_ws_hover || mc->hovered_ws_close == i)) {
            float bx = fx + 12.0f, by = fy + 12.0f, br = 9.0f;
            bool ch = (mc->hovered_ws_close == i);
            nvgBeginPath(vg);
            nvgCircle(vg, bx, by + 1.0f, br);
            nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.30f * ca));
            nvgFill(vg);

            nvgBeginPath(vg);
            nvgCircle(vg, bx, by, br);
            nvgFillColor(vg, ch ? nvgRGBAf(0.95f, 0.24f, 0.20f, 0.98f * ca) : nvgRGBAf(0.12f, 0.14f, 0.18f, 0.88f * ca));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (ch ? 0.65f : 0.38f) * ca));
            nvgStrokeWidth(vg, 1.0f);
            nvgStroke(vg);
            float carm = 3.2f;
            nvgBeginPath(vg);
            nvgMoveTo(vg, bx - carm, by - carm); nvgLineTo(vg, bx + carm, by + carm);
            nvgMoveTo(vg, bx + carm, by - carm); nvgLineTo(vg, bx - carm, by + carm);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, ca));
            nvgStrokeWidth(vg, 1.5f);
            nvgLineCap(vg, NVG_ROUND);
            nvgStroke(vg);
        }

        nvgRestore(vg);
    }

    // Integrated Plus (+) glass card button inside the floating spaces tray
    float psz = (float)bar->plus_sz;
    float pcx = (float)plus_cx;
    float pcy = (float)bar->plus_cy;
    float px = pcx - psz * 0.5f;
    float py = pcy - psz * 0.5f;
    float pr = 12.0f;

    nvgBeginPath(vg);
    nvgRoundedRect(vg, px, py, psz, psz, pr);
    if (mc->hovered_plus) {
        nvgFillColor(vg, nvgRGBAf(ar * 0.45f + 0.14f, ag * 0.45f + 0.14f, ab * 0.45f + 0.16f, 0.55f * alpha));
    } else {
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.08f : 0.14f) * alpha));
    }
    nvgFill(vg);
    nvgStrokeColor(vg, mc->hovered_plus
                       ? nvgRGBAf(ar + (1.0f - ar) * 0.35f, ag + (1.0f - ag) * 0.35f, ab + (1.0f - ab) * 0.35f, 0.75f * alpha)
                       : nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.18f : 0.28f) * alpha));
    nvgStrokeWidth(vg, mc->hovered_plus ? 1.4f : 1.0f);
    nvgStroke(vg);

    float arm = 6.5f;
    nvgBeginPath(vg);
    nvgMoveTo(vg, pcx - arm, pcy);
    nvgLineTo(vg, pcx + arm, pcy);
    nvgMoveTo(vg, pcx, pcy - arm);
    nvgLineTo(vg, pcx, pcy + arm);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (mc->hovered_plus ? 0.98f : 0.78f) * alpha));
    nvgStrokeWidth(vg, 1.9f);
    nvgLineCap(vg, NVG_ROUND);
    nvgStroke(vg);

    nvgRestore(vg);
}

void mission_control_render(aurade_mission_control_t *mc) {
    if (!mc) return;
    mc->needs_render = false;

    double p = mc->progress;
    if (p <= 0.0) {
        if (mc->scene_buffer) {
            wlr_scene_node_set_enabled(&mc->scene_buffer->node, false);
        }
        if (mc->spaces_blur) wlr_scene_node_set_enabled(&mc->spaces_blur->node, false);
        if (mc->empty_blur) wlr_scene_node_set_enabled(&mc->empty_blur->node, false);
        return;
    }
    if (p > 1.0) p = 1.0;

    if (nvg_renderer_available() && mc->scene_buffer) {
        int sw = mc->screen_width > 0 ? mc->screen_width : 1920;
        int sh = mc->screen_height > 0 ? mc->screen_height : 1080;
        if (!mc->nvg_buf) {
            mc->nvg_buf = nvg_buffer_create(sw, sh);
        } else if (mc->nvg_buf->width != sw || mc->nvg_buf->height != sh) {
            nvg_buffer_resize(mc->nvg_buf, sw, sh);
        }
        /* Refresh window thumbnails BEFORE the NanoVG frame: reading pixels from
         * wlr textures (and freeing replaced images) touches the EGL/GL state and
         * must never happen in the middle of a frame (caused flicker/black thumbs). */
        {
            aurade_view_t *tv;
            wl_list_for_each(tv, &mc->server->views, link) {
                if (!tv->minimized) mc_get_view_thumb(tv);
            }
        }
        NVGcontext *vg = mc->nvg_buf ? nvg_buffer_begin(mc->nvg_buf) : NULL;
        if (vg) {
            float pf = (float)p;
            mc_theme_t theme = mc_get_theme(mc);

            glass_element_t gwo = mc->server ? mc->server->config.glass_workspace_overview : (glass_element_t){ 0.85, 1.0, false };
            if (gwo.blur <= 0.01) {
                nvgBeginPath(vg);
                nvgRect(vg, 0.0f, 0.0f, (float)sw, (float)sh);
                nvgFillColor(vg, nvgRGBAf(0.03f, 0.04f, 0.07f, (float)gwo.opacity * pf));
                nvgFill(vg);
            }

            // Atmospheric radial vignette for depth & separation over wallpapers
            float vig_r = fmaxf((float)sw, (float)sh) * 0.72f;
            NVGpaint vig = nvgRadialGradient(vg, (float)sw * 0.5f, (float)sh * 0.48f,
                                             vig_r * 0.25f, vig_r,
                                             nvgRGBAf(0.01f, 0.02f, 0.04f, 0.06f * pf),
                                             nvgRGBAf(0.01f, 0.01f, 0.03f, 0.36f * pf));
            nvgBeginPath(vg);
            nvgRect(vg, 0.0f, 0.0f, (float)sw, (float)sh);
            nvgFillPaint(vg, vig);
            nvgFill(vg);

            float ar = (float)theme.accent.r;
            float ag = (float)theme.accent.g;
            float ab = (float)theme.accent.b;

            double ep = mc_ease_out_cubic(p);

            // Drag placeholder slot
            if (mc->is_dragging && mc->dragged_view) {
                for (int i = 0; i < mc->slot_count; i++) {
                    if (mc->slots[i].view == mc->dragged_view) {
                        int rx = 0, ry = 0, rw = 0, rh = 0;
                        double sc = 1.0;
                        mc_slot_current_rect(mc, i, ep, NULL, &rx, &ry, &rw, &rh, &sc);
                        float rad = (float)fmax(4.0, round(8.0 * sc));
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, (float)rx, (float)ry, (float)rw, (float)rh, rad);
                        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.05f * pf));
                        nvgFill(vg);
                        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.24f * pf));
                        nvgStrokeWidth(vg, 1.5f);
                        nvgStroke(vg);
                        break;
                    }
                }
            }

            // Spaces bar at top (direct GPU NanoVG)
            mc_bar_geom_t bar;
            mc_compute_bar_geom(mc, &bar, p);
            nvg_mc_draw_spaces_bar(vg, mc, &bar, pf);
            mc->spaces_bar_dirty = false;

            // Window frames, close buttons, app icons, and title labels
            for (int i = 0; i < mc->slot_count; i++) {
                aurade_view_t *view = mc->slots[i].view;
                if (!view) continue;
                if (mc->is_dragging && mc->dragged_view == view) continue;
                if (mc->drop_anim.active && mc->drop_anim.view == view) continue;

                int rx = 0, ry = 0, rw = 0, rh = 0;
                mc_slot_current_rect(mc, i, ep, NULL, &rx, &ry, &rw, &rh, NULL);
                if (rx + rw < -40 || rx > mc->screen_width + 40) continue;

                float cx = (float)rx, cy = (float)ry, cw = (float)rw, ch = (float)rh;
                double slot_alpha_d = p;
                if (mc->slots[i].is_closing) {
                    double ct = mc_ease_out_cubic(fmin(1.0, mc->slots[i].close_progress));
                    slot_alpha_d = p * fmax(0.0, 1.0 - ct);
                } else if (mc->slots[i].is_appearing) {
                    double at = mc_ease_out_cubic(fmin(1.0, mc->slots[i].appear_progress));
                    slot_alpha_d = p * at;
                }
                if (slot_alpha_d <= 0.001) continue;
                float slot_alpha = (float)slot_alpha_d;

                bool is_hover = (mc->hovered_view == view && !mc->slots[i].is_closing);
                bool is_focused = (mc->hovered_view == NULL && mc->server && mc->server->focused_view == view && !mc->slots[i].is_closing);

                // Soft elevation shadow behind each window preview
                nvg_draw_drop_shadow(vg, cx, cy, cw, ch, 8.0f,
                                     is_hover ? 22.0f : 14.0f,
                                     (is_hover ? 0.38f : 0.24f) * slot_alpha);

                if (is_hover || is_focused) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, cx - 2.0f, cy - 2.0f, cw + 4.0f, ch + 4.0f, 10.0f);
                    nvgStrokeColor(vg, nvgRGBAf(ar, ag, ab, (is_hover ? 0.30f : 0.18f) * slot_alpha));
                    nvgStrokeWidth(vg, is_hover ? 5.0f : 4.0f);
                    nvgStroke(vg);

                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, cx - 0.5f, cy - 0.5f, cw + 1.0f, ch + 1.0f, 8.5f);
                    nvgStrokeColor(vg, nvgRGBAf(ar, ag, ab, (is_hover ? 0.96f : 0.78f) * slot_alpha));
                    nvgStrokeWidth(vg, is_hover ? 2.4f : 1.8f);
                    nvgStroke(vg);
                } else {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, cx + 0.5f, cy + 0.5f, cw - 1.0f, ch - 1.0f, 8.0f);
                    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.22f * slot_alpha));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);
                }

                if (is_hover) {
                    float btn_x = cx + 16.0f;
                    float btn_y = cy + 16.0f;
                    float btn_r = 12.0f;
                    bool is_btn_hover = (mc->hovered_close_view == view);

                    nvgBeginPath(vg);
                    nvgCircle(vg, btn_x, btn_y + 1.5f, btn_r);
                    nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.32f * slot_alpha));
                    nvgFill(vg);

                    if (is_btn_hover) {
                        nvgBeginPath(vg);
                        nvgCircle(vg, btn_x, btn_y, btn_r + 3.0f);
                        nvgFillColor(vg, nvgRGBAf(0.95f, 0.26f, 0.21f, 0.35f * slot_alpha));
                        nvgFill(vg);
                    }
                    nvgBeginPath(vg);
                    nvgCircle(vg, btn_x, btn_y, btn_r);
                    nvgFillColor(vg, is_btn_hover
                                     ? nvgRGBAf(0.95f, 0.26f, 0.21f, 0.98f * slot_alpha)
                                     : nvgRGBAf(0.14f, 0.16f, 0.20f, 0.90f * slot_alpha));
                    nvgFill(vg);
                    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (is_btn_hover ? 0.55f : 0.28f) * slot_alpha));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);

                    float arm = 3.8f;
                    nvgBeginPath(vg);
                    nvgMoveTo(vg, btn_x - arm, btn_y - arm);
                    nvgLineTo(vg, btn_x + arm, btn_y + arm);
                    nvgMoveTo(vg, btn_x + arm, btn_y - arm);
                    nvgLineTo(vg, btn_x - arm, btn_y + arm);
                    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (is_btn_hover ? 1.0f : 0.88f) * slot_alpha));
                    nvgStrokeWidth(vg, 1.5f);
                    nvgLineCap(vg, NVG_ROUND);
                    nvgStroke(vg);
                }

                desktop_app_t *app = (mc->slots[i].view && mc->server && mc->server->apps)
                                     ? apps_find(mc->server->apps, mc_view_app_id(mc->slots[i].view))
                                     : NULL;
                const char *display_title = (app && *app->name)
                                            ? app->name : mc->slots[i].display_title;
                if (!display_title || !*display_title) display_title = "Window";

                // App icon badge centered along the bottom edge of the card
                float icon_sz = 54.0f;
                float icon_x = cx + (cw - icon_sz) * 0.5f;
                float icon_y = cy + ch - icon_sz * 0.5f;
                float icon_cx = icon_x + icon_sz * 0.5f;
                float icon_cy = icon_y + icon_sz * 0.5f;

                nvg_draw_drop_shadow(vg, icon_x, icon_y, icon_sz, icon_sz,
                                     icon_sz * 0.24f, 12.0f, 0.42f * slot_alpha);

                int icon_img = (app && app->icon_surface)
                               ? nvg_icon_image_from_aura(vg, app->icon_surface) : 0;
                if (icon_img > 0) {
                    NVGpaint ip = nvgImagePattern(vg, icon_x, icon_y,
                                                  icon_sz, icon_sz, 0.0f, icon_img, slot_alpha);
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, icon_x, icon_y, icon_sz, icon_sz, icon_sz * 0.24f);
                    nvgFillPaint(vg, ip);
                    nvgFill(vg);
                } else {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, icon_x, icon_y, icon_sz, icon_sz, icon_sz * 0.26f);
                    nvgFillColor(vg, nvgRGBAf(ar * 0.7f + 0.1f, ag * 0.7f + 0.1f, ab * 0.7f + 0.12f, 0.94f * slot_alpha));
                    nvgFill(vg);
                    char ch_init = 'A';
                    for (const char *tp = display_title; *tp; tp++) {
                        unsigned char uc = (unsigned char)*tp;
                        if ((uc >= 'A' && uc <= 'Z') || (uc >= 'a' && uc <= 'z') || (uc >= '0' && uc <= '9')) {
                            ch_init = (uc >= 'a' && uc <= 'z') ? (char)(uc - ('a' - 'A')) : (char)uc;
                            break;
                        }
                    }
                    char init[2] = { ch_init, '\0' };
                    nvg_draw_text(vg, init, 22.0f, true, 1.0f, 1.0f, 1.0f, 0.96f * slot_alpha,
                                  icon_cx, icon_cy, true, true);
                }
            }

            int num_ws = mc->server->num_workspaces > 0 ? mc->server->num_workspaces : DEFAULT_WORKSPACES;
            bool empty_blur_used = false;
            float best_empty_dist = 1e9f;
            float best_ex = 0.0f, best_ey = 0.0f, best_ew = 0.0f, best_eh = 0.0f, best_er = 22.0f;
            bool use_lg_empty = mc->server && (mc->server->config.liquid_glass ||
                                               mc->server->config.glass_workspace_overview.liquid_glass ||
                                               mc->server->config.glass_dock.liquid_glass);
            float blur_str_empty = 1.0f;
            if (mc->server) {
                if (mc->server->config.glass_workspace_overview.blur > 0.01)
                    blur_str_empty = (float)mc->server->config.glass_workspace_overview.blur;
                else if (mc->server->config.glass_dock.blur > 0.01)
                    blur_str_empty = (float)mc->server->config.glass_dock.blur;
            }
            bool can_empty_blur = (mc->empty_blur != NULL && pf > 0.02f && (blur_str_empty > 0.01f || use_lg_empty));

            for (int ws = 0; ws < num_ws; ws++) {
                bool has_slots = false;
                for (int i = 0; i < mc->slot_count; i++) {
                    if (mc->slots[i].workspace == ws) {
                        has_slots = true;
                        break;
                    }
                }
                if (has_slots) continue;

                float ea = (ws >= 0 && ws < MAX_WORKSPACES) ? (float)mc_ease_out_cubic(mc->empty_alpha[ws]) : 1.0f;
                if (ea <= 0.005f) continue;
                float epf = pf * ea;

                float ws_cx = (float)(mc->screen_width * 0.5 +
                                      (double)(ws - mc->server->current_workspace) * mc->screen_width +
                                      mc->ws_slide_offset);
                float card_w = 284.0f;
                float card_h = 94.0f;
                float card_x = ws_cx - card_w * 0.5f;
                float card_y = (sh - card_h) * 0.5f + 24.0f + (1.0f - ea) * 14.0f;
                float card_r = 22.0f;
                if (card_x + card_w < -20.0f || card_x > sw + 20.0f) continue;

                float dist_c = fabsf(ws_cx - (float)sw * 0.5f);
                if (can_empty_blur && dist_c < best_empty_dist) {
                    best_empty_dist = dist_c;
                    best_ex = card_x; best_ey = card_y;
                    best_ew = card_w; best_eh = card_h;
                    best_er = card_r;
                    empty_blur_used = true;
                }

                float card_fill_alpha = can_empty_blur
                    ? (theme.dark ? 0.24f : 0.42f)
                    : 0.78f;
                nvg_draw_drop_shadow(vg, card_x, card_y, card_w, card_h, card_r, 22.0f, 0.36f * epf);
                nvg_draw_glass_panel(vg, card_x, card_y, card_w, card_h, card_r,
                                     theme.dark ? 0.12f : 0.94f,
                                     theme.dark ? 0.13f : 0.95f,
                                     theme.dark ? 0.18f : 0.98f,
                                     card_fill_alpha * epf);
                nvg_draw_refractive_glass_rim(vg, card_x, card_y, card_w, card_h, card_r,
                                              (theme.dark ? 0.55f : 0.75f) * epf);

                // Minimalist layered windows glyph tinted with accent color
                float gx = ws_cx;
                float gy = card_y + 27.0f;
                nvgBeginPath(vg);
                nvgRoundedRect(vg, gx - 11.0f, gy - 8.0f, 16.0f, 12.0f, 3.0f);
                nvgFillColor(vg, nvgRGBAf(ar, ag, ab, 0.28f * epf));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(ar + (1.0f - ar) * 0.25f,
                                            ag + (1.0f - ag) * 0.25f,
                                            ab + (1.0f - ab) * 0.25f, 0.85f * epf));
                nvgStrokeWidth(vg, 1.3f);
                nvgStroke(vg);

                nvgBeginPath(vg);
                nvgRoundedRect(vg, gx - 4.0f, gy - 2.0f, 16.0f, 12.0f, 3.0f);
                nvgFillColor(vg, theme.dark
                                 ? nvgRGBAf(0.16f, 0.18f, 0.24f, 0.92f * epf)
                                 : nvgRGBAf(0.96f, 0.97f, 0.99f, 0.94f * epf));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf((float)theme.text.r, (float)theme.text.g, (float)theme.text.b, 0.75f * epf));
                nvgStrokeWidth(vg, 1.3f);
                nvgStroke(vg);

                nvg_draw_text(vg, "No Windows Open", 14.5f, true,
                              (float)theme.text.r, (float)theme.text.g, (float)theme.text.b, 0.94f * epf,
                              ws_cx, card_y + 54.0f, true, true);
                nvg_draw_text(vg, "Click anywhere to return to Desktop", 11.5f, false,
                              (float)theme.text_dim.r, (float)theme.text_dim.g, (float)theme.text_dim.b,
                              (float)theme.text_dim.a * epf,
                              ws_cx, card_y + 74.0f, true, true);
            }

            if (mc->empty_blur) {
                if (empty_blur_used) {
                    wlr_scene_node_place_below(&mc->empty_blur->node, &mc->scene_buffer->node);
                    wlr_scene_node_set_position(&mc->empty_blur->node, (int)roundf(best_ex), (int)roundf(best_ey));
                    wlr_scene_blur_set_size(mc->empty_blur, (int)roundf(best_ew), (int)roundf(best_eh));
                    wlr_scene_blur_set_corner_radius(mc->empty_blur, (int)roundf(best_er));
                    wlr_scene_blur_set_liquid_glass(mc->empty_blur, use_lg_empty);
                    wlr_scene_blur_set_strength(mc->empty_blur, blur_str_empty * pf);
                    wlr_scene_node_set_enabled(&mc->empty_blur->node, true);
                } else {
                    wlr_scene_node_set_enabled(&mc->empty_blur->node, false);
                }
            }

            nvg_buffer_end(mc->nvg_buf, mc->scene_buffer);
            return;
        }
    }

}

void mission_control_destroy(aurade_mission_control_t *mc) {
    if (!mc) return;
    if (mc->nvg_buf) {
        nvg_buffer_destroy(mc->nvg_buf);
        mc->nvg_buf = NULL;
    }
    free(mc);
}
