#include "osd.h"
#include <stdlib.h>
#include <stdio.h>
#include <math.h>

#define OSD_BUFFER_W 260
#define OSD_BUFFER_H 72
#define OSD_PILL_W   236.0
#define OSD_PILL_H   46.0
#define OSD_CORNER   23.0
#define OSD_PAD_X    12.0
#define OSD_PAD_Y    13.0

aurade_osd_t *osd_create(aurade_server_t *server) {
    aurade_osd_t *osd = calloc(1, sizeof(*osd));
    if (!osd) return NULL;
    osd->server = server;
    osd->screen_width = server->screen_width > 0 ? server->screen_width : 1920;
    osd->screen_height = server->screen_height > 0 ? server->screen_height : 1080;
    osd->type = OSD_TYPE_NONE;
    osd->level = 0.5;
    osd->muted = false;
    osd->alpha = 0.0;
    osd->timer = 0.0;
    osd->visible = false;

    if (nvg_renderer_available()) {
        osd->nvg_buf = nvg_buffer_create(OSD_BUFFER_W, OSD_BUFFER_H);
    }
    osd->scene_buffer = wlr_scene_buffer_create(server->overlay_tree, NULL);
    osd->blur_node = wlr_scene_blur_create(server->overlay_tree, (int)OSD_PILL_W, (int)OSD_PILL_H);

    int pos_x = (osd->screen_width - OSD_BUFFER_W) / 2;
    int pos_y = 54;
    wlr_scene_node_set_position(&osd->scene_buffer->node, pos_x, pos_y);
    wlr_scene_node_set_enabled(&osd->scene_buffer->node, false);

    if (osd->blur_node) {
        wlr_scene_node_place_below(&osd->blur_node->node, &osd->scene_buffer->node);
        wlr_scene_node_set_position(&osd->blur_node->node, pos_x + (int)OSD_PAD_X, pos_y + (int)OSD_PAD_Y);
        wlr_scene_blur_set_corner_radius(osd->blur_node, (int)OSD_CORNER);
        wlr_scene_blur_set_liquid_glass(osd->blur_node, server->config.glass_osd.liquid_glass);
        float str = (float)server->config.glass_osd.blur;
        wlr_scene_blur_set_strength(osd->blur_node, str);
        wlr_scene_node_set_enabled(&osd->blur_node->node, false);
    }

    return osd;
}

static int osd_fade_timer_cb(void *data) {
    aurade_osd_t *osd = data;
    if (!osd || !osd->visible) return 0;
    osd->timer = 0.0;
    if (osd->server) schedule_all_outputs(osd->server);
    return 0;
}

void osd_destroy(aurade_osd_t *osd) {
    if (!osd) return;
    if (osd->fade_timer) {
        wl_event_source_remove(osd->fade_timer);
        osd->fade_timer = NULL;
    }
    if (osd->nvg_buf) {
        nvg_buffer_destroy(osd->nvg_buf);
        osd->nvg_buf = NULL;
    }
    free(osd);
}

void osd_resize(aurade_osd_t *osd, int width, int height) {
    if (!osd) return;
    osd->screen_width = width;
    osd->screen_height = height;
    int pos_x = (width - OSD_BUFFER_W) / 2;
    int pos_y = 54;
    if (osd->scene_buffer) {
        wlr_scene_node_set_position(&osd->scene_buffer->node, pos_x, pos_y);
    }
    if (osd->blur_node) {
        wlr_scene_node_set_position(&osd->blur_node->node, pos_x + (int)OSD_PAD_X, pos_y + (int)OSD_PAD_Y);
    }
}

static void osd_arm_fade_timer(aurade_osd_t *osd, int delay_ms) {
    if (!osd || !osd->server || !osd->server->wl_display) return;
    if (!osd->fade_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(osd->server->wl_display);
        osd->fade_timer = wl_event_loop_add_timer(loop, osd_fade_timer_cb, osd);
    }
    if (osd->fade_timer) {
        wl_event_source_timer_update(osd->fade_timer, delay_ms);
    }
}

