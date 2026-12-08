#ifndef AURADE_WINDOW_SWITCHER_H
#define AURADE_WINDOW_SWITCHER_H

#include <stdbool.h>
#include <stdint.h>
#include "../server.h"
#include "../render/nvg_buffer.h"

#define WS_MAX_ITEMS 64

typedef struct {
    uint64_t view_id;
    int workspace;
    bool minimized;
    char app_name[128];
    char title[256];
    aura_image_t *icon;
} ws_item_t;

typedef struct aurade_window_switcher {
    aurade_server_t *server;
    nvg_buffer_t *nvg_buf;
    struct wlr_scene_buffer *scene_buffer;
    struct wlr_scene_blur *blur_node;
    int screen_width;
    int screen_height;

    bool active;
    ws_item_t items[WS_MAX_ITEMS];
    int count;
    int selected;
    int scroll_offset;

    int panel_x;
    int panel_y;
    int panel_w;
    int panel_h;
    int tile_w;
    int tile_h;
    int tile_gap;
    int pad_x;
    int pad_top;
    int visible_count;
} aurade_window_switcher_t;

aurade_window_switcher_t *window_switcher_create(aurade_server_t *server);
void window_switcher_destroy(aurade_window_switcher_t *sw);
void window_switcher_resize(aurade_window_switcher_t *sw, int width, int height);
bool window_switcher_is_active(const aurade_window_switcher_t *sw);
void window_switcher_open(aurade_window_switcher_t *sw, int dir);
void window_switcher_step(aurade_window_switcher_t *sw, int delta);
void window_switcher_commit(aurade_window_switcher_t *sw);
void window_switcher_cancel(aurade_window_switcher_t *sw);
void window_switcher_handle_motion(aurade_window_switcher_t *sw, double lx, double ly);
void window_switcher_handle_click(aurade_window_switcher_t *sw, double lx, double ly);

#endif // AURADE_WINDOW_SWITCHER_H
