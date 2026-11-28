#ifndef AURADE_WALLPAPER_H
#define AURADE_WALLPAPER_H

#include "../server.h"
#include "../render/nvg_buffer.h"

typedef struct aurade_wallpaper {
    aurade_server_t *server;
    nvg_buffer_t *nvg_buf;
    struct wlr_scene_buffer *scene_buffer;
    struct wlr_scene_buffer *swipe_clone;
    struct wlr_scene_rect *swipe_divider;
    struct wlr_scene_blur *overview_blur_node;
    aura_image_t *image;
    int width, height;
    bool custom_image;
} aurade_wallpaper_t;

aurade_wallpaper_t *wallpaper_create(aurade_server_t *server);
void wallpaper_resize(aurade_wallpaper_t *wp, int width, int height);
void wallpaper_reload(aurade_wallpaper_t *wp);
void wallpaper_set_overview_blur(aurade_wallpaper_t *wp, double progress);
void wallpaper_set_swipe_offset(aurade_wallpaper_t *wp, int x1, bool has_second, int x2);
void wallpaper_destroy(aurade_wallpaper_t *wp);

#endif // AURADE_WALLPAPER_H
