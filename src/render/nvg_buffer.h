#ifndef AURADE_NVG_BUFFER_H
#define AURADE_NVG_BUFFER_H

#include <stdbool.h>
#include <stdint.h>
#include <GLES2/gl2.h>
#ifndef WLR_USE_UNSTABLE
#define WLR_USE_UNSTABLE
#endif
#include <wlr/render/wlr_renderer.h>
#include <scenefx/types/wlr_scene.h>
#include "nanovg.h"

/**
 * Lightweight refcounted RGBA8888 (straight alpha) image container.
 * Replaces cairo_surface_t for icons, album art, avatars, and wallpapers.
 */
typedef struct aura_image {
    uint8_t *rgba;
    int width;
    int height;
    int refcount;
} aura_image_t;

aura_image_t *aura_image_create(int width, int height);
aura_image_t *aura_image_ref(aura_image_t *img);
void aura_image_unref(aura_image_t *img);
aura_image_t *aura_image_from_file(const char *path, int target_w, int target_h);

typedef struct {
    GLuint fbo;
    GLuint tex;
    GLuint rbo_stencil;
    int width;
    int height;
    int phys_width;
    int phys_height;
    int last_dest_w;
    int last_dest_h;
    float scale;
} nvg_buffer_t;

/**
 * Initialize the global NanoVG GLES2 context inside scenefx's EGL context.
 * Call once after wlr_renderer is created.
 */
bool nvg_renderer_init(struct wlr_renderer *renderer);
void nvg_renderer_fini(void);
bool nvg_renderer_available(void);
NVGcontext *nvg_get_context(void);

void nvg_set_glass_light(double intensity);
double nvg_get_glass_light(void);

void nvg_set_ui_scale(float scale);
float nvg_get_ui_scale(void);

/**
 * Offscreen GPU FBO buffer lifecycle.
 */
nvg_buffer_t *nvg_buffer_create(int width, int height);
void nvg_buffer_resize(nvg_buffer_t *buf, int width, int height);
void nvg_buffer_destroy(nvg_buffer_t *buf);

/**
 * Begin a NanoVG frame into `buf`. Makes EGL current, binds FBO, clears to transparent.
 * Returns the NVGcontext* (or NULL on failure).
 */
NVGcontext *nvg_buffer_begin(nvg_buffer_t *buf);

/**
 * End the NanoVG frame, flush to GPU, restore EGL/GL state, and attach the FBO
 * texture directly to `scene_buf` with zero CPU copies.
 */
void nvg_buffer_end(nvg_buffer_t *buf, struct wlr_scene_buffer *scene_buf);
void nvg_buffer_end_damage(nvg_buffer_t *buf, struct wlr_scene_buffer *scene_buf,
                           int x, int y, int w, int h);
void nvg_buffer_bind_scene(nvg_buffer_t *buf, struct wlr_scene_buffer *scene_buf);

/**
 * Upload/cache an aura_image_t as a NanoVG GPU texture handle.
 * Must be called inside nvg_buffer_begin..end.
 */
int nvg_image_from_aura(NVGcontext *vg, aura_image_t *img);
int nvg_icon_image_from_aura(NVGcontext *vg, aura_image_t *img);
void nvg_set_icon_tint(bool enabled, float r, float g, float b);
bool nvg_get_icon_tint(float *r, float *g, float *b);
void nvg_get_accent_color(float *r, float *g, float *b);
void nvg_image_invalidate_aura(aura_image_t *img);

/**
 * GPU-accelerated AuraDE visual primitives (exact visual parity with cairo_buffer.h).
 */
void nvg_draw_drop_shadow(NVGcontext *vg, float x, float y, float w, float h,
                          float r, float blur_size, float max_alpha);

void nvg_draw_refractive_glass_rim(NVGcontext *vg, float x, float y, float w, float h,
                                   float r, float edge_a);

float nvg_text_width(NVGcontext *vg, const char *text, float size, bool bold);

void nvg_draw_text(NVGcontext *vg, const char *text, float size, bool bold,
                   float r, float g, float b, float a,
                   float x, float y, bool center_x, bool center_y);

void nvg_draw_text_shadowed(NVGcontext *vg, const char *text, float size, bool bold,
                            float r, float g, float b, float a, float shadow_a,
                            float x, float y, bool center_x, bool center_y);

void nvg_draw_text_clamped(NVGcontext *vg, const char *text, float size, bool bold,
                           float r, float g, float b, float a,
                           float x, float y, float max_w);

void nvg_draw_glass_panel(NVGcontext *vg, float x, float y, float w, float h, float r,
                          float r_bg, float g_bg, float b_bg, float a_bg);

/* Shared GPU vector status & UI icons (matching cairo_buffer.h) */
void nvg_draw_wifi_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_bluetooth_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_hotspot_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_sun_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_speaker_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_moon_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_half_circle_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_gear_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_sliders_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_music_note_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_user_profile_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_accessibility_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_aura_connect_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_screen_keyboard_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_display_badge_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_airplay_audio_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_battery_icon(NVGcontext *vg, float x, float y, float w, float h,
                           int percent, bool charging, NVGcolor col);
void nvg_draw_power_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_chevron_icon(NVGcontext *vg, float cx, float cy, NVGcolor col);
void nvg_draw_back_chevron_icon(NVGcontext *vg, float cx, float cy, NVGcolor col);
void nvg_draw_lock_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);
void nvg_draw_search_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col);

#endif // AURADE_NVG_BUFFER_H
