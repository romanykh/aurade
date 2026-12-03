#include "wallpaper.h"
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static void wallpaper_draw_default_nvg(NVGcontext *vg, float w, float h) {
    NVGpaint bg = nvgLinearGradient(vg, 0.0f, 0.0f, w * 0.9f, h,
                                    nvgRGBAf(0.035f, 0.055f, 0.125f, 1.0f),
                                    nvgRGBAf(0.050f, 0.330f, 0.430f, 1.0f));
    nvgBeginPath(vg);
    nvgRect(vg, 0.0f, 0.0f, w, h);
    nvgFillPaint(vg, bg);
    nvgFill(vg);

    NVGpaint glow1 = nvgRadialGradient(vg, w * 0.25f, h * 0.28f, h * 0.05f, h * 0.65f,
                                       nvgRGBAf(0.28f, 0.12f, 0.38f, 0.65f),
                                       nvgRGBAf(0.28f, 0.12f, 0.38f, 0.0f));
    nvgBeginPath(vg);
    nvgRect(vg, 0.0f, 0.0f, w, h);
    nvgFillPaint(vg, glow1);
    nvgFill(vg);

    NVGpaint glow2 = nvgRadialGradient(vg, w * 0.78f, h * 0.62f, h * 0.05f, h * 0.60f,
                                       nvgRGBAf(0.18f, 0.26f, 0.56f, 0.55f),
                                       nvgRGBAf(0.18f, 0.26f, 0.56f, 0.0f));
    nvgBeginPath(vg);
    nvgRect(vg, 0.0f, 0.0f, w, h);
    nvgFillPaint(vg, glow2);
    nvgFill(vg);

    NVGpaint vig = nvgRadialGradient(vg, w * 0.5f, h * 0.45f, h * 0.20f, w * 0.72f,
                                     nvgRGBAf(0.0f, 0.0f, 0.0f, 0.0f),
                                     nvgRGBAf(0.0f, 0.0f, 0.0f, 0.34f));
    nvgBeginPath(vg);
    nvgRect(vg, 0.0f, 0.0f, w, h);
    nvgFillPaint(vg, vig);
    nvgFill(vg);
}

static void wallpaper_render(aurade_wallpaper_t *wp) {
    if (!wp || !wp->scene_buffer || !nvg_renderer_available()) return;

    int w = wp->width > 0 ? wp->width : 1920;
    int h = wp->height > 0 ? wp->height : 1080;

    if (!wp->nvg_buf) {
        wp->nvg_buf = nvg_buffer_create(w, h);
    } else if (wp->nvg_buf->width != w || wp->nvg_buf->height != h) {
        nvg_buffer_resize(wp->nvg_buf, w, h);
    }
    if (!wp->nvg_buf) return;

    const char *path = (wp->server && wp->server->config.wallpaper_path[0])
                       ? wp->server->config.wallpaper_path : NULL;
    if (wp->image) {
        aura_image_unref(wp->image);
        wp->image = NULL;
    }
    wp->custom_image = false;
    if (path && access(path, R_OK) == 0) {
        int max_dim = (w > h ? w : h);
        if (max_dim < 1080) max_dim = 1080;
        wp->image = aura_image_from_file(path, max_dim, max_dim);
        if (wp->image) {
            wp->custom_image = true;
        }
    }

    NVGcontext *vg = nvg_buffer_begin(wp->nvg_buf);
    if (!vg) return;

    float wf = (float)w;
    float hf = (float)h;

    if (wp->image) {
        int img_id = nvg_image_from_aura(vg, wp->image);
        if (img_id > 0) {
            nvgBeginPath(vg);
            nvgRect(vg, 0.0f, 0.0f, wf, hf);
            nvgFillColor(vg, nvgRGBAf(0.02f, 0.02f, 0.03f, 1.0f));
            nvgFill(vg);

            float scale_x = wf / (float)wp->image->width;
            float scale_y = hf / (float)wp->image->height;
            float scale = scale_x > scale_y ? scale_x : scale_y;
            float draw_w = (float)wp->image->width * scale;
            float draw_h = (float)wp->image->height * scale;
            float ox = (wf - draw_w) * 0.5f;
            float oy = (hf - draw_h) * 0.5f;

            NVGpaint ip = nvgImagePattern(vg, ox, oy, draw_w, draw_h, 0.0f, img_id, 1.0f);
            nvgBeginPath(vg);
            nvgRect(vg, 0.0f, 0.0f, wf, hf);
            nvgFillPaint(vg, ip);
            nvgFill(vg);

            NVGpaint vig = nvgRadialGradient(vg, wf * 0.5f, hf * 0.5f, hf * 0.25f, wf * 0.72f,
                                             nvgRGBAf(0.0f, 0.0f, 0.0f, 0.0f),
                                             nvgRGBAf(0.0f, 0.0f, 0.0f, 0.28f));
            nvgBeginPath(vg);
            nvgRect(vg, 0.0f, 0.0f, wf, hf);
            nvgFillPaint(vg, vig);
            nvgFill(vg);
        } else {
            wallpaper_draw_default_nvg(vg, wf, hf);
        }
    } else {
        wallpaper_draw_default_nvg(vg, wf, hf);
    }

    nvg_buffer_end(wp->nvg_buf, wp->scene_buffer);
    if (wp->swipe_clone) {
        nvg_buffer_bind_scene(wp->nvg_buf, wp->swipe_clone);
    }
}

