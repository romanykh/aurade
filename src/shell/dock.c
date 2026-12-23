#include <stdio.h>
#include "dock.h"
#include "topbar.h"
#include "launchpad.h"
#include "mission_control.h"
#include "music_pill.h"
#include "wallpaper.h"
#include "control_center.h"
#include "../util/apps.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <time.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define DOCK_FONT "Inter"
#define DOCK_PAD 10.0
static inline double dock_get_gap(const aurade_dock_t *dock) {
    if (dock && dock->server && dock->server->styles) {
        const style_rule_t *sr = styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL);
        if (sr && sr->has_gap && sr->gap >= 0.0f && sr->gap <= 48.0f) {
            return (double)sr->gap;
        }
    }
    return 8.0;
}
#define DOCK_GAP dock_get_gap(dock)
#define DOCK_BOTTOM_MARGIN 12.0

// How close to the bottom edge the pointer must be for the hidden dock to
// slide back in, and how long it waits before sliding away again.
#define DOCK_REVEAL_EDGE 1.5
#define DOCK_HIDE_DELAY_MS 320
#define DOCK_ANIM_TAU 0.055

static uint64_t dock_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static inline bool dock_is_plank(aurade_dock_t *dock) {
    if (!dock || !dock->server) return false;
    const char *t = dock->server->config.dock_theme;
    return (strcmp(t, DOCK_THEME_PLANK) == 0 || strcmp(t, "matte") == 0);
}

static inline bool dock_is_3d(aurade_dock_t *dock) {
    if (!dock || !dock->server) return false;
    return (strcmp(dock->server->config.dock_theme, DOCK_THEME_TABLE_3D) == 0);
}

dock_pos_t dock_effective_pos(const aurade_dock_t *dock) {
    if (!dock || !dock->server) return DOCK_POS_ENUM_BOTTOM;
    const style_rule_t *sr = styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL);
    if (sr && sr->has_position) {
        if (sr->position == STYLE_POS_LEFT)   return DOCK_POS_ENUM_LEFT;
        if (sr->position == STYLE_POS_RIGHT)  return DOCK_POS_ENUM_RIGHT;
        if (sr->position == STYLE_POS_BOTTOM) return DOCK_POS_ENUM_BOTTOM;
    }
    const char *p = dock->server->config.dock_position;
    if (p && strcasecmp(p, DOCK_POS_LEFT) == 0)  return DOCK_POS_ENUM_LEFT;
    if (p && strcasecmp(p, DOCK_POS_RIGHT) == 0) return DOCK_POS_ENUM_RIGHT;
    return DOCK_POS_ENUM_BOTTOM;
}

static inline bool dock_is_vertical(const aurade_dock_t *dock) {
    dock_pos_t pos = dock_effective_pos(dock);
    return (pos == DOCK_POS_ENUM_LEFT || pos == DOCK_POS_ENUM_RIGHT);
}

static inline bool dock_magnification_enabled(const aurade_dock_t *dock) {
    if (!dock || !dock->server) return false;
    const style_rule_t *sr = styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL);
    if (sr && sr->has_zoom) return sr->zoom_enabled;
    return dock->server->config.dock_magnification;
}

static inline bool dock_near_reveal_edge(const aurade_dock_t *dock, double mx, double my) {
    if (!dock) return false;
    dock_pos_t pos = dock_effective_pos(dock);
    if (pos == DOCK_POS_ENUM_LEFT)  return mx <= DOCK_REVEAL_EDGE;
    if (pos == DOCK_POS_ENUM_RIGHT) return mx >= dock->screen_width - DOCK_REVEAL_EDGE;
    return my >= dock->screen_height - DOCK_REVEAL_EDGE;
}

bool dock_uses_pill_blur(aurade_dock_t *dock) {
    if (!dock) return false;
    const style_rule_t *sr = dock->server ? styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL) : NULL;
    bool css_override = sr && ((sr->has_width && sr->width_percent && sr->width >= 99.0f) || sr->has_bg || sr->has_bg_grad);
    if (css_override) return true;
    if (dock_is_3d(dock) && !dock_is_vertical(dock)) return true; // 3D bottom dock uses hardware GPU mirror reflection
    return !dock_is_3d(dock) && !dock_is_plank(dock);
}

/* Distance the dock travels between "fully visible" and "fully hidden": just
 * enough for the pill to clear its screen edge. */
static double dock_slide_distance(aurade_dock_t *dock) {
    if (!dock->autohide && !dock->intellihide) return 0.0;
    if (dock_is_vertical(dock)) {
        double slide = dock->pill_width + DOCK_BOTTOM_MARGIN;
        return slide > 1.0 ? slide : 1.0;
    }
    bool is_3d = dock_is_3d(dock);
    bool is_plank = dock_is_plank(dock);
    double margin = (is_3d || is_plank) ? 0.0 : DOCK_BOTTOM_MARGIN;
    double slide = dock->pill_height + margin;
    return slide > 1.0 ? slide : 1.0;
}

/* Screen-space top of the pill, accounting for the slide offset. */
static double dock_pill_top(aurade_dock_t *dock) {
    if (dock_is_vertical(dock)) return dock->pill_y;
    return dock->pill_y + dock->hide_progress * dock_slide_distance(dock);
}

/* Screen-space left of the pill, accounting for horizontal slide offset. */
static double dock_pill_left(aurade_dock_t *dock) {
    dock_pos_t pos = dock_effective_pos(dock);
    if (pos == DOCK_POS_ENUM_LEFT)  return dock->pill_x - dock->hide_progress * dock_slide_distance(dock);
    if (pos == DOCK_POS_ENUM_RIGHT) return dock->pill_x + dock->hide_progress * dock_slide_distance(dock);
    return dock->pill_x;
}

/* Extra space outside the pill occupied by magnified icons and the tooltip. */
static double dock_headroom(aurade_dock_t *dock) {
    if (!dock_magnification_enabled(dock)) return 0.0;
    double max_scale = dock->server->config.dock_max_scale;
    if (max_scale < 1.0) max_scale = 1.0;
    double base = dock->base_icon_size > 0 ? dock->base_icon_size : 52.0;
    return base * (max_scale - 1.0) + 12.0;
}

/* Bottom edge of the icons (icons are square and sit on this baseline). */
static double dock_icon_bottom(aurade_dock_t *dock) {
    if (dock_is_3d(dock)) {
        return dock_pill_top(dock) + dock->pill_height - 16.0;
    }
    if (dock_is_plank(dock)) {
        double bar_h = 10.0;
        return dock_pill_top(dock) + dock->pill_height - bar_h + 1.0;
    }
    return dock_pill_top(dock) + dock->pill_height - 10.0;
}

/* Whether the point is over something the dock actually paints: the pill or
 * one of the icons (which may be magnified above the pill). Everything else in
 * the oversized scene buffer is transparent and must not capture input. */
bool dock_pointer_owns(aurade_dock_t *dock, double x, double y) {
    if (!dock || !dock->enabled) return false;

    if (dock->menu_open) {
        if (x >= dock->menu_x && x <= dock->menu_x + dock->menu_w &&
            y >= dock->menu_y && y <= dock->menu_y + dock->menu_h) {
            return true;
        }
    }

    if (dock->mc_progress > 0.05) return false;
    if (dock->hide_progress > 0.8 || (dock->hide_target && dock->hide_progress > 0.05)) return false;

    double left = dock_pill_left(dock);
    double top = dock_pill_top(dock);
    if (x >= left && x <= left + dock->pill_width &&
        y >= top && y <= top + dock->pill_height) {
        return true;
    }

    if (dock_is_vertical(dock)) {
        if (y < dock->pill_y || y > dock->pill_y + dock->pill_height) return false;
        for (int i = 0; i < dock->item_count; i++) {
            double half = dock->items[i].width / 2.0;
            if (half <= 0.0) continue;
            if (fabs(x - dock->items[i].center_x) <= half + 2.0 &&
                fabs(y - dock->items[i].center_y) <= half + 2.0) {
                return true;
            }
        }
        return false;
    }

    double icon_bottom = dock_icon_bottom(dock);
    for (int i = 0; i < dock->item_count; i++) {
        double half = dock->items[i].width / 2.0;
        if (half <= 0.0) continue;
        if (fabs(x - dock->items[i].center_x) <= half + 1.0 &&
            y <= icon_bottom + 4.0 &&
            y >= icon_bottom - dock->items[i].width - 2.0) {
            return true;
        }
    }
    return false;
}

int dock_reserved_bottom(const aurade_dock_t *dock) {
    if (!dock || !dock->server) return 0;
    const aurade_config_t *cfg = &dock->server->config;
    if (!cfg->dock_enabled || cfg->dock_autohide || cfg->dock_intellihide) return 0;
    if (dock_effective_pos(dock) != DOCK_POS_ENUM_BOTTOM) return 0;
    double mb = 0.0;
    const style_rule_t *sr = styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL);
    if (sr && sr->has_margin_bottom) mb = (double)sr->margin_bottom;
    if (dock->pill_height > 0.0 && dock->screen_height > 0) {
        int res = (int)ceil((double)dock->screen_height - (dock->pill_y - mb));
        if (res > 0) return res;
    }
    int base = cfg->dock_icon_size > 0 ? cfg->dock_icon_size : 52;
    return base + 22 + (int)lround(mb);
}

int dock_reserved_left(const aurade_dock_t *dock) {
    if (!dock || !dock->server) return 0;
    const aurade_config_t *cfg = &dock->server->config;
    if (!cfg->dock_enabled || cfg->dock_autohide || cfg->dock_intellihide) return 0;
    if (dock_effective_pos(dock) != DOCK_POS_ENUM_LEFT) return 0;
    double ml = 0.0;
    const style_rule_t *sr = styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL);
    if (sr && sr->has_margin_left) ml = (double)sr->margin_left;
    if (dock->pill_width > 0.0) {
        int res = (int)ceil(dock->pill_x + dock->pill_width + 6.0);
        if (res > 0) return res;
    }
    int base = cfg->dock_icon_size > 0 ? cfg->dock_icon_size : 52;
    return base + 24 + (int)lround(ml);
}

int dock_reserved_right(const aurade_dock_t *dock) {
    if (!dock || !dock->server) return 0;
    const aurade_config_t *cfg = &dock->server->config;
    if (!cfg->dock_enabled || cfg->dock_autohide || cfg->dock_intellihide) return 0;
    if (dock_effective_pos(dock) != DOCK_POS_ENUM_RIGHT) return 0;
    double mr = 0.0;
    const style_rule_t *sr = styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL);
    if (sr && sr->has_margin_right) mr = (double)sr->margin_right;
    if (dock->pill_width > 0.0 && dock->screen_width > 0) {
        int res = (int)ceil((double)dock->screen_width - dock->pill_x + 6.0);
        if (res > 0) return res;
    }
    int base = cfg->dock_icon_size > 0 ? cfg->dock_icon_size : 52;
    return base + 24 + (int)lround(mr);
}

void dock_apply_slide(aurade_dock_t *dock) {
    if (!dock || !dock->scene_buffer) return;
    double eff_hide = fmax(dock->hide_progress, dock->mc_progress);
    double offset = eff_hide * dock_slide_distance(dock);
    const style_rule_t *sr_dock = dock->server ? styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL) : NULL;
    dock_pos_t pos = dock_effective_pos(dock);

    int x = 0, y = 0;
    if (pos == DOCK_POS_ENUM_LEFT) {
        x = (int)lround(-offset);
        y = 0;
    } else if (pos == DOCK_POS_ENUM_RIGHT) {
        x = (int)lround(dock->screen_width - dock->buffer_width + offset);
        y = 0;
    } else {
        double extra_mb = (sr_dock && sr_dock->has_margin_bottom) ? (double)sr_dock->margin_bottom : 0.0;
        x = 0;
        y = (int)lround(dock->screen_height - dock->buffer_height + offset - extra_mb);
    }
    wlr_scene_node_set_position(&dock->scene_buffer->node, x, y);
    float mc_alpha = (float)fmax(0.0, fmin(1.0, 1.0 - dock->mc_progress));
    wlr_scene_buffer_set_opacity(dock->scene_buffer, mc_alpha);
    // A hidden or disabled dock must not take part in scene hit-testing.
    bool visible = dock->enabled && eff_hide < 0.999 && mc_alpha > 0.005f;
    wlr_scene_node_set_enabled(&dock->scene_buffer->node, visible);
    if (pos == DOCK_POS_ENUM_BOTTOM && dock->server && dock->server->topbar &&
        topbar_is_merged(dock->server->topbar) && dock->server->topbar->scene_buffer) {
        aurade_topbar_t *tb = dock->server->topbar;
        int tb_y = (int)lround((double)y + dock->pill_local_y + (dock->pill_height - (double)tb->height) * 0.5);
        wlr_scene_node_set_position(&tb->scene_buffer->node, 0, tb_y);
        wlr_scene_buffer_set_opacity(tb->scene_buffer, mc_alpha);
        wlr_scene_node_set_enabled(&tb->scene_buffer->node, visible && !tb->target_hidden);
    }
    if (dock->blur_node) {
        bool mirror_3d = (pos == DOCK_POS_ENUM_BOTTOM && dock_is_3d(dock) &&
                          !(sr_dock && ((sr_dock->has_width && sr_dock->width_percent && sr_dock->width >= 99.0f) ||
                                        sr_dock->has_bg || sr_dock->has_bg_grad)));
        int bx = (pos == DOCK_POS_ENUM_BOTTOM) ? (int)round(dock->pill_x) : (x + (int)round(dock->pill_local_x));
        int by = mirror_3d ? (y + (int)round(dock->pill_local_y + dock->pill_height - 26.0))
                           : (y + (int)round(dock->pill_local_y));
        wlr_scene_node_set_position(&dock->blur_node->node, bx, by);
        glass_element_t gd = dock->server ? dock->server->config.glass_dock : (glass_element_t){ 0.85, 1.0, true };
        wlr_scene_blur_set_mirror_reflection(dock->blur_node, mirror_3d);
        wlr_scene_blur_set_liquid_glass(dock->blur_node, mirror_3d ? false : gd.liquid_glass);
        bool dock_glass = (gd.blur > 0.01 || gd.liquid_glass || mirror_3d);
        wlr_scene_blur_set_strength(dock->blur_node, (float)gd.blur);
        wlr_scene_blur_set_alpha(dock->blur_node, mc_alpha);
        wlr_scene_node_set_enabled(&dock->blur_node->node,
                                   visible &&
                                   dock_uses_pill_blur(dock) &&
                                   dock_glass &&
                                   (mirror_3d || gd.opacity > 0.05));
    }
}

static bool dock_has_maximized_on_ws(const aurade_dock_t *dock) {
    if (!dock || !dock->server) return false;
    aurade_view_t *v;
    wl_list_for_each(v, &dock->server->views, link) {
        if (v->minimized || v->workspace != dock->server->current_workspace) continue;
        if (v->maximized || v->is_tiled) return true;
    }
    return false;
}

bool dock_is_sliding(const aurade_dock_t *dock) {
    if (!dock) return false;
    if (dock->server && dock->server->styles) {
        const style_rule_t *sr_act = styles_get(dock->server->styles, "dock", STYLE_STATE_ACTIVE);
        if (sr_act && sr_act->has_border_radius) {
            double ctarget = dock_has_maximized_on_ws(dock) ? 1.0 : 0.0;
            if (fabs(ctarget - dock->max_corner_anim) >= 0.002) return true;
        }
    }
    if (!dock->autohide && !dock->intellihide) return false;
    if (dock->hide_target && dock->hide_at_ms != 0) return false;
    double target = dock->hide_target ? 1.0 : 0.0;
    return fabs(target - dock->hide_progress) >= 0.0005;
}

void dock_tick_slide(aurade_dock_t *dock, double dt) {
    if (!dock) return;
    if (dt < 0.001) dt = 0.001;
    if (dt > 0.05) dt = 0.05;

    if (dock->server && dock->server->styles) {
        const style_rule_t *sr_act = styles_get(dock->server->styles, "dock", STYLE_STATE_ACTIVE);
        if (sr_act && sr_act->has_border_radius) {
            double ctarget = dock_has_maximized_on_ws(dock) ? 1.0 : 0.0;
            if (fabs(ctarget - dock->max_corner_anim) >= 0.002) {
                double step = dt / 0.20;
                if (ctarget > dock->max_corner_anim) {
                    dock->max_corner_anim += step;
                    if (dock->max_corner_anim > 1.0) dock->max_corner_anim = 1.0;
                } else {
                    dock->max_corner_anim -= step;
                    if (dock->max_corner_anim < 0.0) dock->max_corner_anim = 0.0;
                }
                dock_render(dock);
            }
        }
    }

    if (!dock->autohide && !dock->intellihide) return;
    if (dock->hide_target && dock->hide_at_ms != 0) return;

    double target = dock->hide_target ? 1.0 : 0.0;
    if (fabs(target - dock->hide_progress) < 0.0005) {
        if (dock->hide_progress != target) {
            dock->hide_progress = target;
            dock_apply_slide(dock);
        }
        return;
    }

    double k = 1.0 - exp(-dt / DOCK_ANIM_TAU);
    dock->hide_progress += (target - dock->hide_progress) * k;
    if (fabs(target - dock->hide_progress) < 0.003) {
        dock->hide_progress = target;
    }
    dock_apply_slide(dock);
}

static int dock_anim_tick(void *data) {
    aurade_dock_t *dock = data;
    if (!dock) return 0;
    uint64_t now = dock_now_ms();

    if (dock->hide_target && dock->hide_at_ms) {
        if (now < dock->hide_at_ms) {
            int delay = (int)(dock->hide_at_ms - now);
            if (delay < 16) delay = 16;
            if (dock->anim_timer) wl_event_source_timer_update(dock->anim_timer, delay);
            return 0;
        }
        dock->hide_at_ms = 0;   // grace period over: start sliding away
    }

    if (dock->anim_timer) {
        wl_event_source_timer_update(dock->anim_timer, 0);
    }

    if (dock->server) {
        schedule_all_outputs(dock->server);
    }
    return 0;
}

static void dock_arm_animation(aurade_dock_t *dock) {
    if (!dock || !dock->server || !dock->server->wl_display) return;
    if (!dock->anim_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(dock->server->wl_display);
        dock->anim_timer = wl_event_loop_add_timer(loop, dock_anim_tick, dock);
    }
    if (dock->hide_target && dock->hide_at_ms) {
        uint64_t now = dock_now_ms();
        int delay = (dock->hide_at_ms > now) ? (int)(dock->hide_at_ms - now) : 16;
        if (delay < 16) delay = 16;
        wl_event_source_timer_update(dock->anim_timer, delay);
    } else {
        if (dock->anim_timer) wl_event_source_timer_update(dock->anim_timer, 0);
    }
    schedule_all_outputs(dock->server);
}

static void dock_request_visible(aurade_dock_t *dock, bool visible) {
    if (dock->server && dock->server->launchpad &&
        (dock->server->launchpad->active || dock->server->gesture_mode == GESTURE_MODE_LAUNCHPAD)) {
        visible = true;
    } else if (!dock->autohide && !dock->intellihide) {
        visible = true;
    }

    if (visible) {
        if (dock->hide_target || dock->hide_at_ms != 0) {
            dock->hide_target = false;
            dock->hide_at_ms = 0;
            if (dock->anim_timer) {
                wl_event_source_timer_update(dock->anim_timer, 0);
            }
            if (dock->hide_progress > 0.0005) {
                if (dock->server) schedule_all_outputs(dock->server);
            }
        }
    } else {
        if (!dock->hide_target) {
            dock->hide_target = true;
            dock->hide_at_ms = dock_now_ms() + DOCK_HIDE_DELAY_MS;
            dock_arm_animation(dock);
        }
    }
}

bool dock_intersects_window(aurade_dock_t *dock) {
    if (!dock || !dock->server) return false;
    aurade_server_t *server = dock->server;

    double pill_x = dock->pill_x;
    double pill_y = dock->pill_y;
    double pill_w = dock->pill_width;
    double pill_h = dock->pill_height;
    if (pill_w <= 0.0 || pill_h <= 0.0) {
        int base = server->config.dock_icon_size > 0 ? server->config.dock_icon_size : 52;
        pill_h = base + 18.0;
        pill_w = (dock->item_count > 0 ? dock->item_count : 5) * (base + 8.0) + 20.0;
        pill_x = (dock->screen_width - pill_w) / 2.0;
        pill_y = dock->screen_height - pill_h - DOCK_BOTTOM_MARGIN;
    }

    double dock_left = pill_x - 6.0;
    double dock_right = pill_x + pill_w + 6.0;
    double dock_top = pill_y - 6.0;
    double dock_bottom = dock_is_vertical(dock) ? (pill_y + pill_h + 6.0) : (double)dock->screen_height;

    aurade_view_t *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->xdg_toplevel) {
            if (!view->xdg_toplevel->base || !view->xdg_toplevel->base->surface ||
                !view->xdg_toplevel->base->surface->mapped) continue;
        } else if (view->xwayland_surface) {
            if (!view->xwayland_surface->surface ||
                !view->xwayland_surface->surface->mapped) continue;
        } else {
            continue;
        }
        if (!view->scene_tree || !view->scene_tree->node.enabled) continue;
        if (view->minimized) continue;
        if (view->workspace != server->current_workspace) continue;
        if (view->width <= 0 || view->height <= 0) continue;

        double v_left = view->x;
        double v_right = view->x + view->width;
        double v_top = view->y;
        double v_bottom = view->y + view->height;

        if (v_right > dock_left && v_left < dock_right &&
            v_bottom > dock_top && v_top < dock_bottom) {
            return true;
        }
    }
    return false;
}

