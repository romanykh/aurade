#include "server.h"
#include "window/xdg_shell.h"
#include "window/workspace.h"
#include "window/xwayland.h"
#include "shell/wallpaper.h"
#include "shell/desktop_icons.h"
#include "shell/widgets.h"
#include "shell/topbar.h"
#include "shell/dock.h"
#include "shell/mission_control.h"
#include "shell/launchpad.h"
#include "shell/control_center.h"
#include "shell/osd.h"
#include "shell/window_switcher.h"
#include "shell/clipboard_menu.h"
#include "ext/extension.h"
#include "shell/screenshot.h"
#include "shell/notifications.h"
#include "shell/music_pill.h"
#include "shell/lockscreen.h"
#include "gestures/gesture_engine.h"
#include "render/nvg_buffer.h"
#include <scenefx/render/fx_renderer/fx_renderer.h>
#include <json-c/json.h>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>

#include <xkbcommon/xkbcommon.h>
#include <wlr/backend/libinput.h>
#include <wlr/render/color.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_ext_foreign_toplevel_list_v1.h>
#include <wlr/types/wlr_ext_image_capture_source_v1.h>
#include <wlr/interfaces/wlr_ext_image_capture_source_v1.h>
#include <wlr/types/wlr_ext_image_copy_capture_v1.h>
#include <drm_fourcc.h>
#include <dirent.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <ctype.h>
#include <math.h>
#include <sys/stat.h>
#include <sys/inotify.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <stdarg.h>
#include <limits.h>
#include <signal.h>
#if defined(__GLIBC__)
#include <execinfo.h>
#endif

static bool server_has_overlay_layer_surface(aurade_server_t *server);
static void layer_surface_focus_keyboard(aurade_server_t *server,
                                         struct wlr_layer_surface_v1 *layer_surface);

// Touchpad travel arrives in 1920x1080 reference pixels (gesture_engine.c).
// fluid moves the Spaces carousel further than the fingers travel, so one
// workspace completes after roughly 40% of the touchpad width instead of a
// full-width swipe.
#define WORKSPACE_GESTURE_GAIN 2.4
#define GESTURE_REFERENCE_PX 1920.0

// A flick is a release fast enough to finish the gesture in about half a
// second; the config stores it in reference pixels per second.
#define GESTURE_FLICK_REFERENCE 380.0

// A compositor that dies on the real session should leave evidence behind.
// GDM only shows the login screen again, so dump a backtrace to disk.
static void crash_handler(int sig) {
    int fd = open("/tmp/aurade-crash.log", O_WRONLY | O_CREAT | O_APPEND, 0644);
    if (fd >= 0) {
        char header[128];
        int n = snprintf(header, sizeof(header), "\n=== AuraDE crash: signal %d ===\n", sig);
        if (n > 0) { ssize_t r = write(fd, header, (size_t)n); (void)r; }
#if defined(__GLIBC__)
        void *frames[64];
        int count = backtrace(frames, 64);
        backtrace_symbols_fd(frames, count, fd);
#endif
        close(fd);
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

// Config reload watcher callback
void server_update_blur_config(aurade_server_t *server) {
    if (!server || !server->scene) return;
    nvg_set_glass_light(server->config.glass_light);
    {
        float ar = 0.0f, ag = 0.48f, ab = 1.0f;
        const char *hex = server->config.accent_color;
        if (hex && hex[0] == '#') {
            unsigned int v = 0;
            size_t len = strlen(hex);
            if (len == 7 && sscanf(hex + 1, "%6x", &v) == 1) {
                ar = ((v >> 16) & 0xFF) / 255.0f;
                ag = ((v >> 8) & 0xFF) / 255.0f;
                ab = (v & 0xFF) / 255.0f;
            } else if (len == 4 && sscanf(hex + 1, "%3x", &v) == 1) {
                ar = (((v >> 8) & 0xF) * 17) / 255.0f;
                ag = (((v >> 4) & 0xF) * 17) / 255.0f;
                ab = ((v & 0xF) * 17) / 255.0f;
            }
        }
        nvg_set_icon_tint(server->config.tinted_icons, ar, ag, ab);
    }
    double str = server->config.blur_strength > 0.05 ? server->config.blur_strength : 1.0;

    int passes = server->config.blur_passes > 0 ? server->config.blur_passes : 2;
    int base_rad = server->config.blur_radius > 0 ? server->config.blur_radius : (server->config.liquid_glass ? 2 : 3);
    int eff_rad = (int)round(base_rad * str);
    if (eff_rad < 1) eff_rad = 1;

    float noise = (float)(server->config.blur_noise >= 0.0 ? server->config.blur_noise : (server->config.liquid_glass ? 0.015f : 0.0f));
    float brightness = (float)(server->config.blur_brightness > 0.1 ? server->config.blur_brightness : (server->config.liquid_glass ? 1.02f : 1.0f));
    float contrast = (float)(server->config.blur_contrast > 0.1 ? server->config.blur_contrast : (server->config.liquid_glass ? 1.04f : 1.0f));
    float saturation = (float)(server->config.blur_saturation > 0.1 ? server->config.blur_saturation : (server->config.liquid_glass ? 1.25f : 1.0f));

    bool blur_changed = !server->blur_data_initialized ||
                        server->last_blur_passes != passes ||
                        server->last_blur_radius != eff_rad ||
                        fabsf(server->last_blur_noise - noise) > 1e-4f ||
                        fabsf(server->last_blur_brightness - brightness) > 1e-4f ||
                        fabsf(server->last_blur_contrast - contrast) > 1e-4f ||
                        fabsf(server->last_blur_saturation - saturation) > 1e-4f;
    if (blur_changed) {
        wlr_scene_set_blur_data(server->scene, passes, eff_rad, noise, brightness, contrast, saturation);
        server->blur_data_initialized = true;
        server->last_blur_passes = passes;
        server->last_blur_radius = eff_rad;
        server->last_blur_noise = noise;
        server->last_blur_brightness = brightness;
        server->last_blur_contrast = contrast;
        server->last_blur_saturation = saturation;
        if (server->optimized_blur) {
            wlr_scene_optimized_blur_mark_dirty(server->optimized_blur);
        }
    }

    float lg_bezel = (float)(server->config.glass_bezel >= 4.0 ? server->config.glass_bezel : 28.0);
    float lg_refract = (float)(server->config.glass_refraction >= 0.0 ? server->config.glass_refraction : 22.0);
    wlr_scene_set_liquid_glass_params(server->scene, lg_bezel, lg_refract, 0.05f);

    bool ws_transition = (
        server->gesture_mode == GESTURE_MODE_WORKSPACE_CAROUSEL ||
        server->workspace_animating ||
        fabs(server->workspace_offset) >= 0.5
    );
    bool pause_blur = (
        !ws_transition && (
            server->gesture_in_progress ||
            server->gesture_animating
        )
    );

    if (server->dock && server->dock->blur_node) {
        glass_element_t g = server->config.glass_dock;
        bool dock_glass = (g.blur > 0.01 || g.liquid_glass || server->dock->blur_node->mirror_reflection);
        float dock_str = pause_blur ? 0.0f : (float)g.blur;
        if (server->dock->blur_node->liquid_glass != g.liquid_glass) {
            wlr_scene_blur_set_liquid_glass(server->dock->blur_node, g.liquid_glass);
        }
        if (fabsf(server->dock->blur_node->strength - dock_str) > 1e-4f) {
            wlr_scene_blur_set_strength(server->dock->blur_node, dock_str);
        }
        bool dock_en = server->dock->enabled &&
                       server->dock->hide_progress < 0.999 &&
                       server->dock->mc_progress < 0.995 &&
                       dock_uses_pill_blur(server->dock) &&
                       dock_glass &&
                       (g.opacity > 0.05);
        if (server->dock->blur_node->node.enabled != dock_en) {
            wlr_scene_node_set_enabled(&server->dock->blur_node->node, dock_en);
        }
    }
    if (server->topbar) {
        if (server->topbar->blur_node) {
            glass_element_t g = server->config.glass_topbar;
            bool topbar_blur = (g.blur > 0.01 || g.liquid_glass);
            float topbar_str = pause_blur ? 0.0f : (float)g.blur;
            if (server->topbar->blur_node->liquid_glass != g.liquid_glass) {
                wlr_scene_blur_set_liquid_glass(server->topbar->blur_node, g.liquid_glass);
            }
            if (fabsf(server->topbar->blur_node->strength - topbar_str) > 1e-4f) {
                wlr_scene_blur_set_strength(server->topbar->blur_node, topbar_str);
            }
            bool tb_en = topbar_blur && !pause_blur;
            if (server->topbar->blur_node->node.enabled != tb_en) {
                wlr_scene_node_set_enabled(&server->topbar->blur_node->node, tb_en);
            }
        }
        if (server->topbar->power_menu_blur_node) {
            glass_element_t g = server->config.glass_power_menu;
            bool pm_glass = (g.blur > 0.01 || g.liquid_glass);
            float pm_str = pause_blur ? 0.0f : (float)g.blur;
            if (server->topbar->power_menu_blur_node->liquid_glass != g.liquid_glass) {
                wlr_scene_blur_set_liquid_glass(server->topbar->power_menu_blur_node, g.liquid_glass);
            }
            if (fabsf(server->topbar->power_menu_blur_node->strength - pm_str) > 1e-4f) {
                wlr_scene_blur_set_strength(server->topbar->power_menu_blur_node, pm_str);
            }
            bool pm_open = topbar_power_menu_is_open(server->topbar);
            bool pm_en = pm_open && pm_glass && !pause_blur;
            if (server->topbar->power_menu_blur_node->node.enabled != pm_en) {
                wlr_scene_node_set_enabled(&server->topbar->power_menu_blur_node->node, pm_en);
            }
        }
    }
    if (server->control_center && server->control_center->blur_node) {
        glass_element_t g = server->config.glass_control_center;
        bool cc_glass = (g.blur > 0.01 || g.liquid_glass);
        if (server->control_center->blur_node->liquid_glass != g.liquid_glass) {
            wlr_scene_blur_set_liquid_glass(server->control_center->blur_node, g.liquid_glass);
        }
        if (fabsf(server->control_center->blur_node->strength - (float)g.blur) > 1e-4f) {
            wlr_scene_blur_set_strength(server->control_center->blur_node, (float)g.blur);
        }
        bool cc_en = server->control_center->active &&
                     (server->control_center->progress > 0.05) &&
                     control_center_uses_outer_blur(server->control_center) &&
                     cc_glass;
        if (server->control_center->blur_node->node.enabled != cc_en) {
            wlr_scene_node_set_enabled(&server->control_center->blur_node->node, cc_en);
        }
        for (int i = 0; i < CC_MAX_TILE_BLURS; i++) {
            struct wlr_scene_blur *tb = server->control_center->tile_blurs[i];
            if (!tb) continue;
            if (tb->liquid_glass != g.liquid_glass) {
                wlr_scene_blur_set_liquid_glass(tb, g.liquid_glass);
            }
            if (fabsf(tb->strength - (float)g.blur) > 1e-4f) {
                wlr_scene_blur_set_strength(tb, (float)g.blur);
            }
            if (!cc_glass && tb->node.enabled) {
                wlr_scene_node_set_enabled(&tb->node, false);
            }
        }
    }
    if (server->notifications) {
        glass_element_t g = server->config.glass_notifications;
        bool notif_glass = (g.blur > 0.01 || g.liquid_glass);
        float notif_str = pause_blur ? 0.0f : (float)g.blur;
        for (int i = 0; i < NOTIF_MAX_VISIBLE; i++) {
            if (server->notifications->blur_nodes[i]) {
                if (server->notifications->blur_nodes[i]->liquid_glass != g.liquid_glass) {
                    wlr_scene_blur_set_liquid_glass(server->notifications->blur_nodes[i], g.liquid_glass);
                }
                if (fabsf(server->notifications->blur_nodes[i]->strength - notif_str) > 1e-4f) {
                    wlr_scene_blur_set_strength(server->notifications->blur_nodes[i], notif_str);
                }
                if (!notif_glass && server->notifications->blur_nodes[i]->node.enabled) {
                    wlr_scene_node_set_enabled(&server->notifications->blur_nodes[i]->node, false);
                }
            }
        }
    }
    if (server->music_pill && server->music_pill->blur_node) {
        glass_element_t g = server->config.glass_music_pill;
        bool pill_glass = (g.blur > 0.01 || g.liquid_glass);
        float pill_str = pause_blur ? 0.0f : (float)g.blur;
        if (server->music_pill->blur_node->liquid_glass != g.liquid_glass) {
            wlr_scene_blur_set_liquid_glass(server->music_pill->blur_node, g.liquid_glass);
        }
        if (fabsf(server->music_pill->blur_node->strength - pill_str) > 1e-4f) {
            wlr_scene_blur_set_strength(server->music_pill->blur_node, pill_str);
        }
        if (!pill_glass && server->music_pill->blur_node->node.enabled) {
            wlr_scene_node_set_enabled(&server->music_pill->blur_node->node, false);
        }
    }
    if (server->views.next && server->views.prev) {
        aurade_view_t *view_it;
        wl_list_for_each(view_it, &server->views, link) {
            view_update_blur(view_it);
            view_set_opacity(view_it, 1.0f);
        }
    }
}

void server_export_running_windows(aurade_server_t *server) {
    if (!server) return;
    const char *tmp_path = "/tmp/aurade-windows.json";
    const char *tmp_new = "/tmp/aurade-windows.json.tmp";

    struct json_object *arr = json_object_new_array();
    aurade_view_t *view;
    wl_list_for_each(view, &server->views, link) {
        bool mapped = false;
        if (view->xdg_toplevel && view->xdg_toplevel->base && view->xdg_toplevel->base->surface) {
            mapped = view->xdg_toplevel->base->surface->mapped;
        } else if (view->xwayland_surface && view->xwayland_surface->surface) {
            mapped = view->xwayland_surface->surface->mapped;
        }
        if (!mapped) continue;

        const char *app_id = view_get_app_id(view);
        const char *title = view_get_title(view);
        if (!app_id && !title) continue;

        struct json_object *obj = json_object_new_object();
        json_object_object_add(obj, "app_id", json_object_new_string(app_id ? app_id : ""));
        json_object_object_add(obj, "title", json_object_new_string(title ? title : ""));
        json_object_object_add(obj, "workspace", json_object_new_int(view->workspace));
        json_object_object_add(obj, "minimized", json_object_new_boolean(view->minimized));

        float alpha = view_get_target_opacity(view);
        json_object_object_add(obj, "opacity", json_object_new_double(alpha));

        json_object_array_add(arr, obj);
    }

    if (json_object_to_file_ext(tmp_new, arr, JSON_C_TO_STRING_PRETTY) == 0) {
        rename(tmp_new, tmp_path);
    }
    json_object_put(arr);
}

static void server_reload_config(aurade_server_t *server);

static int config_inotify_handler(int fd, uint32_t mask, void *data) {
    (void)mask; // Unused
    aurade_server_t *server = data;
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool relevant = false;
    ssize_t len;
    while ((len = read(fd, buf, sizeof(buf))) > 0) {
        char *ptr = buf;
        while (ptr < buf + len) {
            struct inotify_event *ev = (struct inotify_event *)ptr;
            if (ev->len == 0 || strcmp(ev->name, "aurade.conf") == 0 ||
                strstr(ev->name, ".conf") != NULL || strcmp(ev->name, "config.json") == 0) {
                relevant = true;
            }
            ptr += sizeof(struct inotify_event) + ev->len;
        }
    }
    if (!relevant) {
        return 0;
    }

    server_reload_config(server);
    return 0;
}

static void server_update_night_light(aurade_server_t *server) {
    if (!server) return;
    if (server->night_light_transform) {
        wlr_color_transform_unref(server->night_light_transform);
        server->night_light_transform = NULL;
    }

    double mr = 1.0, mg = 1.0, mb = 1.0;
    if (server->config.night_light) {
        double kelvin = (double)(server->config.night_light_temp >= 1700 &&
                                 server->config.night_light_temp <= 6500
                                 ? server->config.night_light_temp : 3500);
        double temp = kelvin / 100.0;
        if (temp <= 66.0) {
            mr = 1.0;
            mg = (99.4708025861 * log(temp) - 161.1195681661) / 255.0;
        } else {
            mr = (329.698727446 * pow(temp - 60.0, -0.1332047592)) / 255.0;
            mg = (288.1221695283 * pow(temp - 60.0, -0.0755148492)) / 255.0;
        }
        if (temp >= 66.0) {
            mb = 1.0;
        } else if (temp <= 19.0) {
            mb = 0.0;
        } else {
            mb = (138.5177312231 * log(temp - 10.0) - 305.0447927307) / 255.0;
        }
        if (mr < 0.0) mr = 0.0; else if (mr > 1.0) mr = 1.0;
        if (mg < 0.0) mg = 0.0; else if (mg > 1.0) mg = 1.0;
        if (mb < 0.0) mb = 0.0; else if (mb > 1.0) mb = 1.0;
    }

    aurade_output_t *out;
    wl_list_for_each(out, &server->outputs, link) {
        if (!out->wlr_output) continue;
        struct wlr_color_transform *tr = NULL;
        if (server->config.night_light) {
            size_t dim = wlr_output_get_gamma_size(out->wlr_output);
            if (dim >= 2 && dim <= (1u << 20)) {
                uint16_t *lut = malloc(dim * 3 * sizeof(uint16_t));
                if (lut) {
                    uint16_t *r = lut;
                    uint16_t *g = lut + dim;
                    uint16_t *b = lut + dim * 2;
                    for (size_t i = 0; i < dim; i++) {
                        double lin = (double)i / (double)(dim - 1);
                        r[i] = (uint16_t)lround(lin * mr * 65535.0);
                        g[i] = (uint16_t)lround(lin * mg * 65535.0);
                        b[i] = (uint16_t)lround(lin * mb * 65535.0);
                    }
                    tr = wlr_color_transform_init_lut_3x1d(dim, r, g, b);
                    free(lut);
                }
            }
            fprintf(stderr, "[AuraDE] Night Light on %s: %dK gamma_size=%zu rgb=(%.2f,%.2f,%.2f) lut=%s\n",
                    out->wlr_output->name, server->config.night_light_temp, dim, mr, mg, mb,
                    tr ? "ok" : "none");
        }
        struct wlr_output_state st;
        wlr_output_state_init(&st);
        wlr_output_state_set_color_transform(&st, tr);
        if (!wlr_output_commit_state(out->wlr_output, &st)) {
            fprintf(stderr, "[AuraDE] Failed to commit Night Light gamma LUT on %s\n", out->wlr_output->name);
        }
        wlr_output_state_finish(&st);
        if (tr) wlr_color_transform_unref(tr);
        wlr_output_schedule_frame(out->wlr_output);
    }
}

static void server_reload_cursor_theme(aurade_server_t *server) {
    if (!server || !server->cursor) return;
    char theme[64] = {0};
    int size = (server->config.cursor_size >= 16 && server->config.cursor_size <= 96)
               ? server->config.cursor_size : 24;

    if (server->config.cursor_theme[0]) {
        snprintf(theme, sizeof(theme), "%s", server->config.cursor_theme);
    } else {
        GSettingsSchemaSource *src = g_settings_schema_source_get_default();
        if (src) {
            GSettingsSchema *schema = g_settings_schema_source_lookup(src, "org.gnome.desktop.interface", TRUE);
            if (schema) {
                GSettings *gs = g_settings_new_full(schema, NULL, NULL);
                gchar *gt = g_settings_get_string(gs, "cursor-theme");
                if (gt && gt[0]) snprintf(theme, sizeof(theme), "%s", gt);
                g_free(gt);
                int gsz = g_settings_get_int(gs, "cursor-size");
                if (gsz >= 16 && gsz <= 96 && server->config.cursor_size <= 0) size = gsz;
                g_object_unref(gs);
                g_settings_schema_unref(schema);
            }
        }
    }
    if (!theme[0]) {
        const char *env_t = getenv("XCURSOR_THEME");
        snprintf(theme, sizeof(theme), "%s", (env_t && env_t[0]) ? env_t : "Aura-Circle");
    }

    char size_str[16];
    snprintf(size_str, sizeof(size_str), "%d", size);
    setenv("XCURSOR_THEME", theme, 1);
    setenv("XCURSOR_SIZE", size_str, 1);

    struct wlr_xcursor_manager *new_mgr = wlr_xcursor_manager_create(theme, (uint32_t)size);
    if (!new_mgr) {
        new_mgr = wlr_xcursor_manager_create(NULL, (uint32_t)size);
    }
    if (!new_mgr) return;

    wlr_xcursor_manager_load(new_mgr, 1);
    wlr_xcursor_manager_load(new_mgr, 1.5);
    wlr_xcursor_manager_load(new_mgr, 2);

    struct wlr_xcursor_manager *old_mgr = server->cursor_mgr;
    server->cursor_mgr = new_mgr;
    wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
    if (old_mgr) {
        wlr_xcursor_manager_destroy(old_mgr);
    }
}

static void server_update_output_scale(aurade_server_t *server);

static void server_reload_config(aurade_server_t *server) {
    char prev_wallpaper[512];
    snprintf(prev_wallpaper, sizeof(prev_wallpaper), "%s", server->config.wallpaper_path);
    double prev_blur_strength = server->config.blur_strength;
    int prev_blur_radius = server->config.blur_radius;
    bool prev_tiling = server->config.tiling_enabled;

    // Re-add watch on config file in case it was replaced atomically
    const char *cfg_path = config_get_default_path();
    inotify_add_watch(server->config_inotify_fd, cfg_path, IN_MODIFY | IN_ATTRIB);

    config_load(&server->config, NULL);
    config_apply_low_resources(&server->config);
    fprintf(stderr, "[AuraDE] Config reloaded from %s (DWT=%s, tiling=%s)\n",
            config_get_default_path(),
            server->config.disable_while_typing ? "enabled" : "disabled",
            server->config.tiling_enabled ? "on" : "off");

    if (server->styles) {
        styles_set_enabled(server->styles, server->config.custom_css_enabled);
    }
    server_update_blur_config(server);
    server_update_night_light(server);
    server_update_output_scale(server);
    server_reload_cursor_theme(server);
    if (server->dock) dock_render(server->dock);
    if (server->topbar) {
        topbar_update_visibility(server->topbar);
        topbar_render(server->topbar);
    }
    if (server->widgets) widgets_render_all(server->widgets);

    // Apply live: re-render everything that depends on configuration.
    if (server->config.num_workspaces > 0 && server->config.num_workspaces != server->num_workspaces) {
        server_set_num_workspaces(server, server->config.num_workspaces);
    }
    if (server->config.tiling_enabled) {
        server_relayout_all_workspaces(server);
    } else if (prev_tiling && !server->config.tiling_enabled) {
        server_untile_all_workspaces(server);
    }
    if (server->wallpaper && (strcmp(prev_wallpaper, server->config.wallpaper_path) != 0 ||
                              fabs(prev_blur_strength - server->config.blur_strength) > 0.01 ||
                              prev_blur_radius != server->config.blur_radius)) {
        wallpaper_reload(server->wallpaper);
    }
    if (server->dock) {
        dock_update_running_state(server->dock);
        dock_render(server->dock);
        dock_update_visibility(server->dock);
    }
    if (server->topbar) {
        topbar_render(server->topbar);
    }
    if (server->desktop_icons) desktop_icons_apply_config(server->desktop_icons);
    if (server->widgets) widgets_apply_config(server->widgets);
    if (server->launchpad) launchpad_refresh(server->launchpad);
    if (server->mission_control) mission_control_render(server->mission_control);
    if (server->control_center) control_center_render(server->control_center);
    if (server->notifications) notifications_render(server->notifications);
    if (server->music_pill) music_pill_update(server->music_pill);
    aurade_view_t *view_it;
    wl_list_for_each(view_it, &server->views, link) {
        view_update_workspace_clip(view_it);
        view_set_opacity(view_it, 1.0f);
    }
    server_export_running_windows(server);
    server_update_touchpad_settings(server);
    schedule_all_outputs(server);
}

// Re-evaluates automatic low-resources mode (battery <-> AC) and reloads the
// effective config only when the effective state changes.
static bool g_low_res_last = false;
static int low_res_battery_poll_cb(void *data) {
    aurade_server_t *server = data;
    bool now = config_low_resources_active(&server->config);
    if (now != g_low_res_last) {
        g_low_res_last = now;
        fprintf(stderr, "[AuraDE] Low-resources mode %s\n", now ? "ON" : "OFF");
        server_reload_config(server);
    }
    if (server->low_res_timer) wl_event_source_timer_update(server->low_res_timer, 5000);
    return 0;
}


static uint64_t apps_compute_dir_stamp(void) {
    uint64_t h = 1469598103934665603ULL;
    const char *static_dirs[] = {
        "/usr/share/applications",
        "/usr/local/share/applications",
        "/var/lib/flatpak/exports/share/applications",
    };
    char dyn_dirs[3][512];
    int dyn_count = 0;
    const char *home = getenv("HOME");
    if (home && home[0]) {
        snprintf(dyn_dirs[dyn_count++], 512, "%s/.local/share/applications", home);
        snprintf(dyn_dirs[dyn_count++], 512, "%s/.local/share/flatpak/exports/share/applications", home);
        snprintf(dyn_dirs[dyn_count++], 512, "%s/.local/share/applications/wine/Programs", home);
    }
    struct stat st;
    for (size_t i = 0; i < sizeof(static_dirs) / sizeof(static_dirs[0]); i++) {
        if (stat(static_dirs[i], &st) == 0) {
            h ^= (uint64_t)st.st_ino;   h *= 1099511628211ULL;
            h ^= (uint64_t)st.st_mtim.tv_sec;  h *= 1099511628211ULL;
            h ^= (uint64_t)st.st_mtim.tv_nsec; h *= 1099511628211ULL;
        }
    }
    for (int i = 0; i < dyn_count; i++) {
        if (stat(dyn_dirs[i], &st) == 0) {
            h ^= (uint64_t)st.st_ino;   h *= 1099511628211ULL;
            h ^= (uint64_t)st.st_mtim.tv_sec;  h *= 1099511628211ULL;
            h ^= (uint64_t)st.st_mtim.tv_nsec; h *= 1099511628211ULL;
        }
    }
    return h;
}

static void apps_inotify_attach_watches(aurade_server_t *server) {
    if (!server || server->apps_inotify_fd < 0) return;
    uint32_t app_mask = IN_CREATE | IN_DELETE | IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM |
                        IN_DELETE_SELF | IN_MOVE_SELF;
    inotify_add_watch(server->apps_inotify_fd, "/usr/share/applications", app_mask);
    inotify_add_watch(server->apps_inotify_fd, "/usr/local/share/applications", app_mask);
    inotify_add_watch(server->apps_inotify_fd, "/var/lib/flatpak", IN_CREATE | IN_MOVED_TO);
    inotify_add_watch(server->apps_inotify_fd, "/var/lib/flatpak/exports", IN_CREATE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF);
    inotify_add_watch(server->apps_inotify_fd, "/var/lib/flatpak/exports/share", IN_CREATE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF);
    inotify_add_watch(server->apps_inotify_fd, "/var/lib/flatpak/exports/share/applications", app_mask);
    const char *home = getenv("HOME");
    if (home && home[0]) {
        char udir[512];
        snprintf(udir, sizeof(udir), "%s/.local/share/applications", home);
        inotify_add_watch(server->apps_inotify_fd, udir, app_mask);
        snprintf(udir, sizeof(udir), "%s/.local/share/applications/wine/Programs", home);
        inotify_add_watch(server->apps_inotify_fd, udir, app_mask);
        snprintf(udir, sizeof(udir), "%s/.local/share/flatpak/exports/share", home);
        inotify_add_watch(server->apps_inotify_fd, udir, IN_CREATE | IN_MOVED_TO | IN_DELETE_SELF | IN_MOVE_SELF);
        snprintf(udir, sizeof(udir), "%s/.local/share/flatpak/exports/share/applications", home);
        inotify_add_watch(server->apps_inotify_fd, udir, app_mask);
    }
}

static int apps_reload_timer_cb(void *data) {
    aurade_server_t *server = data;
    if (!server) return 0;

    apps_inotify_attach_watches(server);
    desktop_apps_t *new_apps = apps_scanner_load();
    if (!new_apps) return 0;

    desktop_apps_t *old_apps = server->apps;
    if (server->launchpad) launchpad_cancel_drag(server->launchpad);
    server->apps = new_apps;
    server->apps_dir_stamp = apps_compute_dir_stamp();

    if (server->launchpad) launchpad_refresh(server->launchpad);
    if (server->dock) dock_refresh(server);
    if (old_apps) apps_scanner_free(old_apps);

    fprintf(stderr, "[AuraDE] Applications database reloaded (%d apps)\n", new_apps->count);
    schedule_all_outputs(server);
    return 0;
}

void server_check_apps_changed(aurade_server_t *server) {
    if (!server) return;
    uint64_t stamp = apps_compute_dir_stamp();
    if (stamp != server->apps_dir_stamp) {
        apps_reload_timer_cb(server);
    }
}

void server_reload_apps(aurade_server_t *server) {
    if (!server) return;
    apps_reload_timer_cb(server);
}

void view_ext_toplevel_register(aurade_view_t *view) {
    if (!view || !view->server || !view->server->ext_toplevel_list || view->ext_toplevel) return;
    const char *title = NULL;
    const char *app_id = NULL;
    if (view->xdg_toplevel) {
        title = view->xdg_toplevel->title;
        app_id = view->xdg_toplevel->app_id;
    } else if (view->xwayland_surface) {
        title = view->xwayland_surface->title;
        app_id = view->xwayland_surface->class;
    }
    struct wlr_ext_foreign_toplevel_handle_v1_state state = {
        .title = title ? title : "",
        .app_id = app_id ? app_id : "",
    };
    view->ext_toplevel = wlr_ext_foreign_toplevel_handle_v1_create(view->server->ext_toplevel_list, &state);
    if (view->ext_toplevel) {
        view->ext_toplevel->data = view;
    }
}

void view_ext_toplevel_update(aurade_view_t *view) {
    if (!view || !view->ext_toplevel) return;
    const char *title = NULL;
    const char *app_id = NULL;
    if (view->xdg_toplevel) {
        title = view->xdg_toplevel->title;
        app_id = view->xdg_toplevel->app_id;
    } else if (view->xwayland_surface) {
        title = view->xwayland_surface->title;
        app_id = view->xwayland_surface->class;
    }
    struct wlr_ext_foreign_toplevel_handle_v1_state state = {
        .title = title ? title : "",
        .app_id = app_id ? app_id : "",
    };
    wlr_ext_foreign_toplevel_handle_v1_update_state(view->ext_toplevel, &state);
}

typedef struct {
    struct wlr_ext_image_capture_source_v1 base;
    aurade_view_t *view;
    struct wl_listener surface_commit;
    bool started;
} aurade_view_capture_source_t;

static struct wlr_surface *view_cap_surface(aurade_view_t *view) {
    if (!view) return NULL;
    if (view->xdg_toplevel && view->xdg_toplevel->base) return view->xdg_toplevel->base->surface;
    if (view->xwayland_surface) return view->xwayland_surface->surface;
    return NULL;
}

static void view_cap_update_constraints(aurade_view_capture_source_t *src) {
    struct wlr_surface *surf = view_cap_surface(src->view);
    if (!surf) return;
    uint32_t w = (uint32_t)(surf->current.buffer_width > 0 ? surf->current.buffer_width : surf->current.width);
    uint32_t h = (uint32_t)(surf->current.buffer_height > 0 ? surf->current.buffer_height : surf->current.height);
    if (w == 0 || h == 0) return;

    bool changed = (src->base.width != w || src->base.height != h || src->base.shm_formats_len == 0);
    if (!changed) return;

    if (src->base.shm_formats_len == 0) {
        src->base.shm_formats = calloc(2, sizeof(uint32_t));
        if (src->base.shm_formats) {
            src->base.shm_formats[0] = DRM_FORMAT_ARGB8888;
            src->base.shm_formats[1] = DRM_FORMAT_XRGB8888;
            src->base.shm_formats_len = 2;
        }
    }
    src->base.width = w;
    src->base.height = h;
    wl_signal_emit_mutable(&src->base.events.constraints_update, NULL);
}

static void view_cap_emit_frame(aurade_view_capture_source_t *src) {
    if (!src || !src->started) return;
    view_cap_update_constraints(src);
    if (src->base.width == 0 || src->base.height == 0) return;
    pixman_region32_t dmg;
    pixman_region32_init_rect(&dmg, 0, 0, (int)src->base.width, (int)src->base.height);
    struct wlr_ext_image_capture_source_v1_frame_event ev = { .damage = &dmg };
    wl_signal_emit_mutable(&src->base.events.frame, &ev);
    pixman_region32_fini(&dmg);
}

static void view_cap_on_commit(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_view_capture_source_t *src = wl_container_of(listener, src, surface_commit);
    view_cap_emit_frame(src);
}

static void view_cap_start(struct wlr_ext_image_capture_source_v1 *source, bool with_cursors) {
    (void)with_cursors;
    aurade_view_capture_source_t *src = wl_container_of(source, src, base);
    if (src->started) return;
    struct wlr_surface *surf = view_cap_surface(src->view);
    if (!surf) return;
    src->started = true;
    src->surface_commit.notify = view_cap_on_commit;
    wl_signal_add(&surf->events.commit, &src->surface_commit);
    view_cap_update_constraints(src);
}

static void view_cap_stop(struct wlr_ext_image_capture_source_v1 *source) {
    aurade_view_capture_source_t *src = wl_container_of(source, src, base);
    if (!src->started) return;
    src->started = false;
    wl_list_remove(&src->surface_commit.link);
}

static void view_cap_request_frame(struct wlr_ext_image_capture_source_v1 *source, bool schedule_frame) {
    (void)schedule_frame;
    aurade_view_capture_source_t *src = wl_container_of(source, src, base);
    struct wlr_surface *surf = view_cap_surface(src->view);
    if (surf && surf->buffer) {
        view_cap_emit_frame(src);
    }
}

static void view_cap_copy_frame(struct wlr_ext_image_capture_source_v1 *source,
                                struct wlr_ext_image_copy_capture_frame_v1 *dst_frame,
                                struct wlr_ext_image_capture_source_v1_frame_event *frame_event) {
    (void)frame_event;
    aurade_view_capture_source_t *src = wl_container_of(source, src, base);
    struct wlr_surface *surf = view_cap_surface(src->view);
    if (!surf || !surf->buffer || !src->view || !src->view->server) {
        wlr_ext_image_copy_capture_frame_v1_fail(dst_frame, EXT_IMAGE_COPY_CAPTURE_FRAME_V1_FAILURE_REASON_UNKNOWN);
        return;
    }
    if (!wlr_ext_image_copy_capture_frame_v1_copy_buffer(dst_frame, &surf->buffer->base, src->view->server->renderer)) {
        return;
    }
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_ext_image_copy_capture_frame_v1_ready(dst_frame, WL_OUTPUT_TRANSFORM_NORMAL, &now);
}

static const struct wlr_ext_image_capture_source_v1_interface view_cap_impl = {
    .start = view_cap_start,
    .stop = view_cap_stop,
    .request_frame = view_cap_request_frame,
    .copy_frame = view_cap_copy_frame,
};

void view_ext_toplevel_destroy(aurade_view_t *view) {
    if (!view) return;
    if (view->capture_source) {
        aurade_view_capture_source_t *src = wl_container_of(view->capture_source, src, base);
        if (src->started) {
            src->started = false;
            wl_list_remove(&src->surface_commit.link);
        }
        src->view = NULL;
        wlr_ext_image_capture_source_v1_finish(&src->base);
        free(src);
        view->capture_source = NULL;
    }
    if (view->ext_toplevel) {
        view->ext_toplevel->data = NULL;
        wlr_ext_foreign_toplevel_handle_v1_destroy(view->ext_toplevel);
        view->ext_toplevel = NULL;
    }
}

static void handle_ext_toplevel_capture_request(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request *req = data;
    if (!req || !req->toplevel_handle) return;
    aurade_view_t *view = req->toplevel_handle->data;
    if (!view || !view_cap_surface(view)) return;
    if (!view->capture_source) {
        aurade_view_capture_source_t *src = calloc(1, sizeof(*src));
        if (!src) return;
        src->view = view;
        wlr_ext_image_capture_source_v1_init(&src->base, &view_cap_impl);
        view_cap_update_constraints(src);
        view->capture_source = &src->base;
    }
    wlr_ext_foreign_toplevel_image_capture_source_manager_v1_request_accept(req, view->capture_source);
}

static int apps_inotify_handler(int fd, uint32_t mask, void *data) {
    (void)mask;
    aurade_server_t *server = data;
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool changed = false;
    bool reattach = false;
    ssize_t len;
    while ((len = read(fd, buf, sizeof(buf))) > 0) {
        char *ptr = buf;
        while (ptr < buf + len) {
            struct inotify_event *ev = (struct inotify_event *)ptr;
            if (ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_IGNORED)) {
                reattach = true;
                changed = true;
            }
            if (ev->len == 0 || strstr(ev->name, ".desktop") != NULL ||
                strcmp(ev->name, "applications") == 0 ||
                strcmp(ev->name, "exports") == 0 ||
                strcmp(ev->name, "share") == 0) {
                changed = true;
            }
            ptr += sizeof(struct inotify_event) + ev->len;
        }
    }
    if (reattach && server) {
        apps_inotify_attach_watches(server);
    }
    if (changed && server && server->apps_reload_timer) {
        wl_event_source_timer_update(server->apps_reload_timer, 500);
    }
    return 0;
}

static int styles_reload_timer_cb(void *data) {
    aurade_server_t *server = data;
    if (!server || !server->styles) return 0;
    styles_reload(server->styles);

    if (server->dock) {
        dock_render(server->dock);
        if (dock_context_menu_is_open(server->dock)) {
            dock_close_context_menu(server->dock);
        }
    }
    if (server->topbar) {
        topbar_render(server->topbar);
    }
    if (server->clipboard_menu && clipboard_menu_is_open(server->clipboard_menu)) {
        clipboard_menu_resize(server->clipboard_menu, server->screen_width, server->screen_height);
    }
    if (server->notifications) {
        notifications_resize(server->notifications, server->screen_width, server->screen_height);
    }
    if (server->osd) {
        osd_resize(server->osd, server->screen_width, server->screen_height);
    }
    if (server->window_switcher) {
        window_switcher_resize(server->window_switcher, server->screen_width, server->screen_height);
    }
    if (server->launchpad && server->launchpad->active) {
        launchpad_refresh(server->launchpad);
    }
    if (server->control_center && server->control_center->active) {
        server->control_center->needs_render = true;
    }
    if (server->widgets) {
        widgets_render_all(server->widgets);
    }
    fprintf(stderr, "[AuraDE] CSS styles reloaded (%d rules, %d vars from %s)\n",
            server->styles->rule_count, server->styles->var_count, server->styles->dir);
    schedule_all_outputs(server);
    return 0;
}

static int styles_inotify_handler(int fd, uint32_t mask, void *data) {
    (void)mask;
    aurade_server_t *server = data;
    char buf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool changed = false;
    ssize_t len;
    while ((len = read(fd, buf, sizeof(buf))) > 0) {
        char *ptr = buf;
        while (ptr < buf + len) {
            struct inotify_event *ev = (struct inotify_event *)ptr;
            if (ev->len == 0 || strstr(ev->name, ".lua") != NULL) {
                changed = true;
            }
            ptr += sizeof(struct inotify_event) + ev->len;
        }
    }
    if (changed && server && server->styles_reload_timer) {
        wl_event_source_timer_update(server->styles_reload_timer, 150);
    }
    return 0;
}

// One-second tick so the menu-bar clock stays accurate even when nothing
// else is animating.
static int clock_tick(void *data) {
    aurade_server_t *server = data;
    if (server->topbar) {
        topbar_update_visibility(server->topbar);
        if (topbar_is_visible(server->topbar)) {
            static int last_min = -1;
            static int sub_ticks = 0;
            time_t now = time(NULL);
            struct tm tmv;
            localtime_r(&now, &tmv);
            if (tmv.tm_min != last_min || ++sub_ticks >= 5 || server->topbar->needs_render) {
                last_min = tmv.tm_min;
                sub_ticks = 0;
                topbar_render(server->topbar);
            }
        }
    }
    if (server->widgets) widgets_tick_1s(server->widgets);
    if (server->clock_timer) wl_event_source_timer_update(server->clock_timer, 1000);
    return 0;
}

static void output_frame(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_output_t *output = wl_container_of(listener, output, frame);
    aurade_server_t *server = output->server;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);

    if (output->last_time.tv_sec != 0) {
        double dt = (now.tv_sec - output->last_time.tv_sec) + (now.tv_nsec - output->last_time.tv_nsec) / 1e9;
        if (dt > 0.0 && dt < 0.1) {
            server_tick_animations(server, dt);
        }
    }
    output->last_time = now;

    // Render dirty overlay buffers at VBlank (triple-buffered, synchronized)
    if (server->mission_control && server->mission_control->needs_render) {
        mission_control_render(server->mission_control);
    }
    if (server->launchpad && server->launchpad->needs_render) {
        launchpad_render(server->launchpad);
    }
    if (server->topbar && server->topbar->needs_render) {
        topbar_render(server->topbar);
    }
    if (server->dock && server->dock->needs_render) {
        dock_render(server->dock);
    }
    if (server->lockscreen && server->lockscreen->needs_render) {
        lockscreen_render(server->lockscreen);
    }
    if (server->control_center && server->control_center->active && server->control_center->needs_render) {
        control_center_render(server->control_center);
    }

    // Ensure views currently scaled (overview / animations) remain properly scaled
    // even if the client or any subsurface committed a buffer during the frame.
    aurade_view_t *v;
    wl_list_for_each(v, &server->views, link) {
        if (!v->minimized && v->scene_tree && v->scene_tree->node.enabled &&
            v->current_scale > 0.0 && fabs(v->current_scale - 1.0) >= 0.001) {
            view_set_scale(v, v->current_scale, v->current_scale);
        }
    }

    wlr_scene_output_commit(output->scene_output, NULL);
    wlr_scene_output_send_frame_done(output->scene_output, &now);

    bool view_animating = false;
    wl_list_for_each(v, &server->views, link) {
        if (v->anim_type != VIEW_ANIM_NONE) {
            view_animating = true;
            break;
        }
    }
    bool dock_animating = server->dock && (dock_is_bouncing(server->dock) || dock_is_sliding(server->dock) || dock_is_magnifying(server->dock) || server->dock->needs_render);
    bool topbar_animating = server->topbar && (server->topbar->needs_render || server->topbar->slide_animating);
    bool launchpad_animating = server->launchpad &&
        (server->launchpad->page_animating ||
         server->launchpad->folder_animating ||
         server->launchpad->needs_render);
    bool lockscreen_animating = server->lockscreen &&
        (lockscreen_is_animating(server->lockscreen) || server->lockscreen->needs_render);
    bool mc_animating = server->mission_control &&
        (mission_control_is_animating(server->mission_control) || server->mission_control->needs_render);
    bool cc_animating = server->control_center && server->control_center->active &&
        (control_center_is_animating(server->control_center) || server->control_center->needs_render);
    bool osd_animating = server->osd && osd_is_animating(server->osd);
    bool cb_animating = server->clipboard_menu && clipboard_menu_is_animating(server->clipboard_menu);
    bool notif_animating = server->notifications && notifications_is_animating(server->notifications);
    bool close_animating = !wl_list_empty(&server->close_anims);

    if (view_animating || close_animating || dock_animating || topbar_animating || launchpad_animating || lockscreen_animating ||
        mc_animating || cc_animating || server->gesture_animating || server->workspace_animating || server->gesture_in_progress ||
        osd_animating || cb_animating || notif_animating ||
        wlr_scene_output_needs_frame(output->scene_output)) {
        wlr_output_schedule_frame(output->wlr_output);
    }
}

