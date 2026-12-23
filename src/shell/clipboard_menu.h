#ifndef AURADE_CLIPBOARD_MENU_H
#define AURADE_CLIPBOARD_MENU_H

#include <stdbool.h>
#include <stdint.h>
#include <xkbcommon/xkbcommon.h>
#include "../server.h"
#include "../render/nvg_buffer.h"

#define CB_MAX_ITEMS 48
#define CB_MAX_FILES_PER_ITEM 64

typedef enum {
    CB_ITEM_TEXT = 0,
    CB_ITEM_FILES,
} cb_item_kind_t;

typedef struct {
    cb_item_kind_t kind;
    char *text;             // Full UTF-8 text (CB_ITEM_TEXT) or newline-joined paths (CB_ITEM_FILES)
    char **paths;           // Decoded filesystem paths (CB_ITEM_FILES)
    int path_count;
    bool is_dir;            // True if single file item is a directory
    bool is_image;          // True if captured image/screenshot or image file
    char image_mime[32];    // e.g. "image/png", "image/jpeg", "image/webp"
    int thumb_img;          // Cached NanoVG image handle (0 = unloaded)
    bool thumb_tried;       // True once we attempted loading thumb_img
    char ext[8];            // Short uppercase extension badge (e.g. "PNG", "PDF")
    char title[160];        // Display title (first line of text or filename)
    char subtitle[160];     // Display subtitle (char count, second line, or directory/file count)
    // Computed layout rect in list-content coordinates (relative to list origin, pre-scroll)
    double rx, ry, rw, rh;
} cb_item_t;

typedef enum {
    CB_ANIM_NONE = 0,
    CB_ANIM_OPEN,
    CB_ANIM_CLOSE,
} cb_anim_mode_t;

typedef struct aurade_clipboard_menu {
    aurade_server_t *server;
    nvg_buffer_t *nvg_buf;
    struct wlr_scene_buffer *scene_buffer;
    struct wlr_scene_blur *blur_node;

    // Drag-out floating sprite & Wayland DnD offer state
    nvg_buffer_t *drag_buf;
    struct wlr_scene_buffer *drag_scene;
    bool drag_pending;
    bool dragging;
    int drag_idx;
    double drag_start_x, drag_start_y;
    struct wlr_surface *dnd_surface;
    struct wl_resource *dnd_dd_res;
    struct wl_resource *dnd_offer;

    struct wl_listener set_selection;
    struct wl_event_source *sel_defer_timer;
    struct wl_list pending_reads;

    // Aura Connect shared clipboard bridge (~/.cache/aurade/clip_sync/)
    int sync_inotify_fd;
    int sync_wd;
    struct wl_event_source *sync_event_src;
    bool suppress_phone_sync;
    char sync_dir[512];

    int screen_width;
    int screen_height;
    int panel_x;
    int panel_y;
    int panel_w;
    int panel_h;
    double content_h;
    bool custom_pos;
    bool panel_dragging;
    double panel_drag_off_x;
    double panel_drag_off_y;

    // Window-style open/close animation
    cb_anim_mode_t anim_mode;
    spring_simulation_t anim_spring;
    double anim_elapsed;
    double anim_duration;
    double anim_scale;
    double anim_opacity;
    double anim_y_offset;

    bool open;
    bool kb_focused;
    bool drag_hover;

    int active_tab;         // 0 = Clipboard, 1 = Shared (AirDrop)
    int hover_tab;          // -1 = none, 0 = Clipboard, 1 = Shared
    bool shared_unread;

    cb_item_t items[CB_MAX_ITEMS];
    int count;
    int selected;
    cb_item_t shared_items[CB_MAX_ITEMS];
    int shared_count;
    int shared_selected;
    double shared_scroll_y;
    int copied_idx;
    int hover_item;
    bool hover_delete;
    bool hover_clear;
    bool hover_close;
    double scroll_y;
} aurade_clipboard_menu_t;

aurade_clipboard_menu_t *clipboard_menu_create(aurade_server_t *server);
void clipboard_menu_destroy(aurade_clipboard_menu_t *cb);
void clipboard_menu_resize(aurade_clipboard_menu_t *cb, int width, int height);

bool clipboard_menu_is_open(const aurade_clipboard_menu_t *cb);
bool clipboard_menu_is_kb_focused(const aurade_clipboard_menu_t *cb);
bool clipboard_menu_is_dragging(const aurade_clipboard_menu_t *cb);
void clipboard_menu_set_kb_focused(aurade_clipboard_menu_t *cb, bool focused);
void clipboard_menu_open(aurade_clipboard_menu_t *cb);
void clipboard_menu_close(aurade_clipboard_menu_t *cb);
void clipboard_menu_toggle(aurade_clipboard_menu_t *cb);

bool clipboard_menu_contains(const aurade_clipboard_menu_t *cb, double lx, double ly);
void clipboard_menu_set_drag_hover(aurade_clipboard_menu_t *cb, bool hovered);

const char *clipboard_menu_pick_drag_mime(struct wlr_data_source *source);
void clipboard_menu_receive_data_source(aurade_clipboard_menu_t *cb, struct wlr_data_source *source);
void clipboard_menu_add_file(aurade_clipboard_menu_t *cb, const char *path);
void clipboard_menu_add_text(aurade_clipboard_menu_t *cb, const char *text);

void clipboard_menu_handle_motion(aurade_clipboard_menu_t *cb, double lx, double ly);
void clipboard_menu_update_dnd(aurade_clipboard_menu_t *cb, double lx, double ly,
                               struct wlr_surface *surface, double sx, double sy,
                               uint32_t time_msec);
void clipboard_menu_handle_press(aurade_clipboard_menu_t *cb, double lx, double ly);
void clipboard_menu_handle_release(aurade_clipboard_menu_t *cb, double lx, double ly,
                                   struct wlr_surface *surface, double sx, double sy);
void clipboard_menu_cancel_drag(aurade_clipboard_menu_t *cb);
void clipboard_menu_handle_scroll(aurade_clipboard_menu_t *cb, double delta);
bool clipboard_menu_handle_key(aurade_clipboard_menu_t *cb, xkb_keysym_t sym, bool pressed);
void clipboard_menu_tick(aurade_clipboard_menu_t *cb, double dt);
bool clipboard_menu_is_animating(const aurade_clipboard_menu_t *cb);

#endif // AURADE_CLIPBOARD_MENU_H