void osd_show_volume(aurade_osd_t *osd, double level, bool muted) {
    if (!osd) return;
    if (level < 0.0) level = 0.0;
    if (level > 1.0) level = 1.0;

    osd->type = OSD_TYPE_VOLUME;
    osd->level = level;
    osd->muted = muted;
    osd->alpha = 1.0;
    osd->timer = 1.35;
    osd->visible = true;

    osd_arm_fade_timer(osd, 1350);

    if (osd->scene_buffer) {
        wlr_scene_node_set_enabled(&osd->scene_buffer->node, true);
        wlr_scene_node_raise_to_top(&osd->scene_buffer->node);
        if (osd->blur_node) {
            wlr_scene_node_place_below(&osd->blur_node->node, &osd->scene_buffer->node);
        }
    }
    osd_render(osd);
    if (osd->server) schedule_all_outputs(osd->server);
}

void osd_show_brightness(aurade_osd_t *osd, double level) {
    if (!osd) return;
    if (level < 0.0) level = 0.0;
    if (level > 1.0) level = 1.0;

    osd->type = OSD_TYPE_BRIGHTNESS;
    osd->level = level;
    osd->muted = false;
    osd->alpha = 1.0;
    osd->timer = 1.35;
    osd->visible = true;

    osd_arm_fade_timer(osd, 1350);

    if (osd->scene_buffer) {
        wlr_scene_node_set_enabled(&osd->scene_buffer->node, true);
        wlr_scene_node_raise_to_top(&osd->scene_buffer->node);
        if (osd->blur_node) {
            wlr_scene_node_place_below(&osd->blur_node->node, &osd->scene_buffer->node);
        }
    }
    osd_render(osd);
    if (osd->server) schedule_all_outputs(osd->server);
}

bool osd_is_animating(const aurade_osd_t *osd) {
    if (!osd || !osd->visible) return false;
    return osd->timer <= 0.0; // Only animating when actively fading out
}

void osd_tick(aurade_osd_t *osd, double dt) {
    if (!osd || !osd->visible) return;

    if (osd->timer > 0.0) {
        return; // Handled reactively by fade_timer without burning VBlank frames
    }

    osd->alpha -= dt * 3.8; // Smooth fade out in ~0.26s
    if (osd->alpha <= 0.0) {
        osd->alpha = 0.0;
        osd->visible = false;
        if (osd->scene_buffer) {
            wlr_scene_node_set_enabled(&osd->scene_buffer->node, false);
        }
        if (osd->blur_node) {
            wlr_scene_node_set_enabled(&osd->blur_node->node, false);
        }
        return;
    }
    osd_render(osd);
}