void schedule_all_outputs(aurade_server_t *server) {
    if (!server) return;
    aurade_output_t *output;
    wl_list_for_each(output, &server->outputs, link) {
        wlr_output_schedule_frame(output->wlr_output);
    }
}


static void output_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_output_t *output = wl_container_of(listener, output, destroy);
    wl_list_remove(&output->frame.link);
    wl_list_remove(&output->destroy.link);
    wl_list_remove(&output->link);
    free(output);
}

static void server_resize_shell_for_output(aurade_server_t *server, int w, int h) {
    if (server->wallpaper) wallpaper_resize(server->wallpaper, w, h);
    if (server->desktop_icons) desktop_icons_resize(server->desktop_icons, w, h);
    if (server->topbar) topbar_resize(server->topbar, w);
    if (server->dock) dock_resize(server->dock, w, h);
    if (server->mission_control) mission_control_resize(server->mission_control, w, h);
    if (server->launchpad) launchpad_resize(server->launchpad, w, h);
    if (server->control_center) control_center_resize(server->control_center, w, h);
    if (server->screenshot) screenshot_resize(server->screenshot, w, h);
    if (server->osd) osd_resize(server->osd, w, h);
    if (server->window_switcher) window_switcher_resize(server->window_switcher, w, h);
    if (server->clipboard_menu) clipboard_menu_resize(server->clipboard_menu, w, h);
    if (server->notifications) notifications_resize(server->notifications, w, h);
    if (server->lockscreen) lockscreen_resize(server->lockscreen, w, h);
}

static void server_update_output_scale(aurade_server_t *server) {
    if (!server) return;
    double scale = server->config.ui_scale;
    if (scale < 0.5 || scale > 3.0) scale = 1.0;
    nvg_set_ui_scale((float)scale);

    bool any_changed = false;
    aurade_output_t *out;
    wl_list_for_each(out, &server->outputs, link) {
        if (!out->wlr_output) continue;
        if (fabsf(out->wlr_output->scale - (float)scale) < 0.001f) continue;

        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_scale(&state, (float)scale);
        if (wlr_output_commit_state(out->wlr_output, &state)) {
            int eff_w = 0, eff_h = 0;
            wlr_output_effective_resolution(out->wlr_output, &eff_w, &eff_h);
            if (eff_w > 0 && eff_h > 0) {
                out->width = eff_w;
                out->height = eff_h;
            }
            any_changed = true;
            fprintf(stderr, "[AuraDE] Output '%s' scale -> %.2f (effective %dx%d)\n",
                    out->wlr_output->name ? out->wlr_output->name : "output",
                    scale, out->width, out->height);
        }
        wlr_output_state_finish(&state);
    }

    if (!any_changed) return;

    aurade_output_t *first = wl_list_empty(&server->outputs) ? NULL :
        wl_container_of(server->outputs.next, first, link);
    if (first && first->width > 0 && first->height > 0) {
        server->screen_width = first->width;
        server->screen_height = first->height;
        server_update_workspace_positions(server);
        server_resize_shell_for_output(server, first->width, first->height);
    }
    if (server->config.tiling_enabled) {
        server_relayout_all_workspaces(server);
    }
}

static void server_new_output(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, new_output);
    struct wlr_output *wlr_output = data;

    wlr_output_init_render(wlr_output, server->allocator, server->renderer);

    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);

    double scale = server->config.ui_scale;
    if (scale < 0.5 || scale > 3.0) scale = 1.0;
    nvg_set_ui_scale((float)scale);
    wlr_output_state_set_scale(&state, (float)scale);

    struct wlr_output_mode *mode = wlr_output_preferred_mode(wlr_output);
    if (mode) {
        wlr_output_state_set_mode(&state, mode);
    }
    wlr_output_commit_state(wlr_output, &state);
    wlr_output_state_finish(&state);

    aurade_output_t *output = calloc(1, sizeof(*output));
    output->server = server;
    output->wlr_output = wlr_output;
    wlr_output_effective_resolution(wlr_output, &output->width, &output->height);
    if (output->width <= 0 || output->height <= 0) {
        output->width = wlr_output->width;
        output->height = wlr_output->height;
    }

    output->frame.notify = output_frame;
    wl_signal_add(&wlr_output->events.frame, &output->frame);

    output->destroy.notify = output_destroy;
    wl_signal_add(&wlr_output->events.destroy, &output->destroy);

    wl_list_insert(&server->outputs, &output->link);

    struct wlr_output_layout_output *l_output = wlr_output_layout_add_auto(server->output_layout, wlr_output);
    output->scene_output = wlr_scene_output_create(server->scene, wlr_output);
    wlr_scene_output_layout_add_output(server->scene_layout, l_output, output->scene_output);

    // Remember the primary output size: shell layout and workspace sliding
    // must never assume 1920x1080.
    if (server->screen_width == 0 || wl_list_length(&server->outputs) == 1) {
        server->screen_width = output->width;
        server->screen_height = output->height;
        server_update_workspace_positions(server);
    }

    // Resize shell components to output dimensions
    server_resize_shell_for_output(server, output->width, output->height);
    server_update_night_light(server);
}

// Keep edge resizing forgiving: the visible border is only a few pixels and
// CSD clients additionally draw a transparent shadow outside the window
// geometry. A 10 px band inside the edge, plus a small CSD shadow slop, makes
// the resize handles feel like a normal desktop without stealing clicks from
static uint64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

static bool query_hardware_brightness(double *out_br);

static void server_note_activity(aurade_server_t *server) {
    if (!server) return;
    server->last_activity_ms = now_ms();
    if (server->idle_dimmed) {
        server->idle_dimmed = false;
        int pct = (int)lround((server->idle_pre_dim_brightness > 0.05 ? server->idle_pre_dim_brightness : 0.60) * 100.0);
        if (pct < 5) pct = 5;
        if (pct > 100) pct = 100;
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "brightnessctl set %d%% 2>/dev/null &", pct);
        int rc = system(cmd);
        (void)rc;
        if (server->control_center) {
            control_center_sync_brightness(server->control_center, pct / 100.0);
        }
    }
    if (server->idle_locked && (!server->lockscreen || !lockscreen_is_active(server->lockscreen))) {
        server->idle_locked = false;
    }
    server->idle_suspended = false;
}

static bool pactl_has_active_stream(const char *kind) {
    char cmd[96];
    snprintf(cmd, sizeof(cmd), "pactl list %s 2>/dev/null", kind);
    FILE *fp = popen(cmd, "r");
    if (!fp) return false;

    bool in_block = false;
    bool uncorked = false;
    bool ignored = false;
    bool found = false;
    char line[256];

    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "Sink Input #", 12) == 0 ||
            strncmp(line, "Source Output #", 15) == 0) {
            if (in_block && uncorked && !ignored) {
                found = true;
                break;
            }
            in_block = true;
            uncorked = false;
            ignored = false;
            continue;
        }
        if (!in_block) continue;
        if (strstr(line, "Corked: no") != NULL) {
            uncorked = true;
        } else if (strstr(line, "speech-dispatcher") != NULL ||
                   strstr(line, "peak detect") != NULL ||
                   strstr(line, "pavucontrol") != NULL) {
            ignored = true;
        }
    }
    if (!found && in_block && uncorked && !ignored) {
        found = true;
    }
    pclose(fp);
    return found;
}

static bool server_is_idle_inhibited(aurade_server_t *server, uint64_t now, uint64_t idle_ms) {
    if (!server) return false;

    // 1. Wayland idle-inhibit-unstable-v1 protocol (Firefox, Chrome, mpv, VLC, Zoom, Meet, etc.)
    if (server->idle_inhibit && !wl_list_empty(&server->idle_inhibit->inhibitors)) {
        struct wlr_idle_inhibitor_v1 *inhibitor;
        wl_list_for_each(inhibitor, &server->idle_inhibit->inhibitors, link) {
            if (inhibitor->surface && inhibitor->surface->mapped) {
                return true;
            }
        }
    }

    // 2. Visible fullscreen window on the active workspace (e.g. fullscreen video/player)
    aurade_view_t *v;
    wl_list_for_each(v, &server->views, link) {
        if (!v->minimized && v->fullscreen && v->workspace == server->current_workspace) {
            return true;
        }
    }

    // 3. Active audio playback or microphone capture (Google Meet, Zoom, Discord, videos)
    // Only poll pactl when user has been idle for >= 25s, throttled to once per 10s.
    if (idle_ms >= 25000ULL) {
        static uint64_t last_audio_check_ms = 0;
        static bool last_audio_active = false;
        if (now - last_audio_check_ms >= 10000ULL) {
            last_audio_check_ms = now;
            last_audio_active = pactl_has_active_stream("sink-inputs") ||
                                pactl_has_active_stream("source-outputs");
        }
        if (last_audio_active) {
            return true;
        }
    }

    return false;
}

static int idle_timer_cb(void *data) {
    aurade_server_t *server = data;
    if (!server) return 0;

    uint64_t now = now_ms();
    if (server->last_activity_ms == 0) {
        server->last_activity_ms = now;
    }
    uint64_t idle_ms = now - server->last_activity_ms;

    if (server_is_idle_inhibited(server, now, idle_ms)) {
        server_note_activity(server);
        if (server->idle_timer) {
            wl_event_source_timer_update(server->idle_timer, 2000);
        }
        return 0;
    }

    // 1. Dim screen after inactivity
    if (server->config.power_idle_dim_min > 0 && !server->idle_dimmed &&
        idle_ms >= (uint64_t)server->config.power_idle_dim_min * 60000ULL) {
        double br = server->state.brightness > 0.05 ? server->state.brightness : 0.60;
        query_hardware_brightness(&br);
        server->idle_pre_dim_brightness = br;
        server->idle_dimmed = true;
        int dim_pct = (int)lround(br * 25.0);
        if (dim_pct < 5) dim_pct = 5;
        if (dim_pct > 25) dim_pct = 25;
        char cmd[128];
        snprintf(cmd, sizeof(cmd), "brightnessctl set %d%% 2>/dev/null &", dim_pct);
        int rc = system(cmd);
        (void)rc;
    }

    // 2. Lock screen after inactivity
    if (server->config.power_idle_lock_min > 0 && !server->idle_locked &&
        server->lockscreen && !lockscreen_is_active(server->lockscreen) &&
        idle_ms >= (uint64_t)server->config.power_idle_lock_min * 60000ULL) {
        server->idle_locked = true;
        lockscreen_show(server->lockscreen);
    }

    // 3. Auto-suspend after inactivity
    if (server->config.power_idle_suspend_min > 0 && !server->idle_suspended &&
        idle_ms >= (uint64_t)server->config.power_idle_suspend_min * 60000ULL) {
        server->idle_suspended = true;
        if (server->lockscreen && !lockscreen_is_active(server->lockscreen)) {
            server->idle_locked = true;
            lockscreen_show_immediate(server->lockscreen);
        }
        int rc = system("(systemctl suspend 2>/dev/null || loginctl suspend 2>/dev/null) &");
        (void)rc;
    }

    if (server->idle_timer) {
        wl_event_source_timer_update(server->idle_timer, 2000);
    }
    return 0;
}

#define RESIZE_MARGIN_OUT 8
#define RESIZE_MARGIN_IN  8

static const char *resize_cursor_name(uint32_t edges) {
    if ((edges & WLR_EDGE_LEFT) && (edges & WLR_EDGE_TOP)) return "nwse-resize";
    if ((edges & WLR_EDGE_RIGHT) && (edges & WLR_EDGE_BOTTOM)) return "nwse-resize";
    if ((edges & WLR_EDGE_RIGHT) && (edges & WLR_EDGE_TOP)) return "nesw-resize";
    if ((edges & WLR_EDGE_LEFT) && (edges & WLR_EDGE_BOTTOM)) return "nesw-resize";
    if (edges & (WLR_EDGE_LEFT | WLR_EDGE_RIGHT)) return "ew-resize";
    if (edges & (WLR_EDGE_TOP | WLR_EDGE_BOTTOM)) return "ns-resize";
    return "default";
}

static aurade_view_t *server_view_resize_at(aurade_server_t *server, double lx, double ly,
                                            aurade_view_t *view_at_cursor, uint32_t *out_edges) {
    if (!server) return NULL;

    // Only the currently active/focused window can be resized by its edges!
    // Background windows must NEVER intercept cursor or steal clicks from foreground windows.
    aurade_view_t *view = server->focused_view;
    if (!view || view->workspace != server->current_workspace ||
        view->minimized || view->maximized || view->fullscreen) {
        return NULL;
    }

    // If the cursor is currently over another window surface, that window is in front.
    // Background edges must NEVER be reachable through any foreground window!
    if (view_at_cursor && view_at_cursor != view) {
        return NULL;
    }

    int vx = view->x, vy = view->y;
    int vw = view->width, vh = view->height;
    if (vw <= 0 || vh <= 0) return NULL;

    // Check inner resize margin of the focused window
    if (view_at_cursor == view) {
        if (lx >= vx && lx <= vx + vw && ly >= vy && ly <= vy + vh &&
            !(lx > vx + RESIZE_MARGIN_IN && lx < vx + vw - RESIZE_MARGIN_IN &&
              ly > vy + RESIZE_MARGIN_IN && ly < vy + vh - RESIZE_MARGIN_IN)) {
            uint32_t edges = 0;
            if (lx <= vx + RESIZE_MARGIN_IN) edges |= WLR_EDGE_LEFT;
            if (lx >= vx + vw - RESIZE_MARGIN_IN) edges |= WLR_EDGE_RIGHT;
            if (ly <= vy + RESIZE_MARGIN_IN) edges |= WLR_EDGE_TOP;
            if (ly >= vy + vh - RESIZE_MARGIN_IN) edges |= WLR_EDGE_BOTTOM;
            if (edges != 0) {
                if (out_edges) *out_edges = edges;
                return view;
            }
        }
        return NULL;
    }

    // Check outer resize margin of the focused window (cursor is slightly outside the surface)
    if (lx >= vx - RESIZE_MARGIN_OUT && lx <= vx + vw + RESIZE_MARGIN_OUT &&
        ly >= vy - RESIZE_MARGIN_OUT && ly <= vy + vh + RESIZE_MARGIN_OUT) {
        uint32_t edges = 0;
        if (lx < vx) edges |= WLR_EDGE_LEFT;
        if (lx > vx + vw) edges |= WLR_EDGE_RIGHT;
        if (ly < vy) edges |= WLR_EDGE_TOP;
        if (ly > vy + vh) edges |= WLR_EDGE_BOTTOM;
        if (edges != 0) {
            if (out_edges) *out_edges = edges;
            return view;
        }
    }

    return NULL;
}

void server_start_resize(aurade_server_t *server, aurade_view_t *view, uint32_t edges, double lx, double ly) {
    if (!server || !view) return;
    if (view->anim_type != VIEW_ANIM_NONE) view_anim_settle(view);
    view_focus(view);
    if (view->maximized) {
        view_toggle_maximize(view);
    }
    server->grabbed_view = view;
    server->cursor_mode = CURSOR_RESIZE;
    server->resize_edges = edges;
    server->grab_x = lx;
    server->grab_y = ly;
    server->grab_geobox.x = view->x;
    server->grab_geobox.y = view->y;
    server->grab_geobox.width = view->width;
    server->grab_geobox.height = view->height;
    if (view->xdg_toplevel) {
        wlr_xdg_toplevel_set_resizing(view->xdg_toplevel, true);
    }

    server->grabbed_neighbor = NULL;
    if (server->config.tiling_enabled && view->is_tiled) {
        int gap = server->config.tiling_gap;
        aurade_view_t *other;
        wl_list_for_each(other, &server->views, link) {
            if (other == view || other->workspace != view->workspace || !view_should_tile(other)) continue;
            if (edges & WLR_EDGE_RIGHT) {
                int overlap_top = other->y > view->y ? other->y : view->y;
                int overlap_bottom = (other->y + other->height < view->y + view->height) ? (other->y + other->height) : (view->y + view->height);
                if (abs(other->x - (view->x + view->width + gap)) <= gap + 16 &&
                    overlap_bottom - overlap_top > 10) {
                    server->grabbed_neighbor = other;
                    break;
                }
            } else if (edges & WLR_EDGE_LEFT) {
                int overlap_top = other->y > view->y ? other->y : view->y;
                int overlap_bottom = (other->y + other->height < view->y + view->height) ? (other->y + other->height) : (view->y + view->height);
                if (abs((other->x + other->width + gap) - view->x) <= gap + 16 &&
                    overlap_bottom - overlap_top > 10) {
                    server->grabbed_neighbor = other;
                    break;
                }
            } else if (edges & WLR_EDGE_BOTTOM) {
                int overlap_left = other->x > view->x ? other->x : view->x;
                int overlap_right = (other->x + other->width < view->x + view->width) ? (other->x + other->width) : (view->x + view->width);
                if (abs(other->y - (view->y + view->height + gap)) <= gap + 16 &&
                    overlap_right - overlap_left > 10) {
                    server->grabbed_neighbor = other;
                    break;
                }
            } else if (edges & WLR_EDGE_TOP) {
                int overlap_left = other->x > view->x ? other->x : view->x;
                int overlap_right = (other->x + other->width < view->x + view->width) ? (other->x + other->width) : (view->x + view->width);
                if (abs((other->y + other->height + gap) - view->y) <= gap + 16 &&
                    overlap_right - overlap_left > 10) {
                    server->grabbed_neighbor = other;
                    break;
                }
            }
        }
        if (server->grabbed_neighbor) {
            server->grab_neighbor_geobox.x = server->grabbed_neighbor->x;
            server->grab_neighbor_geobox.y = server->grabbed_neighbor->y;
            server->grab_neighbor_geobox.width = server->grabbed_neighbor->width;
            server->grab_neighbor_geobox.height = server->grabbed_neighbor->height;
            if (server->grabbed_neighbor->xdg_toplevel) {
                wlr_xdg_toplevel_set_resizing(server->grabbed_neighbor->xdg_toplevel, true);
            }
        }
    }
    wlr_seat_pointer_clear_focus(server->seat);
}

static bool super_is_held(aurade_server_t *server) {
    if (!server || !server->seat) return false;
    struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
    if (!kb || !kb->xkb_state) return false;
    return xkb_state_mod_name_is_active(kb->xkb_state, XKB_MOD_NAME_LOGO,
                                        XKB_STATE_MODS_EFFECTIVE) > 0;
}

static aurade_view_t *view_from_surface(aurade_server_t *server, struct wlr_surface *surface) {
    if (!surface || !server) return NULL;
    struct wlr_surface *root = wlr_surface_get_root_surface(surface);
    if (!root) root = surface;
    aurade_view_t *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->xdg_toplevel && view->xdg_toplevel->base &&
            (view->xdg_toplevel->base->surface == root || view->xdg_toplevel->base->surface == surface)) {
            return view;
        }
        if (view->xwayland_surface &&
            (view->xwayland_surface->surface == root || view->xwayland_surface->surface == surface)) {
            return view;
        }
    }
    return NULL;
}

static void handle_constraint_destroy(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, constraint_destroy);
    struct wlr_pointer_constraint_v1 *constraint = data;
    if (server->active_constraint == constraint) {
        wl_list_remove(&server->constraint_destroy.link);
        wl_list_init(&server->constraint_destroy.link);
        wl_list_remove(&server->constraint_set_region.link);
        wl_list_init(&server->constraint_set_region.link);
        server->active_constraint = NULL;
    }
}

static void handle_constraint_set_region(struct wl_listener *listener, void *data) {
    (void)listener;
    (void)data;
}