void dock_update_visibility(aurade_dock_t *dock) {
    if (!dock || !dock->enabled) return;

    bool mc_open = (dock->mc_progress > 0.001) ||
                   (dock->server && dock->server->mission_control &&
                    (dock->server->mission_control->active ||
                     dock->server->gesture_mode == GESTURE_MODE_MISSION_CONTROL));
    if (mc_open) return;

    if (dock->server && dock->server->launchpad &&
        (dock->server->launchpad->active || dock->server->gesture_mode == GESTURE_MODE_LAUNCHPAD)) {
        dock_request_visible(dock, true);
        return;
    }

    if (dock->server) {
        aurade_view_t *v;
        wl_list_for_each(v, &dock->server->views, link) {
            if (v->workspace == dock->server->current_workspace &&
                !v->minimized && v->fullscreen &&
                v->scene_tree && v->scene_tree->node.enabled) {
                dock_request_visible(dock, false);
                return;
            }
        }
    }

    bool over = !dock->hide_target && dock->mouse_over_dock;

    if (dock->autohide) {
        bool near_edge = dock_near_reveal_edge(dock, dock->mouse_x, dock->mouse_y);
        dock_request_visible(dock, near_edge || over);
    } else if (dock->intellihide) {
        bool overlaps = dock_intersects_window(dock);
        if (overlaps) {
            bool dragging = (dock->server && (dock->server->cursor_mode == CURSOR_MOVE ||
                                              dock->server->cursor_mode == CURSOR_RESIZE));
            bool near_edge = !dragging && dock_near_reveal_edge(dock, dock->mouse_x, dock->mouse_y);
            dock_request_visible(dock, near_edge || (over && !dragging));
        } else {
            dock_request_visible(dock, true);
        }
    } else {
        dock_request_visible(dock, true);
    }
}

void dock_set_mc_progress(aurade_dock_t *dock, double progress) {
    if (!dock) return;
    if (progress < 0.0) progress = 0.0;
    if (progress > 1.0) progress = 1.0;

    double prev = dock->mc_progress;
    dock->mc_progress = progress;

    if (progress > 0.001) {
        if (dock->menu_open) {
            dock_close_context_menu(dock);
        }
        if (dock->mouse_over_dock || dock->hovered_index >= 0 ||
            dock->is_dragging || dock->drag_candidate_index >= 0 ||
            dock->ext_drag_active || dock->ext_drag_gap_anim > 0.001) {
            dock->mouse_over_dock = false;
            dock->hovered_index = -1;
            dock->is_dragging = false;
            dock->drag_candidate_index = -1;
            dock->drag_index = -1;
            dock->ext_drag_active = false;
            dock->ext_drag_gap_anim = 0.0;
            dock->needs_render = true;
        }
    } else if (prev > 0.001 && dock->server) {
        bool want_visible = true;
        aurade_view_t *v;
        wl_list_for_each(v, &dock->server->views, link) {
            if (v->workspace == dock->server->current_workspace &&
                !v->minimized && v->fullscreen &&
                v->scene_tree && v->scene_tree->node.enabled) {
                want_visible = false;
                break;
            }
        }
        bool near_edge = dock_near_reveal_edge(dock, dock->mouse_x, dock->mouse_y);
        if (want_visible && dock->autohide) {
            want_visible = near_edge || dock->mouse_over_dock;
        } else if (want_visible && dock->intellihide && dock_intersects_window(dock)) {
            want_visible = near_edge || dock->mouse_over_dock;
        }
        dock->hide_at_ms = 0;
        if (!want_visible) {
            dock->hide_target = true;
            dock->hide_progress = 1.0;
        } else {
            dock->hide_target = false;
        }
    }

    dock_apply_slide(dock);
}

bool dock_contains_point(aurade_dock_t *dock, double x, double y) {
    if (!dock || !dock->enabled) return false;
    dock_pos_t pos = dock_effective_pos(dock);
    if (pos == DOCK_POS_ENUM_LEFT) {
        double right = dock_pill_left(dock) + dock->pill_width + dock_headroom(dock) + 20.0;
        return (x >= 0.0 && x <= right && y >= dock->pill_y - 30.0 && y <= dock->pill_y + dock->pill_height + 30.0);
    }
    if (pos == DOCK_POS_ENUM_RIGHT) {
        double left = dock_pill_left(dock) - dock_headroom(dock) - 20.0;
        return (x >= left && x <= (double)dock->screen_width && y >= dock->pill_y - 30.0 && y <= dock->pill_y + dock->pill_height + 30.0);
    }
    double top = dock_pill_top(dock) - dock_headroom(dock) - 20.0;
    double bottom = (double)dock->screen_height;
    double left = dock->pill_x - 30.0;
    double right = dock->pill_x + dock->pill_width + 30.0;
    return (x >= left && x <= right && y >= top && y <= bottom);
}

void dock_save_pinned(aurade_dock_t *dock) {
    if (!dock || !dock->server) return;
    int count = 0;
    for (int i = 0; i < dock->item_count && count < 24; i++) {
        if (dock->items[i].is_pinned) {
            snprintf(dock->server->config.dock_pinned[count].name,
                     sizeof(dock->server->config.dock_pinned[0].name), "%s", dock->items[i].name);
            snprintf(dock->server->config.dock_pinned[count].exec,
                     sizeof(dock->server->config.dock_pinned[0].exec), "%s", dock->items[i].exec);
            count++;
        }
    }
    dock->server->config.dock_pinned_count = count;
    config_save(&dock->server->config, NULL);
}

static void extract_exec_binary(const char *exec, char *out, size_t out_sz) {
    if (!exec || !*exec || out_sz < 2) return;
    out[0] = '\0';
    const char *cmd_flag = strstr(exec, "--command=");
    if (cmd_flag) {
        cmd_flag += 10;
        size_t len = 0;
        while (cmd_flag[len] && !isspace((unsigned char)cmd_flag[len])) len++;
        if (len > 0 && len < out_sz) {
            strncpy(out, cmd_flag, len);
            out[len] = '\0';
            return;
        }
    }
    while (*exec && isspace((unsigned char)*exec)) exec++;
    const char *end = exec;
    while (*end && !isspace((unsigned char)*end)) end++;
    const char *slash = NULL;
    for (const char *p = exec; p < end; p++) {
        if (*p == '/') slash = p;
    }
    const char *start = slash ? slash + 1 : exec;
    size_t len = end - start;
    if (len >= out_sz) len = out_sz - 1;
    strncpy(out, start, len);
    out[len] = '\0';
}

static bool dock_item_matches_app_fields(const dock_item_t *item, const char *name,
                                         const char *exec, const char *icon_name) {
    if (!item || strcasecmp(item->name, "Launchpad") == 0) return false;

    if (name && *name && strcasecmp(item->name, name) == 0) return true;
    if (item->exec[0] && exec && *exec && strcasecmp(item->exec, exec) == 0) return true;

    if (item->exec[0] && exec && *exec) {
        char bin1[64] = {0}, bin2[64] = {0};
        extract_exec_binary(item->exec, bin1, sizeof(bin1));
        extract_exec_binary(exec, bin2, sizeof(bin2));
        if (bin1[0] && bin2[0] && strcasecmp(bin1, bin2) == 0) return true;
    }

    if (item->icon_name[0] && icon_name && *icon_name &&
        strcasecmp(item->icon_name, icon_name) == 0) {
        return true;
    }

    if (item->name[0] && exec && *exec) {
        char bin[64] = {0};
        extract_exec_binary(exec, bin, sizeof(bin));
        if (bin[0] && strcasecmp(item->name, bin) == 0) return true;
    }

    return false;
}

static int dock_min_pin_index(const aurade_dock_t *dock) {
    if (!dock || dock->item_count <= 0) return 0;
    if (dock->items[0].is_pinned && strcasecmp(dock->items[0].name, "Launchpad") == 0) {
        return 1;
    }
    return 0;
}

static int dock_compute_insert_index(const aurade_dock_t *dock, double x) {
    if (!dock) return 0;
    int pinned_count = 0;
    for (int i = 0; i < dock->item_count; i++) {
        if (dock->items[i].is_pinned) pinned_count++;
    }
    int min_idx = dock_min_pin_index(dock);
    int idx = min_idx;
    for (int i = min_idx; i < pinned_count; i++) {
        double rcx = dock->items[i].rest_center_x > 0.0 ? dock->items[i].rest_center_x : dock->items[i].center_x;
        if (x > rcx) idx = i + 1;
    }
    if (idx < min_idx) idx = min_idx;
    if (idx > pinned_count) idx = pinned_count;
    return idx;
}

void dock_set_external_drag(aurade_dock_t *dock, bool active, double x) {
    if (!dock) return;
    if (active) {
        int idx = dock_compute_insert_index(dock, x);
        dock->mouse_over_dock = false;
        dock->hovered_index = -1;
        if (!dock->ext_drag_active || dock->ext_drag_insert_idx != idx) {
            dock->ext_drag_active = true;
            dock->ext_drag_insert_idx = idx;
            dock->needs_render = true;
            if (dock->server) schedule_all_outputs(dock->server);
        }
    } else if (dock->ext_drag_active) {
        dock->ext_drag_active = false;
        dock->needs_render = true;
        if (dock->server) schedule_all_outputs(dock->server);
    }
}

bool dock_is_app_pinned(aurade_dock_t *dock, const desktop_app_t *app) {
    if (!dock || !app) return false;
    for (int i = 0; i < dock->item_count; i++) {
        if (!dock->items[i].is_pinned) continue;
        if (dock_item_matches_app_fields(&dock->items[i], app->name, app->exec, app->icon_name)) {
            return true;
        }
    }
    return false;
}

bool dock_pin_app_at(aurade_dock_t *dock, const char *name, const char *exec,
                     const char *icon_name, aura_image_t *icon_surface, int insert_index) {
    if (!dock || !name || !*name) return false;

    // Check if already pinned
    for (int i = 0; i < dock->item_count; i++) {
        if (dock->items[i].is_pinned &&
            dock_item_matches_app_fields(&dock->items[i], name, exec, icon_name)) {
            dock->ext_drag_active = false;
            dock->ext_drag_gap_anim = 0.0;
            dock->needs_render = true;
            return true;
        }
    }

    int pinned_count = 0;
    for (int i = 0; i < dock->item_count; i++) {
        if (dock->items[i].is_pinned) pinned_count++;
    }
    int min_idx = dock_min_pin_index(dock);
    int idx = (insert_index >= 0) ? insert_index : (dock->ext_drag_active ? dock->ext_drag_insert_idx : pinned_count);
    if (idx < min_idx) idx = min_idx;
    if (idx > pinned_count) idx = pinned_count;

    // Check if currently present as an unpinned running item
    for (int i = 0; i < dock->item_count; i++) {
        if (!dock->items[i].is_pinned &&
            dock_item_matches_app_fields(&dock->items[i], name, exec, icon_name)) {
            dock_item_t moved = dock->items[i];
            moved.is_pinned = true;
            moved.slot_shift = 0.0;
            if (exec && *exec) snprintf(moved.exec, sizeof(moved.exec), "%s", exec);
            if (icon_name && *icon_name && !moved.icon_name[0]) {
                snprintf(moved.icon_name, sizeof(moved.icon_name), "%s", icon_name);
            }
            if (icon_surface && !moved.icon_surface) {
                moved.icon_surface = aura_image_ref(icon_surface);
            }
            for (int j = i; j > idx; j--) {
                dock->items[j] = dock->items[j - 1];
            }
            dock->items[idx] = moved;

            dock->ext_drag_active = false;
            dock->ext_drag_gap_anim = 0.0;
            for (int k = 0; k < dock->item_count; k++) dock->items[k].slot_shift = 0.0;

            dock_update_running_state(dock);
            dock_render(dock);
            dock_save_pinned(dock);
            if (dock->server && dock->server->launchpad) {
                launchpad_refresh(dock->server->launchpad);
            }
            if (dock->server) schedule_all_outputs(dock->server);
            return true;
        }
    }

    if (dock->item_count >= 24) return false;

    for (int j = dock->item_count; j > idx; j--) {
        dock->items[j] = dock->items[j - 1];
    }
    dock_item_t *item = &dock->items[idx];
    memset(item, 0, sizeof(*item));
    snprintf(item->name, sizeof(item->name), "%s", name);
    if (exec) snprintf(item->exec, sizeof(item->exec), "%s", exec);
    if (icon_name) snprintf(item->icon_name, sizeof(item->icon_name), "%s", icon_name);
    if (icon_surface) {
        item->icon_surface = aura_image_ref(icon_surface);
    }
    item->current_scale = 1.0;
    item->is_pinned = true;
    item->is_running = false;
    dock->item_count++;

    dock->ext_drag_active = false;
    dock->ext_drag_gap_anim = 0.0;
    for (int k = 0; k < dock->item_count; k++) dock->items[k].slot_shift = 0.0;

    dock_update_running_state(dock);
    dock_render(dock);
    dock_save_pinned(dock);
    if (dock->server && dock->server->launchpad) {
        launchpad_refresh(dock->server->launchpad);
    }
    if (dock->server) schedule_all_outputs(dock->server);
    return true;
}

bool dock_pin_app(aurade_dock_t *dock, const char *name, const char *exec,
                  const char *icon_name, aura_image_t *icon_surface) {
    return dock_pin_app_at(dock, name, exec, icon_name, icon_surface, -1);
}

bool dock_has_app(aurade_dock_t *dock, const desktop_app_t *app) {
    if (!dock || !app) return false;
    for (int i = 0; i < dock->item_count; i++) {
        if (dock_item_matches_app_fields(&dock->items[i], app->name, app->exec, app->icon_name)) {
            return true;
        }
    }
    return false;
}

aurade_dock_t *dock_create(aurade_server_t *server) {
    aurade_dock_t *dock = calloc(1, sizeof(*dock));
    dock->server = server;
    dock->screen_width = server->screen_width > 0 ? server->screen_width : 1920;
    dock->screen_height = server->screen_height > 0 ? server->screen_height : 1080;
    dock->buffer_width = 280;
    dock->buffer_height = 180;
    dock->hovered_index = -1;
    dock->enabled = server->config.dock_enabled;
    dock->autohide = server->config.dock_autohide && dock->enabled;
    dock->intellihide = server->config.dock_intellihide && dock->enabled;
    bool should_hide = dock->autohide || (dock->intellihide && dock_intersects_window(dock));
    dock->hide_progress = should_hide ? 1.0 : 0.0;
    dock->hide_target = should_hide;

    dock->item_count = 0;
    if (server->config.dock_pinned_count > 0) {
        for (int i = 0; i < server->config.dock_pinned_count && dock->item_count < 24; i++) {
            dock->items[i] = (dock_item_t){
                .current_scale = 1.0,
                .is_pinned = true,
            };
            snprintf(dock->items[i].name, sizeof(dock->items[i].name), "%s", server->config.dock_pinned[i].name);
            snprintf(dock->items[i].exec, sizeof(dock->items[i].exec), "%s", server->config.dock_pinned[i].exec);
            if (server->apps) {
                desktop_app_t *app = apps_find(server->apps, dock->items[i].name);
                if (app && app->icon_surface) {
                    dock->items[i].icon_surface = aura_image_ref(app->icon_surface);
                }
            }
            dock->item_count++;
        }
    } else {
        dock->item_count = 1;
        dock->items[0] = (dock_item_t){ .name = "Launchpad", .exec = "", .current_scale = 1.0, .is_pinned = true };
    }

    struct wlr_scene_tree *dock_tree = server->dock_tree ? server->dock_tree : server->shell_tree;
    if (nvg_renderer_available()) {
        dock->nvg_buf = nvg_buffer_create(dock->screen_width, dock->buffer_height);
    }
    dock->scene_buffer = wlr_scene_buffer_create(dock_tree, NULL);

    dock->blur_node = wlr_scene_blur_create(dock_tree, 200, 60);
    if (dock->blur_node) {
        wlr_scene_node_place_below(&dock->blur_node->node, &dock->scene_buffer->node);
        wlr_scene_node_set_enabled(&dock->blur_node->node, false);
    }

    dock->drag_candidate_index = -1;
    dock->drag_index = -1;
    dock->is_dragging = false;

    if (nvg_renderer_available()) {
        dock->menu_nvg_buf = nvg_buffer_create(240, 220);
    }
    dock->menu_scene_buffer = wlr_scene_buffer_create(server->dock_tree ? server->dock_tree : server->shell_tree,
                                                      NULL);
    wlr_scene_node_set_enabled(&dock->menu_scene_buffer->node, false);
    dock->menu_open = false;
    dock->menu_item_index = -1;
    dock->menu_hover_row = -1;

    dock_resize(dock, dock->screen_width, dock->screen_height);
    return dock;
}

void dock_resize(aurade_dock_t *dock, int screen_w, int screen_h) {
    if (!dock) return;
    dock->screen_width = screen_w;
    dock->screen_height = screen_h;

    if (dock->nvg_buf) {
        if (dock_is_vertical(dock)) {
            nvg_buffer_resize(dock->nvg_buf, dock->buffer_width, screen_h);
        } else {
            nvg_buffer_resize(dock->nvg_buf, screen_w, dock->buffer_height);
        }
    }
    dock_apply_slide(dock);
    dock_render(dock);
}

static bool app_id_matches(const char *app_id, const char *name) {
    if (!app_id || !*app_id || !name || !*name) return false;
    if (strcasecmp(app_id, name) == 0) return true;
    if (strcasestr(app_id, name) != NULL || strcasestr(name, app_id) != NULL) return true;

    if (strcasecmp(name, "Steam") == 0 && strcasestr(app_id, "steam")) return true;

    // File managers (Files, Finder, Nautilus, Nemo, Thunar, Dolphin, Caja, etc.)
    if ((strcasecmp(name, "Files") == 0 || strcasecmp(name, "Finder") == 0 ||
         strcasestr(name, "nautilus") != NULL || strcasestr(name, "file") != NULL) &&
        (strcasestr(app_id, "nautilus") != NULL || strcasestr(app_id, "org.gnome.Nautilus") != NULL ||
         strcasestr(app_id, "thunar") != NULL || strcasestr(app_id, "dolphin") != NULL ||
         strcasestr(app_id, "pcmanfm") != NULL || strcasestr(app_id, "nemo") != NULL ||
         strcasestr(app_id, "caja") != NULL || strcasestr(app_id, "files") != NULL)) {
        return true;
    }

    // Terminals (Terminal, Foot, Kitty, Alacritty, WezTerm, Konsole, etc.)
    if ((strcasecmp(name, "Terminal") == 0 || strcasestr(name, "terminal") != NULL ||
         strcasecmp(name, "Console") == 0) &&
        (strcasestr(app_id, "foot") != NULL || strcasestr(app_id, "kitty") != NULL ||
         strcasestr(app_id, "terminal") != NULL || strcasestr(app_id, "alacritty") != NULL ||
         strcasestr(app_id, "wezterm") != NULL || strcasestr(app_id, "konsole") != NULL ||
         strcasestr(app_id, "xterm") != NULL)) {
        return true;
    }

    // Browsers (Browser, Web, Firefox, Chrome, Chromium, Brave, Zen, Epiphany, etc.)
    if ((strcasecmp(name, "Browser") == 0 || strcasecmp(name, "Web") == 0 ||
         strcasecmp(name, "Safari") == 0 || strcasestr(name, "browser") != NULL) &&
        (strcasestr(app_id, "firefox") != NULL || strcasestr(app_id, "chrom") != NULL ||
         strcasestr(app_id, "brave") != NULL || strcasestr(app_id, "epiphany") != NULL ||
         strcasestr(app_id, "zen") != NULL || strcasestr(app_id, "opera") != NULL ||
         strcasestr(app_id, "edge") != NULL)) {
        return true;
    }

    // Settings (Settings, Preferences, Control Center, Aurade)
    if ((strcasecmp(name, "Settings") == 0 || strcasecmp(name, "Preferences") == 0 ||
         strcasestr(name, "settings") != NULL || strcasestr(name, "control-center") != NULL) &&
        (strcasestr(app_id, "aurade") != NULL || strcasestr(app_id, "settings") != NULL ||
         strcasestr(app_id, "control-center") != NULL || strcasestr(app_id, "preferences") != NULL)) {
        return true;
    }

    // Text editors / IDEs
    if ((strcasecmp(name, "Editor") == 0 || strcasecmp(name, "Text") == 0 ||
         strcasestr(name, "editor") != NULL) &&
        (strcasestr(app_id, "gedit") != NULL || strcasestr(app_id, "kate") != NULL ||
         strcasestr(app_id, "code") != NULL || strcasestr(app_id, "texteditor") != NULL ||
         strcasestr(app_id, "sublime") != NULL || strcasestr(app_id, "cursor") != NULL)) {
        return true;
    }

    return false;
}

