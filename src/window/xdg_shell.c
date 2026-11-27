#include "xdg_shell.h"
#include "../ext/extension.h"
#include "../render/cairo_buffer.h"
#include "../shell/topbar.h"
#include "../shell/dock.h"
#include "../shell/mission_control.h"
#include "../shell/widgets.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <math.h>
#include <sys/types.h>
#include <sys/stat.h>


#include "../shell/launchpad.h"

#include <wlr/types/wlr_subcompositor.h>

static void view_apply_geometry(aurade_view_t *view);
static void view_apply_decoration_request(aurade_view_t *view);

struct view_scale_data {
    aurade_view_t *view;
    double scale_x;
    double scale_y;
};

float view_get_target_opacity(aurade_view_t *view) {
    if (!view) return 1.0f;
    float win_op = (view->server && view->server->config.glass_windows.opacity > 0.05) ?
                   (float)view->server->config.glass_windows.opacity : 1.0f;

    if (view->server && view->server->config.window_rules_count > 0) {
        const char *app_id = view_get_app_id(view);
        const char *title = view_get_title(view);
        for (int i = 0; i < view->server->config.window_rules_count; i++) {
            const char *r_app = view->server->config.window_rules[i].app_id;
            const char *r_title = view->server->config.window_rules[i].title;
            double r_op = view->server->config.window_rules[i].opacity;
            if (r_op < 0.05) continue;

            bool app_match = false;
            if (r_app[0] != '\0' && app_id) {
                if (strcasecmp(app_id, r_app) == 0 || strcasestr(app_id, r_app) != NULL) {
                    app_match = true;
                }
            }
            bool title_match = false;
            if (r_title[0] != '\0' && title) {
                if (strcasestr(title, r_title) != NULL) {
                    title_match = true;
                }
            }

            if ((r_app[0] != '\0' && r_title[0] != '\0' && app_match && title_match) ||
                (r_app[0] != '\0' && r_title[0] == '\0' && app_match) ||
                (r_app[0] == '\0' && r_title[0] != '\0' && title_match)) {
                win_op = (float)r_op;
                break;
            }
        }
    }
    return win_op;
}

float view_effective_alpha(aurade_view_t *view) {
    if (!view) return 1.0f;
    float base = (view->anim_type != VIEW_ANIM_NONE) ? view->anim_alpha : 1.0f;
    return base * view_get_target_opacity(view);
}

static void view_scale_buffer_iterator(struct wlr_scene_buffer *scene_buffer,
                                       int sx, int sy, void *user_data) {
    (void)sx; (void)sy;
    struct view_scale_data *data = user_data;
    if (!scene_buffer) return;

    aurade_view_t *view = data->view;
    struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);

    bool is_scaled = (data->scale_x > 0.0 && data->scale_y > 0.0 &&
                      (fabs(data->scale_x - 1.0) >= 0.001 || fabs(data->scale_y - 1.0) >= 0.001));
    bool clip_to_ws = (view && view->server &&
                       fabs(view->server->workspace_offset) >= 0.5 &&
                       view->workspace >= 0 && view->workspace < MAX_WORKSPACES &&
                       view->scene_tree &&
                       view->scene_tree->node.parent == view->server->workspace_trees[view->workspace]);

    if (view && view->xdg_toplevel && view->xdg_toplevel->base &&
        scene_surface && scene_surface->surface) {
        struct wlr_surface *root_surf = view->xdg_toplevel->base->surface;
        struct wlr_surface *surf = scene_surface->surface;
        int orig_w = surf->current.width;
        int orig_h = surf->current.height;
        if (orig_w <= 0 || orig_h <= 0) return;

        struct wlr_box geo = view->xdg_toplevel->base->geometry;
        if (geo.width <= 0 || geo.height <= 0) {
            geo.x = 0;
            geo.y = 0;
            geo.width = view->width > 0 ? view->width : root_surf->current.width;
            geo.height = view->height > 0 ? view->height : root_surf->current.height;
        }

        // Compute surface position in root XDG surface coordinate space
        int surf_x = 0;
        int surf_y = 0;
        struct wlr_surface *walk = surf;
        while (walk && walk != root_surf) {
            struct wlr_subsurface *sub = wlr_subsurface_try_from_wlr_surface(walk);
            if (!sub) break;
            surf_x += sub->current.x;
            surf_y += sub->current.y;
            walk = sub->parent;
        }

        if (!is_scaled) {
            if (surf != root_surf) {
                struct wlr_subsurface *sub = wlr_subsurface_try_from_wlr_surface(surf);
                if (sub && scene_buffer->node.parent) {
                    struct wlr_scene_tree *sub_tree = scene_buffer->node.parent;
                    if (sub_tree->node.x != sub->current.x || sub_tree->node.y != sub->current.y) {
                        wlr_scene_node_set_position(&sub_tree->node, sub->current.x, sub->current.y);
                    }
                }
            }

            if (clip_to_ws) {
                int screen_w = view->server->screen_width > 0 ? view->server->screen_width : 1920;
                int screen_h = view->server->screen_height > 0 ? view->server->screen_height : 1080;
                int node_x = view->scene_tree->node.x;
                int node_y = view->scene_tree->node.y;
                int ws_rx1 = geo.x - node_x;
                int ws_ry1 = geo.y - node_y;
                int ws_rx2 = ws_rx1 + screen_w;
                int ws_ry2 = ws_ry1 + screen_h;

                int ix1 = surf_x > ws_rx1 ? surf_x : ws_rx1;
                int iy1 = surf_y > ws_ry1 ? surf_y : ws_ry1;
                int ix2 = (surf_x + orig_w) < ws_rx2 ? (surf_x + orig_w) : ws_rx2;
                int iy2 = (surf_y + orig_h) < ws_ry2 ? (surf_y + orig_h) : ws_ry2;

                if (ix1 > surf_x || iy1 > surf_y || ix2 < surf_x + orig_w || iy2 < surf_y + orig_h) {
                    int iw = ix2 - ix1;
                    int ih = iy2 - iy1;
                    if (iw <= 0 || ih <= 0) {
                        wlr_scene_buffer_set_dest_size(scene_buffer, 1, 1);
                        wlr_scene_buffer_set_opacity(scene_buffer, 0.0f);
                        wlr_scene_buffer_set_corner_radius(scene_buffer, 0);
                        return;
                    }
                    struct wlr_fbox base_src;
                    wlr_surface_get_buffer_source_box(surf, &base_src);
                    double sx_ratio = (orig_w > 0) ? (base_src.width / (double)orig_w) : 1.0;
                    double sy_ratio = (orig_h > 0) ? (base_src.height / (double)orig_h) : 1.0;
                    struct wlr_fbox src_box = {
                        .x = base_src.x + (ix1 - surf_x) * sx_ratio,
                        .y = base_src.y + (iy1 - surf_y) * sy_ratio,
                        .width = iw * sx_ratio,
                        .height = ih * sy_ratio,
                    };
                    wlr_scene_buffer_set_source_box(scene_buffer, &src_box);
                    wlr_scene_buffer_set_dest_size(scene_buffer, iw, ih);
                    wlr_scene_buffer_set_corner_radius(scene_buffer, 0);
                    float target_alpha = view_effective_alpha(view);
                    if (scene_buffer->opacity != target_alpha) {
                        wlr_scene_buffer_set_opacity(scene_buffer, target_alpha);
                    }
                    if (target_alpha < 0.999f) {
                        pixman_region32_t empty;
                        pixman_region32_init(&empty);
                        wlr_scene_buffer_set_opaque_region(scene_buffer, &empty);
                        pixman_region32_fini(&empty);
                    }
                    int off_x = ix1 - surf_x;
                    int off_y = iy1 - surf_y;
                    if (scene_buffer->node.x != off_x || scene_buffer->node.y != off_y) {
                        wlr_scene_node_set_position(&scene_buffer->node, off_x, off_y);
                    }
                    return;
                }
            }

            struct wlr_fbox base_src;
            wlr_surface_get_buffer_source_box(surf, &base_src);
            wlr_scene_buffer_set_source_box(scene_buffer, &base_src);
            wlr_scene_buffer_set_dest_size(scene_buffer, orig_w, orig_h);
            float target_alpha = view_effective_alpha(view);

            if (view->is_tiled && (geo.x == 0 && geo.y == 0) && surf == root_surf) {
                int max_r = (orig_w < orig_h ? orig_w : orig_h) / 4;
                int rad = 12;
                if (rad > max_r) rad = max_r;
                wlr_scene_buffer_set_corner_radius(scene_buffer, rad);
                if (target_alpha < 0.999f) {
                    pixman_region32_t empty;
                    pixman_region32_init(&empty);
                    wlr_scene_buffer_set_opaque_region(scene_buffer, &empty);
                    pixman_region32_fini(&empty);
                } else {
                    // Preserve interior opaque region so scenefx culls wallpaper/widgets
                    // behind opaque tiled windows while keeping rounded corners blended.
                    pixman_region32_t inset;
                    int iw_in = orig_w > 2 * rad ? orig_w - 2 * rad : 0;
                    int ih_in = orig_h > 2 * rad ? orig_h - 2 * rad : 0;
                    pixman_region32_init_rect(&inset, rad, rad, iw_in, ih_in);
                    pixman_region32_intersect(&inset, &inset, &surf->opaque_region);
                    wlr_scene_buffer_set_opaque_region(scene_buffer, &inset);
                    pixman_region32_fini(&inset);
                }
            } else {
                wlr_scene_buffer_set_corner_radius(scene_buffer, 0);
                if (target_alpha < 0.999f) {
                    pixman_region32_t empty;
                    pixman_region32_init(&empty);
                    wlr_scene_buffer_set_opaque_region(scene_buffer, &empty);
                    pixman_region32_fini(&empty);
                } else if (surf) {
                    wlr_scene_buffer_set_opaque_region(scene_buffer, &surf->opaque_region);
                }
            }

            if (scene_buffer->opacity != target_alpha) {
                wlr_scene_buffer_set_opacity(scene_buffer, target_alpha);
            }
            if (scene_buffer->node.x != 0 || scene_buffer->node.y != 0) {
                wlr_scene_node_set_position(&scene_buffer->node, 0, 0);
            }
            return;
        }

        // Intersect surface rectangle [surf_x, surf_y, orig_w, orig_h] with window geometry [geo]
        int ix1 = surf_x > geo.x ? surf_x : geo.x;
        int iy1 = surf_y > geo.y ? surf_y : geo.y;
        int ix2 = (surf_x + orig_w) < (geo.x + geo.width) ? (surf_x + orig_w) : (geo.x + geo.width);
        int iy2 = (surf_y + orig_h) < (geo.y + geo.height) ? (surf_y + orig_h) : (geo.y + geo.height);

        // Also clip to workspace bounds [0, 0, screen_w, screen_h] so scaled/animating
        // windows never protrude into adjacent workspaces.
        if (view->server && view->workspace >= 0 && view->workspace < MAX_WORKSPACES &&
            view->scene_tree->node.parent == view->server->workspace_trees[view->workspace]) {
            int screen_w = view->server->screen_width > 0 ? view->server->screen_width : 1920;
            int screen_h = view->server->screen_height > 0 ? view->server->screen_height : 1080;
            int node_x = view->scene_tree->node.x;
            int node_y = view->scene_tree->node.y;
            int ws_rx1 = geo.x + (int)floor((0.0 - node_x) / data->scale_x);
            int ws_ry1 = geo.y + (int)floor((0.0 - node_y) / data->scale_y);
            int ws_rx2 = geo.x + (int)ceil((double)(screen_w - node_x) / data->scale_x);
            int ws_ry2 = geo.y + (int)ceil((double)(screen_h - node_y) / data->scale_y);
            if (ix1 < ws_rx1) ix1 = ws_rx1;
            if (iy1 < ws_ry1) iy1 = ws_ry1;
            if (ix2 > ws_rx2) ix2 = ws_rx2;
            if (iy2 > ws_ry2) iy2 = ws_ry2;
        }

        int iw = ix2 - ix1;
        int ih = iy2 - iy1;

        if (iw <= 0 || ih <= 0) {
            // Completely outside visible window geometry (exterior shadow surface)
            wlr_scene_buffer_set_dest_size(scene_buffer, 1, 1);
            wlr_scene_buffer_set_opacity(scene_buffer, 0.0f);
            wlr_scene_buffer_set_corner_radius(scene_buffer, 0);
            return;
        }

        float target_alpha = view_effective_alpha(view);
        if (scene_buffer->opacity != target_alpha) {
            wlr_scene_buffer_set_opacity(scene_buffer, target_alpha);
        }

        struct wlr_fbox base_src;
        wlr_surface_get_buffer_source_box(surf, &base_src);
        double sx_ratio = (orig_w > 0) ? (base_src.width / (double)orig_w) : 1.0;
        double sy_ratio = (orig_h > 0) ? (base_src.height / (double)orig_h) : 1.0;
        struct wlr_fbox src_box = {
            .x = base_src.x + (ix1 - surf_x) * sx_ratio,
            .y = base_src.y + (iy1 - surf_y) * sy_ratio,
            .width = iw * sx_ratio,
            .height = ih * sy_ratio,
        };
        wlr_scene_buffer_set_source_box(scene_buffer, &src_box);

        int rel_x = (int)round((ix1 - geo.x) * data->scale_x);
        int rel_y = (int)round((iy1 - geo.y) * data->scale_y);
        int dest_w = (int)round(iw * data->scale_x);
        int dest_h = (int)round(ih * data->scale_y);
        if (dest_w < 1) dest_w = 1;
        if (dest_h < 1) dest_h = 1;

        wlr_scene_buffer_set_dest_size(scene_buffer, dest_w, dest_h);
        wlr_scene_buffer_set_filter_mode(scene_buffer, WLR_SCALE_FILTER_BILINEAR);

        int max_r = (dest_w < dest_h ? dest_w : dest_h) / 4;
        int rad = 12;
        if (rad > max_r) rad = max_r;
        int tl = (ix1 <= geo.x + 1 && iy1 <= geo.y + 1) ? rad : 0;
        int tr = (ix2 >= geo.x + geo.width - 1 && iy1 <= geo.y + 1) ? rad : 0;
        int br = (ix2 >= geo.x + geo.width - 1 && iy2 >= geo.y + geo.height - 1) ? rad : 0;
        int bl = (ix1 <= geo.x + 1 && iy2 >= geo.y + geo.height - 1) ? rad : 0;
        wlr_scene_buffer_set_corner_radii(scene_buffer, corner_radii_new(tl, tr, br, bl));

        // Clear unscaled opaque_region while scaled so transparent rounded corners
        // (e.g. Firefox WebRender subsurfaces) are alpha-blended instead of forced opaque.
        pixman_region32_t empty_opaque;
        pixman_region32_init(&empty_opaque);
        wlr_scene_buffer_set_opaque_region(scene_buffer, &empty_opaque);
        pixman_region32_fini(&empty_opaque);

        struct wlr_scene_node *st_node = NULL;
        if (view->content_tree && !wl_list_empty(&view->content_tree->children)) {
            st_node = wl_container_of(view->content_tree->children.next, st_node, link);
        }

        if (surf == root_surf) {
            if (scene_buffer->node.x != rel_x || scene_buffer->node.y != rel_y) {
                wlr_scene_node_set_position(&scene_buffer->node, rel_x, rel_y);
            }
        } else if (scene_buffer->node.parent) {
            struct wlr_scene_tree *sub_tree = scene_buffer->node.parent;
            int parent_off_x = 0;
            int parent_off_y = 0;
            struct wlr_scene_tree *p = sub_tree->node.parent;
            while (p && &p->node != st_node && p != view->content_tree && p != view->scene_tree) {
                parent_off_x += p->node.x;
                parent_off_y += p->node.y;
                p = p->node.parent;
            }
            int target_sub_x = rel_x - parent_off_x;
            int target_sub_y = rel_y - parent_off_y;
            if (sub_tree->node.x != target_sub_x || sub_tree->node.y != target_sub_y) {
                wlr_scene_node_set_position(&sub_tree->node, target_sub_x, target_sub_y);
            }
            if (scene_buffer->node.x != 0 || scene_buffer->node.y != 0) {
                wlr_scene_node_set_position(&scene_buffer->node, 0, 0);
            }
        }
        return;
    }

    int orig_w = 0;
    int orig_h = 0;

    if (scene_surface && scene_surface->surface) {
        orig_w = scene_surface->surface->current.width;
        orig_h = scene_surface->surface->current.height;
    }

    if (orig_w <= 0 || orig_h <= 0) {
        if (scene_buffer->buffer) {
            orig_w = scene_buffer->buffer->width;
            orig_h = scene_buffer->buffer->height;
        } else {
            orig_w = scene_buffer->WLR_PRIVATE.buffer_width;
            orig_h = scene_buffer->WLR_PRIVATE.buffer_height;
        }
    }

    if (orig_w <= 0 || orig_h <= 0) return;

    if (!is_scaled) {
        if (clip_to_ws) {
            int screen_w = view->server->screen_width > 0 ? view->server->screen_width : 1920;
            int screen_h = view->server->screen_height > 0 ? view->server->screen_height : 1080;
            int node_x = view->scene_tree->node.x;
            int node_y = view->scene_tree->node.y;
            int ix1 = 0 > -node_x ? 0 : -node_x;
            int iy1 = 0 > -node_y ? 0 : -node_y;
            int ix2 = orig_w < (screen_w - node_x) ? orig_w : (screen_w - node_x);
            int iy2 = orig_h < (screen_h - node_y) ? orig_h : (screen_h - node_y);
            if (ix1 > 0 || iy1 > 0 || ix2 < orig_w || iy2 < orig_h) {
                int iw = ix2 - ix1;
                int ih = iy2 - iy1;
                if (iw <= 0 || ih <= 0) {
                    wlr_scene_buffer_set_dest_size(scene_buffer, 1, 1);
                    wlr_scene_buffer_set_opacity(scene_buffer, 0.0f);
                    wlr_scene_buffer_set_corner_radius(scene_buffer, 0);
                    return;
                }
                struct wlr_fbox src_box = {
                    .x = ix1,
                    .y = iy1,
                    .width = iw,
                    .height = ih,
                };
                wlr_scene_buffer_set_source_box(scene_buffer, &src_box);
                wlr_scene_buffer_set_dest_size(scene_buffer, iw, ih);
                wlr_scene_buffer_set_corner_radius(scene_buffer, 0);
                float target_alpha = view_effective_alpha(view);
                if (scene_buffer->opacity != target_alpha) {
                    wlr_scene_buffer_set_opacity(scene_buffer, target_alpha);
                }
                if (target_alpha < 0.999f) {
                    pixman_region32_t empty;
                    pixman_region32_init(&empty);
                    wlr_scene_buffer_set_opaque_region(scene_buffer, &empty);
                    pixman_region32_fini(&empty);
                }
                if (scene_buffer->node.x != ix1 || scene_buffer->node.y != iy1) {
                    wlr_scene_node_set_position(&scene_buffer->node, ix1, iy1);
                }
                return;
            }
        }
        wlr_scene_buffer_set_source_box(scene_buffer, NULL);
        struct wlr_surface *surf = scene_surface ? scene_surface->surface : NULL;
        float target_alpha = view_effective_alpha(view);
        if (view->is_tiled) {
            int max_r = (orig_w < orig_h ? orig_w : orig_h) / 4;
            int rad = 12;
            if (rad > max_r) rad = max_r;
            wlr_scene_buffer_set_corner_radius(scene_buffer, rad);
            if (target_alpha < 0.999f) {
                pixman_region32_t empty;
                pixman_region32_init(&empty);
                wlr_scene_buffer_set_opaque_region(scene_buffer, &empty);
                pixman_region32_fini(&empty);
            } else if (surf) {
                pixman_region32_t inset;
                int iw_in = orig_w > 2 * rad ? orig_w - 2 * rad : 0;
                int ih_in = orig_h > 2 * rad ? orig_h - 2 * rad : 0;
                pixman_region32_init_rect(&inset, rad, rad, iw_in, ih_in);
                pixman_region32_intersect(&inset, &inset, &surf->opaque_region);
                wlr_scene_buffer_set_opaque_region(scene_buffer, &inset);
                pixman_region32_fini(&inset);
            }
        } else {
            wlr_scene_buffer_set_corner_radius(scene_buffer, 0);
            if (target_alpha < 0.999f) {
                pixman_region32_t empty;
                pixman_region32_init(&empty);
                wlr_scene_buffer_set_opaque_region(scene_buffer, &empty);
                pixman_region32_fini(&empty);
            } else if (surf) {
                wlr_scene_buffer_set_opaque_region(scene_buffer, &surf->opaque_region);
            }
        }
        if (scene_buffer->opacity != target_alpha) {
            wlr_scene_buffer_set_opacity(scene_buffer, target_alpha);
        }
        if (scene_buffer->node.x != 0 || scene_buffer->node.y != 0) {
            wlr_scene_node_set_position(&scene_buffer->node, 0, 0);
        }
        int target_w = (scene_surface && scene_surface->surface) ? orig_w : 0;
        int target_h = (scene_surface && scene_surface->surface) ? orig_h : 0;
        if (scene_buffer->dst_width != target_w || scene_buffer->dst_height != target_h) {
            wlr_scene_buffer_set_dest_size(scene_buffer, target_w, target_h);
        }
    } else {
        int dest_w = (int)round(orig_w * data->scale_x);
        int dest_h = (int)round(orig_h * data->scale_y);
        if (dest_w < 1) dest_w = 1;
        if (dest_h < 1) dest_h = 1;
        if (scene_buffer->dst_width != dest_w || scene_buffer->dst_height != dest_h) {
            wlr_scene_buffer_set_dest_size(scene_buffer, dest_w, dest_h);
            wlr_scene_buffer_set_filter_mode(scene_buffer, WLR_SCALE_FILTER_BILINEAR);
        }
        int max_r = (dest_w < dest_h ? dest_w : dest_h) / 4;
        int rad = 12;
        if (rad > max_r) rad = max_r;
        wlr_scene_buffer_set_corner_radius(scene_buffer, rad);
        float target_alpha = view_effective_alpha(view);
        if (scene_buffer->opacity != target_alpha) {
            wlr_scene_buffer_set_opacity(scene_buffer, target_alpha);
        }
        if (target_alpha < 0.999f) {
            pixman_region32_t empty;
            pixman_region32_init(&empty);
            wlr_scene_buffer_set_opaque_region(scene_buffer, &empty);
            pixman_region32_fini(&empty);
        }
    }
}