void server_set_pointer_constraint(aurade_server_t *server,
                                   struct wlr_pointer_constraint_v1 *constraint) {
    if (server->active_constraint == constraint) {
        return;
    }

    if (server->active_constraint) {
        if (server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
            server->active_constraint->current.cursor_hint.enabled) {
            aurade_view_t *view = view_from_surface(server, server->active_constraint->surface);
            if (view) {
                wlr_cursor_warp(server->cursor, NULL,
                                view->x + server->active_constraint->current.cursor_hint.x,
                                view->y + server->active_constraint->current.cursor_hint.y);
            }
        }
        wlr_pointer_constraint_v1_send_deactivated(server->active_constraint);
        wl_list_remove(&server->constraint_destroy.link);
        wl_list_init(&server->constraint_destroy.link);
        wl_list_remove(&server->constraint_set_region.link);
        wl_list_init(&server->constraint_set_region.link);
        server->active_constraint = NULL;
    }

    if (constraint) {
        server->active_constraint = constraint;
        wl_signal_add(&constraint->events.destroy, &server->constraint_destroy);
        wl_signal_add(&constraint->events.set_region, &server->constraint_set_region);
        wlr_pointer_constraint_v1_send_activated(constraint);

        if (constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED &&
            constraint->current.cursor_hint.enabled) {
            aurade_view_t *view = view_from_surface(server, constraint->surface);
            if (view) {
                wlr_cursor_warp(server->cursor, NULL,
                                view->x + constraint->current.cursor_hint.x,
                                view->y + constraint->current.cursor_hint.y);
            }
        }
    }
}

static struct wlr_pointer_constraint_v1 *get_constraint_for_surface(aurade_server_t *server,
                                                                   struct wlr_surface *surface) {
    if (!server || !server->pointer_constraints || !surface) return NULL;

    struct wlr_pointer_constraint_v1 *c =
        wlr_pointer_constraints_v1_constraint_for_surface(server->pointer_constraints,
                                                          surface, server->seat);
    if (c) return c;

    struct wlr_surface *root = wlr_surface_get_root_surface(surface);
    if (root && root != surface) {
        c = wlr_pointer_constraints_v1_constraint_for_surface(server->pointer_constraints,
                                                              root, server->seat);
        if (c) return c;
    }

    aurade_view_t *view = view_from_surface(server, surface);
    if (view) {
        struct wlr_pointer_constraint_v1 *constraint;
        wl_list_for_each(constraint, &server->pointer_constraints->constraints, link) {
            if (constraint->seat == server->seat) {
                if (view_from_surface(server, constraint->surface) == view) {
                    return constraint;
                }
            }
        }
    }
    return NULL;
}

static void handle_new_pointer_constraint(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, new_pointer_constraint);
    struct wlr_pointer_constraint_v1 *constraint = data;

    struct wlr_surface *focused = server->seat->pointer_state.focused_surface;
    aurade_view_t *focused_view = server->focused_view;
    aurade_view_t *constraint_view = view_from_surface(server, constraint->surface);

    bool should_activate = false;
    if (focused) {
        if (focused == constraint->surface ||
            wlr_surface_get_root_surface(focused) == wlr_surface_get_root_surface(constraint->surface)) {
            should_activate = true;
        }
    }
    if (focused_view && constraint_view && focused_view == constraint_view) {
        should_activate = true;
    }

    if (should_activate) {
        server_set_pointer_constraint(server, constraint);
    }
}

static void update_snap_preview(aurade_server_t *server, snap_action_t action) {
    if (server->snap_action == action) return;
    server->snap_action = action;

    if (action == SNAP_NONE) {
        if (server->snap_preview_scene) {
            wlr_scene_node_set_enabled(&server->snap_preview_scene->node, false);
        }
        return;
    }

    int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
    int screen_h = server->screen_height > 0 ? server->screen_height : 1080;
    int dock_res = dock_reserved_bottom(server->dock);
    int bottom_margin = dock_res > 0 ? dock_res : 8;

    int top_res = topbar_reserved_top(server->topbar);
    int target_x = 8;
    int target_y = top_res + 8;
    int target_w = screen_w - 16;
    int target_h = screen_h - top_res - bottom_margin - 16;

    if (action == SNAP_LEFT) {
        target_w = screen_w / 2 - 12;
    } else if (action == SNAP_RIGHT) {
        target_x = screen_w / 2 + 4;
        target_w = screen_w / 2 - 12;
    }

    if (target_w <= 0 || target_h <= 0) return;

    if (!nvg_renderer_available()) return;

    if (!server->snap_preview_buffer) {
        server->snap_preview_buffer = nvg_buffer_create(target_w, target_h);
        if (server->snap_preview_buffer) {
            server->snap_preview_scene = wlr_scene_buffer_create(
                server->shell_tree ? server->shell_tree : server->overlay_tree,
                NULL);
            if (server->topbar && server->topbar->scene_buffer && server->snap_preview_scene &&
                server->snap_preview_scene->node.parent == server->topbar->scene_buffer->node.parent) {
                wlr_scene_node_place_below(&server->snap_preview_scene->node,
                                           &server->topbar->scene_buffer->node);
            }
        }
    } else if (server->snap_preview_buffer->width != target_w ||
               server->snap_preview_buffer->height != target_h) {
        nvg_buffer_resize(server->snap_preview_buffer, target_w, target_h);
    }

    if (server->snap_preview_buffer && server->snap_preview_scene) {
        NVGcontext *vg = nvg_buffer_begin(server->snap_preview_buffer);
        if (vg) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, 1.0f, 1.0f, (float)target_w - 2.0f, (float)target_h - 2.0f, 16.0f);
            nvgFillColor(vg, nvgRGBAf(0.0f, 0.48f, 1.0f, 0.20f));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(0.2f, 0.6f, 1.0f, 0.65f));
            nvgStrokeWidth(vg, 2.0f);
            nvgStroke(vg);

            nvg_buffer_end(server->snap_preview_buffer, server->snap_preview_scene);
            wlr_scene_node_set_position(&server->snap_preview_scene->node, target_x, target_y);
            wlr_scene_node_set_enabled(&server->snap_preview_scene->node, true);
        }
    }
}

static void drag_icons_update_position(aurade_server_t *server) {
    if (!server || !server->drag_tree) return;
    struct wlr_scene_node *node;
    wl_list_for_each(node, &server->drag_tree->children, link) {
        wlr_scene_node_set_position(node, (int)server->cursor->x, (int)server->cursor->y);
    }
}

#define CM_IPC_PORT 54720
#define CM_EDGE_PUSH_PX 24.0
#define CM_PHONE_VIRT_W 420.0
#define CM_PHONE_VIRT_H 900.0

static uint64_t cm_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000LL);
}

static void cm_send(aurade_server_t *server, const char *fmt, ...) {
    if (!server) return;
    if (!server->cm_ipc_init) {
        server->cm_ipc_init = true;
        server->cm_ipc_fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    }
    if (server->cm_ipc_fd < 0) return;

    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (n <= 0) return;
    if (n >= (int)sizeof(buf)) n = (int)sizeof(buf) - 1;

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(CM_IPC_PORT);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    ssize_t w = sendto(server->cm_ipc_fd, buf, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL,
                       (struct sockaddr *)&addr, sizeof(addr));
    (void)w;
}

static void cm_poll_state(aurade_server_t *server, bool force) {
    if (!server) return;
    uint64_t now = cm_now_ms();
    if (!force && now - server->cm_last_poll_ms < 600ULL) return;
    server->cm_last_poll_ms = now;

    char path[256];
    snprintf(path, sizeof(path), "/tmp/aurade-connect-%d/state.json", (int)getuid());
    struct stat st;
    if (stat(path, &st) != 0) {
        server->cm_phone_connected = false;
        return;
    }
    if (!force &&
        st.st_mtim.tv_sec == server->cm_state_mtim.tv_sec &&
        st.st_mtim.tv_nsec == server->cm_state_mtim.tv_nsec) {
        return;
    }
    server->cm_state_mtim = st.st_mtim;

    struct json_object *root = json_object_from_file(path);
    if (!root) return;

    bool en = true;
    int edge = 0;
    double res = 90.0;
    struct json_object *cfg = NULL;
    if (json_object_object_get_ex(root, "config", &cfg)) {
        struct json_object *v = NULL;
        if (json_object_object_get_ex(cfg, "crossmouse_enabled", &v)) en = json_object_get_boolean(v);
        if (json_object_object_get_ex(cfg, "enabled", &v) && !json_object_get_boolean(v)) en = false;
        if (json_object_object_get_ex(cfg, "portal_edge", &v) && json_object_get_string(v)) {
            if (strcmp(json_object_get_string(v), "left") == 0) edge = 1;
        }
        if (json_object_object_get_ex(cfg, "portal_resistance", &v)) {
            res = json_object_get_double(v);
            if (res < 0.0) res = 0.0;
            if (res > 400.0) res = 400.0;
        }
    }

    bool any_conn = false;
    struct json_object *devs = NULL;
    if (json_object_object_get_ex(root, "devices", &devs) && json_object_is_type(devs, json_type_array)) {
        int n = (int)json_object_array_length(devs);
        for (int i = 0; i < n; i++) {
            struct json_object *d = json_object_array_get_idx(devs, i);
            struct json_object *dv = NULL;
            if (json_object_object_get_ex(d, "connected", &dv) && json_object_get_boolean(dv)) {
                any_conn = true;
                break;
            }
        }
    }

    server->cm_enabled = en;
    server->cm_edge = edge;
    server->cm_edge_resistance = res;
    server->cm_phone_connected = any_conn;
    json_object_put(root);
}

static void cm_enter(aurade_server_t *server, double ly) {
    double sh = server->screen_height > 0 ? (double)server->screen_height : 1080.0;
    double yn = ly / sh;
    if (yn < 0.02) yn = 0.02;
    if (yn > 0.98) yn = 0.98;

    server->cm_active = true;
    server->cm_edge_accum = 0.0;
    server->cm_phone_x = (server->cm_edge == 0) ? 0.02 : 0.98;
    server->cm_phone_y = yn;
    server->cm_last_move_ms = cm_now_ms();

    wlr_seat_pointer_clear_focus(server->seat);
    wlr_cursor_unset_image(server->cursor);
    cm_send(server, "E %.4f %.4f", server->cm_phone_x, server->cm_phone_y);
}

static void cm_leave(aurade_server_t *server) {
    if (!server || !server->cm_active) return;
    double sw = server->screen_width > 0 ? (double)server->screen_width : 1920.0;
    double sh = server->screen_height > 0 ? (double)server->screen_height : 1080.0;
    double ret_x = (server->cm_edge == 0) ? (sw - 6.0) : 6.0;
    double ret_y = server->cm_phone_y * sh;
    if (ret_y < 4.0) ret_y = 4.0;
    if (ret_y > sh - 4.0) ret_y = sh - 4.0;

    server->cm_active = false;
    server->cm_edge_accum = 0.0;
    cm_send(server, "L");
    wlr_cursor_warp(server->cursor, NULL, ret_x, ret_y);
    wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
}

static void cursor_motion(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, cursor_motion);
    struct wlr_pointer_motion_event *event = data;
    server_note_activity(server);

    if (server->gesture_in_progress) {
        return;
    }

    // Aura Connect Cross Mouse active: route all pointer motion to phone screen
    if (server->cm_active) {
        cm_poll_state(server, false);
        if (!server->cm_enabled || !server->cm_phone_connected ||
            (server->lockscreen && lockscreen_is_active(server->lockscreen))) {
            cm_leave(server);
            return;
        }
        server->cm_phone_x += event->delta_x / CM_PHONE_VIRT_W;
        server->cm_phone_y += event->delta_y / CM_PHONE_VIRT_H;

        bool push_return = (server->cm_edge == 0 && server->cm_phone_x <= 0.0 && event->delta_x < 0.0) ||
                           (server->cm_edge == 1 && server->cm_phone_x >= 1.0 && event->delta_x > 0.0);
        if (push_return) {
            uint64_t now_push = cm_now_ms();
            if (now_push - server->cm_last_push_ms > 350ULL) {
                server->cm_edge_accum = 0.0;
            }
            server->cm_last_push_ms = now_push;
            server->cm_edge_accum += fabs(event->delta_x);
            if (server->cm_edge_accum >= server->cm_edge_resistance) {
                cm_leave(server);
                return;
            }
        } else {
            server->cm_edge_accum = 0.0;
        }

        if (server->cm_phone_x < 0.0) server->cm_phone_x = 0.0;
        if (server->cm_phone_x > 1.0) server->cm_phone_x = 1.0;
        if (server->cm_phone_y < 0.0) server->cm_phone_y = 0.0;
        if (server->cm_phone_y > 1.0) server->cm_phone_y = 1.0;

        uint64_t now = cm_now_ms();
        if (now - server->cm_last_move_ms >= 14ULL) {
            server->cm_last_move_ms = now;
            cm_send(server, "M %.4f %.4f", server->cm_phone_x, server->cm_phone_y);
        }
        return;
    }

    // Unconditionally deliver relative motion events to listening clients (FPS games, Minecraft, etc.)
    if (server->relative_pointer_mgr) {
        wlr_relative_pointer_manager_v1_send_relative_motion(
            server->relative_pointer_mgr,
            server->seat,
            (uint64_t)event->time_msec * 1000,
            event->delta_x, event->delta_y,
            event->unaccel_dx, event->unaccel_dy);
    }

    // If no active constraint yet, check if focused surface or view has a pending constraint
    if (!server->active_constraint && server->seat->pointer_state.focused_surface) {
        struct wlr_pointer_constraint_v1 *c =
            get_constraint_for_surface(server, server->seat->pointer_state.focused_surface);
        if (c) {
            server_set_pointer_constraint(server, c);
        }
    }

    // Locked pointer constraint: keep cursor static and suppress standard wl_pointer.motion
    if (server->active_constraint &&
        server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
        return;
    }

    // Confined pointer constraint: constrain cursor inside surface bounds / region
    if (server->active_constraint &&
        server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_CONFINED) {
        struct wlr_pointer_constraint_v1 *constraint = server->active_constraint;
        aurade_view_t *view = view_from_surface(server, constraint->surface);
        if (view) {
            double next_lx = server->cursor->x + event->delta_x;
            double next_ly = server->cursor->y + event->delta_y;
            double sx = next_lx - view->x;
            double sy = next_ly - view->y;

            bool inside = false;
            if (pixman_region32_not_empty(&constraint->region)) {
                inside = pixman_region32_contains_point(&constraint->region,
                                                        (int)sx, (int)sy, NULL);
            } else {
                inside = (sx >= 0 && sx < constraint->surface->current.width &&
                          sy >= 0 && sy < constraint->surface->current.height);
            }

            if (!inside) {
                if (sx < 0) sx = 0;
                if (sx >= constraint->surface->current.width)
                    sx = constraint->surface->current.width > 0 ? constraint->surface->current.width - 1 : 0;
                if (sy < 0) sy = 0;
                if (sy >= constraint->surface->current.height)
                    sy = constraint->surface->current.height > 0 ? constraint->surface->current.height - 1 : 0;

                wlr_cursor_warp(server->cursor, NULL, view->x + sx, view->y + sy);
                wlr_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
                return;
            }
        }
    }

    if (event->delta_x != 0 || event->delta_y != 0) {
        wlr_cursor_move(server->cursor, &event->pointer->base, event->delta_x, event->delta_y);
    }

    double lx = server->cursor->x;
    double ly = server->cursor->y;

    // Cross Mouse edge trigger (push cursor against configured screen edge to jump to phone)
    if (!server->active_constraint &&
        server->cursor_mode == CURSOR_PASSTHROUGH &&
        server->seat->pointer_state.button_count == 0 &&
        !(server->desktop_icons && desktop_icons_is_dragging(server->desktop_icons)) &&
        !(server->lockscreen && lockscreen_is_active(server->lockscreen)) &&
        !(server->screenshot && screenshot_is_active(server->screenshot))) {
        double sw = server->screen_width > 0 ? (double)server->screen_width : 1920.0;
        bool at_right = (lx >= sw - 2.0 && event->delta_x > 0.0);
        bool at_left = (lx <= 2.0 && event->delta_x < 0.0);
        if (at_right || at_left) {
            cm_poll_state(server, false);
            bool matches_edge = (server->cm_edge == 0 && at_right) || (server->cm_edge == 1 && at_left);
            if (server->cm_enabled && server->cm_phone_connected && matches_edge) {
                uint64_t now_push = cm_now_ms();
                if (now_push - server->cm_last_push_ms > 350ULL) {
                    server->cm_edge_accum = 0.0;
                }
                server->cm_last_push_ms = now_push;
                server->cm_edge_accum += fabs(event->delta_x);
                double thresh = server->cm_edge_resistance;
                if (server->cm_edge_accum >= thresh) {
                    cm_enter(server, ly);
                    return;
                }
            } else {
                server->cm_edge_accum = 0.0;
            }
        } else {
            server->cm_edge_accum = 0.0;
        }
    } else {
        server->cm_edge_accum = 0.0;
    }

    if (server->lockscreen && lockscreen_is_active(server->lockscreen)) {
        lockscreen_handle_pointer_motion(server->lockscreen, lx, ly);
        wlr_seat_pointer_clear_focus(server->seat);
        server_set_pointer_constraint(server, NULL);
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
        return;
    }

    if (server->screenshot && screenshot_handle_motion(server->screenshot, lx, ly)) {
        return;
    }

    if (server->cursor_mode == CURSOR_MOVE && server->grabbed_view) {
        int target_x = (int)(lx - server->grab_x);
        int target_y = (int)(ly - server->grab_y);
        if (target_y < TOPBAR_HEIGHT) {
            target_y = TOPBAR_HEIGHT;
        }
        server->grabbed_view->x = target_x;
        server->grabbed_view->y = target_y;
        wlr_scene_node_set_position(&server->grabbed_view->scene_tree->node,
                                    server->grabbed_view->x, server->grabbed_view->y);
        view_update_workspace_clip(server->grabbed_view);
        if (server->dock) {
            dock_update_visibility(server->dock);
        }

        snap_action_t action = SNAP_NONE;
        int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
        if (ly <= TOPBAR_HEIGHT + 6 || (target_y <= TOPBAR_HEIGHT && (ly - server->grab_y) <= TOPBAR_HEIGHT)) {
            action = SNAP_MAXIMIZE;
        } else if (lx <= 4) {
            action = SNAP_LEFT;
        } else if (lx >= screen_w - 4) {
            action = SNAP_RIGHT;
        }
        update_snap_preview(server, action);

        schedule_all_outputs(server);
        return;
    }

    if (server->cursor_mode == CURSOR_RESIZE && server->grabbed_view) {
        aurade_view_t *view = server->grabbed_view;
        aurade_view_t *neighbor = server->grabbed_neighbor;
        double dx = lx - server->grab_x;
        double dy = ly - server->grab_y;

        if (neighbor && server->config.tiling_enabled && view->is_tiled && neighbor->is_tiled) {
            int gap = server->config.tiling_gap;
            if (server->resize_edges & WLR_EDGE_RIGHT) {
                int total_w = server->grab_geobox.width + server->grab_neighbor_geobox.width;
                int min_w = 200;
                int new_w1 = server->grab_geobox.width + (int)round(dx);
                if (new_w1 < min_w) new_w1 = min_w;
                if (new_w1 > total_w - min_w) new_w1 = total_w - min_w;
                int new_w2 = total_w - new_w1;
                int new_x2 = server->grab_geobox.x + new_w1 + gap;

                view->x = server->grab_geobox.x;
                view->width = new_w1;
                neighbor->x = new_x2;
                neighbor->width = new_w2;
                view->tile_split_ratio = (double)new_w1 / (double)(total_w > 0 ? total_w : 1);
            } else if (server->resize_edges & WLR_EDGE_LEFT) {
                int total_w = server->grab_geobox.width + server->grab_neighbor_geobox.width;
                int min_w = 200;
                int new_w2 = server->grab_neighbor_geobox.width + (int)round(dx);
                if (new_w2 < min_w) new_w2 = min_w;
                if (new_w2 > total_w - min_w) new_w2 = total_w - min_w;
                int new_w1 = total_w - new_w2;
                int new_x1 = server->grab_neighbor_geobox.x + new_w2 + gap;

                neighbor->x = server->grab_neighbor_geobox.x;
                neighbor->width = new_w2;
                view->x = new_x1;
                view->width = new_w1;
                neighbor->tile_split_ratio = (double)new_w2 / (double)(total_w > 0 ? total_w : 1);
            } else if (server->resize_edges & WLR_EDGE_BOTTOM) {
                int total_h = server->grab_geobox.height + server->grab_neighbor_geobox.height;
                int min_h = 160;
                int new_h1 = server->grab_geobox.height + (int)round(dy);
                if (new_h1 < min_h) new_h1 = min_h;
                if (new_h1 > total_h - min_h) new_h1 = total_h - min_h;
                int new_h2 = total_h - new_h1;
                int new_y2 = server->grab_geobox.y + new_h1 + gap;

                view->y = server->grab_geobox.y;
                view->height = new_h1;
                neighbor->y = new_y2;
                neighbor->height = new_h2;
                view->tile_split_ratio = (double)new_h1 / (double)(total_h > 0 ? total_h : 1);
            } else if (server->resize_edges & WLR_EDGE_TOP) {
                int total_h = server->grab_geobox.height + server->grab_neighbor_geobox.height;
                int min_h = 160;
                int new_h2 = server->grab_neighbor_geobox.height + (int)round(dy);
                if (new_h2 < min_h) new_h2 = min_h;
                if (new_h2 > total_h - min_h) new_h2 = total_h - min_h;
                int new_h1 = total_h - new_h2;
                int new_y1 = server->grab_neighbor_geobox.y + new_h2 + gap;

                neighbor->y = server->grab_neighbor_geobox.y;
                neighbor->height = new_h2;
                view->y = new_y1;
                view->height = new_h1;
                neighbor->tile_split_ratio = (double)new_h2 / (double)(total_h > 0 ? total_h : 1);
            }

            view->maximized = false;
            wlr_scene_node_set_position(&view->scene_tree->node, view->x, view->y);
            view_update_workspace_clip(view);
            if (view->xdg_toplevel && view->xdg_toplevel->base->initialized) {
                view->last_configure_ms = now_ms();
                wlr_xdg_toplevel_set_size(view->xdg_toplevel, view->width, view->height);
            } else if (view->xdg_toplevel) {
                view->pending_configure = true;
            } else if (view->xwayland_surface) {
                wlr_xwayland_surface_configure(view->xwayland_surface, view->x, view->y, view->width, view->height);
            }

            neighbor->maximized = false;
            wlr_scene_node_set_position(&neighbor->scene_tree->node, neighbor->x, neighbor->y);
            view_update_workspace_clip(neighbor);
            if (neighbor->xdg_toplevel && neighbor->xdg_toplevel->base->initialized) {
                neighbor->last_configure_ms = now_ms();
                wlr_xdg_toplevel_set_size(neighbor->xdg_toplevel, neighbor->width, neighbor->height);
            } else if (neighbor->xdg_toplevel) {
                neighbor->pending_configure = true;
            } else if (neighbor->xwayland_surface) {
                wlr_xwayland_surface_configure(neighbor->xwayland_surface, neighbor->x, neighbor->y, neighbor->width, neighbor->height);
            }

            schedule_all_outputs(server);
            wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr,
                                   resize_cursor_name(server->resize_edges));
            if (server->dock) dock_update_visibility(server->dock);
            return;
        }

        if (server->config.tiling_enabled && view->is_tiled) {
            // Tiled window with no adjacent neighbor on this edge cannot be resized outwards
            return;
        }

        int new_x = server->grab_geobox.x;
        int new_y = server->grab_geobox.y;
        int new_w = server->grab_geobox.width;
        int new_h = server->grab_geobox.height;

        if (server->resize_edges & WLR_EDGE_RIGHT) new_w += (int)round(dx);
        if (server->resize_edges & WLR_EDGE_BOTTOM) new_h += (int)round(dy);
        if (server->resize_edges & WLR_EDGE_LEFT) {
            new_w -= (int)round(dx);
            new_x += (int)round(dx);
        }
        if (server->resize_edges & WLR_EDGE_TOP) {
            new_h -= (int)round(dy);
            new_y += (int)round(dy);
            if (new_y < TOPBAR_HEIGHT) {
                new_h -= (TOPBAR_HEIGHT - new_y);
                new_y = TOPBAR_HEIGHT;
            }
        }

        if (new_w < 240) {
            if (server->resize_edges & WLR_EDGE_LEFT) {
                new_x = server->grab_geobox.x + server->grab_geobox.width - 240;
            }
            new_w = 240;
        }
        if (new_h < 180) {
            if (server->resize_edges & WLR_EDGE_TOP) {
                new_y = server->grab_geobox.y + server->grab_geobox.height - 180;
                if (new_y < TOPBAR_HEIGHT) new_y = TOPBAR_HEIGHT;
            }
            new_h = 180;
        }
        if (new_y < TOPBAR_HEIGHT) new_y = TOPBAR_HEIGHT;

        view->x = new_x;
        view->y = new_y;
        view->width = new_w;
        view->height = new_h;
        view->maximized = false;
        wlr_scene_node_set_position(&view->scene_tree->node, view->x, view->y);
        view_update_workspace_clip(view);
        schedule_all_outputs(server);
        if (view->xdg_toplevel && view->xdg_toplevel->base->initialized) {
            view->last_configure_ms = now_ms();
            wlr_xdg_toplevel_set_size(view->xdg_toplevel, new_w, new_h);
        } else if (view->xdg_toplevel) {
            view->pending_configure = true;
        } else if (view->xwayland_surface) {
            wlr_xwayland_surface_configure(view->xwayland_surface, view->x, view->y, new_w, new_h);
        }
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr,
                               resize_cursor_name(server->resize_edges));
        if (server->dock) dock_update_visibility(server->dock);
        return;
    }

    // Overlay layer-shell surfaces (e.g. aurade-screenshot) sit above all DE overlays.
    if (server_has_overlay_layer_surface(server)) {
        struct wlr_surface *ls_surf = NULL;
        double lsx = 0.0, lsy = 0.0;
        aurade_view_t *ls_view = server_view_at(server, lx, ly, &ls_surf, &lsx, &lsy);
        struct wlr_surface *ls_root = ls_surf ? wlr_surface_get_root_surface(ls_surf) : NULL;
        if (!ls_view && ls_surf && ls_root && wlr_layer_surface_v1_try_from_wlr_surface(ls_root)) {
            if (server->seat->pointer_state.focused_surface != ls_surf) {
                wlr_seat_pointer_notify_enter(server->seat, ls_surf, lsx, lsy);
            }
            wlr_seat_pointer_notify_motion(server->seat, event->time_msec, lsx, lsy);
            wlr_seat_pointer_notify_frame(server->seat);
            drag_icons_update_position(server);
            return;
        }
    }

    // Overlays capture the pointer while open.
    if (server->window_switcher && window_switcher_is_active(server->window_switcher)) {
        window_switcher_handle_motion(server->window_switcher, lx, ly);
        wlr_seat_pointer_clear_focus(server->seat);
        server_set_pointer_constraint(server, NULL);
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
        return;
    }
    if (server->mission_control && server->mission_control->active) {
        mission_control_handle_motion(server->mission_control, lx, ly);
        wlr_seat_pointer_clear_focus(server->seat);
        server_set_pointer_constraint(server, NULL);
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr,
                               server->mission_control->is_dragging ? "grabbing" : "default");
        return;
    }
    if (server->launchpad && server->launchpad->active) {
        if (!server->launchpad->is_dragging && server->dock &&
            (dock_pointer_owns(server->dock, lx, ly) || server->dock->mouse_over_dock ||
             dock_context_menu_is_open(server->dock))) {
            dock_handle_motion(server->dock, lx, ly);
        }
        launchpad_handle_motion(server->launchpad, lx, ly);
        wlr_seat_pointer_clear_focus(server->seat);
        server_set_pointer_constraint(server, NULL);
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr,
                               server->launchpad->is_dragging ? "grabbing" : "default");
        return;
    }
    if (server->control_center && server->control_center->active) {
        static const char *last_cc_cursor = NULL;
        control_center_handle_motion(server->control_center, lx, ly);
        wlr_seat_pointer_clear_focus(server->seat);
        server_set_pointer_constraint(server, NULL);
        const char *cname = control_center_cursor(server->control_center, lx, ly);
        if (!last_cc_cursor || strcmp(last_cc_cursor, cname) != 0) {
            wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, cname);
            last_cc_cursor = cname;
        }
        return;
    }

    // Hover state for shell chrome (when overlays are not active).
    if (server->notifications) {
        if (notifications_handle_motion(server->notifications, lx, ly)) {
            wlr_seat_pointer_clear_focus(server->seat);
            server_set_pointer_constraint(server, NULL);
            wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
            return;
        }
    }
    if (server->music_pill && music_pill_is_expanded(server->music_pill)) {
        if (music_pill_overlay_owns(server->music_pill, lx, ly)) {
            music_pill_handle_overlay_motion(server->music_pill, lx, ly);
            wlr_seat_pointer_clear_focus(server->seat);
            server_set_pointer_constraint(server, NULL);
            wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
            return;
        }
    }
    if (server->topbar) topbar_handle_motion(server->topbar, lx, ly);
    if (server->dock) {
        dock_handle_motion(server->dock, lx, ly);
        if (server->dock->is_dragging) {
            wlr_seat_pointer_clear_focus(server->seat);
            server_set_pointer_constraint(server, NULL);
            return;
        }
    }

    // Dragging an item OUT of the floating clipboard menu into a window or desktop
    if (server->clipboard_menu && clipboard_menu_is_dragging(server->clipboard_menu)) {
        clipboard_menu_handle_motion(server->clipboard_menu, lx, ly);
        struct wlr_surface *dnd_surf = NULL;
        double dnd_sx = 0.0, dnd_sy = 0.0;
        server_view_at(server, lx, ly, &dnd_surf, &dnd_sx, &dnd_sy);
        clipboard_menu_update_dnd(server->clipboard_menu, lx, ly,
                                  dnd_surf, dnd_sx, dnd_sy, event->time_msec);
        wlr_seat_pointer_clear_focus(server->seat);
        server_set_pointer_constraint(server, NULL);
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "grabbing");
        return;
    }

    // Non-modal floating clipboard menu hover capture when cursor is inside panel (not during DnD)
    if (!server->seat->drag && server->clipboard_menu &&
        clipboard_menu_is_open(server->clipboard_menu) &&
        clipboard_menu_contains(server->clipboard_menu, lx, ly)) {
        clipboard_menu_handle_motion(server->clipboard_menu, lx, ly);
        wlr_seat_pointer_clear_focus(server->seat);
        server_set_pointer_constraint(server, NULL);
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
        return;
    }

    // Normal client surface focus & hit testing
    struct wlr_surface *surface = NULL;
    double sx, sy;
    aurade_view_t *view = server_view_at(server, lx, ly, &surface, &sx, &sy);

    // If a Wayland Drag-and-Drop session is active, route motion and enter/leave
    // across whichever surface is under the cursor, and update drag icon position.
    if (server->seat->drag) {
        if (server->clipboard_menu && clipboard_menu_is_open(server->clipboard_menu)) {
            if (clipboard_menu_contains(server->clipboard_menu, lx, ly)) {
                wlr_seat_pointer_clear_focus(server->seat);
                server_set_pointer_constraint(server, NULL);
                if (server->seat->drag->source) {
                    const char *mime = clipboard_menu_pick_drag_mime(server->seat->drag->source);
                    wlr_data_source_dnd_action(server->seat->drag->source,
                                               WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                    wlr_data_source_accept(server->seat->drag->source, 0, mime);
                }
                clipboard_menu_set_drag_hover(server->clipboard_menu, true);
                drag_icons_update_position(server);
                return;
            }
            clipboard_menu_set_drag_hover(server->clipboard_menu, false);
        }
        if (!surface) {
            wlr_seat_pointer_clear_focus(server->seat);
            server_set_pointer_constraint(server, NULL);
            if (server->seat->drag->source) {
                wlr_data_source_dnd_action(server->seat->drag->source,
                                           WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                wlr_data_source_accept(server->seat->drag->source, 0, "text/uri-list");
            }
        } else {
            if (server->seat->pointer_state.focused_surface != surface) {
                wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
            }
            wlr_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
        }
        drag_icons_update_position(server);
        return;
    }

    // If mouse buttons are held down on a client surface (e.g. text selection or client drag),
    // maintain implicit pointer grab on that surface so dragging past window edges doesn't
    // lose focus or abort selection.
    if (server->pointer_buttons_forwarded != 0 &&
        server->seat->pointer_state.focused_surface != NULL) {
        if (surface == server->seat->pointer_state.focused_surface) {
            wlr_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
        } else {
            if (server->focused_view) {
                sx = lx - server->focused_view->x;
                sy = ly - server->focused_view->y;
            }
            wlr_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
        }
        drag_icons_update_position(server);
        return;
    }

    struct wlr_xdg_surface *xdg_surf = surface
        ? wlr_xdg_surface_try_from_wlr_surface(surface) : NULL;
    bool over_popup = xdg_surf && xdg_surf->role == WLR_XDG_SURFACE_ROLE_POPUP;

    // Check resize handles around window edges (unless hovering a popup menu)
    if (!over_popup) {
        uint32_t resize_edges = 0;
        aurade_view_t *resize_view = server_view_resize_at(server, lx, ly, view, &resize_edges);
        if (resize_view && resize_edges != 0) {
            wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr,
                                   resize_cursor_name(resize_edges));
            wlr_seat_pointer_clear_focus(server->seat);
            server_set_pointer_constraint(server, NULL);
            drag_icons_update_position(server);
            return;
        }
    }

    if (server->desktop_icons &&
        (desktop_icons_context_menu_open(server->desktop_icons) ||
         desktop_icons_is_dragging(server->desktop_icons))) {
        desktop_icons_handle_motion(server->desktop_icons, lx, ly);
        if (desktop_icons_is_dragging(server->desktop_icons)) {
            desktop_icons_update_dnd(server->desktop_icons, lx, ly, surface, sx, sy, event->time_msec);
        }
        drag_icons_update_position(server);
        return;
    }

    if (server->widgets && widgets_is_dragging(server->widgets)) {
        widgets_handle_motion(server->widgets, lx, ly);
        return;
    }

    if (!surface) {
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
        wlr_seat_pointer_clear_focus(server->seat);
        server_set_pointer_constraint(server, NULL);
        if (server->widgets) {
            widgets_handle_motion(server->widgets, lx, ly);
        }
        if (server->desktop_icons) {
            desktop_icons_handle_motion(server->desktop_icons, lx, ly);
        }
        (void)view;
    } else {
        if (server->seat->pointer_state.focused_surface != surface) {
            wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
        }
        struct wlr_pointer_constraint_v1 *constraint =
            get_constraint_for_surface(server, surface);
        server_set_pointer_constraint(server, constraint);
        if (server->active_constraint &&
            server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
            drag_icons_update_position(server);
            return;
        }
        wlr_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
    }
    drag_icons_update_position(server);
}