const char *view_get_app_id(aurade_view_t *view) {
    if (!view) return NULL;
    if (view->xdg_toplevel && view->xdg_toplevel->app_id) {
        return view->xdg_toplevel->app_id;
    }
    if (view->xwayland_surface) {
        if (view->xwayland_surface->class && *view->xwayland_surface->class) {
            return view->xwayland_surface->class;
        }
        if (view->xwayland_surface->instance && *view->xwayland_surface->instance) {
            return view->xwayland_surface->instance;
        }
    }
    return NULL;
}

const char *view_get_title(aurade_view_t *view) {
    if (!view) return NULL;
    if (view->xdg_toplevel && view->xdg_toplevel->title) {
        return view->xdg_toplevel->title;
    }
    if (view->xwayland_surface && view->xwayland_surface->title) {
        return view->xwayland_surface->title;
    }
    return NULL;
}

static bool view_matches_dock_item(aurade_view_t *view, dock_item_t *item) {
    if (!view || !item) return false;
    const char *app_id = view_get_app_id(view);
    if (!app_id || !*app_id) return false;

    // 1. Direct match on item name
    if (app_id_matches(app_id, item->name)) return true;

    // 2. Direct match on item icon_name
    if (item->icon_name[0]) {
        if (strcasecmp(app_id, item->icon_name) == 0) return true;
        if (strcasestr(app_id, item->icon_name) != NULL || strcasestr(item->icon_name, app_id) != NULL) return true;
        if (app_id_matches(app_id, item->icon_name)) return true;
    }

    // 3. Match against item exec binary
    if (item->exec[0]) {
        char bin[64] = {0};
        extract_exec_binary(item->exec, bin, sizeof(bin));
        if (bin[0]) {
            if (strcasecmp(app_id, bin) == 0) return true;
            if (strcasestr(app_id, bin) != NULL || strcasestr(bin, app_id) != NULL) return true;
            if (app_id_matches(app_id, bin)) return true;
        }
    }

    return false;
}

static int find_running_views(aurade_dock_t *dock, dock_item_t *item, aurade_view_t *out_views[], int max_views) {
    if (!dock || !item || !dock->server || max_views <= 0) return 0;
    int count = 0;
    aurade_view_t *view;
    wl_list_for_each(view, &dock->server->views, link) {
        if (view->xdg_toplevel) {
            if (!view->xdg_toplevel->base || !view->xdg_toplevel->base->surface ||
                !view->xdg_toplevel->base->surface->mapped) continue;
        } else if (view->xwayland_surface) {
            if (!view->xwayland_surface->surface ||
                !view->xwayland_surface->surface->mapped) continue;
        } else {
            continue;
        }
        if (view_matches_dock_item(view, item)) {
            if (count < max_views) {
                out_views[count++] = view;
            }
        }
    }
    return count;
}


void dock_update_running_state(aurade_dock_t *dock) {
    if (!dock) return;

    // Cleanly separate and compact pinned items to [0 .. pinned_count - 1]
    int pinned_count = 0;
    dock_item_t pinned_items[24];
    for (int i = 0; i < dock->item_count; i++) {
        if (dock->items[i].is_pinned) {
            pinned_items[pinned_count++] = dock->items[i];
        } else {
            if (dock->items[i].icon_surface) {
                aura_image_unref(dock->items[i].icon_surface);
                dock->items[i].icon_surface = NULL;
            }
        }
    }

    for (int i = 0; i < pinned_count; i++) {
        dock->items[i] = pinned_items[i];
        dock->items[i].is_running = false;
        dock->items[i].window_count = 0;
        dock->items[i].demands_attention = false;
    }
    dock->item_count = pinned_count;

    aurade_view_t *view;
    wl_list_for_each(view, &dock->server->views, link) {
        if (view->xdg_toplevel) {
            if (!view->xdg_toplevel->base || !view->xdg_toplevel->base->surface ||
                !view->xdg_toplevel->base->surface->mapped) continue;
        } else if (view->xwayland_surface) {
            if (!view->xwayland_surface->surface ||
                !view->xwayland_surface->surface->mapped) continue;
        } else {
            continue;
        }

        const char *app_id = view_get_app_id(view);
        if (!app_id) continue;
        bool matched = false;

        // 1. Check pinned items
        for (int i = 0; i < pinned_count; i++) {
            if (view_matches_dock_item(view, &dock->items[i])) {
                dock->items[i].is_running = true;
                dock->items[i].window_count++;
                if (view->demands_attention) dock->items[i].demands_attention = true;
                matched = true;
                break;
            }
        }
        if (matched) continue;

        // 2. Already represented by an unpinned dynamic item?
        for (int i = pinned_count; i < dock->item_count; i++) {
            if (view_matches_dock_item(view, &dock->items[i])) {
                dock->items[i].is_running = true;
                dock->items[i].window_count++;
                if (view->demands_attention) dock->items[i].demands_attention = true;
                matched = true;
                break;
            }
        }
        if (matched) continue;

        // 3. New dynamic item
        if (dock->item_count < 24) {
            dock_item_t *dyn = &dock->items[dock->item_count];
            memset(dyn, 0, sizeof(*dyn));

            desktop_app_t *app = NULL;
            if (dock->server && dock->server->apps) {
                app = apps_find(dock->server->apps, app_id);
                if (!app && strchr(app_id, '.')) {
                    const char *dot = strrchr(app_id, '.');
                    if (dot && *(dot + 1)) {
                        app = apps_find(dock->server->apps, dot + 1);
                    }
                }
                if (!app) {
                    for (int a = 0; a < dock->server->apps->count; a++) {
                        desktop_app_t *cand = &dock->server->apps->apps[a];
                        if (strcasecmp(cand->name, app_id) == 0 ||
                            strcasestr(app_id, cand->name) != NULL ||
                            (cand->exec[0] && strcasestr(app_id, cand->exec) != NULL)) {
                            app = cand;
                            break;
                        }
                    }
                }
            }

            if (app) {
                snprintf(dyn->name, sizeof(dyn->name), "%.*s",
                         (int)sizeof(dyn->name) - 1, app->name);
                snprintf(dyn->exec, sizeof(dyn->exec), "%.*s",
                         (int)sizeof(dyn->exec) - 1, app->exec);
                snprintf(dyn->icon_name, sizeof(dyn->icon_name), "%.*s",
                         (int)sizeof(dyn->icon_name) - 1, app->icon_name);
                if (app->icon_surface) {
                    dyn->icon_surface = aura_image_ref(app->icon_surface);
                }
            } else {
                snprintf(dyn->name, sizeof(dyn->name), "%.*s",
                         (int)sizeof(dyn->name) - 1, app_id);
            }

            if (!dyn->icon_surface) {
                if (dyn->icon_name[0]) {
                    dyn->icon_surface = apps_load_icon(dyn->icon_name);
                }
                if (!dyn->icon_surface) {
                    dyn->icon_surface = apps_load_icon(app_id);
                }
                if (!dyn->icon_surface && strchr(app_id, '.')) {
                    const char *dot = strrchr(app_id, '.');
                    if (dot && *(dot + 1)) {
                        dyn->icon_surface = apps_load_icon(dot + 1);
                    }
                }
            }

            dyn->is_running = true;
            dyn->window_count = 1;
            dyn->demands_attention = view->demands_attention;
            dyn->is_pinned = false;
            dyn->current_scale = 1.0;
            dock->item_count++;
        }
    }
}

bool dock_get_item_center(aurade_dock_t *dock, const char *name, double *out_x, double *out_y) {
    if (!dock) return false;
    bool vert = dock_is_vertical(dock);
    double icon_bottom = dock_icon_bottom(dock);
    if (name && name[0]) {
        for (int i = 0; i < dock->item_count; i++) {
            if (app_id_matches(name, dock->items[i].name) ||
                strcasecmp(dock->items[i].name, name) == 0 ||
                (dock->items[i].exec[0] && strstr(name, dock->items[i].name) != NULL)) {
                if (out_x) *out_x = dock->items[i].center_x;
                if (out_y) *out_y = vert ? dock->items[i].center_y : (icon_bottom - dock->items[i].width / 2.0);
                return true;
            }
        }
    }
    if (out_x) *out_x = dock->pill_x + dock->pill_width / 2.0;
    if (out_y) *out_y = vert ? (dock->pill_y + dock->pill_height / 2.0)
                             : (icon_bottom - (dock->base_icon_size > 0 ? dock->base_icon_size : 48) / 2.0);
    return true;
}

void dock_start_bounce(aurade_dock_t *dock, const char *name) {
    if (!dock || !name) return;
    for (int i = 0; i < dock->item_count; i++) {
        if (strcasecmp(dock->items[i].name, name) == 0 ||
            app_id_matches(name, dock->items[i].name) ||
            strstr(dock->items[i].exec, name) != NULL ||
            strstr(name, dock->items[i].name) != NULL) {
            dock->items[i].is_bouncing = true;
            dock->items[i].bounce_offset = 0.0;
            dock->items[i].bounce_vel = -420.0;
            dock->items[i].bounce_count = 0;
            if (dock->server) schedule_all_outputs(dock->server);
            break;
        }
    }
}

void dock_single_bounce(aurade_dock_t *dock, const char *name) {
    if (!dock || !name) return;
    for (int i = 0; i < dock->item_count; i++) {
        if (strcasecmp(dock->items[i].name, name) == 0 ||
            app_id_matches(name, dock->items[i].name) ||
            strstr(dock->items[i].exec, name) != NULL ||
            strstr(name, dock->items[i].name) != NULL) {
            dock->items[i].is_bouncing = true;
            dock->items[i].bounce_offset = 0.0;
            dock->items[i].bounce_vel = -220.0;
            dock->items[i].bounce_count = 13;
            if (dock->server) schedule_all_outputs(dock->server);
            break;
        }
    }
}

void dock_stop_bounce(aurade_dock_t *dock, const char *name) {
    if (!dock) return;
    for (int i = 0; i < dock->item_count; i++) {
        if (!name || strcasecmp(dock->items[i].name, name) == 0 ||
            app_id_matches(name, dock->items[i].name)) {
            dock->items[i].is_bouncing = false;
        }
    }
}

bool dock_is_bouncing(aurade_dock_t *dock) {
    if (!dock) return false;
    for (int i = 0; i < dock->item_count; i++) {
        if (dock->items[i].is_bouncing || dock->items[i].bounce_offset < -0.2) {
            return true;
        }
    }
    return false;
}

void dock_tick_bounce(aurade_dock_t *dock, double dt) {
    if (!dock) return;
    bool any_changed = false;
    const double g = 2600.0; // px/s^2

    for (int i = 0; i < dock->item_count; i++) {
        dock_item_t *item = &dock->items[i];
        if (item->is_bouncing || item->bounce_offset < -0.1 || fabs(item->bounce_vel) > 1.0) {
            any_changed = true;
            item->bounce_vel += g * dt;
            item->bounce_offset += item->bounce_vel * dt;

            if (item->bounce_offset >= 0.0) {
                item->bounce_offset = 0.0;
                if (item->is_bouncing) {
                    item->bounce_vel = -390.0; // Hop up again!
                    item->bounce_count++;
                    if (item->bounce_count >= 14) {
                        item->is_bouncing = false;
                        item->bounce_vel = 0.0;
                    }
                } else {
                    item->bounce_vel = 0.0;
                }
            }
        }
    }

    if (any_changed) {
        dock->needs_render = true;
    }
}

static double dock_target_item_scale(const aurade_dock_t *dock, int idx) {
    if (!dock || !dock->server) return 1.0;
    bool magnify = dock_magnification_enabled(dock) &&
                   dock->mouse_over_dock && !dock->menu_open && !dock->is_dragging && !dock->ext_drag_active;
    if (!magnify) return 1.0;

    double max_scale = dock->server->config.dock_max_scale;
    if (max_scale < 1.0) max_scale = 1.0;
    if (max_scale > 2.2) max_scale = 2.2;
    double radius = dock->server->config.dock_mag_radius;
    if (radius < 40.0) radius = 40.0;

    double d = dock_is_vertical(dock)
        ? fabs(dock->mouse_y - dock->items[idx].center_y)
        : fabs(dock->mouse_x - dock->items[idx].center_x);
    if (d >= radius) return 1.0;
    double c = cos((M_PI * d) / (2.0 * radius));
    return 1.0 + (max_scale - 1.0) * c * c;
}

static double dock_target_slot_shift(const aurade_dock_t *dock, int idx) {
    if (!dock || !dock->ext_drag_active) return 0.0;
    double base = dock->base_icon_size > 0 ? dock->base_icon_size : 52.0;
    double half_slot = (base + DOCK_GAP) * 0.5;
    return (idx < dock->ext_drag_insert_idx) ? -half_slot : half_slot;
}

bool dock_is_magnifying(const aurade_dock_t *dock) {
    if (!dock) return false;
    if (fabs(dock->scroll_offset - dock->scroll_target) > 0.25) return true;
    if (dock->h_bounds_init &&
        (fabs(dock->h_clip_left - dock->h_clip_left_target) > 0.25 ||
         fabs(dock->h_clip_right - dock->h_clip_right_target) > 0.25)) return true;
    double gap_target = dock->ext_drag_active ? 1.0 : 0.0;
    if (fabs(dock->ext_drag_gap_anim - gap_target) > 0.002) return true;
    for (int i = 0; i < dock->item_count; i++) {
        double target = dock_target_item_scale(dock, i);
        double cur = dock->items[i].current_scale >= 1.0 ? dock->items[i].current_scale : 1.0;
        if (fabs(cur - target) > 0.002) return true;
        if (fabs(dock->items[i].slot_shift - dock_target_slot_shift(dock, i)) > 0.25) return true;
    }
    return false;
}

void dock_tick_mag(aurade_dock_t *dock, double dt) {
    if (!dock) return;
    if (dt <= 0.0 || dt > 0.1) dt = 0.016;
    double alpha = 1.0 - exp(-20.0 * dt);
    if (alpha > 1.0) alpha = 1.0;
    double shift_alpha = 1.0 - exp(-22.0 * dt);
    if (shift_alpha > 1.0) shift_alpha = 1.0;

    bool changed = false;
    double sc_diff = dock->scroll_target - dock->scroll_offset;
    if (fabs(sc_diff) > 0.25) {
        dock->scroll_offset += sc_diff * shift_alpha;
        changed = true;
    } else if (dock->scroll_offset != dock->scroll_target) {
        dock->scroll_offset = dock->scroll_target;
        changed = true;
    }
    if (dock->h_bounds_init) {
        double b_alpha = 1.0 - exp(-14.0 * dt);
        if (b_alpha > 1.0) b_alpha = 1.0;
        double dl = dock->h_clip_left_target - dock->h_clip_left;
        if (fabs(dl) > 0.25) {
            dock->h_clip_left += dl * b_alpha;
            changed = true;
        } else if (dock->h_clip_left != dock->h_clip_left_target) {
            dock->h_clip_left = dock->h_clip_left_target;
            changed = true;
        }
        double dr = dock->h_clip_right_target - dock->h_clip_right;
        if (fabs(dr) > 0.25) {
            dock->h_clip_right += dr * b_alpha;
            changed = true;
        } else if (dock->h_clip_right != dock->h_clip_right_target) {
            dock->h_clip_right = dock->h_clip_right_target;
            changed = true;
        }
    }
    double gap_target = dock->ext_drag_active ? 1.0 : 0.0;
    double gap_diff = gap_target - dock->ext_drag_gap_anim;
    if (fabs(gap_diff) > 0.002) {
        dock->ext_drag_gap_anim += gap_diff * shift_alpha;
        changed = true;
    } else if (dock->ext_drag_gap_anim != gap_target) {
        dock->ext_drag_gap_anim = gap_target;
        changed = true;
    }

    for (int i = 0; i < dock->item_count; i++) {
        double target = dock_target_item_scale(dock, i);
        double cur = dock->items[i].current_scale >= 1.0 ? dock->items[i].current_scale : 1.0;
        double diff = target - cur;
        if (fabs(diff) > 0.002) {
            dock->items[i].current_scale = cur + diff * alpha;
            changed = true;
        } else if (cur != target) {
            dock->items[i].current_scale = target;
            changed = true;
        }

        double st = dock_target_slot_shift(dock, i);
        double sdiff = st - dock->items[i].slot_shift;
        if (fabs(sdiff) > 0.25) {
            dock->items[i].slot_shift += sdiff * shift_alpha;
            changed = true;
        } else if (dock->items[i].slot_shift != st) {
            dock->items[i].slot_shift = st;
            changed = true;
        }
    }
    if (changed) {
        dock->needs_render = true;
    }
}

void dock_refresh(aurade_server_t *server) {
    if (!server || !server->dock) return;
    dock_update_running_state(server->dock);
    dock_render(server->dock);
    dock_update_visibility(server->dock);
    schedule_all_outputs(server);
}

static void nvg_draw_dock_fallback_icon(NVGcontext *vg, float cx, float cy, float size, const char *name) {
    float half = size * 0.5f;
    float r = size * 0.235f;
    float x = cx - half, y = cy - half;

    float tr = 0.0f, tg = 0.48f, tb = 1.0f;
    bool tinted = nvg_get_icon_tint(&tr, &tg, &tb);
    bool is_lp = (strcasecmp(name, "Launchpad") == 0 || strcasestr(name, "launchpad") != NULL);

    NVGcolor c_top, c_bot;
    if (tinted) {
        c_top = nvgRGBAf(tr * 0.28f + 0.04f, tg * 0.28f + 0.04f, tb * 0.28f + 0.04f, 0.98f);
        c_bot = nvgRGBAf(tr * 0.14f + 0.02f, tg * 0.14f + 0.02f, tb * 0.14f + 0.02f, 0.98f);
    } else if (is_lp) {
        c_top = nvgRGBAf(0.95f, 0.96f, 0.98f, 0.98f);
        c_bot = nvgRGBAf(0.80f, 0.83f, 0.88f, 0.98f);
    } else if (strcasestr(name, "terminal") != NULL) {
        c_top = nvgRGBAf(0.18f, 0.20f, 0.24f, 0.98f);
        c_bot = nvgRGBAf(0.09f, 0.10f, 0.13f, 0.98f);
    } else {
        c_top = nvgRGBAf(0.26f, 0.42f, 0.78f, 0.96f);
        c_bot = nvgRGBAf(0.14f, 0.24f, 0.52f, 0.96f);
    }

    nvg_draw_drop_shadow(vg, x, y, size, size, r, size * 0.10f, 0.42f);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, size, size, r);
    nvgFillPaint(vg, nvgLinearGradient(vg, x, y, x, y + size, c_top, c_bot));
    nvgFill(vg);

    // Subtle glass rim on squircle
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.5f, y + 0.5f, size - 1.0f, size - 1.0f, r - 0.5f);
    nvgStrokeColor(vg, tinted
        ? nvgRGBAf(tr * 0.65f + 0.35f, tg * 0.65f + 0.35f, tb * 0.65f + 0.35f, 0.32f)
        : nvgRGBAf(1.0f, 1.0f, 1.0f, is_lp ? 0.65f : 0.22f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    if (is_lp) {
        // 3x3 rounded mini app-tiles (classic macOS Launchpad aesthetic)
        static const float tile_rgb[9][3] = {
            { 0.98f, 0.27f, 0.27f }, // red
            { 0.99f, 0.58f, 0.14f }, // orange
            { 0.98f, 0.80f, 0.16f }, // yellow
            { 0.22f, 0.78f, 0.38f }, // green
            { 0.18f, 0.74f, 0.88f }, // cyan
            { 0.15f, 0.52f, 0.98f }, // blue
            { 0.42f, 0.36f, 0.94f }, // indigo
            { 0.72f, 0.34f, 0.92f }, // purple
            { 0.96f, 0.32f, 0.62f }, // pink
        };
        static const float tint_luma[9] = {
            0.96f, 0.84f, 0.74f,
            0.88f, 1.00f, 0.80f,
            0.76f, 0.90f, 0.82f,
        };
        float tile_sz = size * 0.175f;
        float tile_r  = tile_sz * 0.28f;
        float sp      = size * 0.232f;
        int idx = 0;
        for (int dy = -1; dy <= 1; dy++) {
            for (int dx = -1; dx <= 1; dx++, idx++) {
                float tx = cx + dx * sp - tile_sz * 0.5f;
                float ty = cy + dy * sp - tile_sz * 0.5f;
                NVGcolor tc_top, tc_bot;
                if (tinted) {
                    float w = tint_luma[idx];
                    float lift = 0.26f * w;
                    float cr = fminf(1.0f, tr * (0.62f + 0.38f * w) + lift);
                    float cg = fminf(1.0f, tg * (0.62f + 0.38f * w) + lift);
                    float cb = fminf(1.0f, tb * (0.62f + 0.38f * w) + lift);
                    tc_top = nvgRGBAf(cr, cg, cb, 0.98f);
                    tc_bot = nvgRGBAf(cr * 0.76f, cg * 0.76f, cb * 0.76f, 0.98f);
                } else {
                    float cr = tile_rgb[idx][0], cg = tile_rgb[idx][1], cb = tile_rgb[idx][2];
                    tc_top = nvgRGBAf(fminf(1.0f, cr * 1.08f + 0.06f),
                                      fminf(1.0f, cg * 1.08f + 0.06f),
                                      fminf(1.0f, cb * 1.08f + 0.06f), 0.98f);
                    tc_bot = nvgRGBAf(cr * 0.82f, cg * 0.82f, cb * 0.82f, 0.98f);
                }
                nvgBeginPath(vg);
                nvgRoundedRect(vg, tx, ty, tile_sz, tile_sz, tile_r);
                nvgFillPaint(vg, nvgLinearGradient(vg, tx, ty, tx, ty + tile_sz, tc_top, tc_bot));
                nvgFill(vg);
            }
        }
    } else {
        char letter[2] = { name[0] ? (char)toupper((unsigned char)name[0]) : 'A', '\0' };
        float lr = tinted ? fminf(1.0f, tr * 0.45f + 0.55f) : 1.0f;
        float lg = tinted ? fminf(1.0f, tg * 0.45f + 0.55f) : 1.0f;
        float lb = tinted ? fminf(1.0f, tb * 0.45f + 0.55f) : 1.0f;
        nvg_draw_text(vg, letter, size * 0.42f, true, lr, lg, lb, 0.96f,
                      cx, cy, true, true);
    }
}

static void nvg_draw_stacked_card(NVGcontext *vg, float cx, float cy, float size, dock_item_t *item,
                                  float shadow_a, float overlay_dim, float border_a) {
    float half = size * 0.5f;
    float corner = size * 0.235f;
    float x = cx - half, y = cy - half;
    nvg_draw_drop_shadow(vg, x, y, size, size, corner, size * 0.09f, shadow_a);

    int img = item->icon_surface ? nvg_icon_image_from_aura(vg, item->icon_surface) : 0;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, size, size, corner);
    if (img > 0) {
        nvgFillPaint(vg, nvgImagePattern(vg, x, y, size, size, 0.0f, img, 1.0f));
        nvgFill(vg);
        if (overlay_dim > 0.0f) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, x, y, size, size, corner);
            nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, overlay_dim));
            nvgFill(vg);
        }
    } else {
        nvgFillColor(vg, nvgRGBAf(0.22f, 0.24f, 0.30f, 0.92f));
        nvgFill(vg);
    }

    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.5f, y + 0.5f, size - 1.0f, size - 1.0f, corner);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, border_a));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);
}