static void blur_node_configure(struct wlr_scene_blur *blur, struct wlr_scene_tree *below,
                                int x, int y, int w, int h, int rad,
                                bool only_bottom, bool liquid_glass, float strength) {
    if (!blur) return;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    if (blur->node.x != x || blur->node.y != y) {
        wlr_scene_node_set_position(&blur->node, x, y);
    }
    if (blur->width != w || blur->height != h) {
        wlr_scene_blur_set_size(blur, w, h);
    }
    if (blur->corners.top_left != rad || blur->corners.top_right != rad ||
        blur->corners.bottom_left != rad || blur->corners.bottom_right != rad) {
        wlr_scene_blur_set_corner_radius(blur, rad);
    }
    if (blur->should_only_blur_bottom_layer != only_bottom) {
        wlr_scene_blur_set_should_only_blur_bottom_layer(blur, only_bottom);
    }
    if (blur->liquid_glass != liquid_glass) {
        wlr_scene_blur_set_liquid_glass(blur, liquid_glass);
    }
    if (fabsf(blur->strength - strength) > 1e-4f) {
        wlr_scene_blur_set_strength(blur, strength);
    }
    if (below && blur->node.link.next != &below->node.link) {
        wlr_scene_node_place_below(&blur->node, &below->node);
    }
}

static void view_set_panel_blur(struct wlr_scene_blur **node_ptr, struct wlr_scene_tree *parent,
                                struct wlr_scene_tree *below, int x, int y, int w, int h,
                                int rad, bool only_bottom, bool liquid_glass, float strength,
                                bool enabled) {
    if (!*node_ptr && enabled && parent) {
        *node_ptr = wlr_scene_blur_create(parent, w > 0 ? w : 100, h > 0 ? h : 100);
    }
    if (!*node_ptr) return;
    if ((*node_ptr)->node.enabled != enabled) {
        wlr_scene_node_set_enabled(&(*node_ptr)->node, enabled);
    }
    if (enabled) {
        if (w < 1) w = 1;
        if (h < 1) h = 1;
        int max_r = (w < h ? w : h) / 2;
        if (rad > max_r) rad = max_r;
        blur_node_configure(*node_ptr, below, x, y, w, h, rad, only_bottom, liquid_glass, strength);
    }
}

static void view_disable_all_blur(aurade_view_t *view) {
    if (!view) return;
    if (view->blur_node && view->blur_node->node.enabled) {
        wlr_scene_node_set_enabled(&view->blur_node->node, false);
    }
    if (view->settings_sidebar_blur && view->settings_sidebar_blur->node.enabled) {
        wlr_scene_node_set_enabled(&view->settings_sidebar_blur->node, false);
    }
    if (view->settings_content_blur && view->settings_content_blur->node.enabled) {
        wlr_scene_node_set_enabled(&view->settings_content_blur->node, false);
    }
}

static bool view_is_transparent_or_glass(aurade_view_t *view, bool is_settings) {
    if (!view) return false;
    if (is_settings) return true;
    if (view_effective_alpha(view) < 0.999f) return true;

    // For alpha == 1.0 windows, check if the client declared its interior opaque.
    // Opaque apps (Firefox, GIMP, Nautilus, etc.) have no visible backdrop behind
    // them, so skipping blur avoids full-screen Kawase passes behind opaque pixels.
    struct wlr_surface *root_surf = NULL;
    struct wlr_box geo = {0, 0, view->width, view->height};
    if (view->xdg_toplevel && view->xdg_toplevel->base) {
        root_surf = view->xdg_toplevel->base->surface;
        if (view->xdg_toplevel->base->geometry.width > 0 &&
            view->xdg_toplevel->base->geometry.height > 0) {
            geo = view->xdg_toplevel->base->geometry;
        }
    } else if (view->xwayland_surface) {
        root_surf = view->xwayland_surface->surface;
    }
    if (root_surf && geo.width > 0 && geo.height > 0 &&
        pixman_region32_not_empty(&root_surf->opaque_region)) {
        int margin = (geo.width > 48 && geo.height > 48) ? 16 : 0;
        pixman_box32_t inner = {
            .x1 = geo.x + margin,
            .y1 = geo.y + margin,
            .x2 = geo.x + geo.width - margin,
            .y2 = geo.y + geo.height - margin,
        };
        if (inner.x2 > inner.x1 && inner.y2 > inner.y1 &&
            pixman_region32_contains_rectangle(&root_surf->opaque_region, &inner) == PIXMAN_REGION_IN) {
            return false;
        }
    }
    return true;
}

static bool view_overlaps_other_window(aurade_view_t *view) {
    if (!view || !view->server || view->is_tiled) return false;
    if (!view->server->views.next || !view->server->views.prev) return false;
    aurade_view_t *other;
    wl_list_for_each(other, &view->server->views, link) {
        if (other == view || other->minimized) continue;
        if (other->workspace != view->workspace) continue;
        if (!other->scene_tree || !other->scene_tree->node.enabled) continue;
        if (other->width <= 0 || other->height <= 0) continue;
        if (other->x < view->x + view->width &&
            other->x + other->width > view->x &&
            other->y < view->y + view->height &&
            other->y + other->height > view->y) {
            return true;
        }
    }
    return false;
}

static void read_settings_panel_rects(int win_w, int win_h,
                                      int *sx0, int *sy0, int *sw0, int *sh0,
                                      int *cx0, int *cy0, int *cw0, int *ch0) {
    static time_t cached_mtime = 0;
    static bool cached_valid = false;
    static int cached_a[8] = {0};

    *sx0 = 12; *sy0 = 52; *sw0 = 157; *sh0 = win_h - 64;
    *cx0 = 181; *cy0 = 52; *cw0 = win_w - 193; *ch0 = win_h - 64;

    struct stat st;
    if (stat("/tmp/aurade-settings-panels.rect", &st) == 0) {
        if (!cached_valid || st.st_mtime != cached_mtime) {
            FILE *fp = fopen("/tmp/aurade-settings-panels.rect", "r");
            if (fp) {
                int a[8];
                if (fscanf(fp, "%d %d %d %d %d %d %d %d",
                           &a[0], &a[1], &a[2], &a[3],
                           &a[4], &a[5], &a[6], &a[7]) == 8 &&
                    a[2] > 20 && a[3] > 20 && a[6] > 20 && a[7] > 20) {
                    memcpy(cached_a, a, sizeof(cached_a));
                    cached_valid = true;
                    cached_mtime = st.st_mtime;
                }
                fclose(fp);
            }
        }
        if (cached_valid) {
            *sx0 = cached_a[0]; *sy0 = cached_a[1]; *sw0 = cached_a[2]; *sh0 = cached_a[3];
            *cx0 = cached_a[4]; *cy0 = cached_a[5]; *cw0 = cached_a[6]; *ch0 = cached_a[7];
        }
    }
}