static void cursor_motion_absolute(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, cursor_motion_absolute);
    struct wlr_pointer_motion_absolute_event *event = data;
    if (server->active_constraint &&
        server->active_constraint->type == WLR_POINTER_CONSTRAINT_V1_LOCKED) {
        return;
    }
    wlr_cursor_warp_absolute(server->cursor, &event->pointer->base, event->x, event->y);
    struct wlr_pointer_motion_event fake_event = {
        .pointer = event->pointer,
        .time_msec = event->time_msec,
        .delta_x = 0,
        .delta_y = 0,
        .unaccel_dx = 0,
        .unaccel_dy = 0,
    };
    cursor_motion(&server->cursor_motion, &fake_event);
    drag_icons_update_position(server);
}

// Animate the current overlay back to closed. Used by Escape, outside clicks,
// and by the opposite/toggle gesture while an overlay is already open.
static void gesture_spring_close(aurade_server_t *server) {
    if (server->gesture_mode == GESTURE_MODE_IDLE) {
        if (server->mission_control && server->mission_control->active) {
            mission_control_end(server->mission_control, false);
            schedule_all_outputs(server);
        }
        if (server->launchpad && server->launchpad->active) {
            server->gesture_mode = GESTURE_MODE_LAUNCHPAD;
            server->gesture_progress = server->launchpad->progress > 0.01 ? server->launchpad->progress : 1.0;
        } else {
            return;
        }
    }
    if (server->gesture_animating) {
        if (server->gesture_spring.target_pos != 0.0) {
            spring_simulation_start(&server->gesture_spring, &server->config.spring,
                                    server->gesture_progress, 0.0, 0.0);
            server->gesture_is_closing = true;
            schedule_all_outputs(server);
        }
        return;
    }
    if (server->gesture_mode == GESTURE_MODE_WORKSPACE_CAROUSEL) return;

    double cur_p = server->gesture_progress;
    server->gesture_is_closing = true;
    spring_simulation_start(&server->gesture_spring, &server->config.spring,
                            cur_p > 0.01 ? cur_p : 1.0, 0.0, 0.0);
    server->gesture_animating = true;
    server->gesture_in_progress = false;
    schedule_all_outputs(server);
}

static void close_overlay(aurade_server_t *server) {
    if (server->window_switcher && window_switcher_is_active(server->window_switcher)) {
        window_switcher_cancel(server->window_switcher);
    }
    if (server->dock && dock_context_menu_is_open(server->dock)) {
        dock_close_context_menu(server->dock);
    }
    gesture_spring_close(server);
}

static void server_toggle_overlay_mode(aurade_server_t *server, gesture_mode_t mode) {
    if (!server) return;
    if (server->gesture_mode == mode ||
        (mode == GESTURE_MODE_MISSION_CONTROL && server->mission_control && server->mission_control->active) ||
        (mode == GESTURE_MODE_LAUNCHPAD && server->launchpad && server->launchpad->active) ||
        (mode == GESTURE_MODE_CONTROL_CENTER && server->control_center && server->control_center->active)) {
        close_overlay(server);
        return;
    }
    if (server->gesture_mode != GESTURE_MODE_IDLE) {
        close_overlay(server);
    }
    server->gesture_mode = mode;
    server->gesture_progress = 0.0;
    server->gesture_is_closing = false;
    server->gesture_in_progress = false;
    if (mode == GESTURE_MODE_MISSION_CONTROL && server->mission_control) {
        mission_control_begin(server->mission_control);
    } else if (mode == GESTURE_MODE_LAUNCHPAD && server->launchpad) {
        launchpad_begin(server->launchpad);
    } else if (mode == GESTURE_MODE_CONTROL_CENTER && server->control_center) {
        control_center_begin(server->control_center);
    }
    spring_simulation_start(&server->gesture_spring, &server->config.spring, 0.0, 1.0, 0.0);
    server->gesture_animating = true;
    schedule_all_outputs(server);
}

void server_close_overlay(aurade_server_t *server) {
    if (!server) return;
    close_overlay(server);
}

static void server_lock_screen_internal(aurade_server_t *server, bool immediate) {
    if (!server || !server->lockscreen) return;
    if (lockscreen_is_active(server->lockscreen)) return;

    server_dismiss_popups(server);
    if (server->topbar) topbar_close_power_menu(server->topbar);
    if (server->clipboard_menu) clipboard_menu_close(server->clipboard_menu);
    if (server->dock && dock_context_menu_is_open(server->dock)) {
        dock_close_context_menu(server->dock);
    }
    close_overlay(server);

    server_set_pointer_constraint(server, NULL);
    wlr_seat_pointer_clear_focus(server->seat);
    wlr_seat_keyboard_clear_focus(server->seat);

    if (immediate) {
        lockscreen_show_immediate(server->lockscreen);
    } else {
        lockscreen_show(server->lockscreen);
    }
    schedule_all_outputs(server);
}

void server_lock_screen(aurade_server_t *server) {
    server_lock_screen_internal(server, false);
}

void server_lock_screen_immediate(aurade_server_t *server) {
    server_lock_screen_internal(server, true);
}

void server_unlock_screen(aurade_server_t *server) {
    if (!server || !server->lockscreen) return;
    lockscreen_unlock(server->lockscreen);
    if (server->focused_view) {
        view_focus(server->focused_view);
    }
    schedule_all_outputs(server);
}

static void unfocus_view(aurade_server_t *server) {
    view_unfocus(server);
}

static inline uint32_t pointer_button_bit(uint32_t button) {
    if (button >= BTN_MOUSE && button < BTN_MOUSE + 32) {
        return (uint32_t)1 << (button - BTN_MOUSE);
    }
    return (uint32_t)1 << 31;
}

static void cursor_button(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, cursor_button);
    struct wlr_pointer_button_event *event = data;
    server_note_activity(server);

    double lx = server->cursor->x;
    double ly = server->cursor->y;

    bool pressed = event->state == WL_POINTER_BUTTON_STATE_PRESSED;
    bool left = event->button == BTN_LEFT;
    uint32_t button_bit = pointer_button_bit(event->button);

    if (server->cm_active) {
        int btn = -1;
        if (event->button == BTN_LEFT) btn = 0;
        else if (event->button == BTN_RIGHT) btn = 1;
        else if (event->button == BTN_MIDDLE) btn = 2;
        if (btn >= 0) {
            cm_send(server, "B %d %d %.4f %.4f", btn, pressed ? 1 : 0,
                    server->cm_phone_x, server->cm_phone_y);
        }
        return;
    }

    if (server->lockscreen && lockscreen_is_active(server->lockscreen)) {
        lockscreen_handle_button(server->lockscreen, lx, ly, event->button, pressed);
        wlr_seat_pointer_clear_focus(server->seat);
        return;
    }

    if (server->screenshot &&
        screenshot_handle_button(server->screenshot, lx, ly, event->button, pressed)) {
        if (pressed) server_dismiss_popups(server);
        return;
    }

    if (server->desktop_icons && desktop_icons_context_menu_open(server->desktop_icons)) {
        desktop_icons_handle_button(server->desktop_icons, lx, ly, event->button, pressed);
        return;
    }

    if (!pressed && server->widgets && widgets_is_dragging(server->widgets)) {
        if (widgets_handle_button(server->widgets, lx, ly, event->button, pressed)) {
            return;
        }
    }

    if (!pressed && server->clipboard_menu && clipboard_menu_is_dragging(server->clipboard_menu)) {
        struct wlr_surface *drop_surf = NULL;
        double sx = 0.0, sy = 0.0;
        server_view_at(server, lx, ly, &drop_surf, &sx, &sy);
        clipboard_menu_handle_release(server->clipboard_menu, lx, ly, drop_surf, sx, sy);
        return;
    }

    if (!pressed && server->desktop_icons && desktop_icons_is_dragging(server->desktop_icons)) {
        struct wlr_surface *drop_surf = NULL;
        double sx = 0.0, sy = 0.0;
        server_view_at(server, lx, ly, &drop_surf, &sx, &sy);
        if (drop_surf) {
            desktop_icons_drop_on_surface(server->desktop_icons, drop_surf, sx, sy);
        } else {
            desktop_icons_handle_button(server->desktop_icons, lx, ly, event->button, pressed);
        }
        return;
    }

    if (server->ext &&
        ext_manager_handle_button(server->ext, lx, ly, event->button, pressed)) {
        return;
    }

    if (!pressed) {
        // Only the button that started a compositor grab can end it. Releasing
        // the right button while dragging with the left button, for example,
        // must not cancel the resize.
        if (server->grab_button == event->button ||
            (server->grab_button == 0 && server->cursor_mode != CURSOR_PASSTHROUGH)) {
            if (server->cursor_mode == CURSOR_MOVE && server->grabbed_view) {
                aurade_view_t *v = server->grabbed_view;
                snap_action_t snap = server->snap_action;
                if (snap == SNAP_NONE && (ly <= TOPBAR_HEIGHT + 6 || v->y <= TOPBAR_HEIGHT)) {
                    snap = SNAP_MAXIMIZE;
                }
                update_snap_preview(server, SNAP_NONE);

                server->cursor_mode = CURSOR_PASSTHROUGH;
                server->grabbed_view = NULL;
                server->grab_button = 0;

                if (snap == SNAP_MAXIMIZE) {
                    if (!v->maximized) {
                        view_toggle_maximize(v);
                    }
                } else if (server->config.tiling_enabled && view_should_tile(v)) {
                    aurade_view_t *other;
                    wl_list_for_each(other, &server->views, link) {
                        if (other != v && other->workspace == v->workspace && view_should_tile(other)) {
                            if (lx >= other->x && lx <= other->x + other->width &&
                                ly >= other->y && ly <= other->y + other->height) {
                                uint64_t tmp_order = v->tile_order ? v->tile_order : v->id;
                                uint64_t other_order = other->tile_order ? other->tile_order : other->id;
                                v->tile_order = other_order;
                                other->tile_order = tmp_order;
                                break;
                            }
                        }
                    }
                    workspace_relayout_tiling(server, v->workspace);
                } else if (snap == SNAP_LEFT) {
                    view_tile(v, true);
                } else if (snap == SNAP_RIGHT) {
                    view_tile(v, false);
                }

                if (server->dock) dock_update_visibility(server->dock);
                schedule_all_outputs(server);
                return;
            }

            if (server->cursor_mode == CURSOR_RESIZE && server->grabbed_view) {
                aurade_view_t *rv = server->grabbed_view;
                int ws = rv->workspace;
                bool was_tiled = server->config.tiling_enabled && rv->is_tiled;
                if (rv->xdg_toplevel) {
                    wlr_xdg_toplevel_set_resizing(rv->xdg_toplevel, false);
                    wlr_xdg_toplevel_set_size(rv->xdg_toplevel, rv->width, rv->height);
                } else if (rv->xwayland_surface) {
                    wlr_xwayland_surface_configure(rv->xwayland_surface,
                                                  rv->x, rv->y, rv->width, rv->height);
                }
                if (server->grabbed_neighbor) {
                    aurade_view_t *nv = server->grabbed_neighbor;
                    if (nv->xdg_toplevel) {
                        wlr_xdg_toplevel_set_resizing(nv->xdg_toplevel, false);
                        wlr_xdg_toplevel_set_size(nv->xdg_toplevel, nv->width, nv->height);
                    } else if (nv->xwayland_surface) {
                        wlr_xwayland_surface_configure(nv->xwayland_surface,
                                                      nv->x, nv->y, nv->width, nv->height);
                    }
                    server->grabbed_neighbor = NULL;
                }
                server->cursor_mode = CURSOR_PASSTHROUGH;
                server->grabbed_view = NULL;
                server->grab_button = 0;
                if (was_tiled) {
                    workspace_relayout_tiling(server, ws);
                }
            }
            update_snap_preview(server, SNAP_NONE);
            server->cursor_mode = CURSOR_PASSTHROUGH;
            server->grabbed_view = NULL;
            server->grab_button = 0;
            if (server->views.next && server->views.prev) {
                aurade_view_t *v_it;
                wl_list_for_each(v_it, &server->views, link) {
                    if (v_it->workspace == server->current_workspace && !v_it->minimized) {
                        view_update_blur(v_it);
                    }
                }
            }
            if (server->dock) dock_update_visibility(server->dock);
        }

        // A press delivered to a client gets its matching release; a press
        // consumed by shell chrome does not.
        bool forwarded = (server->pointer_buttons_forwarded & button_bit) != 0;
        server->pointer_buttons_forwarded &= ~button_bit;

        if (forwarded && server_has_overlay_layer_surface(server)) {
            wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                           event->button, event->state);
            wlr_seat_pointer_notify_frame(server->seat);
            return;
        }

        if (left && server->launchpad && server->launchpad->active) {
            if (server->launchpad->is_dragging && server->launchpad->dragged_app) {
                if (server->dock && server->launchpad->drag_over_dock &&
                    dock_contains_point(server->dock, lx, ly)) {
                    desktop_app_t *dapp = server->launchpad->dragged_app;
                    dock_pin_app_at(server->dock, dapp->name, dapp->exec, dapp->icon_name, dapp->icon_surface, -1);
                    if (server->launchpad->drag_from_folder && server->launchpad->open_folder) {
                        int s_idx = server->launchpad->drag_source_idx;
                        for (int k = s_idx; k < server->launchpad->open_folder->app_count - 1; k++) {
                            server->launchpad->open_folder->apps[k] = server->launchpad->open_folder->apps[k + 1];
                        }
                        server->launchpad->open_folder->app_count--;
                    }
                    launchpad_cancel_drag(server->launchpad);
                    launchpad_refresh(server->launchpad);
                    return;
                }
            }
            int res = launchpad_handle_release(server->launchpad, lx, ly);
            if (res == 2) {
                close_overlay(server);
                return;
            } else if (res == 1) {
                return;
            }
        }

        if (left && server->mission_control && server->mission_control->active) {
            mission_control_handle_release(server->mission_control, lx, ly);
            schedule_all_outputs(server);
            return;
        }

        // Control Center sliders commit their final value on release.
        if (left && server->control_center && server->control_center->active) {
            control_center_handle_release(server->control_center, lx, ly);
            return;
        }

        // Dock drag-to-reorder or icon activation commits on release.
        if (left && server->dock) {
            if (dock_handle_release(server->dock, lx, ly)) {
                return;
            }
        }

        if (forwarded || server->seat->drag) {
            if (server->seat->drag && server->seat->drag->source) {
                if (server->clipboard_menu &&
                    clipboard_menu_is_open(server->clipboard_menu) &&
                    clipboard_menu_contains(server->clipboard_menu, lx, ly)) {
                    wlr_data_source_dnd_action(server->seat->drag->source,
                                               WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                    clipboard_menu_receive_data_source(server->clipboard_menu,
                                                       server->seat->drag->source);
                    clipboard_menu_set_drag_hover(server->clipboard_menu, false);
                } else if (server->desktop_icons) {
                    struct wlr_surface *drop_surf = NULL;
                    double sx = 0.0, sy = 0.0;
                    server_view_at(server, lx, ly, &drop_surf, &sx, &sy);
                    if (!drop_surf) {
                        wlr_data_source_dnd_action(server->seat->drag->source,
                                                   WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                        desktop_icons_receive_external_drop(server->desktop_icons,
                                                            server->seat->drag->source, lx, ly);
                    }
                }
            }
            wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                           event->button, event->state);
            wlr_seat_pointer_notify_frame(server->seat);
        }
        return;
    }

    // Music pill expanded dynamic island consumes clicks
    if (server->music_pill && music_pill_is_expanded(server->music_pill)) {
        if (music_pill_overlay_owns(server->music_pill, lx, ly)) {
            if (left) {
                music_pill_handle_overlay_click(server->music_pill, lx, ly);
            }
            server_dismiss_popups(server);
            wlr_seat_pointer_clear_focus(server->seat);
            return;
        } else if (left) {
            music_pill_collapse(server->music_pill);
        }
    }

    // Notifications popups & Notification Center consume clicks first.
    if (server->notifications && notifications_pointer_owns(server->notifications, lx, ly)) {
        if (left) {
            notifications_handle_click(server->notifications, lx, ly);
        }
        server_dismiss_popups(server);
        wlr_seat_pointer_clear_focus(server->seat);
        return;
    }

    if (server->notifications && notifications_nc_is_open(server->notifications)) {
        bool on_clock = (server->topbar && topbar_contains_y(server->topbar, ly) &&
                         server->topbar->clock_w > 0 &&
                         lx >= server->topbar->clock_x &&
                         lx <= server->topbar->clock_x + server->topbar->clock_w);
        if (!on_clock) {
            notifications_nc_close(server->notifications);
        }
    }

    // Dock context menu consumes clicks while open.
    if (server->dock && dock_context_menu_is_open(server->dock)) {
        if (left) {
            if (dock_handle_context_menu_click(server->dock, lx, ly)) {
                server_dismiss_popups(server);
                wlr_seat_pointer_clear_focus(server->seat);
                return;
            }
        }
        dock_close_context_menu(server->dock);
    }

    // Pressed — the system menu is modal and consumes the click. A secondary
    // click dismisses it without activating a row.
    if (server->topbar && topbar_power_menu_is_open(server->topbar)) {
        if (left) {
            topbar_handle_power_menu_click(server->topbar, lx, ly);
        } else {
            topbar_close_power_menu(server->topbar);
        }
        server_dismiss_popups(server);
        wlr_seat_pointer_clear_focus(server->seat);
        return;
    }

    // Overlay layer-shell surfaces (e.g. aurade-screenshot) sit above Launchpad/Dock/Topbar.
    if (server_has_overlay_layer_surface(server)) {
        struct wlr_surface *ls_surf = NULL;
        double lsx = 0.0, lsy = 0.0;
        aurade_view_t *ls_view = server_view_at(server, lx, ly, &ls_surf, &lsx, &lsy);
        if (!ls_view && ls_surf) {
            struct wlr_surface *ls_root = wlr_surface_get_root_surface(ls_surf);
            struct wlr_layer_surface_v1 *layer_surf =
                ls_root ? wlr_layer_surface_v1_try_from_wlr_surface(ls_root) : NULL;
            if (layer_surf) {
                if (layer_surf->current.keyboard_interactive !=
                    ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
                    layer_surface_focus_keyboard(server, layer_surf);
                }
                if (server->seat->pointer_state.focused_surface != ls_surf) {
                    wlr_seat_pointer_notify_enter(server->seat, ls_surf, lsx, lsy);
                }
                wlr_seat_pointer_notify_motion(server->seat, event->time_msec, lsx, lsy);
                wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                               event->button, event->state);
                wlr_seat_pointer_notify_frame(server->seat);
                server->pointer_buttons_forwarded |= button_bit;
                return;
            }
        }
    }

    // Pressed — overlays first. Left click operates the overlay; any other
    // button dismisses it instead of toggling a control by accident.
    if (server->window_switcher && window_switcher_is_active(server->window_switcher)) {
        if (left) {
            window_switcher_handle_click(server->window_switcher, lx, ly);
        } else {
            window_switcher_cancel(server->window_switcher);
        }
        server_dismiss_popups(server);
        wlr_seat_pointer_clear_focus(server->seat);
        return;
    }
    if (server->launchpad && server->launchpad->active) {
        if (server->dock && dock_pointer_owns(server->dock, lx, ly)) {
            if (left) {
                if (dock_handle_press(server->dock, lx, ly)) {
                    dock_handle_release(server->dock, lx, ly);
                    close_overlay(server);
                }
            } else {
                dock_handle_context_click(server->dock, lx, ly);
            }
            server_dismiss_popups(server);
            wlr_seat_pointer_clear_focus(server->seat);
            return;
        }

        if (left) {
            if (!launchpad_handle_press(server->launchpad, lx, ly)) close_overlay(server);
        } else {
            if (!launchpad_handle_context_click(server->launchpad, lx, ly)) close_overlay(server);
        }
        server_dismiss_popups(server);
        wlr_seat_pointer_clear_focus(server->seat);
        return;
    }
    if (server->mission_control && server->mission_control->active) {
        if (left) {
            if (!mission_control_handle_press(server->mission_control, lx, ly)) {
                close_overlay(server);
            }
            schedule_all_outputs(server);
        } else {
            close_overlay(server);
        }
        server_dismiss_popups(server);
        wlr_seat_pointer_clear_focus(server->seat);
        return;
    }
    if (server->control_center && server->control_center->active) {
        if (left) {
            if (!control_center_handle_click(server->control_center, lx, ly)) close_overlay(server);
        } else {
            close_overlay(server);
        }
        server_dismiss_popups(server);
        wlr_seat_pointer_clear_focus(server->seat);
        return;
    }

    // Floating clipboard / drop-shelf menu: clicks inside operate it;
    // clicks outside drop its keyboard focus but keep it open so users can
    // drag files/text from windows or desktop directly into it.
    if (server->clipboard_menu && clipboard_menu_is_open(server->clipboard_menu)) {
        if (clipboard_menu_contains(server->clipboard_menu, lx, ly)) {
            if (left) {
                clipboard_menu_handle_press(server->clipboard_menu, lx, ly);
            }
            server_dismiss_popups(server);
            wlr_seat_pointer_clear_focus(server->seat);
            return;
        }
        clipboard_menu_set_kb_focused(server->clipboard_menu, false);
    }

    // The menu bar only responds to primary clicks. When merged with the dock,
    // clicks that don't hit a topbar widget fall through to the dock icons.
    if (server->topbar && topbar_contains_y(server->topbar, ly)) {
        bool merged = topbar_is_merged(server->topbar);
        bool hit_tb = left ? topbar_handle_click(server->topbar, lx, ly) : false;
        if (!merged || hit_tb) {
            server_dismiss_popups(server);
            wlr_seat_pointer_clear_focus(server->seat);
            return;
        }
    }

    // Dock icons activate on press/drag and right-click opens the context menu.
    if (server->dock) {
        if (left) {
            if (dock_handle_press(server->dock, lx, ly)) {
                server_dismiss_popups(server);
                wlr_seat_pointer_clear_focus(server->seat);
                return;
            }
        } else {
            if (dock_handle_context_click(server->dock, lx, ly)) {
                server_dismiss_popups(server);
                wlr_seat_pointer_clear_focus(server->seat);
                return;
            }
            dock_handle_motion(server->dock, lx, ly);
            if (dock_pointer_owns(server->dock, lx, ly)) {
                server_dismiss_popups(server);
                wlr_seat_pointer_clear_focus(server->seat);
                return;
            }
        }
    }

    // Window click & resize hit test
    struct wlr_surface *surface = NULL;
    double sx, sy;
    aurade_view_t *view = server_view_at(server, lx, ly, &surface, &sx, &sy);

    struct wlr_xdg_surface *xdg_surf = surface
        ? wlr_xdg_surface_try_from_wlr_surface(surface) : NULL;
    bool over_popup = xdg_surf && xdg_surf->role == WLR_XDG_SURFACE_ROLE_POPUP;

    if (left && !over_popup) {
        uint32_t resize_edges = 0;
        aurade_view_t *resize_view = server_view_resize_at(server, lx, ly, view, &resize_edges);
        if (resize_view && resize_edges != 0) {
            server_start_resize(server, resize_view, resize_edges, lx, ly);
            server->grab_button = event->button;
            return;
        }
    }

    if (view) {
        if (view->anim_type != VIEW_ANIM_NONE) {
            view_anim_settle(view);
        }
        // Super + drag moves a window from anywhere in its surface: there is
        // no compositor-drawn titlebar to grab any more.
        if (left && !over_popup && super_is_held(server)) {
            view_focus(view);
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
            server->grab_button = event->button;
            server->grab_x = lx - view->x;
            server->grab_y = ly - view->y;
            wlr_seat_pointer_clear_focus(server->seat);
            return;
        }

        view_focus(view);

        // Client content: make sure the seat's pointer focus is actually on
        // the surface under the cursor before delivering the press. Taps can
        // arrive without a preceding motion event, otherwise the click goes to
        // a stale surface (or nowhere at all).
        if (surface) {
            if (server->seat->pointer_state.focused_surface != surface) {
                wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
            }
            struct wlr_pointer_constraint_v1 *constraint =
                get_constraint_for_surface(server, surface);
            server_set_pointer_constraint(server, constraint);
            wlr_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
            wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                           event->button, event->state);
            wlr_seat_pointer_notify_frame(server->seat);
            server->pointer_buttons_forwarded |= button_bit;
        }
        return;
    }

    if (surface) {
        struct wlr_surface *root_surf = wlr_surface_get_root_surface(surface);
        struct wlr_layer_surface_v1 *layer_surf =
            root_surf ? wlr_layer_surface_v1_try_from_wlr_surface(root_surf) : NULL;
        if (layer_surf) {
            if (layer_surf->current.keyboard_interactive !=
                ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
                layer_surface_focus_keyboard(server, layer_surf);
            }
            if (server->seat->pointer_state.focused_surface != surface) {
                wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
            }
            wlr_seat_pointer_notify_motion(server->seat, event->time_msec, sx, sy);
            wlr_seat_pointer_notify_button(server->seat, event->time_msec,
                                           event->button, event->state);
            wlr_seat_pointer_notify_frame(server->seat);
            server->pointer_buttons_forwarded |= button_bit;
            return;
        }
    }

    // Clicking the desktop deselects the foreground window, like Finder.
    server_dismiss_popups(server);
    unfocus_view(server);
    wlr_seat_pointer_clear_focus(server->seat);
    server_set_pointer_constraint(server, NULL);
    if (server->widgets &&
        widgets_handle_button(server->widgets, lx, ly, event->button, pressed)) {
        return;
    }
    if (server->desktop_icons) {
        desktop_icons_handle_button(server->desktop_icons, lx, ly, event->button, pressed);
    }
}

aurade_view_t *server_view_at(aurade_server_t *server, double lx, double ly,
                              struct wlr_surface **surface, double *sx, double *sy) {
    bool drag_was_enabled = false;
    if (server->drag_tree) {
        drag_was_enabled = server->drag_tree->node.enabled;
        if (drag_was_enabled) wlr_scene_node_set_enabled(&server->drag_tree->node, false);
    }
    struct wlr_scene_node *node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
    if (server->drag_tree && drag_was_enabled) {
        wlr_scene_node_set_enabled(&server->drag_tree->node, true);
    }

    // The dock and notifications render into oversized transparent buffers.
    // A hit on empty transparent space must not eat clicks meant for windows
    // or popups underneath (which would trigger desktop-click unfocus/dismiss).
    if (node && server->notifications && server->notifications->scene_buffer &&
        node == &server->notifications->scene_buffer->node &&
        !notifications_pointer_owns(server->notifications, lx, ly)) {
        wlr_scene_node_set_enabled(node, false);
        node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
        wlr_scene_node_set_enabled(&server->notifications->scene_buffer->node,
                                   server->notifications->count > 0);
    }

    if (node && server->dock && server->dock->scene_buffer &&
        node == &server->dock->scene_buffer->node &&
        !dock_pointer_owns(server->dock, lx, ly)) {
        wlr_scene_node_set_enabled(node, false);
        node = wlr_scene_node_at(&server->scene->tree.node, lx, ly, sx, sy);
        dock_apply_slide(server->dock);   // restores the real enabled state
    }

    if (!node || node->type != WLR_SCENE_NODE_BUFFER) return NULL;

    struct wlr_scene_buffer *scene_buffer = wlr_scene_buffer_from_node(node);
    struct wlr_scene_surface *scene_surface = wlr_scene_surface_try_from_buffer(scene_buffer);
    if (scene_surface) {
        *surface = scene_surface->surface;
    }

    // Traverse up to find view
    struct wlr_scene_tree *tree = node->parent;
    while (tree && tree->node.parent != &server->scene->tree) {
        // Client popups live in their own topmost layer, outside the window
        // tree, and carry their owning view on the container node.
        if (tree->node.data) return tree->node.data;
        aurade_view_t *view;
        wl_list_for_each(view, &server->views, link) {
            if (view->scene_tree == tree) {
                if (view->minimized || view->anim_type == VIEW_ANIM_MINIMIZE ||
                    view->anim_type == VIEW_ANIM_CLOSE) return NULL;
                return view;
            }
        }
        tree = tree->node.parent;
    }
    return NULL;
}

static bool view_prefers_discrete_wheel(aurade_view_t *view) {
    if (!view) return false;
    if (view->xwayland_surface) return true;
    const char *app_id = view_get_app_id(view);
    const char *title = view_get_title(view);
    const char *fields[2] = { app_id, title };
    for (int i = 0; i < 2; i++) {
        const char *s = fields[i];
        if (!s || !*s) continue;
        if (strcasestr(s, "minecraft") || strcasestr(s, "lwjgl") ||
            strcasestr(s, "glfw") || strcasestr(s, "steam_app_")) {
            return true;
        }
    }
    return false;
}

