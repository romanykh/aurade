#ifndef AURADE_LAUNCHPAD_H
#define AURADE_LAUNCHPAD_H

#include "../server.h"
#include "../render/nvg_buffer.h"
#include <wlr/types/wlr_pointer.h>
#include <pthread.h>

#define LAUNCHPAD_MAX_FOLDER_ITEMS 128
#define LAUNCHPAD_MAX_ITEMS        512
#define LAUNCHPAD_MAX_FILTERED     512
#define LAUNCHPAD_MAX_FILE_RESULTS 16

typedef enum {
    LP_ITEM_APP = 0,
    LP_ITEM_FOLDER,
} lp_item_type_t;

typedef struct lp_folder {
    char name[64];
    desktop_app_t *apps[LAUNCHPAD_MAX_FOLDER_ITEMS];
    int app_count;
} lp_folder_t;

typedef struct lp_item {
    lp_item_type_t type;
    desktop_app_t *app;
    lp_folder_t *folder;
} lp_item_t;

typedef struct {
    char name[128];
    char display_path[256];
    char full_path[512];
    bool is_dir;
} lp_file_result_t;

typedef enum {
    DROP_TARGET_NONE = 0,
    DROP_TARGET_REORDER,
    DROP_TARGET_FOLDER_CREATE,
    DROP_TARGET_FOLDER_INSERT,
} lp_drop_action_t;

typedef struct aurade_launchpad {
    aurade_server_t *server;
    nvg_buffer_t *nvg_buf;

    // Scene graph nodes
    struct wlr_scene_tree *tree;
    struct wlr_scene_buffer *bg_scene_buffer;
    struct wlr_scene_buffer *fg_scene_buffer;
    struct wlr_scene_rect *dim_rect;
    struct wlr_scene_blur *win_blur_node;

    int screen_width, screen_height;
    bool active;
    double progress; // 0.0 (hidden) to 1.0 (fully open)
    bool needs_render;

    char search_query[64];
    int current_page;
    int target_page;
    int total_pages;

    // Page swipe animation
    bool page_animating;
    double page_scroll;
    spring_simulation_t page_spring;
    double scroll_accum_x;
    double scroll_accum_y;
    uint64_t last_scroll_time_ms;

    // Master items list (apps + folders in user order)
    lp_item_t items[LAUNCHPAD_MAX_ITEMS];
    int item_count;

    // Hidden apps persisted in launchpad_layout.json
    char hidden_names[128][128];
    char hidden_execs[128][256];
    int hidden_count;
    time_t layout_mtime;

    // Filtered items (for active search or current grid)
    lp_item_t filtered_items[LAUNCHPAD_MAX_FILTERED];
    int filtered_count;

    // Background file search results (when search_query is non-empty)
    pthread_mutex_t file_lock;
    lp_file_result_t file_results[LAUNCHPAD_MAX_FILE_RESULTS];
    int file_count;
    bool file_search_dirty;
    uint64_t file_search_seq;

    // Keyboard selection in search mode (-1 = none)
    int search_sel_idx;
    int hovered_file_idx;
    bool hover_theme_btn;
    bool hover_clear_btn;
    bool hover_sort_btn;

    // Open folder modal view state
    lp_folder_t *open_folder;
    lp_folder_t *anim_folder;
    int open_folder_item_idx;
    bool folder_renaming;
    char folder_rename_buf[64];
    int hovered_folder_app_idx;

    // Folder vertical scroll state
    double folder_scroll_y;
    double folder_target_scroll_y;
    double folder_scroll_vel_y;
    uint64_t folder_last_scroll_ms;
    bool folder_scrollbar_dragging;
    double folder_drag_start_mouse_y;
    double folder_drag_start_scroll_y;

    // Folder opening & closing spring animation
    double folder_anim_progress;
    double folder_anim_target;
    bool folder_animating;
    spring_simulation_t folder_spring;

    // Folder modal overlay
    struct wlr_scene_rect *folder_dim_rect;
    nvg_buffer_t *folder_nvg_buf;
    struct wlr_scene_buffer *folder_scene_buffer;
    bool folder_needs_render;

    // Hover state on main grid
    int hovered_index;

    // Drag-and-drop & reorganization
    bool is_dragging;
    desktop_app_t *drag_candidate;
    lp_folder_t *drag_folder_candidate;
    int drag_source_idx;
    bool drag_from_folder;
    lp_folder_t *drag_source_folder;
    desktop_app_t *dragged_app;
    lp_folder_t *dragged_folder;
    double drag_start_x, drag_start_y;
    double drag_x, drag_y;
    bool drag_over_dock;
    lp_drop_action_t drop_action;
    int drop_target_idx;
    uint64_t drag_edge_hover_time_ms;
    int drag_edge_dir;
    bool drag_preview_over_dock;
    nvg_buffer_t *drag_nvg_buf;
    struct wlr_scene_buffer *drag_scene_buffer;

    // Right-click app context menu
    bool ctx_open;
    desktop_app_t *ctx_app;
    double ctx_x, ctx_y, ctx_w, ctx_h;
    int ctx_hover_idx;
    nvg_buffer_t *ctx_nvg_buf;
    struct wlr_scene_buffer *ctx_scene_buffer;
} aurade_launchpad_t;

aurade_launchpad_t *launchpad_create(aurade_server_t *server);
void launchpad_resize(aurade_launchpad_t *lp, int width, int height);
void launchpad_begin(aurade_launchpad_t *lp);
void launchpad_update_progress(aurade_launchpad_t *lp, double progress);
void launchpad_end(aurade_launchpad_t *lp, bool opened);
void launchpad_switch_page(aurade_launchpad_t *lp, int new_page, bool animate);
bool launchpad_is_animating(aurade_launchpad_t *lp);
void launchpad_tick(aurade_launchpad_t *lp, double dt);
void launchpad_handle_axis(aurade_launchpad_t *lp, enum wl_pointer_axis orientation,
                           double delta, int32_t delta_discrete);
bool launchpad_handle_press(aurade_launchpad_t *lp, double x, double y);
int launchpad_handle_release(aurade_launchpad_t *lp, double x, double y);
bool launchpad_handle_context_click(aurade_launchpad_t *lp, double x, double y);
void launchpad_close_context_menu(aurade_launchpad_t *lp);
void launchpad_cancel_drag(aurade_launchpad_t *lp);
bool launchpad_handle_click(aurade_launchpad_t *lp, double x, double y);
void launchpad_handle_motion(aurade_launchpad_t *lp, double x, double y);
bool launchpad_handle_key(aurade_launchpad_t *lp, uint32_t keyval, bool pressed);
void launchpad_render(aurade_launchpad_t *lp);
void launchpad_refresh(aurade_launchpad_t *lp);
void launchpad_open_folder(aurade_launchpad_t *lp, lp_folder_t *folder, bool animate);
void launchpad_close_folder(aurade_launchpad_t *lp, bool animate);
void launchpad_destroy(aurade_launchpad_t *lp);

void launchpad_load_layout(aurade_launchpad_t *lp);
void launchpad_save_layout(aurade_launchpad_t *lp);

#endif // AURADE_LAUNCHPAD_H
