#include "notifications.h"
#include "dock.h"
#include "topbar.h"
#include "control_center.h"
#include "launchpad.h"
#include "mission_control.h"
#include "../util/apps.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <time.h>
#include <gio/gio.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define NOTIF_BUFFER_W 380
#define NOTIF_BUFFER_H 620
#define NOTIF_PAD_X 15.0
#define NOTIF_CARD_W 350.0
#define NOTIF_GAP 10.0
#define NOTIF_FONT "Inter, Noto Sans CJK JP, Adwaita Sans, sans-serif"

typedef enum {
    NOTIF_CMD_NOTIFY = 1,
    NOTIF_CMD_CLOSE = 2,
} notif_cmd_type_t;

typedef struct {
    notif_cmd_type_t type;
    uint32_t id;
    uint32_t replaces_id;
    int32_t expire_timeout;
    char app_name[64];
    char app_icon[128];
    char summary[128];
    char body[512];
} notif_cmd_t;

static const char introspection_xml[] =
    "<!DOCTYPE node PUBLIC \"-//freedesktop//DTD D-BUS Object Introspection 1.0//EN\"\n"
    " \"http://www.freedesktop.org/standards/dbus/1.0/introspect.dtd\">\n"
    "<node>\n"
    "  <interface name=\"org.freedesktop.Notifications\">\n"
    "    <method name=\"Notify\">\n"
    "      <arg name=\"app_name\" type=\"s\" direction=\"in\"/>\n"
    "      <arg name=\"replaces_id\" type=\"u\" direction=\"in\"/>\n"
    "      <arg name=\"app_icon\" type=\"s\" direction=\"in\"/>\n"
    "      <arg name=\"summary\" type=\"s\" direction=\"in\"/>\n"
    "      <arg name=\"body\" type=\"s\" direction=\"in\"/>\n"
    "      <arg name=\"actions\" type=\"as\" direction=\"in\"/>\n"
    "      <arg name=\"hints\" type=\"a{sv}\" direction=\"in\"/>\n"
    "      <arg name=\"expire_timeout\" type=\"i\" direction=\"in\"/>\n"
    "      <arg name=\"id\" type=\"u\" direction=\"out\"/>\n"
    "    </method>\n"
    "    <method name=\"CloseNotification\">\n"
    "      <arg name=\"id\" type=\"u\" direction=\"in\"/>\n"
    "    </method>\n"
    "    <method name=\"GetCapabilities\">\n"
    "      <arg name=\"capabilities\" type=\"as\" direction=\"out\"/>\n"
    "    </method>\n"
    "    <method name=\"GetServerInformation\">\n"
    "      <arg name=\"name\" type=\"s\" direction=\"out\"/>\n"
    "      <arg name=\"vendor\" type=\"s\" direction=\"out\"/>\n"
    "      <arg name=\"version\" type=\"s\" direction=\"out\"/>\n"
    "      <arg name=\"spec_version\" type=\"s\" direction=\"out\"/>\n"
    "    </method>\n"
    "    <signal name=\"NotificationClosed\">\n"
    "      <arg name=\"id\" type=\"u\"/>\n"
    "      <arg name=\"reason\" type=\"u\"/>\n"
    "    </signal>\n"
    "    <signal name=\"ActionInvoked\">\n"
    "      <arg name=\"id\" type=\"u\"/>\n"
    "      <arg name=\"action_key\" type=\"s\"/>\n"
    "    </signal>\n"
    "  </interface>\n"
    "</node>";

static void emit_signal_closed(aurade_notifications_t *notif, uint32_t id, uint32_t reason) {
    if (!notif || !notif->dbus_connection) return;
    g_dbus_connection_emit_signal(
        notif->dbus_connection,
        NULL,
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications",
        "NotificationClosed",
        g_variant_new("(uu)", id, reason),
        NULL
    );
}

static void emit_signal_action(aurade_notifications_t *notif, uint32_t id, const char *action_key) {
    if (!notif || !notif->dbus_connection) return;
    g_dbus_connection_emit_signal(
        notif->dbus_connection,
        NULL,
        "/org/freedesktop/Notifications",
        "org.freedesktop.Notifications",
        "ActionInvoked",
        g_variant_new("(us)", id, action_key ? action_key : "default"),
        NULL
    );
}

static void strip_markup(const char *src, char *dst, size_t dst_size) {
    if (!dst || dst_size == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    size_t di = 0;
    for (size_t si = 0; src[si] != '\0' && di + 1 < dst_size; ) {
        unsigned char uc = (unsigned char)src[si];
        // Convert UTF-8 Line Separator (U+2028) and Paragraph Separator (U+2029) to '\n'
        if (uc == 0xE2 && (unsigned char)src[si + 1] == 0x80 &&
            ((unsigned char)src[si + 2] == 0xA8 || (unsigned char)src[si + 2] == 0xA9)) {
            if (di > 0 && dst[di - 1] != '\n') dst[di++] = '\n';
            si += 3;
            continue;
        }
        if (src[si] == '<') {
            const char *close = strchr(src + si + 1, '>');
            if (close) {
                size_t tlen = (size_t)(close - (src + si + 1));
                bool is_break =
                    (tlen >= 2 && strncasecmp(src + si + 1, "br", 2) == 0 &&
                     (tlen == 2 || src[si + 3] == '/' || src[si + 3] == ' ')) ||
                    (tlen == 2 && strncasecmp(src + si + 1, "/p", 2) == 0) ||
                    (tlen == 4 && strncasecmp(src + si + 1, "/div", 4) == 0);
                bool is_close_inline = (tlen >= 2 && src[si + 1] == '/');
                si = (size_t)(close - src) + 1;
                if (is_break) {
                    if (di > 0 && dst[di - 1] != '\n' && di + 1 < dst_size) {
                        dst[di++] = '\n';
                    }
                } else if (is_close_inline && di > 0 && dst[di - 1] != ' ' && dst[di - 1] != '\n' &&
                           src[si] != '\0' && src[si] != ' ' && src[si] != '\n' && src[si] != '\r' &&
                           src[si] != '<' && src[si] != ':' && src[si] != ',' && src[si] != '.') {
                    // Prevent glued text like "<b>Егор</b>Куда?" -> "Егор: Куда?"
                    if (di + 2 < dst_size) {
                        dst[di++] = ':';
                        dst[di++] = ' ';
                    }
                }
                continue;
            }
        } else if (src[si] == '&') {
            if (strncmp(src + si, "&amp;", 5) == 0) { dst[di++] = '&'; si += 5; continue; }
            if (strncmp(src + si, "&lt;", 4) == 0) { dst[di++] = '<'; si += 4; continue; }
            if (strncmp(src + si, "&gt;", 4) == 0) { dst[di++] = '>'; si += 4; continue; }
            if (strncmp(src + si, "&quot;", 6) == 0) { dst[di++] = '"'; si += 6; continue; }
            if (strncmp(src + si, "&apos;", 6) == 0) { dst[di++] = '\''; si += 6; continue; }
            if (strncmp(src + si, "&#39;", 5) == 0) { dst[di++] = '\''; si += 5; continue; }
            if (strncmp(src + si, "&nbsp;", 6) == 0) { dst[di++] = ' '; si += 6; continue; }
        } else if (src[si] == '\r') {
            si++;
            continue;
        }
        dst[di++] = src[si++];
    }
    while (di > 0 && (dst[di - 1] == '\n' || dst[di - 1] == ' ')) di--;
    dst[di] = '\0';
}

static void on_method_call(GDBusConnection *connection,
                           const gchar *sender,
                           const gchar *object_path,
                           const gchar *interface_name,
                           const gchar *method_name,
                           GVariant *parameters,
                           GDBusMethodInvocation *invocation,
                           gpointer user_data) {
    (void)sender;
    (void)object_path;
    (void)interface_name;
    (void)connection;
    aurade_notifications_t *notif = user_data;

    if (g_strcmp0(method_name, "Notify") == 0) {
        const gchar *app_name = NULL;
        guint32 replaces_id = 0;
        const gchar *app_icon = NULL;
        const gchar *summary = NULL;
        const gchar *body = NULL;
        GVariantIter *actions_iter = NULL;
        GVariant *hints_dict = NULL;
        gint32 expire_timeout = -1;

        g_variant_get(parameters, "(&su&s&s&sas@a{sv}i)",
                      &app_name, &replaces_id, &app_icon,
                      &summary, &body, &actions_iter,
                      &hints_dict, &expire_timeout);

        if (actions_iter) g_variant_iter_free(actions_iter);

        uint32_t id = replaces_id > 0 ? replaces_id : ++notif->next_id;
        if (id == 0) id = ++notif->next_id;

        notif_cmd_t cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = NOTIF_CMD_NOTIFY;
        cmd.id = id;
        cmd.replaces_id = replaces_id;
        cmd.expire_timeout = expire_timeout;
        snprintf(cmd.app_name, sizeof(cmd.app_name), "%s", app_name ? app_name : "");
        snprintf(cmd.app_icon, sizeof(cmd.app_icon), "%s", app_icon ? app_icon : "");
        strip_markup(summary, cmd.summary, sizeof(cmd.summary));
        strip_markup(body, cmd.body, sizeof(cmd.body));

        if (hints_dict) {
            GVariant *v = g_variant_lookup_value(hints_dict, "image-path", G_VARIANT_TYPE_STRING);
            if (!v) v = g_variant_lookup_value(hints_dict, "image_path", G_VARIANT_TYPE_STRING);
            if (v) {
                const gchar *hint_img = g_variant_get_string(v, NULL);
                if (hint_img && *hint_img) {
                    snprintf(cmd.app_icon, sizeof(cmd.app_icon), "%s", hint_img);
                }
                g_variant_unref(v);
            }
            g_variant_unref(hints_dict);
        }

        printf("[AuraDE Notifications] Received notification id=%u app='%s' icon='%s' summary='%s'\n",
               id, cmd.app_name, cmd.app_icon, cmd.summary);

        if (notif->pipe_write_fd >= 0) {
            ssize_t ret = write(notif->pipe_write_fd, &cmd, sizeof(cmd));
            (void)ret;
        }

        g_dbus_method_invocation_return_value(invocation, g_variant_new("(u)", id));
    } else if (g_strcmp0(method_name, "CloseNotification") == 0) {
        guint32 id = 0;
        g_variant_get(parameters, "(u)", &id);

        notif_cmd_t cmd;
        memset(&cmd, 0, sizeof(cmd));
        cmd.type = NOTIF_CMD_CLOSE;
        cmd.id = id;

        if (notif->pipe_write_fd >= 0) {
            ssize_t ret = write(notif->pipe_write_fd, &cmd, sizeof(cmd));
            (void)ret;
        }

        g_dbus_method_invocation_return_value(invocation, NULL);
    } else if (g_strcmp0(method_name, "GetCapabilities") == 0) {
        GVariantBuilder builder;
        g_variant_builder_init(&builder, G_VARIANT_TYPE("as"));
        g_variant_builder_add(&builder, "s", "body");
        g_variant_builder_add(&builder, "s", "actions");
        g_variant_builder_add(&builder, "s", "icon-static");
        g_variant_builder_add(&builder, "s", "persistence");
        g_dbus_method_invocation_return_value(invocation, g_variant_new("(as)", &builder));
    } else if (g_strcmp0(method_name, "GetServerInformation") == 0) {
        g_dbus_method_invocation_return_value(
            invocation,
            g_variant_new("(ssss)", "AuraDE Notifications", "AuraDE", "1.0", "1.2")
        );
    }
}

static const GDBusInterfaceVTable interface_vtable = {
    .method_call = on_method_call,
    .get_property = NULL,
    .set_property = NULL,
};

static void on_bus_acquired(GDBusConnection *connection,
                            const gchar *name,
                            gpointer user_data) {
    (void)name;
    aurade_notifications_t *notif = user_data;
    notif->dbus_connection = connection;

    GError *error = NULL;
    GDBusNodeInfo *introspection_data = g_dbus_node_info_new_for_xml(introspection_xml, &error);
    if (!introspection_data) {
        if (error) {
            fprintf(stderr, "[AuraDE Notifications] Introspection parse error: %s\n", error->message);
            g_error_free(error);
        }
        return;
    }

    g_dbus_connection_register_object(
        connection,
        "/org/freedesktop/Notifications",
        introspection_data->interfaces[0],
        &interface_vtable,
        notif,
        NULL,
        NULL
    );
    g_dbus_node_info_unref(introspection_data);
}

static void on_name_acquired(GDBusConnection *connection,
                             const gchar *name,
                             gpointer user_data) {
    (void)connection;
    (void)name;
    (void)user_data;
    printf("[AuraDE] Acquired D-Bus service org.freedesktop.Notifications\n");
}

static void on_name_lost(GDBusConnection *connection,
                         const gchar *name,
                         gpointer user_data) {
    (void)connection;
    (void)name;
    (void)user_data;
}

static void *notifications_dbus_worker(void *arg) {
    aurade_notifications_t *notif = arg;
    GMainContext *ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);

    notif->dbus_loop = g_main_loop_new(ctx, FALSE);
    notif->bus_owner_id = g_bus_own_name(
        G_BUS_TYPE_SESSION,
        "org.freedesktop.Notifications",
        G_BUS_NAME_OWNER_FLAGS_REPLACE,
        on_bus_acquired,
        on_name_acquired,
        on_name_lost,
        notif,
        NULL
    );

    notif->dbus_running = true;
    g_main_loop_run(notif->dbus_loop);

    if (notif->bus_owner_id > 0) {
        g_bus_unown_name(notif->bus_owner_id);
        notif->bus_owner_id = 0;
    }

    g_main_context_pop_thread_default(ctx);
    g_main_context_unref(ctx);
    return NULL;
}