void view_update_blur(aurade_view_t *view) {
    if (!view || !view->blur_node || !view->server) return;
    aurade_server_t *server = view->server;

    bool ws_transition = (
        server->gesture_mode == GESTURE_MODE_WORKSPACE_CAROUSEL ||
        server->workspace_animating ||
        fabs(server->workspace_offset) >= 0.5
    );
    bool pause_blur = (
        (!ws_transition && (
            server->gesture_mode != GESTURE_MODE_IDLE ||
            server->gesture_in_progress ||
            server->gesture_animating
        )) ||
        (server->mission_control && server->mission_control->active) ||
        (server->launchpad && server->launchpad->active)
    );

    int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
    int center_ws = (int)llround((double)server->current_workspace -
                                 server->workspace_offset / (double)screen_w);
    bool is_active_or_adjacent = (
        abs(view->workspace - center_ws) <= 1 ||
        abs(view->workspace - server->current_workspace) <= 1
    );

    const char *app_id = view_get_app_id(view);
    bool is_settings_app = (app_id && (strcasestr(app_id, "settings") != NULL || strcasestr(app_id, "aurade-settings") != NULL));
    bool is_settings = is_settings_app && (!view->xdg_toplevel || !view->xdg_toplevel->parent);
    glass_element_t gw = server->config.glass_windows;
    bool enabled = (gw.blur > 0.01 || gw.liquid_glass || is_settings) &&
                   !pause_blur &&
                   !view->minimized &&
                   is_active_or_adjacent &&
                   view_is_transparent_or_glass(view, is_settings) &&
                   (view->scene_tree && view->scene_tree->node.enabled) &&
                   view->width > 0 && view->height > 0;
    double sx = (view->current_scale > 0.0) ? view->current_scale : 1.0;

    // Use scenefx's zero-Kawase cached wallpaper blur during workspace swipes,
    // view animations, and for non-overlapping standard blur windows so
    // transitions stay 60+ FPS with blur intact.
    bool use_fast_cached_blur = (server->optimized_blur != NULL) && (
        ws_transition ||
        view->anim_type != VIEW_ANIM_NONE ||
        (!gw.liquid_glass && gw.blur >= 0.99 && !view_overlaps_other_window(view))
    );

    if (is_settings && enabled && view->width > 240 && view->height > 100) {
        // Only the two transparent glass panels (.sidebar & .content-stack) get Liquid Glass refraction;
        // the outer gray window frame stays crisp and unblurred.
        if (view->blur_node->node.enabled) {
            wlr_scene_node_set_enabled(&view->blur_node->node, false);
        }
        bool lg = use_fast_cached_blur ? false : (gw.liquid_glass || server->config.liquid_glass);
        float str = use_fast_cached_blur ? 1.0f : ((gw.blur > 0.01) ? (float)gw.blur : 1.0f);
        int sx0, sy0, sw0, sh0, cx0, cy0, cw0, ch0;
        read_settings_panel_rects(view->width, view->height,
                                  &sx0, &sy0, &sw0, &sh0,
                                  &cx0, &cy0, &cw0, &ch0);
        int rad = (int)round(16.0 * sx);
        view_set_panel_blur(&view->settings_sidebar_blur, view->scene_tree, view->content_tree,
                            (int)round(sx0 * sx), (int)round(sy0 * sx),
                            (int)round(sw0 * sx), (int)round(sh0 * sx),
                            rad, use_fast_cached_blur, lg, str, true);
        view_set_panel_blur(&view->settings_content_blur, view->scene_tree, view->content_tree,
                            (int)round(cx0 * sx), (int)round(cy0 * sx),
                            (int)round(cw0 * sx), (int)round(ch0 * sx),
                            rad, use_fast_cached_blur, lg, str, true);
        return;
    }

    if (view->settings_sidebar_blur && view->settings_sidebar_blur->node.enabled) {
        wlr_scene_node_set_enabled(&view->settings_sidebar_blur->node, false);
    }
    if (view->settings_content_blur && view->settings_content_blur->node.enabled) {
        wlr_scene_node_set_enabled(&view->settings_content_blur->node, false);
    }

    if (view->blur_node->node.enabled != enabled) {
        wlr_scene_node_set_enabled(&view->blur_node->node, enabled);
    }
    if (enabled) {
        int bw = (int)round(view->width * sx);
        int bh = (int)round(view->height * sx);
        if (bw < 1) bw = 1;
        if (bh < 1) bh = 1;
        int rad = is_settings ? 14 : 12;
        int max_r = (bw < bh ? bw : bh) / 4;
        if (rad > max_r) rad = max_r;
        bool lg = use_fast_cached_blur ? false : gw.liquid_glass;
        float str = use_fast_cached_blur ? 1.0f : (float)gw.blur;
        blur_node_configure(view->blur_node, view->content_tree,
                            0, 0, bw, bh, rad, use_fast_cached_blur, lg, str);
    }
}

void view_update_workspace_clip(aurade_view_t *view) {
    if (!view || !view->scene_tree || !view->server) return;
    if (view->minimized) {
        view_disable_all_blur(view);
        return;
    }

    double sx = (view->current_scale > 0.0) ? view->current_scale : 1.0;
    struct view_scale_data data = {
        .view = view,
        .scale_x = sx,
        .scale_y = sx,
    };
    wlr_scene_node_for_each_buffer(&view->scene_tree->node, view_scale_buffer_iterator, &data);
    view_update_blur(view);
}

void view_set_scale(aurade_view_t *view, double scale_x, double scale_y) {
    if (!view || !view->scene_tree) return;
    view->current_scale = scale_x;

    bool is_scaled = (scale_x > 0.0 && scale_y > 0.0 &&
                      (fabs(scale_x - 1.0) >= 0.001 || fabs(scale_y - 1.0) >= 0.001));

    if (view->content_tree && view->xdg_toplevel && view->xdg_toplevel->base) {
        int target_ct_x = 0;
        int target_ct_y = 0;
        if (is_scaled) {
            if (!wl_list_empty(&view->content_tree->children)) {
                struct wlr_scene_node *st_node =
                    wl_container_of(view->content_tree->children.next, st_node, link);
                target_ct_x = -st_node->x;
                target_ct_y = -st_node->y;
            } else {
                target_ct_x = view->xdg_toplevel->base->geometry.x;
                target_ct_y = view->xdg_toplevel->base->geometry.y;
            }
        }
        if (view->content_tree->node.x != target_ct_x || view->content_tree->node.y != target_ct_y) {
            wlr_scene_node_set_position(&view->content_tree->node, target_ct_x, target_ct_y);
        }
    }

    struct view_scale_data data = {
        .view = view,
        .scale_x = scale_x,
        .scale_y = scale_y,
    };
    wlr_scene_node_for_each_buffer(&view->scene_tree->node, view_scale_buffer_iterator, &data);
}

struct view_opacity_data {
    float opacity;
};

static void view_opacity_buffer_iterator(struct wlr_scene_buffer *scene_buffer,
                                         int sx, int sy, void *user_data) {
    (void)sx; (void)sy;
    struct view_opacity_data *data = user_data;
    if (!scene_buffer) return;
    wlr_scene_buffer_set_opacity(scene_buffer, data->opacity);
    if (data->opacity < 0.999f) {
        pixman_region32_t empty;
        pixman_region32_init(&empty);
        wlr_scene_buffer_set_opaque_region(scene_buffer, &empty);
        pixman_region32_fini(&empty);
    }
}

void view_set_opacity(aurade_view_t *view, float opacity) {
    if (!view || !view->scene_tree) return;
    if (opacity < 0.0f) opacity = 0.0f;
    if (opacity > 1.0f) opacity = 1.0f;
    view->anim_alpha = opacity;
    struct view_opacity_data data = { .opacity = view_effective_alpha(view) };
    wlr_scene_node_for_each_buffer(&view->scene_tree->node, view_opacity_buffer_iterator, &data);
}

void view_anim_settle(aurade_view_t *view) {
    if (!view) return;
    view_anim_type_t prev = view->anim_type;
    view->anim_type = VIEW_ANIM_NONE;
    if (!view->scene_tree) return;

    if (!view->fullscreen && view->y < TOPBAR_HEIGHT) view->y = TOPBAR_HEIGHT;

    if (prev == VIEW_ANIM_MINIMIZE) {
        view->minimized = true;
        wlr_scene_node_set_enabled(&view->scene_tree->node, false);
    } else {
        wlr_scene_node_set_enabled(&view->scene_tree->node, !view->minimized);
    }
    wlr_scene_node_set_position(&view->scene_tree->node, view->x, view->y);
    view_set_scale(view, 1.0, 1.0);
    view_set_opacity(view, 1.0f);
    view_update_blur(view);
}

void server_tick_view_animations(aurade_server_t *server, double dt) {
    if (!server) return;
    aurade_view_t *view, *tmp;
    wl_list_for_each_safe(view, tmp, &server->views, link) {
        if (view->scene_tree && view->current_scale > 0.0 &&
            fabs(view->current_scale - 1.0) >= 0.001) {
            view_set_scale(view, view->current_scale, view->current_scale);
        }
        if (view->anim_type == VIEW_ANIM_NONE) continue;
        if (!view->scene_tree) {
            view->anim_type = VIEW_ANIM_NONE;
            continue;
        }

        bool active = spring_simulation_step(&view->anim_spring, dt);
        double p = view->anim_spring.current_pos;

        switch (view->anim_type) {
            case VIEW_ANIM_MAP: {
                // p: 0.0 -> 1.0 with subtle natural overshoot (fluid window pop)
                double p_clamp = p < 0.0 ? 0.0 : (p > 1.0 ? 1.0 : p);
                double scale = 0.78 + 0.22 * p;
                if (scale < 0.1) scale = 0.1;
                double opacity = p_clamp * 1.8;
                if (opacity > 1.0) opacity = 1.0;

                int render_x = (int)round(view->x + (view->width * (1.0 - scale)) / 2.0);
                int render_y = (int)round(view->y + (view->height * (1.0 - scale)) / 2.0 + (1.0 - p) * 16.0);

                wlr_scene_node_set_position(&view->scene_tree->node, render_x, render_y);
                view_set_scale(view, scale, scale);
                view_set_opacity(view, (float)opacity);

                if (!active) {
                    view_anim_settle(view);
                }
                break;
            }
            case VIEW_ANIM_MINIMIZE: {
                // p: 0.0 -> 1.0 (fluid Suction / Genie effect towards Dock icon)
                double p_clamp = p < 0.0 ? 0.0 : (p > 1.0 ? 1.0 : p);
                double t = p_clamp;

                double start_w = (double)view->anim_start_w;
                double start_h = (double)view->anim_start_h;
                if (start_w < 50.0) start_w = 50.0;
                if (start_h < 50.0) start_h = 50.0;

                double icon_size = 52.0;
                if (view->server->dock && view->server->dock->base_icon_size > 0) {
                    icon_size = (double)view->server->dock->base_icon_size;
                }
                double target_w = fmin(icon_size, start_w);
                double target_h = fmin(icon_size, start_h);

                double start_cx = view->anim_start_x + start_w / 2.0;
                double target_cx = view->anim_target_x;

                double start_bottom = view->anim_start_y + start_h;
                double target_bottom = view->anim_target_y + target_h / 2.0;
                double start_top = view->anim_start_y;
                double target_top = view->anim_target_y - target_h / 2.0;

                // Suction physics:
                // Bottom edge drops into dock icon nozzle first
                double t_bottom = pow(t, 1.25);
                double cur_bottom = start_bottom + (target_bottom - start_bottom) * t_bottom;

                // Top follows with lag (suction elongation / funnel effect)
                double t_top = pow(t, 2.3);
                double cur_top = start_top + (target_top - start_top) * t_top;

                double cur_h = cur_bottom - cur_top;
                if (cur_h < target_h) cur_h = target_h;

                // Center X smoothly converges to the dock icon
                double t_cx = t * t * (3.0 - 2.0 * t);
                double cur_cx = start_cx + (target_cx - start_cx) * t_cx;

                // Width stays wide initially, then rapidly compresses into icon width
                double t_w = pow(t, 1.75);
                double cur_w = start_w + (target_w - start_w) * t_w;
                if (cur_w < target_w) cur_w = target_w;

                double scale_x = cur_w / start_w;
                double scale_y = cur_h / start_h;
                if (scale_x < 0.01) scale_x = 0.01;
                if (scale_y < 0.01) scale_y = 0.01;

                int render_x = (int)round(cur_cx - cur_w / 2.0);
                int render_y = (int)round(cur_bottom - cur_h);

                // Stay crisp and fully opaque until the last 15%, then dissolve into dock icon
                double opacity = 1.0;
                if (t > 0.85) {
                    opacity = (1.0 - t) / 0.15;
                }
                if (opacity < 0.0) opacity = 0.0;
                if (opacity > 1.0) opacity = 1.0;

                wlr_scene_node_set_position(&view->scene_tree->node, render_x, render_y);
                view_set_scale(view, scale_x, scale_y);
                view_set_opacity(view, (float)opacity);

                if (!active) {
                    view->minimized = true;
                    wlr_scene_node_set_enabled(&view->scene_tree->node, false);
                    view_set_scale(view, 1.0, 1.0);
                    view_set_opacity(view, 1.0f);
                    view->anim_type = VIEW_ANIM_NONE;
                    const char *app_id = view_get_app_id(view);
                    dock_single_bounce(view->server->dock, app_id);
                    dock_refresh(view->server);
                }
                break;
            }
            case VIEW_ANIM_RESTORE: {
                // p: 0.0 -> 1.0 (exact reverse of the fluid suction effect)
                double p_clamp = p < 0.0 ? 0.0 : (p > 1.0 ? 1.0 : p);
                double t = 1.0 - p_clamp; // in reverse!

                double target_w = (double)view->width;
                double target_h = (double)view->height;
                if (target_w < 50.0) target_w = 50.0;
                if (target_h < 50.0) target_h = 50.0;

                double icon_size = 52.0;
                if (view->server->dock && view->server->dock->base_icon_size > 0) {
                    icon_size = (double)view->server->dock->base_icon_size;
                }
                double min_w = fmin(icon_size, target_w);
                double min_h = fmin(icon_size, target_h);

                double target_cx = view->anim_target_x;
                double dock_cx = view->anim_start_x;

                double target_bottom = view->y + target_h;
                double target_top = (double)view->y;
                double dock_bottom = view->anim_start_y + min_h / 2.0;
                double dock_top = view->anim_start_y - min_h / 2.0;

                // Suction physics reversed:
                double t_bottom = pow(t, 1.25);
                double cur_bottom = target_bottom + (dock_bottom - target_bottom) * t_bottom;

                double t_top = pow(t, 2.3);
                double cur_top = target_top + (dock_top - target_top) * t_top;

                double cur_h = cur_bottom - cur_top;
                if (cur_h < min_h) cur_h = min_h;

                double t_cx = t * t * (3.0 - 2.0 * t);
                double cur_cx = target_cx + (dock_cx - target_cx) * t_cx;

                double t_w = pow(t, 1.75);
                double cur_w = target_w + (min_w - target_w) * t_w;
                if (cur_w < min_w) cur_w = min_w;

                // Subtle natural spring overshoot on final expansion
                if (p > 1.0) {
                    double over = (p - 1.0);
                    cur_w += target_w * over * 0.05;
                    cur_h += target_h * over * 0.05;
                }

                double scale_x = cur_w / target_w;
                double scale_y = cur_h / target_h;
                if (scale_x < 0.01) scale_x = 0.01;
                if (scale_y < 0.01) scale_y = 0.01;

                int render_x = (int)round(cur_cx - cur_w / 2.0);
                int render_y = (int)round(cur_bottom - cur_h);

                // Quick fade-in as window emerges from dock icon
                double opacity = 1.0;
                if (p_clamp < 0.15) {
                    opacity = p_clamp / 0.15;
                }
                if (opacity < 0.0) opacity = 0.0;
                if (opacity > 1.0) opacity = 1.0;

                wlr_scene_node_set_position(&view->scene_tree->node, render_x, render_y);
                view_set_scale(view, scale_x, scale_y);
                view_set_opacity(view, (float)opacity);

                if (!active) {
                    view_anim_settle(view);
                }
                break;
            }
            case VIEW_ANIM_GEOMETRY: {
                // p: 0.0 -> 1.0 (smooth rectangle interpolation)
                double p_clamp = p < 0.0 ? 0.0 : (p > 1.0 ? 1.0 : p);
                double cur_x = view->anim_start_x + (view->anim_target_x - view->anim_start_x) * p_clamp;
                double cur_y = view->anim_start_y + (view->anim_target_y - view->anim_start_y) * p_clamp;
                double cur_w = view->anim_start_w + (view->anim_target_w - view->anim_start_w) * p_clamp;
                double cur_h = view->anim_start_h + (view->anim_target_h - view->anim_start_h) * p_clamp;

                if (cur_w < 50.0) cur_w = 50.0;
                if (cur_h < 50.0) cur_h = 50.0;
                if (!view->fullscreen && cur_y < TOPBAR_HEIGHT) cur_y = TOPBAR_HEIGHT;

                int cur_base_w = view->width > 0 ? view->width : 1;
                int cur_base_h = view->height > 0 ? view->height : 1;
                if (view->xdg_toplevel && view->xdg_toplevel->base &&
                    view->xdg_toplevel->base->geometry.width > 0) {
                    cur_base_w = view->xdg_toplevel->base->geometry.width;
                    cur_base_h = view->xdg_toplevel->base->geometry.height;
                } else if (view->xwayland_surface && view->xwayland_surface->surface) {
                    cur_base_w = view->xwayland_surface->surface->current.width;
                    cur_base_h = view->xwayland_surface->surface->current.height;
                }
                if (cur_base_w <= 0) cur_base_w = 1;
                if (cur_base_h <= 0) cur_base_h = 1;

                double scale_x = cur_w / (double)cur_base_w;
                double scale_y = cur_h / (double)cur_base_h;

                wlr_scene_node_set_position(&view->scene_tree->node, (int)round(cur_x), (int)round(cur_y));
                view_set_scale(view, scale_x, scale_y);

                if (!active) {
                    view_anim_settle(view);
                }
                break;
            }
            default:
                break;
        }
    }

    aurade_close_anim_t *canim, *canim_tmp;
    wl_list_for_each_safe(canim, canim_tmp, &server->close_anims, link) {
        canim->elapsed += dt;
        double p = canim->elapsed / canim->duration;
        if (p >= 1.0) {
            wlr_scene_node_destroy(&canim->scene_buffer->node);
            wlr_buffer_unlock(canim->buffer);
            wl_list_remove(&canim->link);
            free(canim);
            continue;
        }

        // Smooth ease-out scale shrink (1.0 -> 0.76), subtle downward glide, and fade out
        double ease = 1.0 - pow(1.0 - p, 2.4);
        double scale = 1.0 - 0.24 * ease;
        if (scale < 0.1) scale = 0.1;
        double opacity = 1.0 - pow(p, 1.35);
        if (opacity < 0.0) opacity = 0.0;
        if (opacity > 1.0) opacity = 1.0;

        int cur_w = (int)round(canim->width * scale);
        int cur_h = (int)round(canim->height * scale);
        if (cur_w < 1) cur_w = 1;
        if (cur_h < 1) cur_h = 1;

        double cx = canim->start_x + canim->width / 2.0;
        double cy = canim->start_y + canim->height / 2.0;
        int rx = (int)round(cx - cur_w / 2.0);
        int ry = (int)round(cy - cur_h / 2.0 + 14.0 * ease);

        int max_r = (cur_w < cur_h ? cur_w : cur_h) / 4;
        int rad = 12;
        if (rad > max_r) rad = max_r;
        wlr_scene_buffer_set_corner_radius(canim->scene_buffer, rad);

        wlr_scene_node_set_position(&canim->scene_buffer->node, rx, ry);
        wlr_scene_buffer_set_dest_size(canim->scene_buffer, cur_w, cur_h);
        wlr_scene_buffer_set_opacity(canim->scene_buffer, (float)opacity);
    }
}