static void nvg_draw_dock_item_icon(NVGcontext *vg, float cx, float cy, float size, dock_item_t *item) {
    if (item->window_count >= 2) {
        float sc = item->current_scale > 0.1 ? (float)item->current_scale : 1.0f;
        if (item->window_count >= 3) {
            nvg_draw_stacked_card(vg, cx + 4.2f * sc, cy - 4.5f * sc, size * 0.93f, item, 0.32f, 0.32f, 0.26f);
        }
        nvg_draw_stacked_card(vg, cx - 3.5f * sc, cy - 2.8f * sc, size * 0.965f, item, 0.38f, 0.18f, 0.34f);
    }

    int img = item->icon_surface ? nvg_icon_image_from_aura(vg, item->icon_surface) : 0;
    if (img > 0) {
        float half = size * 0.5f;
        float corner = size * 0.235f;
        float x = cx - half, y = cy - half;
        nvg_draw_drop_shadow(vg, x, y, size, size, corner, size * 0.10f, 0.42f);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x, y, size, size, corner);
        nvgFillPaint(vg, nvgImagePattern(vg, x, y, size, size, 0.0f, img, 1.0f));
        nvgFill(vg);
        return;
    }
    nvg_draw_dock_fallback_icon(vg, cx, cy, size, item->name);
}

static void nvg_draw_dock_item_icon_clipped(NVGcontext *vg, float cx, float cy, float size,
                                            dock_item_t *item, float clip_top, float clip_bot, float clip_r) {
    float half = size * 0.5f;
    float x = cx - half;
    float y = cy - half;
    bool cut_top = (y < clip_top);
    bool cut_bot = (y + size > clip_bot);
    if (!cut_top && !cut_bot) {
        nvg_draw_dock_item_icon(vg, cx, cy, size, item);
        return;
    }

    float y0 = cut_top ? clip_top : y;
    float y1 = cut_bot ? clip_bot : (y + size);
    float vis_h = y1 - y0;
    if (vis_h <= 1.0f) return;

    float corner = size * 0.235f;
    float max_r = vis_h * 0.5f;
    float edge_r = fminf(clip_r, max_r);
    float tr = cut_top ? edge_r : fminf(corner, max_r);
    float br = cut_bot ? edge_r : fminf(corner, max_r);
    float vis_alpha = fminf(1.0f, fmaxf(0.15f, vis_h / size));

    int img = item->icon_surface ? nvg_icon_image_from_aura(vg, item->icon_surface) : 0;
    if (img > 0) {
        nvgBeginPath(vg);
        nvgRoundedRectVarying(vg, x, y0, size, vis_h, tr, tr, br, br);
        nvgFillPaint(vg, nvgImagePattern(vg, x, y, size, size, 0.0f, img, vis_alpha));
        nvgFill(vg);
        return;
    }

    nvgSave(vg);
    nvgIntersectScissor(vg, x - 4.0f, y0, size + 8.0f, vis_h);
    nvg_draw_dock_fallback_icon(vg, cx, cy, size, item->name);
    nvgRestore(vg);
}

static void nvg_draw_dock_item_icon_clipped_h(NVGcontext *vg, float cx, float cy, float size,
                                              dock_item_t *item, float clip_left, float clip_right, float clip_r) {
    float half = size * 0.5f;
    float x = cx - half;
    float y = cy - half;
    bool cut_left = (x < clip_left);
    bool cut_right = (x + size > clip_right);
    if (!cut_left && !cut_right) {
        nvg_draw_dock_item_icon(vg, cx, cy, size, item);
        return;
    }

    float x0 = cut_left ? clip_left : x;
    float x1 = cut_right ? clip_right : (x + size);
    float vis_w = x1 - x0;
    if (vis_w <= 1.0f) return;

    float corner = size * 0.235f;
    float max_r = vis_w * 0.5f;
    float edge_r = fminf(clip_r, max_r);
    float lr = cut_left ? edge_r : fminf(corner, max_r);
    float rr = cut_right ? edge_r : fminf(corner, max_r);
    float vis_alpha = fminf(1.0f, fmaxf(0.15f, vis_w / size));

    int img = item->icon_surface ? nvg_icon_image_from_aura(vg, item->icon_surface) : 0;
    if (img > 0) {
        nvgBeginPath(vg);
        nvgRoundedRectVarying(vg, x0, y, vis_w, size, lr, rr, rr, lr);
        nvgFillPaint(vg, nvgImagePattern(vg, x, y, size, size, 0.0f, img, vis_alpha));
        nvgFill(vg);
        return;
    }

    nvgSave(vg);
    nvgIntersectScissor(vg, x0, y - 4.0f, vis_w, size + 8.0f);
    nvg_draw_dock_fallback_icon(vg, cx, cy, size, item->name);
    nvgRestore(vg);
}

static void nvg_draw_dock_tooltip(NVGcontext *vg, aurade_dock_t *dock, const char *label,
                                  float cx, float pill_top) {
    if (!label || !*label) return;
    float tw = nvg_text_width(vg, label, 12.0f, true);
    float bw = tw + 20.0f;
    float bh = 24.0f;
    float bx = cx - bw * 0.5f;
    if (bx < 8.0f) bx = 8.0f;
    if (bx + bw > (float)dock->screen_width - 8.0f) bx = (float)dock->screen_width - 8.0f - bw;
    float by = pill_top - bh - 8.0f;
    if (by < 4.0f) by = 4.0f;

    nvg_draw_drop_shadow(vg, bx, by, bw, bh, 7.0f, 8.0f, 0.40f);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, bx, by, bw, bh, 7.0f);
    nvgFillColor(vg, nvgRGBAf(0.08f, 0.09f, 0.12f, 0.86f));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.20f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    nvg_draw_text(vg, label, 12.0f, true, 1.0f, 1.0f, 1.0f, 0.96f,
                  bx + bw * 0.5f, by + bh * 0.5f, true, true);
}

static void nvg_draw_dock_tooltip_side(NVGcontext *vg, aurade_dock_t *dock, const char *label,
                                       float anchor_x, float cy, bool place_right) {
    if (!label || !*label) return;
    float tw = nvg_text_width(vg, label, 12.0f, true);
    float bw = tw + 20.0f;
    float bh = 24.0f;
    float bx = place_right ? (anchor_x + 10.0f) : (anchor_x - bw - 10.0f);
    if (bx < 4.0f) bx = 4.0f;
    if (bx + bw > (float)dock->nvg_buf->width - 4.0f) bx = (float)dock->nvg_buf->width - 4.0f - bw;
    float by = cy - bh * 0.5f;
    if (by < 8.0f) by = 8.0f;
    if (by + bh > (float)dock->screen_height - 8.0f) by = (float)dock->screen_height - 8.0f - bh;

    nvg_draw_drop_shadow(vg, bx, by, bw, bh, 7.0f, 8.0f, 0.40f);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, bx, by, bw, bh, 7.0f);
    nvgFillColor(vg, nvgRGBAf(0.08f, 0.09f, 0.12f, 0.86f));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.20f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    nvg_draw_text(vg, label, 12.0f, true, 1.0f, 1.0f, 1.0f, 0.96f,
                  bx + bw * 0.5f, by + bh * 0.5f, true, true);
}

static double dock_item_base_size(const aurade_dock_t *dock, int idx, int default_base) {
    if (!dock || !dock->server || idx < 0 || idx >= dock->item_count) return (double)default_base;
    if (strcasecmp(dock->items[idx].name, "Launchpad") == 0) {
        const style_rule_t *sr_lp = styles_get(dock->server->styles, "dock-launchpad", STYLE_STATE_NORMAL);
        if (sr_lp) {
            float sz = 0.0f;
            if (sr_lp->has_icon_size) sz = sr_lp->icon_size;
            else if (sr_lp->has_width && !sr_lp->width_percent) sz = sr_lp->width;
            else if (sr_lp->has_height) sz = sr_lp->height;
            if (sz >= 16.0f && sz <= 128.0f) return (double)sz;
        }
    }
    return (double)default_base;
}

static void dock_sync_launchpad_custom_icon(aurade_dock_t *dock) {
    if (!dock || !dock->server) return;
    const style_rule_t *sr_lp = styles_get(dock->server->styles, "dock-launchpad", STYLE_STATE_NORMAL);
    const char *want = (sr_lp && sr_lp->has_icon && sr_lp->icon_path[0]) ? sr_lp->icon_path : "";
    if (strcmp(dock->lp_custom_icon_path, want) == 0) return;

    snprintf(dock->lp_custom_icon_path, sizeof(dock->lp_custom_icon_path), "%s", want);
    if (dock->lp_custom_icon) {
        aura_image_unref(dock->lp_custom_icon);
        dock->lp_custom_icon = NULL;
    }
    if (!want[0]) return;

    char expanded[512];
    if (want[0] == '~' && (want[1] == '/' || want[1] == '\0')) {
        const char *home = getenv("HOME");
        snprintf(expanded, sizeof(expanded), "%s%s", home ? home : "", want + 1);
    } else {
        snprintf(expanded, sizeof(expanded), "%s", want);
    }
    if (expanded[0] == '/' || strchr(expanded, '/') != NULL) {
        dock->lp_custom_icon = aura_image_from_file(expanded, 128, 128);
    }
    if (!dock->lp_custom_icon) {
        dock->lp_custom_icon = apps_load_icon(want);
    }
}

static int s_dock_prev_dx = 0;
static int s_dock_prev_dw = 0;

