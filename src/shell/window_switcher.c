#include "window_switcher.h"
#include "dock.h"
#include "topbar.h"
#include "../window/workspace.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WS_SHADOW_PAD  24
#define WS_TILE_W     112
#define WS_TILE_H     104
#define WS_TILE_GAP    12
#define WS_PAD_X       24
#define WS_PAD_TOP     20
#define WS_FOOTER_H    42
#define WS_PAD_BOTTOM  14
#define WS_CORNER_R  22.0f

static void ws_clear_items(aurade_window_switcher_t *sw) {
    if (!sw) return;
    for (int i = 0; i < sw->count; i++) {
        if (sw->items[i].icon) {
            aura_image_unref(sw->items[i].icon);
            sw->items[i].icon = NULL;
        }
    }
    sw->count = 0;
}

static bool ws_view_is_switchable(const aurade_view_t *view) {
    if (!view) return false;
    if (view->anim_type == VIEW_ANIM_CLOSE) return false;
    if (view->xdg_toplevel) {
        return view->xdg_toplevel->base &&
               view->xdg_toplevel->base->surface &&
               view->xdg_toplevel->base->surface->mapped;
    }
    if (view->xwayland_surface) {
        return view->xwayland_surface->surface &&
               view->xwayland_surface->surface->mapped &&
               !view->xwayland_surface->override_redirect;
    }
    return false;
}