void view_focus(aurade_view_t *view) {
    if (!view) return;
    struct aurade_server *server = view->server;
    struct wlr_seat *seat = server->seat;
    if (server && server->widgets) {
        widgets_unfocus(server->widgets);
    }

    if (view->xdg_toplevel) {
        if (!view->xdg_toplevel->base->initialized) return;

        aurade_view_t *previous = server->focused_view;
        if (previous && previous != view) {
            if (previous->xdg_toplevel && previous->xdg_toplevel->base->initialized) {
                wlr_xdg_toplevel_set_activated(previous->xdg_toplevel, false);
            } else if (previous->xwayland_surface) {
                wlr_xwayland_surface_activate(previous->xwayland_surface, false);
            }
        }
        server->focused_view = view;
        if (view->demands_attention) {
            view->demands_attention = false;
            dock_refresh(server);
        }

        wlr_scene_node_raise_to_top(&view->scene_tree->node);
        wl_list_remove(&view->link);
        wl_list_insert(&server->views, &view->link);

        wlr_xdg_toplevel_set_activated(view->xdg_toplevel, true);

        struct wlr_surface *surface = view->xdg_toplevel->base->surface;
        struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat);
        if (keyboard && surface) {
            wlr_seat_keyboard_notify_enter(seat, surface, keyboard->keycodes,
                                           keyboard->num_keycodes, &keyboard->modifiers);
        }

        const char *app_name = view->xdg_toplevel->title;
        if (!app_name || !*app_name) app_name = view->xdg_toplevel->app_id;
        if (server->topbar) {
            topbar_set_active_app(server->topbar, app_name);
        }
    } else if (view->xwayland_surface) {
        struct wlr_xwayland_surface *xsurface = view->xwayland_surface;
        if (xsurface->override_redirect &&
            !wlr_xwayland_surface_override_redirect_wants_focus(xsurface)) {
            return;
        }

        aurade_view_t *previous = server->focused_view;
        if (previous && previous != view) {
            if (previous->xdg_toplevel && previous->xdg_toplevel->base->initialized) {
                wlr_xdg_toplevel_set_activated(previous->xdg_toplevel, false);
            } else if (previous->xwayland_surface) {
                wlr_xwayland_surface_activate(previous->xwayland_surface, false);
            }
        }
        server->focused_view = view;
        if (view->demands_attention) {
            view->demands_attention = false;
            dock_refresh(server);
        }

        if (view->scene_tree) {
            wlr_scene_node_raise_to_top(&view->scene_tree->node);
        }
        if (!xsurface->override_redirect && !wl_list_empty(&view->link)) {
            wl_list_remove(&view->link);
            wl_list_insert(&server->views, &view->link);
        }

        wlr_xwayland_surface_activate(xsurface, true);
        if (xsurface->surface) {
            wlr_xwayland_surface_restack(xsurface, NULL, XCB_STACK_MODE_ABOVE);
        }

        if (xsurface->surface) {
            struct wlr_keyboard *keyboard = wlr_seat_get_keyboard(seat);
            if (keyboard) {
                wlr_seat_keyboard_notify_enter(seat, xsurface->surface, keyboard->keycodes,
                                               keyboard->num_keycodes, &keyboard->modifiers);
            }
        }

        const char *app_name = xsurface->title;
        if (!app_name || !*app_name) app_name = xsurface->class;
        if (server->topbar) {
            topbar_set_active_app(server->topbar, app_name ? app_name : "X11 Application");
        }
    }
}

void view_unfocus(aurade_server_t *server) {
    if (!server) return;
    aurade_view_t *view = server->focused_view;
    if (view) {
        if (view->xdg_toplevel && view->xdg_toplevel->base->initialized) {
            wlr_xdg_toplevel_set_activated(view->xdg_toplevel, false);
        } else if (view->xwayland_surface) {
            wlr_xwayland_surface_activate(view->xwayland_surface, false);
        }
        server->focused_view = NULL;
    }
    wlr_seat_keyboard_clear_focus(server->seat);
    wlr_seat_pointer_clear_focus(server->seat);
    if (server->topbar) {
        topbar_set_active_app(server->topbar, "Finder");
    }
}

static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static void view_apply_geometry(aurade_view_t *view) {
    if (!view) return;
    // Never hand wlroots a negative or degenerate configure: clients that
    // were restored from an uninitialised (zero) geometry would otherwise
    // assert inside wlr_xdg_toplevel_set_size.
    if (view->width < 240) view->width = 240;
    if (view->height < 180) view->height = 180;
    if (!view->fullscreen && view->y < TOPBAR_HEIGHT) view->y = TOPBAR_HEIGHT;
    if (view->scene_tree) {
        wlr_scene_node_set_position(&view->scene_tree->node, view->x, view->y);
        view_update_workspace_clip(view);
    }
    if (view->xdg_toplevel) {
        if (view->xdg_toplevel->base->initialized) {
            view->pending_configure = false;
            view->last_configure_ms = now_ms();
            wlr_xdg_toplevel_set_size(view->xdg_toplevel, view->width, view->height);
        } else {
            // Applied by xdg_toplevel_map once the initial configure is acked.
            view->pending_configure = true;
        }
    } else if (view->xwayland_surface) {
        wlr_xwayland_surface_configure(view->xwayland_surface,
                                       view->x, view->y, view->width, view->height);
    }
}

bool view_should_tile(aurade_view_t *view) {
    if (!view || !view->server) return false;
    if (!view->server->config.tiling_enabled) return false;
    if (!view->scene_tree) return false;
    if (view->minimized || view->anim_type == VIEW_ANIM_MINIMIZE || view->anim_type == VIEW_ANIM_CLOSE) return false;
    if (view->fullscreen || view->maximized) return false;
    if (view->is_floating) return false;

    if (view->xdg_toplevel) {
        if (!view->xdg_toplevel->base || !view->xdg_toplevel->base->surface ||
            !view->xdg_toplevel->base->surface->mapped) {
            return false;
        }
        if (view->xdg_toplevel->parent != NULL) {
            return false;
        }
        struct wlr_xdg_toplevel_state *st = &view->xdg_toplevel->current;
        if (st->min_width > 0 && st->max_width > 0 &&
            st->min_width == st->max_width &&
            st->min_height > 0 && st->max_height > 0 &&
            st->min_height == st->max_height) {
            return false;
        }
        return true;
    } else if (view->xwayland_surface) {
        struct wlr_xwayland_surface *xs = view->xwayland_surface;
        if (xs->override_redirect) return false;
        if (!xs->surface || !xs->surface->mapped) return false;
        if (xs->parent != NULL || xs->modal) return false;
        return true;
    }
    return false;
}

static int compare_tile_views(const void *a, const void *b) {
    const aurade_view_t *va = *(const aurade_view_t *const *)a;
    const aurade_view_t *vb = *(const aurade_view_t *const *)b;
    uint64_t oa = va->tile_order ? va->tile_order : va->id;
    uint64_t ob = vb->tile_order ? vb->tile_order : vb->id;
    if (oa < ob) return -1;
    if (oa > ob) return 1;
    if (va->id < vb->id) return -1;
    if (va->id > vb->id) return 1;
    return 0;
}

void workspace_relayout_tiling(aurade_server_t *server, int workspace) {
    if (!server || !server->config.tiling_enabled) return;
    if (workspace < 0 || workspace >= MAX_WORKSPACES) return;

    aurade_view_t *tiled[64];
    int count = 0;

    aurade_view_t *v;
    wl_list_for_each(v, &server->views, link) {
        if (v->workspace != workspace) continue;
        if (view_should_tile(v)) {
            if (v->tile_order == 0) v->tile_order = v->id;
            if (count < 64) {
                tiled[count++] = v;
            }
        } else if (v->is_tiled) {
            v->is_tiled = false;
            if (v->xdg_toplevel && v->xdg_toplevel->base && v->xdg_toplevel->base->initialized) {
                wlr_xdg_toplevel_set_tiled(v->xdg_toplevel, WLR_EDGE_NONE);
            }
        }
    }

    if (count == 0) return;

    qsort(tiled, (size_t)count, sizeof(aurade_view_t *), compare_tile_views);

    int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
    int screen_h = server->screen_height > 0 ? server->screen_height : 1080;
    int top_margin = TOPBAR_HEIGHT;
    bool hide_dock = server->config.dock_autohide ||
                     server->config.dock_intellihide ||
                     !server->config.dock_enabled;
    int bottom_margin = hide_dock ? 0 : 96;

    int gap = server->config.tiling_gap;
    if (gap < 0) gap = 0;
    if (gap > 48) gap = 48;

    int rx = gap;
    int ry = top_margin + gap;
    int rw = screen_w - 2 * gap;
    int rh = screen_h - top_margin - bottom_margin - 2 * gap;
    if (rw < 240) rw = 240;
    if (rh < 180) rh = 180;

    for (int i = 0; i < count; i++) {
        aurade_view_t *tv = tiled[i];
        int tx = rx;
        int ty = ry;
        int tw = rw;
        int th = rh;

        if (i < count - 1) {
            double ratio = (tv->tile_split_ratio >= 0.05 && tv->tile_split_ratio <= 0.95)
                           ? tv->tile_split_ratio : 0.5;
            if (rw >= rh) {
                tw = (int)round((rw - gap) * ratio);
                if (tw < 240) tw = 240;
                if (rw - tw - gap < 240) tw = rw - gap - 240;
                rx = rx + tw + gap;
                rw = rw - tw - gap;
                if (rw < 240) rw = 240;
            } else {
                th = (int)round((rh - gap) * ratio);
                if (th < 180) th = 180;
                if (rh - th - gap < 180) th = rh - gap - 180;
                ry = ry + th + gap;
                rh = rh - th - gap;
                if (rh < 180) rh = 180;
            }
        }

        if (!tv->is_tiled) {
            if (tv->float_w < 240 || tv->float_h < 180) {
                tv->float_x = tv->x;
                tv->float_y = tv->y;
                tv->float_w = tv->width >= 240 ? tv->width : 800;
                tv->float_h = tv->height >= 180 ? tv->height : 550;
            } else {
                tv->float_x = tv->x;
                tv->float_y = tv->y;
                tv->float_w = tv->width;
                tv->float_h = tv->height;
            }
            tv->is_tiled = true;
        }

        if ((tv == server->grabbed_view || tv == server->grabbed_neighbor) &&
            (server->cursor_mode == CURSOR_MOVE || server->cursor_mode == CURSOR_RESIZE)) {
            continue;
        }

        int old_x = tv->x;
        int old_y = tv->y;
        int old_w = tv->width;
        int old_h = tv->height;

        tv->x = tx;
        tv->y = ty;
        tv->width = tw;
        tv->height = th;
        view_apply_geometry(tv);

        if (tv->anim_type == VIEW_ANIM_MAP || tv->anim_type == VIEW_ANIM_RESTORE) {
            if (tv->anim_type == VIEW_ANIM_RESTORE) {
                tv->anim_target_x = tx + tw / 2.0;
                tv->anim_target_y = ty + th / 2.0;
            }
        } else if (old_w > 0 && old_h > 0 &&
                   (old_x != tx || old_y != ty || old_w != tw || old_h != th)) {
            tv->anim_type = VIEW_ANIM_GEOMETRY;
            tv->anim_start_x = old_x;
            tv->anim_start_y = old_y;
            tv->anim_start_w = old_w;
            tv->anim_start_h = old_h;
            tv->anim_target_x = tx;
            tv->anim_target_y = ty;
            tv->anim_target_w = tw;
            tv->anim_target_h = th;

            spring_config_t geom_cfg = {
                .mass = 1.0,
                .stiffness = 340.0,
                .damping = 0.88,
                .velocity_threshold = 0.01,
                .position_threshold = 0.001,
            };
            spring_simulation_start(&tv->anim_spring, &geom_cfg, 0.0, 1.0, 0.0);

            if (tv->scene_tree) {
                wlr_scene_node_set_position(&tv->scene_tree->node, old_x, old_y);
                view_set_scale(tv, 1.0, 1.0);
            }
        }
    }

    schedule_all_outputs(server);
    dock_refresh(server);
}

