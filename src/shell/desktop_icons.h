#ifndef AURADE_DESKTOP_ICONS_H
#define AURADE_DESKTOP_ICONS_H

#include <stdbool.h>
#include <stdint.h>
#include "../server.h"
#include "../render/nvg_buffer.h"

typedef struct aurade_desktop_icons aurade_desktop_icons_t;

aurade_desktop_icons_t *desktop_icons_create(aurade_server_t *server);
void desktop_icons_destroy(aurade_desktop_icons_t *di);
void desktop_icons_resize(aurade_desktop_icons_t *di, int width, int height);
void desktop_icons_reload(aurade_desktop_icons_t *di);
void desktop_icons_render(aurade_desktop_icons_t *di);

bool desktop_icons_handle_motion(aurade_desktop_icons_t *di, double lx, double ly);
bool desktop_icons_handle_button(aurade_desktop_icons_t *di, double lx, double ly,
                                 uint32_t button, bool pressed);
bool desktop_icons_handle_key(aurade_desktop_icons_t *di, uint32_t sym,
                              uint32_t latin_sym, bool ctrl, bool pressed);
bool desktop_icons_is_dragging(const aurade_desktop_icons_t *di);
void desktop_icons_update_dnd(aurade_desktop_icons_t *di, double lx, double ly,
                              struct wlr_surface *surface, double sx, double sy,
                              uint32_t time_msec);
void desktop_icons_drop_on_surface(aurade_desktop_icons_t *di,
                                   struct wlr_surface *surface, double sx, double sy);
void desktop_icons_receive_external_drop(aurade_desktop_icons_t *di,
                                         struct wlr_data_source *source,
                                         double lx, double ly);
void desktop_icons_cancel_drag(aurade_desktop_icons_t *di);
bool desktop_icons_context_menu_open(const aurade_desktop_icons_t *di);
void desktop_icons_close_context_menu(aurade_desktop_icons_t *di);
void desktop_icons_apply_config(aurade_desktop_icons_t *di);
void desktop_icons_set_opacity(aurade_desktop_icons_t *di, float opacity);
void desktop_icons_reflow_around_widgets(aurade_desktop_icons_t *di);
void desktop_icons_set_swipe_offset(aurade_desktop_icons_t *di, int x1, bool has_second, int x2);

#endif // AURADE_DESKTOP_ICONS_H