static aura_image_t *resolve_notification_icon(aurade_notifications_t *notif,
                                                  const char *app_name,
                                                  const char *app_icon) {
    // If a direct file path is given, load it directly
    if (app_icon && (app_icon[0] == '/' || strncmp(app_icon, "file://", 7) == 0)) {
        const char *path = (strncmp(app_icon, "file://", 7) == 0) ? app_icon + 7 : app_icon;
        aura_image_t *s = apps_load_icon(path);
        if (s) return s;
    }

    // Check if it's Telegram (or Telegram icon specified)
    if ((app_name && strcasestr(app_name, "telegram")) ||
        (app_icon && strcasestr(app_icon, "telegram"))) {
        aura_image_t *s = NULL;
        if (app_icon && *app_icon) s = apps_load_icon(app_icon);
        if (!s && notif->server && notif->server->apps) {
            desktop_app_t *app = apps_find(notif->server->apps, "telegram");
            if (app && app->icon_surface) s = aura_image_ref(app->icon_surface);
        }
        return s; // If null, draw_telegram_paper_plane will render vector fallback!
    }

    // Try direct icon name or path
    if (app_icon && *app_icon) {
        aura_image_t *s = apps_load_icon(app_icon);
        if (s) return s;
    }

    // Try finding via installed desktop applications
    if (app_name && *app_name && notif->server && notif->server->apps) {
        desktop_app_t *app = apps_find(notif->server->apps, app_name);
        if (app && app->icon_surface) {
            return aura_image_ref(app->icon_surface);
        }
    }
    return NULL;
}

static int nc_compute_panel_h(int screen_h) {
    int h = screen_h - 38 - 108;
    if (h < 280) h = 280;
    return h;
}

static void nc_panel_rect(const aurade_notifications_t *notif, double *out_x, double *out_y, double *out_w, double *out_h) {
    double w = NOTIF_CENTER_W;
    double h = notif->nc_panel_h > 0 ? (double)notif->nc_panel_h : 500.0;
    double y = 38.0;
    bool left = notif->server && notif->server->config.notif_center_left;
    double closed_x = left ? (-w - 16.0) : (notif->screen_width + 16.0);
    double open_x = left ? 12.0 : (notif->screen_width - w - 12.0);
    double p = notif->nc_progress;
    if (p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    double e = 1.0 - pow(1.0 - p, 3.0);
    double x = closed_x + (open_x - closed_x) * e;
    if (out_x) *out_x = x;
    if (out_y) *out_y = y;
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
}

static void nc_update_scene_nodes(aurade_notifications_t *notif) {
    if (!notif || !notif->nc_scene_buffer) return;
    if (notif->nc_progress <= 0.002) {
        wlr_scene_node_set_enabled(&notif->nc_scene_buffer->node, false);
        if (notif->nc_blur_node) wlr_scene_node_set_enabled(&notif->nc_blur_node->node, false);
        return;
    }

    double px, py, pw, ph;
    nc_panel_rect(notif, &px, &py, &pw, &ph);
    int ix = (int)lround(px);
    int iy = (int)lround(py);

    wlr_scene_node_set_position(&notif->nc_scene_buffer->node, ix, iy);
    wlr_scene_node_set_enabled(&notif->nc_scene_buffer->node, true);
    wlr_scene_node_raise_to_top(&notif->nc_scene_buffer->node);

    if (notif->nc_blur_node) {
        glass_element_t gnc = notif->server ? notif->server->config.glass_notification_center : (glass_element_t){ 0.84, 1.0, true };
        bool liquid = gnc.liquid_glass;
        bool blur_enabled = (gnc.blur > 0.01 || liquid);
        if (blur_enabled && notif->nc_progress > 0.05) {
            wlr_scene_blur_set_size(notif->nc_blur_node, (int)pw, (int)ph);
            wlr_scene_blur_set_corner_radius(notif->nc_blur_node, 20);
            wlr_scene_node_set_position(&notif->nc_blur_node->node, ix, iy);
            wlr_scene_blur_set_liquid_glass(notif->nc_blur_node, liquid);
            wlr_scene_blur_set_strength(notif->nc_blur_node, (float)gnc.blur);
            wlr_scene_blur_set_alpha(notif->nc_blur_node, (float)notif->nc_progress);
            wlr_scene_node_set_enabled(&notif->nc_blur_node->node, true);
            wlr_scene_node_place_below(&notif->nc_blur_node->node, &notif->nc_scene_buffer->node);
        } else {
            wlr_scene_node_set_enabled(&notif->nc_blur_node->node, false);
        }
    }
}

#define NC_CAL_X 14.0
#define NC_CAL_Y 14.0
#define NC_CAL_H 214.0
#define NC_CAL_OFFSET 234.0

static inline double nc_content_y_off(const aurade_notifications_t *notif) {
    return (notif && notif->nc_show_calendar) ? NC_CAL_OFFSET : 0.0;
}

static void nc_cal_ensure_init(aurade_notifications_t *notif) {
    if (!notif || notif->cal_year > 0) return;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    notif->cal_year = tm.tm_year + 1900;
    notif->cal_month = tm.tm_mon;
}

static void nc_cal_reset_today(aurade_notifications_t *notif) {
    if (!notif) return;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    notif->cal_year = tm.tm_year + 1900;
    notif->cal_month = tm.tm_mon;
}

static int cal_days_in_month(int year, int month) {
    static const int mdays[12] = { 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 };
    if (month < 0) { year--; month = 11; }
    if (month > 11) { year++; month = 0; }
    int d = mdays[month];
    if (month == 1 && ((year % 4 == 0 && year % 100 != 0) || (year % 400 == 0))) {
        d = 29;
    }
    return d;
}

static int nvg_count_wrapped_lines(NVGcontext *vg, const char *text, float size,
                                   float max_w, int max_lines) {
    if (!text || !*text || max_lines <= 0) return 0;
    nvgFontFace(vg, "sans");
    nvgFontSize(vg, size * 1.04f);
    NVGtextRow rows[4];
    int cap = max_lines > 4 ? 4 : max_lines;
    int nrows = nvgTextBreakLines(vg, text, NULL, max_w, rows, cap);
    return nrows > 0 ? nrows : 1;
}

static void nvg_draw_wrapped_text(NVGcontext *vg, const char *text, float size,
                                  float r, float g, float b, float a,
                                  float x, float y, float max_w, int max_lines) {
    if (!text || !*text || max_lines <= 0) return;
    nvgFontFace(vg, "sans");
    nvgFontSize(vg, size * 1.04f);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_TOP);
    nvgFillColor(vg, nvgRGBAf(r, g, b, a));
    float lineh = size * 1.38f;
    NVGtextRow rows[4];
    int cap = max_lines > 4 ? 4 : max_lines;
    int nrows = nvgTextBreakLines(vg, text, NULL, max_w, rows, cap);
    for (int i = 0; i < nrows; i++) {
        if (i == cap - 1 && rows[i].next && *rows[i].next != '\0') {
            char buf[256];
            size_t len = (size_t)(rows[i].end - rows[i].start);
            if (len >= sizeof(buf) - 4) len = sizeof(buf) - 4;
            memcpy(buf, rows[i].start, len);
            buf[len] = '\0';
            nvg_draw_text_clamped(vg, buf, size, false, r, g, b, a, x, y + i * lineh + size * 0.5f, max_w);
        } else {
            nvgText(vg, x, y + i * lineh, rows[i].start, rows[i].end);
        }
    }
}

static void nvg_draw_telegram_paper_plane(NVGcontext *vg, float cx, float cy, float size, float a) {
    float r = size * 0.5f;
    nvgSave(vg);
    NVGpaint bg = nvgLinearGradient(vg, cx, cy - r, cx, cy + r,
                                    nvgRGBAf(0.18f, 0.68f, 0.96f, a),
                                    nvgRGBAf(0.10f, 0.52f, 0.86f, a));
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, r);
    nvgFillPaint(vg, bg);
    nvgFill(vg);

    nvgBeginPath(vg);
    nvgMoveTo(vg, cx + r * 0.45f, cy - r * 0.36f);
    nvgLineTo(vg, cx - r * 0.52f, cy + r * 0.02f);
    nvgLineTo(vg, cx - r * 0.10f, cy + r * 0.16f);
    nvgLineTo(vg, cx + r * 0.28f, cy + r * 0.42f);
    nvgClosePath(vg);
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.96f * a));
    nvgFill(vg);
    nvgRestore(vg);
}

static void nvg_nc_draw_liquid_glass_panel(NVGcontext *vg, float x, float y, float w, float h,
                                           float r, float opacity) {
    nvgSave(vg);
    NVGpaint bg = nvgLinearGradient(vg, x, y, x, y + h,
                                    nvgRGBAf(0.22f, 0.20f, 0.32f, 0.52f * opacity),
                                    nvgRGBAf(0.10f, 0.09f, 0.18f, 0.66f * opacity));
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, w, h, r);
    nvgFillPaint(vg, bg);
    nvgFill(vg);

    float sheen_h = 120.0f;
    float gl = (float)nvg_get_glass_light();
    nvgSave(vg);
    nvgIntersectScissor(vg, x, y, w, sheen_h);
    NVGpaint sheen = nvgLinearGradient(vg, x, y, x, y + sheen_h,
                                       nvgRGBAf(1.0f, 1.0f, 1.0f, 0.11f * opacity * gl),
                                       nvgRGBAf(1.0f, 1.0f, 1.0f, 0.0f));
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, w, h, r);
    nvgFillPaint(vg, sheen);
    nvgFill(vg);
    nvgRestore(vg);

    nvg_draw_refractive_glass_rim(vg, x, y, w, h, r, 0.90f * opacity);
    nvgRestore(vg);
}