void server_relayout_all_workspaces(aurade_server_t *server) {
    if (!server || !server->config.tiling_enabled) return;
    int n = server->num_workspaces > 0 ? server->num_workspaces : 4;
    if (n > MAX_WORKSPACES) n = MAX_WORKSPACES;
    for (int i = 0; i < n; i++) {
        workspace_relayout_tiling(server, i);
    }
}

void server_untile_all_workspaces(aurade_server_t *server) {
    if (!server) return;
    int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
    int screen_h = server->screen_height > 0 ? server->screen_height : 1080;
    bool hide_dock = server->config.dock_autohide ||
                     server->config.dock_intellihide ||
                     !server->config.dock_enabled;
    int bottom_margin = hide_dock ? 0 : 96;

    aurade_view_t *v;
    wl_list_for_each(v, &server->views, link) {
        if (!v->is_tiled) continue;
        v->is_tiled = false;
        if (v->maximized || v->fullscreen) continue;

        int old_x = v->x, old_y = v->y, old_w = v->width, old_h = v->height;
        int tx = v->float_x;
        int ty = v->float_y;
        int tw = v->float_w;
        int th = v->float_h;
        if (tw < 240 || th < 180) {
            tw = 800;
            th = 550;
            tx = (screen_w - tw) / 2;
            ty = TOPBAR_HEIGHT + ((screen_h - TOPBAR_HEIGHT - bottom_margin) - th) / 2;
        }
        if (ty < TOPBAR_HEIGHT) ty = TOPBAR_HEIGHT;

        v->x = tx;
        v->y = ty;
        v->width = tw;
        v->height = th;
        view_apply_geometry(v);

        if (!v->minimized && v->scene_tree && old_w > 0 && old_h > 0 &&
            (old_x != tx || old_y != ty || old_w != tw || old_h != th)) {
            v->anim_type = VIEW_ANIM_GEOMETRY;
            v->anim_start_x = old_x;
            v->anim_start_y = old_y;
            v->anim_start_w = old_w;
            v->anim_start_h = old_h;
            v->anim_target_x = tx;
            v->anim_target_y = ty;
            v->anim_target_w = tw;
            v->anim_target_h = th;

            spring_config_t geom_cfg = {
                .mass = 1.0,
                .stiffness = 340.0,
                .damping = 0.88,
                .velocity_threshold = 0.01,
                .position_threshold = 0.001,
            };
            spring_simulation_start(&v->anim_spring, &geom_cfg, 0.0, 1.0, 0.0);
            wlr_scene_node_set_position(&v->scene_tree->node, old_x, old_y);
            view_set_scale(v, 1.0, 1.0);
        }
    }
    schedule_all_outputs(server);
    dock_refresh(server);
}

void view_toggle_floating(aurade_view_t *view) {
    if (!view || !view->server) return;
    aurade_server_t *server = view->server;
    view->is_floating = !view->is_floating;

    if (view->is_floating && view->is_tiled) {
        view->is_tiled = false;
        int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
        int screen_h = server->screen_height > 0 ? server->screen_height : 1080;
        bool hide_dock = server->config.dock_autohide ||
                         server->config.dock_intellihide ||
                         !server->config.dock_enabled;
        int bottom_margin = hide_dock ? 0 : 96;

        int old_x = view->x, old_y = view->y, old_w = view->width, old_h = view->height;
        int tx = view->float_x;
        int ty = view->float_y;
        int tw = view->float_w;
        int th = view->float_h;
        if (tw < 240 || th < 180) {
            tw = 800;
            th = 550;
            tx = (screen_w - tw) / 2;
            ty = TOPBAR_HEIGHT + ((screen_h - TOPBAR_HEIGHT - bottom_margin) - th) / 2;
        }
        if (ty < TOPBAR_HEIGHT) ty = TOPBAR_HEIGHT;

        view->x = tx;
        view->y = ty;
        view->width = tw;
        view->height = th;
        view_apply_geometry(view);
        if (view->scene_tree) {
            wlr_scene_node_raise_to_top(&view->scene_tree->node);
        }

        if (old_w > 0 && old_h > 0 && (old_x != tx || old_y != ty || old_w != tw || old_h != th)) {
            view->anim_type = VIEW_ANIM_GEOMETRY;
            view->anim_start_x = old_x;
            view->anim_start_y = old_y;
            view->anim_start_w = old_w;
            view->anim_start_h = old_h;
            view->anim_target_x = tx;
            view->anim_target_y = ty;
            view->anim_target_w = tw;
            view->anim_target_h = th;

            spring_config_t geom_cfg = {
                .mass = 1.0,
                .stiffness = 340.0,
                .damping = 0.88,
                .velocity_threshold = 0.01,
                .position_threshold = 0.001,
            };
            spring_simulation_start(&view->anim_spring, &geom_cfg, 0.0, 1.0, 0.0);
            if (view->scene_tree) {
                wlr_scene_node_set_position(&view->scene_tree->node, old_x, old_y);
                view_set_scale(view, 1.0, 1.0);
            }
        }
    } else if (!view->is_floating) {
        view->float_x = view->x;
        view->float_y = view->y;
        view->float_w = view->width;
        view->float_h = view->height;
        view->tile_order = ++server->next_view_id;
    }

    workspace_relayout_tiling(server, view->workspace);
}

void view_tile(aurade_view_t *view, bool left_half) {
    if (!view) return;
    int screen_w = view->server->screen_width > 0 ? view->server->screen_width : 1920;
    int screen_h = view->server->screen_height > 0 ? view->server->screen_height : 1080;
    int top_margin = TOPBAR_HEIGHT;
    bool hide_dock = view->server->config.dock_autohide ||
                     view->server->config.dock_intellihide ||
                     !view->server->config.dock_enabled;
    int bottom_margin = hide_dock ? 0 : 96;

    int old_x = view->x;
    int old_y = view->y;
    int old_w = view->width;
    int old_h = view->height;

    int target_x = left_half ? 0 : screen_w / 2;
    int target_y = top_margin;
    int target_w = screen_w / 2;
    int target_h = screen_h - top_margin - bottom_margin;

    view->maximized = false;
    if (view->xdg_toplevel && view->xdg_toplevel->base->initialized) {
        wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, false);
    } else if (view->xwayland_surface) {
        wlr_xwayland_surface_set_maximized(view->xwayland_surface, false, false);
    }
    view->x = target_x;
    view->y = target_y;
    view->width = target_w;
    view->height = target_h;

    view_apply_geometry(view);

    if (old_w > 0 && old_h > 0 && (old_x != target_x || old_y != target_y || old_w != target_w || old_h != target_h)) {
        view->anim_type = VIEW_ANIM_GEOMETRY;
        view->anim_start_x = old_x;
        view->anim_start_y = old_y;
        view->anim_start_w = old_w;
        view->anim_start_h = old_h;
        view->anim_target_x = target_x;
        view->anim_target_y = target_y;
        view->anim_target_w = target_w;
        view->anim_target_h = target_h;

        spring_config_t geom_cfg = {
            .mass = 1.0,
            .stiffness = 340.0,
            .damping = 0.88,
            .velocity_threshold = 0.01,
            .position_threshold = 0.001,
        };
        spring_simulation_start(&view->anim_spring, &geom_cfg, 0.0, 1.0, 0.0);

        wlr_scene_node_set_position(&view->scene_tree->node, old_x, old_y);
        view_set_scale(view, (double)old_w / target_w, (double)old_h / target_h);
        schedule_all_outputs(view->server);
    }

    dock_refresh(view->server);
}

void view_toggle_maximize(aurade_view_t *view) {
    if (!view) return;
    struct aurade_server *server = view->server;
    int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
    int screen_h = server->screen_height > 0 ? server->screen_height : 1080;
    bool hide_dock = server->config.dock_autohide ||
                     server->config.dock_intellihide ||
                     !server->config.dock_enabled;
    int bottom_margin = hide_dock ? 0 : 96;

    int old_x = view->x;
    int old_y = view->y;
    int old_w = view->width;
    int old_h = view->height;

    int target_x, target_y, target_w, target_h;

    if (view->maximized) {
        view->maximized = false;
        view->fullscreen = false;
        if (server->config.tiling_enabled && !view->is_floating) {
            if (view->xdg_toplevel && view->xdg_toplevel->base->initialized) {
                wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, false);
                wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel, false);
            } else if (view->xwayland_surface) {
                wlr_xwayland_surface_set_maximized(view->xwayland_surface, false, false);
                wlr_xwayland_surface_set_fullscreen(view->xwayland_surface, false);
            }
            workspace_relayout_tiling(server, view->workspace);
            return;
        }
        if (view->prev_w >= 240 && view->prev_h >= 180) {
            target_x = view->prev_x;
            target_y = view->prev_y;
            target_w = view->prev_w;
            target_h = view->prev_h;
            if (target_y < TOPBAR_HEIGHT) target_y = TOPBAR_HEIGHT;
        } else {
            // The view was maximized before its first configure, so there is
            // no real previous geometry to restore. Use a centered window.
            target_w = screen_w * 3 / 4;
            target_h = (screen_h - TOPBAR_HEIGHT - bottom_margin) * 3 / 4;
            target_x = (screen_w - target_w) / 2;
            target_y = TOPBAR_HEIGHT + ((screen_h - bottom_margin - TOPBAR_HEIGHT) - target_h) / 2;
        }
    } else {
        view->prev_x = view->x;
        view->prev_y = view->y;
        view->prev_w = view->width;
        view->prev_h = view->height;
        view->maximized = true;
        view->is_tiled = false;

        // fluid windows maximise below the menu bar and above the Dock.
        target_x = 0;
        target_y = TOPBAR_HEIGHT;
        target_w = screen_w;
        target_h = screen_h - TOPBAR_HEIGHT - bottom_margin;
    }

    view->x = target_x;
    view->y = target_y;
    view->width = target_w;
    view->height = target_h;

    if (view->xdg_toplevel) {
        if (view->xdg_toplevel->base->initialized) {
            wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, view->maximized);
            wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel, view->fullscreen);
        }
    } else if (view->xwayland_surface) {
        wlr_xwayland_surface_set_maximized(view->xwayland_surface, view->maximized, view->maximized);
        wlr_xwayland_surface_set_fullscreen(view->xwayland_surface, view->fullscreen);
    }
    view_apply_geometry(view);

    if (old_w > 0 && old_h > 0 && (old_x != target_x || old_y != target_y || old_w != target_w || old_h != target_h)) {
        view->anim_type = VIEW_ANIM_GEOMETRY;
        view->anim_start_x = old_x;
        view->anim_start_y = old_y;
        view->anim_start_w = old_w;
        view->anim_start_h = old_h;
        view->anim_target_x = target_x;
        view->anim_target_y = target_y;
        view->anim_target_w = target_w;
        view->anim_target_h = target_h;

        spring_config_t geom_cfg = {
            .mass = 1.0,
            .stiffness = 340.0,
            .damping = 0.88,
            .velocity_threshold = 0.01,
            .position_threshold = 0.001,
        };
        spring_simulation_start(&view->anim_spring, &geom_cfg, 0.0, 1.0, 0.0);

        wlr_scene_node_set_position(&view->scene_tree->node, old_x, old_y);
        view_set_scale(view, (double)old_w / target_w, (double)old_h / target_h);
        schedule_all_outputs(server);
    }

    if (server->config.tiling_enabled) {
        workspace_relayout_tiling(server, view->workspace);
    }
    dock_refresh(server);
}