static void cursor_axis(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, cursor_axis);
    struct wlr_pointer_axis_event *event = data;
    server_note_activity(server);

    double delta = event->delta;
    int32_t delta_discrete = event->delta_discrete;

    // libinput defaults to traditional scrolling. "Natural Direction" only
    // affects two-finger scrolling; touchpad gestures always follow the
    // physical direction of the fingers.
    bool is_wheel = (event->source == WL_POINTER_AXIS_SOURCE_WHEEL ||
                     event->source == WL_POINTER_AXIS_SOURCE_WHEEL_TILT);
    bool use_natural = is_wheel ? server->config.mouse_natural_scroll
                                : server->config.natural_scroll;
    if (use_natural) {
        delta = -delta;
        delta_discrete = -delta_discrete;
    }

    if (server->cm_active) {
        double dx = (event->orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL) ? delta : 0.0;
        double dy = (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) ? delta : 0.0;
        cm_send(server, "S %.2f %.2f %.4f %.4f", dx, dy,
                server->cm_phone_x, server->cm_phone_y);
        return;
    }

    if (server->screenshot && screenshot_is_active(server->screenshot)) {
        if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
            screenshot_handle_axis(server->screenshot, server->cursor->x, server->cursor->y, delta);
            schedule_all_outputs(server);
        }
        return;
    }

    if (server->mission_control && server->mission_control->active) {
        mission_control_handle_axis(server->mission_control, event->orientation, delta, delta_discrete);
        return;
    }

    if (server->launchpad && server->launchpad->active) {
        launchpad_handle_axis(server->launchpad, event->orientation, delta, delta_discrete);
        schedule_all_outputs(server);
        return;
    }

    if (server->clipboard_menu && clipboard_menu_is_open(server->clipboard_menu) &&
        clipboard_menu_contains(server->clipboard_menu, server->cursor->x, server->cursor->y)) {
        if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
            clipboard_menu_handle_scroll(server->clipboard_menu, delta);
        }
        return;
    }

    // Suppress horizontal scroll events while performing a 2-finger touchpad edge swipe
    if (event->source == WL_POINTER_AXIS_SOURCE_FINGER &&
        event->orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL &&
        server->gesture_engine &&
        (server->gesture_engine->nc_in_edge || server->gesture_engine->nc_two_finger_triggered)) {
        return;
    }

    if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL && server->notifications &&
        notifications_nc_pointer_owns(server->notifications, server->cursor->x, server->cursor->y)) {
        notifications_nc_handle_scroll(server->notifications, delta);
        return;
    }

    if (server->dock && dock_pointer_owns(server->dock, server->cursor->x, server->cursor->y)) {
        double dx = (event->orientation == WL_POINTER_AXIS_HORIZONTAL_SCROLL) ? delta : 0.0;
        double dy = (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) ? delta : 0.0;
        if (dock_handle_scroll(server->dock, dx, dy)) {
            return;
        }
    }

    if (event->source == WL_POINTER_AXIS_SOURCE_WHEEL && delta_discrete != 0 &&
        server->config.smooth_wheel_scroll && !server->active_constraint &&
        !view_prefers_discrete_wheel(server->focused_view)) {
        if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
            server->wheel_vel_y += delta * 7.5;
            if (server->wheel_vel_y > 3200.0) server->wheel_vel_y = 3200.0;
            if (server->wheel_vel_y < -3200.0) server->wheel_vel_y = -3200.0;
            server->wheel_scrolling_y = true;
        } else {
            server->wheel_vel_x += delta * 7.5;
            if (server->wheel_vel_x > 3200.0) server->wheel_vel_x = 3200.0;
            if (server->wheel_vel_x < -3200.0) server->wheel_vel_x = -3200.0;
            server->wheel_scrolling_x = true;
        }
        server->wheel_last_time_msec = event->time_msec;
        schedule_all_outputs(server);
        return;
    }

    // Touchpad/continuous input: cancel any residual wheel momentum and forward 1:1
    if (event->orientation == WL_POINTER_AXIS_VERTICAL_SCROLL) {
        server->wheel_vel_y = 0.0;
        server->wheel_scrolling_y = false;
    } else {
        server->wheel_vel_x = 0.0;
        server->wheel_scrolling_x = false;
    }

    wlr_seat_pointer_notify_axis(server->seat, event->time_msec, event->orientation,
                                 delta, delta_discrete, event->source,
                                 event->relative_direction);
}


static void cursor_frame(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_server_t *server = wl_container_of(listener, server, cursor_frame);
    if (!server->seat) return;
    // Flush the pointer events emitted for this input frame. Without this,
    // clients can keep a stale hover/button state, which makes taps feel
    // unreliable after the pointer has crossed shell chrome.
    wlr_seat_pointer_notify_frame(server->seat);
}

static void seat_request_cursor(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, request_cursor);
    struct wlr_seat_pointer_request_set_cursor_event *event = data;
    struct wlr_seat_client *focused = server->seat->pointer_state.focused_client;
    if ((focused && focused == event->seat_client) ||
        (server->seat->drag && server->seat->drag->seat_client == event->seat_client)) {
        if (!event->surface) {
            wlr_cursor_set_surface(server->cursor, NULL, 0, 0);
        } else {
            wlr_cursor_set_surface(server->cursor, event->surface, event->hotspot_x, event->hotspot_y);
        }
    }
}

static void seat_request_set_shape(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, request_set_shape);
    struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;
    struct wlr_seat_client *focused = server->seat->pointer_state.focused_client;
    if ((focused && focused == event->seat_client) ||
        (server->seat->drag && server->seat->drag->seat_client == event->seat_client)) {
        const char *name = wlr_cursor_shape_v1_name(event->shape);
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, name ? name : "default");
    }
}

static void seat_request_set_selection(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, request_set_selection);
    struct wlr_seat_request_set_selection_event *event = data;
    wlr_seat_set_selection(server->seat, event->source, event->serial);
}

static void seat_request_set_primary_selection(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, request_set_primary_selection);
    struct wlr_seat_request_set_primary_selection_event *event = data;
    wlr_seat_set_primary_selection(server->seat, event->source, event->serial);
}

static void seat_request_start_drag(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, request_start_drag);
    struct wlr_seat_request_start_drag_event *event = data;

    if (wlr_seat_validate_pointer_grab_serial(server->seat, event->origin, event->serial)) {
        wlr_seat_start_pointer_drag(server->seat, event->drag, event->serial);
        return;
    }

    struct wlr_touch_point *point = NULL;
    if (wlr_seat_validate_touch_grab_serial(server->seat, event->origin, event->serial, &point)) {
        wlr_seat_start_touch_drag(server->seat, event->drag, event->serial, point);
        return;
    }

    // Fallback: if a mouse button is currently forwarded/held, permit the drag
    if (server->pointer_buttons_forwarded != 0) {
        wlr_seat_start_pointer_drag(server->seat, event->drag, event->serial);
        return;
    }

    if (event->drag && event->drag->source) {
        wlr_data_source_destroy(event->drag->source);
    }
}

static void handle_drag_destroy(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, drag_destroy);
    (void)data;
    wl_list_remove(&server->drag_destroy.link);

    // Recheck surface under cursor so normal pointer focus is restored immediately
    struct wlr_surface *surface = NULL;
    double sx, sy;
    aurade_view_t *view = server_view_at(server, server->cursor->x, server->cursor->y, &surface, &sx, &sy);
    (void)view;
    if (surface) {
        wlr_seat_pointer_notify_enter(server->seat, surface, sx, sy);
    } else {
        wlr_seat_pointer_clear_focus(server->seat);
        wlr_cursor_set_xcursor(server->cursor, server->cursor_mgr, "default");
    }
}

static void seat_handle_start_drag(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, start_drag);
    struct wlr_drag *drag = data;
    if (!drag) return;

    server->drag_destroy.notify = handle_drag_destroy;
    wl_signal_add(&drag->events.destroy, &server->drag_destroy);

    if (drag->icon && server->drag_tree) {
        struct wlr_scene_tree *tree = wlr_scene_drag_icon_create(server->drag_tree, drag->icon);
        if (tree) {
            wlr_scene_node_set_position(&tree->node, (int)server->cursor->x, (int)server->cursor->y);
        }
    }
}

typedef struct aurade_layer_surface {
    struct wl_list link;
    aurade_server_t *server;
    struct wlr_layer_surface_v1 *layer_surface;
    struct wlr_scene_layer_surface_v1 *scene_layer;
    struct wl_listener map;
    struct wl_listener unmap;
    struct wl_listener commit;
    struct wl_listener destroy;
} aurade_layer_surface_t;

static struct wlr_scene_tree *layer_tree_for_layer(aurade_server_t *server,
                                                   enum zwlr_layer_shell_v1_layer layer) {
    if (!server) return NULL;
    if ((int)layer >= 0 && (int)layer < 4 && server->layer_trees[layer]) {
        return server->layer_trees[layer];
    }
    return server->layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY];
}

static void layer_surface_configure_bounds(aurade_layer_surface_t *ls) {
    if (!ls || !ls->server || !ls->layer_surface || !ls->scene_layer) return;
    aurade_server_t *server = ls->server;
    struct wlr_box full_area = {
        .x = 0,
        .y = 0,
        .width = server->screen_width > 0 ? server->screen_width : 1920,
        .height = server->screen_height > 0 ? server->screen_height : 1080,
    };
    if (ls->layer_surface->output && server->output_layout) {
        struct wlr_box box;
        wlr_output_layout_get_box(server->output_layout, ls->layer_surface->output, &box);
        if (box.width > 0 && box.height > 0) {
            full_area = box;
        }
    }
    struct wlr_box usable = full_area;
    wlr_scene_layer_surface_v1_configure(ls->scene_layer, &full_area, &usable);
}

static void layer_surface_focus_keyboard(aurade_server_t *server,
                                         struct wlr_layer_surface_v1 *layer_surface) {
    if (!server || !server->seat || !layer_surface || !layer_surface->surface) return;
    if (!layer_surface->surface->mapped) return;
    struct wlr_keyboard *kb = wlr_seat_get_keyboard(server->seat);
    if (kb) {
        wlr_seat_keyboard_notify_enter(server->seat, layer_surface->surface,
                                       kb->keycodes, kb->num_keycodes, &kb->modifiers);
    } else {
        wlr_seat_keyboard_notify_enter(server->seat, layer_surface->surface, NULL, 0, NULL);
    }
}

static void layer_surface_restore_keyboard(aurade_server_t *server,
                                           struct wlr_surface *leaving) {
    if (!server || !server->seat) return;
    if (server->seat->keyboard_state.focused_surface != leaving) return;
    if (server->focused_view) {
        view_focus(server->focused_view);
    } else {
        wlr_seat_keyboard_clear_focus(server->seat);
    }
}

static void layer_surface_map(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_layer_surface_t *ls = wl_container_of(listener, ls, map);
    if (!ls || !ls->server || !ls->layer_surface) return;
    if (ls->layer_surface->current.keyboard_interactive !=
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_NONE) {
        layer_surface_focus_keyboard(ls->server, ls->layer_surface);
    }
    schedule_all_outputs(ls->server);
}

static void layer_surface_unmap(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_layer_surface_t *ls = wl_container_of(listener, ls, unmap);
    if (!ls || !ls->server || !ls->layer_surface) return;
    layer_surface_restore_keyboard(ls->server, ls->layer_surface->surface);
    schedule_all_outputs(ls->server);
}

static void layer_surface_commit(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_layer_surface_t *ls = wl_container_of(listener, ls, commit);
    if (!ls || !ls->server || !ls->layer_surface || !ls->scene_layer) return;

    if (!ls->layer_surface->initialized) {
        return;
    }

    if (ls->layer_surface->current.layer != ls->layer_surface->pending.layer) {
        struct wlr_scene_tree *target_tree =
            layer_tree_for_layer(ls->server, ls->layer_surface->current.layer);
        if (target_tree && ls->scene_layer->tree) {
            wlr_scene_node_reparent(&ls->scene_layer->tree->node, target_tree);
        }
    }

    if (ls->layer_surface->initial_commit || ls->layer_surface->current.committed != 0) {
        layer_surface_configure_bounds(ls);
    }
    if (ls->layer_surface->surface && ls->layer_surface->surface->mapped &&
        ls->layer_surface->current.keyboard_interactive ==
        ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE &&
        ls->server->seat->keyboard_state.focused_surface != ls->layer_surface->surface) {
        layer_surface_focus_keyboard(ls->server, ls->layer_surface);
    }
    schedule_all_outputs(ls->server);
}

static void layer_surface_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_layer_surface_t *ls = wl_container_of(listener, ls, destroy);
    if (!ls) return;
    if (ls->server && ls->layer_surface) {
        layer_surface_restore_keyboard(ls->server, ls->layer_surface->surface);
    }
    wl_list_remove(&ls->map.link);
    wl_list_remove(&ls->unmap.link);
    wl_list_remove(&ls->commit.link);
    wl_list_remove(&ls->destroy.link);
    wl_list_remove(&ls->link);
    if (ls->server) schedule_all_outputs(ls->server);
    free(ls);
}

static void handle_new_layer_surface(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, new_layer_surface);
    struct wlr_layer_surface_v1 *layer_surface = data;
    if (!server || !layer_surface) return;

    if (!layer_surface->output) {
        aurade_output_t *out;
        wl_list_for_each(out, &server->outputs, link) {
            layer_surface->output = out->wlr_output;
            break;
        }
        if (!layer_surface->output) {
            wlr_layer_surface_v1_destroy(layer_surface);
            return;
        }
    }

    struct wlr_scene_tree *parent = layer_tree_for_layer(server, layer_surface->pending.layer);
    if (!parent) {
        wlr_layer_surface_v1_destroy(layer_surface);
        return;
    }

    struct wlr_scene_layer_surface_v1 *scene_layer =
        wlr_scene_layer_surface_v1_create(parent, layer_surface);
    if (!scene_layer) {
        wlr_layer_surface_v1_destroy(layer_surface);
        return;
    }

    aurade_layer_surface_t *ls = calloc(1, sizeof(*ls));
    if (!ls) {
        wlr_layer_surface_v1_destroy(layer_surface);
        return;
    }
    ls->server = server;
    ls->layer_surface = layer_surface;
    ls->scene_layer = scene_layer;
    layer_surface->data = ls;

    ls->map.notify = layer_surface_map;
    wl_signal_add(&layer_surface->surface->events.map, &ls->map);
    ls->unmap.notify = layer_surface_unmap;
    wl_signal_add(&layer_surface->surface->events.unmap, &ls->unmap);
    ls->commit.notify = layer_surface_commit;
    wl_signal_add(&layer_surface->surface->events.commit, &ls->commit);
    ls->destroy.notify = layer_surface_destroy;
    wl_signal_add(&layer_surface->events.destroy, &ls->destroy);

    wl_list_insert(&server->layer_surfaces, &ls->link);
}

static bool server_has_overlay_layer_surface(aurade_server_t *server) {
    if (!server || !server->layer_surfaces.next) return false;
    aurade_layer_surface_t *ls;
    wl_list_for_each(ls, &server->layer_surfaces, link) {
        if (ls->layer_surface && ls->layer_surface->surface &&
            ls->layer_surface->surface->mapped &&
            ls->layer_surface->current.layer == ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY) {
            return true;
        }
    }
    return false;
}

static bool server_has_exclusive_layer_surface(aurade_server_t *server) {
    if (!server || !server->layer_surfaces.next) return false;
    aurade_layer_surface_t *ls;
    wl_list_for_each(ls, &server->layer_surfaces, link) {
        if (ls->layer_surface && ls->layer_surface->surface &&
            ls->layer_surface->surface->mapped &&
            ls->layer_surface->current.keyboard_interactive ==
            ZWLR_LAYER_SURFACE_V1_KEYBOARD_INTERACTIVITY_EXCLUSIVE) {
            return true;
        }
    }
    return false;
}

static void handle_request_activate(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, request_activate);
    struct wlr_xdg_activation_v1_request_activate_event *event = data;

    struct wlr_xdg_surface *xdg_surface = wlr_xdg_surface_try_from_wlr_surface(event->surface);
    if (!xdg_surface || xdg_surface->role != WLR_XDG_SURFACE_ROLE_TOPLEVEL) return;

    aurade_view_t *view;
    wl_list_for_each(view, &server->views, link) {
        if (view->xdg_toplevel == xdg_surface->toplevel) {
            // Focus stealing prevention:
            // Do not switch workspace or steal focus from an active user session.
            if (!server->focused_view) {
                if (view->workspace == server->current_workspace) {
                    view_restore(view);
                }
            } else if (server->focused_view == view) {
                wlr_scene_node_raise_to_top(&view->scene_tree->node);
            } else {
                // Background window requested activation: mark urgency
                view->demands_attention = true;
                if (server->dock) dock_refresh(server);
            }
            break;
        }
    }
}

// Each keyboard gets its own listeners. Attaching one shared listener to every
// keyboard is unsafe: when a device is unplugged wlroots asserts that the
// events.key listener list is empty (wlr_keyboard_finish).
typedef struct aurade_keyboard {
    struct aurade_server *server;
    struct wlr_keyboard *wlr_keyboard;
    struct wl_listener key;
    struct wl_listener modifiers;
    struct wl_listener destroy;
} aurade_keyboard_t;

static void keyboard_handle_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_keyboard_t *kbd = wl_container_of(listener, kbd, destroy);
    wl_list_remove(&kbd->key.link);
    wl_list_remove(&kbd->modifiers.link);
    wl_list_remove(&kbd->destroy.link);
    free(kbd);
}

static void keyboard_send_modifiers(aurade_server_t *server, struct wlr_keyboard *keyboard) {
    if (!server || !keyboard) return;
    // With multiple keyboards (internal + input-remapper + USB) the seat must
    // follow the keyboard that is actually being typed on.
    wlr_seat_set_keyboard(server->seat, keyboard);
    wlr_seat_keyboard_notify_modifiers(server->seat, &keyboard->modifiers);
}

static void keyboard_handle_modifiers(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_keyboard_t *kbd = wl_container_of(listener, kbd, modifiers);
    keyboard_send_modifiers(kbd->server, kbd->wlr_keyboard);
    if (kbd->server->window_switcher && window_switcher_is_active(kbd->server->window_switcher)) {
        bool alt_held = xkb_state_mod_name_is_active(kbd->wlr_keyboard->xkb_state,
                                                     XKB_MOD_NAME_ALT,
                                                     XKB_STATE_MODS_EFFECTIVE) > 0;
        if (!alt_held) {
            window_switcher_commit(kbd->server->window_switcher);
        }
    }
}

// xkbcommon layouts contain one group per layout ("us,ua" = two groups).
// Switch groups and tell the seat, which makes Caps Lock/Shift and the active
// layout visible to Wayland clients.
static void keyboard_cycle_layout(aurade_server_t *server, struct wlr_keyboard *keyboard) {
    if (!server || !keyboard || !keyboard->xkb_state || !keyboard->keymap) return;

    xkb_layout_index_t layouts = xkb_keymap_num_layouts(keyboard->keymap);
    if (layouts <= 1) return;

    xkb_layout_index_t group = xkb_state_serialize_layout(keyboard->xkb_state,
                                                          XKB_STATE_LAYOUT_EFFECTIVE);
    group = (group + 1) % layouts;

    xkb_mod_mask_t depressed = xkb_state_serialize_mods(keyboard->xkb_state,
                                                        XKB_STATE_MODS_DEPRESSED);
    xkb_mod_mask_t latched = xkb_state_serialize_mods(keyboard->xkb_state,
                                                      XKB_STATE_MODS_LATCHED);
    xkb_mod_mask_t locked = xkb_state_serialize_mods(keyboard->xkb_state,
                                                     XKB_STATE_MODS_LOCKED);

    xkb_state_update_mask(keyboard->xkb_state, depressed, latched, locked, 0, 0, group);

    keyboard->modifiers.depressed = depressed;
    keyboard->modifiers.latched = latched;
    keyboard->modifiers.locked = locked;
    keyboard->modifiers.group = group;

    keyboard_send_modifiers(server, keyboard);

    const char *name = xkb_keymap_layout_get_name(keyboard->keymap, group);
    fprintf(stderr, "[AuraDE] Keyboard layout -> %s\n", name ? name : "?");
}

void server_cycle_keyboard_layout(aurade_server_t *server) {
    if (!server || !server->seat) return;
    struct wlr_keyboard *kbd = server->seat->keyboard_state.keyboard;
    if (kbd) {
        keyboard_cycle_layout(server, kbd);
    }
}

static void de_key_repeat_stop(aurade_server_t *server) {
    if (!server) return;
    if (server->key_repeat_timer) {
        wl_event_source_timer_update(server->key_repeat_timer, 0);
    }
    server->repeat_keyboard = NULL;
    server->repeat_keycode = 0;
}

static int de_key_repeat_cb(void *data) {
    aurade_server_t *server = data;
    if (!server || !server->repeat_keyboard || server->repeat_keycode == 0) {
        return 0;
    }
    struct wlr_keyboard *keyboard = server->repeat_keyboard;
    if (!keyboard->xkb_state || !keyboard->keymap ||
        !xkb_keymap_key_repeats(keyboard->keymap, server->repeat_keycode)) {
        de_key_repeat_stop(server);
        return 0;
    }

    const xkb_keysym_t *syms = NULL;
    int nsyms = xkb_state_key_get_syms(keyboard->xkb_state, server->repeat_keycode, &syms);
    if (nsyms <= 0) {
        de_key_repeat_stop(server);
        return 0;
    }

    bool handled = false;
    if (server->lockscreen && lockscreen_is_active(server->lockscreen)) {
        lockscreen_handle_key(server->lockscreen, syms[0], keyboard->xkb_state, true);
        handled = true;
    } else if (server->widgets && widgets_is_notes_focused(server->widgets)) {
        handled = widgets_handle_key(server->widgets, syms[0], syms[0], keyboard->xkb_state, true);
    } else if (!server_has_exclusive_layer_surface(server)) {
        if (server->control_center && control_center_is_open(server->control_center)) {
            handled = control_center_handle_key(server->control_center, syms[0], true);
        } else if (server->launchpad && server->launchpad->active) {
            handled = launchpad_handle_key(server->launchpad, syms[0], true);
        }
    }

    if (!handled) {
        de_key_repeat_stop(server);
        return 0;
    }

    int rate = keyboard->repeat_info.rate > 0 ? keyboard->repeat_info.rate : 25;
    int interval_ms = 1000 / rate;
    if (interval_ms < 15) interval_ms = 15;
    wl_event_source_timer_update(server->key_repeat_timer, interval_ms);
    return 0;
}

static void de_key_repeat_start(aurade_server_t *server,
                                struct wlr_keyboard *keyboard, uint32_t keycode) {
    if (!server || !keyboard || !keyboard->keymap) return;
    if (!xkb_keymap_key_repeats(keyboard->keymap, keycode)) {
        de_key_repeat_stop(server);
        return;
    }
    if (!server->key_repeat_timer && server->wl_display) {
        struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
        if (loop) {
            server->key_repeat_timer = wl_event_loop_add_timer(loop, de_key_repeat_cb, server);
        }
    }
    if (!server->key_repeat_timer) return;

    server->repeat_keyboard = keyboard;
    server->repeat_keycode = keycode;
    int delay_ms = keyboard->repeat_info.delay > 0 ? keyboard->repeat_info.delay : 400;
    wl_event_source_timer_update(server->key_repeat_timer, delay_ms);
}