static void nvg_nc_draw_calendar_card(aurade_notifications_t *notif, NVGcontext *vg, float w, float a) {
    nc_cal_ensure_init(notif);
    bool dark = !notif->server || notif->server->config.dark_mode;
    float tr = dark ? 1.0f : 0.10f, tg = dark ? 1.0f : 0.11f, tb = dark ? 1.0f : 0.14f;
    float hr = dark ? 1.0f : 0.0f;
    float cx = (float)NC_CAL_X, cy = (float)NC_CAL_Y, cw = w - 28.0f, ch = (float)NC_CAL_H;

    NVGpaint cbg = nvgLinearGradient(vg, cx, cy, cx, cy + ch,
                                     dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.09f * a)
                                          : nvgRGBAf(1.0f, 1.0f, 1.0f, 0.55f * a),
                                     dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.04f * a)
                                          : nvgRGBAf(1.0f, 1.0f, 1.0f, 0.35f * a));
    nvgBeginPath(vg);
    nvgRoundedRect(vg, cx, cy, cw, ch, 16.0f);
    nvgFillPaint(vg, cbg);
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(hr, hr, hr, (dark ? 0.14f : 0.10f) * a));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    time_t now = time(NULL);
    struct tm today_tm;
    localtime_r(&now, &today_tm);
    int today_y = today_tm.tm_year + 1900;
    int today_m = today_tm.tm_mon;
    int today_d = today_tm.tm_mday;
    bool is_cur_month = (notif->cal_year == today_y && notif->cal_month == today_m);

    static const char *month_names[12] = {
        "January", "February", "March", "April", "May", "June",
        "July", "August", "September", "October", "November", "December"
    };
    char title_buf[48];
    snprintf(title_buf, sizeof(title_buf), "%s %d",
             month_names[notif->cal_month % 12], notif->cal_year);

    float title_y = cy + 22.0f;
    if (notif->cal_hover_nav == 2 && !is_cur_month) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx + 8.0f, cy + 9.0f, 152.0f, 26.0f, 8.0f);
        nvgFillColor(vg, nvgRGBAf(hr, hr, hr, (dark ? 0.12f : 0.08f) * a));
        nvgFill(vg);
    }
    nvg_draw_text(vg, title_buf, 13.5f, true, tr, tg, tb, 0.96f * a, cx + 16.0f, title_y, false, true);
    if (!is_cur_month) {
        nvgBeginPath(vg);
        nvgCircle(vg, cx + 150.0f, title_y, 3.0f);
        float car, cag, cab;
        nvg_get_accent_color(&car, &cag, &cab);
        nvgFillColor(vg, nvgRGBAf(car, cag, cab, 0.90f * a));
        nvgFill(vg);
    }

    float prev_cx = cx + cw - 46.0f, next_cx = cx + cw - 18.0f, nav_cy = title_y;
    for (int dir = -1; dir <= 1; dir += 2) {
        float bx = (dir < 0) ? prev_cx : next_cx;
        bool hov = (notif->cal_hover_nav == dir);
        nvgBeginPath(vg);
        nvgCircle(vg, bx, nav_cy, 11.5f);
        nvgFillColor(vg, nvgRGBAf(hr, hr, hr, (hov ? (dark ? 0.22f : 0.14f) : (dark ? 0.08f : 0.06f)) * a));
        nvgFill(vg);

        float s = (dir < 0) ? -1.0f : 1.0f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, bx - s * 2.0f, nav_cy - 3.8f);
        nvgLineTo(vg, bx + s * 2.2f, nav_cy);
        nvgLineTo(vg, bx - s * 2.0f, nav_cy + 3.8f);
        nvgStrokeColor(vg, nvgRGBAf(tr, tg, tb, (hov ? 0.98f : 0.78f) * a));
        nvgStrokeWidth(vg, 1.5f);
        nvgLineCap(vg, NVG_ROUND);
        nvgLineJoin(vg, NVG_ROUND);
        nvgStroke(vg);
    }

    nvgBeginPath(vg);
    nvgMoveTo(vg, cx + 12.0f, cy + 40.0f);
    nvgLineTo(vg, cx + cw - 12.0f, cy + 40.0f);
    nvgStrokeColor(vg, nvgRGBAf(hr, hr, hr, 0.08f * a));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    static const char *wdays[7] = { "Mo", "Tu", "We", "Th", "Fr", "Sa", "Su" };
    float grid_x = cx + 10.0f;
    float cell_w = (cw - 20.0f) / 7.0f;
    float wday_y = cy + 54.0f;
    for (int c = 0; c < 7; c++) {
        bool wknd = (c >= 5);
        nvg_draw_text(vg, wdays[c], 10.5f, true,
                      tr, tg, tb,
                      (wknd ? 0.45f : 0.58f) * a,
                      grid_x + (c + 0.5f) * cell_w, wday_y, true, true);
    }

    struct tm first_tm = {0};
    first_tm.tm_year = notif->cal_year - 1900;
    first_tm.tm_mon = notif->cal_month;
    first_tm.tm_mday = 1;
    mktime(&first_tm);
    int start_col = (first_tm.tm_wday + 6) % 7;
    int days_cur = cal_days_in_month(notif->cal_year, notif->cal_month);
    int days_prev = cal_days_in_month(notif->cal_year, notif->cal_month - 1);

    float grid_y = cy + 74.0f;
    float row_h = 23.0f;
    for (int cell = 0; cell < 42; cell++) {
        int r = cell / 7;
        int c = cell % 7;
        float dcx = grid_x + (c + 0.5f) * cell_w;
        float dcy = grid_y + r * row_h;

        int day_num;
        bool in_month = true;
        if (cell < start_col) {
            day_num = days_prev - (start_col - 1 - cell);
            in_month = false;
        } else if (cell >= start_col + days_cur) {
            day_num = cell - (start_col + days_cur) + 1;
            in_month = false;
        } else {
            day_num = cell - start_col + 1;
        }

        bool is_today = in_month && is_cur_month && (day_num == today_d);
        char dstr[8];
        snprintf(dstr, sizeof(dstr), "%d", day_num);

        if (is_today) {
            NVGpaint glow = nvgRadialGradient(vg, dcx, dcy, 2.0f, 15.0f,
                                              nvgRGBAf(0.30f, 0.58f, 1.0f, 0.55f * a),
                                              nvgRGBAf(0.30f, 0.58f, 1.0f, 0.0f));
            nvgBeginPath(vg);
            nvgCircle(vg, dcx, dcy, 15.0f);
            nvgFillPaint(vg, glow);
            nvgFill(vg);

            nvgBeginPath(vg);
            nvgCircle(vg, dcx, dcy, 10.5f);
            float tar, tag, tab;
            nvg_get_accent_color(&tar, &tag, &tab);
            nvgFillColor(vg, nvgRGBAf(tar, tag, tab, 0.96f * a));
            nvgFill(vg);

            nvg_draw_text(vg, dstr, 11.5f, true, 1.0f, 1.0f, 1.0f, a, dcx, dcy, true, true);
        } else {
            bool wknd = (c >= 5);
            float alpha = in_month ? (wknd ? 0.68f : 0.90f) : 0.28f;
            nvg_draw_text(vg, dstr, 11.2f, false, tr, tg, tb, alpha * a, dcx, dcy, true, true);
        }
    }
}