static void ws_resolve_app_meta(aurade_server_t *server, aurade_view_t *view,
                                char *out_name, size_t name_sz,
                                aura_image_t **out_icon) {
    *out_icon = NULL;
    const char *app_id = view_get_app_id(view);
    desktop_app_t *app = NULL;

    if (server && server->apps && app_id && app_id[0]) {
        app = apps_find(server->apps, app_id);
        if (!app && strchr(app_id, '.')) {
            const char *dot = strrchr(app_id, '.');
            if (dot && *(dot + 1)) {
                app = apps_find(server->apps, dot + 1);
            }
        }
        if (!app) {
            for (int a = 0; a < server->apps->count; a++) {
                desktop_app_t *cand = &server->apps->apps[a];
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
        snprintf(out_name, name_sz, "%s", app->name[0] ? app->name : (app_id ? app_id : "Window"));
        if (app->icon_surface) {
            *out_icon = aura_image_ref(app->icon_surface);
        } else if (app->icon_name[0]) {
            *out_icon = apps_load_icon(app->icon_name);
        }
    } else if (app_id && app_id[0]) {
        snprintf(out_name, name_sz, "%s", app_id);
    } else {
        snprintf(out_name, name_sz, "Window");
    }

    if (!*out_icon && app_id && app_id[0]) {
        *out_icon = apps_load_icon(app_id);
        if (!*out_icon && strchr(app_id, '.')) {
            const char *dot = strrchr(app_id, '.');
            if (dot && *(dot + 1)) {
                *out_icon = apps_load_icon(dot + 1);
            }
        }
    }
}

static void ws_collect_views(aurade_window_switcher_t *sw) {
    ws_clear_items(sw);
    if (!sw || !sw->server) return;

    aurade_view_t *view;
    wl_list_for_each(view, &sw->server->views, link) {
        if (sw->count >= WS_MAX_ITEMS) break;
        if (!ws_view_is_switchable(view)) continue;

        ws_item_t *it = &sw->items[sw->count++];
        memset(it, 0, sizeof(*it));
        it->view_id = view->id;
        it->workspace = view->workspace;
        it->minimized = view->minimized;

        ws_resolve_app_meta(sw->server, view, it->app_name, sizeof(it->app_name), &it->icon);
        const char *title = view_get_title(view);
        snprintf(it->title, sizeof(it->title), "%s",
                 (title && title[0]) ? title : it->app_name);
    }
}

static void ws_compute_layout(aurade_window_switcher_t *sw) {
    int screen_w = sw->screen_width > 0 ? sw->screen_width : 1920;
    int screen_h = sw->screen_height > 0 ? sw->screen_height : 1080;

    sw->tile_w = WS_TILE_W;
    sw->tile_h = WS_TILE_H;
    sw->tile_gap = WS_TILE_GAP;
    sw->pad_x = WS_PAD_X;
    sw->pad_top = WS_PAD_TOP;
    sw->panel_h = WS_PAD_TOP + WS_TILE_H + WS_FOOTER_H + WS_PAD_BOTTOM;

    int max_panel_w = screen_w - 96;
    if (max_panel_w > 1120) max_panel_w = 1120;
    if (max_panel_w < 280) max_panel_w = 280;

    int avail = max_panel_w - 2 * sw->pad_x;
    int max_vis = (avail + sw->tile_gap) / (sw->tile_w + sw->tile_gap);
    if (max_vis < 1) max_vis = 1;

    int vis = sw->count < max_vis ? sw->count : max_vis;
    if (vis < 1) vis = 1;
    sw->visible_count = vis;

    int content_w = 2 * sw->pad_x + vis * sw->tile_w + (vis - 1) * sw->tile_gap;
    sw->panel_w = content_w < 280 ? 280 : content_w;
    sw->panel_x = (screen_w - sw->panel_w) / 2;
    sw->panel_y = (screen_h - sw->panel_h) / 2;

    if (sw->count <= vis) {
        sw->scroll_offset = 0;
    } else {
        if (sw->selected < sw->scroll_offset) {
            sw->scroll_offset = sw->selected;
        }
        if (sw->selected >= sw->scroll_offset + vis) {
            sw->scroll_offset = sw->selected - vis + 1;
        }
        if (sw->scroll_offset < 0) sw->scroll_offset = 0;
        if (sw->scroll_offset > sw->count - vis) sw->scroll_offset = sw->count - vis;
    }
}

/* Truncate UTF-8 text cleanly on codepoint boundaries so glyphs fit inside max_w. */
static void ws_ellipsize_utf8(NVGcontext *vg, const char *src, float font_size, bool bold,
                              float max_w, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!src || !src[0]) return;

    snprintf(out, out_sz, "%s", src);
    if (!vg || nvg_text_width(vg, out, font_size, bold) <= max_w) {
        return;
    }

    size_t len = strlen(src);
    if (len >= out_sz) len = out_sz - 1;
    while (len > 0) {
        // Step back to the start of the previous UTF-8 codepoint.
        len--;
        while (len > 0 && (((unsigned char)src[len] & 0xC0) == 0x80)) {
            len--;
        }
        if (len + 4 > out_sz) continue;
        memcpy(out, src, len);
        memcpy(out + len, "...", 4);
        if (nvg_text_width(vg, out, font_size, bold) <= max_w) {
            return;
        }
    }
    snprintf(out, out_sz, "...");
}

static void ws_draw_fallback_badge(NVGcontext *vg, const char *name,
                                   float x, float y, float sz) {
    unsigned int hash = 2166136261u;
    const char *p = (name && name[0]) ? name : "W";
    for (const char *s = p; *s; s++) {
        hash = (hash ^ (unsigned char)tolower((unsigned char)*s)) * 16777619u;
    }
    float hue = (float)(hash % 360) / 360.0f;
    NVGcolor c1 = nvgHSLA(hue, 0.58f, 0.52f, 240);
    NVGcolor c2 = nvgHSLA(hue, 0.65f, 0.36f, 245);

    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, sz, sz, sz * 0.24f);
    nvgFillPaint(vg, nvgLinearGradient(vg, x, y, x, y + sz, c1, c2));
    nvgFill(vg);

    char letter[8] = "W";
    unsigned char c0 = (unsigned char)p[0];
    if (c0 < 0x80) {
        letter[0] = (char)toupper(c0);
        letter[1] = '\0';
    } else {
        size_t clen = 1;
        if ((c0 & 0xE0) == 0xC0) clen = 2;
        else if ((c0 & 0xF0) == 0xE0) clen = 3;
        else if ((c0 & 0xF8) == 0xF0) clen = 4;
        if (strlen(p) >= clen && clen < sizeof(letter)) {
            memcpy(letter, p, clen);
            letter[clen] = '\0';
        }
    }
    nvg_draw_text(vg, letter, sz * 0.46f, true, 1.0f, 1.0f, 1.0f, 0.96f,
                  x + sz * 0.5f, y + sz * 0.5f + 1.0f, true, true);
}