void view_set_fullscreen(aurade_view_t *view, bool fullscreen) {
    if (!view) return;
    if (view->fullscreen == fullscreen) return;
    struct aurade_server *server = view->server;
    int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
    int screen_h = server->screen_height > 0 ? server->screen_height : 1080;
    bool hide_dock = server->config.dock_autohide ||
                     server->config.dock_intellihide ||
                     !server->config.dock_enabled;
    int bottom_margin = hide_dock ? 0 : 96;

    if (fullscreen) {
        view->pre_fullscreen_maximized = view->maximized;
        if (!view->fullscreen && !view->maximized) {
            view->prev_x = view->x;
            view->prev_y = view->y;
            view->prev_w = view->width;
            view->prev_h = view->height;
        }
        view->fullscreen = true;
        view->maximized = false;
        view->is_tiled = false;

        // True fullscreen covers the entire output including topbar and dock.
        view->x = 0;
        view->y = 0;
        view->width = screen_w;
        view->height = screen_h;
    } else {
        bool restore_maximized = view->pre_fullscreen_maximized;
        view->pre_fullscreen_maximized = false;
        view->fullscreen = false;
        view->maximized = false;
        if (server->config.tiling_enabled && !view->is_floating) {
            if (view->xdg_toplevel && view->xdg_toplevel->base->initialized) {
                wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel, false);
                wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, false);
            } else if (view->xwayland_surface) {
                wlr_xwayland_surface_set_fullscreen(view->xwayland_surface, false);
                wlr_xwayland_surface_set_maximized(view->xwayland_surface, false, false);
            }
            workspace_relayout_tiling(server, view->workspace);
            if (server->topbar) topbar_update_visibility(server->topbar);
            if (server->dock) dock_update_visibility(server->dock);
            return;
        }
        if (restore_maximized) {
            view->maximized = true;
            view->is_tiled = false;
            view->x = 0;
            view->y = TOPBAR_HEIGHT;
            view->width = screen_w;
            view->height = screen_h - TOPBAR_HEIGHT - bottom_margin;
        } else if (view->prev_w >= 240 && view->prev_h >= 180) {
            view->x = view->prev_x;
            view->y = view->prev_y;
            if (view->y < TOPBAR_HEIGHT) view->y = TOPBAR_HEIGHT;
            view->width = view->prev_w;
            view->height = view->prev_h;
        } else {
            view->width = screen_w * 3 / 4;
            view->height = (screen_h - TOPBAR_HEIGHT - bottom_margin) * 3 / 4;
            view->x = (screen_w - view->width) / 2;
            view->y = TOPBAR_HEIGHT + ((screen_h - bottom_margin - TOPBAR_HEIGHT) - view->height) / 2;
        }
    }

    if (view->xdg_toplevel) {
        if (view->xdg_toplevel->base->initialized) {
            wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel, view->fullscreen);
            wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, view->maximized);
        }
    } else if (view->xwayland_surface) {
        wlr_xwayland_surface_set_fullscreen(view->xwayland_surface, view->fullscreen);
        wlr_xwayland_surface_set_maximized(view->xwayland_surface, view->maximized, view->maximized);
    }
    view_apply_geometry(view);
    if (server->config.tiling_enabled) {
        workspace_relayout_tiling(server, view->workspace);
    }
    dock_refresh(server);
    if (server->topbar) topbar_update_visibility(server->topbar);
    if (server->dock) dock_update_visibility(server->dock);
}

void view_minimize(aurade_view_t *view) {
    if (!view || view->minimized) return;

    double dock_cx = 0, dock_cy = 0;
    const char *app_id = view_get_app_id(view);
    dock_get_item_center(view->server->dock, app_id, &dock_cx, &dock_cy);

    view->anim_type = VIEW_ANIM_MINIMIZE;
    view->anim_start_x = view->x;
    view->anim_start_y = view->y;
    view->anim_start_w = view->width;
    view->anim_start_h = view->height;
    view->anim_target_x = dock_cx;
    view->anim_target_y = dock_cy;

    view_disable_all_blur(view);

    spring_config_t min_cfg = {
        .mass = 1.0,
        .stiffness = 340.0,
        .damping = 0.92,
        .velocity_threshold = 0.01,
        .position_threshold = 0.001,
    };
    spring_simulation_start(&view->anim_spring, &min_cfg, 0.0, 1.0, 0.0);

    if (view->xwayland_surface) {
        wlr_xwayland_surface_set_minimized(view->xwayland_surface, true);
    }
    if (view->server->focused_view == view) {
        // Hand focus to the next visible window on this workspace.
        view->server->focused_view = NULL;
        aurade_view_t *other;
        bool found = false;
        wl_list_for_each(other, &view->server->views, link) {
            if (other != view && !other->minimized &&
                other->anim_type != VIEW_ANIM_MINIMIZE &&
                other->anim_type != VIEW_ANIM_CLOSE &&
                other->workspace == view->server->current_workspace) {
                view_focus(other);
                found = true;
                break;
            }
        }
        if (!found) {
            wlr_seat_keyboard_clear_focus(view->server->seat);
            if (view->server->topbar) {
                topbar_set_active_app(view->server->topbar, "Finder");
            }
        }
    }
    if (view->scene_tree) {
        wlr_scene_node_raise_to_top(&view->scene_tree->node);
    }
    if (view->server->config.tiling_enabled) {
        workspace_relayout_tiling(view->server, view->workspace);
    }
    schedule_all_outputs(view->server);
    dock_refresh(view->server);
}

void view_restore(aurade_view_t *view) {
    if (!view) return;
    view->minimized = false;
    if (view->scene_tree) {
        wlr_scene_node_set_enabled(&view->scene_tree->node, true);
        wlr_scene_node_raise_to_top(&view->scene_tree->node);
    }
    if (view->xwayland_surface) {
        wlr_xwayland_surface_set_minimized(view->xwayland_surface, false);
    }
    if (view->decoration && view->decoration_pending &&
        view->xdg_toplevel && view->xdg_toplevel->base->initialized) {
        view_apply_decoration_request(view);
    }
    if (view->workspace != view->server->current_workspace) {
        server_switch_workspace(view->server, view->workspace, true);
    }

    double dock_cx = 0, dock_cy = 0;
    const char *app_id = view_get_app_id(view);
    dock_get_item_center(view->server->dock, app_id, &dock_cx, &dock_cy);

    view->anim_type = VIEW_ANIM_RESTORE;
    view->anim_start_x = dock_cx;
    view->anim_start_y = dock_cy;
    view->anim_target_x = view->x + view->width / 2.0;
    view->anim_target_y = view->y + view->height / 2.0;

    view_disable_all_blur(view);

    spring_config_t rest_cfg = {
        .mass = 1.0,
        .stiffness = 320.0,
        .damping = 0.88,
        .velocity_threshold = 0.01,
        .position_threshold = 0.001,
    };
    spring_simulation_start(&view->anim_spring, &rest_cfg, 0.0, 1.0, 0.0);

    double icon_size = 52.0;
    if (view->server->dock && view->server->dock->base_icon_size > 0) {
        icon_size = (double)view->server->dock->base_icon_size;
    }
    double cur_w_base = (double)(view->width > 0 ? view->width : 640);
    double cur_h_base = (double)(view->height > 0 ? view->height : 480);
    double min_w = fmin(icon_size, cur_w_base);
    double min_h = fmin(icon_size, cur_h_base);

    wlr_scene_node_set_position(&view->scene_tree->node,
                                (int)round(dock_cx - min_w / 2.0),
                                (int)round(dock_cy - min_h / 2.0));
    view_set_scale(view, min_w / cur_w_base, min_h / cur_h_base);
    view_set_opacity(view, 0.0f);

    dock_single_bounce(view->server->dock, app_id);

    if (view->server->config.tiling_enabled) {
        workspace_relayout_tiling(view->server, view->workspace);
    }

    view_focus(view);
    schedule_all_outputs(view->server);
    dock_refresh(view->server);
}

struct find_buffer_data {
    struct wlr_scene_buffer *best_buffer;
    int max_area;
};

static void find_largest_buffer_any_state(struct wlr_scene_node *node,
                                          struct find_buffer_data *data) {
    if (!node) return;
    if (node->type == WLR_SCENE_NODE_BUFFER) {
        struct wlr_scene_buffer *sb = wlr_scene_buffer_from_node(node);
        if (sb && sb->buffer) {
            int area = sb->buffer->width * sb->buffer->height;
            if (area > data->max_area) {
                data->max_area = area;
                data->best_buffer = sb;
            }
        }
        return;
    }
    if (node->type == WLR_SCENE_NODE_TREE) {
        struct wlr_scene_tree *tree = wlr_scene_tree_from_node(node);
        struct wlr_scene_node *child;
        wl_list_for_each(child, &tree->children, link) {
            find_largest_buffer_any_state(child, data);
        }
    }
}

void view_spawn_close_animation(aurade_view_t *view) {
    if (!view || !view->server || !view->scene_tree) return;
    if (view->minimized || view->anim_type == VIEW_ANIM_MINIMIZE) return;
    if (view->width < 50 || view->height < 50) return;
    if (view->workspace < 0 || view->workspace >= MAX_WORKSPACES) return;
    if (!view->server->workspace_trees[view->workspace]) return;
    if ((view->server->mission_control && view->server->mission_control->active) ||
        (view->server->launchpad && view->server->launchpad->active)) return;
    if (view->workspace != view->server->current_workspace) return;

    struct find_buffer_data find_data = { .best_buffer = NULL, .max_area = 0 };
    find_largest_buffer_any_state(&view->scene_tree->node, &find_data);

    struct wlr_buffer *locked_buf = NULL;
    if (find_data.best_buffer && find_data.best_buffer->buffer) {
        locked_buf = wlr_buffer_lock(find_data.best_buffer->buffer);
    }

    if (!locked_buf) {
        struct wlr_surface *surf = NULL;
        if (view->xdg_toplevel && view->xdg_toplevel->base) {
            surf = view->xdg_toplevel->base->surface;
        } else if (view->xwayland_surface) {
            surf = view->xwayland_surface->surface;
        }
        if (surf && surf->buffer) {
            locked_buf = wlr_buffer_lock(&surf->buffer->base);
        }
    }

    int w = view->width;
    int h = view->height;
    if (w <= 0 && find_data.best_buffer && find_data.best_buffer->dst_width > 0) {
        w = find_data.best_buffer->dst_width;
    }
    if (h <= 0 && find_data.best_buffer && find_data.best_buffer->dst_height > 0) {
        h = find_data.best_buffer->dst_height;
    }

    if (!locked_buf && w > 0 && h > 0) {
        cairo_buffer_t *cb = cairo_buffer_create(w, h);
        if (cb) {
            if (view->thumb_surface) {
                int tw = cairo_image_surface_get_width(view->thumb_surface);
                int th = cairo_image_surface_get_height(view->thumb_surface);
                if (tw > 0 && th > 0) {
                    cairo_save(cb->cr);
                    cairo_scale(cb->cr, (double)w / tw, (double)h / th);
                    cairo_set_source_surface(cb->cr, view->thumb_surface, 0, 0);
                    cairo_pattern_set_filter(cairo_get_source(cb->cr), CAIRO_FILTER_BILINEAR);
                    cairo_paint(cb->cr);
                    cairo_restore(cb->cr);
                }
            } else {
                bool dark = view->server->config.dark_mode;
                cairo_set_source_rgba(cb->cr,
                    dark ? 0.14 : 0.92, dark ? 0.16 : 0.93, dark ? 0.20 : 0.96, 0.92);
                cairo_paint(cb->cr);
            }
            locked_buf = wlr_buffer_lock(&cb->base);
            wlr_buffer_drop(&cb->base);
        }
    }

    if (!locked_buf) return;

    struct wlr_scene_buffer *ghost_scene = wlr_scene_buffer_create(view->server->workspace_trees[view->workspace], locked_buf);
    if (!ghost_scene) {
        wlr_buffer_unlock(locked_buf);
        return;
    }

    if (w <= 0) w = locked_buf->width;
    if (h <= 0) h = locked_buf->height;

    wlr_scene_node_set_position(&ghost_scene->node, view->x, view->y);
    wlr_scene_buffer_set_dest_size(ghost_scene, w, h);
    wlr_scene_buffer_set_filter_mode(ghost_scene, WLR_SCALE_FILTER_BILINEAR);

    if (find_data.best_buffer && find_data.best_buffer->buffer) {
        if (find_data.best_buffer->src_box.width > 0 && find_data.best_buffer->src_box.height > 0) {
            wlr_scene_buffer_set_source_box(ghost_scene, &find_data.best_buffer->src_box);
        }
        wlr_scene_buffer_set_transform(ghost_scene, find_data.best_buffer->transform);
    }

    int rad = 12;
    int max_r = (w < h ? w : h) / 4;
    if (rad > max_r) rad = max_r;
    wlr_scene_buffer_set_corner_radius(ghost_scene, rad);

    pixman_region32_t empty;
    pixman_region32_init(&empty);
    wlr_scene_buffer_set_opaque_region(ghost_scene, &empty);
    pixman_region32_fini(&empty);

    wlr_scene_buffer_set_opacity(ghost_scene, 1.0f);
    wlr_scene_node_raise_to_top(&ghost_scene->node);

    aurade_close_anim_t *anim = calloc(1, sizeof(*anim));
    if (!anim) {
        wlr_scene_node_destroy(&ghost_scene->node);
        wlr_buffer_unlock(locked_buf);
        return;
    }

    anim->server = view->server;
    anim->scene_buffer = ghost_scene;
    anim->buffer = locked_buf;
    anim->start_x = (double)view->x;
    anim->start_y = (double)view->y;
    anim->width = (double)w;
    anim->height = (double)h;
    anim->elapsed = 0.0;
    anim->duration = 0.24; // 240ms smooth fluid close shrink & fade

    wl_list_insert(&view->server->close_anims, &anim->link);
    schedule_all_outputs(view->server);
}

void view_close(aurade_view_t *view) {
    if (!view) return;
    if (view->xdg_toplevel) {
        wlr_xdg_toplevel_send_close(view->xdg_toplevel);
    } else if (view->xwayland_surface) {
        wlr_xwayland_surface_close(view->xwayland_surface);
    }
}


static void xdg_surface_commit_debug(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, commit);
    struct wlr_xdg_surface *surface = view->xdg_toplevel->base;
    if (getenv("AURADE_DEBUG")) {
        fprintf(stderr, "[AURADE] commit surface=%p init=%d initial=%d mapped=%d buffer=%d geo=%dx%d view=%dx%d\n",
                (void *)surface, surface->initialized, surface->initial_commit,
                surface->surface->mapped,
                wlr_surface_has_buffer(surface->surface),
                surface->geometry.width, surface->geometry.height,
                view->width, view->height);
    }

    // wlroots 0.20 leaves the very first configure to the compositor: until we
    // send one the client cannot ack it and therefore never maps. Clients such
    // as foot that don't request maximise/activation never trigger a configure
    // on their own, so do it here for every new toplevel.
    if (surface->initial_commit) {
        if (view->maximized && view->width >= 240 && view->height >= 180) {
            wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, true);
            view->last_configure_ms = now_ms();
            wlr_xdg_toplevel_set_size(view->xdg_toplevel, view->width, view->height);
        } else {
            wlr_xdg_toplevel_set_size(view->xdg_toplevel, 0, 0);
        }
        view->pending_configure = false;
        return;
    }

    if (!surface->initialized || view->pending_configure) return;
    if (!wlr_surface_has_buffer(surface->surface)) return;

    view->thumb_dirty = true;

    if (view->current_scale > 0.0 && fabs(view->current_scale - 1.0) >= 0.001) {
        view_set_scale(view, view->current_scale, view->current_scale);
    } else {
        view_update_workspace_clip(view);
    }
    if (view->anim_type != VIEW_ANIM_NONE) {
        view_set_opacity(view, view->anim_alpha);
    }


    // Ignore the frames a client commits while it is still reacting to a
    // configure we just sent (maximise, tile, restore); those carry the old
    // size and would otherwise be mistaken for a client-driven resize.
    uint64_t now = now_ms();
    if (view->last_configure_ms && now - view->last_configure_ms < 250) return;

    // The client owns its decorations and therefore its size. The window is
    // the xdg geometry (the visible area inside the surface, excluding the
    // client's shadow margins). Fall back to the surface for clients that
    // never send set_window_geometry.
    int width = 0, height = 0;
    struct wlr_box geo = surface->geometry;
    if (geo.width > 0 && geo.height > 0) {
        width = geo.width;
        height = geo.height;
    } else {
        width = surface->surface->current.width;
        height = surface->surface->current.height;
    }
    if (view->content_tree && (view->current_scale <= 0.0 || fabs(view->current_scale - 1.0) < 0.001)) {
        if (view->content_tree->node.x != 0 || view->content_tree->node.y != 0) {
            wlr_scene_node_set_position(&view->content_tree->node, 0, 0);
        }
        view_update_workspace_clip(view);
    }
    if (width <= 0 || height <= 0) return;

    // Shadow margins can change even when the window size does not.

    if (width == view->width && height == view->height) return;

    if (view->is_tiled) {
        if (view->anim_type == VIEW_ANIM_NONE) {
            if (width > view->width || height > view->height) {
                double sx = (double)view->width / (double)width;
                double sy = (double)view->height / (double)height;
                double scale = sx < sy ? sx : sy;
                if (scale < 0.999) {
                    view_set_scale(view, scale, scale);
                }
            } else if (view->current_scale > 0.0 && fabs(view->current_scale - 1.0) >= 0.001) {
                view_set_scale(view, 1.0, 1.0);
            }
        }
        dock_refresh(view->server);
        return;
    }

    // A client that takes control of its own size while maximized is no
    // longer maximized.
    if (view->maximized) {
        view->maximized = false;
        wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, false);
    }

    view->width = width;
    view->height = height;
    dock_refresh(view->server);
}