static void dock_render_vertical(aurade_dock_t *dock, dock_pos_t pos) {
    if (dock->buffer_width < 220) dock->buffer_width = 280;
    if (dock->nvg_buf->width != dock->buffer_width || dock->nvg_buf->height != dock->screen_height) {
        nvg_buffer_resize(dock->nvg_buf, dock->buffer_width, dock->screen_height);
        s_dock_prev_dw = 0;
    }

    int count = dock->item_count;
    if (count <= 0) {
        if (dock->nvg_buf && nvg_renderer_available()) {
            NVGcontext *vg = nvg_buffer_begin(dock->nvg_buf);
            if (vg) nvg_buffer_end(dock->nvg_buf, dock->scene_buffer);
        }
        return;
    }

    int base = dock->server->config.dock_icon_size;
    if (base < 32) base = 32;
    if (base > 96) base = 96;
    dock->base_icon_size = base;

    const style_rule_t *sr_dock = dock->server ? styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL) : NULL;
    bool is_left = (pos == DOCK_POS_ENUM_LEFT);
    int top_res = (dock->server && dock->server->topbar) ? topbar_reserved_top(dock->server->topbar) : 0;
    bool css_override_style = (sr_dock && (sr_dock->has_bg || sr_dock->has_bg_grad));
    bool is_3d = css_override_style ? false : dock_is_3d(dock);
    bool is_plank = css_override_style ? false : dock_is_plank(dock);
    bool dark = !dock->server || dock->server->config.dark_mode;
    if (dock->server && dock->server->control_center && dock->server->control_center->dark_mode_available) {
        dark = dock->server->control_center->dark_mode;
    }

    int pinned_count = 0;
    for (int i = 0; i < count; i++) {
        if (dock->items[i].is_pinned) pinned_count++;
    }
    bool has_separator = (pinned_count > 0 && pinned_count < count);

    dock_sync_launchpad_custom_icon(dock);

    double width[24];
    double used = 0.0;
    for (int i = 0; i < count; i++) {
        double scale = dock->items[i].current_scale;
        if (scale < 1.0) scale = 1.0;
        dock->items[i].current_scale = scale;
        double item_base = dock_item_base_size(dock, i, base);
        width[i] = item_base * scale;
        used += width[i];
    }
    used += (count - 1) * DOCK_GAP + DOCK_PAD * 2.0;
    if (has_separator) used += 13.0;

    double gap_extra = ((double)base + DOCK_GAP) * dock->ext_drag_gap_anim;
    used += gap_extra;

    double rest_used = count * (double)base + (count - 1) * DOCK_GAP + DOCK_PAD * 2.0 + (has_separator ? 13.0 : 0.0);

    double top_margin = (double)top_res + 10.0;
    double bottom_margin = 10.0;
    double avail_h = (double)dock->screen_height - top_margin - bottom_margin;
    if (avail_h < 120.0) avail_h = 120.0;

    double front_rim_w = 5.0;
    double shelf_depth = 18.0;
    double table_w = front_rim_w + shelf_depth;
    double plank_bar_w = 10.0;

    double pill_w = is_3d ? (base + table_w + 2.0) : (is_plank ? (base + plank_bar_w + 4.0) : (base + 18.0));
    if (sr_dock && sr_dock->has_width && !sr_dock->width_percent) pill_w = (double)sr_dock->width;
    double edge_margin = (is_3d || is_plank) ? 0.0 : DOCK_BOTTOM_MARGIN;
    if (is_left && sr_dock && sr_dock->has_margin_left) edge_margin = (double)sr_dock->margin_left;
    if (!is_left && sr_dock && sr_dock->has_margin_right) edge_margin = (double)sr_dock->margin_right;

    double pill_h = (used < avail_h) ? used : avail_h;
    double pill_y = top_margin + (avail_h - pill_h) * 0.5;
    if (pill_y < top_margin) pill_y = top_margin;

    double max_scroll = used - pill_h;
    if (max_scroll < 0.0) max_scroll = 0.0;

    bool scrollable_overflow = (rest_used > avail_h + 0.5);
    double eff_scroll = 0.0;
    if (scrollable_overflow) {
        dock->scroll_max = max_scroll;
        if (dock->scroll_target < 0.0) dock->scroll_target = 0.0;
        if (dock->scroll_target > max_scroll) dock->scroll_target = max_scroll;
        if (dock->scroll_offset < 0.0) dock->scroll_offset = 0.0;
        if (dock->scroll_offset > max_scroll) dock->scroll_offset = max_scroll;
        eff_scroll = dock->scroll_offset;
    } else {
        dock->scroll_max = 0.0;
        dock->scroll_target = 0.0;
        dock->scroll_offset = 0.0;
        if (max_scroll > 0.0) {
            /* Magnification temporarily exceeds avail_h: anchor smoothly around pointer so icons never spill off-screen */
            double t = (dock->mouse_y - pill_y) / fmax(1.0, pill_h);
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            eff_scroll = t * max_scroll;
        }
    }

    double pill_local_x = is_left ? edge_margin : ((double)dock->buffer_width - pill_w - edge_margin);
    double screen_pill_x = is_left ? edge_margin : ((double)dock->screen_width - pill_w - edge_margin);

    dock->pill_x = screen_pill_x;
    dock->pill_y = pill_y;
    dock->pill_width = pill_w;
    dock->pill_height = pill_h;
    dock->pill_local_x = pill_local_x;
    dock->pill_local_y = pill_y;

    double rest_y = pill_y + DOCK_PAD - eff_scroll;
    for (int i = 0; i < count; i++) {
        if (has_separator && i == pinned_count) rest_y += 13.0;
        dock->items[i].rest_center_y = rest_y + (double)base * 0.5;
        dock->items[i].rest_center_x = screen_pill_x + pill_w * 0.5;
        rest_y += (double)base + DOCK_GAP;
    }

    double cur_y = pill_y + gap_extra * 0.5 + DOCK_PAD - eff_scroll;
    double pinned_sep_y = -1.0;
    double icon_inset = is_3d ? (front_rim_w + 8.0) : (is_plank ? (plank_bar_w + 1.0) : 10.0);
    double icon_edge_local = is_left ? (pill_local_x + icon_inset) : (pill_local_x + pill_w - icon_inset);
    double icon_edge_screen = is_left ? (screen_pill_x + icon_inset) : (screen_pill_x + pill_w - icon_inset);

    for (int i = 0; i < count; i++) {
        if (has_separator && i == pinned_count) {
            pinned_sep_y = cur_y + 5.0 + dock->items[pinned_count].slot_shift;
            cur_y += 13.0;
        }
        double w = width[i];
        double cy = cur_y + w * 0.5 + dock->items[i].slot_shift;
        dock->items[i].center_y = cy;
        dock->items[i].center_x = is_left ? (icon_edge_screen + w * 0.5) : (icon_edge_screen - w * 0.5);
        dock->items[i].width = w;
        cur_y += w + DOCK_GAP;
    }

    glass_element_t gd = dock->server ? dock->server->config.glass_dock : (glass_element_t){ 0.85, 1.0, true };
    double dock_op = gd.opacity;
    if (dock_op < 0.0) dock_op = 0.0;
    if (dock_op > 1.0) dock_op = 1.0;

    float pill_r = (sr_dock && sr_dock->has_border_radius) ? sr_dock->border_radius : 22.0f;
    if (pill_r > (float)pill_w * 0.5f) pill_r = (float)pill_w * 0.5f;
    dock->pill_r = pill_r;

    if (dock->blur_node) {
        wlr_scene_blur_set_size(dock->blur_node, (int)round(pill_w), (int)round(pill_h));
        wlr_scene_blur_set_corner_radius(dock->blur_node, (int)roundf(pill_r));
    }

    if (dock->nvg_buf && nvg_renderer_available()) {
        NVGcontext *vg = nvg_buffer_begin(dock->nvg_buf);
        if (vg) {
            float fop = (float)dock_op;
            float px = (float)pill_local_x, py = (float)pill_y;
            float pw = (float)pill_w, ph = (float)pill_h;

            if (is_3d) {
                float rim_x = is_left ? 0.0f : ((float)dock->buffer_width - (float)front_rim_w);
                float shelf_in_x = is_left ? (float)(front_rim_w + shelf_depth) : ((float)dock->buffer_width - (float)(front_rim_w + shelf_depth));
                float shelf_out_x = is_left ? (float)front_rim_w : ((float)dock->buffer_width - (float)front_rim_w);
                float overhang = 22.0f;
                float slant = 16.0f;
                float y_top_out = fmaxf((float)top_res + 2.0f, py - overhang);
                float y_bot_out = fminf((float)dock->screen_height - 2.0f, py + ph + overhang);
                float y_top_in = y_top_out + slant;
                float y_bot_in = y_bot_out - slant;
                nvgBeginPath(vg);
                nvgMoveTo(vg, shelf_in_x, y_top_in);
                nvgLineTo(vg, shelf_in_x, y_bot_in);
                nvgLineTo(vg, shelf_out_x, y_bot_out);
                nvgLineTo(vg, shelf_out_x, y_top_out);
                nvgClosePath(vg);
                nvgFillPaint(vg, nvgLinearGradient(vg, shelf_in_x, 0, shelf_out_x, 0,
                                                   nvgRGBAf(dark ? 0.22f : 0.85f, dark ? 0.24f : 0.88f, dark ? 0.30f : 0.94f, 0.45f * fop),
                                                   nvgRGBAf(dark ? 0.10f : 0.72f, dark ? 0.12f : 0.76f, dark ? 0.16f : 0.84f, 0.58f * fop)));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.32f : 0.70f) * fop));
                nvgStrokeWidth(vg, 1.0f);
                nvgStroke(vg);

                nvgBeginPath(vg);
                nvgRect(vg, rim_x, y_top_out, (float)front_rim_w, y_bot_out - y_top_out);
                nvgFillColor(vg, nvgRGBAf(dark ? 0.14f : 0.78f, dark ? 0.16f : 0.82f, dark ? 0.20f : 0.88f, 0.72f * fop));
                nvgFill(vg);
            } else if (is_plank) {
                float bar_r = 3.5f;
                float bar_w = (float)plank_bar_w;
                float bar_x = is_left ? 0.0f : ((float)dock->buffer_width - bar_w);
                nvgBeginPath(vg);
                if (is_left) {
                    nvgRoundedRectVarying(vg, bar_x, py, bar_w, ph, 0.0f, bar_r, bar_r, 0.0f);
                } else {
                    nvgRoundedRectVarying(vg, bar_x, py, bar_w, ph, bar_r, 0.0f, 0.0f, bar_r);
                }
                nvgFillPaint(vg, nvgLinearGradient(vg, bar_x, 0, bar_x + bar_w, 0,
                                                   dark ? nvgRGBAf(0.23f, 0.23f, 0.25f, 0.88f * fop) : nvgRGBAf(0.88f, 0.88f, 0.90f, 0.88f * fop),
                                                   dark ? nvgRGBAf(0.31f, 0.31f, 0.33f, 0.95f * fop) : nvgRGBAf(0.95f, 0.95f, 0.97f, 0.95f * fop)));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(0.08f, 0.09f, 0.11f, (dark ? 0.85f : 0.40f) * fop));
                nvgStrokeWidth(vg, 1.0f);
                nvgStroke(vg);

                float hi_x = is_left ? (bar_x + bar_w - 0.5f) : (bar_x + 0.5f);
                nvgBeginPath(vg);
                nvgMoveTo(vg, hi_x, py + bar_r);
                nvgLineTo(vg, hi_x, py + ph - bar_r);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.42f : 0.75f) * fop));
                nvgStroke(vg);
            } else {
                nvg_draw_drop_shadow(vg, px, py, pw, ph, pill_r, 14.0f, 0.52f * fop);

                if (sr_dock && (sr_dock->has_bg || sr_dock->has_bg_grad)) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, px, py, pw, ph, pill_r);
                    if (sr_dock->has_bg_grad) {
                        nvgFillPaint(vg, nvgLinearGradient(vg, px, py, px + pw, py,
                                                           nvgRGBAf(sr_dock->bg_grad_start.r, sr_dock->bg_grad_start.g,
                                                                    sr_dock->bg_grad_start.b, sr_dock->bg_grad_start.a * fop),
                                                           nvgRGBAf(sr_dock->bg_grad_end.r, sr_dock->bg_grad_end.g,
                                                                    sr_dock->bg_grad_end.b, sr_dock->bg_grad_end.a * fop)));
                    } else {
                        nvgFillColor(vg, nvgRGBAf(sr_dock->bg.r, sr_dock->bg.g, sr_dock->bg.b, sr_dock->bg.a * fop));
                    }
                    nvgFill(vg);
                    if (sr_dock->has_border_color || sr_dock->has_border_width) {
                        style_color_t bc = sr_dock->has_border_color ? sr_dock->border_color : (style_color_t){1, 1, 1, 0.22f};
                        nvgStrokeColor(vg, nvgRGBAf(bc.r, bc.g, bc.b, bc.a * fop));
                        nvgStrokeWidth(vg, sr_dock->has_border_width ? sr_dock->border_width : 1.0f);
                        nvgStroke(vg);
                    }
                } else if (gd.blur > 0.01 || gd.liquid_glass) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, px, py, pw, ph, pill_r);
                    nvgFillPaint(vg, nvgLinearGradient(vg, px, py, px + pw, py,
                                                       nvgRGBAf(0.22f, 0.21f, 0.31f, 0.34f * fop),
                                                       nvgRGBAf(0.09f, 0.09f, 0.16f, 0.48f * fop)));
                    nvgFill(vg);
                    nvg_draw_refractive_glass_rim(vg, px, py, pw, ph, pill_r, 0.90f * fop);
                } else {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, px, py, pw, ph, pill_r);
                    nvgFillColor(vg, nvgRGBAf(0.10f, 0.11f, 0.14f, 0.78f * fop));
                    nvgFill(vg);
                    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.18f * fop));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);
                }
            }

            float clip_top = py + 6.0f;
            float clip_bot = py + ph - 6.0f;
            float clip_r = fmaxf(8.0f, pill_r - 6.0f);

            nvgSave(vg);
            nvgScissor(vg, 0.0f, clip_top, (float)dock->nvg_buf->width, clip_bot - clip_top);

            if (pinned_sep_y >= 0.0) {
                nvgBeginPath(vg);
                nvgRect(vg, px + 14.0f, (float)pinned_sep_y, pw - 28.0f, 1.0f);
                nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.22f * fop));
                nvgFill(vg);
                nvgBeginPath(vg);
                nvgRect(vg, px + 14.0f, (float)pinned_sep_y + 1.0f, pw - 28.0f, 1.0f);
                nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.24f * fop));
                nvgFill(vg);
            }

            dock->hovered_index = -1;
            double best_scale = 1.0;
            int drag_draw_idx = -1;

            for (int i = 0; i < count; i++) {
                if (dock->is_dragging && i == dock->drag_index) {
                    drag_draw_idx = i;
                    continue;
                }
                float w = (float)dock->items[i].width;
                float bounce = (float)dock->items[i].bounce_offset;
                float cx = is_left ? (float)(icon_edge_local + w * 0.5 - bounce)
                                   : (float)(icon_edge_local - w * 0.5 + bounce);
                float cy = (float)dock->items[i].center_y;
                if (cy + w * 0.5f <= clip_top || cy - w * 0.5f >= clip_bot) continue;
                dock_item_t draw_item = dock->items[i];
                if (dock->lp_custom_icon && strcasecmp(draw_item.name, "Launchpad") == 0) {
                    draw_item.icon_surface = dock->lp_custom_icon;
                }
                nvg_draw_dock_item_icon_clipped(vg, cx, cy, w, &draw_item, clip_top, clip_bot, clip_r);

                if (dock->items[i].demands_attention || dock->items[i].is_running) {
                    float dot_x = is_left ? (px + 5.0f) : (px + pw - 5.0f);
                    int wcount = dock->items[i].window_count;
                    if (is_3d) {
                        int nd = dock->items[i].demands_attention ? 1 : (wcount >= 3 ? 3 : (wcount == 2 ? 2 : 1));
                        float step = 7.5f;
                        float start = cy - (nd - 1) * step * 0.5f;
                        bool attn = dock->items[i].demands_attention;
                        float gr = attn ? 1.0f : 0.62f;
                        float gg = attn ? 0.55f : 0.86f;
                        float gb = attn ? 0.14f : 1.0f;
                        for (int d = 0; d < nd; d++) {
                            float dy = start + d * step;
                            nvgSave(vg);
                            nvgTranslate(vg, dot_x, dy);
                            nvgScale(vg, 0.72f, 1.65f);
                            nvgBeginPath(vg);
                            nvgCircle(vg, 0.0f, 0.0f, 8.0f);
                            nvgFillPaint(vg, nvgRadialGradient(vg, 0.0f, 0.0f, 0.6f, 8.0f,
                                                               nvgRGBAf(gr, gg, gb, 0.72f),
                                                               nvgRGBAf(gr, gg, gb, 0.0f)));
                            nvgFill(vg);
                            nvgBeginPath(vg);
                            nvgCircle(vg, 0.0f, 0.0f, 2.2f);
                            nvgFillPaint(vg, nvgRadialGradient(vg, 0.0f, 0.0f, 0.3f, 2.2f,
                                                               nvgRGBAf(1.0f, 1.0f, 1.0f, 0.98f),
                                                               nvgRGBAf(gr, gg, gb, 0.85f)));
                            nvgFill(vg);
                            nvgRestore(vg);
                        }
                    } else if (dock->items[i].demands_attention) {
                        nvgBeginPath(vg);
                        nvgCircle(vg, dot_x, cy, 2.8f);
                        nvgFillColor(vg, nvgRGBAf(1.0f, 0.45f, 0.10f, 0.98f));
                        nvgFill(vg);
                    } else if (wcount <= 1) {
                        nvgBeginPath(vg);
                        nvgCircle(vg, dot_x, cy, 2.1f);
                        nvgFillColor(vg, nvgRGBAf(dock->items[i].is_pinned ? 1.0f : 0.75f, 1.0f, 1.0f, 0.86f));
                        nvgFill(vg);
                    } else {
                        int nd = wcount >= 3 ? 3 : 2;
                        float step = 5.5f;
                        float start = cy - (nd - 1) * step * 0.5f;
                        for (int d = 0; d < nd; d++) {
                            nvgBeginPath(vg);
                            nvgCircle(vg, dot_x, start + d * step, 1.8f);
                            nvgFillColor(vg, nvgRGBAf(dock->items[i].is_pinned ? 1.0f : 0.75f, 1.0f, 1.0f, 0.86f));
                            nvgFill(vg);
                        }
                    }
                }

                if (dock->mouse_over_dock && dock->mouse_y >= py && dock->mouse_y <= py + ph) {
                    double half = w * 0.5;
                    if (fabs(dock->mouse_y - cy) <= half + DOCK_GAP * 0.5 &&
                        dock->items[i].current_scale >= best_scale) {
                        best_scale = dock->items[i].current_scale;
                        dock->hovered_index = i;
                    }
                }
            }

            if (dock->server && dock->server->music_pill) {
                dock->server->music_pill->dock_pill_w = 0;
            }

            if (drag_draw_idx >= 0) {
                float w = (float)(dock->items[drag_draw_idx].width * 1.10);
                float cx = is_left ? (float)(icon_edge_local + w * 0.5 + 6.0)
                                   : (float)(icon_edge_local - w * 0.5 - 6.0);
                float cy = (float)dock->drag_current_y;
                nvg_draw_dock_item_icon(vg, cx, cy, w, &dock->items[drag_draw_idx]);
            }

            nvgRestore(vg);

            /* Smoothly scroll a partially-clipped hovered icon fully into view */
            if (scrollable_overflow && !dock->is_dragging && dock->mouse_over_dock && dock->hovered_index >= 0) {
                dock_item_t *hi = &dock->items[dock->hovered_index];
                double top_vis = pill_y + DOCK_PAD;
                double bot_vis = pill_y + pill_h - DOCK_PAD;
                double hi_top = hi->center_y - hi->width * 0.5;
                double hi_bot = hi->center_y + hi->width * 0.5;
                if (hi_bot > bot_vis + 1.0) {
                    dock->scroll_target += (hi_bot - bot_vis);
                    if (dock->scroll_target > max_scroll) dock->scroll_target = max_scroll;
                } else if (hi_top < top_vis - 1.0) {
                    dock->scroll_target -= (top_vis - hi_top);
                    if (dock->scroll_target < 0.0) dock->scroll_target = 0.0;
                }
            }

            if (!dock->is_dragging && !dock->ext_drag_active && dock->mouse_over_dock && dock->hovered_index >= 0) {
                dock_item_t *hitem = &dock->items[dock->hovered_index];
                char tip[96];
                if (hitem->window_count >= 2) {
                    snprintf(tip, sizeof(tip), "%s (%d)", hitem->name, hitem->window_count);
                } else {
                    snprintf(tip, sizeof(tip), "%s", hitem->name);
                }
                float tip_anchor_x = is_left ? (float)(icon_edge_local + hitem->width)
                                             : (float)(icon_edge_local - hitem->width);
                nvg_draw_dock_tooltip_side(vg, dock, tip, tip_anchor_x, (float)hitem->center_y, is_left);
            }

            nvg_buffer_end(dock->nvg_buf, dock->scene_buffer);
            dock_apply_slide(dock);
        }
    }
}