static void keyboard_handle_key(struct wl_listener *listener, void *data) {
    struct wlr_keyboard_key_event *event = data;
    aurade_keyboard_t *kbd = wl_container_of(listener, kbd, key);
    aurade_server_t *server = kbd->server;
    server_note_activity(server);
    struct wlr_keyboard *keyboard = kbd->wlr_keyboard;
    if (!keyboard) return;

    // Keep the seat bound to the keyboard receiving events. Otherwise a
    // hot-plugged virtual keyboard can leave clients with a stale modifier
    // state (Shift/Caps Lock never reaching the focused surface).
    wlr_seat_set_keyboard(server->seat, keyboard);

    uint32_t keycode = event->keycode + 8;
    const xkb_keysym_t *syms;
    int nsyms = xkb_state_key_get_syms(keyboard->xkb_state, keycode, &syms);

    // Shift changes the reported sym (Shift+1 is exclam), so use the level-0
    // symbol for the Super+Shift+1..4 "move window to workspace" shortcuts.
    const xkb_keysym_t *base_syms = NULL;
    int n_base_syms = 0;
    if (keyboard->keymap) {
        xkb_layout_index_t group = xkb_state_serialize_layout(keyboard->xkb_state,
                                                              XKB_STATE_LAYOUT_EFFECTIVE);
        n_base_syms = xkb_keymap_key_get_syms_by_level(keyboard->keymap, keycode,
                                                       group, 0, &base_syms);
    }

    // Latin group 0, level 0 symbol (e.g. Q, W, M, F, V) so global Super shortcuts
    // work reliably regardless of the active keyboard layout (e.g. Ukrainian, Greek, Russian).
    const xkb_keysym_t *latin_syms = NULL;
    int n_latin_syms = 0;
    if (keyboard->keymap) {
        n_latin_syms = xkb_keymap_key_get_syms_by_level(keyboard->keymap, keycode,
                                                        0, 0, &latin_syms);
    }
    xkb_keysym_t latin_sym = (n_latin_syms > 0) ? latin_syms[0] : XKB_KEY_NoSymbol;

    bool pressed = event->state == WL_KEYBOARD_KEY_STATE_PRESSED;
    if (!pressed && keycode == server->repeat_keycode) {
        de_key_repeat_stop(server);
    }

    bool super = xkb_state_mod_name_is_active(keyboard->xkb_state, XKB_MOD_NAME_LOGO,
                                              XKB_STATE_MODS_EFFECTIVE) > 0;
    bool shift = xkb_state_mod_name_is_active(keyboard->xkb_state, XKB_MOD_NAME_SHIFT,
                                              XKB_STATE_MODS_EFFECTIVE) > 0;
    bool ctrl = xkb_state_mod_name_is_active(keyboard->xkb_state, XKB_MOD_NAME_CTRL,
                                             XKB_STATE_MODS_EFFECTIVE) > 0;
    bool alt = xkb_state_mod_name_is_active(keyboard->xkb_state, XKB_MOD_NAME_ALT,
                                            XKB_STATE_MODS_EFFECTIVE) > 0;

    if (server->lockscreen && lockscreen_is_active(server->lockscreen)) {
        if (server->cm_active) cm_leave(server);
        if (super && (syms[0] == XKB_KEY_space || (n_base_syms > 0 && base_syms[0] == XKB_KEY_space)) && pressed) {
            keyboard_cycle_layout(server, keyboard);
            server->lockscreen->needs_render = true;
            schedule_all_outputs(server);
            return;
        }
        if (nsyms > 0) {
            lockscreen_handle_key(server->lockscreen, syms[0], keyboard->xkb_state, pressed);
            if (pressed && syms[0] != XKB_KEY_Escape &&
                syms[0] != XKB_KEY_Return && syms[0] != XKB_KEY_KP_Enter) {
                de_key_repeat_start(server, keyboard, keycode);
            }
        }
        return;
    }

    if (server->cm_active) {
        if (pressed) {
            xkb_keysym_t sym = nsyms > 0 ? syms[0] : XKB_KEY_NoSymbol;
            if ((super && sym == XKB_KEY_Escape) || sym == XKB_KEY_F12) {
                cm_leave(server);
                return;
            }
            if (sym == XKB_KEY_Escape) { cm_send(server, "K back"); return; }
            if (sym == XKB_KEY_BackSpace) { cm_send(server, "K backspace"); return; }
            if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) { cm_send(server, "K enter"); return; }
            if (super && (latin_sym == XKB_KEY_h || latin_sym == XKB_KEY_H)) { cm_send(server, "K home"); return; }
            if (super && (latin_sym == XKB_KEY_r || latin_sym == XKB_KEY_R)) { cm_send(server, "K recents"); return; }
            if (!super && !ctrl && !alt) {
                char u8[32] = {0};
                int ul = xkb_state_key_get_utf8(keyboard->xkb_state, keycode, u8, sizeof(u8) - 1);
                if (ul > 0 && (unsigned char)u8[0] >= 0x20 && (unsigned char)u8[0] != 0x7f) {
                    u8[ul] = '\0';
                    cm_send(server, "T %s", u8);
                    return;
                }
            }
        }
        return;
    }

    static bool super_alone_pending = false;

    for (int i = 0; i < nsyms; i++) {
        xkb_keysym_t sym = syms[i];

        bool is_super_key = (sym == XKB_KEY_Super_L || sym == XKB_KEY_Super_R);
        bool super_tap_release = false;
        if (pressed) {
            if (is_super_key && !ctrl && !alt && !shift) {
                super_alone_pending = true;
            } else {
                super_alone_pending = false;
            }
        } else if (is_super_key && super_alone_pending) {
            super_alone_pending = false;
            super_tap_release = true;
        }

        if (server->ext) {
            uint32_t mods = (super ? 1u : 0u) | (shift ? 2u : 0u) | (ctrl ? 4u : 0u) | (alt ? 8u : 0u);
            if (ext_manager_handle_key(server->ext, sym, mods, pressed)) {
                return;
            }
        }

        // Exclusive-keyboard layer-shell overlays (e.g. aurade-screenshot) sit above
        // Launchpad / Control Center and receive all remaining keys including Escape.
        bool exclusive_layer = server_has_exclusive_layer_surface(server);

        // Standalone Super tap (press + release with no other key pressed in between)
        if (super_tap_release && !exclusive_layer) {
            xkb_keysym_t s = XKB_KEY_Super_L;
            if (shortcut_matches_event(server->config.sc_launchpad, true, false, false, false, s, s)) {
                server_toggle_overlay_mode(server, GESTURE_MODE_LAUNCHPAD); return;
            }
            if (shortcut_matches_event(server->config.sc_mission_control, true, false, false, false, s, s)) {
                server_toggle_overlay_mode(server, GESTURE_MODE_MISSION_CONTROL); return;
            }
            if (shortcut_matches_event(server->config.sc_control_center, true, false, false, false, s, s)) {
                server_toggle_overlay_mode(server, GESTURE_MODE_CONTROL_CENTER); return;
            }
            if (shortcut_matches_event(server->config.clipboard_shortcut, true, false, false, false, s, s)) {
                if (server->clipboard_menu) clipboard_menu_toggle(server->clipboard_menu); return;
            }
            if (shortcut_matches_event(server->config.sc_switch_layout, true, false, false, false, s, s)) {
                keyboard_cycle_layout(server, keyboard); return;
            }
            if (shortcut_matches_event(server->config.sc_lock_screen, true, false, false, false, s, s)) {
                server_lock_screen(server); return;
            }
            if (server->screenshot && shortcut_matches_event(server->config.sc_screenshot, true, false, false, false, s, s)) {
                screenshot_begin(server->screenshot); return;
            }
            if (server->screenshot && shortcut_matches_event(server->config.sc_screenshot_region, true, false, false, false, s, s)) {
                screenshot_begin_region(server->screenshot); return;
            }
            if (server->screenshot && shortcut_matches_event(server->config.sc_screen_record, true, false, false, false, s, s)) {
                screenshot_begin_video(server->screenshot); return;
            }
            for (int k = 0; k < server->config.custom_shortcuts_count; k++) {
                const custom_shortcut_t *cs = &server->config.custom_shortcuts[k];
                if (cs->combo[0] && cs->command[0] &&
                    shortcut_matches_event(cs->combo, true, false, false, false, s, s)) {
                    app_launch_command(cs->command);
                    return;
                }
            }
        }

        // Input-source switch (configurable, default Super+Space) must work inside
        // Notes, Launchpad, and Control Center instead of typing into their text fields.
        if (pressed && !exclusive_layer &&
            shortcut_matches_event(server->config.sc_switch_layout, super, ctrl, alt, shift, sym, latin_sym)) {
            keyboard_cycle_layout(server, keyboard);
            return;
        }

        if (server->widgets && widgets_is_notes_focused(server->widgets) &&
            widgets_handle_key(server->widgets, sym, latin_sym, keyboard->xkb_state, pressed)) {
            if (pressed && sym != XKB_KEY_Escape) {
                de_key_repeat_start(server, keyboard, keycode);
            }
            return;
        }

        if (server->desktop_icons &&
            desktop_icons_handle_key(server->desktop_icons, sym, latin_sym, ctrl, pressed)) {
            return;
        }

        // A screengrab selection is modal: it owns Escape and swallows
        // keystrokes so the focused application cannot react while the user is
        // drawing the capture rectangle.
        if (server->screenshot &&
            screenshot_handle_key(server->screenshot, sym, pressed)) {
            return;
        }

        // Global screenshot / screen recording shortcuts (configurable; work over overlays too).
        if (pressed && !exclusive_layer && server->screenshot) {
            if (shortcut_matches_event(server->config.sc_screenshot_region, super, ctrl, alt, shift, sym, latin_sym)) {
                if (screenshot_is_recording(server->screenshot)) {
                    screenshot_stop_recording(server->screenshot);
                } else {
                    screenshot_begin_region(server->screenshot);
                }
                return;
            }
            if (shortcut_matches_event(server->config.sc_screenshot, super, ctrl, alt, shift, sym, latin_sym)) {
                if (screenshot_is_recording(server->screenshot)) {
                    screenshot_stop_recording(server->screenshot);
                } else {
                    screenshot_begin(server->screenshot);
                }
                return;
            }
            if (shortcut_matches_event(server->config.sc_screen_record, super, ctrl, alt, shift, sym, latin_sym)) {
                if (screenshot_is_recording(server->screenshot)) {
                    screenshot_stop_recording(server->screenshot);
                } else {
                    screenshot_begin_video(server->screenshot);
                }
                return;
            }
        }

        // GNOME-style instant Alt+Tab window switcher (all workspaces).
        if (!exclusive_layer && server->window_switcher &&
            window_switcher_is_active(server->window_switcher)) {
            if (!pressed) {
                if (sym == XKB_KEY_Alt_L || sym == XKB_KEY_Alt_R ||
                    sym == XKB_KEY_Meta_L || sym == XKB_KEY_Meta_R) {
                    window_switcher_commit(server->window_switcher);
                    break;
                }
                if (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab ||
                    latin_sym == XKB_KEY_Tab ||
                    sym == XKB_KEY_Left || sym == XKB_KEY_Right ||
                    sym == XKB_KEY_Up || sym == XKB_KEY_Down ||
                    sym == XKB_KEY_Escape || sym == XKB_KEY_Return ||
                    sym == XKB_KEY_KP_Enter) {
                    return;
                }
                break;
            }
            if (sym == XKB_KEY_Escape) {
                window_switcher_cancel(server->window_switcher);
                return;
            }
            if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
                window_switcher_commit(server->window_switcher);
                return;
            }
            if (sym == XKB_KEY_ISO_Left_Tab ||
                (shift && (sym == XKB_KEY_Tab || latin_sym == XKB_KEY_Tab)) ||
                sym == XKB_KEY_Left || sym == XKB_KEY_Up) {
                window_switcher_step(server->window_switcher, -1);
                return;
            }
            if (sym == XKB_KEY_Tab || latin_sym == XKB_KEY_Tab ||
                sym == XKB_KEY_Right || sym == XKB_KEY_Down) {
                window_switcher_step(server->window_switcher, 1);
                return;
            }
            if (sym != XKB_KEY_Shift_L && sym != XKB_KEY_Shift_R &&
                sym != XKB_KEY_Alt_L && sym != XKB_KEY_Alt_R &&
                sym != XKB_KEY_Meta_L && sym != XKB_KEY_Meta_R &&
                sym != XKB_KEY_Control_L && sym != XKB_KEY_Control_R &&
                sym != XKB_KEY_Super_L && sym != XKB_KEY_Super_R) {
                return;
            }
            break;
        }
        if (pressed && !exclusive_layer && alt && !ctrl && !super &&
            (sym == XKB_KEY_Tab || sym == XKB_KEY_ISO_Left_Tab || latin_sym == XKB_KEY_Tab)) {
            if (server->topbar && topbar_power_menu_is_open(server->topbar)) {
                topbar_close_power_menu(server->topbar);
            }
            if (server->notifications && notifications_nc_is_open(server->notifications)) {
                notifications_nc_close(server->notifications);
            }
            close_overlay(server);
            if (server->window_switcher) {
                window_switcher_open(server->window_switcher,
                                     (shift || sym == XKB_KEY_ISO_Left_Tab) ? -1 : 1);
            }
            return;
        }

        // Configurable Clipboard / Drop-Shelf menu shortcut (default: Super+V).
        if (pressed && !exclusive_layer && server->clipboard_menu &&
            shortcut_matches_event(server->config.clipboard_shortcut, super, ctrl, alt, shift, sym, latin_sym)) {
            clipboard_menu_toggle(server->clipboard_menu);
            return;
        }

        // Clipboard menu keyboard navigation when open and keyboard-focused.
        if (!exclusive_layer && server->clipboard_menu &&
            clipboard_menu_is_kb_focused(server->clipboard_menu)) {
            if (clipboard_menu_handle_key(server->clipboard_menu, sym, pressed)) {
                return;
            }
        }

        // Control Center gets text input and keys (Esc, Enter, Wi-Fi password) first.
        if (!exclusive_layer && server->control_center && control_center_is_open(server->control_center)) {
            if (control_center_handle_key(server->control_center, sym, pressed)) {
                if (pressed && sym != XKB_KEY_Escape &&
                    sym != XKB_KEY_Return && sym != XKB_KEY_KP_Enter) {
                    de_key_repeat_start(server, keyboard, keycode);
                }
                return;
            }
        }

        // Launchpad gets text input first.
        if (!exclusive_layer && server->launchpad && server->launchpad->active) {
            if (launchpad_handle_key(server->launchpad, sym, pressed)) {
                if (pressed && sym != XKB_KEY_Escape &&
                    sym != XKB_KEY_Return && sym != XKB_KEY_KP_Enter) {
                    de_key_repeat_start(server, keyboard, keycode);
                }
                return;
            }
        }

        if (!pressed) continue;

        if (exclusive_layer) {
            continue;
        }

        // Hardware multimedia keys (Volume & Brightness)
        if (sym == XKB_KEY_XF86AudioRaiseVolume) {
            server_adjust_volume(server, 0.05);
            return;
        }
        if (sym == XKB_KEY_XF86AudioLowerVolume) {
            server_adjust_volume(server, -0.05);
            return;
        }
        if (sym == XKB_KEY_XF86AudioMute) {
            server_toggle_mute(server);
            return;
        }
        if (sym == XKB_KEY_XF86AudioMicMute) {
            int rc = system("pactl set-source-mute @DEFAULT_SOURCE@ toggle 2>/dev/null || wpctl set-mute @DEFAULT_AUDIO_SOURCE@ toggle 2>/dev/null");
            (void)rc;
            return;
        }
        if (sym == XKB_KEY_XF86MonBrightnessUp) {
            server_adjust_brightness(server, 0.05);
            return;
        }
        if (sym == XKB_KEY_XF86MonBrightnessDown) {
            server_adjust_brightness(server, -0.05);
            return;
        }
        if (sym == XKB_KEY_XF86PowerOff || sym == XKB_KEY_XF86PowerDown) {
            const char *act = server->config.power_button_action;
            bool locked = server->lockscreen && lockscreen_is_active(server->lockscreen);
            if (!act || !*act || strcmp(act, "poweroff") == 0) {
                app_launch_command("loginctl poweroff 2>/dev/null || systemctl poweroff 2>/dev/null");
            } else if (strcmp(act, "sleep") == 0 || strcmp(act, "suspend") == 0) {
                if (server->lockscreen && !locked) {
                    server->idle_locked = true;
                    lockscreen_show_immediate(server->lockscreen);
                }
                app_launch_command("loginctl suspend 2>/dev/null || systemctl suspend 2>/dev/null");
            } else if (strcmp(act, "lock") == 0) {
                if (server->lockscreen && !locked) {
                    server->idle_locked = true;
                    lockscreen_show(server->lockscreen);
                }
            } else if (strcmp(act, "power_menu") == 0) {
                if (!locked && server->topbar) {
                    if (topbar_power_menu_is_open(server->topbar)) {
                        topbar_close_power_menu(server->topbar);
                    } else {
                        topbar_open_power_menu(server->topbar);
                    }
                }
            } else if (strcmp(act, "custom") == 0) {
                if (!locked && server->config.power_button_command[0]) {
                    app_launch_command(server->config.power_button_command);
                }
            }
            return;
        }

        // Escape dismisses the power menu before anything else.
        if (sym == XKB_KEY_Escape && topbar_power_menu_is_open(server->topbar)) {
            topbar_close_power_menu(server->topbar);
            return;
        }

        // Escape dismisses dock context menu.
        if (sym == XKB_KEY_Escape && server->dock && dock_context_menu_is_open(server->dock)) {
            dock_close_context_menu(server->dock);
            return;
        }

        // Escape dismisses Notification Center.
        if (sym == XKB_KEY_Escape && server->notifications && notifications_nc_is_open(server->notifications)) {
            notifications_nc_close(server->notifications);
            return;
        }

        // Mission Control keyboard navigation
        if (server->mission_control && server->mission_control->active) {
            if (sym == XKB_KEY_Left || sym == XKB_KEY_Page_Up) {
                mission_control_switch_workspace(server->mission_control, server->current_workspace - 1);
                return;
            }
            if (sym == XKB_KEY_Right || sym == XKB_KEY_Page_Down) {
                mission_control_switch_workspace(server->mission_control, server->current_workspace + 1);
                return;
            }
            if (sym >= XKB_KEY_1 && sym <= XKB_KEY_9) {
                int idx = (int)(sym - XKB_KEY_1);
                int max_ws = server->num_workspaces > 0 ? server->num_workspaces : DEFAULT_WORKSPACES;
                if (idx < max_ws) {
                    mission_control_switch_workspace(server->mission_control, idx);
                }
                return;
            }
            if (sym == XKB_KEY_Escape || sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
                close_overlay(server);
                return;
            }
        }

        // Escape dismisses any open overlay (Mission Control, Launchpad, ...).
        if (sym == XKB_KEY_Escape && (server->gesture_mode != GESTURE_MODE_IDLE ||
            (server->mission_control && server->mission_control->active) ||
            (server->launchpad && server->launchpad->active))) {
            close_overlay(server);
            return;
        }

        // Configurable System Shortcuts (zero F-keys bound by default).
        if (shortcut_matches_event(server->config.sc_lock_screen, super, ctrl, alt, shift, sym, latin_sym)) {
            server_lock_screen(server);
            return;
        }
        if (shortcut_matches_event(server->config.sc_close_window, super, ctrl, alt, shift, sym, latin_sym)) {
            if (server->focused_view) view_close(server->focused_view);
            return;
        }
        if (shortcut_matches_event(server->config.sc_minimize_window, super, ctrl, alt, shift, sym, latin_sym)) {
            if (server->focused_view) view_minimize(server->focused_view);
            return;
        }
        if (shortcut_matches_event(server->config.sc_maximize_window, super, ctrl, alt, shift, sym, latin_sym)) {
            if (server->focused_view) view_toggle_maximize(server->focused_view);
            return;
        }
        if (shortcut_matches_event(server->config.sc_toggle_floating, super, ctrl, alt, shift, sym, latin_sym)) {
            if (server->focused_view) view_toggle_floating(server->focused_view);
            return;
        }
        if (shortcut_matches_event(server->config.sc_tile_left, super, ctrl, alt, shift, sym, latin_sym)) {
            if (server->focused_view) view_tile(server->focused_view, true);
            return;
        }
        if (shortcut_matches_event(server->config.sc_tile_right, super, ctrl, alt, shift, sym, latin_sym)) {
            if (server->focused_view) view_tile(server->focused_view, false);
            return;
        }
        if (shortcut_matches_event(server->config.sc_mission_control, super, ctrl, alt, shift, sym, latin_sym)) {
            server_toggle_overlay_mode(server, GESTURE_MODE_MISSION_CONTROL);
            return;
        }
        if (shortcut_matches_event(server->config.sc_launchpad, super, ctrl, alt, shift, sym, latin_sym)) {
            server_toggle_overlay_mode(server, GESTURE_MODE_LAUNCHPAD);
            return;
        }
        if (shortcut_matches_event(server->config.sc_control_center, super, ctrl, alt, shift, sym, latin_sym)) {
            server_toggle_overlay_mode(server, GESTURE_MODE_CONTROL_CENTER);
            return;
        }
        if (shortcut_matches_event(server->config.sc_volume_up, super, ctrl, alt, shift, sym, latin_sym)) {
            server_adjust_volume(server, 0.05);
            return;
        }
        if (shortcut_matches_event(server->config.sc_volume_down, super, ctrl, alt, shift, sym, latin_sym)) {
            server_adjust_volume(server, -0.05);
            return;
        }
        if (shortcut_matches_event(server->config.sc_volume_mute, super, ctrl, alt, shift, sym, latin_sym)) {
            server_toggle_mute(server);
            return;
        }
        if (shortcut_matches_event(server->config.sc_brightness_up, super, ctrl, alt, shift, sym, latin_sym)) {
            server_adjust_brightness(server, 0.05);
            return;
        }
        if (shortcut_matches_event(server->config.sc_brightness_down, super, ctrl, alt, shift, sym, latin_sym)) {
            server_adjust_brightness(server, -0.05);
            return;
        }

        // Custom user-defined shortcuts
        for (int k = 0; k < server->config.custom_shortcuts_count; k++) {
            const custom_shortcut_t *cs = &server->config.custom_shortcuts[k];
            if (cs->combo[0] && cs->command[0]) {
                if (shortcut_matches_event(cs->combo, super, ctrl, alt, shift, sym, latin_sym)) {
                    app_launch_command(cs->command);
                    return;
                }
            }
        }

        // Remaining built-in Super workspace & focus-cycle shortcuts.
        if (super) {
            if (n_base_syms > 0 && base_syms[0] >= XKB_KEY_1 && base_syms[0] <= XKB_KEY_4) {
                int ws = base_syms[0] - XKB_KEY_1;
                if (shift) {
                    if (server->focused_view) {
                        aurade_view_t *view = server->focused_view;
                        int old_ws = view->workspace;
                        view->workspace = ws;
                        view->tile_order = ++server->next_view_id;
                        server_switch_workspace(server, ws, true);
                        wlr_scene_node_reparent(&view->scene_tree->node,
                                                server->workspace_trees[ws]);
                        server_update_workspace_positions(server);
                        if (server->config.tiling_enabled) {
                            workspace_relayout_tiling(server, old_ws);
                            workspace_relayout_tiling(server, ws);
                        }
                    }
                } else {
                    server_switch_workspace(server, ws, true);
                }
                return;
            }
            if (sym == XKB_KEY_Tab) {
                // Cycle focus through the visible windows.
                if (!wl_list_empty(&server->views)) {
                    aurade_view_t *first = wl_container_of(server->views.next, first, link);
                    aurade_view_t *next = first;
                    if (server->focused_view) {
                        aurade_view_t *cur = server->focused_view;
                        next = wl_container_of(cur->link.next, next, link);
                        if (&next->link == &server->views) next = first;
                    }
                    if (!next->minimized) view_focus(next);
                }
                return;
            }
        }
    }

    wlr_seat_keyboard_notify_key(server->seat, event->time_msec, event->keycode, event->state);
}

// -------------------------------------------------------------
// Keyboard layout detection
// -------------------------------------------------------------

static bool read_vconsole_value(const char *key, char *out, size_t size) {
    FILE *f = fopen("/etc/vconsole.conf", "r");
    if (!f) return false;

    char line[512];
    bool found = false;
    size_t key_len = strlen(key);

    while (fgets(line, sizeof(line), f)) {
        char *s = line;
        while (*s == ' ' || *s == '\t') s++;
        if (strncmp(s, key, key_len) != 0 || s[key_len] != '=') continue;

        s += key_len + 1;
        char *end = s + strlen(s);
        while (end > s && (end[-1] == '\n' || end[-1] == '\r')) *--end = '\0';
        if (*s == '"' || *s == '\'') {
            char quote = *s++;
            char *close = strchr(s, quote);
            if (close) *close = '\0';
        }
        snprintf(out, size, "%s", s);
        found = true;
        break;
    }

    fclose(f);
    return found;
}

static void resolve_keymap_string(const char *configured, const char *env_name,
                                  const char *vconsole_key, const char *fallback,
                                  char *out, size_t size) {
    if (configured && configured[0]) {
        snprintf(out, size, "%s", configured);
        return;
    }
    const char *env = getenv(env_name);
    if (env && env[0]) {
        snprintf(out, size, "%s", env);
        return;
    }
    if (vconsole_key && read_vconsole_value(vconsole_key, out, size) && out[0]) {
        return;
    }
    snprintf(out, size, "%s", fallback ? fallback : "");
}

// Build the keymap from the user's system layout. This is the difference
// between "us only" and the configured us+ua layouts, and it also makes the
// Ukrainian layout reachable with Super+Space.
static struct xkb_keymap *create_keymap(aurade_server_t *server) {
    char layout[128], variant[128], model[64], options[256];

    resolve_keymap_string(server->config.kb_layout, "XKB_DEFAULT_LAYOUT",
                          "XKBLAYOUT", "us", layout, sizeof(layout));
    resolve_keymap_string(server->config.kb_variant, "XKB_DEFAULT_VARIANT",
                          "XKBVARIANT", "", variant, sizeof(variant));
    resolve_keymap_string(server->config.kb_model, "XKB_DEFAULT_MODEL",
                          "XKBMODEL", "pc105", model, sizeof(model));
    resolve_keymap_string(server->config.kb_options, "XKB_DEFAULT_OPTIONS",
                          "XKBOPTIONS", "", options, sizeof(options));

    struct xkb_rule_names names = {
        .rules = "evdev",
        .model = model,
        .layout = layout,
        .variant = variant[0] ? variant : NULL,
        .options = options[0] ? options : NULL,
    };

    struct xkb_context *context = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    struct xkb_keymap *keymap = xkb_keymap_new_from_names(context, &names,
                                                          XKB_KEYMAP_COMPILE_NO_FLAGS);
    if (!keymap) {
        fprintf(stderr, "[AuraDE] Invalid keyboard layout \"%s\" (variant \"%s\"), using us\n",
                layout, variant);
        names.layout = "us";
        names.variant = NULL;
        names.options = NULL;
        keymap = xkb_keymap_new_from_names(context, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
    }

    if (keymap) {
        fprintf(stderr, "[AuraDE] Keyboard keymap: layout=\"%s\" variant=\"%s\" model=\"%s\"\n",
                layout, variant, model);
    }
    xkb_context_unref(context);
    return keymap;
}

static void input_device_handle_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_input_device_t *dev = wl_container_of(listener, dev, destroy);
    wl_list_remove(&dev->link);
    wl_list_remove(&dev->destroy.link);
    free(dev);
}

static void configure_libinput_device(struct wlr_input_device *device, aurade_server_t *server) {
    if (!wlr_input_device_is_libinput(device)) {
        return;
    }
    struct libinput_device *libinput_dev = wlr_libinput_get_device_handle(device);
    if (!libinput_dev) {
        return;
    }

    if (libinput_device_config_tap_get_finger_count(libinput_dev) > 0) {
        // Enable tap-to-click (1 finger = left, 2 fingers = right, 3 fingers = middle)
        libinput_device_config_tap_set_enabled(libinput_dev, LIBINPUT_CONFIG_TAP_ENABLED);
        libinput_device_config_tap_set_button_map(libinput_dev, LIBINPUT_CONFIG_TAP_MAP_LRM);

        // Tap-and-drag: enable double-tap dragging, but disable drag-lock so double-tap does not latch
        libinput_device_config_tap_set_drag_enabled(libinput_dev, LIBINPUT_CONFIG_DRAG_ENABLED);
        libinput_device_config_tap_set_drag_lock_enabled(libinput_dev, LIBINPUT_CONFIG_DRAG_LOCK_DISABLED);

        // Click method: clickfinger enables 1-finger left click, 2-finger right click,
        // and 3-finger physical press = middle click across the entire touchpad surface.
        uint32_t click_methods = libinput_device_config_click_get_methods(libinput_dev);
        if (click_methods & LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER) {
            libinput_device_config_click_set_method(libinput_dev, LIBINPUT_CONFIG_CLICK_METHOD_CLICKFINGER);
            libinput_device_config_click_set_clickfinger_button_map(libinput_dev, LIBINPUT_CONFIG_CLICKFINGER_MAP_LRM);
        }
    }

    // Enable middle button emulation (e.g. simultaneous left+right click = middle click)
    // for all devices that support it, including touchpads and mice
    if (libinput_device_config_middle_emulation_is_available(libinput_dev)) {
        libinput_device_config_middle_emulation_set_enabled(libinput_dev,
            LIBINPUT_CONFIG_MIDDLE_EMULATION_ENABLED);
    }

    // Apply left-handed button mapping & pointer speed to physical mice (non-touchpads)
    if (libinput_device_config_tap_get_finger_count(libinput_dev) == 0) {
        if (libinput_device_config_left_handed_is_available(libinput_dev)) {
            libinput_device_config_left_handed_set(libinput_dev,
                server->config.mouse_left_handed ? 1 : 0);
        }
        if (libinput_device_config_accel_is_available(libinput_dev)) {
            double spd = server->config.mouse_speed;
            if (spd < -1.0) spd = -1.0;
            if (spd > 1.0) spd = 1.0;
            libinput_device_config_accel_set_speed(libinput_dev, spd);
        }
    }

    // Configure Disable-While-Typing (DWT) and Disable-While-Trackpointing (DWTP) for ANY device supporting them
    if (libinput_device_config_dwt_is_available(libinput_dev)) {
        enum libinput_config_dwt_state dwt = server->config.disable_while_typing ?
            LIBINPUT_CONFIG_DWT_ENABLED : LIBINPUT_CONFIG_DWT_DISABLED;
        libinput_device_config_dwt_set_enabled(libinput_dev, dwt);
    }
    if (libinput_device_config_dwtp_is_available(libinput_dev)) {
        enum libinput_config_dwtp_state dwtp = server->config.disable_while_typing ?
            LIBINPUT_CONFIG_DWTP_ENABLED : LIBINPUT_CONFIG_DWTP_DISABLED;
        libinput_device_config_dwtp_set_enabled(libinput_dev, dwtp);
    }

    fprintf(stderr, "[AuraDE] Configured libinput device '%s' (DWT=%s, DWTP=%s)\n",
            device->name ? device->name : "device",
            server->config.disable_while_typing ? "enabled" : "disabled",
            server->config.disable_while_typing ? "enabled" : "disabled");
}

void server_update_touchpad_settings(aurade_server_t *server) {
    if (!server) return;
    aurade_input_device_t *dev;
    wl_list_for_each(dev, &server->input_devices, link) {
        if (!dev->wlr_device) continue;
        if (dev->wlr_device->type == WLR_INPUT_DEVICE_POINTER) {
            configure_libinput_device(dev->wlr_device, server);
        }
    }
}

static void server_new_input(struct wl_listener *listener, void *data) {
    aurade_server_t *server = wl_container_of(listener, server, new_input);
    struct wlr_input_device *device = data;

    aurade_input_device_t *input_dev = calloc(1, sizeof(*input_dev));
    if (input_dev) {
        input_dev->server = server;
        input_dev->wlr_device = device;
        input_dev->destroy.notify = input_device_handle_destroy;
        wl_signal_add(&device->events.destroy, &input_dev->destroy);
        wl_list_insert(&server->input_devices, &input_dev->link);
    }

    if (device->type == WLR_INPUT_DEVICE_KEYBOARD) {
        struct wlr_keyboard *keyboard = wlr_keyboard_from_input_device(device);
        if (!server->keymap) {
            server->keymap = create_keymap(server);
        }
        if (server->keymap) {
            wlr_keyboard_set_keymap(keyboard, server->keymap);
        }

        wlr_keyboard_set_repeat_info(keyboard, 25, 400);
        wlr_seat_set_keyboard(server->seat, keyboard);

        aurade_keyboard_t *kbd = calloc(1, sizeof(*kbd));
        kbd->server = server;
        kbd->wlr_keyboard = keyboard;
        kbd->key.notify = keyboard_handle_key;
        wl_signal_add(&keyboard->events.key, &kbd->key);
        kbd->modifiers.notify = keyboard_handle_modifiers;
        wl_signal_add(&keyboard->events.modifiers, &kbd->modifiers);
        kbd->destroy.notify = keyboard_handle_destroy;
        wl_signal_add(&keyboard->base.events.destroy, &kbd->destroy);
    } else if (device->type == WLR_INPUT_DEVICE_POINTER) {
        configure_libinput_device(device, server);
        wlr_cursor_attach_input_device(server->cursor, device);
    }

    uint32_t caps = WL_SEAT_CAPABILITY_POINTER;
    if (wlr_seat_get_keyboard(server->seat)) {
        caps |= WL_SEAT_CAPABILITY_KEYBOARD;
    }
    wlr_seat_set_capabilities(server->seat, caps);
}

// -------------------------------------------------------------
// Core Gesture Dispatcher & fluid Physics Integration
// -------------------------------------------------------------

void server_handle_gesture_begin(aurade_server_t *server, gesture_action_type_t action) {
    if (action == ACTION_NONE) return;

    if (server->lockscreen && lockscreen_is_active(server->lockscreen)) {
        return;
    }

    // The screenshot region selector owns the screen until the user captures
    // or cancels; do not let a stray three-finger swipe move workspaces behind
    // the selection overlay.
    if (server->screenshot && screenshot_is_active(server->screenshot)) {
        return;
    }

    // Opening an overlay or swiping workspaces dismisses the system menu and widget text focus.
    if (server->topbar) topbar_close_power_menu(server->topbar);
    if (server->widgets) widgets_unfocus(server->widgets);
    de_key_repeat_stop(server);

    // An overlay is already visible. Direct manipulation closing:
    if (server->gesture_mode != GESTURE_MODE_IDLE) {
        gesture_mode_t cur = server->gesture_mode;

        // Swiping while Mission Control is open: swiping down closes, swiping left/right switches workspaces continuously
        if (cur == GESTURE_MODE_MISSION_CONTROL) {
            // If Mission Control was already animating closed (target_pos == 0.0), snap close it cleanly
            // so any subsequent gesture (workspace swipe, Launchpad, show desktop) applies to desktop!
            if (server->gesture_animating && server->gesture_spring.target_pos == 0.0) {
                mission_control_end(server->mission_control, false);
                server->gesture_mode = GESTURE_MODE_IDLE;
                server->gesture_progress = 0.0;
                server->gesture_animating = false;
                server->gesture_is_closing = false;
                cur = GESTURE_MODE_IDLE;
            } else if (action == ACTION_APP_EXPOSE || action == ACTION_MISSION_CONTROL) {
                server->gesture_in_progress = true;
                server->gesture_animating = false;
                server->gesture_is_closing = true;
                server->gesture_start_progress = server->gesture_progress > 0.0 ? server->gesture_progress : 1.0;
                return;
            } else if (action == ACTION_WORKSPACE_NEXT || action == ACTION_WORKSPACE_PREV) {
                if (server->mission_control && server->mission_control->active) {
                    server->gesture_in_progress = true;
                    server->gesture_animating = false;
                    mission_control_ws_gesture_begin(server->mission_control);
                    return;
                }
            } else {
                // Any other gesture while in Mission Control: cleanly end Mission Control first
                if (server->mission_control && server->mission_control->active) {
                    mission_control_end(server->mission_control, false);
                    server->gesture_mode = GESTURE_MODE_IDLE;
                    server->gesture_progress = 0.0;
                    server->gesture_animating = false;
                    server->gesture_is_closing = false;
                    cur = GESTURE_MODE_IDLE;
                }
            }
        }

        // Launchpad gestures: pinching out closes, swiping left/right switches pages
        if (cur == GESTURE_MODE_LAUNCHPAD) {
            if (action == ACTION_LAUNCHPAD) {
                server->gesture_in_progress = true;
                server->gesture_animating = false;
                server->gesture_is_closing = true;
                server->gesture_start_progress = server->gesture_progress > 0.0 ? server->gesture_progress : 1.0;
                return;
            } else if (action == ACTION_WORKSPACE_NEXT) {
                if (server->launchpad && server->launchpad->current_page < server->launchpad->total_pages - 1) {
                    launchpad_switch_page(server->launchpad, server->launchpad->current_page + 1, true);
                }
                return;
            } else if (action == ACTION_WORKSPACE_PREV) {
                if (server->launchpad && server->launchpad->current_page > 0) {
                    launchpad_switch_page(server->launchpad, server->launchpad->current_page - 1, true);
                }
                return;
            }
        }

        if (cur != GESTURE_MODE_IDLE) {
            bool toggle =
                (cur == GESTURE_MODE_CONTROL_CENTER && action == ACTION_CONTROL_CENTER) ||
                (cur == GESTURE_MODE_SHOW_DESKTOP   && action == ACTION_SHOW_DESKTOP);

            if (toggle) {
                if (!server->gesture_animating) {
                    fprintf(stderr, "[AuraDE] Gesture: closing overlay (mode=%d)\n", cur);
                    gesture_spring_close(server);
                }
            }
            return;
        }
    }

    server->gesture_in_progress = true;
    server->gesture_progress = 0.0;
    server->gesture_animating = false;
    server->gesture_is_closing = false;
    server->gesture_start_progress = 0.0;

    switch (action) {
        case ACTION_MISSION_CONTROL:
        case ACTION_APP_EXPOSE:
            server->gesture_mode = GESTURE_MODE_MISSION_CONTROL;
            mission_control_begin(server->mission_control);
            fprintf(stderr, "[AuraDE] Gesture: Mission Control BEGIN\n");
            break;
        case ACTION_WORKSPACE_NEXT:
        case ACTION_WORKSPACE_PREV:
            if (server->mission_control && server->mission_control->active) {
                server->gesture_mode = GESTURE_MODE_MISSION_CONTROL;
                server->gesture_progress = 1.0;
                mission_control_ws_gesture_begin(server->mission_control);
                return;
            }
            // A previous swipe may still be settling. Freeze it at its current
            // visual position so the new gesture continues the carousel from
            // there instead of fighting the old spring animation.
            if (server->workspace_animating) {
                server->workspace_animating = false;

                // Re-anchor the continuous carousel position to the space at or
                // before it. Shifting both values by the same whole screens
                // leaves every scene node exactly where it is visually, but
                // makes the new gesture relative to the nearest space.
                int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
                double p = server->current_workspace -
                           server->workspace_offset / (double)screen_w;
                int anchor = (int)round(p);
                if (anchor < 0) anchor = 0;
                int num_ws = server->num_workspaces > 0 ? server->num_workspaces : DEFAULT_WORKSPACES;
                if (anchor >= num_ws) anchor = num_ws - 1;
                if (anchor != server->current_workspace) {
                    server->workspace_offset +=
                        (double)(anchor - server->current_workspace) * screen_w;
                    server->current_workspace = anchor;
                    server_update_workspace_positions(server);
                    if (server->topbar) topbar_update_visibility(server->topbar);
                }
            }
            server->gesture_base_offset = server->workspace_offset;
            server->gesture_mode = GESTURE_MODE_WORKSPACE_CAROUSEL;
            break;
        case ACTION_LAUNCHPAD:
            server->gesture_mode = GESTURE_MODE_LAUNCHPAD;
            launchpad_begin(server->launchpad);
            fprintf(stderr, "[AuraDE] Gesture: Launchpad BEGIN\n");
            break;
        case ACTION_SHOW_DESKTOP:
            server->gesture_mode = GESTURE_MODE_SHOW_DESKTOP;
            break;
        case ACTION_CONTROL_CENTER:
            server->gesture_mode = GESTURE_MODE_CONTROL_CENTER;
            control_center_begin(server->control_center);
            break;
        case ACTION_CUSTOM:
            break;
        default:
            server->gesture_mode = GESTURE_MODE_IDLE;
            break;
    }

    if (server->views.next && server->views.prev) {
        aurade_view_t *view_it;
        wl_list_for_each(view_it, &server->views, link) {
            view_update_blur(view_it);
        }
    }
    if (server->dock) {
        dock_apply_slide(server->dock);
    }
}

