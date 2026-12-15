#ifndef AURADE_NOTIFICATIONS_H
#define AURADE_NOTIFICATIONS_H

#include <stdbool.h>
#include <stdint.h>
#include <pthread.h>
#include <gio/gio.h>
#include "../server.h"
#include "../render/nvg_buffer.h"

#define NOTIF_MAX_VISIBLE 6
#define NOTIF_HISTORY_MAX 48
#define NOTIF_CARD_W 350.0
#define NOTIF_CENTER_W 360.0

typedef struct {
    uint32_t id;
    char app_name[64];
    char app_icon[128];
    char summary[128];
    char body[512];
    char time_str[16];
    aura_image_t *icon_surface;

    double card_y;           // layout Y inside NC scroll area (pre-scroll)
    double card_h;
    bool hover;
    bool close_hover;
    bool dismissing;
    double dismiss_progress; // 0.0 (visible) -> 1.0 (dismissed)
    double dismiss_delay;    // staggered delay for Clear All cascade
} notif_history_item_t;

typedef struct {
    uint32_t id;
    char app_name[64];
    char app_icon[128];
    char summary[128];
    char body[512];
    aura_image_t *icon_surface;

    double slide_progress;   // 0.0 (off-screen right) -> 1.0 (fully visible)
    double alpha;            // 0.0 -> 1.0
    double timer;            // remaining time in seconds
    bool dismissing;

    double card_y;           // layout Y inside buffer
    double card_h;           // computed height
    bool hover;
    bool close_hover;
} notification_item_t;

typedef struct aurade_notifications {
    aurade_server_t *server;
    nvg_buffer_t *nvg_buf;
    struct wlr_scene_buffer *scene_buffer;
    struct wlr_scene_blur *blur_nodes[NOTIF_MAX_VISIBLE];
    int screen_width, screen_height;

    notification_item_t items[NOTIF_MAX_VISIBLE];
    int count;
    uint32_t next_id;

    // Notification Center (persistent history + slide-out panel)
    notif_history_item_t history[NOTIF_HISTORY_MAX];
    int history_count;
    nvg_buffer_t *nc_nvg_buf;
    struct wlr_scene_buffer *nc_scene_buffer;
    struct wlr_scene_blur *nc_blur_node;
    int nc_panel_h;
    bool nc_open;
    double nc_progress;
    double nc_target;
    double nc_scroll_y;
    double nc_max_scroll;
    bool nc_clear_hover;

    // Compact interactive calendar inside Notification Center
    bool nc_show_calendar;
    int cal_year;
    int cal_month;       // 0..11
    int cal_hover_nav;   // 0=none, -1=prev, 1=next, 2=title (today)

    // Inter-thread pipe to deliver D-Bus calls into Wayland main loop
    int pipe_read_fd;
    int pipe_write_fd;
    struct wl_event_source *event_source;
    struct wl_event_source *dismiss_timer;

    // D-Bus thread and state
    pthread_t dbus_thread;
    GMainLoop *dbus_loop;
    GDBusConnection *dbus_connection;
    guint bus_owner_id;
    bool dbus_running;

    // DND silent neon half-oval pulse (3 blinks over 3s)
    nvg_buffer_t *dnd_nvg_buf;
    struct wlr_scene_buffer *dnd_scene_buffer;
    bool dnd_pulse_active;
    double dnd_pulse_elapsed;

    // Mouse tracking
    double mouse_x, mouse_y;
    int hovered_index;
    bool hovered_close;
} aurade_notifications_t;

aurade_notifications_t *notifications_create(aurade_server_t *server);
void notifications_destroy(aurade_notifications_t *notif);
void notifications_resize(aurade_notifications_t *notif, int width, int height);
void notifications_tick(aurade_notifications_t *notif, double dt);
void notifications_render(aurade_notifications_t *notif);
bool notifications_is_animating(const aurade_notifications_t *notif);
bool notifications_handle_motion(aurade_notifications_t *notif, double mouse_x, double mouse_y);
bool notifications_handle_click(aurade_notifications_t *notif, double mouse_x, double mouse_y);
bool notifications_pointer_owns(aurade_notifications_t *notif, double x, double y);

// Notification Center API
void notifications_nc_open(aurade_notifications_t *notif);
void notifications_nc_close(aurade_notifications_t *notif);
void notifications_nc_toggle(aurade_notifications_t *notif);
void notifications_nc_toggle_calendar(aurade_notifications_t *notif);
bool notifications_nc_is_open(const aurade_notifications_t *notif);
bool notifications_nc_calendar_is_open(const aurade_notifications_t *notif);
bool notifications_nc_pointer_owns(const aurade_notifications_t *notif, double x, double y);
bool notifications_nc_handle_scroll(aurade_notifications_t *notif, double delta_y);

#endif // AURADE_NOTIFICATIONS_H