static void notifications_nc_render(aurade_notifications_t *notif) {
    if (!notif) return;

    if (notif->nc_progress <= 0.002) {
        nc_update_scene_nodes(notif);
        return;
    }

    if (nvg_renderer_available() && notif->nc_nvg_buf && notif->nc_scene_buffer) {
        int bw = (int)NOTIF_CENTER_W;
        int bh = notif->nc_panel_h > 0 ? notif->nc_panel_h : 500;
        if (notif->nc_nvg_buf->width != bw || notif->nc_nvg_buf->height != bh) {
            nvg_buffer_resize(notif->nc_nvg_buf, bw, bh);
        }
        NVGcontext *vg = nvg_buffer_begin(notif->nc_nvg_buf);
        if (vg) {
            float w = (float)bw;
            float h = (float)bh;
            float a = (float)(notif->nc_progress > 1.0 ? 1.0 : notif->nc_progress);

            bool dark = !notif->server || notif->server->config.dark_mode;
            float tr = dark ? 1.0f : 0.10f, tg = dark ? 1.0f : 0.11f, tb = dark ? 1.0f : 0.14f;
            float hr = dark ? 1.0f : 0.0f;

            glass_element_t gnc = notif->server ? notif->server->config.glass_notification_center : (glass_element_t){ 0.84, 1.0, true };
            bool liquid = gnc.liquid_glass;
            float op_scale = (float)(gnc.opacity / 0.84);

            if (liquid && dark) {
                nvg_nc_draw_liquid_glass_panel(vg, 0.0f, 0.0f, w, h, 20.0f, a * op_scale);
            } else if (!dark) {
                nvgBeginPath(vg);
                nvgRoundedRect(vg, 0.0f, 0.0f, w, h, 20.0f);
                nvgFillPaint(vg, nvgLinearGradient(vg, 0.0f, 0.0f, 0.0f, h,
                                                   nvgRGBAf(0.96f, 0.97f, 0.99f, 0.82f * a),
                                                   nvgRGBAf(0.90f, 0.92f, 0.96f, 0.90f * a)));
                nvgFill(vg);
                nvg_draw_refractive_glass_rim(vg, 0.0f, 0.0f, w, h, 20.0f, 0.85f * a);
            } else {
                nvg_draw_glass_panel(vg, 0.0f, 0.0f, w, h, 20.0f, 0.12f, 0.13f, 0.17f, (float)gnc.opacity * a);
            }

            if (notif->nc_show_calendar) {
                nvg_nc_draw_calendar_card(notif, vg, w, a);
            }

            float y_off = (float)nc_content_y_off(notif);
            nvg_draw_text(vg, "Notifications", 15.0f, true, tr, tg, tb, 0.95f * a, 18.0f, y_off + 27.0f, false, true);

            if (notif->history_count > 0) {
                float btn_w = 70.0f, btn_h = 24.0f;
                float btn_x = w - btn_w - 16.0f, btn_y = y_off + 15.0f;
                nvgBeginPath(vg);
                nvgRoundedRect(vg, btn_x, btn_y, btn_w, btn_h, 12.0f);
                nvgFillColor(vg, nvgRGBAf(hr, hr, hr, (notif->nc_clear_hover ? (dark ? 0.24f : 0.14f) : (dark ? 0.13f : 0.08f)) * a));
                nvgFill(vg);
                nvg_draw_text(vg, "Clear All", 11.0f, true, tr, tg, tb, 0.90f * a,
                              btn_x + btn_w * 0.5f, btn_y + btn_h * 0.5f, true, true);
            }

            // Divider
            nvgBeginPath(vg);
            nvgMoveTo(vg, 24.0f, y_off + 50.0f);
            nvgLineTo(vg, w - 24.0f, y_off + 50.0f);
            nvgStrokeColor(vg, nvgRGBAf(hr, hr, hr, (dark ? 0.14f : 0.10f) * a));
            nvgStrokeWidth(vg, 1.0f);
            nvgStroke(vg);

            float list_top = y_off + 58.0f;
            float list_h = h - list_top - 14.0f;

            if (notif->history_count == 0) {
                notif->nc_max_scroll = 0.0;
                notif->nc_scroll_y = 0.0;
                float ecx = w * 0.5f;
                float ecy = list_top + list_h * 0.42f;
                if (list_h >= 120.0f) {
                    nvgBeginPath(vg);
                    nvgCircle(vg, ecx, ecy - 22.0f, 22.0f);
                    nvgFillColor(vg, nvgRGBAf(hr, hr, hr, 0.07f * a));
                    nvgFill(vg);
                    nvgStrokeColor(vg, nvgRGBAf(hr, hr, hr, 0.13f * a));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);

                    float bx = ecx, by = ecy - 22.0f;
                    nvgBeginPath(vg);
                    nvgArc(vg, bx, by - 2.0f, 6.2f, (float)M_PI, (float)(2.0 * M_PI), NVG_CW);
                    nvgLineTo(vg, bx + 7.5f, by + 5.2f);
                    nvgLineTo(vg, bx - 7.5f, by + 5.2f);
                    nvgClosePath(vg);
                    nvgStrokeColor(vg, nvgRGBAf(tr, tg, tb, 0.46f * a));
                    nvgStrokeWidth(vg, 1.6f);
                    nvgLineCap(vg, NVG_ROUND);
                    nvgLineJoin(vg, NVG_ROUND);
                    nvgStroke(vg);

                    nvgBeginPath(vg);
                    nvgArc(vg, bx, by + 7.6f, 1.7f, 0.0f, (float)M_PI, NVG_CW);
                    nvgStroke(vg);

                    nvg_draw_text(vg, "No Notifications", 13.5f, true, tr, tg, tb, 0.65f * a, ecx, ecy + 16.0f, true, true);
                    nvg_draw_text(vg, "You're all caught up", 11.0f, false, tr, tg, tb, 0.42f * a, ecx, ecy + 34.0f, true, true);
                } else {
                    nvg_draw_text(vg, "No Notifications", 13.0f, false, tr, tg, tb, 0.50f * a, ecx, ecy, true, true);
                }
            } else {
                double cur_y = 0.0;
                for (int i = 0; i < notif->history_count; i++) {
                    notif_history_item_t *hi = &notif->history[i];
                    double base_h = hi->body[0] ? (strlen(hi->body) > 60 ? 92.0 : 80.0) : 70.0;
                    double dp = hi->dismissing ? hi->dismiss_progress : 0.0;
                    if (dp < 0.0) dp = 0.0;
                    if (dp > 1.0) dp = 1.0;
                    double collapse = 1.0 - dp * dp * (3.0 - 2.0 * dp);
                    hi->card_y = cur_y;
                    hi->card_h = base_h;
                    cur_y += (base_h + 10.0) * collapse;
                }
                double total_h = cur_y > 10.0 ? cur_y - 10.0 : 0.0;
                notif->nc_max_scroll = total_h > list_h ? (total_h - list_h) : 0.0;
                if (notif->nc_scroll_y < 0.0) notif->nc_scroll_y = 0.0;
                if (notif->nc_scroll_y > notif->nc_max_scroll) notif->nc_scroll_y = notif->nc_max_scroll;

                nvgSave(vg);
                nvgScissor(vg, 8.0f, list_top, w - 16.0f, list_h);

                for (int i = 0; i < notif->history_count; i++) {
                    notif_history_item_t *hi = &notif->history[i];
                    double dp = hi->dismissing ? hi->dismiss_progress : 0.0;
                    if (dp < 0.0) dp = 0.0;
                    if (dp > 1.0) dp = 1.0;
                    float slide_x = (float)(dp * dp * (w + 24.0));
                    float ia = a * (float)(1.0 - dp);
                    if (ia <= 0.01f) continue;

                    float cx = 14.0f + slide_x;
                    float cy = list_top + (float)(hi->card_y - notif->nc_scroll_y);
                    float cw = w - 28.0f;
                    float ch = (float)hi->card_h;

                    if (cy + ch < list_top || cy > list_top + list_h) continue;

                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, cx, cy, cw, ch, 14.0f);
                    nvgFillColor(vg, dark
                        ? nvgRGBAf(1.0f, 1.0f, 1.0f, (hi->hover ? 0.14f : 0.08f) * ia)
                        : nvgRGBAf(1.0f, 1.0f, 1.0f, (hi->hover ? 0.72f : 0.52f) * ia));
                    nvgFill(vg);
                    nvgStrokeColor(vg, nvgRGBAf(hr, hr, hr, (dark ? 0.12f : 0.09f) * ia));
                    nvgStrokeWidth(vg, 1.0f);
                    nvgStroke(vg);

                    float icon_cx = cx + 20.0f;
                    float icon_cy = cy + 16.0f;
                    int img = hi->icon_surface ? nvg_icon_image_from_aura(vg, hi->icon_surface) : 0;
                    if (img > 0) {
                        NVGpaint ip = nvgImagePattern(vg, icon_cx - 9.0f, icon_cy - 9.0f, 18.0f, 18.0f, 0.0f, img, ia);
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, icon_cx - 9.0f, icon_cy - 9.0f, 18.0f, 18.0f, 4.0f);
                        nvgFillPaint(vg, ip);
                        nvgFill(vg);
                    } else {
                        nvgBeginPath(vg);
                        nvgCircle(vg, icon_cx, icon_cy, 8.0f);
                        nvgFillColor(vg, nvgRGBAf(0.35f, 0.65f, 1.0f, 0.85f * ia));
                        nvgFill(vg);
                    }

                    bool show_close = (hi->hover || hi->close_hover) && !hi->dismissing;
                    nvg_draw_text_clamped(vg, hi->app_name, 10.5f, true, tr, tg, tb, 0.65f * ia,
                                          cx + 34.0f, icon_cy, cw - (show_close ? 108.0f : 86.0f));
                    if (hi->time_str[0]) {
                        float tw = nvg_text_width(vg, hi->time_str, 10.0f, false);
                        float right_x = cx + cw - (show_close ? 32.0f : 14.0f);
                        nvg_draw_text(vg, hi->time_str, 10.0f, false, tr, tg, tb, 0.48f * ia,
                                      right_x - tw, icon_cy, false, true);
                    }

                    if (show_close) {
                        float bx = cx + cw - 16.0f;
                        float by = icon_cy;
                        nvgBeginPath(vg);
                        nvgCircle(vg, bx, by, 8.5f);
                        nvgFillColor(vg, nvgRGBAf(hr, hr, hr, (hi->close_hover ? (dark ? 0.28f : 0.16f) : (dark ? 0.14f : 0.08f)) * ia));
                        nvgFill(vg);
                        nvgBeginPath(vg);
                        nvgMoveTo(vg, bx - 3.0f, by - 3.0f);
                        nvgLineTo(vg, bx + 3.0f, by + 3.0f);
                        nvgMoveTo(vg, bx + 3.0f, by - 3.0f);
                        nvgLineTo(vg, bx - 3.0f, by + 3.0f);
                        nvgStrokeColor(vg, nvgRGBAf(tr, tg, tb, 0.90f * ia));
                        nvgStrokeWidth(vg, 1.3f);
                        nvgStroke(vg);
                    }

                    nvg_draw_text_clamped(vg, hi->summary[0] ? hi->summary : hi->app_name,
                                          11.5f, true, tr, tg, tb, 0.96f * ia,
                                          cx + 16.0f, cy + 36.0f, cw - 32.0f);
                    if (hi->body[0]) {
                        nvg_draw_wrapped_text(vg, hi->body, 10.5f, tr, tg, tb, 0.78f * ia,
                                              cx + 16.0f, cy + 48.0f, cw - 32.0f, 2);
                    }
                }
                nvgRestore(vg);
            }

            nvg_buffer_end(notif->nc_nvg_buf, notif->nc_scene_buffer);
            nc_update_scene_nodes(notif);
            return;
        }
    }
}

static void nc_history_push(aurade_notifications_t *notif, const notification_item_t *item) {
    if (!notif || !item) return;
    if (notif->history_count >= NOTIF_HISTORY_MAX) {
        if (notif->history[NOTIF_HISTORY_MAX - 1].icon_surface) {
            aura_image_unref(notif->history[NOTIF_HISTORY_MAX - 1].icon_surface);
            notif->history[NOTIF_HISTORY_MAX - 1].icon_surface = NULL;
        }
        notif->history_count = NOTIF_HISTORY_MAX - 1;
    }
    for (int i = notif->history_count; i > 0; i--) {
        notif->history[i] = notif->history[i - 1];
    }
    notif->history_count++;

    notif_history_item_t *hi = &notif->history[0];
    memset(hi, 0, sizeof(*hi));
    hi->id = item->id;
    snprintf(hi->app_name, sizeof(hi->app_name), "%s", item->app_name);
    snprintf(hi->app_icon, sizeof(hi->app_icon), "%s", item->app_icon);
    snprintf(hi->summary, sizeof(hi->summary), "%s", item->summary);
    snprintf(hi->body, sizeof(hi->body), "%s", item->body);
    if (item->icon_surface) {
        hi->icon_surface = aura_image_ref(item->icon_surface);
    }
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    strftime(hi->time_str, sizeof(hi->time_str), "%H:%M", &tm);
}

static bool notifications_is_dnd_active(const aurade_notifications_t *notif) {
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    if (src) {
        GSettingsSchema *schema = g_settings_schema_source_lookup(src, "org.gnome.desktop.notifications", TRUE);
        if (schema) {
            GSettings *gs = g_settings_new_full(schema, NULL, NULL);
            gboolean show_banners = g_settings_get_boolean(gs, "show-banners");
            g_object_unref(gs);
            g_settings_schema_unref(schema);
            return !show_banners;
        }
    }
    if (notif && notif->server && notif->server->control_center) {
        return notif->server->control_center->dnd_enabled;
    }
    return false;
}

static void notif_parse_accent_color(const aurade_server_t *server, float *r, float *g, float *b) {
    *r = 0.0f; *g = 0.48f; *b = 1.0f; // Default #007AFF
    if (!server || !server->config.accent_color[0]) return;
    const char *hex = server->config.accent_color;
    if (hex[0] == '#') hex++;
    if (strlen(hex) >= 6) {
        unsigned int rv = 0, gv = 0x7A, bv = 0xFF;
        if (sscanf(hex, "%02x%02x%02x", &rv, &gv, &bv) == 3) {
            *r = (float)rv / 255.0f;
            *g = (float)gv / 255.0f;
            *b = (float)bv / 255.0f;
        }
    }
}

#define DND_PULSE_W 24
#define DND_PULSE_H 64
#define DND_PULSE_DURATION 3.0

static void notifications_render_dnd_pulse(aurade_notifications_t *notif) {
    if (!notif || !notif->dnd_nvg_buf || !notif->dnd_scene_buffer || !nvg_renderer_available()) return;

    if (!notif->dnd_pulse_active) {
        wlr_scene_node_set_enabled(&notif->dnd_scene_buffer->node, false);
        return;
    }

    double t = notif->dnd_pulse_elapsed;
    if (t < 0.0) t = 0.0;
    if (t > DND_PULSE_DURATION) t = DND_PULSE_DURATION;

    // 3 smooth pulses over 3.0 seconds (0 -> 1 -> 0 -> 1 -> 0 -> 1 -> 0)
    float pulse = (float)(0.5 * (1.0 - cos(2.0 * M_PI * t)));
    if (pulse < 0.0f) pulse = 0.0f;
    if (pulse > 1.0f) pulse = 1.0f;

    float ar, ag, ab;
    notif_parse_accent_color(notif->server, &ar, &ag, &ab);

    NVGcontext *vg = nvg_buffer_begin(notif->dnd_nvg_buf);
    if (!vg) return;

    float w = (float)DND_PULSE_W;
    float h = (float)DND_PULSE_H;
    float cy = h * 0.5f;

    // Tall, flattened monotonic half-oval anchored flush to the right edge
    float rx = 10.0f;
    float ry = 24.0f;

    nvgBeginPath(vg);
    nvgEllipse(vg, w, cy, rx, ry);
    nvgFillColor(vg, nvgRGBAf(ar, ag, ab, pulse));
    nvgFill(vg);

    nvg_buffer_end(notif->dnd_nvg_buf, notif->dnd_scene_buffer);

    wlr_scene_node_set_position(&notif->dnd_scene_buffer->node, notif->screen_width - DND_PULSE_W, 40);
    wlr_scene_node_set_enabled(&notif->dnd_scene_buffer->node, true);
    wlr_scene_node_raise_to_top(&notif->dnd_scene_buffer->node);
}