static void ws_render(aurade_window_switcher_t *sw) {
    if (!sw || !sw->active || sw->count <= 0) return;

    ws_compute_layout(sw);

    int buf_w = sw->panel_w + WS_SHADOW_PAD * 2;
    int buf_h = sw->panel_h + WS_SHADOW_PAD * 2;

    if (nvg_renderer_available()) {
        if (!sw->nvg_buf) {
            sw->nvg_buf = nvg_buffer_create(buf_w, buf_h);
        } else if (sw->nvg_buf->width != buf_w || sw->nvg_buf->height != buf_h) {
            nvg_buffer_resize(sw->nvg_buf, buf_w, buf_h);
        }
    }

    glass_element_t go = sw->server ? sw->server->config.glass_osd
                                    : (glass_element_t){ 0.85, 1.0, true };
    bool liquid = go.liquid_glass;
    bool blur_enabled = (go.blur > 0.01 || liquid);

    if (sw->scene_buffer) {
        wlr_scene_node_set_position(&sw->scene_buffer->node,
                                    sw->panel_x - WS_SHADOW_PAD,
                                    sw->panel_y - WS_SHADOW_PAD);
        wlr_scene_node_set_enabled(&sw->scene_buffer->node, true);
        wlr_scene_node_raise_to_top(&sw->scene_buffer->node);
    }

    if (sw->blur_node) {
        if (blur_enabled) {
            wlr_scene_blur_set_size(sw->blur_node, sw->panel_w, sw->panel_h);
            wlr_scene_blur_set_corner_radius(sw->blur_node, (int)WS_CORNER_R);
            wlr_scene_blur_set_liquid_glass(sw->blur_node, liquid);
            wlr_scene_blur_set_strength(sw->blur_node, (float)go.blur);
            wlr_scene_blur_set_alpha(sw->blur_node, 1.0f);
            wlr_scene_node_set_position(&sw->blur_node->node, sw->panel_x, sw->panel_y);
            wlr_scene_node_set_enabled(&sw->blur_node->node, true);
            if (sw->scene_buffer) {
                wlr_scene_node_place_below(&sw->blur_node->node, &sw->scene_buffer->node);
            }
        } else {
            wlr_scene_node_set_enabled(&sw->blur_node->node, false);
        }
    }

    if (!sw->nvg_buf || !nvg_renderer_available()) return;
    NVGcontext *vg = nvg_buffer_begin(sw->nvg_buf);
    if (!vg) return;

    const style_rule_t *sr_ws = sw->server ? styles_get(sw->server->styles, "window-switcher", STYLE_STATE_NORMAL) : NULL;
    const style_rule_t *sr_wsi = sw->server ? styles_get(sw->server->styles, "window-switcher-item", STYLE_STATE_SELECTED) : NULL;
    float fx = (float)WS_SHADOW_PAD;
    float fy = (float)WS_SHADOW_PAD;
    float fw = (float)sw->panel_w;
    float fh = (float)sw->panel_h;
    float fr = (sr_ws && sr_ws->has_border_radius) ? sr_ws->border_radius : WS_CORNER_R;
    float fop = (float)go.opacity;
    if (fop < 0.72f) fop = 0.72f;
    if (fop > 1.0f) fop = 1.0f;

    nvg_draw_drop_shadow(vg, fx, fy + 2.0f, fw, fh, fr, 16.0f, 0.42f);

    if (sr_ws && (sr_ws->has_bg || sr_ws->has_bg_grad)) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh, fr);
        if (sr_ws->has_bg_grad) {
            nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh,
                                               nvgRGBAf(sr_ws->bg_grad_start.r, sr_ws->bg_grad_start.g,
                                                        sr_ws->bg_grad_start.b, sr_ws->bg_grad_start.a),
                                               nvgRGBAf(sr_ws->bg_grad_end.r, sr_ws->bg_grad_end.g,
                                                        sr_ws->bg_grad_end.b, sr_ws->bg_grad_end.a)));
        } else {
            nvgFillColor(vg, nvgRGBAf(sr_ws->bg.r, sr_ws->bg.g, sr_ws->bg.b, sr_ws->bg.a));
        }
        nvgFill(vg);
        style_color_t bc = sr_ws->has_border_color ? sr_ws->border_color : (style_color_t){1, 1, 1, 0.20f};
        nvgStrokeColor(vg, nvgRGBAf(bc.r, bc.g, bc.b, bc.a));
        nvgStrokeWidth(vg, sr_ws->has_border_width ? sr_ws->border_width : 1.0f);
        nvgStroke(vg);
    } else if (liquid) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh, fr);
        nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh,
                                           nvgRGBAf(0.14f, 0.16f, 0.22f, 0.44f * fop),
                                           nvgRGBAf(0.06f, 0.07f, 0.10f, 0.56f * fop)));
        nvgFill(vg);

        nvgSave(vg);
        nvgScissor(vg, fx, fy, fw, fh * 0.36f);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh, fr);
        nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh * 0.36f,
                                           nvgRGBAf(1.0f, 1.0f, 1.0f, 0.06f * fop),
                                           nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f)));
        nvgFill(vg);
        nvgRestore(vg);

        nvg_draw_refractive_glass_rim(vg, fx, fy, fw, fh, fr, 0.90f * fop);
    } else {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh, fr);
        nvgFillColor(vg, nvgRGBAf(0.11f, 0.12f, 0.15f, 0.94f));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.16f));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    }

    float acc_r = 0.28f, acc_g = 0.58f, acc_b = 1.0f;
    nvg_get_accent_color(&acc_r, &acc_g, &acc_b);

    int total_row_w = sw->visible_count * sw->tile_w + (sw->visible_count - 1) * sw->tile_gap;
    float row_start_x = fx + (fw - (float)total_row_w) * 0.5f;
    float tile_y = fy + (float)sw->pad_top;
    int num_ws = (sw->server && sw->server->num_workspaces > 0) ? sw->server->num_workspaces : 1;
    int cur_ws = sw->server ? sw->server->current_workspace : 0;

    for (int j = 0; j < sw->visible_count; j++) {
        int idx = sw->scroll_offset + j;
        if (idx >= sw->count) break;
        const ws_item_t *it = &sw->items[idx];
        bool sel = (idx == sw->selected);

        float tx = row_start_x + (float)(j * (sw->tile_w + sw->tile_gap));
        float ty = tile_y;
        float tw = (float)sw->tile_w;
        float th = (float)sw->tile_h;

        if (sel) {
            style_color_t sbg = (sr_wsi && sr_wsi->has_bg) ? sr_wsi->bg : (style_color_t){1.0f, 1.0f, 1.0f, 0.16f};
            nvgBeginPath(vg);
            nvgRoundedRect(vg, tx, ty, tw, th, (sr_wsi && sr_wsi->has_border_radius) ? sr_wsi->border_radius : 14.0f);
            nvgFillColor(vg, nvgRGBAf(sbg.r, sbg.g, sbg.b, sbg.a));
            nvgFill(vg);

            nvgBeginPath(vg);
            nvgRoundedRect(vg, tx + 0.75f, ty + 0.75f, tw - 1.5f, th - 1.5f, 13.5f);
            nvgStrokeColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.92f));
            nvgStrokeWidth(vg, 1.75f);
            nvgStroke(vg);
        }

        float icon_sz = 56.0f;
        float ix = tx + (tw - icon_sz) * 0.5f;
        float iy = ty + 14.0f;
        float icon_alpha = it->minimized ? 0.55f : 1.0f;

        int img = it->icon ? nvg_icon_image_from_aura(vg, it->icon) : 0;
        if (img > 0) {
            NVGpaint ip = nvgImagePattern(vg, ix, iy, icon_sz, icon_sz, 0.0f, img, icon_alpha);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, ix, iy, icon_sz, icon_sz, icon_sz * 0.22f);
            nvgFillPaint(vg, ip);
            nvgFill(vg);
        } else {
            ws_draw_fallback_badge(vg, it->app_name, ix, iy, icon_sz);
        }

        if (num_ws > 1) {
            char ws_lbl[16];
            snprintf(ws_lbl, sizeof(ws_lbl), "%d", it->workspace + 1);
            float bw = 20.0f, bh = 16.0f;
            float bx = tx + tw - bw - 6.0f;
            float by = ty + 6.0f;
            bool other_ws = (it->workspace != cur_ws);

            nvgBeginPath(vg);
            nvgRoundedRect(vg, bx, by, bw, bh, 8.0f);
            if (other_ws) {
                nvgFillColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.36f));
            } else {
                nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.14f));
            }
            nvgFill(vg);
            nvg_draw_text(vg, ws_lbl, 10.5f, true,
                          1.0f, 1.0f, 1.0f, other_ws ? 0.96f : 0.78f,
                          bx + bw * 0.5f, by + bh * 0.5f + 0.5f, true, true);
        }

        char short_app[128];
        ws_ellipsize_utf8(vg, it->app_name, 12.0f, sel, tw - 12.0f, short_app, sizeof(short_app));
        nvg_draw_text_shadowed(vg, short_app, 12.0f, sel,
                               1.0f, 1.0f, 1.0f, sel ? 0.98f : 0.80f, 0.35f,
                               tx + tw * 0.5f, ty + th - 16.0f, true, true);
    }

    if (sw->scroll_offset > 0) {
        nvg_draw_text(vg, "<", 16.0f, true, 1.0f, 1.0f, 1.0f, 0.65f,
                      fx + 11.0f, tile_y + (float)sw->tile_h * 0.5f, true, true);
    }
    if (sw->scroll_offset + sw->visible_count < sw->count) {
        nvg_draw_text(vg, ">", 16.0f, true, 1.0f, 1.0f, 1.0f, 0.65f,
                      fx + fw - 11.0f, tile_y + (float)sw->tile_h * 0.5f, true, true);
    }

    // Selected window title + optional workspace/minimized context in footer.
    if (sw->selected >= 0 && sw->selected < sw->count) {
        const ws_item_t *sel_it = &sw->items[sw->selected];
        char raw_footer[320];
        if (num_ws > 1 && sel_it->workspace != cur_ws && sel_it->minimized) {
            snprintf(raw_footer, sizeof(raw_footer), "%s · Workspace %d · Minimized",
                     sel_it->title, sel_it->workspace + 1);
        } else if (num_ws > 1 && sel_it->workspace != cur_ws) {
            snprintf(raw_footer, sizeof(raw_footer), "%s · Workspace %d",
                     sel_it->title, sel_it->workspace + 1);
        } else if (sel_it->minimized) {
            snprintf(raw_footer, sizeof(raw_footer), "%s · Minimized", sel_it->title);
        } else {
            snprintf(raw_footer, sizeof(raw_footer), "%s", sel_it->title);
        }

        char footer[320];
        ws_ellipsize_utf8(vg, raw_footer, 13.5f, true, fw - 36.0f, footer, sizeof(footer));
        nvg_draw_text_shadowed(vg, footer, 13.5f, true,
                               1.0f, 1.0f, 1.0f, 0.94f, 0.40f,
                               fx + fw * 0.5f,
                               fy + (float)sw->pad_top + (float)sw->tile_h + (float)WS_FOOTER_H * 0.5f,
                               true, true);
    }

    nvg_buffer_end(sw->nvg_buf, sw->scene_buffer);
}