void server_handle_gesture_update(aurade_server_t *server, double delta_x, double delta_y, double scale) {
    if (!server->gesture_in_progress) return;

    double sens = server->config.sensitivity;
    if (sens <= 0.0) sens = 1.0;

    switch (server->gesture_mode) {
        case GESTURE_MODE_MISSION_CONTROL: {
            if (server->mission_control && server->mission_control->ws_gesture_active) {
                // If during a workspace swipe inside Mission Control the user pulls downwards to close,
                // seamlessly transition to closing Mission Control instead of getting trapped in horizontal swipe!
                if (delta_y > 45.0 && fabs(delta_y) > fabs(delta_x) * 1.2) {
                    server->mission_control->ws_gesture_active = false;
                    server->mission_control->ws_slide_offset = 0.0;
                    server->gesture_is_closing = true;
                    server->gesture_start_progress = 1.0;
                } else {
                    mission_control_ws_gesture_update(server->mission_control, delta_x);
                    break;
                }
            }
            double p;
            if (server->gesture_is_closing) {
                p = server->gesture_start_progress - (fabs(delta_y) * sens) / 380.0;
            } else {
                p = (fabs(delta_y) * sens) / 380.0;
            }
            if (p < 0.0) p = rubber_band_calculate(p, 0.25);
            else if (p > 1.0) p = 1.0 + rubber_band_calculate(p - 1.0, 0.25);
            server->gesture_progress = p;
            mission_control_update_progress(server->mission_control, p);
            break;
        }
        case GESTURE_MODE_WORKSPACE_CAROUSEL: {
            int screen_w = server->screen_width > 0 ? server->screen_width : 1920;

            // Reference pixels -> screen pixels, then the fluid gain that
            // lets a short swipe move a whole space.
            double eff_sens = fmax(sens, 0.85);
            double ref_to_screen = (double)screen_w / GESTURE_REFERENCE_PX;
            double offset = server->gesture_base_offset +
                            delta_x * eff_sens * WORKSPACE_GESTURE_GAIN * ref_to_screen;

            // Elastic resistance applies to the overshoot only. Compressing the
            // whole carousel offset (the old behaviour) made the first and last
            // workspaces lurch sideways while the fingers were still down.
            int num_ws = server->num_workspaces > 0 ? server->num_workspaces : DEFAULT_WORKSPACES;
            double max_offset = (double)server->current_workspace * screen_w;
            double min_offset =
                (double)(server->current_workspace - (num_ws - 1)) * screen_w;
            double limit = server->config.rubber_band_limit;

            if (offset > max_offset) {
                offset = max_offset + rubber_band_calculate(offset - max_offset, limit);
            } else if (offset < min_offset) {
                offset = min_offset + rubber_band_calculate(offset - min_offset, limit);
            }

            server->workspace_offset = offset;
            server_update_workspace_positions(server);
            break;
        }
        case GESTURE_MODE_LAUNCHPAD: {
            double p;
            if (server->gesture_is_closing) {
                // Pinching OUT (scale > 1.0) reduces progress towards 0.0
                p = server->gesture_start_progress - (scale - 1.0) / 0.35;
            } else {
                // Pinching IN (scale < 1.0) increases progress towards 1.0
                p = (1.0 - scale) / 0.35;
            }
            if (p < 0.0) p = 0.0;
            if (p > 1.0) p = 1.0 + rubber_band_calculate(p - 1.0, 0.2);
            server->gesture_progress = p;
            launchpad_update_progress(server->launchpad, p);
            break;
        }
        case GESTURE_MODE_SHOW_DESKTOP: {
            double p = (scale - 1.0) / 0.35;
            if (p < 0.0) p = 0.0;
            if (p > 1.0) p = 1.0;
            server->gesture_progress = p;

            // Scatter windows radially away from screen center
            aurade_view_t *view;
            wl_list_for_each(view, &server->views, link) {
                if (view->workspace == server->current_workspace) {
                    double center_x = view->x + view->width / 2.0;
                    double center_y = view->y + view->height / 2.0;
                    double dir_x = (center_x >= server->screen_width / 2.0) ? 1.0 : -1.0;
                    double dir_y = (center_y >= server->screen_height / 2.0) ? 1.0 : -1.0;
                    double offset_x = dir_x * server->screen_width * 0.7 * p;
                    double offset_y = dir_y * server->screen_height * 0.7 * p;
                    wlr_scene_node_set_position(&view->scene_tree->node, view->x + offset_x, view->y + offset_y);
                    view_update_workspace_clip(view);
                }
            }
            break;
        }
        case GESTURE_MODE_CONTROL_CENTER: {
            double p = (-delta_x * sens) / 330.0;
            if (p < 0.0) p = 0.0;
            if (p > 1.0) p = 1.0;
            server->gesture_progress = p;
            control_center_update_progress(server->control_center, p);
            break;
        }
        default:
            break;
    }
    schedule_all_outputs(server);
}

void server_handle_gesture_end(aurade_server_t *server, bool cancelled, double velocity_x, double velocity_y) {
    if (!server->gesture_in_progress) return;
    server->gesture_in_progress = false;

    double snap_thresh = server->config.snap_threshold;
    double sens = server->config.sensitivity > 0.0 ? server->config.sensitivity : 1.0;

    if (server->gesture_mode == GESTURE_MODE_MISSION_CONTROL &&
        server->mission_control && server->mission_control->ws_gesture_active) {
        mission_control_ws_gesture_end(server->mission_control, cancelled, velocity_x);
        if (server->gesture_is_closing || server->gesture_progress < 0.85) {
            spring_simulation_start(&server->gesture_spring, &server->config.spring,
                                    server->gesture_progress, 0.0, 0.0);
            server->gesture_animating = true;
            server->gesture_is_closing = true;
        } else if (server->gesture_progress < 0.999) {
            spring_simulation_start(&server->gesture_spring, &server->config.spring,
                                    server->gesture_progress, 1.0, 0.0);
            server->gesture_animating = true;
            server->gesture_is_closing = false;
        }
        return;
    }

    // The configured flick speed is expressed in reference pixels per second.
    // Converting it to "progress per second" makes the same flick feel the same
    // for a 380 px overlay, the 330 px Control Center and the full-screen
    // workspace carousel. Before this, the value was read and then ignored:
    // every release above 266 px/s counted as a flick.
    double flick_px = server->config.flick_velocity_threshold;
    if (flick_px <= 1.0) flick_px = 700.0;

    if (server->gesture_mode == GESTURE_MODE_WORKSPACE_CAROUSEL) {
        int screen_w = server->screen_width > 0 ? server->screen_width : 1920;
        double eff_sens = fmax(sens, 0.85);
        double ref_to_screen = (double)screen_w / GESTURE_REFERENCE_PX;
        double offset = server->workspace_offset;

        double ws_flick_px = 420.0;
        double ws_snap = fmin(snap_thresh > 0.0 ? snap_thresh : 0.16, 0.18);

        // The carousel can be grabbed mid-transition, so decide from its
        // continuous position rather than assuming offset is zero-relative.
        // floor(p) / ceil(p) are the two spaces the carousel is between.
        double p = server->current_workspace - offset / (double)screen_w;
        int lower = (int)floor(p);
        int upper = lower + 1;

        int target_workspace = server->current_workspace;
        if (cancelled) {
            // An aborted gesture (device lost, dropped events) must not finish
            // the transition by accident: spring back to the anchored space.
        } else if (velocity_x < -ws_flick_px) {
            // Flicking left advances to the space on the right.
            target_workspace = upper;
        } else if (velocity_x > ws_flick_px) {
            // Flicking right settles down onto the space on the left.
            target_workspace = lower;
        } else if (p >= server->current_workspace) {
            // Slow release: use the same threshold relative to the workspace
            // the gesture was anchored to.
            if (p - server->current_workspace >= ws_snap) {
                target_workspace = server->current_workspace + 1;
            }
        } else {
            if (server->current_workspace - p >= ws_snap) {
                target_workspace = server->current_workspace - 1;
            }
        }

        // A single gesture moves at most one space.
        if (target_workspace > server->current_workspace + 1) {
            target_workspace = server->current_workspace + 1;
        }
        if (target_workspace < server->current_workspace - 1) {
            target_workspace = server->current_workspace - 1;
        }
        if (target_workspace < 0) target_workspace = 0;
        int num_ws = server->num_workspaces > 0 ? server->num_workspaces : DEFAULT_WORKSPACES;
        if (target_workspace >= num_ws) target_workspace = num_ws - 1;

        int old_ws = server->current_workspace;
        int diff = target_workspace - server->current_workspace;
        double new_offset = offset + ((double)diff * screen_w);
        server->current_workspace = target_workspace;
        server->workspace_offset = new_offset;

        // Hand the spring the velocity the carousel actually had on screen.
        double offset_velocity = velocity_x * eff_sens * WORKSPACE_GESTURE_GAIN * ref_to_screen;

        spring_config_t ws_cfg = server->config.spring;
        ws_cfg.position_threshold = 0.5;
        ws_cfg.velocity_threshold = 1.0;
        spring_simulation_start(&server->workspace_spring, &ws_cfg,
                                new_offset, 0.0, offset_velocity);
        server->workspace_animating = true;
        server->gesture_base_offset = 0.0;
        server->gesture_mode = GESTURE_MODE_IDLE;
        server_update_workspace_positions(server);
        if (server->dock) dock_update_visibility(server->dock);
        if (server->topbar) topbar_update_visibility(server->topbar);
        if (old_ws != target_workspace) {
            if (server->widgets) widgets_unfocus(server->widgets);
            server_workspace_auto_focus(server);
        }
        return;
    }

    // Single-axis progress spring animations
    double cur_p = server->gesture_progress;
    double target_p = 0.0;
    double vel = 0.0;
    double completion_px = GESTURE_FLICK_REFERENCE;

    if (server->gesture_mode == GESTURE_MODE_MISSION_CONTROL) {
        completion_px = 380.0;
        vel = -velocity_y / completion_px;
    } else if (server->gesture_mode == GESTURE_MODE_CONTROL_CENTER) {
        completion_px = 330.0;
        vel = -velocity_x / completion_px;
    } else if (server->gesture_mode == GESTURE_MODE_LAUNCHPAD) {
        // Pinch velocity is folded into the progress already; a quick release
        // past the snap threshold is what opens or closes Launchpad.
        vel = 0.0;
    }

    if (!cancelled) {
        double flick_progress = flick_px / completion_px;

        if (server->gesture_is_closing) {
            bool flick_closed = (vel < -flick_progress * 0.35);
            bool flick_reopen = (vel > flick_progress * 0.5);
            if (flick_closed || cur_p <= 0.70) {
                target_p = 0.0;
            } else if (flick_reopen || cur_p > 0.85) {
                target_p = 1.0;
            } else {
                target_p = 0.0;
            }
        } else {
            bool flick_open = (vel > flick_progress * 0.4);
            bool flick_close = (vel < -flick_progress * 0.4);
            if (cur_p >= snap_thresh || flick_open) {
                target_p = 1.0;
            } else if (flick_close) {
                target_p = 0.0;
            } else {
                target_p = 0.0;
            }
        }
    } else {
        if (server->gesture_is_closing) {
            target_p = (cur_p <= 0.40) ? 0.0 : 1.0;
        } else {
            target_p = (cur_p >= 0.60) ? 1.0 : 0.0;
        }
    }

    spring_simulation_start(&server->gesture_spring, &server->config.spring,
                            cur_p, target_p, vel);
    server->gesture_animating = true;
    schedule_all_outputs(server);
}

// -------------------------------------------------------------
// Hardware Media Controls (Volume & Brightness)
// -------------------------------------------------------------

static bool run_command_capture(const char *cmd, char *out, size_t size) {
    if (!out || size < 2) return false;
    out[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if (!fp) return false;
    size_t n = fread(out, 1, size - 1, fp);
    out[n] = '\0';
    int status = pclose(fp);
    if (status != 0 || n == 0) return false;
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' ' || out[n - 1] == '\t')) {
        out[--n] = '\0';
    }
    return true;
}

static bool query_hardware_volume(double *out_vol, bool *out_muted) {
    char buf[256];
    if (run_command_capture("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", buf, sizeof(buf))) {
        double v = 0.0;
        if (sscanf(buf, "Volume: %lf", &v) == 1) {
            if (v < 0.0) v = 0.0;
            if (v > 1.0) v = 1.0;
            if (out_vol) *out_vol = v;
            if (out_muted) *out_muted = (strstr(buf, "[MUTED]") != NULL);
            return true;
        }
    }
    if (run_command_capture("pactl get-sink-volume @DEFAULT_SINK@ 2>/dev/null", buf, sizeof(buf))) {
        char *pct = strchr(buf, '%');
        if (pct) {
            const char *p = pct;
            while (p > buf && (isdigit((unsigned char)p[-1]) || p[-1] == ' ')) p--;
            int val = atoi(p);
            if (val < 0) val = 0;
            if (val > 100) val = 100;
            if (out_vol) *out_vol = val / 100.0;
            bool muted = false;
            char mute_buf[128];
            if (run_command_capture("pactl get-sink-mute @DEFAULT_SINK@ 2>/dev/null", mute_buf, sizeof(mute_buf))) {
                muted = (strstr(mute_buf, "yes") != NULL);
            }
            if (out_muted) *out_muted = muted;
            return true;
        }
    }
    return false;
}

static bool query_hardware_default_sink(char *out_sink, size_t max_len) {
    if (!out_sink || max_len == 0) return false;
    out_sink[0] = '\0';
    if (run_command_capture("pactl get-default-sink 2>/dev/null", out_sink, max_len)) {
        size_t len = strlen(out_sink);
        while (len > 0 && (out_sink[len - 1] == '\n' || out_sink[len - 1] == '\r' || out_sink[len - 1] == ' ')) {
            out_sink[--len] = '\0';
        }
        return len > 0;
    }
    return false;
}

static bool query_hardware_brightness(double *out_br) {
    DIR *dir = opendir("/sys/class/backlight");
    if (dir) {
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL) {
            if (entry->d_name[0] == '.') continue;
            char b_path[512], m_path[512];
            snprintf(b_path, sizeof(b_path), "/sys/class/backlight/%s/brightness", entry->d_name);
            snprintf(m_path, sizeof(m_path), "/sys/class/backlight/%s/max_brightness", entry->d_name);
            FILE *fb = fopen(b_path, "r");
            FILE *fm = fopen(m_path, "r");
            if (fb && fm) {
                long cur = 0, max = 0;
                if (fscanf(fb, "%ld", &cur) == 1 && fscanf(fm, "%ld", &max) == 1 && max > 0) {
                    fclose(fb);
                    fclose(fm);
                    closedir(dir);
                    double val = (double)cur / (double)max;
                    if (val < 0.01) val = 0.01;
                    if (val > 1.0) val = 1.0;
                    if (out_br) *out_br = val;
                    return true;
                }
            }
            if (fb) fclose(fb);
            if (fm) fclose(fm);
        }
        closedir(dir);
    }

    char buf[256];
    if (run_command_capture("brightnessctl -m 2>/dev/null", buf, sizeof(buf))) {
        char *pct = strchr(buf, '%');
        if (pct) {
            const char *p = pct;
            while (p > buf && (isdigit((unsigned char)p[-1]) || p[-1] == ' ')) p--;
            int val = atoi(p);
            if (val < 1) val = 1;
            if (val > 100) val = 100;
            if (out_br) *out_br = val / 100.0;
            return true;
        }
    }
    return false;
}

// Asynchronous coalesced audio volume/mute worker so media keys NEVER block
// the Wayland compositor main loop (eliminates video stutter on volume change).
static pthread_mutex_t g_vol_mtx = PTHREAD_MUTEX_INITIALIZER;
static bool g_vol_worker_running = false;
static bool g_vol_pending = false;
static double g_vol_target = 0.5;
static bool g_vol_muted_target = false;
static bool g_vol_set_level = false;

static void *vol_apply_worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_vol_mtx);
        if (!g_vol_pending) {
            g_vol_worker_running = false;
            pthread_mutex_unlock(&g_vol_mtx);
            return NULL;
        }
        double target = g_vol_target;
        bool muted = g_vol_muted_target;
        bool set_level = g_vol_set_level;
        g_vol_pending = false;
        g_vol_set_level = false;
        pthread_mutex_unlock(&g_vol_mtx);

        char cmd[256];
        if (set_level) {
            int pct = (int)round(target * 100.0);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            snprintf(cmd, sizeof(cmd),
                     "wpctl set-mute @DEFAULT_AUDIO_SINK@ %d 2>/dev/null || pactl set-sink-mute @DEFAULT_SINK@ %d 2>/dev/null; "
                     "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %.2f 2>/dev/null || pactl set-sink-volume @DEFAULT_SINK@ %d%% 2>/dev/null",
                     muted ? 1 : 0, muted ? 1 : 0, target, pct);
        } else {
            snprintf(cmd, sizeof(cmd),
                     "wpctl set-mute @DEFAULT_AUDIO_SINK@ %d 2>/dev/null || pactl set-sink-mute @DEFAULT_SINK@ %d 2>/dev/null",
                     muted ? 1 : 0, muted ? 1 : 0);
        }
        int rc = system(cmd);
        (void)rc;
    }
}

static void vol_queue_async(double target_vol, bool muted, bool set_level) {
    pthread_mutex_lock(&g_vol_mtx);
    g_vol_target = target_vol;
    g_vol_muted_target = muted;
    if (set_level) g_vol_set_level = true;
    g_vol_pending = true;
    if (!g_vol_worker_running) {
        g_vol_worker_running = true;
        pthread_t tid;
        if (pthread_create(&tid, NULL, vol_apply_worker, NULL) == 0) {
            pthread_detach(tid);
        } else {
            g_vol_worker_running = false;
        }
    }
    pthread_mutex_unlock(&g_vol_mtx);
}

void server_adjust_volume(aurade_server_t *server, double delta) {
    if (!server) return;
    double vol = session_state_get_sink_volume(&server->state, server->current_audio_sink, server->state.volume);
    if (vol < 0.0) vol = 0.0;
    if (vol > 1.0) vol = 1.0;

    vol += delta;
    if (vol < 0.0) vol = 0.0;
    if (vol > 1.0) vol = 1.0;
    // Snap cleanly to integer percent
    vol = round(vol * 100.0) / 100.0;

    bool muted = (delta > 0) ? false : server->state.volume_muted;

    session_state_set_sink_volume(&server->state, server->current_audio_sink, vol, muted);
    if (server->osd) {
        osd_show_volume(server->osd, vol, muted);
    }
    if (server->control_center) {
        control_center_sync_audio(server->control_center, vol, muted);
    }
    schedule_all_outputs(server);

    vol_queue_async(vol, muted, true);
}

void server_toggle_mute(aurade_server_t *server) {
    if (!server) return;
    double vol = session_state_get_sink_volume(&server->state, server->current_audio_sink, server->state.volume);
    if (vol < 0.0) vol = 0.0;
    if (vol > 1.0) vol = 1.0;
    bool muted = !server->state.volume_muted;

    session_state_set_sink_volume(&server->state, server->current_audio_sink, vol, muted);
    if (server->osd) {
        osd_show_volume(server->osd, vol, muted);
    }
    if (server->control_center) {
        control_center_sync_audio(server->control_center, vol, muted);
    }
    schedule_all_outputs(server);

    vol_queue_async(vol, muted, false);
}

void server_adjust_brightness(aurade_server_t *server, double delta) {
    if (!server) return;
    int step = (int)round(fabs(delta) * 100.0);
    if (step < 1) step = 5;

    char cmd[128];
    if (delta > 0) {
        snprintf(cmd, sizeof(cmd), "brightnessctl set +%d%% 2>/dev/null", step);
    } else {
        snprintf(cmd, sizeof(cmd), "brightnessctl set %d%%- 2>/dev/null", step);
    }
    int rc = system(cmd);
    (void)rc;

    double br = 0.5;
    if (query_hardware_brightness(&br)) {
        session_state_set_brightness(&server->state, br);
        if (server->osd) {
            osd_show_brightness(server->osd, br);
        }
        if (server->control_center) {
            control_center_sync_brightness(server->control_center, br);
        }
        schedule_all_outputs(server);
    }
}

void server_check_audio_sink(aurade_server_t *server) {
    if (!server) return;
    char def_sink[128] = "";
    if (!query_hardware_default_sink(def_sink, sizeof(def_sink))) return;

    double cur_vol = 0.0;
    bool cur_muted = false;
    if (!query_hardware_volume(&cur_vol, &cur_muted)) return;

    bool sink_changed = (def_sink[0] != '\0' && strcmp(def_sink, server->current_audio_sink) != 0);
    bool is_bluetooth = (strstr(def_sink, "bluez") != NULL);

    if (sink_changed) {
        fprintf(stderr, "[AuraDE] Audio sink changed: '%s' -> '%s' (initial vol=%.2f)\n",
                server->current_audio_sink, def_sink, cur_vol);
        strncpy(server->current_audio_sink, def_sink, sizeof(server->current_audio_sink));

        double saved_vol = session_state_get_sink_volume(&server->state, def_sink, -1.0);
        double target_vol = 0.0;
        if (saved_vol >= 0.01) {
            target_vol = saved_vol;
        } else {
            // New device/earbuds: use remembered general volume or cap at 0.30 for safety!
            target_vol = (server->state.volume >= 0.01 && server->state.volume <= 0.50) ? server->state.volume : 0.30;
            if (is_bluetooth && target_vol > 0.35) target_vol = 0.30;
        }

        // If the new sink is at 100% (earbuds!) or noticeably differs from target, clamp immediately
        if (cur_vol > 0.85 || fabs(cur_vol - target_vol) > 0.05) {
            fprintf(stderr, "[AuraDE] Ear-Protection: Setting volume to %.0f%% for sink '%s'\n",
                    target_vol * 100.0, def_sink);
            int vol_pct = (int)lround(target_vol * 100.0);
            char cmd[256];
            snprintf(cmd, sizeof(cmd),
                     "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %d%% 2>/dev/null || pactl set-sink-volume @DEFAULT_SINK@ %d%% 2>/dev/null",
                     vol_pct, vol_pct);
            int rc = system(cmd);
            (void)rc;
            cur_vol = target_vol;
            if (is_bluetooth && server->osd) {
                osd_show_volume(server->osd, target_vol, false);
            }
        }
        session_state_set_sink_volume(&server->state, def_sink, cur_vol, cur_muted);
        if (server->control_center) {
            control_center_sync_audio(server->control_center, cur_vol, cur_muted);
        }
        schedule_all_outputs(server);
    } else if (is_bluetooth && cur_vol > 0.98) {
        // Bluetooth AVRCP / PipeWire sudden jump to 100% bug protection
        double saved_vol = session_state_get_sink_volume(&server->state, def_sink, server->state.volume);
        if (saved_vol < 0.80) {
            fprintf(stderr, "[AuraDE] Ear-Protection: Clamping runaway Bluetooth volume (100%% -> %.0f%%)\n",
                    saved_vol * 100.0);
            int vol_pct = (int)lround(saved_vol * 100.0);
            char cmd[256];
            snprintf(cmd, sizeof(cmd),
                     "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %d%% 2>/dev/null || pactl set-sink-volume @DEFAULT_SINK@ %d%% 2>/dev/null",
                     vol_pct, vol_pct);
            int rc = system(cmd);
            (void)rc;
            cur_vol = saved_vol;
            if (server->osd) osd_show_volume(server->osd, cur_vol, cur_muted);
            if (server->control_center) control_center_sync_audio(server->control_center, cur_vol, cur_muted);
            schedule_all_outputs(server);
        }
    }
}

void server_restore_hardware_state(aurade_server_t *server) {
    if (!server) return;
    session_state_load(&server->state);

    // 1. Restore Brightness
    int br_pct = (int)lround(server->state.brightness * 100.0);
    if (br_pct < 1) br_pct = 1;
    if (br_pct > 100) br_pct = 100;
    char br_cmd[128];
    snprintf(br_cmd, sizeof(br_cmd), "brightnessctl set %d%% 2>/dev/null", br_pct);
    int rc = system(br_cmd);
    (void)rc;
    if (server->control_center) {
        control_center_sync_brightness(server->control_center, server->state.brightness);
    }

    // 2. Restore Volume & detect current sink
    char def_sink[128] = "";
    if (query_hardware_default_sink(def_sink, sizeof(def_sink))) {
        strncpy(server->current_audio_sink, def_sink, sizeof(server->current_audio_sink));
    }
    double target_vol = session_state_get_sink_volume(&server->state, server->current_audio_sink, server->state.volume);
    if (target_vol < 0.01) target_vol = 0.30;
    if (strstr(server->current_audio_sink, "bluez") && target_vol > 0.40) {
        target_vol = 0.30; // Extra safety cap for bluetooth earbuds on relogin
    }
    int vol_pct = (int)lround(target_vol * 100.0);
    char vol_cmd[256];
    snprintf(vol_cmd, sizeof(vol_cmd),
             "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %d%% 2>/dev/null || pactl set-sink-volume @DEFAULT_SINK@ %d%% 2>/dev/null; "
             "wpctl set-mute @DEFAULT_AUDIO_SINK@ %d 2>/dev/null || pactl set-sink-mute @DEFAULT_SINK@ %d 2>/dev/null",
             vol_pct, vol_pct, server->state.volume_muted ? 1 : 0, server->state.volume_muted ? 1 : 0);
    rc = system(vol_cmd);
    (void)rc;
    if (server->control_center) {
        control_center_sync_audio(server->control_center, target_vol, server->state.volume_muted);
    }
}

static int audio_subscribe_handler(int fd, uint32_t mask, void *data) {
    (void)mask;
    aurade_server_t *server = data;
    char buf[1024];
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        // Ignore high-frequency "Event 'change' on sink" volume ticks (e.g. while dragging
        // the volume slider) which would otherwise synchronously fork pactl/wpctl on every tick!
        if (strstr(buf, "on server") || strstr(buf, "'new' on sink") ||
            strstr(buf, "'remove' on sink") || strstr(buf, "on card")) {
            server_check_audio_sink(server);
        }
    }
    return 0;
}

static void server_init_audio_monitor(aurade_server_t *server, struct wl_event_loop *loop) {
    server->audio_subscribe_fd = -1;
    server->audio_subscribe_pid = -1;
    server->audio_subscribe_source = NULL;

    int pipefd[2];
    if (pipe2(pipefd, O_NONBLOCK | O_CLOEXEC) < 0) return;

    pid_t pid = fork();
    if (pid == 0) {
        close(pipefd[0]);
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[1]);
        int null_fd = open("/dev/null", O_WRONLY);
        if (null_fd >= 0) {
            dup2(null_fd, STDERR_FILENO);
            close(null_fd);
        }
        execlp("pactl", "pactl", "subscribe", (char *)NULL);
        _exit(1);
    } else if (pid > 0) {
        close(pipefd[1]);
        server->audio_subscribe_pid = pid;
        server->audio_subscribe_fd = pipefd[0];
        server->audio_subscribe_source = wl_event_loop_add_fd(loop, pipefd[0],
                                                              WL_EVENT_READABLE,
                                                              audio_subscribe_handler,
                                                              server);
        server_check_audio_sink(server);
    } else {
        close(pipefd[0]);
        close(pipefd[1]);
    }
}

typedef struct {
    aurade_server_t *server;
    GDBusConnection *bus;
    int inhibit_fd;
} sleep_monitor_ctx_t;

static int sleep_acquire_inhibitor_for(GDBusConnection *bus, const char *what, const char *why, const char *mode) {
    if (!bus) return -1;
    GUnixFDList *fd_list = NULL;
    GVariant *res = g_dbus_connection_call_with_unix_fd_list_sync(
        bus,
        "org.freedesktop.login1",
        "/org/freedesktop/login1",
        "org.freedesktop.login1.Manager",
        "Inhibit",
        g_variant_new("(ssss)", what, "AuraDE", why, mode),
        G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        NULL,
        &fd_list,
        NULL,
        NULL);
    int fd = -1;
    if (res) {
        gint32 idx = 0;
        g_variant_get(res, "(h)", &idx);
        if (fd_list && idx >= 0 && idx < g_unix_fd_list_get_length(fd_list)) {
            fd = g_unix_fd_list_get(fd_list, idx, NULL);
        }
        g_variant_unref(res);
    }
    if (fd_list) g_object_unref(fd_list);
    return fd;
}

static int sleep_acquire_inhibitor(GDBusConnection *bus) {
    return sleep_acquire_inhibitor_for(bus, "sleep", "Lock screen before sleep", "delay");
}

static void sleep_notify_main(aurade_server_t *server, char cmd) {
    if (!server || server->sleep_pipe_fd[1] < 0) return;
    ssize_t r = write(server->sleep_pipe_fd[1], &cmd, 1);
    (void)r;
}

static void on_login1_prepare_for_sleep(GDBusConnection *conn,
                                        const gchar *sender_name,
                                        const gchar *object_path,
                                        const gchar *interface_name,
                                        const gchar *signal_name,
                                        GVariant *parameters,
                                        gpointer user_data) {
    (void)conn; (void)sender_name; (void)object_path;
    (void)interface_name; (void)signal_name;
    sleep_monitor_ctx_t *ctx = user_data;
    if (!ctx || !parameters) return;

    gboolean going_to_sleep = FALSE;
    g_variant_get(parameters, "(b)", &going_to_sleep);
    if (going_to_sleep) {
        sleep_notify_main(ctx->server, 'L');
        // Allow the compositor main loop a brief moment to render the lockscreen
        g_usleep(120000);
        if (ctx->inhibit_fd >= 0) {
            close(ctx->inhibit_fd);
            ctx->inhibit_fd = -1;
        }
    } else {
        sleep_notify_main(ctx->server, 'W');
        if (ctx->inhibit_fd < 0) {
            ctx->inhibit_fd = sleep_acquire_inhibitor(ctx->bus);
        }
    }
}

static void on_login1_session_signal(GDBusConnection *conn,
                                     const gchar *sender_name,
                                     const gchar *object_path,
                                     const gchar *interface_name,
                                     const gchar *signal_name,
                                     GVariant *parameters,
                                     gpointer user_data) {
    (void)conn; (void)sender_name; (void)object_path;
    (void)interface_name; (void)parameters;
    sleep_monitor_ctx_t *ctx = user_data;
    if (!ctx || !signal_name) return;

    if (strcmp(signal_name, "Lock") == 0) {
        sleep_notify_main(ctx->server, 'S');
    } else if (strcmp(signal_name, "Unlock") == 0) {
        sleep_notify_main(ctx->server, 'U');
    }
}