static int notif_toast_right_offset(const aurade_notifications_t *notif) {
    if (!notif || !notif->server || !notif->server->dock) return 0;
    const aurade_dock_t *dock = notif->server->dock;
    if (!dock->enabled || dock_effective_pos(dock) != DOCK_POS_ENUM_RIGHT) return 0;
    if (dock->pill_width > 0.0) return (int)ceil(dock->pill_width + 10.0);
    int base = notif->server->config.dock_icon_size > 0 ? notif->server->config.dock_icon_size : 52;
    return base + 28;
}

static int notif_toast_screen_x(const aurade_notifications_t *notif) {
    const style_rule_t *sr_n = (notif && notif->server) ? styles_get(notif->server->styles, "notification", STYLE_STATE_NORMAL) : NULL;
    int mr = (int)roundf((sr_n && sr_n->has_margin_right) ? sr_n->margin_right : 8.0f);
    return notif->screen_width - NOTIF_BUFFER_W - mr - notif_toast_right_offset(notif);
}

static void notifications_add(aurade_notifications_t *notif, const notif_cmd_t *cmd) {
    if (!notif) return;

    if (notifications_is_dnd_active(notif)) {
        notification_item_t tmp;
        memset(&tmp, 0, sizeof(tmp));
        tmp.id = cmd->id;
        snprintf(tmp.app_name, sizeof(tmp.app_name), "%s", cmd->app_name[0] ? cmd->app_name : "Notification");
        snprintf(tmp.app_icon, sizeof(tmp.app_icon), "%s", cmd->app_icon);
        snprintf(tmp.summary, sizeof(tmp.summary), "%s", cmd->summary);
        snprintf(tmp.body, sizeof(tmp.body), "%s", cmd->body);
        tmp.icon_surface = resolve_notification_icon(notif, cmd->app_name, cmd->app_icon);
        nc_history_push(notif, &tmp);
        if (tmp.icon_surface) {
            aura_image_unref(tmp.icon_surface);
            tmp.icon_surface = NULL;
        }
        emit_signal_closed(notif, cmd->id, 1);

        notif->dnd_pulse_active = true;
        notif->dnd_pulse_elapsed = 0.0;
        notifications_render_dnd_pulse(notif);
        if (notif->nc_progress > 0.002) {
            notifications_nc_render(notif);
        }
        if (notif->server) schedule_all_outputs(notif->server);
        return;
    }

    // Check if replacing an existing notification
    int target_idx = -1;
    if (cmd->replaces_id > 0) {
        for (int i = 0; i < notif->count; i++) {
            if (notif->items[i].id == cmd->replaces_id) {
                target_idx = i;
                break;
            }
        }
    }

    // If not replacing and full, dismiss oldest
    if (target_idx < 0) {
        if (notif->count >= NOTIF_MAX_VISIBLE) {
            emit_signal_closed(notif, notif->items[0].id, 1);
            if (notif->items[0].icon_surface) {
                aura_image_unref(notif->items[0].icon_surface);
                notif->items[0].icon_surface = NULL;
            }
            for (int i = 0; i < notif->count - 1; i++) {
                notif->items[i] = notif->items[i + 1];
            }
            notif->count--;
            memset(&notif->items[notif->count], 0, sizeof(notif->items[notif->count]));
        }
        target_idx = notif->count++;
    }

    notification_item_t *item = &notif->items[target_idx];
    if (item->icon_surface) {
        aura_image_unref(item->icon_surface);
        item->icon_surface = NULL;
    }

    item->id = cmd->id;
    snprintf(item->app_name, sizeof(item->app_name), "%s", cmd->app_name[0] ? cmd->app_name : "Notification");
    snprintf(item->app_icon, sizeof(item->app_icon), "%s", cmd->app_icon);
    snprintf(item->summary, sizeof(item->summary), "%s", cmd->summary);
    snprintf(item->body, sizeof(item->body), "%s", cmd->body);

    item->icon_surface = resolve_notification_icon(notif, cmd->app_name, cmd->app_icon);
    item->slide_progress = 0.0;
    item->alpha = 0.0;
    item->timer = cmd->expire_timeout > 0 ? (cmd->expire_timeout / 1000.0) : 6.0;
    item->dismissing = false;
    item->hover = false;
    item->close_hover = false;

    nc_history_push(notif, item);

    // Play subtle audio alert ping like fluid
    app_launch_command("pw-play /usr/share/sounds/freedesktop/stereo/message.oga >/dev/null 2>&1 &");

    printf("[AuraDE Notifications] Displaying popup notification id=%u app='%s' summary='%s' (timeout=%.1fs)\n",
           item->id, item->app_name, item->summary, item->timer);

    if (notif->scene_buffer) {
        wlr_scene_node_set_enabled(&notif->scene_buffer->node, true);
        wlr_scene_node_raise_to_top(&notif->scene_buffer->node);
    }
    notifications_render(notif);
    if (notif->nc_progress > 0.002) {
        notifications_nc_render(notif);
    }
    if (notif->server) schedule_all_outputs(notif->server);
}

static void notifications_dismiss_id(aurade_notifications_t *notif, uint32_t id, uint32_t reason) {
    if (!notif) return;
    for (int i = 0; i < notif->count; i++) {
        if (notif->items[i].id == id) {
            notif->items[i].dismissing = true;
            emit_signal_closed(notif, id, reason);
            break;
        }
    }
}

static int on_notif_pipe_readable(int fd, uint32_t mask, void *data) {
    (void)mask;
    aurade_notifications_t *notif = data;
    notif_cmd_t cmd;
    while (read(fd, &cmd, sizeof(cmd)) == sizeof(cmd)) {
        if (cmd.type == NOTIF_CMD_NOTIFY) {
            notifications_add(notif, &cmd);
        } else if (cmd.type == NOTIF_CMD_CLOSE) {
            notifications_dismiss_id(notif, cmd.id, 3);
        }
    }
    return 0;
}

aurade_notifications_t *notifications_create(aurade_server_t *server) {
    aurade_notifications_t *notif = calloc(1, sizeof(*notif));
    if (!notif) return NULL;

    notif->server = server;
    notif->screen_width = server->screen_width > 0 ? server->screen_width : 1920;
    notif->screen_height = server->screen_height > 0 ? server->screen_height : 1080;
    notif->next_id = 1;
    notif->hovered_index = -1;

    if (nvg_renderer_available()) {
        notif->nvg_buf = nvg_buffer_create(NOTIF_BUFFER_W, NOTIF_BUFFER_H);
    }
    notif->scene_buffer = wlr_scene_buffer_create(server->overlay_tree, NULL);

    int pos_x = notif->screen_width - NOTIF_BUFFER_W - 8;
    int pos_y = 36;
    wlr_scene_node_set_position(&notif->scene_buffer->node, pos_x, pos_y);
    wlr_scene_node_set_enabled(&notif->scene_buffer->node, false);

    for (int i = 0; i < NOTIF_MAX_VISIBLE; i++) {
        notif->blur_nodes[i] = wlr_scene_blur_create(server->overlay_tree, (int)NOTIF_CARD_W, 80);
        if (notif->blur_nodes[i]) {
            wlr_scene_blur_set_corner_radius(notif->blur_nodes[i], 16);
            wlr_scene_node_set_enabled(&notif->blur_nodes[i]->node, false);
        }
    }

    notif->nc_panel_h = nc_compute_panel_h(notif->screen_height);
    if (nvg_renderer_available()) {
        notif->nc_nvg_buf = nvg_buffer_create((int)NOTIF_CENTER_W, notif->nc_panel_h);
    }
    notif->nc_scene_buffer = wlr_scene_buffer_create(server->overlay_tree, NULL);
    if (notif->nc_scene_buffer) {
        wlr_scene_node_set_enabled(&notif->nc_scene_buffer->node, false);
    }
    notif->nc_blur_node = wlr_scene_blur_create(server->overlay_tree, (int)NOTIF_CENTER_W, notif->nc_panel_h);
    if (notif->nc_blur_node) {
        wlr_scene_blur_set_corner_radius(notif->nc_blur_node, 20);
        wlr_scene_node_set_enabled(&notif->nc_blur_node->node, false);
    }

    if (nvg_renderer_available()) {
        notif->dnd_nvg_buf = nvg_buffer_create(DND_PULSE_W, DND_PULSE_H);
    }
    notif->dnd_scene_buffer = wlr_scene_buffer_create(server->overlay_tree, NULL);
    if (notif->dnd_scene_buffer) {
        wlr_scene_node_set_position(&notif->dnd_scene_buffer->node, notif->screen_width - DND_PULSE_W, 38);
        wlr_scene_node_set_enabled(&notif->dnd_scene_buffer->node, false);
    }

    // Setup inter-thread pipe
    int fds[2];
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) == 0) {
        notif->pipe_read_fd = fds[0];
        notif->pipe_write_fd = fds[1];
        struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
        notif->event_source = wl_event_loop_add_fd(
            loop,
            notif->pipe_read_fd,
            WL_EVENT_READABLE,
            on_notif_pipe_readable,
            notif
        );
    } else {
        notif->pipe_read_fd = -1;
        notif->pipe_write_fd = -1;
    }

    // Launch background D-Bus service worker
    pthread_create(&notif->dbus_thread, NULL, notifications_dbus_worker, notif);

    return notif;
}

void notifications_destroy(aurade_notifications_t *notif) {
    if (!notif) return;

    if (notif->dbus_loop && g_main_loop_is_running(notif->dbus_loop)) {
        g_main_loop_quit(notif->dbus_loop);
        pthread_join(notif->dbus_thread, NULL);
        g_main_loop_unref(notif->dbus_loop);
    }

    if (notif->dismiss_timer) {
        wl_event_source_remove(notif->dismiss_timer);
        notif->dismiss_timer = NULL;
    }
    if (notif->event_source) {
        wl_event_source_remove(notif->event_source);
        notif->event_source = NULL;
    }
    if (notif->pipe_read_fd >= 0) close(notif->pipe_read_fd);
    if (notif->pipe_write_fd >= 0) close(notif->pipe_write_fd);

    for (int i = 0; i < notif->count; i++) {
        if (notif->items[i].icon_surface) {
            aura_image_unref(notif->items[i].icon_surface);
            notif->items[i].icon_surface = NULL;
        }
    }

    for (int i = 0; i < NOTIF_MAX_VISIBLE; i++) {
        if (notif->blur_nodes[i]) {
            wlr_scene_node_destroy(&notif->blur_nodes[i]->node);
            notif->blur_nodes[i] = NULL;
        }
    }

    for (int i = 0; i < notif->history_count; i++) {
        if (notif->history[i].icon_surface) {
            aura_image_unref(notif->history[i].icon_surface);
            notif->history[i].icon_surface = NULL;
        }
    }
    if (notif->nc_blur_node) {
        wlr_scene_node_destroy(&notif->nc_blur_node->node);
        notif->nc_blur_node = NULL;
    }
    if (notif->nc_nvg_buf) {
        nvg_buffer_destroy(notif->nc_nvg_buf);
        notif->nc_nvg_buf = NULL;
    }

    if (notif->dnd_nvg_buf) {
        nvg_buffer_destroy(notif->dnd_nvg_buf);
        notif->dnd_nvg_buf = NULL;
    }

    if (notif->nvg_buf) {
        nvg_buffer_destroy(notif->nvg_buf);
        notif->nvg_buf = NULL;
    }
    free(notif);
}