void dock_render(aurade_dock_t *dock) {
    if (!dock || !dock->nvg_buf || !dock->scene_buffer) return;
    dock->needs_render = false;

    // Config may have changed at runtime (the reload watcher calls us).
    dock->enabled = dock->server->config.dock_enabled;
    dock->autohide = dock->server->config.dock_autohide && dock->enabled;
    dock->intellihide = dock->server->config.dock_intellihide && dock->enabled;
    if (!dock->enabled) {
        dock->hide_target = true;
        dock->hide_at_ms = 0;
        dock->hide_progress = 1.0;
    }
    if (!dock->autohide && !dock->intellihide) {
        dock->hide_target = false;
        dock->hide_at_ms = 0;
        dock->hide_progress = 0.0;
    }

    dock_pos_t dpos = dock_effective_pos(dock);
    if (dpos == DOCK_POS_ENUM_LEFT || dpos == DOCK_POS_ENUM_RIGHT) {
        dock_render_vertical(dock, dpos);
        return;
    }
    if (dock->nvg_buf->width != dock->screen_width || dock->nvg_buf->height != dock->buffer_height) {
        nvg_buffer_resize(dock->nvg_buf, dock->screen_width, dock->buffer_height);
        s_dock_prev_dw = 0;
    }

    int count = dock->item_count;
    if (count <= 0) {
        if (dock->nvg_buf && nvg_renderer_available()) {
            NVGcontext *vg = nvg_buffer_begin(dock->nvg_buf);
            if (vg) nvg_buffer_end(dock->nvg_buf, dock->scene_buffer);
        }
        return;
    }

    int base = dock->server->config.dock_icon_size;
    if (base < 32) base = 32;
    if (base > 96) base = 96;
    dock->base_icon_size = base;

    const style_rule_t *sr_dock = dock->server ? styles_get(dock->server->styles, "dock", STYLE_STATE_NORMAL) : NULL;
    const style_rule_t *sr_lp = dock->server ? styles_get(dock->server->styles, "dock-launchpad", STYLE_STATE_NORMAL) : NULL;
    bool css_full_w = (sr_dock && sr_dock->has_width && sr_dock->width_percent && sr_dock->width >= 99.0f);
    bool lp_left = css_full_w && count > 0 && strcasecmp(dock->items[0].name, "Launchpad") == 0 &&
                   sr_lp && sr_lp->has_position &&
                   (sr_lp->position == STYLE_POS_BOTTOM_LEFT || sr_lp->position == STYLE_POS_TOP_LEFT);
    int start_idx = lp_left ? 1 : 0;
    int center_count = count - start_idx;

    int pinned_count = 0;
    for (int i = 0; i < count; i++) {
        if (dock->items[i].is_pinned) pinned_count++;
    }
    bool has_separator = (pinned_count > start_idx && pinned_count < count);

    dock_sync_launchpad_custom_icon(dock);

    // --- pass 1: widths from smoothed current_scale
    double width[24];
    double used = 0.0;
    for (int i = 0; i < count; i++) {
        double scale = dock->items[i].current_scale;
        if (scale < 1.0) scale = 1.0;
        dock->items[i].current_scale = scale;
        double item_base = dock_item_base_size(dock, i, base);
        width[i] = item_base * scale;
        if (i >= start_idx) used += width[i];
    }
    if (center_count > 0) {
        used += (center_count - 1) * DOCK_GAP + DOCK_PAD * 2.0;
    } else {
        used += DOCK_PAD * 2.0;
    }
    if (has_separator) used += 13.0;

    music_pill_pos_t mp_pos = dock->server->music_pill ?
        music_pill_get_pos(dock->server->music_pill) : MUSIC_PILL_POS_DISABLED;
    bool has_mp_dock = dock->server->music_pill &&
                       (dock->server->music_pill->active || dock->server->music_pill->phone_active) &&
        (mp_pos == MUSIC_PILL_POS_DOCK_LEFT || mp_pos == MUSIC_PILL_POS_DOCK_RIGHT);
    double mp_w = has_mp_dock ? 150.0 : 0.0;
    if (has_mp_dock) {
        used += mp_w + DOCK_GAP + 12.0;
    }

    // Unshifted rest centers at scale 1.0 for stable external drop-slot calculation
    double rest_used = center_count * (double)base + (center_count > 0 ? (center_count - 1) * DOCK_GAP : 0.0) + DOCK_PAD * 2.0;
    if (has_separator) rest_used += 13.0;
    if (has_mp_dock) rest_used += mp_w + DOCK_GAP + 12.0;
    double rest_x = (dock->screen_width - rest_used) / 2.0 + DOCK_PAD;
    if (has_mp_dock && mp_pos == MUSIC_PILL_POS_DOCK_LEFT) {
        rest_x += mp_w + DOCK_GAP + 8.0;
    }
    for (int i = start_idx; i < count; i++) {
        if (has_separator && i == pinned_count) rest_x += 13.0;
        dock->items[i].rest_center_x = rest_x + (double)base * 0.5;
        rest_x += (double)base + DOCK_GAP;
    }

    double gap_extra = ((double)base + DOCK_GAP) * dock->ext_drag_gap_anim;
    used += gap_extra;

    bool css_override_style = css_full_w || (sr_dock && (sr_dock->has_bg || sr_dock->has_bg_grad));
    bool is_3d = css_override_style ? false : dock_is_3d(dock);
    bool is_plank = css_override_style ? false : dock_is_plank(dock);
    bool dark = !dock->server || dock->server->config.dark_mode;
    if (dock->server && dock->server->control_center && dock->server->control_center->dark_mode_available) {
        dark = dock->server->control_center->dark_mode;
    }
    double front_rim_h = 0.0;
    double shelf_depth = 26.0;
    double table_h = front_rim_h + shelf_depth;
    double plank_bar_h = 10.0;

    double pill_h = is_3d ? (base + table_h + 2.0) : (is_plank ? (base + plank_bar_h + 4.0) : (base + 18.0));
    if (sr_dock && sr_dock->has_height) pill_h = (double)sr_dock->height;
    double bottom_margin = (is_3d || is_plank || css_full_w) ? 0.0 : DOCK_BOTTOM_MARGIN;
    double pill_local_y = dock->buffer_height - pill_h - bottom_margin;
    double bar_local_y = dock->buffer_height - plank_bar_h;

    double rim_overhang = 24.0;
    double draw_pill_x = 0.0;
    double draw_pill_w = used;
    double scroll_clip_x = 0.0;
    double scroll_clip_w = (double)dock->screen_width;
    double avail_w = (double)dock->screen_width;

    if (css_full_w) {
        double ml = (sr_dock && sr_dock->has_margin_left) ? (double)sr_dock->margin_left : 0.0;
        double mr = (sr_dock && sr_dock->has_margin_right) ? (double)sr_dock->margin_right : 0.0;
        draw_pill_x = ml;
        draw_pill_w = (double)dock->screen_width - ml - mr;

        double lp_ml = (sr_lp && sr_lp->has_margin_left) ? (double)sr_lp->margin_left : 14.0;
        double min_left = lp_left ? (draw_pill_x + lp_ml + width[0] + 16.0) : (draw_pill_x + 16.0);
        if (dock->server && dock->server->topbar && topbar_is_merged(dock->server->topbar) &&
            dock->server->music_pill &&
            (dock->server->music_pill->active || dock->server->music_pill->phone_active) &&
            dock->server->music_pill->pill_w > 1.0 &&
            dock->server->music_pill->pill_x < (double)dock->screen_width * 0.4) {
            double mp_right = dock->server->music_pill->pill_x + dock->server->music_pill->pill_w + 12.0;
            if (mp_right > min_left) min_left = mp_right;
        }
        double max_right = draw_pill_x + draw_pill_w - 16.0;
        if (dock->server && dock->server->topbar && topbar_is_merged(dock->server->topbar)) {
            aurade_topbar_t *tb = dock->server->topbar;
            if (tb->right_tray_left_x > 100.0 && tb->right_tray_left_x - 12.0 < max_right) {
                max_right = tb->right_tray_left_x - 12.0;
            }
            if (tb->rec_w > 0.0 && tb->rec_x > 100.0 && tb->rec_x - 12.0 < max_right) {
                max_right = tb->rec_x - 12.0;
            }
        }
        dock->h_clip_left_target = min_left;
        dock->h_clip_right_target = max_right;
        if (!dock->h_bounds_init) {
            dock->h_clip_left = min_left;
            dock->h_clip_right = max_right;
            dock->h_bounds_init = true;
        } else {
            min_left = dock->h_clip_left;
            max_right = dock->h_clip_right;
            if (dock->server &&
                (fabs(dock->h_clip_left - dock->h_clip_left_target) > 0.25 ||
                 fabs(dock->h_clip_right - dock->h_clip_right_target) > 0.25)) {
                schedule_all_outputs(dock->server);
            }
        }
        avail_w = max_right - min_left;
        if (avail_w < 120.0) avail_w = 120.0;
        scroll_clip_x = min_left;
        scroll_clip_w = avail_w;
    } else {
        double edge_margin = is_3d ? (rim_overhang + 16.0) : 20.0;
        avail_w = (double)dock->screen_width - edge_margin * 2.0;
        if (avail_w < 120.0) avail_w = 120.0;
        draw_pill_w = (used < avail_w) ? used : avail_w;
        draw_pill_x = ((double)dock->screen_width - draw_pill_w) * 0.5;
        if (draw_pill_x < edge_margin) draw_pill_x = edge_margin;
        scroll_clip_x = draw_pill_x + 4.0;
        scroll_clip_w = draw_pill_w - 8.0;
    }

    double pill_x = css_full_w ? ((dock->screen_width - used) / 2.0) : draw_pill_x;

    double max_scroll = used - avail_w;
    if (max_scroll < 0.0) max_scroll = 0.0;
    bool scrollable_overflow = (rest_used > avail_w + 0.5);
    double eff_scroll = 0.0;
    if (scrollable_overflow) {
        dock->scroll_max = max_scroll;
        if (dock->scroll_target < 0.0) dock->scroll_target = 0.0;
        if (dock->scroll_target > max_scroll) dock->scroll_target = max_scroll;
        if (dock->scroll_offset < 0.0) dock->scroll_offset = 0.0;
        if (dock->scroll_offset > max_scroll) dock->scroll_offset = max_scroll;
        eff_scroll = dock->scroll_offset;
    } else {
        dock->scroll_max = 0.0;
        dock->scroll_target = 0.0;
        dock->scroll_offset = 0.0;
        if (max_scroll > 0.0) {
            double t = (dock->mouse_x - scroll_clip_x) / fmax(1.0, scroll_clip_w);
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            eff_scroll = t * max_scroll;
        }
    }

    double table_bottom_w = draw_pill_w + rim_overhang * 2.0;
    double table_bottom_x = draw_pill_x - rim_overhang;
    double perspective_slant = 22.0;
    double table_top_x = table_bottom_x + perspective_slant;
    double table_top_w = table_bottom_w - perspective_slant * 2.0;
    double shelf_top_y = pill_local_y + pill_h - front_rim_h - shelf_depth;
    double shelf_rim_y = pill_local_y + pill_h - front_rim_h;

    // Screen-space rect for input handling. The scene node is bottom-aligned.
    if (is_3d) {
        dock->pill_x = table_bottom_x;
        dock->pill_y = dock->screen_height - pill_h - bottom_margin;
        dock->pill_width = table_bottom_w;
        dock->pill_height = pill_h;
    } else {
        dock->pill_x = draw_pill_x;
        dock->pill_y = dock->screen_height - pill_h - bottom_margin;
        dock->pill_width = draw_pill_w;
        dock->pill_height = pill_h;
    }
    dock->pill_local_y = pill_local_y;

    // Recompute the final icon centres.
    double base_pill_x = pill_x + gap_extra * 0.5;
    if (scrollable_overflow || max_scroll > 0.5) {
        base_pill_x = scroll_clip_x - eff_scroll;
    } else if (css_full_w && dock->server && dock->server->topbar && topbar_is_merged(dock->server->topbar) &&
               dock->server->topbar->right_tray_left_x > 100.0) {
        double max_right = scroll_clip_x + scroll_clip_w;
        if (base_pill_x + used > max_right) {
            base_pill_x = max_right - used;
            if (base_pill_x < scroll_clip_x) base_pill_x = scroll_clip_x;
        }
    }
    double cur_x = base_pill_x + DOCK_PAD;
    double mp_draw_x = -1.0;
    double left_sep_x = -1.0;
    if (has_mp_dock && mp_pos == MUSIC_PILL_POS_DOCK_LEFT) {
        double edge_pad = (!is_3d && !is_plank) ? 6.0 : DOCK_PAD;
        mp_draw_x = pill_x + edge_pad;
        cur_x = base_pill_x + DOCK_PAD + mp_w + DOCK_GAP + 8.0;
        left_sep_x = (mp_draw_x + mp_w + cur_x) * 0.5;
    }

    double pinned_sep_x = -1.0;
    if (lp_left) {
        double lp_ml = (sr_lp && sr_lp->has_margin_left) ? (double)sr_lp->margin_left : 14.0;
        dock->items[0].center_x = draw_pill_x + lp_ml + width[0] * 0.5;
        dock->items[0].rest_center_x = draw_pill_x + lp_ml + (double)base * 0.5;
        dock->items[0].width = width[0];
    }
    for (int i = start_idx; i < count; i++) {
        if (has_separator && i == pinned_count) {
            pinned_sep_x = cur_x + 5.0 + dock->items[pinned_count].slot_shift;
            cur_x += 13.0;
        }
        double w = width[i];
        double cx = cur_x + w / 2.0 + dock->items[i].slot_shift;
        dock->items[i].center_x = cx;
        dock->items[i].width = w;
        cur_x += w + DOCK_GAP;
    }

    double right_sep_x = -1.0;
    if (has_mp_dock && mp_pos == MUSIC_PILL_POS_DOCK_RIGHT) {
        double last_icon_right = cur_x - DOCK_GAP;
        mp_draw_x = (!is_3d && !is_plank) ? ((pill_x + used) - 6.0 - mp_w) : (cur_x + 10.0);
        right_sep_x = (last_icon_right + mp_draw_x) * 0.5;
    }

    glass_element_t gd = dock->server ? dock->server->config.glass_dock : (glass_element_t){ 0.85, 1.0, true };
    double dock_op = gd.opacity;
    if (dock_op < 0.0) dock_op = 0.0;
    if (dock_op > 1.0) dock_op = 1.0;

    if (dock->blur_node) {
        double offset = dock->hide_progress * dock_slide_distance(dock);
        double extra_mb = (sr_dock && sr_dock->has_margin_bottom) ? (double)sr_dock->margin_bottom : 0.0;
        int y = (int)lround(dock->screen_height - dock->buffer_height + offset - extra_mb);
        int bx = is_3d ? (int)round(table_bottom_x) : (int)round(draw_pill_x);
        int by = is_3d ? (y + (int)round(shelf_top_y)) : (is_plank ? (y + (int)round(bar_local_y)) : (y + (int)round(pill_local_y)));
        int bw = is_3d ? (int)round(table_bottom_w) : (int)round(draw_pill_w);
        int bh = is_3d ? (int)round(table_h) : (is_plank ? (int)round(plank_bar_h) : (int)round(pill_h));
        int br = is_3d ? 6 : (is_plank ? 3 : (css_full_w ? 0 : 22));
        if (sr_dock && sr_dock->has_border_radius) {
            float brf = sr_dock->border_radius;
            const style_rule_t *sr_act = (dock->server && dock->server->styles)
                ? styles_get(dock->server->styles, "dock", STYLE_STATE_ACTIVE) : NULL;
            if (sr_act && sr_act->has_border_radius) {
                brf = brf + (sr_act->border_radius - brf) * (float)dock->max_corner_anim;
            }
            br = (int)roundf(brf);
        }
        wlr_scene_blur_set_size(dock->blur_node, bw, bh);
        wlr_scene_blur_set_corner_radius(dock->blur_node, is_3d ? 0 : br);
        wlr_scene_node_set_position(&dock->blur_node->node, bx, by);
        wlr_scene_blur_set_mirror_reflection(dock->blur_node, is_3d);
        wlr_scene_blur_set_liquid_glass(dock->blur_node, is_3d ? false : gd.liquid_glass);
        bool dock_glass = (gd.blur > 0.01 || gd.liquid_glass || is_3d);
        wlr_scene_blur_set_strength(dock->blur_node, (float)gd.blur);
        wlr_scene_node_set_enabled(&dock->blur_node->node,
                                   dock->enabled && dock->hide_progress < 0.999 &&
                                   dock_uses_pill_blur(dock) &&
                                   dock_glass &&
                                   (is_3d || dock_op > 0.05));
    }

    // --- GPU NanoVG fast path ---
    if (dock->nvg_buf && nvg_renderer_available()) {
        NVGcontext *vg = nvg_buffer_begin(dock->nvg_buf);
        if (vg) {
            float fop = (float)dock_op;
            if (is_3d) {
                // 3D polished mirror shelf (single clean trapezoid, subtly smoothed 3px corners, no extra bottom strip)
                float tx0 = (float)table_top_x, tx1 = (float)(table_top_x + table_top_w);
                float bx0 = (float)table_bottom_x, bx1 = (float)(table_bottom_x + table_bottom_w);
                float sy0 = (float)shelf_top_y, sy1 = (float)shelf_rim_y;
                float r_back = 14.0f, r_front = 1.5f;

                nvgBeginPath(vg);
                nvgMoveTo(vg, tx0 + r_back, sy0);
                nvgArcTo(vg, tx1, sy0, bx1, sy1, r_back);
                nvgArcTo(vg, bx1, sy1, bx0, sy1, r_front);
                nvgArcTo(vg, bx0, sy1, tx0, sy0, r_front);
                nvgArcTo(vg, tx0, sy0, tx1, sy0, r_back);
                nvgClosePath(vg);
                nvgFillPaint(vg, nvgLinearGradient(vg, 0, sy0, 0, sy1,
                                                   nvgRGBAf(dark ? 0.14f : 0.88f, dark ? 0.17f : 0.90f, dark ? 0.22f : 0.95f, 0.20f),
                                                   nvgRGBAf(dark ? 0.04f : 0.68f, dark ? 0.06f : 0.72f, dark ? 0.09f : 0.78f, 0.36f)));
                nvgFill(vg);

                // Real-time vertical mirror reflections of all dock icons + music player on the 3D shelf
                // with true 3D perspective skew increasing away from the dock center
                double refl_base_y = shelf_rim_y - 16.0;
                double shelf_cx = table_bottom_x + table_bottom_w * 0.5;
                double half_top_w = fmax(table_top_w * 0.5, 1.0);
                double max_slope = (perspective_slant / fmax(shelf_depth, 1.0)) * 0.75;
                nvgSave(vg);
                nvgIntersectScissor(vg, bx0, sy0, (float)table_bottom_w, (float)shelf_depth);

                if (has_mp_dock && mp_draw_x >= 0.0 && dock->server && dock->server->music_pill) {
                    double rmp_h = (double)base;
                    if (rmp_h < 36.0) rmp_h = 36.0;
                    double rmp_y = refl_base_y - rmp_h;
                    double rmp_cx = mp_draw_x + mp_w * 0.5;
                    double norm_x = (rmp_cx - shelf_cx) / half_top_w;
                    if (norm_x < -1.0) norm_x = -1.0;
                    if (norm_x > 1.0) norm_x = 1.0;
                    float skew_rad = atanf((float)(norm_x * max_slope));
                    nvgSave(vg);
                    nvgTranslate(vg, (float)rmp_cx, (float)refl_base_y);
                    nvgSkewX(vg, skew_rad);
                    nvgScale(vg, 1.0f, -0.52f);
                    nvgGlobalAlpha(vg, 0.25f);
                    music_pill_render_dock(dock->server->music_pill, vg, -mp_w * 0.5, rmp_y - refl_base_y, mp_w, rmp_h);
                    nvgRestore(vg);
                }

                for (int i = 0; i < count; i++) {
                    if (dock->is_dragging && i == dock->drag_index) continue;
                    float rw = (float)dock->items[i].width;
                    float rcx = (float)dock->items[i].center_x;
                    float rcy = (float)(refl_base_y - rw * 0.5 + dock->items[i].bounce_offset);
                    dock_item_t ritem = dock->items[i];
                    if (dock->lp_custom_icon && strcasecmp(ritem.name, "Launchpad") == 0) {
                        ritem.icon_surface = dock->lp_custom_icon;
                    }
                    double norm_x = ((double)rcx - shelf_cx) / half_top_w;
                    if (norm_x < -1.0) norm_x = -1.0;
                    if (norm_x > 1.0) norm_x = 1.0;
                    float skew_rad = atanf((float)(norm_x * max_slope));
                    nvgSave(vg);
                    nvgTranslate(vg, rcx, (float)refl_base_y);
                    nvgSkewX(vg, skew_rad);
                    nvgScale(vg, 1.0f, -0.52f);
                    nvgGlobalAlpha(vg, 0.26f);
                    nvg_draw_dock_item_icon(vg, 0.0f, rcy - (float)refl_base_y, rw, &ritem);
                    nvgRestore(vg);
                }

                // Smooth vertical mirror fade-out veil + subtle glossy reflection sheen
                nvgBeginPath(vg);
                nvgMoveTo(vg, tx0 + r_back, sy0);
                nvgArcTo(vg, tx1, sy0, bx1, sy1, r_back);
                nvgArcTo(vg, bx1, sy1, bx0, sy1, r_front);
                nvgArcTo(vg, bx0, sy1, tx0, sy0, r_front);
                nvgArcTo(vg, tx0, sy0, tx1, sy0, r_back);
                nvgClosePath(vg);
                nvgFillPaint(vg, nvgLinearGradient(vg, 0, (float)refl_base_y, 0, sy1,
                                                   nvgRGBAf(dark ? 0.06f : 0.72f, dark ? 0.08f : 0.76f, dark ? 0.12f : 0.82f, 0.06f),
                                                   nvgRGBAf(dark ? 0.03f : 0.56f, dark ? 0.04f : 0.60f, dark ? 0.07f : 0.68f, 0.36f)));
                nvgFill(vg);

                // Subtle diagonal mirror gloss across the shelf
                nvgFillPaint(vg, nvgLinearGradient(vg, tx0, sy0, tx0 + (tx1 - tx0) * 0.45f, sy1,
                                                   nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.11f : 0.24f),
                                                   nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f)));
                nvgFill(vg);
                nvgRestore(vg);

                // Crisp polished bevel rim as one continuous path (bottom-left -> top-left arc -> top -> top-right arc -> bottom-right)
                nvgBeginPath(vg);
                nvgMoveTo(vg, bx0, sy1);
                nvgArcTo(vg, tx0, sy0 + 0.5f, tx1, sy0 + 0.5f, r_back);
                nvgArcTo(vg, tx1, sy0 + 0.5f, bx1, sy1, r_back);
                nvgLineTo(vg, bx1, sy1);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.36f : 0.75f));
                nvgStrokeWidth(vg, 1.0f);
                nvgStroke(vg);
            } else if (is_plank) {
                float bar_r = 3.5f;
                float bar_x = (float)pill_x, bar_w = (float)used;
                float bar_y = (float)bar_local_y, bar_h = (float)plank_bar_h;
                nvgBeginPath(vg);
                nvgRoundedRectVarying(vg, bar_x, bar_y, bar_w, bar_h, bar_r, bar_r, 0.0f, 0.0f);
                nvgFillPaint(vg, nvgLinearGradient(vg, 0, bar_y, 0, bar_y + bar_h,
                                                   dark ? nvgRGBAf(0.23f, 0.23f, 0.25f, 0.88f * fop) : nvgRGBAf(0.88f, 0.88f, 0.90f, 0.88f * fop),
                                                   dark ? nvgRGBAf(0.31f, 0.31f, 0.33f, 0.95f * fop) : nvgRGBAf(0.95f, 0.95f, 0.97f, 0.95f * fop)));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(0.08f, 0.09f, 0.11f, (dark ? 0.85f : 0.40f) * fop));
                nvgStrokeWidth(vg, 1.0f);
                nvgStroke(vg);

                nvgBeginPath(vg);
                nvgMoveTo(vg, bar_x + bar_r, bar_y + 0.5f);
                nvgLineTo(vg, bar_x + bar_w - bar_r, bar_y + 0.5f);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.42f : 0.75f) * fop));
                nvgStroke(vg);
            } else {
                // Modern floating glass pill or full-width CSS shelf (dock.css)
                float pill_r = (sr_dock && sr_dock->has_border_radius) ? sr_dock->border_radius : (css_full_w ? 0.0f : 22.0f);
                const style_rule_t *sr_dock_act = (dock->server && dock->server->styles)
                    ? styles_get(dock->server->styles, "dock", STYLE_STATE_ACTIVE) : NULL;
                if (sr_dock_act && sr_dock_act->has_border_radius) {
                    pill_r = pill_r + (sr_dock_act->border_radius - pill_r) * (float)dock->max_corner_anim;
                }
                if (pill_r > (float)pill_h * 0.5f) pill_r = (float)pill_h * 0.5f;
                dock->pill_r = pill_r;
                float px = (float)draw_pill_x, py = (float)pill_local_y;
                float pw = (float)draw_pill_w, ph = (float)pill_h;

                nvg_draw_drop_shadow(vg, px, py, pw, ph, pill_r, 14.0f, 0.52f * fop);

                if (sr_dock && (sr_dock->has_bg || sr_dock->has_bg_grad)) {
                    nvgBeginPath(vg);
                    if (css_full_w && bottom_margin <= 0.5 && pill_r > 0.5f) {
                        nvgRoundedRectVarying(vg, px, py, pw, ph, pill_r, pill_r, 0.0f, 0.0f);
                    } else {
                        nvgRoundedRect(vg, px, py, pw, ph, pill_r);
                    }
                    if (sr_dock->has_bg_grad) {
                        nvgFillPaint(vg, nvgLinearGradient(vg, px, py, px, py + ph,
                                                           nvgRGBAf(sr_dock->bg_grad_start.r, sr_dock->bg_grad_start.g,
                                                                    sr_dock->bg_grad_start.b, sr_dock->bg_grad_start.a * fop),
                                                           nvgRGBAf(sr_dock->bg_grad_end.r, sr_dock->bg_grad_end.g,
                                                                    sr_dock->bg_grad_end.b, sr_dock->bg_grad_end.a * fop)));
                    } else {
                        nvgFillColor(vg, nvgRGBAf(sr_dock->bg.r, sr_dock->bg.g, sr_dock->bg.b, sr_dock->bg.a * fop));
                    }
                    nvgFill(vg);
                    if (sr_dock->has_border_color || sr_dock->has_border_width) {
                        style_color_t bc = sr_dock->has_border_color ? sr_dock->border_color : (style_color_t){1, 1, 1, 0.22f};
                        nvgStrokeColor(vg, nvgRGBAf(bc.r, bc.g, bc.b, bc.a * fop));
                        nvgStrokeWidth(vg, sr_dock->has_border_width ? sr_dock->border_width : 1.0f);
                        nvgStroke(vg);
                    }
                } else if (gd.blur > 0.01 || gd.liquid_glass) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, px, py, pw, ph, pill_r);
                    nvgFillPaint(vg, nvgLinearGradient(vg, px, py, px, py + ph,
                                                       nvgRGBAf(0.22f, 0.21f, 0.31f, 0.34f * fop),
                                                       nvgRGBAf(0.09f, 0.09f, 0.16f, 0.48f * fop)));
                    nvgFill(vg);

                    // Top caustic sheen wash
                    float sheen_h = ph * 0.45f;
                    float gl = (float)nvg_get_glass_light();
                    nvgSave(vg);
                    nvgScissor(vg, px, py, pw, sheen_h);
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, px, py, pw, ph, pill_r);
                    nvgFillPaint(vg, nvgLinearGradient(vg, px, py, px, py + sheen_h,
                                                       nvgRGBAf(1.0f, 1.0f, 1.0f, 0.11f * fop * gl),
                                                       nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f)));
                    nvgFill(vg);
                    nvgRestore(vg);

                    nvg_draw_refractive_glass_rim(vg, px, py, pw, ph, pill_r, 0.90f * fop);
                } else {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, px, py, pw, ph, pill_r);
                    nvgFillColor(vg, nvgRGBAf(0.10f, 0.11f, 0.14f, 0.78f * fop));
                    nvgFill(vg);
                    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.18f * fop));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);
                }

                if (pinned_sep_x >= 0.0) {
                    bool clip_sep = (scrollable_overflow || max_scroll > 0.5);
                    if (clip_sep) {
                        nvgSave(vg);
                        nvgScissor(vg, (float)scroll_clip_x, 0.0f, (float)scroll_clip_w, (float)dock->buffer_height);
                    }
                    nvgBeginPath(vg);
                    nvgRect(vg, (float)pinned_sep_x, py + 14.0f, 1.0f, ph - 28.0f);
                    nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.22f * fop));
                    nvgFill(vg);
                    nvgBeginPath(vg);
                    nvgRect(vg, (float)pinned_sep_x + 1.0f, py + 14.0f, 1.0f, ph - 28.0f);
                    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.24f * fop));
                    nvgFill(vg);
                    if (clip_sep) nvgRestore(vg);
                }
            }

            dock->hovered_index = -1;
            double best_scale = 1.0;
            double icon_bottom = is_3d ? (shelf_rim_y - 16.0) : (is_plank ? (bar_local_y + 1.0) : (pill_local_y + pill_h - 10.0));
            int drag_draw_idx = -1;

            bool clip_center = (scrollable_overflow || max_scroll > 0.5);
            for (int i = 0; i < count; i++) {
                if (dock->is_dragging && i == dock->drag_index) {
                    drag_draw_idx = i;
                    continue;
                }
                float w = (float)dock->items[i].width;
                float cx = (float)dock->items[i].center_x;
                float cy = (float)(icon_bottom - w * 0.5 + dock->items[i].bounce_offset);
                bool is_clipped_item = clip_center && (i >= start_idx);
                if (is_clipped_item) {
                    if (cx + w * 0.6f < (float)scroll_clip_x ||
                        cx - w * 0.6f > (float)(scroll_clip_x + scroll_clip_w)) {
                        continue;
                    }
                    nvgSave(vg);
                    nvgScissor(vg, (float)scroll_clip_x, 0.0f, (float)scroll_clip_w, (float)dock->buffer_height);
                }
                if (lp_left && i == 0 && sr_lp && (sr_lp->has_bg || sr_lp->has_border_color)) {
                    float br = w * 0.58f;
                    nvgBeginPath(vg);
                    nvgCircle(vg, cx, cy, br);
                    if (sr_lp->has_bg) {
                        nvgFillColor(vg, nvgRGBAf(sr_lp->bg.r, sr_lp->bg.g, sr_lp->bg.b, sr_lp->bg.a));
                        nvgFill(vg);
                    }
                    if (sr_lp->has_border_color) {
                        nvgStrokeColor(vg, nvgRGBAf(sr_lp->border_color.r, sr_lp->border_color.g,
                                                    sr_lp->border_color.b, sr_lp->border_color.a));
                        nvgStrokeWidth(vg, sr_lp->has_border_width ? sr_lp->border_width : 1.0f);
                        nvgStroke(vg);
                    }
                }
                dock_item_t draw_item = dock->items[i];
                if (dock->lp_custom_icon && strcasecmp(draw_item.name, "Launchpad") == 0) {
                    draw_item.icon_surface = dock->lp_custom_icon;
                }
                if (dock->mouse_over_dock && !dock->is_dragging &&
                    fabs(dock->mouse_x - cx) <= w * 0.5 + DOCK_GAP * 0.5) {
                    const style_rule_t *sr_hov = (dock->server && dock->server->styles)
                        ? styles_get(dock->server->styles, "dock-item", STYLE_STATE_HOVER) : NULL;
                    bool want_hov = (dock->server && dock->server->config.dock_hover_highlight) ||
                                    (sr_hov && sr_hov->has_bg);
                    if (want_hov) {
                        float hw = w + 10.0f;
                        float hr = (sr_hov && sr_hov->has_border_radius) ? sr_hov->border_radius : hw * 0.26f;
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, cx - hw * 0.5f, cy - hw * 0.5f, hw, hw, hr);
                        if (sr_hov && sr_hov->has_bg) {
                            nvgFillColor(vg, nvgRGBAf(sr_hov->bg.r, sr_hov->bg.g, sr_hov->bg.b, sr_hov->bg.a));
                        } else {
                            nvgFillColor(vg, nvgRGBAf(0.85f, 0.87f, 0.90f, 0.20f));
                        }
                        nvgFill(vg);
                    }
                }
                if (is_clipped_item) {
                    float h_clip_r = fmaxf(14.0f, dock->pill_r - 2.0f);
                    nvg_draw_dock_item_icon_clipped_h(vg, cx, cy, w, &draw_item,
                                                      (float)scroll_clip_x,
                                                      (float)(scroll_clip_x + scroll_clip_w),
                                                      h_clip_r);
                } else {
                    nvg_draw_dock_item_icon(vg, cx, cy, w, &draw_item);
                }

                // Running / attention indicator dot
                if (dock->items[i].demands_attention || dock->items[i].is_running) {
                    float dot_y = is_3d ? (float)(icon_bottom + 2.5)
                                        : (is_plank ? (float)(bar_local_y + plank_bar_h * 0.5 + 0.8)
                                                    : (float)(pill_local_y + pill_h - 5.0));
                    int wcount = dock->items[i].window_count;
                    if (is_3d) {
                        // Luminous Leopard-style glowing perspective orbs on the 3D mirror shelf
                        int nd = dock->items[i].demands_attention ? 1 : (wcount >= 3 ? 3 : (wcount == 2 ? 2 : 1));
                        float step = 8.5f;
                        float start = cx - (nd - 1) * step * 0.5f;
                        bool attn = dock->items[i].demands_attention;
                        float gr = attn ? 1.0f : 0.52f;
                        float gg = attn ? 0.52f : 0.84f;
                        float gb = attn ? 0.12f : 1.0f;
                        for (int d = 0; d < nd; d++) {
                            float dx = start + d * step;
                            float dy = dot_y - 2.0f;
                            // Subtle tight neon halo (~3px around dot)
                            nvgBeginPath(vg);
                            nvgCircle(vg, dx, dy, 5.5f);
                            nvgFillPaint(vg, nvgRadialGradient(vg, dx, dy, 1.8f, 5.5f,
                                                               nvgRGBAf(gr, gg, gb, 0.34f),
                                                               nvgRGBAf(gr, gg, gb, 0.0f)));
                            nvgFill(vg);
                            // Simple crisp dot
                            nvgBeginPath(vg);
                            nvgCircle(vg, dx, dy, 2.2f);
                            nvgFillColor(vg, nvgRGBAf(0.95f, 0.98f, 1.0f, 0.94f));
                            nvgFill(vg);
                        }
                    } else if (dock->items[i].demands_attention) {
                        nvgBeginPath(vg);
                        nvgCircle(vg, cx, dot_y, 2.8f);
                        nvgFillColor(vg, nvgRGBAf(1.0f, 0.45f, 0.10f, 0.98f));
                        nvgFill(vg);
                    } else if (wcount <= 1) {
                        nvgBeginPath(vg);
                        nvgCircle(vg, cx, dot_y, 2.1f);
                        nvgFillColor(vg, nvgRGBAf(dock->items[i].is_pinned ? 1.0f : 0.75f, 1.0f, 1.0f, 0.86f));
                        nvgFill(vg);
                    } else {
                        int nd = wcount >= 3 ? 3 : 2;
                        float step = 5.5f;
                        float start = cx - (nd - 1) * step * 0.5f;
                        for (int d = 0; d < nd; d++) {
                            nvgBeginPath(vg);
                            nvgCircle(vg, start + d * step, dot_y, 1.8f);
                            nvgFillColor(vg, nvgRGBAf(dock->items[i].is_pinned ? 1.0f : 0.75f, 1.0f, 1.0f, 0.86f));
                            nvgFill(vg);
                        }
                    }
                }

                if (dock->mouse_over_dock &&
                    (!is_clipped_item || (dock->mouse_x >= scroll_clip_x && dock->mouse_x <= scroll_clip_x + scroll_clip_w))) {
                    double half = w * 0.5;
                    if (fabs(dock->mouse_x - cx) <= half + DOCK_GAP * 0.5 &&
                        dock->items[i].current_scale >= best_scale) {
                        best_scale = dock->items[i].current_scale;
                        dock->hovered_index = i;
                    }
                }
                if (is_clipped_item) {
                    nvgRestore(vg);
                }
            }

            if (has_mp_dock && mp_draw_x >= 0.0 && dock->server && dock->server->music_pill) {
                double sep_x = (mp_pos == MUSIC_PILL_POS_DOCK_LEFT) ? left_sep_x : right_sep_x;
                if (sep_x >= 0.0) {
                    if (is_3d) {
                        // Perspective-etched Leopard-style divider on the 3D glass shelf
                        float slant = (mp_pos == MUSIC_PILL_POS_DOCK_LEFT) ? -4.5f : 4.5f;
                        nvgBeginPath(vg);
                        nvgMoveTo(vg, (float)sep_x, (float)(shelf_top_y + 2.0));
                        nvgLineTo(vg, (float)sep_x + slant, (float)(shelf_rim_y - 1.0));
                        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.34f * fop));
                        nvgStrokeWidth(vg, 1.2f);
                        nvgStroke(vg);
                        nvgBeginPath(vg);
                        nvgMoveTo(vg, (float)sep_x + 1.4f, (float)(shelf_top_y + 2.0));
                        nvgLineTo(vg, (float)sep_x + slant + 1.4f, (float)(shelf_rim_y - 1.0));
                        nvgStrokeColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.35f * fop));
                        nvgStrokeWidth(vg, 1.0f);
                        nvgStroke(vg);
                    } else {
                        nvgBeginPath(vg);
                        nvgRect(vg, (float)sep_x, (float)(pill_local_y + 12.0), 1.0f, (float)(pill_h - 24.0));
                        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.20f));
                        nvgFill(vg);
                    }
                }
                double mp_h = is_3d ? (double)base : (pill_h - 12.0);
                if (mp_h < 36.0) mp_h = 36.0;
                double mp_local_y = is_3d ? (icon_bottom - mp_h) : (pill_local_y + (pill_h - mp_h) * 0.5);
                double mp_screen_y = (dock->screen_height - dock->buffer_height) + mp_local_y;
                dock->server->music_pill->dock_pill_x = mp_draw_x;
                dock->server->music_pill->dock_pill_y = mp_screen_y;
                dock->server->music_pill->dock_pill_w = mp_w;
                dock->server->music_pill->dock_pill_h = mp_h;
                music_pill_render_dock(dock->server->music_pill, vg, mp_draw_x, mp_local_y, mp_w, mp_h);
            } else if (dock->server && dock->server->music_pill) {
                dock->server->music_pill->dock_pill_w = 0;
            }

            if (drag_draw_idx >= 0) {
                float w = (float)(dock->items[drag_draw_idx].width * 1.10);
                float cx = (float)dock->drag_current_x;
                float cy = (float)(icon_bottom - w * 0.5 - 6.0);
                nvg_draw_dock_item_icon(vg, cx, cy, w, &dock->items[drag_draw_idx]);
            }

            if (!dock->is_dragging && !dock->ext_drag_active && dock->mouse_over_dock && dock->hovered_index >= 0) {
                dock_item_t *hitem = &dock->items[dock->hovered_index];
                char tip[96];
                if (hitem->window_count >= 2) {
                    snprintf(tip, sizeof(tip), "%s (%d)", hitem->name, hitem->window_count);
                } else {
                    snprintf(tip, sizeof(tip), "%s", hitem->name);
                }
                nvg_draw_dock_tooltip(vg, dock, tip, (float)hitem->center_x,
                                      (float)(is_3d ? (shelf_top_y - 2.0) : (is_plank ? (icon_bottom - hitem->width - 8.0) : pill_local_y)));
            }

            static char s_prev_theme[32] = "";
            bool theme_changed = (strcmp(s_prev_theme, dock->server->config.dock_theme) != 0);
            if (theme_changed) {
                snprintf(s_prev_theme, sizeof(s_prev_theme), "%s", dock->server->config.dock_theme);
                s_dock_prev_dw = 0;
            }
            double dmg_x = is_3d ? table_bottom_x : draw_pill_x;
            double dmg_w = is_3d ? table_bottom_w : draw_pill_w;
            int cur_dx = (int)floor(dmg_x) - 120;
            int cur_rx = (int)ceil(dmg_x + dmg_w) + 120;
            if (cur_dx < 0) cur_dx = 0;
            if (cur_rx > dock->nvg_buf->width) cur_rx = dock->nvg_buf->width;
            int u_x0 = cur_dx, u_x1 = cur_rx;
            if (s_dock_prev_dw > 0) {
                if (s_dock_prev_dx < u_x0) u_x0 = s_dock_prev_dx;
                if (s_dock_prev_dx + s_dock_prev_dw > u_x1) u_x1 = s_dock_prev_dx + s_dock_prev_dw;
            }
            if (u_x0 < 0) u_x0 = 0;
            if (u_x1 > dock->nvg_buf->width) u_x1 = dock->nvg_buf->width;
            int u_w = u_x1 - u_x0;
            s_dock_prev_dx = cur_dx;
            s_dock_prev_dw = cur_rx - cur_dx;

            if (!theme_changed && u_w > 0 && u_w < dock->nvg_buf->width) {
                nvg_buffer_end_damage(dock->nvg_buf, dock->scene_buffer, u_x0, 0, u_w, dock->nvg_buf->height);
            } else {
                nvg_buffer_end(dock->nvg_buf, dock->scene_buffer);
            }
            dock_apply_slide(dock);
            if (dock->server && dock->server->topbar && topbar_is_merged(dock->server->topbar)) {
                int want_h = (int)lround(dock->pill_height);
                if (want_h < 28) want_h = 28;
                if (want_h > 84) want_h = 84;
                if (dock->server->topbar->height != want_h) {
                    topbar_render(dock->server->topbar);
                }
            }
            return;
        }
    }

    // --- Cairo fallback (only if NanoVG unavailable or music pill embedded in dock) ---
}