static void xdg_surface_configure_debug(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, configure);
    if (view->decoration && view->decoration_pending &&
        view->xdg_toplevel->base->initialized) {
        view_apply_decoration_request(view);
    }
    if (!getenv("AURADE_DEBUG")) return;
    fprintf(stderr, "[AURADE] configure surface=%p init=%d\n",
            (void *)view->xdg_toplevel->base->surface,
            view->xdg_toplevel->base->initialized);
}

static void xdg_toplevel_map(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, map);

    // A mapped toplevel is visible again. This also covers clients that
    // unmap/remap themselves (for example when they withdraw a window).
    view->minimized = false;
    wlr_scene_node_set_enabled(&view->scene_tree->node, true);

    if (view->workspace != view->server->current_workspace) {
        // A client asked to open on another workspace: show it.
        view->workspace = view->server->current_workspace;
        wlr_scene_node_reparent(&view->scene_tree->node,
                                view->server->workspace_trees[view->workspace]);
    }

    // Detect if client requested fullscreen, maximize, or is a picture/media viewer
    bool wants_fullscreen = view->xdg_toplevel->requested.fullscreen;
    bool wants_maximize = view->xdg_toplevel->requested.maximized;
    bool is_media_viewer = false;
    if (view->xdg_toplevel->title && (strcasestr(view->xdg_toplevel->title, "media viewer") ||
                                      strcasestr(view->xdg_toplevel->title, "image viewer") ||
                                      strcasestr(view->xdg_toplevel->title, "photo viewer"))) {
        is_media_viewer = true;
    }
    if (view->xdg_toplevel->app_id && (strcasestr(view->xdg_toplevel->app_id, "loupe") ||
                                       strcasestr(view->xdg_toplevel->app_id, "eog") ||
                                       strcasestr(view->xdg_toplevel->app_id, "gwenview") ||
                                       strcasestr(view->xdg_toplevel->app_id, "feh"))) {
        is_media_viewer = true;
    }

    if (wants_fullscreen) {
        view_set_fullscreen(view, true);
    } else if (!view->server->config.tiling_enabled && (is_media_viewer || wants_maximize)) {
        if (!view->maximized) {
            view_toggle_maximize(view);
        }
    } else if (!view->maximized && !view->pending_configure) {
        struct wlr_box geobox = view->xdg_toplevel->base->geometry;
        struct wlr_surface *s = view->xdg_toplevel->base->surface;
        if (geobox.width > 0 && geobox.height > 0) {
            view->width = geobox.width;
            view->height = geobox.height;
        } else if (s->current.width > 0 && s->current.height > 0) {
            view->width = s->current.width;
            view->height = s->current.height;
        } else {
            view->width = 700;
            view->height = 500;
        }

        // Center window in available screen area (between topbar and dock)
        int screen_w = view->server->screen_width > 0 ? view->server->screen_width : 1920;
        int screen_h = view->server->screen_height > 0 ? view->server->screen_height : 1080;
        int top_margin = TOPBAR_HEIGHT;
        bool hide_dock = view->server->config.dock_autohide ||
                         view->server->config.dock_intellihide ||
                         !view->server->config.dock_enabled;
        int bottom_margin = hide_dock ? 0 : 96;

        int avail_w = screen_w;
        int avail_h = screen_h - top_margin - bottom_margin;
        if (avail_h < 180) avail_h = screen_h - top_margin;
        bool clamped = false;
        if (view->width > avail_w) { view->width = avail_w; clamped = true; }
        if (view->height > avail_h) { view->height = avail_h; clamped = true; }
        if (clamped && view->xdg_toplevel->base->initialized) {
            wlr_xdg_toplevel_set_size(view->xdg_toplevel, view->width, view->height);
        }

        int center_x = (screen_w - view->width) / 2;
        int center_y = top_margin + ((screen_h - top_margin - bottom_margin) - view->height) / 2;
        if (center_x < 0) center_x = 0;
        if (center_y < top_margin) center_y = top_margin;

        view->x = center_x;
        view->y = center_y;
        if (view->float_w < 240 || view->float_h < 180) {
            view->float_x = view->x;
            view->float_y = view->y;
            view->float_w = view->width >= 240 ? view->width : 800;
            view->float_h = view->height >= 180 ? view->height : 550;
        }
    }

    if (!view->fullscreen && view->y < TOPBAR_HEIGHT) view->y = TOPBAR_HEIGHT;

    wlr_scene_node_set_position(&view->scene_tree->node, view->x, view->y);
    view_focus(view);
    if (view->server->topbar) topbar_update_visibility(view->server->topbar);

    // Map pop animation (0.78 -> 1.0 with subtle spring overshoot + upward glide)
    view->anim_type = VIEW_ANIM_MAP;
    spring_config_t map_cfg = {
        .mass = 1.0,
        .stiffness = 280.0,
        .damping = 0.78,
        .velocity_threshold = 0.005,
        .position_threshold = 0.001,
    };
    spring_simulation_start(&view->anim_spring, &map_cfg, 0.0, 1.0, 0.0);

    if (view->server->config.tiling_enabled) {
        workspace_relayout_tiling(view->server, view->workspace);
    }

    double initial_scale = 0.78;
    int render_x = (int)round(view->x + (view->width * (1.0 - initial_scale)) / 2.0);
    int render_y = (int)round(view->y + (view->height * (1.0 - initial_scale)) / 2.0 + 16.0);
    wlr_scene_node_set_position(&view->scene_tree->node, render_x, render_y);
    view_set_scale(view, initial_scale, initial_scale);
    view_set_opacity(view, 0.0f);
    schedule_all_outputs(view->server);

    if (view->server->dock) {
        const char *app_id = view_get_app_id(view);
        dock_stop_bounce(view->server->dock, app_id);
    }
    schedule_all_outputs(view->server);

    if (getenv("AURADE_DEBUG")) {
        struct wlr_box geo = view->xdg_toplevel->base->geometry;
        struct wlr_surface *s = view->xdg_toplevel->base->surface;
        fprintf(stderr, "[AURADE] map app_id=%s title=%s geom=%dx%d at %d,%d geo_off=%d,%d surface=%dx%d init=%d max=%d\n",
                view->xdg_toplevel->app_id ? view->xdg_toplevel->app_id : "?",
                view->xdg_toplevel->title ? view->xdg_toplevel->title : "?",
                view->width, view->height, view->x, view->y,
                geo.x, geo.y, s->current.width, s->current.height,
                view->xdg_toplevel->base->initialized, view->maximized);
    }

    // Flush a maximize/fullscreen/tile requested before the initial configure was acked.
    if (view->fullscreen) {
        wlr_xdg_toplevel_set_fullscreen(view->xdg_toplevel, true);
    }
    if (view->maximized) {
        wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, true);
    }
    if (view->pending_configure) {
        view_apply_geometry(view);
    }

    dock_refresh(view->server);
    server_export_running_windows(view->server);
    if (view->server && view->server->ext) {
        ext_manager_notify_window_open(view->server->ext, view);
    }
}

static void xdg_toplevel_unmap(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, unmap);
    if (view->server && view->server->ext) {
        ext_manager_notify_window_close(view->server->ext, view);
    }
    int ws = view->workspace;

    view_spawn_close_animation(view);

    // Unmap is the first half of a close (destroy follows), but some clients
    // withdraw a window and keep the toplevel alive. Hide the whole view so no
    // ghost window or invisible input region is left behind.
    view->anim_type = VIEW_ANIM_NONE;
    wlr_scene_node_set_enabled(&view->scene_tree->node, false);

    if (view->server->focused_view == view) {
        view->server->focused_view = NULL;
        aurade_view_t *other;
        bool found = false;
        wl_list_for_each(other, &view->server->views, link) {
            if (other != view && !other->minimized &&
                other->anim_type != VIEW_ANIM_MINIMIZE &&
                other->anim_type != VIEW_ANIM_CLOSE &&
                other->workspace == view->server->current_workspace &&
                ((other->xdg_toplevel && other->xdg_toplevel->base &&
                  other->xdg_toplevel->base->surface &&
                  other->xdg_toplevel->base->surface->mapped) ||
                 (other->xwayland_surface && other->xwayland_surface->surface &&
                  other->xwayland_surface->surface->mapped))) {
                view_focus(other);
                found = true;
                break;
            }
        }
        if (!found) {
            wlr_seat_keyboard_clear_focus(view->server->seat);
            if (view->server->topbar) {
                topbar_set_active_app(view->server->topbar, "Finder");
            }
        }
    }
    if (view->server->active_constraint &&
        view->xdg_toplevel && view->xdg_toplevel->base &&
        view->server->active_constraint->surface == view->xdg_toplevel->base->surface) {
        server_set_pointer_constraint(view->server, NULL);
    }
    if (view->server->config.tiling_enabled) {
        workspace_relayout_tiling(view->server, ws);
    }
    dock_refresh(view->server);
    server_export_running_windows(view->server);
}

static void xdg_toplevel_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, destroy);
    aurade_server_t *server = view->server;
    int ws = view->workspace;

    wl_list_remove(&view->map.link);
    wl_list_remove(&view->unmap.link);
    wl_list_remove(&view->destroy.link);
    wl_list_remove(&view->commit.link);
    wl_list_remove(&view->configure.link);
    wl_list_remove(&view->request_move.link);
    wl_list_remove(&view->request_resize.link);
    wl_list_remove(&view->request_maximize.link);
    wl_list_remove(&view->request_minimize.link);
    wl_list_remove(&view->request_fullscreen.link);
    wl_list_remove(&view->set_title.link);
    wl_list_remove(&view->link);

    if (view->decoration) {
        wl_list_remove(&view->decoration_request_mode.link);
        wl_list_remove(&view->decoration_destroy.link);
        view->decoration = NULL;
    }

    if (view->server->grabbed_view == view) {
        view->server->grabbed_view = NULL;
        view->server->cursor_mode = CURSOR_PASSTHROUGH;
    }

    if (view->server->focused_view == view) {
        view->server->focused_view = NULL;
        wlr_seat_keyboard_clear_focus(view->server->seat);
        if (view->server->topbar) {
            topbar_set_active_app(view->server->topbar, "Finder");
        }
    }
    // Overviews hold raw pointers to windows: drop them before the view dies.
    if (view->server->mission_control) {
        mission_control_forget_view(view->server->mission_control, view);
    }

    // The scene tree is owned by the compositor, not by wlroots. Destroying
    // only the xdg surface leaves the tree alive after the app is gone.
    if (view->scene_tree) {
        wlr_scene_node_destroy(&view->scene_tree->node);
        view->scene_tree = NULL;
        view->blur_node = NULL;
        view->settings_sidebar_blur = NULL;
        view->settings_content_blur = NULL;
    }

    if (server->config.tiling_enabled) {
        workspace_relayout_tiling(server, ws);
    }
    dock_refresh(server);
    server_export_running_windows(server);
    if (view->thumb_surface) {
        cairo_surface_destroy(view->thumb_surface);
        view->thumb_surface = NULL;
    }
    free(view);
}

static void xdg_toplevel_request_move(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, request_move);
    if (view->anim_type != VIEW_ANIM_NONE) view_anim_settle(view);
    aurade_server_t *server = view->server;

    if (view->maximized) {
        int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
        int screen_h = server->screen_height > 0 ? server->screen_height : 1080;
        int restored_w = (view->prev_w >= 240 && view->prev_w < screen_w) ? view->prev_w : (screen_w * 3 / 4);
        int restored_h = (view->prev_h >= 180 && view->prev_h < screen_h) ? view->prev_h : ((screen_h - TOPBAR_HEIGHT - 96) * 3 / 4);

        double rel_x = (server->cursor->x - view->x) / (double)(view->width > 0 ? view->width : screen_w);
        if (rel_x < 0.1) rel_x = 0.1;
        if (rel_x > 0.9) rel_x = 0.9;

        int new_x = (int)(server->cursor->x - restored_w * rel_x);
        int new_y = (int)server->cursor->y - 15;
        if (new_y < TOPBAR_HEIGHT) new_y = TOPBAR_HEIGHT;

        view->maximized = false;
        view->fullscreen = false;
        view->x = new_x;
        view->y = new_y;
        view->width = restored_w;
        view->height = restored_h;

        if (view->xdg_toplevel && view->xdg_toplevel->base->initialized) {
            wlr_xdg_toplevel_set_maximized(view->xdg_toplevel, false);
            wlr_xdg_toplevel_set_size(view->xdg_toplevel, restored_w, restored_h);
        } else if (view->xwayland_surface) {
            wlr_xwayland_surface_set_maximized(view->xwayland_surface, false, false);
            wlr_xwayland_surface_configure(view->xwayland_surface, new_x, new_y, restored_w, restored_h);
        }
        wlr_scene_node_set_position(&view->scene_tree->node, view->x, view->y);
        view_update_workspace_clip(view);
    }

    server->grabbed_view = view;
    server->cursor_mode = CURSOR_MOVE;
    server->grab_button = 0;
    server->grab_x = server->cursor->x - view->x;
    server->grab_y = server->cursor->y - view->y;
    wlr_seat_pointer_clear_focus(server->seat);
}

static void xdg_toplevel_request_resize(struct wl_listener *listener, void *data) {
    struct wlr_xdg_toplevel_resize_event *event = data;
    aurade_view_t *view = wl_container_of(listener, view, request_resize);
    aurade_server_t *server = view->server;
    if (!server) return;
    server_start_resize(server, view, event->edges, server->cursor->x, server->cursor->y);
    server->grab_button = 0; // any mouse button release ends client resize
}