void notifications_resize(aurade_notifications_t *notif, int width, int height) {
    if (!notif) return;
    notif->screen_width = width;
    notif->screen_height = height;

    int pos_x = width - NOTIF_BUFFER_W - 8;
    int pos_y = 36;
    if (notif->scene_buffer) {
        wlr_scene_node_set_position(&notif->scene_buffer->node, pos_x, pos_y);
    }
    if (notif->dnd_scene_buffer) {
        wlr_scene_node_set_position(&notif->dnd_scene_buffer->node, width - DND_PULSE_W, 38);
    }

    int new_h = nc_compute_panel_h(height);
    if (new_h != notif->nc_panel_h && notif->nc_scene_buffer) {
        notif->nc_panel_h = new_h;
        if (notif->nc_nvg_buf) {
            nvg_buffer_resize(notif->nc_nvg_buf, (int)NOTIF_CENTER_W, new_h);
        }
    }
    if (notif->nc_progress > 0.002) {
        notifications_nc_render(notif);
    }
}

bool notifications_is_animating(const aurade_notifications_t *notif) {
    if (!notif) return false;
    if (notif->dnd_pulse_active) return true;
    if (fabs(notif->nc_progress - notif->nc_target) > 0.002) return true;
    for (int i = 0; i < notif->history_count; i++) {
        if (notif->history[i].dismissing) return true;
    }
    if (notif->count <= 0) return false;
    for (int i = 0; i < notif->count; i++) {
        const notification_item_t *item = &notif->items[i];
        if (item->slide_progress < 1.0 || item->alpha < 1.0) return true;
        if (item->dismissing) return true;
    }
    return false;
}

static int notifications_dismiss_timer_cb(void *data) {
    aurade_notifications_t *notif = data;
    if (!notif || notif->count <= 0) return 0;
    bool any_dismissing = false;
    for (int i = 0; i < notif->count; i++) {
        notification_item_t *item = &notif->items[i];
        if (!item->hover && !item->dismissing) {
            item->dismissing = true;
            any_dismissing = true;
        }
    }
    if (any_dismissing && notif->server) {
        schedule_all_outputs(notif->server);
    }
    return 0;
}

static void notifications_arm_dismiss_timer(aurade_notifications_t *notif) {
    if (!notif || notif->count <= 0 || !notif->server || !notif->server->wl_display) return;
    if (!notif->dismiss_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(notif->server->wl_display);
        notif->dismiss_timer = wl_event_loop_add_timer(loop, notifications_dismiss_timer_cb, notif);
    }
    double min_timer = 9999.0;
    for (int i = 0; i < notif->count; i++) {
        if (!notif->items[i].hover && !notif->items[i].dismissing) {
            if (notif->items[i].timer < min_timer) {
                min_timer = notif->items[i].timer;
            }
        }
    }
    if (min_timer < 9000.0) {
        int delay = (int)(min_timer * 1000.0);
        if (delay < 16) delay = 16;
        wl_event_source_timer_update(notif->dismiss_timer, delay);
    } else {
        if (notif->dismiss_timer) wl_event_source_timer_update(notif->dismiss_timer, 0);
    }
}

void notifications_tick(aurade_notifications_t *notif, double dt) {
    if (!notif) return;

    if (notif->dnd_pulse_active) {
        notif->dnd_pulse_elapsed += dt;
        if (notif->dnd_pulse_elapsed >= DND_PULSE_DURATION) {
            notif->dnd_pulse_active = false;
            notif->dnd_pulse_elapsed = 0.0;
            if (notif->dnd_scene_buffer) {
                wlr_scene_node_set_enabled(&notif->dnd_scene_buffer->node, false);
            }
        } else {
            notifications_render_dnd_pulse(notif);
        }
        if (notif->server) schedule_all_outputs(notif->server);
    }

    if (fabs(notif->nc_progress - notif->nc_target) > 0.002) {
        double prev = notif->nc_progress;
        notif->nc_progress += (notif->nc_target - notif->nc_progress) * (1.0 - exp(-15.0 * dt));
        if (fabs(notif->nc_progress - notif->nc_target) <= 0.002) {
            notif->nc_progress = notif->nc_target;
        }
        if ((prev <= 0.05 && notif->nc_progress > 0.05) || notif->nc_progress == notif->nc_target || notif->nc_progress > 0.002) {
            notifications_nc_render(notif);
        }
        if (notif->server) schedule_all_outputs(notif->server);
    }

    bool nc_hist_anim = false;
    for (int i = 0; i < notif->history_count; ) {
        notif_history_item_t *hi = &notif->history[i];
        if (!hi->dismissing) {
            i++;
            continue;
        }
        nc_hist_anim = true;
        if (hi->dismiss_delay > 0.0) {
            hi->dismiss_delay -= dt;
            if (hi->dismiss_delay < 0.0) hi->dismiss_delay = 0.0;
            i++;
            continue;
        }
        hi->dismiss_progress += dt * 4.2;
        if (hi->dismiss_progress >= 1.0) {
            if (hi->icon_surface) {
                aura_image_unref(hi->icon_surface);
                hi->icon_surface = NULL;
            }
            for (int j = i; j < notif->history_count - 1; j++) {
                notif->history[j] = notif->history[j + 1];
            }
            notif->history_count--;
            if (notif->history_count == 0) {
                notif->nc_scroll_y = 0.0;
                notif->nc_clear_hover = false;
            }
        } else {
            i++;
        }
    }
    if (nc_hist_anim) {
        notifications_nc_render(notif);
        if (notif->server) schedule_all_outputs(notif->server);
    }

    if (notif->count <= 0) return;

    bool needs_redraw = false;
    for (int i = 0; i < notif->count; i++) {
        notification_item_t *item = &notif->items[i];

        if (!item->dismissing) {
            if (item->slide_progress < 1.0) {
                item->slide_progress += dt * 5.0; // Slide in smoothly in ~0.2s
                if (item->slide_progress > 1.0) item->slide_progress = 1.0;
                needs_redraw = true;
            }
            if (item->alpha < 1.0) {
                item->alpha += dt * 5.0;
                if (item->alpha > 1.0) item->alpha = 1.0;
                needs_redraw = true;
            }

            // Pause countdown when mouse hovers over the notification
            if (!item->hover) {
                item->timer -= dt;
                if (item->timer <= 0.0) {
                    item->dismissing = true;
                }
            }
        } else {
            // Dismiss animation: slide out right & fade
            item->slide_progress -= dt * 4.5;
            item->alpha -= dt * 4.5;
            needs_redraw = true;

            if (item->slide_progress <= 0.0 || item->alpha <= 0.0) {
                emit_signal_closed(notif, item->id, 1);
                if (item->icon_surface) {
                    aura_image_unref(item->icon_surface);
                    item->icon_surface = NULL;
                }
                for (int j = i; j < notif->count - 1; j++) {
                    notif->items[j] = notif->items[j + 1];
                }
                notif->count--;
                memset(&notif->items[notif->count], 0, sizeof(notif->items[notif->count]));
                i--;
                continue;
            }
        }
    }

    if (notif->count > 0) {
        if (needs_redraw) {
            notifications_render(notif);
            if (notif->server) schedule_all_outputs(notif->server);
        }
        if (!notifications_is_animating(notif)) {
            notifications_arm_dismiss_timer(notif);
        }
    } else {
        if (notif->dismiss_timer) {
            wl_event_source_timer_update(notif->dismiss_timer, 0);
        }
        if (notif->scene_buffer) {
            wlr_scene_node_set_enabled(&notif->scene_buffer->node, false);
        }
        for (int i = 0; i < NOTIF_MAX_VISIBLE; i++) {
            if (notif->blur_nodes[i]) {
                wlr_scene_node_set_enabled(&notif->blur_nodes[i]->node, false);
            }
        }
    }
}