static void *sleep_monitor_thread(void *arg) {
    aurade_server_t *server = arg;
    GMainContext *gctx = g_main_context_new();
    g_main_context_push_thread_default(gctx);
    GMainLoop *loop = g_main_loop_new(gctx, FALSE);
    server->sleep_loop = loop;

    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (!bus) {
        fprintf(stderr, "[AuraDE] Sleep monitor: system D-Bus unavailable\n");
        server->sleep_loop = NULL;
        g_main_loop_unref(loop);
        g_main_context_pop_thread_default(gctx);
        g_main_context_unref(gctx);
        return NULL;
    }

    sleep_monitor_ctx_t ctx = {
        .server = server,
        .bus = bus,
        .inhibit_fd = sleep_acquire_inhibitor(bus),
    };
    int power_inhibit_fd = sleep_acquire_inhibitor_for(bus, "handle-power-key", "AuraDE handles power button", "block");

    guint sub_sleep = g_dbus_connection_signal_subscribe(
        bus,
        "org.freedesktop.login1",
        "org.freedesktop.login1.Manager",
        "PrepareForSleep",
        "/org/freedesktop/login1",
        NULL,
        G_DBUS_SIGNAL_FLAGS_NONE,
        on_login1_prepare_for_sleep,
        &ctx,
        NULL);

    char session_path[256] = "/org/freedesktop/login1/session/auto";
    GVariant *sres = g_dbus_connection_call_sync(
        bus,
        "org.freedesktop.login1",
        "/org/freedesktop/login1",
        "org.freedesktop.login1.Manager",
        "GetSessionByPID",
        g_variant_new("(u)", (guint32)getpid()),
        G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE,
        2000,
        NULL,
        NULL);
    if (sres) {
        const gchar *opath = NULL;
        g_variant_get(sres, "(&o)", &opath);
        if (opath && *opath) {
            snprintf(session_path, sizeof(session_path), "%s", opath);
        }
        g_variant_unref(sres);
    }

    guint sub_lock = g_dbus_connection_signal_subscribe(
        bus,
        "org.freedesktop.login1",
        "org.freedesktop.login1.Session",
        "Lock",
        session_path,
        NULL,
        G_DBUS_SIGNAL_FLAGS_NONE,
        on_login1_session_signal,
        &ctx,
        NULL);

    guint sub_unlock = g_dbus_connection_signal_subscribe(
        bus,
        "org.freedesktop.login1",
        "org.freedesktop.login1.Session",
        "Unlock",
        session_path,
        NULL,
        G_DBUS_SIGNAL_FLAGS_NONE,
        on_login1_session_signal,
        &ctx,
        NULL);

    g_main_loop_run(loop);

    if (sub_sleep) g_dbus_connection_signal_unsubscribe(bus, sub_sleep);
    if (sub_lock) g_dbus_connection_signal_unsubscribe(bus, sub_lock);
    if (sub_unlock) g_dbus_connection_signal_unsubscribe(bus, sub_unlock);
    if (ctx.inhibit_fd >= 0) close(ctx.inhibit_fd);
    if (power_inhibit_fd >= 0) close(power_inhibit_fd);
    g_object_unref(bus);

    server->sleep_loop = NULL;
    g_main_loop_unref(loop);
    g_main_context_pop_thread_default(gctx);
    g_main_context_unref(gctx);
    return NULL;
}

static int on_sleep_pipe_readable(int fd, uint32_t mask, void *data) {
    (void)mask;
    aurade_server_t *server = data;
    char buf[64];
    ssize_t n;
    bool flushed = false;
    while ((n = read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == 'L' || buf[i] == 'W') {
                server_lock_screen_immediate(server);
                flushed = true;
            } else if (buf[i] == 'S') {
                server_lock_screen(server);
                flushed = true;
            } else if (buf[i] == 'U') {
                server_unlock_screen(server);
                flushed = true;
            }
        }
    }
    if (flushed && server && server->wl_display) {
        wl_display_flush_clients(server->wl_display);
    }
    return 0;
}

static void server_init_sleep_monitor(aurade_server_t *server, struct wl_event_loop *loop) {
    server->sleep_pipe_fd[0] = -1;
    server->sleep_pipe_fd[1] = -1;
    if (pipe2(server->sleep_pipe_fd, O_NONBLOCK | O_CLOEXEC) < 0) return;

    server->sleep_pipe_source = wl_event_loop_add_fd(
        loop, server->sleep_pipe_fd[0], WL_EVENT_READABLE, on_sleep_pipe_readable, server);
    if (!server->sleep_pipe_source) {
        close(server->sleep_pipe_fd[0]);
        close(server->sleep_pipe_fd[1]);
        server->sleep_pipe_fd[0] = -1;
        server->sleep_pipe_fd[1] = -1;
        return;
    }

    if (pthread_create(&server->sleep_thread, NULL, sleep_monitor_thread, server) == 0) {
        server->sleep_thread_running = true;
    } else {
        wl_event_source_remove(server->sleep_pipe_source);
        server->sleep_pipe_source = NULL;
        close(server->sleep_pipe_fd[0]);
        close(server->sleep_pipe_fd[1]);
        server->sleep_pipe_fd[0] = -1;
        server->sleep_pipe_fd[1] = -1;
    }
}

static void server_finish_sleep_monitor(aurade_server_t *server) {
    if (server->sleep_loop) {
        g_main_loop_quit((GMainLoop *)server->sleep_loop);
    }
    if (server->sleep_thread_running) {
        pthread_join(server->sleep_thread, NULL);
        server->sleep_thread_running = false;
    }
    if (server->sleep_pipe_source) {
        wl_event_source_remove(server->sleep_pipe_source);
        server->sleep_pipe_source = NULL;
    }
    if (server->sleep_pipe_fd[0] >= 0) {
        close(server->sleep_pipe_fd[0]);
        server->sleep_pipe_fd[0] = -1;
    }
    if (server->sleep_pipe_fd[1] >= 0) {
        close(server->sleep_pipe_fd[1]);
        server->sleep_pipe_fd[1] = -1;
    }
}

void server_tick_animations(aurade_server_t *server, double dt) {
    // 1. Workspace Carousel Spring Animation
    if (server->workspace_animating) {
        server_step_workspace_spring(server, dt);
    }

    // 2. Overlay Gestures Spring Animation
    if (server->gesture_animating) {
        bool active = spring_simulation_step(&server->gesture_spring, dt);
        double p = server->gesture_spring.current_pos;
        server->gesture_progress = p;

        switch (server->gesture_mode) {
            case GESTURE_MODE_MISSION_CONTROL:
                mission_control_update_progress(server->mission_control, p);
                if (!active) {
                    server->gesture_animating = false;
                    server->gesture_is_closing = false;
                    mission_control_end(server->mission_control, p > 0.5);
                    if (p <= 0.5) {
                        server->gesture_mode = GESTURE_MODE_IDLE;
                        server->gesture_progress = 0.0;
                    } else {
                        server->gesture_progress = 1.0;
                    }
                }
                break;
            case GESTURE_MODE_LAUNCHPAD:
                launchpad_update_progress(server->launchpad, p);
                if (!active) {
                    server->gesture_animating = false;
                    server->gesture_is_closing = false;
                    launchpad_end(server->launchpad, p > 0.5);
                    if (p <= 0.5) {
                        server->gesture_mode = GESTURE_MODE_IDLE;
                        server->gesture_progress = 0.0;
                    } else {
                        server->gesture_progress = 1.0;
                    }
                }
                break;
            case GESTURE_MODE_SHOW_DESKTOP: {
                aurade_view_t *view;
                wl_list_for_each(view, &server->views, link) {
                    if (view->workspace == server->current_workspace) {
                        double cx = view->x + view->width / 2.0;
                        double cy = view->y + view->height / 2.0;
                        double dir_x = (cx >= server->screen_width / 2.0) ? 1.0 : -1.0;
                        double dir_y = (cy >= server->screen_height / 2.0) ? 1.0 : -1.0;
                        wlr_scene_node_set_position(&view->scene_tree->node,
                                                    view->x + dir_x * server->screen_width * 0.7 * p,
                                                    view->y + dir_y * server->screen_height * 0.7 * p);
                    }
                }
                if (!active) {
                    server->gesture_animating = false;
                    if (p <= 0.5) server->gesture_mode = GESTURE_MODE_IDLE;
                }
                break;
            }
            case GESTURE_MODE_CONTROL_CENTER:
                control_center_update_progress(server->control_center, p);
                if (!active) {
                    server->gesture_animating = false;
                    control_center_end(server->control_center, p > 0.5);
                    if (p <= 0.5) server->gesture_mode = GESTURE_MODE_IDLE;
                }
                break;
            default:
                server->gesture_animating = false;
                break;
        }

        if (!active) {
            server_update_blur_config(server);
        }
    }

    // 2.5 System-wide Kinetic Wheel Scrolling
    if (server->wheel_scrolling_y || server->wheel_scrolling_x) {
        server->wheel_last_time_msec += (uint32_t)fmax(1.0, lround(dt * 1000.0));
        double decay = exp(-8.5 * dt);
        bool sent_axis = false;

        if (server->wheel_scrolling_y) {
            double step = server->wheel_vel_y * dt;
            server->wheel_vel_y *= decay;
            if (fabs(server->wheel_vel_y) < 4.0) {
                server->wheel_vel_y = 0.0;
                server->wheel_scrolling_y = false;
                wlr_seat_pointer_notify_axis(server->seat, server->wheel_last_time_msec,
                                             WL_POINTER_AXIS_VERTICAL_SCROLL,
                                             0.0, 0, WL_POINTER_AXIS_SOURCE_CONTINUOUS,
                                             WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
                sent_axis = true;
            } else if (fabs(step) > 0.01) {
                wlr_seat_pointer_notify_axis(server->seat, server->wheel_last_time_msec,
                                             WL_POINTER_AXIS_VERTICAL_SCROLL,
                                             step, 0, WL_POINTER_AXIS_SOURCE_CONTINUOUS,
                                             WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
                sent_axis = true;
            }
        }

        if (server->wheel_scrolling_x) {
            double step = server->wheel_vel_x * dt;
            server->wheel_vel_x *= decay;
            if (fabs(server->wheel_vel_x) < 4.0) {
                server->wheel_vel_x = 0.0;
                server->wheel_scrolling_x = false;
                wlr_seat_pointer_notify_axis(server->seat, server->wheel_last_time_msec,
                                             WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                             0.0, 0, WL_POINTER_AXIS_SOURCE_CONTINUOUS,
                                             WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
                sent_axis = true;
            } else if (fabs(step) > 0.01) {
                wlr_seat_pointer_notify_axis(server->seat, server->wheel_last_time_msec,
                                             WL_POINTER_AXIS_HORIZONTAL_SCROLL,
                                             step, 0, WL_POINTER_AXIS_SOURCE_CONTINUOUS,
                                             WL_POINTER_AXIS_RELATIVE_DIRECTION_IDENTICAL);
                sent_axis = true;
            }
        }

        if (sent_axis) {
            wlr_seat_pointer_notify_frame(server->seat);
        }
        if (server->wheel_scrolling_y || server->wheel_scrolling_x) {
            schedule_all_outputs(server);
        }
    }

    // 3. Launchpad Spring Animations (page switch, folder open/close, kinetic scroll)
    if (server->launchpad && launchpad_is_animating(server->launchpad)) {
        launchpad_tick(server->launchpad, dt);
    }

    // Mission Control Animations (workspace switch, drop window, close window, add/delete desktop)
    if (server->mission_control && mission_control_is_animating(server->mission_control)) {
        mission_control_tick(server->mission_control, dt);
    }

    // 4. OSD HUD Fadeout Animation
    if (server->osd && server->osd->visible) {
        osd_tick(server->osd, dt);
    }

    // 4.5 Clipboard menu open/close animation
    if (server->clipboard_menu && clipboard_menu_is_animating(server->clipboard_menu)) {
        clipboard_menu_tick(server->clipboard_menu, dt);
    }

    // 5. Notifications slide & fade animation
    if (server->notifications) {
        notifications_tick(server->notifications, dt);
    }
    if (server->ext) {
        ext_manager_tick(server->ext, dt);
    }
    if (server->topbar && server->topbar->slide_animating) {
        topbar_tick(server->topbar, dt);
    }

    // 6. Window View Animations (Map pop, Scale minimize/restore, Geometry maximize/tile)
    server_tick_view_animations(server, dt);

    // 7. Dock Icon Launch Bounce Physics & Slide Animation
    if (server->dock) {
        if (dock_is_bouncing(server->dock)) {
            dock_tick_bounce(server->dock, dt);
        }
        if (dock_is_sliding(server->dock)) {
            dock_tick_slide(server->dock, dt);
        }
        if (dock_is_magnifying(server->dock)) {
            dock_tick_mag(server->dock, dt);
        }
    }

    // 8. Lock Screen Animations (fade, shake, unlock)
    if (server->lockscreen && lockscreen_is_animating(server->lockscreen)) {
        lockscreen_tick(server->lockscreen, dt);
    }

    // 9. Control Center Animations (VBlank-synced page transitions, toggles, spinners)
    if (server->control_center && control_center_is_animating(server->control_center)) {
        control_center_tick(server->control_center, dt);
    }
}

static int handle_sigusr1(int sig, void *data) {
    (void)sig;
    aurade_server_t *server = data;
    if (server && server->screenshot) {
        screenshot_begin(server->screenshot);
    }
    return 0;
}

static int handle_sigusr2(int sig, void *data) {
    (void)sig;
    aurade_server_t *server = data;
    if (server && server->screenshot) {
        if (screenshot_is_recording(server->screenshot)) {
            screenshot_stop_recording(server->screenshot);
        } else {
            screenshot_begin_video(server->screenshot);
        }
    }
    return 0;
}

// -------------------------------------------------------------
// Main Entry Point
// -------------------------------------------------------------

int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    printf("====================================================\n");
    printf("   AuraDE - Fluid Gesture Compositor                \n");
    printf("====================================================\n");

    signal(SIGSEGV, crash_handler);
    signal(SIGABRT, crash_handler);
    signal(SIGBUS, crash_handler);
    signal(SIGILL, crash_handler);
    signal(SIGFPE, crash_handler);
    signal(SIGPIPE, SIG_IGN);

    const char *runtime_dir = getenv("XDG_RUNTIME_DIR");
    if (!runtime_dir || access(runtime_dir, W_OK) != 0) {
        static char fallback[256];
        snprintf(fallback, sizeof(fallback), "/tmp/aurade-runtime-%d", getuid());
        mkdir(fallback, 0700);
        setenv("XDG_RUNTIME_DIR", fallback, 1);
    }

    aurade_server_t server = {0};
    wl_list_init(&server.views);
    wl_list_init(&server.close_anims);
    wl_list_init(&server.outputs);
    wl_list_init(&server.input_devices);
    config_load(&server.config, NULL);
    g_low_res_last = config_low_resources_active(&server.config);
    config_apply_low_resources(&server.config);
    server_update_night_light(&server);

    // Build + effective tuning in the session log. This is the quickest way to
    // tell whether the running compositor is the freshly built binary and what
    // values the gesture engine is actually using.
    fprintf(stderr,
            "[AuraDE] build %s %s | ref-px %dx%d gain %.1f | deadzone %.0f px "
            "snap %.2f flick %.0f px/s | dock autohide %s\n",
            __DATE__, __TIME__, 1920, 1080, WORKSPACE_GESTURE_GAIN,
            server.config.deadzone_px, server.config.snap_threshold,
            server.config.flick_velocity_threshold,
            server.config.dock_autohide ? "on" : "off");

    server.wl_display = wl_display_create();
    struct wl_event_loop *event_loop = wl_display_get_event_loop(server.wl_display);
    wl_event_loop_add_signal(event_loop, SIGUSR1, handle_sigusr1, &server);
    wl_event_loop_add_signal(event_loop, SIGUSR2, handle_sigusr2, &server);

    server.backend = wlr_backend_autocreate(event_loop, NULL);
    if (!server.backend) {
        fprintf(stderr, "Failed to create wlr_backend\n");
        return 1;
    }

    server.renderer = fx_renderer_create(server.backend);
    if (!server.renderer) {
        fprintf(stderr, "SceneFX renderer creation failed, falling back to autocreate\n");
        server.renderer = wlr_renderer_autocreate(server.backend);
    }
    wlr_renderer_init_wl_display(server.renderer, server.wl_display);
    nvg_renderer_init(server.renderer);
    server.allocator = wlr_allocator_autocreate(server.backend, server.renderer);

    server.compositor = wlr_compositor_create(server.wl_display, 5, server.renderer);
    wlr_subcompositor_create(server.wl_display);
    wlr_data_device_manager_create(server.wl_display);
    wlr_viewporter_create(server.wl_display);
    wlr_fractional_scale_manager_v1_create(server.wl_display, 1);
    wlr_ext_image_copy_capture_manager_v1_create(server.wl_display, 1);
    wlr_ext_output_image_capture_source_manager_v1_create(server.wl_display, 1);
    server.ext_toplevel_list = wlr_ext_foreign_toplevel_list_v1_create(server.wl_display, 1);
    server.ext_toplevel_capture_mgr =
        wlr_ext_foreign_toplevel_image_capture_source_manager_v1_create(server.wl_display, 1);
    if (server.ext_toplevel_capture_mgr) {
        server.ext_toplevel_capture_request.notify = handle_ext_toplevel_capture_request;
        wl_signal_add(&server.ext_toplevel_capture_mgr->events.new_request,
                      &server.ext_toplevel_capture_request);
    }

    // Standard desktop protocols: screenshots/recording, clipboard managers,
    // primary selection (select-to-copy, middle-click paste), and presentation-time feedback.
    server.screencopy = wlr_screencopy_manager_v1_create(server.wl_display);
    server.data_control = wlr_data_control_manager_v1_create(server.wl_display);
    server.ext_data_control = wlr_ext_data_control_manager_v1_create(server.wl_display, 1);
    server.primary_selection_mgr = wlr_primary_selection_v1_device_manager_create(server.wl_display);
    server.presentation = wlr_presentation_create(server.wl_display, server.backend, 1);
    server.idle_inhibit = wlr_idle_inhibit_v1_create(server.wl_display);
    server.xdg_activation = wlr_xdg_activation_v1_create(server.wl_display);
    server.request_activate.notify = handle_request_activate;
    wl_signal_add(&server.xdg_activation->events.request_activate, &server.request_activate);

    // Gaming & relative pointer lock support (Minecraft Java/Bedrock, 3D FPS camera controls)
    server.relative_pointer_mgr = wlr_relative_pointer_manager_v1_create(server.wl_display);
    server.pointer_constraints = wlr_pointer_constraints_v1_create(server.wl_display);
    server.active_constraint = NULL;
    server.new_pointer_constraint.notify = handle_new_pointer_constraint;
    wl_signal_add(&server.pointer_constraints->events.new_constraint, &server.new_pointer_constraint);
    server.constraint_destroy.notify = handle_constraint_destroy;
    wl_list_init(&server.constraint_destroy.link);
    server.constraint_set_region.notify = handle_constraint_set_region;
    wl_list_init(&server.constraint_set_region.link);

    // Initialize Scene Trees
    server.scene = wlr_scene_create();
    server_update_blur_config(&server);
    server.output_layout = wlr_output_layout_create(server.wl_display);
    server.xdg_output_manager = wlr_xdg_output_manager_v1_create(server.wl_display,
                                                                  server.output_layout);
    server.scene_layout = wlr_scene_attach_output_layout(server.scene, server.output_layout);

    server.wallpaper_tree = wlr_scene_tree_create(&server.scene->tree);
    server.layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND] = wlr_scene_tree_create(&server.scene->tree);
    server.layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM] = wlr_scene_tree_create(&server.scene->tree);
    server_init_workspaces(&server);
    server.shell_tree = wlr_scene_tree_create(&server.scene->tree);
    server.layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_TOP] = wlr_scene_tree_create(&server.scene->tree);
    server.overlay_tree = wlr_scene_tree_create(&server.scene->tree);
    server.dock_tree = wlr_scene_tree_create(&server.scene->tree);
    // Client popups (context menus, dropdowns) sit above all desktop chrome.
    server.popup_tree = wlr_scene_tree_create(&server.scene->tree);
    // Overlay layer-shell surfaces (e.g. aurade-screenshot) sit above Launchpad, Dock, and popups.
    server.layer_trees[ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY] = wlr_scene_tree_create(&server.scene->tree);
    // Drag-and-drop icons render on top of popups and chrome.
    server.drag_tree = wlr_scene_tree_create(&server.scene->tree);
    // Lock screen sits above everything: popups, drag icons, chrome, windows.
    server.lock_tree = wlr_scene_tree_create(&server.scene->tree);

    wl_list_init(&server.layer_surfaces);
    server.layer_shell = wlr_layer_shell_v1_create(server.wl_display, 4);
    server.new_layer_surface.notify = handle_new_layer_surface;
    wl_signal_add(&server.layer_shell->events.new_surface, &server.new_layer_surface);

    server_init_xdg_shell(&server);

    // Outputs listener
    server.new_output.notify = server_new_output;
    wl_signal_add(&server.backend->events.new_output, &server.new_output);

    // Cursor and Seat
    server.cursor = wlr_cursor_create();
    wlr_cursor_attach_output_layout(server.cursor, server.output_layout);
    server_reload_cursor_theme(&server);

    server.cursor_motion.notify = cursor_motion;
    wl_signal_add(&server.cursor->events.motion, &server.cursor_motion);

    server.cursor_motion_absolute.notify = cursor_motion_absolute;
    wl_signal_add(&server.cursor->events.motion_absolute, &server.cursor_motion_absolute);

    server.cursor_button.notify = cursor_button;
    wl_signal_add(&server.cursor->events.button, &server.cursor_button);

    server.cursor_axis.notify = cursor_axis;
    wl_signal_add(&server.cursor->events.axis, &server.cursor_axis);

    server.cursor_frame.notify = cursor_frame;
    wl_signal_add(&server.cursor->events.frame, &server.cursor_frame);

    server.seat = wlr_seat_create(server.wl_display, "seat0");

    server.new_input.notify = server_new_input;
    wl_signal_add(&server.backend->events.new_input, &server.new_input);

    server.request_cursor.notify = seat_request_cursor;
    wl_signal_add(&server.seat->events.request_set_cursor, &server.request_cursor);

    server.cursor_shape_mgr = wlr_cursor_shape_manager_v1_create(server.wl_display, 1);
    server.request_set_shape.notify = seat_request_set_shape;
    wl_signal_add(&server.cursor_shape_mgr->events.request_set_shape, &server.request_set_shape);

    server.request_set_selection.notify = seat_request_set_selection;
    wl_signal_add(&server.seat->events.request_set_selection, &server.request_set_selection);

    server.request_set_primary_selection.notify = seat_request_set_primary_selection;
    wl_signal_add(&server.seat->events.request_set_primary_selection, &server.request_set_primary_selection);

    server.request_start_drag.notify = seat_request_start_drag;
    wl_signal_add(&server.seat->events.request_start_drag, &server.request_start_drag);

    server.start_drag.notify = seat_handle_start_drag;
    wl_signal_add(&server.seat->events.start_drag, &server.start_drag);

    // Initialize Xwayland
    server_init_xwayland(&server);

    // Load CSS user styles (~/.config/aurade/configs/*.css)
    server.styles = styles_create();
    if (server.styles) styles_set_enabled(server.styles, server.config.custom_css_enabled);

    // Load Applications
    server.apps = apps_scanner_load();

    // Create Shell Elements
    server.wallpaper = wallpaper_create(&server);
    server.desktop_icons = desktop_icons_create(&server);
    server.widgets = widgets_create(&server);
    server.topbar = topbar_create(&server);
    server.dock = dock_create(&server);
    server.mission_control = mission_control_create(&server);
    server.launchpad = launchpad_create(&server);
    server.control_center = control_center_create(&server);
    server.screenshot = screenshot_create(&server);
    server.osd = osd_create(&server);
    server.window_switcher = window_switcher_create(&server);
    server.clipboard_menu = clipboard_menu_create(&server);
    server.notifications = notifications_create(&server);
    server.music_pill = music_pill_create(&server);
    server.lockscreen = lockscreen_create(&server);
    server_update_blur_config(&server);
    server.ext = ext_manager_create(&server);

// Config reload watcher setup moved above

// After creating gesture engine
if (getenv("AURADE_NO_GESTURES")) {
    fprintf(stderr, "[AuraDE] Gesture engine disabled by AURADE_NO_GESTURES\n");
} else {
    server.gesture_engine = gesture_engine_create(&server, event_loop);
}

// Setup inotify for config hot‑reload
server.config_inotify_fd = inotify_init1(IN_NONBLOCK);
if (server.config_inotify_fd >= 0) {
    const char *cfg_path = config_get_default_path();
    char dir_path[512];
    snprintf(dir_path, sizeof(dir_path), "%s", cfg_path);
    char *slash = strrchr(dir_path, '/');
    if (slash) *slash = '\0';

    // Watch parent directory for replacement events (rename/os.replace, creation)
    inotify_add_watch(server.config_inotify_fd, dir_path, IN_MOVED_TO | IN_CLOSE_WRITE | IN_CREATE);
    // Watch the file directly for in-place modifications
    inotify_add_watch(server.config_inotify_fd, cfg_path, IN_MODIFY | IN_ATTRIB);

    server.config_inotify_source = wl_event_loop_add_fd(event_loop,
        server.config_inotify_fd,
        WL_EVENT_READABLE,
        config_inotify_handler,
        &server);
    if (!server.config_inotify_source) {
        fprintf(stderr, "[AuraDE] Failed to register config inotify source\n");
    }
} else {
    fprintf(stderr, "[AuraDE] inotify_init failed, config hot‑reload disabled\n");
}

server.apps_dir_stamp = apps_compute_dir_stamp();
server.apps_reload_timer = wl_event_loop_add_timer(event_loop, apps_reload_timer_cb, &server);
server.apps_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
if (server.apps_inotify_fd >= 0) {
    apps_inotify_attach_watches(&server);
    server.apps_inotify_source = wl_event_loop_add_fd(event_loop,
        server.apps_inotify_fd,
        WL_EVENT_READABLE,
        apps_inotify_handler,
        &server);
}

server.styles_reload_timer = wl_event_loop_add_timer(event_loop, styles_reload_timer_cb, &server);
server.styles_inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
if (server.styles_inotify_fd >= 0 && server.styles && server.styles->dir[0]) {
    uint32_t css_mask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_MOVED_FROM;
    inotify_add_watch(server.styles_inotify_fd, server.styles->dir, css_mask);
    inotify_add_watch(server.styles_inotify_fd, "/usr/share/aurade", css_mask);
    server.styles_inotify_source = wl_event_loop_add_fd(event_loop,
        server.styles_inotify_fd,
        WL_EVENT_READABLE,
        styles_inotify_handler,
        &server);
}

    if (!wlr_backend_start(server.backend)) {
        fprintf(stderr, "Failed to start backend\n");
        return 1;
    }

    server.clock_timer = wl_event_loop_add_timer(event_loop, clock_tick, &server);
    if (server.clock_timer) {
        wl_event_source_timer_update(server.clock_timer, 1000);
    }
    server.low_res_timer = wl_event_loop_add_timer(event_loop, low_res_battery_poll_cb, &server);
    if (server.low_res_timer) {
        wl_event_source_timer_update(server.low_res_timer, 5000);
    }
    server.last_activity_ms = now_ms();
    server.idle_timer = wl_event_loop_add_timer(event_loop, idle_timer_cb, &server);
    if (server.idle_timer) {
        wl_event_source_timer_update(server.idle_timer, 2000);
    }

    // Restore saved hardware brightness and volume, and subscribe to audio sink change events
    server_restore_hardware_state(&server);
    server_init_audio_monitor(&server, event_loop);
    server_init_sleep_monitor(&server, event_loop);

    // Wayland socket setup
    const char *socket_name = wl_display_add_socket_auto(server.wl_display);
    if (!socket_name) {
        fprintf(stderr, "Failed to create Wayland socket\n");
        return 1;
    }

    setenv("WAYLAND_DISPLAY", socket_name, 1);
    setenv("XDG_CURRENT_DESKTOP", "AuraDE", 1);
    if (!getenv("QT_QPA_PLATFORMTHEME")) setenv("QT_QPA_PLATFORMTHEME", "xdgdesktopportal", 1);
    if (!getenv("GTK_USE_PORTAL")) setenv("GTK_USE_PORTAL", "1", 1);
    if (!getenv("GSK_DEBUG")) setenv("GSK_DEBUG", "full-redraw", 1);
    // Sync session environment with D-Bus (portable for all init systems: OpenRC, runit, systemd, s6)
    system("dbus-update-activation-environment --all 2>/dev/null &");
    system("if command -v systemctl >/dev/null 2>&1; then systemctl --user import-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP QT_QPA_PLATFORMTHEME GTK_USE_PORTAL GSK_DEBUG 2>/dev/null & fi");
    // Auto-start AuraDE's native Polkit Authentication Agent (single-instance via GtkApplication)
    {
        pid_t pk_pid = fork();
        if (pk_pid == 0) {
            setsid();
            int devnull = open("/dev/null", O_RDWR);
            if (devnull >= 0) {
                dup2(devnull, STDIN_FILENO);
                dup2(devnull, STDOUT_FILENO);
                dup2(devnull, STDERR_FILENO);
                if (devnull > 2) close(devnull);
            }
            execlp("aurade-polkit-agent", "aurade-polkit-agent", (char *)NULL);
            execl("/usr/local/bin/aurade-polkit-agent", "aurade-polkit-agent", (char *)NULL);
            _exit(127);
        }
    }
    printf("[AuraDE] Running on WAYLAND_DISPLAY=%s\n", socket_name);
    printf("[AuraDE] Gestures Active: Swipe Up (Mission Control), Down (Exposé), Horizontal (Spaces), Pinch In (Launchpad), Spread (Show Desktop)\n");
    fflush(stdout);

    server_export_running_windows(&server);

    wl_display_run(server.wl_display);

    // Cleanup
    aurade_close_anim_t *canim, *canim_tmp;
    wl_list_for_each_safe(canim, canim_tmp, &server.close_anims, link) {
        wlr_scene_node_destroy(&canim->scene_buffer->node);
        wlr_buffer_unlock(canim->buffer);
        wl_list_remove(&canim->link);
        free(canim);
    }
    if (server.audio_subscribe_source) wl_event_source_remove(server.audio_subscribe_source);
    if (server.audio_subscribe_fd >= 0) close(server.audio_subscribe_fd);
    if (server.audio_subscribe_pid > 0) kill(server.audio_subscribe_pid, SIGTERM);
    server_finish_sleep_monitor(&server);

    server_finish_xwayland(&server);
    if (server.ext) ext_manager_destroy(server.ext);
    if (server.widgets) widgets_destroy(server.widgets);
    if (server.desktop_icons) desktop_icons_destroy(server.desktop_icons);
    if (server.keymap) xkb_keymap_unref(server.keymap);
    if (server.notifications) notifications_destroy(server.notifications);
    if (server.lockscreen) lockscreen_destroy(server.lockscreen);
    if (server.osd) osd_destroy(server.osd);
    if (server.window_switcher) window_switcher_destroy(server.window_switcher);
    if (server.clipboard_menu) clipboard_menu_destroy(server.clipboard_menu);
    screenshot_destroy(server.screenshot);
    gesture_engine_destroy(server.gesture_engine);
    if (server.styles_inotify_source) wl_event_source_remove(server.styles_inotify_source);
    if (server.styles_reload_timer) wl_event_source_remove(server.styles_reload_timer);
    if (server.styles_inotify_fd >= 0) close(server.styles_inotify_fd);
    if (server.styles) styles_destroy(server.styles);
    if (server.apps_inotify_source) wl_event_source_remove(server.apps_inotify_source);
    if (server.apps_reload_timer) wl_event_source_remove(server.apps_reload_timer);
    if (server.apps_inotify_fd >= 0) close(server.apps_inotify_fd);
    apps_scanner_free(server.apps);
    nvg_renderer_fini();
    wl_display_destroy_clients(server.wl_display);
    wl_display_destroy(server.wl_display);
    return 0;
}