static void ws_hide(aurade_window_switcher_t *sw) {
    if (!sw) return;
    sw->active = false;
    if (sw->scene_buffer) {
        wlr_scene_node_set_enabled(&sw->scene_buffer->node, false);
    }
    if (sw->blur_node) {
        wlr_scene_node_set_enabled(&sw->blur_node->node, false);
    }
    ws_clear_items(sw);
    sw->selected = 0;
    sw->scroll_offset = 0;
    if (sw->server) {
        schedule_all_outputs(sw->server);
    }
}

aurade_window_switcher_t *window_switcher_create(aurade_server_t *server) {
    aurade_window_switcher_t *sw = calloc(1, sizeof(*sw));
    if (!sw) return NULL;
    sw->server = server;
    sw->screen_width = server->screen_width > 0 ? server->screen_width : 1920;
    sw->screen_height = server->screen_height > 0 ? server->screen_height : 1080;

    sw->scene_buffer = wlr_scene_buffer_create(server->overlay_tree, NULL);
    sw->blur_node = wlr_scene_blur_create(server->overlay_tree, 320, 180);
    if (sw->scene_buffer) {
        wlr_scene_node_set_enabled(&sw->scene_buffer->node, false);
    }
    if (sw->blur_node) {
        wlr_scene_node_set_enabled(&sw->blur_node->node, false);
    }
    return sw;
}