static void xdg_toplevel_request_maximize(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, request_maximize);

    // wlroots emits the same event for set_maximized and unset_maximized.
    // GTK's own headerbar sends this when the green button is clicked, so
    // honour both directions instead of only ever maximizing.
    bool requested = view->xdg_toplevel->requested.maximized;
    if (requested != view->maximized) {
        view_toggle_maximize(view);
    }
}

static void xdg_toplevel_request_minimize(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, request_minimize);
    view_minimize(view);
}

static void xdg_toplevel_request_fullscreen(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, request_fullscreen);
    bool requested = view->xdg_toplevel->requested.fullscreen;
    if (requested != view->fullscreen) {
        view_set_fullscreen(view, requested);
    }
}

static void xdg_toplevel_set_title(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, set_title);
    if (!view || !view->xdg_toplevel) return;

    if (view->server->focused_view == view && view->server->topbar) {
        const char *app_name = view->xdg_toplevel->title;
        if (!app_name || !*app_name) app_name = view->xdg_toplevel->app_id;
        topbar_set_active_app(view->server->topbar, app_name ? app_name : "Finder");
    }

    if (view->xdg_toplevel->title && (strcasestr(view->xdg_toplevel->title, "media viewer") ||
                                      strcasestr(view->xdg_toplevel->title, "image viewer") ||
                                      strcasestr(view->xdg_toplevel->title, "photo viewer"))) {
        if (!view->maximized && !view->fullscreen) {
            view_toggle_maximize(view);
        }
    }
    server_export_running_windows(view->server);
}

static void view_apply_decoration_request(aurade_view_t *view) {
    if (!view || !view->decoration) return;

    // AuraDE does not draw window decorations: every client is expected to
    // decorate itself. Clients that cannot draw a frame end up undecorated.
    if (!view->xdg_toplevel->base->initialized) {
        view->decoration_pending = true;
        return;
    }
    view->decoration_pending = false;
    wlr_xdg_toplevel_decoration_v1_set_mode(view->decoration,
        WLR_XDG_TOPLEVEL_DECORATION_V1_MODE_CLIENT_SIDE);
}

static void xdg_decoration_request_mode(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view =
        wl_container_of(listener, view, decoration_request_mode);
    view_apply_decoration_request(view);
}

static void xdg_decoration_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_t *view = wl_container_of(listener, view, decoration_destroy);
    wl_list_remove(&view->decoration_request_mode.link);
    wl_list_remove(&view->decoration_destroy.link);
    view->decoration = NULL;
    view->decoration_pending = false;
}

static void view_attach_decoration(aurade_view_t *view,
                                   struct wlr_xdg_toplevel_decoration_v1 *decoration) {
    if (!view || !decoration) return;
    if (view->decoration == decoration) {
        view_apply_decoration_request(view);
        return;
    }

    if (view->decoration) {
        wl_list_remove(&view->decoration_request_mode.link);
        wl_list_remove(&view->decoration_destroy.link);
        view->decoration = NULL;
    }

    view->decoration = decoration;
    view->decoration_request_mode.notify = xdg_decoration_request_mode;
    wl_signal_add(&decoration->events.request_mode,
                  &view->decoration_request_mode);
    view->decoration_destroy.notify = xdg_decoration_destroy;
    wl_signal_add(&decoration->events.destroy, &view->decoration_destroy);

    view_apply_decoration_request(view);
}

static void xdg_decoration_handle_new(struct wl_listener *listener, void *data) {
    struct wlr_xdg_toplevel_decoration_v1 *decoration = data;
    aurade_server_t *server =
        wl_container_of(listener, server, new_xdg_decoration);

    aurade_view_t *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->xdg_toplevel == decoration->toplevel) {
            view_attach_decoration(view, decoration);
            return;
        }
    }

    // xdg-decoration objects are normally created after the toplevel, but
    // tolerate the opposite order: server_new_xdg_toplevel() attaches any
    // decoration that already exists for the new toplevel.
    if (getenv("AURADE_DEBUG")) {
        fprintf(stderr, "[AURADE] decoration before view app_id=%s\n",
                decoration->toplevel->app_id ? decoration->toplevel->app_id : "?");
    }
}

// wlroots 0.20 no longer adds xdg-popups to the scene graph from
// wlr_scene_xdg_surface_create(): each popup (context menu, dropdown,
// tooltip, and nested submenus) has to be inserted explicitly. Popups live in
// a dedicated topmost scene layer so a menu is not hidden by another window,
// the menu bar or the Dock. Their position is kept relative to the owning
// window (and to the parent popup for submenus).
typedef struct aurade_popup {
    aurade_server_t *server;
    aurade_view_t *view;
    struct wlr_xdg_popup *xdg_popup;
    struct wlr_scene_tree *container;    // positioned relative to parent
    struct wlr_scene_tree *surface_tree; // xdg surface and its submenus
    struct wl_listener commit;
    struct wl_listener reposition;
    struct wl_listener destroy;
} aurade_popup_t;

static void popup_unconstrain(aurade_popup_t *popup) {
    aurade_view_t *view = popup->view;
    if (!view || !view->xdg_toplevel ||
        !view->xdg_toplevel->base->initialized) {
        return;
    }

    // The output box expressed in the coordinate system of the toplevel
    // surface, so the popup is flipped/shifted to stay on screen.
    int content_x = 0, content_y = 0;
    wlr_scene_node_coords(&view->content_tree->node, &content_x, &content_y);
    struct wlr_xdg_surface *toplevel = view->xdg_toplevel->base;
    int screen_w = view->server->screen_width > 0 ? view->server->screen_width : 1920;
    int screen_h = view->server->screen_height > 0 ? view->server->screen_height : 1080;
    struct wlr_box output_box = {
        .x = -content_x + toplevel->geometry.x,
        .y = -content_y + toplevel->geometry.y,
        .width = screen_w,
        .height = screen_h,
    };
    wlr_xdg_popup_unconstrain_from_box(popup->xdg_popup, &output_box);
}

static void popup_handle_commit(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_popup_t *popup = wl_container_of(listener, popup, commit);
    // A popup cannot be configured before its first commit. This is where the
    // initial configure (and the on-screen constraint) is sent.
    if (popup->xdg_popup->base->initial_commit) {
        popup_unconstrain(popup);
    }
}

static void popup_handle_reposition(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_popup_t *popup = wl_container_of(listener, popup, reposition);
    popup_unconstrain(popup);
}

static void popup_handle_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_popup_t *popup = wl_container_of(listener, popup, destroy);
    wl_list_remove(&popup->commit.link);
    wl_list_remove(&popup->reposition.link);
    wl_list_remove(&popup->destroy.link);
    if (popup->container) {
        wlr_scene_node_destroy(&popup->container->node);
    }
    free(popup);
}

// Close every client popup. Compositor-owned UI (menu bar, Dock, overlays,
// desktop) consumes clicks before they reach the seat, so wlroots never sees
// the outside press that would normally dismiss a popup grab.
static void dismiss_surface_popups(struct wlr_xdg_surface *surface) {
    if (!surface) return;
    struct wlr_xdg_popup *popup, *tmp;
    wl_list_for_each_safe(popup, tmp, &surface->popups, link) {
        if (popup->base) {
            dismiss_surface_popups(popup->base);
        }
        wlr_xdg_popup_destroy(popup);
    }
}

void server_dismiss_popups(aurade_server_t *server) {
    if (!server) return;
    aurade_view_t *view;
    wl_list_for_each(view, &server->views, link) {
        if (!view->xdg_toplevel || !view->xdg_toplevel->base) {
            continue;
        }
        dismiss_surface_popups(view->xdg_toplevel->base);
    }
}

static void server_new_xdg_popup(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, new_xdg_popup);
    struct wlr_xdg_popup *xdg_popup = data;

    if ((server->mission_control && server->mission_control->active) ||
        (server->launchpad && server->launchpad->active)) {
        wlr_xdg_popup_destroy(xdg_popup);
        return;
    }

    struct wlr_xdg_surface *parent_xdg = xdg_popup->parent
        ? wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent) : NULL;
    if (!parent_xdg) {
        return;
    }

    aurade_popup_t *parent_popup = NULL;
    aurade_view_t *view = NULL;
    struct wlr_scene_tree *parent_tree = NULL;
    bool is_toplevel_popup = false;

    if (parent_xdg->role == WLR_XDG_SURFACE_ROLE_TOPLEVEL) {
        view = parent_xdg->data;
        parent_tree = server->popup_tree;
        is_toplevel_popup = true;
    } else if (parent_xdg->role == WLR_XDG_SURFACE_ROLE_POPUP) {
        parent_popup = parent_xdg->data;
        if (!parent_popup) {
            return;
        }
        view = parent_popup->view;
        parent_tree = parent_popup->surface_tree;
    } else {
        return;
    }

    if (!view || !parent_tree) {
        return;
    }

    aurade_popup_t *popup = calloc(1, sizeof(*popup));
    if (!popup) {
        return;
    }
    popup->server = server;
    popup->view = view;
    popup->xdg_popup = xdg_popup;

    popup->container = wlr_scene_tree_create(parent_tree);
    if (!popup->container) {
        free(popup);
        return;
    }

    if (is_toplevel_popup) {
        int content_x = 0, content_y = 0;
        wlr_scene_node_coords(&view->content_tree->node, &content_x, &content_y);
        wlr_scene_node_set_position(&popup->container->node, content_x, content_y);
    }

    popup->surface_tree =
        wlr_scene_xdg_surface_create(popup->container, xdg_popup->base);
    if (!popup->surface_tree) {
        wlr_scene_node_destroy(&popup->container->node);
        free(popup);
        return;
    }

    // Popups and submenus find their parent through xdg_surface->data; the
    // scene node data lets hit-testing map a popup back to its window.
    xdg_popup->base->data = popup;
    popup->container->node.data = view;
    wlr_scene_node_raise_to_top(&popup->container->node);

    popup->commit.notify = popup_handle_commit;
    wl_signal_add(&xdg_popup->base->surface->events.commit, &popup->commit);
    popup->reposition.notify = popup_handle_reposition;
    wl_signal_add(&xdg_popup->events.reposition, &popup->reposition);
    popup->destroy.notify = popup_handle_destroy;
    wl_signal_add(&xdg_popup->events.destroy, &popup->destroy);

    if (getenv("AURADE_DEBUG")) {
        fprintf(stderr, "[AURADE] popup view=%p container=%p geo=%d,%d+%d,%d\n",
                (void *)view, (void *)popup->container,
                xdg_popup->base->geometry.x, xdg_popup->base->geometry.y,
                xdg_popup->base->geometry.width, xdg_popup->base->geometry.height);
    }
}

static void server_new_xdg_toplevel(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, new_xdg_toplevel);
    struct wlr_xdg_toplevel *xdg_toplevel = data;

    aurade_view_t *view = calloc(1, sizeof(*view));
    view->server = server;
    view->id = ++server->next_view_id;
    view->tile_order = view->id;
    view->tile_split_ratio = 0.5;
    view->xdg_toplevel = xdg_toplevel;
    view->workspace = server->current_workspace;

    // Create scene tree under current workspace scene tree
    view->scene_tree = wlr_scene_tree_create(server->workspace_trees[view->workspace]);
    xdg_toplevel->base->data = view;

    view->blur_node = wlr_scene_blur_create(view->scene_tree, 100, 100);
    if (view->blur_node) {
        wlr_scene_node_set_position(&view->blur_node->node, 0, 0);
        wlr_scene_blur_set_corner_radius(view->blur_node, 12);
        wlr_scene_node_set_enabled(&view->blur_node->node, false);
    }

    // The client surface fills the whole window: AuraDE never adds a frame.
    view->content_tree = wlr_scene_xdg_surface_create(view->scene_tree, xdg_toplevel->base);
    wlr_scene_node_set_position(&view->content_tree->node, 0, 0);
    if (view->blur_node) {
        wlr_scene_node_place_below(&view->blur_node->node, &view->content_tree->node);
    }

    view->map.notify = xdg_toplevel_map;
    wl_signal_add(&xdg_toplevel->base->surface->events.map, &view->map);

    view->unmap.notify = xdg_toplevel_unmap;
    wl_signal_add(&xdg_toplevel->base->surface->events.unmap, &view->unmap);

    view->destroy.notify = xdg_toplevel_destroy;
    wl_signal_add(&xdg_toplevel->events.destroy, &view->destroy);

    view->commit.notify = xdg_surface_commit_debug;
    wl_signal_add(&xdg_toplevel->base->surface->events.commit, &view->commit);

    view->configure.notify = xdg_surface_configure_debug;
    wl_signal_add(&xdg_toplevel->base->events.configure, &view->configure);

    view->request_move.notify = xdg_toplevel_request_move;
    wl_signal_add(&xdg_toplevel->events.request_move, &view->request_move);

    view->request_resize.notify = xdg_toplevel_request_resize;
    wl_signal_add(&xdg_toplevel->events.request_resize, &view->request_resize);

    view->request_maximize.notify = xdg_toplevel_request_maximize;
    wl_signal_add(&xdg_toplevel->events.request_maximize, &view->request_maximize);

    view->request_minimize.notify = xdg_toplevel_request_minimize;
    wl_signal_add(&xdg_toplevel->events.request_minimize, &view->request_minimize);

    view->request_fullscreen.notify = xdg_toplevel_request_fullscreen;
    wl_signal_add(&xdg_toplevel->events.request_fullscreen, &view->request_fullscreen);

    view->set_title.notify = xdg_toplevel_set_title;
    wl_signal_add(&xdg_toplevel->events.set_title, &view->set_title);

    wl_list_insert(&server->views, &view->link);

    if (server->xdg_decoration_manager) {
        struct wlr_xdg_toplevel_decoration_v1 *decoration;
        wl_list_for_each(decoration, &server->xdg_decoration_manager->decorations, link) {
            if (decoration->toplevel == xdg_toplevel) {
                view_attach_decoration(view, decoration);
                break;
            }
        }
    }
}

void server_init_xdg_shell(aurade_server_t *server) {
    server->xdg_shell = wlr_xdg_shell_create(server->wl_display, 3);
    server->new_xdg_toplevel.notify = server_new_xdg_toplevel;
    wl_signal_add(&server->xdg_shell->events.new_toplevel, &server->new_xdg_toplevel);

    server->new_xdg_popup.notify = server_new_xdg_popup;
    wl_signal_add(&server->xdg_shell->events.new_popup, &server->new_xdg_popup);

    server->xdg_decoration_manager =
        wlr_xdg_decoration_manager_v1_create(server->wl_display);
    if (server->xdg_decoration_manager) {
        server->new_xdg_decoration.notify = xdg_decoration_handle_new;
        wl_signal_add(&server->xdg_decoration_manager->events.new_toplevel_decoration,
                      &server->new_xdg_decoration);
    }
}