aurade_wallpaper_t *wallpaper_create(aurade_server_t *server) {
    aurade_wallpaper_t *wp = calloc(1, sizeof(*wp));
    if (!wp) return NULL;
    wp->server = server;
    wp->width = server->screen_width > 0 ? server->screen_width : 1920;
    wp->height = server->screen_height > 0 ? server->screen_height : 1080;

    wp->scene_buffer = wlr_scene_buffer_create(server->wallpaper_tree, NULL);
    wlr_scene_node_set_position(&wp->scene_buffer->node, 0, 0);

    wp->swipe_clone = wlr_scene_buffer_create(server->wallpaper_tree, NULL);
    if (wp->swipe_clone) {
        wlr_scene_node_set_position(&wp->swipe_clone->node, 0, 0);
        wlr_scene_node_set_enabled(&wp->swipe_clone->node, false);
    }

    const float div_col[4] = { 0.0f, 0.0f, 0.0f, 0.85f };
    wp->swipe_divider = wlr_scene_rect_create(server->wallpaper_tree, 2, wp->height, div_col);
    if (wp->swipe_divider) {
        wlr_scene_node_set_position(&wp->swipe_divider->node, 0, 0);
        wlr_scene_node_set_enabled(&wp->swipe_divider->node, false);
    }

    wp->overview_blur_node = wlr_scene_blur_create(server->wallpaper_tree, wp->width, wp->height);
    if (wp->overview_blur_node) {
        wlr_scene_blur_set_corner_radius(wp->overview_blur_node, 0);
        wlr_scene_blur_set_liquid_glass(wp->overview_blur_node, false);
        wlr_scene_node_set_position(&wp->overview_blur_node->node, 0, 0);
        wlr_scene_node_set_enabled(&wp->overview_blur_node->node, false);
    }

    wallpaper_render(wp);
    return wp;
}

void wallpaper_resize(aurade_wallpaper_t *wp, int width, int height) {
    if (!wp || width <= 0 || height <= 0) return;
    if (wp->width == width && wp->height == height) return;
    wp->width = width;
    wp->height = height;
    if (wp->swipe_divider) {
        wlr_scene_rect_set_size(wp->swipe_divider, 2, height);
    }
    if (wp->overview_blur_node) {
        wlr_scene_blur_set_size(wp->overview_blur_node, width, height);
    }
    wallpaper_render(wp);
}

void wallpaper_reload(aurade_wallpaper_t *wp) {
    if (!wp) return;
    wallpaper_render(wp);
    if (wp->server) schedule_all_outputs(wp->server);
}

void wallpaper_set_overview_blur(aurade_wallpaper_t *wp, double progress) {
    if (!wp || !wp->overview_blur_node) return;
    if (progress <= 0.01) {
        wlr_scene_node_set_enabled(&wp->overview_blur_node->node, false);
        return;
    }
    if (progress > 1.0) progress = 1.0;
    wlr_scene_blur_set_size(wp->overview_blur_node, wp->width, wp->height);
    wlr_scene_blur_set_alpha(wp->overview_blur_node, (float)progress);
    wlr_scene_blur_set_strength(wp->overview_blur_node,
        wp->server ? (float)wp->server->config.glass_workspace_overview.blur : 1.0f);
    wlr_scene_node_set_enabled(&wp->overview_blur_node->node, true);
}

void wallpaper_set_swipe_offset(aurade_wallpaper_t *wp, int x1, bool has_second, int x2) {
    if (!wp || !wp->scene_buffer) return;
    wlr_scene_node_set_position(&wp->scene_buffer->node, x1, 0);
    if (wp->swipe_clone) {
        if (has_second && wp->nvg_buf && wp->nvg_buf->tex != 0) {
            wlr_scene_node_set_position(&wp->swipe_clone->node, x2, 0);
            wlr_scene_node_set_enabled(&wp->swipe_clone->node, true);
        } else {
            wlr_scene_node_set_enabled(&wp->swipe_clone->node, false);
        }
    }
    if (wp->swipe_divider) {
        if (has_second) {
            int seam = x2 > x1 ? x2 : x1;
            wlr_scene_node_set_position(&wp->swipe_divider->node, seam - 1, 0);
            wlr_scene_node_set_enabled(&wp->swipe_divider->node, true);
        } else {
            wlr_scene_node_set_enabled(&wp->swipe_divider->node, false);
        }
    }
}

void wallpaper_destroy(aurade_wallpaper_t *wp) {
    if (!wp) return;
    if (wp->image) {
        aura_image_unref(wp->image);
        wp->image = NULL;
    }
    if (wp->nvg_buf) {
        nvg_buffer_destroy(wp->nvg_buf);
        wp->nvg_buf = NULL;
    }
    if (wp->swipe_clone) {
        wlr_scene_node_destroy(&wp->swipe_clone->node);
        wp->swipe_clone = NULL;
    }
    if (wp->swipe_divider) {
        wlr_scene_node_destroy(&wp->swipe_divider->node);
        wp->swipe_divider = NULL;
    }
    if (wp->overview_blur_node) {
        wlr_scene_node_destroy(&wp->overview_blur_node->node);
        wp->overview_blur_node = NULL;
    }
    free(wp);
}
