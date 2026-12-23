#ifndef AURADE_TOPBAR_H
#define AURADE_TOPBAR_H

#include "../server.h"
#include "../render/nvg_buffer.h"

// Menu-bar height; other shell components (Control Center) hang below it.
#define TOPBAR_HEIGHT 28

typedef enum {
    POWER_MENU_CLOSED = 0,
    POWER_MENU_OPEN,
    POWER_MENU_CONFIRM,
} power_menu_state_t;

typedef enum {
    POWER_ACTION_NONE = 0,
    POWER_ACTION_SETTINGS,
    POWER_ACTION_LOCK,
    POWER_ACTION_SLEEP,
    POWER_ACTION_RESTART,
    POWER_ACTION_SHUTDOWN,
    POWER_ACTION_LOGOUT,
} power_action_t;

typedef struct aurade_topbar {
    aurade_server_t *server;
    nvg_buffer_t *nvg_buf;
    struct wlr_scene_buffer *scene_buffer;
    int width, height;
    char active_app_title[128];

    // Layout rectangles, recomputed on every render and used for hit-testing.
    double sysmenu_x, sysmenu_y, sysmenu_w, sysmenu_h;
    bool hover_sysmenu;
    double cc_x, cc_y, cc_w, cc_h;
    bool hover_cc;
    double nc_x, nc_y, nc_w, nc_h;
    bool hover_nc;
    double clock_x, clock_w;
    bool hover_clock;
    double bat_x, bat_y, bat_w, bat_h;
    bool hover_bat;
    double rec_x, rec_y, rec_w, rec_h;
    bool hover_rec;

    // CPU Temperature widget
    double cpu_temp_x, cpu_temp_y, cpu_temp_w, cpu_temp_h;
    double right_tray_left_x;
    bool hover_cpu_temp;
    double cached_cpu_avg;
    double cached_cpu_max;
    bool cpu_temp_valid;
    uint64_t last_temp_check_ms;

    // system menu (system power menu)
    power_menu_state_t power_menu_state;
    power_action_t power_menu_confirm;
    power_action_t pm_last_confirm;
    int power_menu_hover_row;      // -1 = no row hovered
    int power_menu_confirm_hover;  // 0 = none, 1 = cancel, 2 = confirm
    bool power_menu_custom_pos;
    int power_menu_custom_x;
    int power_menu_custom_y;
    double pm_anim;
    bool pm_target;
    double pm_view_anim;           // 0.0 = main menu list, 1.0 = confirm screen
    double pm_view_target;
    uint64_t pm_last_ms;
    spring_simulation_t pm_spring;
    struct wl_event_source *pm_timer;
    nvg_buffer_t *power_menu_nvg_buf;
    struct wlr_scene_buffer *power_menu_scene;
    struct wlr_scene_blur *power_menu_blur_node;

    // Battery & Power Mode popover menu
    bool bat_menu_open;
    int bat_menu_hover;            // -1 none, 0..2 power modes, 3 settings
    int bat_profile;               // 0=power-saver, 1=balanced, 2=performance
    double bat_anim;
    bool bat_target;
    uint64_t bat_last_ms;
    spring_simulation_t bat_spring;
    struct wl_event_source *bat_timer;
    int bat_menu_x;
    nvg_buffer_t *bat_menu_nvg_buf;
    struct wlr_scene_buffer *bat_menu_scene;
    struct wlr_scene_blur *bat_menu_blur_node;

    // System Resources & Temperature popover menu
    bool res_menu_open;
    int res_menu_hover;            // -1 none, 0 = Open System Monitor
    double res_anim;
    bool res_target;
    uint64_t res_last_ms;
    spring_simulation_t res_spring;
    struct wl_event_source *res_anim_timer;
    struct wl_event_source *res_poll_timer;
    int res_menu_x;
    nvg_buffer_t *res_menu_nvg_buf;
    struct wlr_scene_buffer *res_menu_scene;
    struct wlr_scene_blur *res_menu_blur_node;

    uint64_t prev_cpu_total;
    uint64_t prev_cpu_idle;
    double res_cpu_pct;
    double res_cpu_ghz;
    double res_ram_used_gb;
    double res_ram_total_gb;
    double res_ram_pct;
    double res_swap_used_gb;
    double res_swap_total_gb;
    double res_load1;
    double res_load5;
    double res_load15;

    bool needs_render;
    double hide_anim;
    bool target_hidden;
    bool slide_animating;
    struct wlr_scene_blur *blur_node;
} aurade_topbar_t;

aurade_topbar_t *topbar_create(aurade_server_t *server);
void topbar_resize(aurade_topbar_t *bar, int width);
void topbar_set_active_app(aurade_topbar_t *bar, const char *title);
void topbar_update_visibility(aurade_topbar_t *bar);
void topbar_set_mc_progress(aurade_topbar_t *bar, double progress);
void topbar_tick(aurade_topbar_t *bar, double dt);
bool topbar_is_visible(const aurade_topbar_t *bar);
bool topbar_is_bottom(const aurade_topbar_t *bar);
bool topbar_is_merged(const aurade_topbar_t *bar);
int topbar_effective_y(const aurade_topbar_t *bar);
int topbar_reserved_top(const aurade_topbar_t *bar);
bool topbar_contains_y(const aurade_topbar_t *bar, double ly);
void topbar_render(aurade_topbar_t *bar);
bool topbar_handle_click(aurade_topbar_t *bar, double x, double y);
bool topbar_handle_motion(aurade_topbar_t *bar, double x, double y);
void topbar_destroy(aurade_topbar_t *bar);

// System/power menu. Clicks anywhere on screen are consumed while this is open.
bool topbar_power_menu_is_open(aurade_topbar_t *bar);
void topbar_open_power_menu(aurade_topbar_t *bar);
void topbar_open_power_menu_at(aurade_topbar_t *bar, int anchor_x, int anchor_y);
void topbar_close_power_menu(aurade_topbar_t *bar);
bool topbar_handle_power_menu_click(aurade_topbar_t *bar, double x, double y);

#endif // AURADE_TOPBAR_H