void notifications_render(aurade_notifications_t *notif) {
    if (!notif) return;

    if (notif->count <= 0) {
        for (int i = 0; i < NOTIF_MAX_VISIBLE; i++) {
            if (notif->blur_nodes[i]) {
                wlr_scene_node_set_enabled(&notif->blur_nodes[i]->node, false);
            }
        }
        if (notif->scene_buffer) {
            wlr_scene_node_set_enabled(&notif->scene_buffer->node, false);
        }
        return;
    }

    if (nvg_renderer_available() && notif->nvg_buf && notif->scene_buffer) {
        NVGcontext *vg = nvg_buffer_begin(notif->nvg_buf);
        if (vg) {
            const style_rule_t *sr_n = notif->server ? styles_get(notif->server->styles, "notification", STYLE_STATE_NORMAL) : NULL;
            float nr = (sr_n && sr_n->has_border_radius) ? sr_n->border_radius : 16.0f;
            int pos_x = notif_toast_screen_x(notif);
            int pos_y = 28 + (int)roundf((sr_n && sr_n->has_margin_top) ? sr_n->margin_top : 8.0f);
            if (sr_n && sr_n->has_position) {
                if (sr_n->position == STYLE_POS_TOP_LEFT || sr_n->position == STYLE_POS_BOTTOM_LEFT) {
                    pos_x = (int)roundf(sr_n->has_margin_left ? sr_n->margin_left : 8.0f);
                }
                if (sr_n->position == STYLE_POS_BOTTOM_LEFT || sr_n->position == STYLE_POS_BOTTOM_RIGHT) {
                    pos_y = notif->screen_height - NOTIF_BUFFER_H - (int)roundf(sr_n->has_margin_bottom ? sr_n->margin_bottom : 24.0f);
                    if (pos_y < 36) pos_y = 36;
                }
            }
            wlr_scene_node_set_position(&notif->scene_buffer->node, pos_x, pos_y);
            glass_element_t gn = notif->server ? notif->server->config.glass_notifications : (glass_element_t){ 0.88, 1.0, true };
            bool blur_enabled = (gn.blur > 0.01 || gn.liquid_glass);

            double cur_y = 10.0;
            for (int i = 0; i < notif->count; i++) {
                notification_item_t *item = &notif->items[i];

                double slide_off = (1.0 - item->slide_progress) * 360.0;
                float cx = (float)(NOTIF_PAD_X + slide_off);
                float cy = (float)cur_y;
                float cw = (float)NOTIF_CARD_W;
                float pad = 14.0f;
                float avatar_sz = 38.0f;
                float text_x_rel = pad + avatar_sz + 12.0f; // 64px
                float text_w = cw - text_x_rel - pad;
                int body_lines = item->body[0] ? nvg_count_wrapped_lines(vg, item->body, 11.8f, text_w, 3) : 0;
                double ch_d = (body_lines > 0)
                    ? (47.0 + (double)body_lines * (11.8 * 1.38) + (double)pad)
                    : (43.0 + (double)pad);
                if (ch_d < 66.0) ch_d = 66.0;
                float ch = (float)ch_d;
                item->card_y = cur_y;
                item->card_h = ch_d;

                float a = (float)item->alpha;
                if (a < 0.0f) a = 0.0f;
                if (a > 1.0f) a = 1.0f;

                if (i < NOTIF_MAX_VISIBLE && notif->blur_nodes[i]) {
                    if (blur_enabled && a > 0.05f && item->slide_progress > 0.05) {
                        int bx = pos_x + (int)lround(cx);
                        int by = pos_y + (int)lround(cy);
                        wlr_scene_blur_set_size(notif->blur_nodes[i], (int)lround(cw), (int)lround(ch));
                        wlr_scene_blur_set_corner_radius(notif->blur_nodes[i], (int)roundf(nr));
                        wlr_scene_node_set_position(&notif->blur_nodes[i]->node, bx, by);
                        wlr_scene_blur_set_alpha(notif->blur_nodes[i], a);
                        wlr_scene_blur_set_liquid_glass(notif->blur_nodes[i], gn.liquid_glass);
                        wlr_scene_blur_set_strength(notif->blur_nodes[i], (float)gn.blur);
                        wlr_scene_node_set_enabled(&notif->blur_nodes[i]->node, true);
                        wlr_scene_node_place_below(&notif->blur_nodes[i]->node, &notif->scene_buffer->node);
                    } else {
                        wlr_scene_node_set_enabled(&notif->blur_nodes[i]->node, false);
                    }
                }

                bool dark = !notif->server || notif->server->config.dark_mode;
                float tr = dark ? 1.0f : 0.10f, tg = dark ? 1.0f : 0.11f, tb = dark ? 1.0f : 0.14f;
                float hr = dark ? 1.0f : 0.0f;

                nvg_draw_drop_shadow(vg, cx, cy, cw, ch, nr, 14.0f, (dark ? 0.45f : 0.22f) * a);
                if (sr_n && (sr_n->has_bg || sr_n->has_bg_grad)) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, cx, cy, cw, ch, nr);
                    if (sr_n->has_bg_grad) {
                        nvgFillPaint(vg, nvgLinearGradient(vg, cx, cy, cx, cy + ch,
                                                           nvgRGBAf(sr_n->bg_grad_start.r, sr_n->bg_grad_start.g,
                                                                    sr_n->bg_grad_start.b, sr_n->bg_grad_start.a * a),
                                                           nvgRGBAf(sr_n->bg_grad_end.r, sr_n->bg_grad_end.g,
                                                                    sr_n->bg_grad_end.b, sr_n->bg_grad_end.a * a)));
                    } else {
                        nvgFillColor(vg, nvgRGBAf(sr_n->bg.r, sr_n->bg.g, sr_n->bg.b, sr_n->bg.a * a));
                    }
                    nvgFill(vg);
                    style_color_t bc = sr_n->has_border_color ? sr_n->border_color : (style_color_t){1, 1, 1, 0.22f};
                    nvgStrokeColor(vg, nvgRGBAf(bc.r, bc.g, bc.b, bc.a * a));
                    nvgStrokeWidth(vg, sr_n->has_border_width ? sr_n->border_width : 1.0f);
                    nvgStroke(vg);
                } else if (!dark) {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, cx, cy, cw, ch, nr);
                    nvgFillPaint(vg, nvgLinearGradient(vg, cx, cy, cx, cy + ch,
                                                       nvgRGBAf(0.96f, 0.97f, 0.99f, (float)gn.opacity * a),
                                                       nvgRGBAf(0.90f, 0.92f, 0.96f, fminf(1.0f, (float)gn.opacity + 0.06f) * a)));
                    nvgFill(vg);
                    nvg_draw_refractive_glass_rim(vg, cx, cy, cw, ch, nr, 0.85f * a);
                } else {
                    nvg_draw_glass_panel(vg, cx, cy, cw, ch, nr, 0.12f, 0.13f, 0.17f, (float)gn.opacity * a);
                }

                bool is_telegram = strcasestr(item->app_name, "telegram") != NULL ||
                                   strcasestr(item->app_icon, "telegram") != NULL;
                int img = item->icon_surface ? nvg_icon_image_from_aura(vg, item->icon_surface) : 0;

                // Single clean app/avatar icon centered vertically on the left (14px from left edge)
                float avatar_cx = cx + pad + avatar_sz * 0.5f;
                float avatar_cy = cy + ch * 0.5f;

                if (img > 0) {
                    NVGpaint ip = nvgImagePattern(vg, avatar_cx - avatar_sz * 0.5f,
                                                  avatar_cy - avatar_sz * 0.5f,
                                                  avatar_sz, avatar_sz, 0.0f, img, a);
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, avatar_cx - avatar_sz * 0.5f,
                                   avatar_cy - avatar_sz * 0.5f,
                                   avatar_sz, avatar_sz, 10.0f);
                    nvgFillPaint(vg, ip);
                    nvgFill(vg);
                } else if (is_telegram) {
                    nvg_draw_telegram_paper_plane(vg, avatar_cx, avatar_cy, avatar_sz, a);
                } else {
                    nvgBeginPath(vg);
                    nvgRoundedRect(vg, avatar_cx - avatar_sz * 0.5f,
                                   avatar_cy - avatar_sz * 0.5f,
                                   avatar_sz, avatar_sz, 10.0f);
                    nvgFillColor(vg, dark ? nvgRGBAf(0.22f, 0.24f, 0.32f, 0.95f * a)
                                          : nvgRGBAf(0.18f, 0.22f, 0.30f, 0.88f * a));
                    nvgFill(vg);
                    char initial[2] = { item->summary[0] ? item->summary[0] : (item->app_name[0] ? item->app_name[0] : 'N'), '\0' };
                    nvg_draw_text(vg, initial, 16.0f, true, 1.0f, 1.0f, 1.0f, 0.95f * a, avatar_cx, avatar_cy, true, true);
                }

                // Clean 3-tier hierarchy with symmetrical 14px padding on all 4 sides:
                // 1) App name (muted, top) + close button on the right
                // 2) Title / Summary (bold)
                // 3) Message body (up to 3 wrapped lines with preserved line breaks)
                float text_x = cx + text_x_rel;
                float top_row_cy = cy + pad + 5.5f;
                nvg_draw_text_clamped(vg, item->app_name, 11.0f, false,
                                      dark ? 0.72f : tr, dark ? 0.76f : tg, dark ? 0.84f : tb,
                                      (dark ? 0.85f : 0.62f) * a,
                                      text_x, top_row_cy, text_w - 22.0f);

                float close_x = cx + cw - pad - 4.0f;
                float close_y = top_row_cy;
                if (item->close_hover) {
                    nvgBeginPath(vg);
                    nvgCircle(vg, close_x, close_y, 9.0f);
                    nvgFillColor(vg, nvgRGBAf(hr, hr, hr, (dark ? 0.22f : 0.12f) * a));
                    nvgFill(vg);
                }
                nvgBeginPath(vg);
                nvgMoveTo(vg, close_x - 3.2f, close_y - 3.2f);
                nvgLineTo(vg, close_x + 3.2f, close_y + 3.2f);
                nvgMoveTo(vg, close_x + 3.2f, close_y - 3.2f);
                nvgLineTo(vg, close_x - 3.2f, close_y + 3.2f);
                nvgStrokeColor(vg, nvgRGBAf(tr, tg, tb, (item->close_hover ? 1.0f : 0.65f) * a));
                nvgStrokeWidth(vg, 1.4f);
                nvgLineCap(vg, NVG_ROUND);
                nvgStroke(vg);

                nvg_draw_text_clamped(vg, item->summary[0] ? item->summary : item->app_name,
                                      13.2f, true, tr, tg, tb, 0.98f * a,
                                      text_x, cy + 36.0f, text_w);
                if (item->body[0] != '\0') {
                    nvg_draw_wrapped_text(vg, item->body, 11.8f,
                                          dark ? 0.88f : tr, dark ? 0.90f : tg, dark ? 0.94f : tb,
                                          (dark ? 0.90f : 0.80f) * a,
                                          text_x, cy + 47.0f, text_w, 3);
                }

                cur_y += ch_d + NOTIF_GAP;
                if (cur_y > NOTIF_BUFFER_H - 90.0) break;
            }

            for (int i = notif->count; i < NOTIF_MAX_VISIBLE; i++) {
                if (notif->blur_nodes[i]) {
                    wlr_scene_node_set_enabled(&notif->blur_nodes[i]->node, false);
                }
            }

            nvg_buffer_end(notif->nvg_buf, notif->scene_buffer);
            return;
        }
    }
}

bool notifications_pointer_owns(aurade_notifications_t *notif, double x, double y) {
    if (!notif) return false;
    if (notifications_nc_pointer_owns(notif, x, y)) return true;
    if (notif->count <= 0) return false;

    int screen_x = notif_toast_screen_x(notif);
    int screen_y = 36;

    for (int i = 0; i < notif->count; i++) {
        notification_item_t *item = &notif->items[i];
        if (item->alpha < 0.1) continue;

        double card_sx = screen_x + NOTIF_PAD_X + (1.0 - item->slide_progress) * 360.0;
        double card_sy = screen_y + item->card_y;
        double card_w = NOTIF_CARD_W;
        double card_h = item->card_h > 0 ? item->card_h : 76.0;

        if (x >= card_sx && x <= card_sx + card_w &&
            y >= card_sy && y <= card_sy + card_h) {
            return true;
        }
    }
    return false;
}

static bool nc_handle_motion(aurade_notifications_t *notif, double mouse_x, double mouse_y) {
    if (!notif || notif->nc_progress <= 0.05) return false;

    double px, py, pw, ph;
    nc_panel_rect(notif, &px, &py, &pw, &ph);
    bool over_panel = (mouse_x >= px && mouse_x <= px + pw && mouse_y >= py && mouse_y <= py + ph);
    double lx = mouse_x - px;
    double ly = mouse_y - py;

    bool changed = false;

    int new_cal_nav = 0;
    if (over_panel && notif->nc_show_calendar) {
        double cx = NC_CAL_X, cy = NC_CAL_Y, cw = pw - 28.0;
        double nav_cy = cy + 22.0;
        double prev_cx = cx + cw - 46.0;
        double next_cx = cx + cw - 18.0;
        if (hypot(lx - prev_cx, ly - nav_cy) <= 13.0) {
            new_cal_nav = -1;
        } else if (hypot(lx - next_cx, ly - nav_cy) <= 13.0) {
            new_cal_nav = 1;
        } else if (lx >= cx + 8.0 && lx <= cx + 160.0 && ly >= cy + 8.0 && ly <= cy + 36.0) {
            new_cal_nav = 2;
        }
    }
    if (new_cal_nav != notif->cal_hover_nav) {
        notif->cal_hover_nav = new_cal_nav;
        changed = true;
    }

    double y_off = nc_content_y_off(notif);
    bool new_clear_hover = false;
    if (over_panel && notif->history_count > 0) {
        double btn_w = 70.0, btn_h = 24.0;
        double btn_x = pw - btn_w - 16.0, btn_y = y_off + 15.0;
        if (lx >= btn_x && lx <= btn_x + btn_w && ly >= btn_y && ly <= btn_y + btn_h) {
            new_clear_hover = true;
        }
    }
    if (new_clear_hover != notif->nc_clear_hover) {
        notif->nc_clear_hover = new_clear_hover;
        changed = true;
    }

    double list_top = y_off + 58.0;
    double list_h = ph - list_top - 14.0;
    for (int i = 0; i < notif->history_count; i++) {
        notif_history_item_t *hi = &notif->history[i];
        double cx = 14.0;
        double cy = list_top + hi->card_y - notif->nc_scroll_y;
        double cw = pw - 28.0;
        double ch = hi->card_h;

        bool was_h = hi->hover;
        bool was_ch = hi->close_hover;
        bool in_list = over_panel && ly >= list_top && ly <= list_top + list_h;
        hi->hover = in_list && (lx >= cx && lx <= cx + cw && ly >= cy && ly <= cy + ch);
        double bx = cx + cw - 16.0;
        double by = cy + 16.0;
        hi->close_hover = in_list && (hypot(lx - bx, ly - by) <= 12.0);
        if (hi->hover != was_h || hi->close_hover != was_ch) changed = true;
    }

    if (changed) {
        notifications_nc_render(notif);
        if (notif->server) schedule_all_outputs(notif->server);
    }
    return over_panel;
}