static void dock_render_context_menu(aurade_dock_t *dock) {
    if (!dock || !dock->menu_nvg_buf || !dock->menu_scene_buffer) return;

    if (dock->menu_nvg_buf && nvg_renderer_available()) {
        NVGcontext *vg = nvg_buffer_begin(dock->menu_nvg_buf);
        if (vg) {
            if (dock->menu_open && dock->menu_row_count > 0) {
                float mw = (float)dock->menu_w;
                float mh = (float)dock->menu_h;
                float off = 10.0f;
                const style_rule_t *sr_m = dock->server ? styles_get(dock->server->styles, "dock-menu", STYLE_STATE_NORMAL) : NULL;
                const style_rule_t *sr_mh = dock->server ? styles_get(dock->server->styles, "dock-menu-item", STYLE_STATE_HOVER) : NULL;
                float mr = (sr_m && sr_m->has_border_radius) ? sr_m->border_radius : 10.0f;
                style_color_t mbg = (sr_m && sr_m->has_bg) ? sr_m->bg : (style_color_t){0.12f, 0.13f, 0.16f, 0.88f};
                style_color_t mbd = (sr_m && sr_m->has_border_color) ? sr_m->border_color : (style_color_t){1.0f, 1.0f, 1.0f, 0.18f};
                style_color_t mtx = (sr_m && sr_m->has_color) ? sr_m->color : (style_color_t){1.0f, 1.0f, 1.0f, 0.96f};
                style_color_t mhv = (sr_mh && sr_mh->has_bg) ? sr_mh->bg : (style_color_t){0.18f, 0.48f, 0.94f, 0.90f};
                nvg_draw_drop_shadow(vg, off, off, mw, mh, mr, 10.0f, 0.40f);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, off, off, mw, mh, mr);
                nvgFillColor(vg, nvgRGBAf(mbg.r, mbg.g, mbg.b, mbg.a));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(mbd.r, mbd.g, mbd.b, mbd.a));
                nvgStrokeWidth(vg, (sr_m && sr_m->has_border_width) ? sr_m->border_width : 1.0f);
                nvgStroke(vg);

                float curr_y = 6.0f;
                for (int r = 0; r < dock->menu_row_count; r++) {
                    if (dock->menu_rows[r].is_separator) {
                        nvgBeginPath(vg);
                        nvgRect(vg, off + 8.0f, off + curr_y + 3.0f, mw - 16.0f, 1.0f);
                        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.15f));
                        nvgFill(vg);
                        curr_y += 7.0f;
                    } else {
                        if (r == dock->menu_hover_row) {
                            nvgBeginPath(vg);
                            nvgRoundedRect(vg, off + 5.0f, off + curr_y, mw - 10.0f, 24.0f, 6.0f);
                            nvgFillColor(vg, nvgRGBAf(mhv.r, mhv.g, mhv.b, mhv.a));
                            nvgFill(vg);
                        }
                        nvg_draw_text(vg, dock->menu_rows[r].label, 12.0f, false,
                                      mtx.r, mtx.g, mtx.b, mtx.a, off + 14.0f, off + curr_y + 12.0f, false, true);
                        curr_y += 26.0f;
                    }
                }
            }
            nvg_buffer_end(dock->menu_nvg_buf, dock->menu_scene_buffer);
            return;
        }
    }

}

bool dock_context_menu_is_open(aurade_dock_t *dock) {
    return dock && dock->menu_open;
}

void dock_close_context_menu(aurade_dock_t *dock) {
    if (!dock || !dock->menu_open) return;
    dock->menu_open = false;
    dock->menu_item_index = -1;
    dock->menu_hover_row = -1;
    if (dock->menu_scene_buffer) {
        wlr_scene_node_set_enabled(&dock->menu_scene_buffer->node, false);
    }
    if (dock->server) schedule_all_outputs(dock->server);
}

void dock_open_context_menu(aurade_dock_t *dock, int item_index) {
    if (!dock || item_index < 0 || item_index >= dock->item_count) return;

    dock_item_t *item = &dock->items[item_index];
    dock->menu_item_index = item_index;
    dock->menu_hover_row = -1;

    int rows = 0;
    if (strcmp(item->name, "Launchpad") == 0) {
        dock->menu_rows[rows].action = DOCK_MENU_ACT_LAUNCHPAD;
        snprintf(dock->menu_rows[rows].label, sizeof(dock->menu_rows[rows].label), "Open Launchpad");
        dock->menu_rows[rows].is_separator = false;
        rows++;
    } else {
        dock->menu_rows[rows].action = DOCK_MENU_ACT_NEW_WINDOW;
        snprintf(dock->menu_rows[rows].label, sizeof(dock->menu_rows[rows].label), "%s",
                 item->is_running ? "New Window" : "Open");
        dock->menu_rows[rows].is_separator = false;
        rows++;

        dock->menu_rows[rows].action = DOCK_MENU_ACT_NONE;
        dock->menu_rows[rows].label[0] = '\0';
        dock->menu_rows[rows].is_separator = true;
        rows++;

        if (item->is_pinned) {
            dock->menu_rows[rows].action = DOCK_MENU_ACT_UNPIN;
            snprintf(dock->menu_rows[rows].label, sizeof(dock->menu_rows[rows].label), "Unpin from Dock");
            dock->menu_rows[rows].is_separator = false;
            rows++;
        } else {
            dock->menu_rows[rows].action = DOCK_MENU_ACT_KEEP_IN_DOCK;
            snprintf(dock->menu_rows[rows].label, sizeof(dock->menu_rows[rows].label), "Keep in Dock");
            dock->menu_rows[rows].is_separator = false;
            rows++;
        }

        if (item->is_running) {
            dock->menu_rows[rows].action = DOCK_MENU_ACT_NONE;
            dock->menu_rows[rows].label[0] = '\0';
            dock->menu_rows[rows].is_separator = true;
            rows++;

            dock->menu_rows[rows].action = DOCK_MENU_ACT_QUIT;
            snprintf(dock->menu_rows[rows].label, sizeof(dock->menu_rows[rows].label), "Quit");
            dock->menu_rows[rows].is_separator = false;
            rows++;
        }
    }

    dock->menu_rows[rows].action = DOCK_MENU_ACT_NONE;
    dock->menu_rows[rows].label[0] = '\0';
    dock->menu_rows[rows].is_separator = true;
    rows++;

    dock->menu_rows[rows].action = DOCK_MENU_ACT_CYCLE_THEME;
    const char *tname = "Modern";
    if (dock_is_3d(dock)) tname = "3D Glass";
    else if (dock_is_plank(dock)) tname = "Plank";
    snprintf(dock->menu_rows[rows].label, sizeof(dock->menu_rows[rows].label), "Theme: %s", tname);
    dock->menu_rows[rows].is_separator = false;
    rows++;

    dock->menu_row_count = rows;

    double mw = 170.0;
    double total_h = 12.0; // pad_v * 2 (6.0 + 6.0)
    for (int r = 0; r < rows; r++) {
        total_h += dock->menu_rows[r].is_separator ? 7.0 : 26.0;
    }

    dock->menu_w = mw;
    dock->menu_h = total_h;

    double off = 10.0;
    if (dock->lp_custom_icon) {
        aura_image_unref(dock->lp_custom_icon);
        dock->lp_custom_icon = NULL;
    }
    if (dock->menu_nvg_buf) {
        nvg_buffer_resize(dock->menu_nvg_buf, (int)ceil(mw + off * 2.0), (int)ceil(total_h + off * 2.0));
    }

    dock_pos_t dpos = dock_effective_pos(dock);
    double mx, my;
    if (dpos == DOCK_POS_ENUM_LEFT) {
        mx = dock_pill_left(dock) + dock->pill_width + 10.0;
        my = item->center_y - total_h * 0.5;
    } else if (dpos == DOCK_POS_ENUM_RIGHT) {
        mx = dock_pill_left(dock) - mw - 10.0;
        my = item->center_y - total_h * 0.5;
    } else {
        mx = item->center_x - mw / 2.0;
        double pill_top = dock_pill_top(dock);
        my = pill_top - total_h - 10.0;
    }
    if (mx < 12.0) mx = 12.0;
    if (mx + mw > dock->screen_width - 12.0) mx = dock->screen_width - 12.0 - mw;
    if (my < 35.0) my = 35.0;
    if (my + total_h > dock->screen_height - 12.0) my = dock->screen_height - 12.0 - total_h;

    dock->menu_x = mx;
    dock->menu_y = my;

    wlr_scene_node_set_position(&dock->menu_scene_buffer->node, (int)(mx - off), (int)(my - off));
    wlr_scene_node_set_enabled(&dock->menu_scene_buffer->node, true);
    wlr_scene_node_raise_to_top(&dock->menu_scene_buffer->node);
    dock->menu_open = true;

    dock_render_context_menu(dock);
    if (dock->server) schedule_all_outputs(dock->server);
}

bool dock_handle_context_click(aurade_dock_t *dock, double x, double y) {
    if (!dock || !dock->enabled) return false;
    if (dock->mc_progress > 0.05) return false;
    if (dock->hide_progress > 0.8 || (dock->hide_target && dock->hide_progress > 0.05)) return false;

    dock_handle_motion(dock, x, y);

    bool vert = dock_is_vertical(dock);
    double icon_bottom = dock_icon_bottom(dock);
    for (int i = 0; i < dock->item_count; i++) {
        double half = dock->items[i].width / 2.0;
        if (half <= 0.0) continue;
        bool hit = vert
            ? (y >= dock->pill_y && y <= dock->pill_y + dock->pill_height &&
               fabs(x - dock->items[i].center_x) <= half + 2.0 && fabs(y - dock->items[i].center_y) <= half + 2.0)
            : (fabs(x - dock->items[i].center_x) <= half + 1.0 &&
               y <= icon_bottom + 4.0 &&
               y >= icon_bottom - dock->items[i].width - 2.0);
        if (hit) {
            dock_open_context_menu(dock, i);
            return true;
        }
    }

    if (dock_pointer_owns(dock, x, y) && dock->item_count > 0) {
        dock_open_context_menu(dock, 0);
        return true;
    }

    if (dock->menu_open) {
        dock_close_context_menu(dock);
    }
    return false;
}