void window_switcher_destroy(aurade_window_switcher_t *sw) {
    if (!sw) return;
    ws_clear_items(sw);
    if (sw->nvg_buf) {
        nvg_buffer_destroy(sw->nvg_buf);
        sw->nvg_buf = NULL;
    }
    free(sw);
}

void window_switcher_resize(aurade_window_switcher_t *sw, int width, int height) {
    if (!sw) return;
    sw->screen_width = width > 0 ? width : 1920;
    sw->screen_height = height > 0 ? height : 1080;
    if (sw->active) {
        ws_render(sw);
    }
}

bool window_switcher_is_active(const aurade_window_switcher_t *sw) {
    return sw && sw->active;
}

void window_switcher_open(aurade_window_switcher_t *sw, int dir) {
    if (!sw || !sw->server) return;

    ws_collect_views(sw);
    if (sw->count <= 0) {
        ws_hide(sw);
        return;
    }

    bool top_is_focused = (sw->server->focused_view != NULL &&
                           sw->items[0].view_id == sw->server->focused_view->id);
    if (sw->count == 1) {
        sw->selected = 0;
    } else if (dir >= 0) {
        sw->selected = top_is_focused ? 1 : 0;
    } else {
        sw->selected = sw->count - 1;
    }

    sw->scroll_offset = 0;
    sw->active = true;
    ws_render(sw);
    schedule_all_outputs(sw->server);
}