void osd_render(aurade_osd_t *osd) {
    if (!osd || !osd->nvg_buf || !nvg_renderer_available()) return;

    double a = osd->alpha;
    if (a <= 0.001) {
        if (osd->blur_node) wlr_scene_node_set_enabled(&osd->blur_node->node, false);
        return;
    }
    if (a > 1.0) a = 1.0;

    glass_element_t go = osd->server ? osd->server->config.glass_osd : (glass_element_t){ 0.85, 1.0, true };
    bool liquid = go.liquid_glass;
    bool blur_enabled = (go.blur > 0.01 || liquid);

    if (osd->blur_node) {
        if (blur_enabled && a > 0.05) {
            wlr_scene_blur_set_liquid_glass(osd->blur_node, liquid);
            wlr_scene_blur_set_strength(osd->blur_node, (float)go.blur);
            wlr_scene_blur_set_alpha(osd->blur_node, (float)a);
            wlr_scene_node_set_enabled(&osd->blur_node->node, true);
            wlr_scene_node_place_below(&osd->blur_node->node, &osd->scene_buffer->node);
        } else {
            wlr_scene_node_set_enabled(&osd->blur_node->node, false);
        }
    }

    double px = OSD_PAD_X;
    double py = OSD_PAD_Y;
    double pw = OSD_PILL_W;
    double ph = OSD_PILL_H;
    const style_rule_t *sr_osd = osd->server ? styles_get(osd->server->styles, "osd", STYLE_STATE_NORMAL) : NULL;
    double pr = (sr_osd && sr_osd->has_border_radius) ? (double)sr_osd->border_radius : OSD_CORNER;

    if (osd->scene_buffer && sr_osd && (sr_osd->has_position || sr_osd->has_margin_bottom || sr_osd->has_margin_top)) {
        int sw = osd->screen_width > 0 ? osd->screen_width : 1920;
        int sh = osd->screen_height > 0 ? osd->screen_height : 1080;
        int sx = (sw - OSD_BUFFER_W) / 2;
        int sy = sh - OSD_BUFFER_H - (int)roundf(sr_osd->has_margin_bottom ? sr_osd->margin_bottom : 86.0f);
        if (sr_osd->has_position) {
            if (sr_osd->position == STYLE_POS_TOP) {
                sy = 28 + (int)roundf(sr_osd->has_margin_top ? sr_osd->margin_top : 18.0f);
            } else if (sr_osd->position == STYLE_POS_CENTER) {
                sy = (sh - OSD_BUFFER_H) / 2;
            }
        }
        wlr_scene_node_set_position(&osd->scene_buffer->node, sx, sy);
        if (osd->blur_node) {
            wlr_scene_node_set_position(&osd->blur_node->node, sx + (int)OSD_PAD_X, sy + (int)OSD_PAD_Y);
            wlr_scene_blur_set_corner_radius(osd->blur_node, (int)lround(pr));
        }
    }

    if (osd->nvg_buf && nvg_renderer_available()) {
        NVGcontext *vg = nvg_buffer_begin(osd->nvg_buf);
        if (vg) {
            float fx = (float)px, fy = (float)py, fw = (float)pw, fh = (float)ph, fr = (float)pr;
            float fa = (float)a, fop = (float)(a * go.opacity);

            if (sr_osd && (sr_osd->has_bg || sr_osd->has_bg_grad)) {
                nvgBeginPath(vg);
                nvgRoundedRect(vg, fx, fy, fw, fh, fr);
                if (sr_osd->has_bg_grad) {
                    nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh,
                                                       nvgRGBAf(sr_osd->bg_grad_start.r, sr_osd->bg_grad_start.g,
                                                                sr_osd->bg_grad_start.b, sr_osd->bg_grad_start.a * fa),
                                                       nvgRGBAf(sr_osd->bg_grad_end.r, sr_osd->bg_grad_end.g,
                                                                sr_osd->bg_grad_end.b, sr_osd->bg_grad_end.a * fa)));
                } else {
                    nvgFillColor(vg, nvgRGBAf(sr_osd->bg.r, sr_osd->bg.g, sr_osd->bg.b, sr_osd->bg.a * fa));
                }
                nvgFill(vg);
                style_color_t bc = sr_osd->has_border_color ? sr_osd->border_color : (style_color_t){1, 1, 1, 0.20f};
                nvgStrokeColor(vg, nvgRGBAf(bc.r, bc.g, bc.b, bc.a * fa));
                nvgStrokeWidth(vg, sr_osd->has_border_width ? sr_osd->border_width : 1.0f);
                nvgStroke(vg);
            } else if (liquid) {
                nvgBeginPath(vg);
                nvgRoundedRect(vg, fx, fy, fw, fh, fr);
                nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh,
                                                   nvgRGBAf(0.14f, 0.16f, 0.22f, 0.28f * fop),
                                                   nvgRGBAf(0.06f, 0.07f, 0.10f, 0.40f * fop)));
                nvgFill(vg);
                nvgSave(vg);
                nvgScissor(vg, fx, fy, fw, fh * 0.40f);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, fx, fy, fw, fh, fr);
                nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh * 0.40f,
                                                   nvgRGBAf(1.0f, 1.0f, 1.0f, 0.04f * fop),
                                                   nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f)));
                nvgFill(vg);
                nvgRestore(vg);
                nvg_draw_refractive_glass_rim(vg, fx, fy, fw, fh, fr, 0.90f * fop);
            } else {
                nvgBeginPath(vg);
                nvgRoundedRect(vg, fx, fy, fw, fh, fr);
                nvgFillColor(vg, nvgRGBAf(0.11f, 0.12f, 0.15f, fop));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.18f * fop));
                nvgStrokeWidth(vg, 1.0f);
                nvgStroke(vg);
            }

            float icx = fx + 25.0f, icy = fy + fh * 0.5f;
            if (osd->type == OSD_TYPE_VOLUME) {
                // Speaker cone
                nvgBeginPath(vg);
                nvgMoveTo(vg, icx - 7.5f, icy - 2.6f);
                nvgLineTo(vg, icx - 4.0f, icy - 2.6f);
                nvgLineTo(vg, icx + 0.5f, icy - 6.5f);
                nvgLineTo(vg, icx + 0.5f, icy + 6.5f);
                nvgLineTo(vg, icx - 4.0f, icy + 2.6f);
                nvgLineTo(vg, icx - 7.5f, icy + 2.6f);
                nvgClosePath(vg);
                nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.95f * fa));
                nvgFill(vg);
                // Sound waves
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.90f * fa));
                nvgStrokeWidth(vg, 1.6f);
                nvgLineCap(vg, NVG_ROUND);
                nvgBeginPath(vg);
                nvgArc(vg, icx + 1.5f, icy, 3.8f, -0.7f, 0.7f, NVG_CW);
                nvgStroke(vg);
                nvgBeginPath(vg);
                nvgArc(vg, icx + 1.5f, icy, 6.8f, -0.75f, 0.75f, NVG_CW);
                nvgStroke(vg);
                if (osd->muted) {
                    nvgBeginPath(vg);
                    nvgMoveTo(vg, icx - 9.0f, icy + 8.0f);
                    nvgLineTo(vg, icx + 9.0f, icy - 8.0f);
                    nvgStrokeColor(vg, nvgRGBAf(1.0f, 0.28f, 0.28f, 0.95f * fa));
                    nvgStrokeWidth(vg, 2.0f);
                    nvgStroke(vg);
                }
            } else if (osd->type == OSD_TYPE_BRIGHTNESS) {
                nvgBeginPath(vg);
                nvgCircle(vg, icx, icy, 4.2f);
                nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.95f * fa));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.95f * fa));
                nvgStrokeWidth(vg, 1.6f);
                nvgLineCap(vg, NVG_ROUND);
                for (int i = 0; i < 8; i++) {
                    float ang = (float)i * (float)(M_PI / 4.0);
                    nvgBeginPath(vg);
                    nvgMoveTo(vg, icx + cosf(ang) * 6.4f, icy + sinf(ang) * 6.4f);
                    nvgLineTo(vg, icx + cosf(ang) * 9.0f, icy + sinf(ang) * 9.0f);
                    nvgStroke(vg);
                }
            }

            float track_x = fx + 48.0f, track_h = 7.0f;
            float track_y = fy + (fh - track_h) * 0.5f;
            float track_w = 126.0f, track_r = track_h * 0.5f;

            nvgBeginPath(vg);
            nvgRoundedRect(vg, track_x, track_y, track_w, track_h, track_r);
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.22f * fa));
            nvgFill(vg);

            double fill_p = (osd->type == OSD_TYPE_VOLUME && osd->muted) ? 0.0 : osd->level;
            if (fill_p > 1.0) fill_p = 1.0;
            if (fill_p < 0.0) fill_p = 0.0;
            float fill_w = track_w * (float)fill_p;
            if (fill_w > 0.5f) {
                if (fill_w < track_h) fill_w = track_h;
                nvgBeginPath(vg);
                nvgRoundedRect(vg, track_x, track_y, fill_w, track_h, track_r);
                nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.95f * fa));
                nvgFill(vg);
            }

            char str[32];
            if (osd->type == OSD_TYPE_VOLUME && osd->muted) {
                snprintf(str, sizeof(str), "Mute");
            } else {
                snprintf(str, sizeof(str), "%d%%", (int)lround(osd->level * 100.0));
            }
            nvg_draw_text(vg, str, 11.5f, true, 1.0f, 1.0f, 1.0f, 0.92f * fa,
                          track_x + track_w + 14.0f, fy + fh * 0.5f, false, true);

            nvg_buffer_end(osd->nvg_buf, osd->scene_buffer);
            return;
        }
    }
}