bool dock_handle_context_menu_click(aurade_dock_t *dock, double x, double y) {
    if (!dock || !dock->menu_open) return false;
    if (x < dock->menu_x || x > dock->menu_x + dock->menu_w ||
        y < dock->menu_y || y > dock->menu_y + dock->menu_h) {
        return false;
    }

    double local_y = y - dock->menu_y - 6.0;
    double curr_y = 0.0;
    int clicked_row = -1;
    for (int r = 0; r < dock->menu_row_count; r++) {
        double row_h = dock->menu_rows[r].is_separator ? 7.0 : 26.0;
        if (local_y >= curr_y && local_y < curr_y + row_h) {
            if (!dock->menu_rows[r].is_separator) {
                clicked_row = r;
            }
            break;
        }
        curr_y += row_h;
    }

    if (clicked_row < 0 || dock->menu_item_index < 0 || dock->menu_item_index >= dock->item_count) {
        dock_close_context_menu(dock);
        return true;
    }

    dock_menu_action_t act = dock->menu_rows[clicked_row].action;
    int idx = dock->menu_item_index;
    dock_item_t *item = &dock->items[idx];

    switch (act) {
        case DOCK_MENU_ACT_NEW_WINDOW:
            if (item->exec[0] != '\0') {
                app_launch_command(item->exec);
            }
            break;
        case DOCK_MENU_ACT_LAUNCHPAD:
            if (dock->server && dock->server->launchpad && dock->server->launchpad->active) {
                server_close_overlay(dock->server);
                break;
            }
            server_handle_gesture_begin(dock->server, ACTION_LAUNCHPAD);
            dock->server->gesture_progress = 0.001;
            dock->server->gesture_in_progress = false;
            dock->server->gesture_animating = true;
            dock->server->gesture_is_closing = false;
            spring_simulation_start(&dock->server->gesture_spring, &dock->server->config.spring,
                                    0.0, 1.0, 0.0);
            launchpad_update_progress(dock->server->launchpad, 0.001);
            schedule_all_outputs(dock->server);
            break;
        case DOCK_MENU_ACT_UNPIN: {
            if (item->is_running) {
                item->is_pinned = false;
            } else {
                if (item->icon_surface) {
                    aura_image_unref(item->icon_surface);
                    item->icon_surface = NULL;
                }
                for (int j = idx; j < dock->item_count - 1; j++) {
                    dock->items[j] = dock->items[j + 1];
                }
                dock->item_count--;
            }
            dock_save_pinned(dock);
            dock_update_running_state(dock);
            dock_render(dock);
            if (dock->server && dock->server->launchpad) {
                launchpad_refresh(dock->server->launchpad);
            }
            break;
        }
        case DOCK_MENU_ACT_KEEP_IN_DOCK:
            item->is_pinned = true;
            dock_save_pinned(dock);
            dock_update_running_state(dock);
            dock_render(dock);
            if (dock->server && dock->server->launchpad) {
                launchpad_refresh(dock->server->launchpad);
            }
            break;
        case DOCK_MENU_ACT_QUIT: {
            aurade_view_t *view, *tmp;
            wl_list_for_each_safe(view, tmp, &dock->server->views, link) {
                if (view_matches_dock_item(view, item)) {
                    view_close(view);
                }
            }
            dock_update_running_state(dock);
            dock_render(dock);
            break;
        }
        case DOCK_MENU_ACT_CYCLE_THEME: {
            if (dock->server) {
                if (dock_is_3d(dock)) {
                    snprintf(dock->server->config.dock_theme, sizeof(dock->server->config.dock_theme), "%s", DOCK_THEME_PLANK);
                } else if (dock_is_plank(dock)) {
                    snprintf(dock->server->config.dock_theme, sizeof(dock->server->config.dock_theme), "%s", DOCK_THEME_MODERN);
                } else {
                    snprintf(dock->server->config.dock_theme, sizeof(dock->server->config.dock_theme), "%s", DOCK_THEME_TABLE_3D);
                }
                config_save(&dock->server->config, NULL);
                dock_apply_slide(dock);
                dock_render(dock);
                if (dock->server) schedule_all_outputs(dock->server);
            }
            break;
        }
        default:
            break;
    }

    dock_close_context_menu(dock);
    return true;
}

void dock_handle_motion(aurade_dock_t *dock, double mouse_x, double mouse_y) {
    if (!dock) return;
    if (!dock->enabled) {
        dock->mouse_over_dock = false;
        return;
    }

    if (dock->menu_open) {
        int prev_hover = dock->menu_hover_row;
        int new_hover = -1;
        if (mouse_x >= dock->menu_x && mouse_x <= dock->menu_x + dock->menu_w &&
            mouse_y >= dock->menu_y && mouse_y <= dock->menu_y + dock->menu_h) {
            double local_y = mouse_y - dock->menu_y - 6.0;
            double curr_y = 0.0;
            for (int r = 0; r < dock->menu_row_count; r++) {
                double row_h = dock->menu_rows[r].is_separator ? 7.0 : 26.0;
                if (local_y >= curr_y && local_y < curr_y + row_h) {
                    if (!dock->menu_rows[r].is_separator) {
                        new_hover = r;
                    }
                    break;
                }
                curr_y += row_h;
            }
        }
        if (new_hover != prev_hover) {
            dock->menu_hover_row = new_hover;
            dock_render_context_menu(dock);
        }
    }

    if (dock->drag_candidate_index >= 0) {
        double dist = hypot(mouse_x - dock->drag_start_x, mouse_y - dock->drag_start_y);
        if (!dock->is_dragging && dist > 6.0) {
            dock->is_dragging = true;
            dock->drag_index = dock->drag_candidate_index;
            dock->drag_orig_pinned = dock->items[dock->drag_index].is_pinned;
        }
        if (dock->is_dragging && dock->drag_index >= 0 && dock->drag_index < dock->item_count) {
            bool vert = dock_is_vertical(dock);
            dock->drag_current_x = mouse_x;
            dock->drag_current_y = mouse_y;
            double drag_pos = vert ? mouse_y : mouse_x;
            int idx = dock->drag_index;
            double step = (double)(dock->base_icon_size > 0 ? dock->base_icon_size : 52) + DOCK_GAP;
            int min_idx = (strcasecmp(dock->items[idx].name, "Launchpad") == 0) ? 0 : dock_min_pin_index(dock);
            bool swapped = false;

            if (dock->drag_orig_pinned) {
                while (idx > min_idx && dock->items[idx - 1].is_pinned &&
                       drag_pos < (vert ? dock->items[idx - 1].center_y : dock->items[idx - 1].center_x)) {
                    dock_item_t tmp = dock->items[idx];
                    dock->items[idx] = dock->items[idx - 1];
                    dock->items[idx - 1] = tmp;
                    dock->items[idx].slot_shift -= step;
                    idx--;
                    dock->drag_index = idx;
                    dock->drag_candidate_index = idx;
                    swapped = true;
                }
                while (idx < dock->item_count - 1 && dock->items[idx + 1].is_pinned &&
                       drag_pos > (vert ? dock->items[idx + 1].center_y : dock->items[idx + 1].center_x)) {
                    dock_item_t tmp = dock->items[idx];
                    dock->items[idx] = dock->items[idx + 1];
                    dock->items[idx + 1] = tmp;
                    dock->items[idx].slot_shift += step;
                    idx++;
                    dock->drag_index = idx;
                    dock->drag_candidate_index = idx;
                    swapped = true;
                }
            } else {
                while (idx > min_idx &&
                       drag_pos < (vert ? dock->items[idx - 1].center_y : dock->items[idx - 1].center_x)) {
                    if (dock->items[idx - 1].is_pinned) {
                        dock->items[idx].is_pinned = true;
                    }
                    dock_item_t tmp = dock->items[idx];
                    dock->items[idx] = dock->items[idx - 1];
                    dock->items[idx - 1] = tmp;
                    dock->items[idx].slot_shift -= step;
                    idx--;
                    dock->drag_index = idx;
                    dock->drag_candidate_index = idx;
                    swapped = true;
                }
                while (idx < dock->item_count - 1 &&
                       drag_pos > (vert ? dock->items[idx + 1].center_y : dock->items[idx + 1].center_x)) {
                    if (dock->items[idx].is_pinned && !dock->items[idx + 1].is_pinned) {
                        dock->items[idx].is_pinned = false;
                    }
                    dock_item_t tmp = dock->items[idx];
                    dock->items[idx] = dock->items[idx + 1];
                    dock->items[idx + 1] = tmp;
                    dock->items[idx].slot_shift += step;
                    idx++;
                    dock->drag_index = idx;
                    dock->drag_candidate_index = idx;
                    swapped = true;
                }
                if (dock->items[idx].is_pinned && idx == dock->item_count - 1 &&
                    drag_pos > (vert ? dock->items[idx].center_y : dock->items[idx].center_x) + step * 0.5) {
                    dock->items[idx].is_pinned = false;
                    swapped = true;
                }
            }
            if (swapped) {
                dock->needs_render = true;
                if (dock->server) schedule_all_outputs(dock->server);
            }
        }
    }

    bool was_over = dock->mouse_over_dock;
    dock_pos_t dpos = dock_effective_pos(dock);
    bool vert = (dpos == DOCK_POS_ENUM_LEFT || dpos == DOCK_POS_ENUM_RIGHT);
    bool near_edge = dock_near_reveal_edge(dock, mouse_x, mouse_y);

    double extra_hr = was_over ? dock_headroom(dock) : 0.0;
    bool in_pill_bounds = false;
    if (dpos == DOCK_POS_ENUM_LEFT) {
        in_pill_bounds = (mouse_x >= 0.0 &&
                          mouse_x <= dock->pill_x + dock->pill_width + extra_hr + 10.0 &&
                          mouse_y >= dock->pill_y - 10.0 &&
                          mouse_y <= dock->pill_y + dock->pill_height + 10.0);
    } else if (dpos == DOCK_POS_ENUM_RIGHT) {
        in_pill_bounds = (mouse_x >= dock->pill_x - extra_hr - 10.0 &&
                          mouse_x <= (double)dock->screen_width &&
                          mouse_y >= dock->pill_y - 10.0 &&
                          mouse_y <= dock->pill_y + dock->pill_height + 10.0);
    } else {
        in_pill_bounds = (mouse_x >= dock->pill_x - 10.0 &&
                          mouse_x <= dock->pill_x + dock->pill_width + 10.0 &&
                          mouse_y >= dock->pill_y - extra_hr &&
                          mouse_y <= (double)dock->screen_height);
    }
    bool over = !dock->hide_target && in_pill_bounds;

    double dx = mouse_x - dock->mouse_x;
    double dy = mouse_y - dock->mouse_y;
    dock->mouse_x = mouse_x;
    dock->mouse_y = mouse_y;

    if (dock->server && dock->server->launchpad &&
        (dock->server->launchpad->active || dock->server->gesture_mode == GESTURE_MODE_LAUNCHPAD)) {
        dock_request_visible(dock, true);
    } else if (dock->autohide) {
        dock_request_visible(dock, near_edge || over);
    } else if (dock->intellihide) {
        bool overlaps = dock_intersects_window(dock);
        if (overlaps) {
            dock_request_visible(dock, near_edge || over);
        } else {
            dock_request_visible(dock, true);
        }
    }

    if (!dock->hide_target && in_pill_bounds) {
        over = true;
    }
    dock->mouse_over_dock = over;

    if (over || was_over || dock->is_dragging) {
        bool mag_on = dock_magnification_enabled(dock);
        bool need_draw = (over != was_over || dock->is_dragging);
        if (!need_draw && mag_on) {
            need_draw = (fabs(dx) >= 1.2 || fabs(dy) >= 1.2);
        } else if (!need_draw && over) {
            int new_hov = -1;
            for (int i = 0; i < dock->item_count; i++) {
                double half_w = dock->items[i].width * 0.5 + 4.0;
                double dist_axis = vert ? fabs(mouse_y - dock->items[i].center_y)
                                        : fabs(mouse_x - dock->items[i].center_x);
                if (dist_axis <= half_w) {
                    new_hov = i;
                    break;
                }
            }
            need_draw = (new_hov != dock->hovered_index);
        }
        if (need_draw) {
            dock->needs_render = true;
            if (dock->server) schedule_all_outputs(dock->server);
        }
    }

    if (dock->server && dock->server->music_pill) {
        if (music_pill_handle_dock_motion(dock->server->music_pill, mouse_x, mouse_y)) {
            dock->needs_render = true;
            if (dock->server) schedule_all_outputs(dock->server);
        }
    }
}

static int cmp_views_by_id(const void *a, const void *b) {
    const aurade_view_t *va = *(const aurade_view_t **)a;
    const aurade_view_t *vb = *(const aurade_view_t **)b;
    if (va->id != vb->id) {
        return (va->id < vb->id) ? -1 : 1;
    }
    return (va < vb) ? -1 : (va > vb ? 1 : 0);
}

static void activate_item(aurade_dock_t *dock, dock_item_t *item) {
    if (strcmp(item->name, "Launchpad") == 0) {
        if (dock->server && dock->server->launchpad && dock->server->launchpad->active) {
            server_close_overlay(dock->server);
            return;
        }
        server_handle_gesture_begin(dock->server, ACTION_LAUNCHPAD);
        dock->server->gesture_progress = 0.001;
        dock->server->gesture_in_progress = false;
        dock->server->gesture_animating = true;
        dock->server->gesture_is_closing = false;
        spring_simulation_start(&dock->server->gesture_spring, &dock->server->config.spring,
                                0.0, 1.0, 0.0);
        launchpad_update_progress(dock->server->launchpad, 0.001);
        schedule_all_outputs(dock->server);
        return;
    }

    // Clicking a running app's icon focuses (or unminimises) it instead of
    // spawning a duplicate window. If multiple windows exist, cycle through all of them.
    aurade_view_t *views[24];
    int count = find_running_views(dock, item, views, 24);
    if (count > 0) {
        // Sort views into a stable order by ID so cycling visits every window sequentially.
        qsort(views, count, sizeof(aurade_view_t *), cmp_views_by_id);

        aurade_view_t *current_focused = dock->server->focused_view;
        int focused_idx = -1;
        for (int v = 0; v < count; v++) {
            if (views[v] == current_focused) {
                focused_idx = v;
                break;
            }
        }

        int target_idx = 0;
        if (focused_idx >= 0 && count > 1) {
            // Already focused on one of this app's windows! Cycle to the next window!
            target_idx = (focused_idx + 1) % count;
        } else {
            // If none of this app's windows are currently focused, pick the most recently
            // active one among them
            aurade_view_t *mru_view = NULL;
            aurade_view_t *v;
            wl_list_for_each(v, &dock->server->views, link) {
                for (int i = 0; i < count; i++) {
                    if (views[i] == v) {
                        mru_view = v;
                        break;
                    }
                }
                if (mru_view) break;
            }
            if (mru_view) {
                for (int i = 0; i < count; i++) {
                    if (views[i] == mru_view) {
                        target_idx = i;
                        break;
                    }
                }
            }
        }

        aurade_view_t *target = views[target_idx];
        if (target->workspace != dock->server->current_workspace) {
            server_switch_workspace(dock->server, target->workspace, true);
        }
        if (target->minimized) {
            view_restore(target);
        }
        view_focus(target);
        if (dock->server) schedule_all_outputs(dock->server);
        return;
    }

    if (item->exec[0] != '\0') {
        item->is_bouncing = true;
        item->bounce_offset = 0.0;
        item->bounce_vel = -420.0;
        item->bounce_count = 0;
        if (dock->server) schedule_all_outputs(dock->server);
        app_launch_command(item->exec);
    }
}

bool dock_handle_press(aurade_dock_t *dock, double x, double y) {
    if (!dock || !dock->enabled) return false;

    if (dock->menu_open) {
        if (dock_handle_context_menu_click(dock, x, y)) {
            return true;
        }
        dock_close_context_menu(dock);
    }

    if (dock->mc_progress > 0.05) return false;
    if (dock->hide_progress > 0.8 || (dock->hide_target && dock->hide_progress > 0.05)) return false;

    dock_handle_motion(dock, x, y);
    if (!dock->enabled) return false;

    if (dock->server && dock->server->music_pill) {
        if (music_pill_handle_dock_click(dock->server->music_pill, x, y)) {
            dock_render(dock);
            return true;
        }
    }

    dock->drag_candidate_index = -1;
    dock->drag_index = -1;
    dock->is_dragging = false;

    bool vert = dock_is_vertical(dock);
    double icon_bottom = dock_icon_bottom(dock);
    for (int i = 0; i < dock->item_count; i++) {
        double half = dock->items[i].width / 2.0;
        if (half <= 0.0) continue;
        bool hit = vert
            ? (y >= dock->pill_y && y <= dock->pill_y + dock->pill_height &&
               fabs(x - dock->items[i].center_x) <= half + 2.0 && fabs(y - dock->items[i].center_y) <= half + 2.0)
            : (fabs(x - dock->items[i].center_x) <= half + 1.0 &&
               y <= icon_bottom + 4.0 &&
               y >= icon_bottom - dock->items[i].width - 2.0);
        if (hit) {
            dock->drag_candidate_index = i;
            dock->drag_start_x = x;
            dock->drag_start_y = y;
            dock->drag_current_x = x;
            dock->drag_current_y = y;
            return true;
        }
    }

    double pill_left = dock_pill_left(dock);
    double pill_top = dock_pill_top(dock);
    if (x >= pill_left && x <= pill_left + dock->pill_width &&
        y >= pill_top && y <= pill_top + dock->pill_height) {
        return true;
    }
    return false;
}

bool dock_handle_release(aurade_dock_t *dock, double x, double y) {
    if (!dock || !dock->enabled) return false;

    if (dock->is_dragging) {
        bool promoted = (dock->drag_index >= 0 && dock->drag_index < dock->item_count &&
                         !dock->drag_orig_pinned && dock->items[dock->drag_index].is_pinned);
        dock->is_dragging = false;
        dock->drag_candidate_index = -1;
        dock->drag_index = -1;
        dock->drag_orig_pinned = false;
        dock_save_pinned(dock);
        dock_render(dock);
        if (promoted && dock->server && dock->server->launchpad) {
            launchpad_refresh(dock->server->launchpad);
        }
        return true;
    }

    if (dock->mc_progress > 0.05) return false;
    if (dock->hide_progress > 0.8 || (dock->hide_target && dock->hide_progress > 0.05)) return false;

    if (dock->drag_candidate_index >= 0) {
        int idx = dock->drag_candidate_index;
        dock->drag_candidate_index = -1;
        dock->drag_index = -1;
        dock->is_dragging = false;
        if (idx < dock->item_count) {
            activate_item(dock, &dock->items[idx]);
            dock_render(dock);
        }
        return true;
    }

    double pill_left = dock_pill_left(dock);
    double pill_top = dock_pill_top(dock);
    if (x >= pill_left && x <= pill_left + dock->pill_width &&
        y >= pill_top && y <= pill_top + dock->pill_height) {
        return true;
    }
    return false;
}

bool dock_handle_click(aurade_dock_t *dock, double x, double y) {
    if (!dock || !dock->enabled) return false;
    if (dock->mc_progress > 0.05) return false;
    if (dock->hide_progress > 0.8 || (dock->hide_target && dock->hide_progress > 0.05)) return false;
    if (dock_handle_press(dock, x, y)) {
        return dock_handle_release(dock, x, y);
    }
    return false;
}

bool dock_handle_scroll(aurade_dock_t *dock, double delta_x, double delta_y) {
    if (!dock || !dock->enabled) return false;
    if (dock->mc_progress > 0.05) return false;
    if (dock->hide_progress > 0.8) return false;
    if (dock->scroll_max <= 0.5) return false;

    double d = dock_is_vertical(dock) ? delta_y : (fabs(delta_x) > 0.01 ? delta_x : delta_y);
    if (fabs(d) < 0.001) return false;

    dock->scroll_target += d * 2.4;
    if (dock->scroll_target < 0.0) dock->scroll_target = 0.0;
    if (dock->scroll_target > dock->scroll_max) dock->scroll_target = dock->scroll_max;
    dock->needs_render = true;
    if (dock->server) schedule_all_outputs(dock->server);
    return true;
}

void dock_destroy(aurade_dock_t *dock) {
    if (!dock) return;
    if (dock->anim_timer) {
        wl_event_source_remove(dock->anim_timer);
        dock->anim_timer = NULL;
    }
    for (int i = 0; i < dock->item_count; i++) {
        if (dock->items[i].icon_surface) {
            aura_image_unref(dock->items[i].icon_surface);
            dock->items[i].icon_surface = NULL;
        }
    }
    if (dock->lp_custom_icon) {
        aura_image_unref(dock->lp_custom_icon);
        dock->lp_custom_icon = NULL;
    }
    if (dock->menu_nvg_buf) {
        nvg_buffer_destroy(dock->menu_nvg_buf);
        dock->menu_nvg_buf = NULL;
    }
    if (dock->blur_node) {
        wlr_scene_node_destroy(&dock->blur_node->node);
        dock->blur_node = NULL;
    }
    if (dock->nvg_buf) {
        nvg_buffer_destroy(dock->nvg_buf);
        dock->nvg_buf = NULL;
    }
    free(dock);
}