void window_switcher_step(aurade_window_switcher_t *sw, int delta) {
    if (!sw || !sw->active || sw->count <= 0) return;

    sw->selected = (sw->selected + delta) % sw->count;
    if (sw->selected < 0) sw->selected += sw->count;

    ws_render(sw);
    if (sw->server) {
        schedule_all_outputs(sw->server);
    }
}

void window_switcher_commit(aurade_window_switcher_t *sw) {
    if (!sw || !sw->active) return;

    uint64_t target_id = 0;
    if (sw->selected >= 0 && sw->selected < sw->count) {
        target_id = sw->items[sw->selected].view_id;
    }
    aurade_server_t *server = sw->server;
    ws_hide(sw);
    if (!server || target_id == 0) return;

    aurade_view_t *target = NULL;
    aurade_view_t *it;
    wl_list_for_each(it, &server->views, link) {
        if (it->id == target_id && ws_view_is_switchable(it)) {
            target = it;
            break;
        }
    }
    if (!target) return;

    if (target->workspace != server->current_workspace) {
        server_switch_workspace(server, target->workspace, false);
    }
    if (target->minimized) {
        view_restore(target);
    } else {
        view_focus(target);
    }
    if (server->dock) dock_update_visibility(server->dock);
    if (server->topbar) topbar_update_visibility(server->topbar);
    schedule_all_outputs(server);
}

void window_switcher_cancel(aurade_window_switcher_t *sw) {
    ws_hide(sw);
}

static int ws_hit_test_tile(const aurade_window_switcher_t *sw, double lx, double ly) {
    if (!sw || !sw->active || sw->visible_count <= 0) return -1;
    int total_row_w = sw->visible_count * sw->tile_w + (sw->visible_count - 1) * sw->tile_gap;
    double row_start_x = (double)sw->panel_x + ((double)sw->panel_w - (double)total_row_w) * 0.5;
    double tile_y = (double)(sw->panel_y + sw->pad_top);

    if (ly < tile_y || ly > tile_y + (double)sw->tile_h) return -1;
    for (int j = 0; j < sw->visible_count; j++) {
        int idx = sw->scroll_offset + j;
        if (idx >= sw->count) break;
        double tx = row_start_x + (double)(j * (sw->tile_w + sw->tile_gap));
        if (lx >= tx && lx <= tx + (double)sw->tile_w) {
            return idx;
        }
    }
    return -1;
}

void window_switcher_handle_motion(aurade_window_switcher_t *sw, double lx, double ly) {
    if (!sw || !sw->active) return;
    int hit = ws_hit_test_tile(sw, lx, ly);
    if (hit >= 0 && hit != sw->selected) {
        sw->selected = hit;
        ws_render(sw);
        if (sw->server) schedule_all_outputs(sw->server);
    }
}

void window_switcher_handle_click(aurade_window_switcher_t *sw, double lx, double ly) {
    if (!sw || !sw->active) return;
    int hit = ws_hit_test_tile(sw, lx, ly);
    if (hit >= 0) {
        sw->selected = hit;
        window_switcher_commit(sw);
        return;
    }
    bool inside_panel = (lx >= sw->panel_x && lx <= sw->panel_x + sw->panel_w &&
                         ly >= sw->panel_y && ly <= sw->panel_y + sw->panel_h);
    if (!inside_panel) {
        window_switcher_cancel(sw);
    }
}
