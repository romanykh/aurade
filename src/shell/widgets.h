#ifndef AURADE_WIDGETS_H
#define AURADE_WIDGETS_H

#include "../server.h"
#include "../render/cairo_buffer.h"
#include <xkbcommon/xkbcommon.h>

typedef struct aurade_widgets aurade_widgets_t;

aurade_widgets_t *widgets_create(aurade_server_t *server);
void widgets_destroy(aurade_widgets_t *w);
void widgets_apply_config(aurade_widgets_t *w);
void widgets_render_all(aurade_widgets_t *w);
void widgets_tick_1s(aurade_widgets_t *w);

bool widgets_handle_motion(aurade_widgets_t *w, double lx, double ly);
bool widgets_handle_button(aurade_widgets_t *w, double lx, double ly,
                           uint32_t button, bool pressed);
bool widgets_handle_key(aurade_widgets_t *w, xkb_keysym_t sym,
                        struct xkb_state *xkb_state, bool pressed);
bool widgets_is_notes_focused(const aurade_widgets_t *w);
void widgets_unfocus(aurade_widgets_t *w);
bool widgets_is_dragging(const aurade_widgets_t *w);

#endif // AURADE_WIDGETS_H