bool notifications_handle_motion(aurade_notifications_t *notif, double mouse_x, double mouse_y) {
    if (!notif) return false;
    bool nc_owned = nc_handle_motion(notif, mouse_x, mouse_y);
    if (notif->count <= 0) return nc_owned;

    notif->mouse_x = mouse_x;
    notif->mouse_y = mouse_y;

    int screen_x = notif_toast_screen_x(notif);
    int screen_y = 36;
    bool state_changed = false;

    for (int i = 0; i < notif->count; i++) {
        notification_item_t *item = &notif->items[i];
        double card_sx = screen_x + NOTIF_PAD_X + (1.0 - item->slide_progress) * 360.0;
        double card_sy = screen_y + item->card_y;
        double card_w = NOTIF_CARD_W;
        double card_h = item->card_h > 0 ? item->card_h : 76.0;

        bool was_hover = item->hover;
        bool was_close_hover = item->close_hover;

        bool is_over = (mouse_x >= card_sx && mouse_x <= card_sx + card_w &&
                        mouse_y >= card_sy && mouse_y <= card_sy + card_h);
        item->hover = is_over;

        double close_cx = card_sx + card_w - 18.0;
        double close_cy = card_sy + 17.0;
        item->close_hover = (hypot(mouse_x - close_cx, mouse_y - close_cy) <= 12.0);

        if (item->hover != was_hover || item->close_hover != was_close_hover) {
            state_changed = true;
        }
    }

    if (state_changed) {
        notifications_render(notif);
        if (notif->server) schedule_all_outputs(notif->server);
        notifications_arm_dismiss_timer(notif);
    }
    return nc_owned || notifications_pointer_owns(notif, mouse_x, mouse_y);
}

static bool app_name_matches(const char *app_id, const char *name) {
    if (!app_id || !*app_id || !name || !*name) return false;
    if (strcasestr(app_id, name) || strcasestr(name, app_id)) return true;
    if (strcasestr(name, "telegram") && (strcasestr(app_id, "telegram") || strcasestr(app_id, "org.telegram.desktop"))) return true;
    if (strcasestr(name, "browser") && (strcasestr(app_id, "firefox") || strcasestr(app_id, "chrome"))) return true;
    return false;
}

static void focus_or_launch_app(aurade_notifications_t *notif, const char *app_name) {
    if (!notif || !notif->server || !app_name || !app_name[0]) return;
    bool found = false;
    aurade_view_t *view;
    wl_list_for_each(view, &notif->server->views, link) {
        const char *app_id = view->xdg_toplevel ? view->xdg_toplevel->app_id :
            (view->xwayland_surface ? view->xwayland_surface->class : NULL);
        if (app_id && app_name_matches(app_id, app_name)) {
            view->demands_attention = false;
            view_restore(view);
            found = true;
            break;
        }
    }
    if (!found && notif->server->apps) {
        desktop_app_t *app = apps_find(notif->server->apps, app_name);
        if (app && app->exec[0]) {
            app_launch_command(app->exec);
        }
    }
}

static bool nc_handle_click(aurade_notifications_t *notif, double mouse_x, double mouse_y) {
    if (!notif || notif->nc_progress <= 0.05) return false;
    double px, py, pw, ph;
    nc_panel_rect(notif, &px, &py, &pw, &ph);
    if (mouse_x < px || mouse_x > px + pw || mouse_y < py || mouse_y > py + ph) {
        return false;
    }

    double lx = mouse_x - px;
    double ly = mouse_y - py;

    if (notif->nc_show_calendar) {
        nc_cal_ensure_init(notif);
        double cx = NC_CAL_X, cy = NC_CAL_Y, cw = pw - 28.0;
        double nav_cy = cy + 22.0;
        double prev_cx = cx + cw - 46.0;
        double next_cx = cx + cw - 18.0;
        if (hypot(lx - prev_cx, ly - nav_cy) <= 13.0) {
            notif->cal_month--;
            if (notif->cal_month < 0) { notif->cal_month = 11; notif->cal_year--; }
            notifications_nc_render(notif);
            if (notif->server) schedule_all_outputs(notif->server);
            return true;
        } else if (hypot(lx - next_cx, ly - nav_cy) <= 13.0) {
            notif->cal_month++;
            if (notif->cal_month > 11) { notif->cal_month = 0; notif->cal_year++; }
            notifications_nc_render(notif);
            if (notif->server) schedule_all_outputs(notif->server);
            return true;
        } else if (lx >= cx + 8.0 && lx <= cx + 160.0 && ly >= cy + 8.0 && ly <= cy + 36.0) {
            nc_cal_reset_today(notif);
            notifications_nc_render(notif);
            if (notif->server) schedule_all_outputs(notif->server);
            return true;
        }
    }

    double y_off = nc_content_y_off(notif);

    if (notif->history_count > 0) {
        double btn_w = 70.0, btn_h = 24.0;
        double btn_x = pw - btn_w - 16.0, btn_y = y_off + 15.0;
        if (lx >= btn_x && lx <= btn_x + btn_w && ly >= btn_y && ly <= btn_y + btn_h) {
            for (int i = 0; i < notif->history_count; i++) {
                if (!notif->history[i].dismissing) {
                    notif->history[i].dismissing = true;
                    notif->history[i].dismiss_progress = 0.0;
                    notif->history[i].dismiss_delay = (double)(i < 8 ? i : 8) * 0.035;
                    notif->history[i].hover = false;
                    notif->history[i].close_hover = false;
                }
            }
            notif->nc_clear_hover = false;
            notifications_nc_render(notif);
            if (notif->server) schedule_all_outputs(notif->server);
            return true;
        }
    }

    double list_top = y_off + 58.0;
    double list_h = ph - list_top - 14.0;
    if (ly >= list_top && ly <= list_top + list_h) {
        for (int i = 0; i < notif->history_count; i++) {
            notif_history_item_t *hi = &notif->history[i];
            double cx = 14.0;
            double cy = list_top + hi->card_y - notif->nc_scroll_y;
            double cw = pw - 28.0;
            double ch = hi->card_h;

            if (lx >= cx && lx <= cx + cw && ly >= cy && ly <= cy + ch) {
                double bx = cx + cw - 16.0;
                double by = cy + 16.0;
                if (hypot(lx - bx, ly - by) <= 14.0) {
                    if (!hi->dismissing) {
                        hi->dismissing = true;
                        hi->dismiss_progress = 0.0;
                        hi->dismiss_delay = 0.0;
                        hi->hover = false;
                        hi->close_hover = false;
                        notifications_nc_render(notif);
                        if (notif->server) schedule_all_outputs(notif->server);
                    }
                    return true;
                } else {
                    char app_copy[64];
                    snprintf(app_copy, sizeof(app_copy), "%s", hi->app_name);
                    notifications_nc_close(notif);
                    focus_or_launch_app(notif, app_copy);
                    return true;
                }
            }
        }
    }
    return true;
}

bool notifications_handle_click(aurade_notifications_t *notif, double mouse_x, double mouse_y) {
    if (!notif) return false;
    if (nc_handle_click(notif, mouse_x, mouse_y)) return true;
    if (notif->count <= 0) return false;

    int screen_x = notif_toast_screen_x(notif);
    int screen_y = 36;

    for (int i = 0; i < notif->count; i++) {
        notification_item_t *item = &notif->items[i];
        if (item->dismissing || item->alpha < 0.1) continue;

        double card_sx = screen_x + NOTIF_PAD_X + (1.0 - item->slide_progress) * 360.0;
        double card_sy = screen_y + item->card_y;
        double card_w = NOTIF_CARD_W;
        double card_h = item->card_h > 0 ? item->card_h : 76.0;

        if (mouse_x >= card_sx && mouse_x <= card_sx + card_w &&
            mouse_y >= card_sy && mouse_y <= card_sy + card_h) {

            double close_cx = card_sx + card_w - 18.0;
            double close_cy = card_sy + 17.0;

            if (hypot(mouse_x - close_cx, mouse_y - close_cy) <= 14.0) {
                // Clicked close button
                item->dismissing = true;
                emit_signal_closed(notif, item->id, 2);
            } else {
                // Clicked notification body: invoke default action and focus/launch app
                emit_signal_action(notif, item->id, "default");
                item->dismissing = true;
                focus_or_launch_app(notif, item->app_name);
            }

            notifications_render(notif);
            if (notif->server) schedule_all_outputs(notif->server);
            return true;
        }
    }
    return false;
}

void notifications_nc_open(aurade_notifications_t *notif) {
    if (!notif) return;
    if (notif->server) {
        if ((notif->server->launchpad && notif->server->launchpad->active) ||
            (notif->server->mission_control && notif->server->mission_control->active) ||
            notif->server->gesture_mode == GESTURE_MODE_LAUNCHPAD ||
            notif->server->gesture_mode == GESTURE_MODE_MISSION_CONTROL) {
            return;
        }
    }
    nc_cal_reset_today(notif);
    notif->nc_show_calendar = true;
    notif->cal_hover_nav = 0;
    notif->nc_open = true;
    notif->nc_target = 1.0;
    if (notif->nc_progress <= 0.002) notif->nc_progress = 0.01;
    notifications_nc_render(notif);
    if (notif->server) {
        if (notif->server->topbar) topbar_render(notif->server->topbar);
        schedule_all_outputs(notif->server);
    }
}

void notifications_nc_close(aurade_notifications_t *notif) {
    if (!notif) return;
    notif->nc_open = false;
    notif->nc_target = 0.0;
    notif->cal_hover_nav = 0;
    if (notif->server) {
        if (notif->server->topbar) topbar_render(notif->server->topbar);
        schedule_all_outputs(notif->server);
    }
}

void notifications_nc_toggle(aurade_notifications_t *notif) {
    if (!notif) return;
    if (notif->nc_open) notifications_nc_close(notif);
    else notifications_nc_open(notif);
}

void notifications_nc_toggle_calendar(aurade_notifications_t *notif) {
    if (!notif) return;
    if (notif->nc_open) notifications_nc_close(notif);
    else notifications_nc_open(notif);
}

bool notifications_nc_is_open(const aurade_notifications_t *notif) {
    return notif && (notif->nc_open || notif->nc_progress > 0.05);
}

bool notifications_nc_calendar_is_open(const aurade_notifications_t *notif) {
    return notif && notif->nc_open && notif->nc_show_calendar;
}

bool notifications_nc_pointer_owns(const aurade_notifications_t *notif, double x, double y) {
    if (!notif || notif->nc_progress <= 0.05) return false;
    double px, py, pw, ph;
    nc_panel_rect(notif, &px, &py, &pw, &ph);
    return (x >= px && x <= px + pw && y >= py && y <= py + ph);
}

bool notifications_nc_handle_scroll(aurade_notifications_t *notif, double delta_y) {
    if (!notif || notif->nc_progress <= 0.05) return false;
    notif->nc_scroll_y += delta_y * 1.2;
    if (notif->nc_scroll_y < 0.0) notif->nc_scroll_y = 0.0;
    if (notif->nc_scroll_y > notif->nc_max_scroll) notif->nc_scroll_y = notif->nc_max_scroll;
    notifications_nc_render(notif);
    if (notif->server) schedule_all_outputs(notif->server);
    return true;
}
