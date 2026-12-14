#include "widgets.h"
#include "desktop_icons.h"
#include "topbar.h"
#include <gio/gio.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define WIDGET_SMALL_W   176
#define WIDGET_MEDIUM_W  366
#define WIDGET_H         176
#define WIDGET_GRID_X0   24
#define WIDGET_GRID_Y0   54
#define WIDGET_GRID_STEP 190
#define WIDGET_RADIUS    22

typedef enum {
    DEV_KIND_LAPTOP = 0,
    DEV_KIND_HEADPHONES,
    DEV_KIND_KEYBOARD,
    DEV_KIND_MOUSE,
    DEV_KIND_OTHER,
} bat_dev_kind_t;

typedef struct {
    char name[64];
    int percent;
    bool charging;
    bat_dev_kind_t kind;
} bat_device_t;

typedef struct {
    nvg_buffer_t *buffer;
    struct wlr_scene_buffer *scene_buffer;
    struct wlr_scene_blur *blur_node;
    struct wlr_scene_buffer *swipe_clone;
    struct wlr_scene_blur *swipe_blur_clone;
    int width;
    int height;
    char output_text[512];
    char last_updated[16];
    time_t last_exec_time;
    bool exec_running;
} widget_slot_t;

struct aurade_widgets {
    aurade_server_t *server;
    widget_slot_t slots[MAX_DESKTOP_WIDGETS];

    // Grid snap preview overlay during drag
    nvg_buffer_t *snap_buffer;
    struct wlr_scene_buffer *snap_scene;
    int snap_w, snap_h;
    int snap_x, snap_y;

    // Battery / Headphones cache (updated in background thread)
    pthread_mutex_t bat_lock;
    bat_device_t bat_devices[4];
    int bat_count;
    time_t last_bat_poll;
    bool bat_poll_running;

    // Quick Notes state
    char notes_text[2048];
    int notes_len;
    int notes_cursor;
    int notes_sel_anchor;       // -1 = no selection, else selection anchor byte offset
    bool notes_selecting;       // true while left-dragging inside Notes body
    int notes_row_start[256];
    int notes_row_end[256];
    int notes_total_rows;
    int notes_scroll_line;
    bool notes_focused;
    int notes_widget_idx;
    time_t notes_saved_until;
    char notes_saved_label[64];

    // Drag & Hover state
    int hovered_idx;
    int drag_idx;
    bool drag_pending;
    bool dragging;
    double drag_start_x, drag_start_y;
    int drag_orig_x, drag_orig_y;

    // Last clock second rendered
    int last_sec;
    int last_min;
    int last_day;

    float opacity;
    int swipe_x1, swipe_x2;
    bool swipe_has_second;
};

typedef enum {
    W_ALIGN_LEFT = 0,
    W_ALIGN_CENTER,
    W_ALIGN_RIGHT,
} widget_align_t;

static void draw_text_nvg(NVGcontext *vg, const char *text, float size_px, bool bold,
                          float r, float g, float b, float a,
                          float x, float y, float w, widget_align_t align,
                          int max_lines, bool shadow) {
    if (!vg || !text || !*text || a <= 0.0f) return;

    if (max_lines == 1) {
        if (align == W_ALIGN_CENTER) {
            float cx = x + (w > 0.0f ? w * 0.5f : 0.0f);
            if (shadow) {
                nvg_draw_text_shadowed(vg, text, size_px, bold, r, g, b, a, 0.35f * a,
                                       cx, y, true, false);
            } else {
                nvg_draw_text(vg, text, size_px, bold, r, g, b, a, cx, y, true, false);
            }
        } else if (align == W_ALIGN_RIGHT) {
            float tw = nvg_text_width(vg, text, size_px, bold);
            float rx = x + w - tw;
            if (shadow) {
                nvg_draw_text_shadowed(vg, text, size_px, bold, r, g, b, a, 0.35f * a,
                                       rx, y, false, false);
            } else {
                nvg_draw_text(vg, text, size_px, bold, r, g, b, a, rx, y, false, false);
            }
        } else {
            if (w > 0.0f) {
                float my = y + size_px * 0.55f;
                if (shadow) {
                    nvg_draw_text_clamped(vg, text, size_px, bold, 0.0f, 0.0f, 0.0f, 0.35f * a,
                                          x, my + 1.0f, w);
                }
                nvg_draw_text_clamped(vg, text, size_px, bold, r, g, b, a, x, my, w);
            } else if (shadow) {
                nvg_draw_text_shadowed(vg, text, size_px, bold, r, g, b, a, 0.35f * a,
                                       x, y, false, false);
            } else {
                nvg_draw_text(vg, text, size_px, bold, r, g, b, a, x, y, false, false);
            }
        }
        return;
    }

    // Multi-line wrapped text using NanoVG line breaker
    if (max_lines <= 0) max_lines = 16;
    if (max_lines > 32) max_lines = 32;
    float break_w = (w > 1.0f) ? w : 10000.0f;

    // Ensure font face and size are set on vg before nvgTextBreakLines
    (void)nvg_text_width(vg, " ", size_px, bold);

    NVGtextRow rows[32];
    int nrows = nvgTextBreakLines(vg, text, NULL, break_w, rows, max_lines);
    float line_h = size_px * 1.38f;
    char line_buf[512];

    for (int i = 0; i < nrows; i++) {
        size_t len = (size_t)(rows[i].end - rows[i].start);
        if (len >= sizeof(line_buf)) len = sizeof(line_buf) - 1;
        memcpy(line_buf, rows[i].start, len);
        line_buf[len] = '\0';
        float ly = y + i * line_h;
        if (shadow) {
            nvg_draw_text_shadowed(vg, line_buf, size_px, bold, r, g, b, a, 0.35f * a,
                                   x, ly, false, false);
        } else {
            nvg_draw_text(vg, line_buf, size_px, bold, r, g, b, a, x, ly, false, false);
        }
    }
}

static int widget_width_for_cfg(const aurade_config_t *cfg, int idx) {
    if (strcmp(cfg->widgets[idx].size, "medium") == 0) return WIDGET_MEDIUM_W;
    return WIDGET_SMALL_W;
}

static void notes_ensure_dir(char *dir_out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home || !home[0]) home = "/tmp";
    snprintf(dir_out, cap, "%s/notes", home);
    mkdir(dir_out, 0755);
}

static void notes_default_path(char *out, size_t cap) {
    char dir[480];
    notes_ensure_dir(dir, sizeof(dir));
    snprintf(out, cap, "%s/quick_note.txt", dir);
}

static void notes_load(aurade_widgets_t *w, const char *custom_path) {
    char path[512];
    if (custom_path && *custom_path && strchr(custom_path, '/')) {
        snprintf(path, sizeof(path), "%s", custom_path);
    } else {
        notes_default_path(path, sizeof(path));
    }
    FILE *f = fopen(path, "r");
    if (!f && (!custom_path || !*custom_path)) {
        // Fallback: migrate legacy quick_note.txt if present
        const char *home = getenv("HOME");
        if (home && home[0]) {
            char legacy[512];
            snprintf(legacy, sizeof(legacy), "%s/.config/aurade/quick_note.txt", home);
            f = fopen(legacy, "r");
        }
    }
    if (!f) {
        w->notes_text[0] = '\0';
        w->notes_len = 0;
        w->notes_cursor = 0;
        w->notes_scroll_line = 0;
        return;
    }
    size_t n = fread(w->notes_text, 1, sizeof(w->notes_text) - 1, f);
    fclose(f);
    w->notes_text[n] = '\0';
    w->notes_len = (int)n;
    w->notes_cursor = w->notes_len;
    w->notes_scroll_line = 0;
}

static void notes_save_internal(const aurade_widgets_t *w, const char *custom_path) {
    char path[512];
    if (custom_path && *custom_path && strchr(custom_path, '/')) {
        snprintf(path, sizeof(path), "%s", custom_path);
    } else {
        notes_default_path(path, sizeof(path));
    }
    FILE *f = fopen(path, "w");
    if (!f) return;
    fwrite(w->notes_text, 1, (size_t)w->notes_len, f);
    fclose(f);
}

static void notes_export_desktop_txt(aurade_widgets_t *w) {
    char notes_dir[480];
    notes_ensure_dir(notes_dir, sizeof(notes_dir));

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char fname[128], full[640];
    strftime(fname, sizeof(fname), "Note_%Y-%m-%d_%H-%M-%S.txt", &tm_now);
    snprintf(full, sizeof(full), "%s/%s", notes_dir, fname);

    FILE *f = fopen(full, "w");
    if (f) {
        fwrite(w->notes_text, 1, (size_t)w->notes_len, f);
        fclose(f);
        w->notes_saved_until = now + 3;
        snprintf(w->notes_saved_label, sizeof(w->notes_saved_label), "Saved to ~/notes");
    }
    // Also update quick_note.txt in ~/notes
    notes_save_internal(w, NULL);
}

/* ---- Background Battery & Bluetooth Headphones Probing ---- */

static bool read_sysfs_line(const char *path, char *out, size_t cap) {
    FILE *f = fopen(path, "r");
    if (!f) return false;
    if (!fgets(out, (int)cap, f)) { fclose(f); return false; }
    fclose(f);
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r' || out[l - 1] == ' ')) {
        out[--l] = '\0';
    }
    return true;
}

static bat_dev_kind_t classify_device_name(const char *s) {
    if (!s) return DEV_KIND_OTHER;
    if (strcasestr(s, "head") || strcasestr(s, "airpods") || strcasestr(s, "buds") ||
        strcasestr(s, "ear") || strcasestr(s, "pods") || strcasestr(s, "audio") ||
        strcasestr(s, "sony") || strcasestr(s, "bose") || strcasestr(s, "jbl") ||
        strcasestr(s, "bluez")) {
        return DEV_KIND_HEADPHONES;
    }
    if (strcasestr(s, "key") || strcasestr(s, "kbd")) return DEV_KIND_KEYBOARD;
    if (strcasestr(s, "mouse") || strcasestr(s, "trackpad")) return DEV_KIND_MOUSE;
    if (strcasestr(s, "BAT")) return DEV_KIND_LAPTOP;
    return DEV_KIND_OTHER;
}

static void *bat_poll_thread(void *arg) {
    aurade_widgets_t *w = arg;
    bat_device_t found[4];
    int count = 0;

    // 1. Probe /sys/class/power_supply/*
    DIR *d = opendir("/sys/class/power_supply");
    if (d) {
        struct dirent *ent;
        while ((ent = readdir(d)) != NULL && count < 4) {
            if (ent->d_name[0] == '.') continue;
            char p[320], type_s[64] = "", cap_s[32] = "", status_s[64] = "", model_s[64] = "";
            snprintf(p, sizeof(p), "/sys/class/power_supply/%s/type", ent->d_name);
            if (!read_sysfs_line(p, type_s, sizeof(type_s))) continue;
            if (strcmp(type_s, "Battery") != 0) continue;

            snprintf(p, sizeof(p), "/sys/class/power_supply/%s/capacity", ent->d_name);
            if (!read_sysfs_line(p, cap_s, sizeof(cap_s))) continue;

            snprintf(p, sizeof(p), "/sys/class/power_supply/%s/status", ent->d_name);
            read_sysfs_line(p, status_s, sizeof(status_s));

            snprintf(p, sizeof(p), "/sys/class/power_supply/%s/model_name", ent->d_name);
            if (!read_sysfs_line(p, model_s, sizeof(model_s)) || !model_s[0]) {
                snprintf(model_s, sizeof(model_s), "%s", ent->d_name);
            }

            int pct = atoi(cap_s);
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;

            bat_dev_kind_t kind = classify_device_name(ent->d_name);
            if (kind == DEV_KIND_OTHER) kind = classify_device_name(model_s);
            if (strncmp(ent->d_name, "BAT", 3) == 0) kind = DEV_KIND_LAPTOP;

            snprintf(found[count].name, sizeof(found[count].name), "%s", model_s);
            found[count].percent = pct;
            found[count].charging = (strcasecmp(status_s, "Charging") == 0);
            found[count].kind = kind;
            count++;
        }
        closedir(d);
    }

    // 2. Probe org.freedesktop.UPower for Bluetooth headphones / headsets / peripherals
    GDBusConnection *bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, NULL, NULL);
    if (bus && count < 4) {
        GVariant *devs = g_dbus_connection_call_sync(
            bus, "org.freedesktop.UPower", "/org/freedesktop/UPower",
            "org.freedesktop.UPower", "EnumerateDevices",
            NULL, G_VARIANT_TYPE("(ao)"), G_DBUS_CALL_FLAGS_NONE, 1000, NULL, NULL);
        if (devs) {
            GVariantIter *iter = NULL;
            g_variant_get(devs, "(ao)", &iter);
            const gchar *obj_path = NULL;
            while (iter && g_variant_iter_next(iter, "&o", &obj_path) && count < 4) {
                if (!obj_path || strstr(obj_path, "DisplayDevice") || strstr(obj_path, "line_power")) continue;
                GVariant *props = g_dbus_connection_call_sync(
                    bus, "org.freedesktop.UPower", obj_path,
                    "org.freedesktop.DBus.Properties", "GetAll",
                    g_variant_new("(s)", "org.freedesktop.UPower.Device"),
                    G_VARIANT_TYPE("(a{sv})"), G_DBUS_CALL_FLAGS_NONE, 500, NULL, NULL);
                if (!props) continue;

                guint32 up_type = 0, up_state = 0;
                gdouble pct = -1.0;
                const gchar *model = NULL;
                gboolean present = TRUE;

                GVariant *dict = g_variant_get_child_value(props, 0);
                GVariant *v = NULL;
                if ((v = g_variant_lookup_value(dict, "Type", G_VARIANT_TYPE_UINT32))) { up_type = g_variant_get_uint32(v); g_variant_unref(v); }
                if ((v = g_variant_lookup_value(dict, "State", G_VARIANT_TYPE_UINT32))) { up_state = g_variant_get_uint32(v); g_variant_unref(v); }
                if ((v = g_variant_lookup_value(dict, "Percentage", G_VARIANT_TYPE_DOUBLE))) { pct = g_variant_get_double(v); g_variant_unref(v); }
                if ((v = g_variant_lookup_value(dict, "IsPresent", G_VARIANT_TYPE_BOOLEAN))) { present = g_variant_get_boolean(v); g_variant_unref(v); }
                if ((v = g_variant_lookup_value(dict, "Model", G_VARIANT_TYPE_STRING))) { model = g_variant_get_string(v, NULL); }

                if (present && pct >= 0.0 && up_type != 1 /* LinePower */) {
                    bat_dev_kind_t kind = DEV_KIND_OTHER;
                    if (up_type == 2) kind = DEV_KIND_LAPTOP;
                    else if (up_type == 5) kind = DEV_KIND_MOUSE;
                    else if (up_type == 6) kind = DEV_KIND_KEYBOARD;
                    else if (up_type == 17 || up_type == 18 || up_type == 19 || up_type == 20) kind = DEV_KIND_HEADPHONES;
                    else if (model) kind = classify_device_name(model);

                    const char *mname = (model && *model) ? model : "Device";
                    bool dup = false;
                    for (int k = 0; k < count; k++) {
                        if (found[k].kind == kind && kind == DEV_KIND_LAPTOP) { dup = true; break; }
                        if (strcmp(found[k].name, mname) == 0) { dup = true; break; }
                    }
                    if (!dup) {
                        snprintf(found[count].name, sizeof(found[count].name), "%s", mname);
                        found[count].percent = (int)lround(pct);
                        found[count].charging = (up_state == 1);
                        found[count].kind = kind;
                        count++;
                    }
                }
                if (v && model) g_variant_unref(v);
                g_variant_unref(dict);
                g_variant_unref(props);
            }
            if (iter) g_variant_iter_free(iter);
            g_variant_unref(devs);
        }
        g_object_unref(bus);
    }

    pthread_mutex_lock(&w->bat_lock);
    w->bat_count = count;
    for (int i = 0; i < count; i++) w->bat_devices[i] = found[i];
    w->bat_poll_running = false;
    pthread_mutex_unlock(&w->bat_lock);
    return NULL;
}

static void trigger_bat_poll(aurade_widgets_t *w) {
    pthread_mutex_lock(&w->bat_lock);
    bool running = w->bat_poll_running;
    if (!running) w->bat_poll_running = true;
    pthread_mutex_unlock(&w->bat_lock);
    if (running) return;

    w->last_bat_poll = time(NULL);
    pthread_t th;
    if (pthread_create(&th, NULL, bat_poll_thread, w) == 0) {
        pthread_detach(th);
    } else {
        pthread_mutex_lock(&w->bat_lock);
        w->bat_poll_running = false;
        pthread_mutex_unlock(&w->bat_lock);
    }
}

/* ---- Background Custom Widget Command Runner ---- */

typedef struct {
    aurade_widgets_t *w;
    int idx;
    char command[256];
} custom_exec_arg_t;

static void *custom_exec_thread(void *arg) {
    custom_exec_arg_t *ea = arg;
    char buf[512] = "";
    FILE *fp = popen(ea->command, "r");
    if (fp) {
        size_t n = fread(buf, 1, sizeof(buf) - 1, fp);
        buf[n] = '\0';
        pclose(fp);
    } else {
        snprintf(buf, sizeof(buf), "(command failed)");
    }
    // Trim trailing whitespace
    size_t l = strlen(buf);
    while (l > 0 && (buf[l - 1] == '\n' || buf[l - 1] == '\r' || buf[l - 1] == ' ')) {
        buf[--l] = '\0';
    }
    if (!buf[0]) snprintf(buf, sizeof(buf), "(no output)");

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);

    if (ea->idx >= 0 && ea->idx < MAX_DESKTOP_WIDGETS) {
        snprintf(ea->w->slots[ea->idx].output_text, sizeof(ea->w->slots[ea->idx].output_text), "%s", buf);
        strftime(ea->w->slots[ea->idx].last_updated, sizeof(ea->w->slots[ea->idx].last_updated), "%H:%M", &tm_now);
        ea->w->slots[ea->idx].exec_running = false;
    }
    free(ea);
    return NULL;
}

static void trigger_custom_exec(aurade_widgets_t *w, int idx) {
    if (idx < 0 || idx >= MAX_DESKTOP_WIDGETS) return;
    if (w->slots[idx].exec_running) return;
    const char *cmd = w->server->config.widgets[idx].command;
    if (!cmd[0]) return;

    w->slots[idx].exec_running = true;
    w->slots[idx].last_exec_time = time(NULL);
    custom_exec_arg_t *ea = calloc(1, sizeof(*ea));
    if (!ea) { w->slots[idx].exec_running = false; return; }
    ea->w = w;
    ea->idx = idx;
    snprintf(ea->command, sizeof(ea->command), "%s", cmd);
    pthread_t th;
    if (pthread_create(&th, NULL, custom_exec_thread, ea) == 0) {
        pthread_detach(th);
    } else {
        w->slots[idx].exec_running = false;
        free(ea);
    }
}

/* ---- Rendering Helpers ---- */

static void draw_widget_glass_bg(NVGcontext *vg, int w, int h, bool dark,
                                 bool hovered, bool focused, const glass_element_t *gw,
                                 const aurade_styles_t *styles, const char *type) {
    float op = gw ? (float)gw->opacity : 0.68f;
    if (op < 0.0f) op = 0.0f;
    if (op > 1.0f) op = 1.0f;
    bool lg = gw ? gw->liquid_glass : false;

    const style_rule_t *sr_w = styles ? styles_get(styles, "widget", STYLE_STATE_NORMAL) : NULL;
    const style_rule_t *sr_wh = (styles && hovered) ? styles_get(styles, "widget", STYLE_STATE_HOVER) : NULL;
    char typed_sel[48] = {0};
    const style_rule_t *sr_t = NULL;
    if (styles && type && type[0]) {
        snprintf(typed_sel, sizeof(typed_sel), "widget-%s", type);
        sr_t = styles_get(styles, typed_sel, STYLE_STATE_NORMAL);
    }
    const style_rule_t *sr_eff = (sr_t && (sr_t->has_bg || sr_t->has_bg_grad || sr_t->has_border_radius || sr_t->has_border_color)) ? sr_t : sr_w;
    float rad = (sr_eff && sr_eff->has_border_radius) ? sr_eff->border_radius : (float)WIDGET_RADIUS;

    nvgBeginPath(vg);
    nvgRoundedRect(vg, 0.5f, 0.5f, (float)w - 1.0f, (float)h - 1.0f, rad);

    if (sr_eff && sr_eff->has_bg_grad) {
        nvgFillPaint(vg, nvgLinearGradient(vg, 0.0f, 0.0f, 0.0f, (float)h,
                                           nvgRGBAf(sr_eff->bg_grad_start.r, sr_eff->bg_grad_start.g,
                                                    sr_eff->bg_grad_start.b, sr_eff->bg_grad_start.a),
                                           nvgRGBAf(sr_eff->bg_grad_end.r, sr_eff->bg_grad_end.g,
                                                    sr_eff->bg_grad_end.b, sr_eff->bg_grad_end.a)));
        nvgFill(vg);
    } else if (sr_eff && sr_eff->has_bg) {
        nvgFillColor(vg, nvgRGBAf(sr_eff->bg.r, sr_eff->bg.g, sr_eff->bg.b, sr_eff->bg.a));
        nvgFill(vg);
    } else {
        NVGpaint pat;
        if (dark) {
            pat = nvgLinearGradient(vg, 0.0f, 0.0f, 0.0f, (float)h,
                                    nvgRGBAf(0.11f, 0.12f, 0.16f, op * 0.92f),
                                    nvgRGBAf(0.07f, 0.08f, 0.11f, op));
        } else {
            pat = nvgLinearGradient(vg, 0.0f, 0.0f, 0.0f, (float)h,
                                    nvgRGBAf(1.0f, 1.0f, 1.0f, op * 0.82f),
                                    nvgRGBAf(0.92f, 0.94f, 0.98f, op * 0.68f));
        }
        nvgFillPaint(vg, pat);
        nvgFill(vg);
    }

    if (lg && !(sr_eff && sr_eff->has_border_color)) {
        float gl = (float)nvg_get_glass_light();
        NVGpaint rim = nvgLinearGradient(vg, 0.0f, 0.0f, 0.0f, (float)h,
                                         nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.36f : 0.68f) * gl),
                                         nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.08f : 0.24f) * gl));
        nvgBeginPath(vg);
        nvgRoundedRect(vg, 0.75f, 0.75f, (float)w - 1.5f, (float)h - 1.5f, rad - 0.5f);
        nvgStrokePaint(vg, rim);
        nvgStrokeWidth(vg, 1.25f);
        nvgStroke(vg);
    }

    if (focused) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, 0.5f, 0.5f, (float)w - 1.0f, (float)h - 1.0f, rad);
        float ar, ag, ab;
        nvg_get_accent_color(&ar, &ag, &ab);
        nvgStrokeColor(vg, nvgRGBAf(ar, ag, ab, 0.85f));
        nvgStrokeWidth(vg, 2.0f);
        nvgStroke(vg);
    } else if (hovered) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, 0.5f, 0.5f, (float)w - 1.0f, (float)h - 1.0f, rad);
        style_color_t hc = (sr_wh && sr_wh->has_border_color) ? sr_wh->border_color : (style_color_t){1.0f, 1.0f, 1.0f, dark ? 0.28f : 0.62f};
        nvgStrokeColor(vg, nvgRGBAf(hc.r, hc.g, hc.b, hc.a));
        nvgStrokeWidth(vg, (sr_wh && sr_wh->has_border_width) ? sr_wh->border_width : 1.3f);
        nvgStroke(vg);
    } else if (sr_eff && sr_eff->has_border_color) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, 0.5f, 0.5f, (float)w - 1.0f, (float)h - 1.0f, rad);
        nvgStrokeColor(vg, nvgRGBAf(sr_eff->border_color.r, sr_eff->border_color.g,
                                    sr_eff->border_color.b, sr_eff->border_color.a));
        nvgStrokeWidth(vg, sr_eff->has_border_width ? sr_eff->border_width : 1.2f);
        nvgStroke(vg);
    } else if (!lg) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, 0.5f, 0.5f, (float)w - 1.0f, (float)h - 1.0f, rad);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.14f : 0.42f));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    }
}

static void draw_device_glyph(NVGcontext *vg, bat_dev_kind_t kind, float cx, float cy, bool dark) {
    nvgSave(vg);
    NVGcolor col = dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.92f)
                        : nvgRGBAf(1.0f, 1.0f, 1.0f, 0.96f);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgStrokeWidth(vg, 1.8f);
    nvgLineCap(vg, NVG_ROUND);
    nvgLineJoin(vg, NVG_ROUND);

    if (kind == DEV_KIND_HEADPHONES) {
        // Headphones / Earbuds icon
        nvgBeginPath(vg);
        nvgArc(vg, cx, cy - 1.0f, 9.0f, (float)M_PI, (float)(2.0 * M_PI), NVG_CW);
        nvgStroke(vg);

        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - 11.0f, cy - 1.0f, 4.5f, 9.0f, 2.0f);
        nvgRoundedRect(vg, cx + 6.5f, cy - 1.0f, 4.5f, 9.0f, 2.0f);
        nvgFill(vg);
    } else if (kind == DEV_KIND_KEYBOARD) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - 11.0f, cy - 6.0f, 22.0f, 12.0f, 2.5f);
        nvgStroke(vg);

        nvgBeginPath(vg);
        for (int kx = -7; kx <= 7; kx += 4) {
            nvgRect(vg, cx + (float)kx - 1.0f, cy - 3.0f, 2.0f, 2.0f);
        }
        nvgRect(vg, cx - 5.0f, cy + 1.5f, 10.0f, 2.0f);
        nvgFill(vg);
    } else if (kind == DEV_KIND_MOUSE) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - 6.5f, cy - 9.5f, 13.0f, 19.0f, 6.0f);
        nvgStroke(vg);

        nvgBeginPath(vg);
        nvgMoveTo(vg, cx, cy - 6.0f);
        nvgLineTo(vg, cx, cy - 2.0f);
        nvgStroke(vg);
    } else {
        // Laptop icon
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx - 10.0f, cy - 7.5f, 20.0f, 12.5f, 2.0f);
        nvgStroke(vg);

        nvgBeginPath(vg);
        nvgMoveTo(vg, cx - 13.0f, cy + 7.5f);
        nvgLineTo(vg, cx + 13.0f, cy + 7.5f);
        nvgStroke(vg);
    }
    nvgRestore(vg);
}

static void render_batteries_widget(aurade_widgets_t *w, NVGcontext *vg, int ww, int wh, bool dark) {
    int max_slots = (ww >= WIDGET_MEDIUM_W) ? 4 : 2;

    bat_device_t devs[4];
    int cnt = 0;
    pthread_mutex_lock(&w->bat_lock);
    cnt = w->bat_count;
    if (cnt > max_slots) cnt = max_slots;
    for (int i = 0; i < cnt; i++) devs[i] = w->bat_devices[i];
    pthread_mutex_unlock(&w->bat_lock);

    float pad_x = 20.0f;
    float step = ((float)ww - 2.0f * pad_x) / (float)max_slots;
    float ring_r = 28.0f;
    float cy = (float)wh * 0.42f;

    for (int i = 0; i < max_slots; i++) {
        float cx = pad_x + step * ((float)i + 0.5f);
        // Track ring
        nvgBeginPath(vg);
        nvgCircle(vg, cx, cy, ring_r);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.14f : 0.24f));
        nvgStrokeWidth(vg, 5.5f);
        nvgStroke(vg);

        if (i < cnt) {
            float frac = (float)devs[i].percent / 100.0f;
            if (frac < 0.02f) frac = 0.02f;

            nvgSave(vg);
            nvgBeginPath(vg);
            nvgArc(vg, cx, cy, ring_r, (float)(-M_PI / 2.0),
                   (float)(-M_PI / 2.0 + frac * 2.0 * M_PI), NVG_CW);
            float bar_ar, bar_ag, bar_ab;
            nvg_get_accent_color(&bar_ar, &bar_ag, &bar_ab);
            if (devs[i].charging) {
                nvgStrokeColor(vg, nvgRGBAf(bar_ar, bar_ag, bar_ab, 0.96f));
            } else if (devs[i].percent <= 15) {
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 0.28f, 0.24f, 0.96f));
            } else if (devs[i].percent <= 30) {
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 0.65f, 0.08f, 0.96f));
            } else {
                nvgStrokeColor(vg, nvgRGBAf(bar_ar, bar_ag, bar_ab, 0.95f));
            }
            nvgStrokeWidth(vg, 5.5f);
            nvgLineCap(vg, NVG_ROUND);
            nvgStroke(vg);
            nvgRestore(vg);

            draw_device_glyph(vg, devs[i].kind, cx, cy, dark);

            if (devs[i].charging) {
                // Tiny lightning bolt at top of ring with 1px black outline
                nvgSave(vg);
                nvgBeginPath(vg);
                nvgMoveTo(vg, cx + 1.5f, cy - ring_r - 5.0f);
                nvgLineTo(vg, cx - 2.5f, cy - ring_r + 1.0f);
                nvgLineTo(vg, cx + 0.5f, cy - ring_r + 1.0f);
                nvgLineTo(vg, cx - 1.5f, cy - ring_r + 6.0f);
                nvgLineTo(vg, cx + 3.0f, cy - ring_r - 0.5f);
                nvgLineTo(vg, cx + 0.2f, cy - ring_r - 0.5f);
                nvgClosePath(vg);
                nvgLineJoin(vg, NVG_ROUND);
                nvgStrokeColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.95f));
                nvgStrokeWidth(vg, 2.0f);
                nvgStroke(vg);
                nvgFillColor(vg, nvgRGBAf(bar_ar, bar_ag, bar_ab, 1.0f));
                nvgFill(vg);
                nvgRestore(vg);
            }

            char pct_str[16];
            snprintf(pct_str, sizeof(pct_str), "%d%%", devs[i].percent);
            draw_text_nvg(vg, pct_str, 15.0f, true, 1.0f, 1.0f, 1.0f, 0.96f,
                          cx - step * 0.5f, cy + ring_r + 14.0f, step,
                          W_ALIGN_CENTER, 1, true);
        }
    }
}

static void render_calendar_widget(NVGcontext *vg, int ww, int wh, bool dark) {
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);

    static const char *MONTHS[] = {
        "JANUARY", "FEBRUARY", "MARCH", "APRIL", "MAY", "JUNE",
        "JULY", "AUGUST", "SEPTEMBER", "OCTOBER", "NOVEMBER", "DECEMBER"
    };
    float car, cag, cab;
    nvg_get_accent_color(&car, &cag, &cab);

    float pad = 16.0f;
    float inner_w = (float)ww - pad * 2.0f;

    // Month header aligned to exact left/top padding
    nvg_draw_text(vg, MONTHS[tmv.tm_mon % 12], 11.5f, true,
                  car, cag, cab, 0.98f,
                  pad, pad + 6.0f, false, true);

    static const char *DOW[] = { "S", "M", "T", "W", "T", "F", "S" };
    float cw = inner_w / 7.0f;
    float dow_cy = pad + 24.0f;
    for (int c = 0; c < 7; c++) {
        nvg_draw_text(vg, DOW[c], 9.5f, true, 1.0f, 1.0f, 1.0f, 0.65f,
                      pad + ((float)c + 0.5f) * cw, dow_cy, true, true);
    }

    // First day of month
    struct tm first = tmv;
    first.tm_mday = 1;
    mktime(&first);
    int start_wd = first.tm_wday; // 0=Sun

    // Days in month
    struct tm next_m = first;
    next_m.tm_mon += 1;
    next_m.tm_mday = 0;
    mktime(&next_m);
    int dim = next_m.tm_mday;

    int total_rows = (start_wd + dim + 6) / 7;
    if (total_rows < 5) total_rows = 5;

    float grid_top = dow_cy + 12.0f;
    float grid_h = (float)wh - pad - grid_top;
    float rh = grid_h / (float)total_rows;
    float circle_r = fminf(9.2f, fminf(cw * 0.46f, rh * 0.46f));

    for (int d = 1; d <= dim; d++) {
        int slot = start_wd + (d - 1);
        int col = slot % 7;
        int row = slot / 7;
        float cx = pad + ((float)col + 0.5f) * cw;
        float cy = grid_top + ((float)row + 0.5f) * rh;
        bool today = (d == tmv.tm_mday);

        if (today) {
            nvgBeginPath(vg);
            nvgCircle(vg, cx, cy, circle_r);
            nvgFillColor(vg, nvgRGBAf(car, cag, cab, 0.96f));
            nvgFill(vg);
        }

        char ds[16];
        snprintf(ds, sizeof(ds), "%d", d);
        if (today && !dark) {
            nvg_draw_text(vg, ds, 10.5f, true, 0.15f, 0.15f, 0.20f, 0.98f,
                          cx, cy, true, true);
        } else {
            nvg_draw_text(vg, ds, 10.5f, today, 1.0f, 1.0f, 1.0f, today ? 1.0f : 0.92f,
                          cx, cy, true, true);
        }
    }
}

static void render_clock_widget(NVGcontext *vg, int ww, int wh, bool dark) {
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);

    float cx = (float)ww * 0.5f;
    float cy = (float)wh * 0.5f;
    float r = (float)fmin(ww, wh) * 0.40f;

    // Dial face
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, r);
    if (dark) nvgFillColor(vg, nvgRGBAf(0.08f, 0.09f, 0.13f, 0.78f));
    else nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.88f));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.16f : 0.55f));
    nvgStrokeWidth(vg, 1.2f);
    nvgStroke(vg);

    // 12 hour ticks
    nvgSave(vg);
    nvgLineCap(vg, NVG_ROUND);
    for (int i = 0; i < 12; i++) {
        double ang = (i * 30.0 - 90.0) * M_PI / 180.0;
        float r1 = (i % 3 == 0) ? r * 0.78f : r * 0.84f;
        float r2 = r * 0.92f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx + (float)cos(ang) * r1, cy + (float)sin(ang) * r1);
        nvgLineTo(vg, cx + (float)cos(ang) * r2, cy + (float)sin(ang) * r2);
        if (dark) nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, (i % 3 == 0) ? 0.90f : 0.45f));
        else nvgStrokeColor(vg, nvgRGBAf(0.12f, 0.14f, 0.18f, (i % 3 == 0) ? 0.88f : 0.42f));
        nvgStrokeWidth(vg, (i % 3 == 0) ? 2.2f : 1.3f);
        nvgStroke(vg);
    }

    // Hour, minute, second hands
    double sec_ang = (tmv.tm_sec * 6.0 - 90.0) * M_PI / 180.0;
    double min_ang = ((tmv.tm_min + tmv.tm_sec / 60.0) * 6.0 - 90.0) * M_PI / 180.0;
    double hr_ang  = (((tmv.tm_hour % 12) + tmv.tm_min / 60.0) * 30.0 - 90.0) * M_PI / 180.0;

    NVGcolor hand_col = dark ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.96f)
                             : nvgRGBAf(0.10f, 0.12f, 0.16f, 0.94f);
    // Hour
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx, cy);
    nvgLineTo(vg, cx + (float)cos(hr_ang) * r * 0.50f, cy + (float)sin(hr_ang) * r * 0.50f);
    nvgStrokeColor(vg, hand_col);
    nvgStrokeWidth(vg, 3.8f);
    nvgStroke(vg);

    // Minute
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx, cy);
    nvgLineTo(vg, cx + (float)cos(min_ang) * r * 0.74f, cy + (float)sin(min_ang) * r * 0.74f);
    nvgStrokeColor(vg, hand_col);
    nvgStrokeWidth(vg, 2.6f);
    nvgStroke(vg);

    // Second
    float sar, sag, sab;
    nvg_get_accent_color(&sar, &sag, &sab);
    NVGcolor sec_col = nvgRGBAf(sar, sag, sab, 0.98f);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - (float)cos(sec_ang) * r * 0.16f, cy - (float)sin(sec_ang) * r * 0.16f);
    nvgLineTo(vg, cx + (float)cos(sec_ang) * r * 0.82f, cy + (float)sin(sec_ang) * r * 0.82f);
    nvgStrokeColor(vg, sec_col);
    nvgStrokeWidth(vg, 1.5f);
    nvgStroke(vg);

    // Center cap
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, 3.2f);
    nvgFillColor(vg, sec_col);
    nvgFill(vg);
    nvgRestore(vg);
}

static void render_notes_widget(aurade_widgets_t *w, NVGcontext *vg, int ww, int wh, bool dark) {
    float nar, nag, nab;
    nvg_get_accent_color(&nar, &nag, &nab);
    float fww = (float)ww, fwh = (float)wh;
    float hdr_h = 44.0f;

    // 1. Subtle accent-tinted frosted header band
    nvgBeginPath(vg);
    nvgRoundedRectVarying(vg, 1.0f, 1.0f, fww - 2.0f, hdr_h - 1.0f,
                          (float)WIDGET_RADIUS - 1.0f, (float)WIDGET_RADIUS - 1.0f, 0.0f, 0.0f);
    nvgFillPaint(vg, nvgLinearGradient(vg, 0.0f, 0.0f, 0.0f, hdr_h,
                                       nvgRGBAf(nar, nag, nab, dark ? 0.24f : 0.20f),
                                       nvgRGBAf(nar, nag, nab, dark ? 0.06f : 0.05f)));
    nvgFill(vg);

    // 2. Accent notepad icon badge (22x22) with vector lines glyph
    float ix = 14.0f, iy = 11.0f, isz = 22.0f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, ix, iy, isz, isz, 6.0f);
    nvgFillPaint(vg, nvgLinearGradient(vg, ix, iy, ix, iy + isz,
                                       nvgRGBAf(fminf(1.0f, nar * 1.15f + 0.08f),
                                                fminf(1.0f, nag * 1.15f + 0.08f),
                                                fminf(1.0f, nab * 1.15f + 0.08f), 0.98f),
                                       nvgRGBAf(nar * 0.78f, nag * 0.78f, nab * 0.78f, 0.98f)));
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, ix + 0.5f, iy + 0.5f, isz - 1.0f, isz - 1.0f, 5.5f);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.30f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    // Crisp mini notepad glyph inside badge
    nvgBeginPath(vg);
    nvgRoundedRect(vg, ix + 5.0f, iy + 5.5f, isz - 10.0f, 2.2f, 1.0f);
    nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.95f));
    nvgFill(vg);
    for (int ln = 0; ln < 3; ln++) {
        float ly = iy + 10.2f + ln * 3.1f;
        float lw = (ln == 2) ? (isz - 13.5f) : (isz - 10.0f);
        nvgBeginPath(vg);
        nvgMoveTo(vg, ix + 5.0f, ly);
        nvgLineTo(vg, ix + 5.0f + lw, ly);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.90f));
        nvgStrokeWidth(vg, 1.3f);
        nvgLineCap(vg, NVG_ROUND);
        nvgStroke(vg);
    }

    // 3. Header title
    nvg_draw_text_shadowed(vg, "Quick Notes", 13.5f, true, 1.0f, 1.0f, 1.0f, 0.96f, 0.35f,
                           44.0f, hdr_h * 0.5f, false, true);

    // 4. "Save .txt" pill button in top-right (perfectly centered)
    time_t now = time(NULL);
    bool show_saved = (now <= w->notes_saved_until);
    float bx = fww - 84.0f, by = 11.0f, bw = 70.0f, bh = 22.0f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, bx, by, bw, bh, 11.0f);
    if (show_saved) {
        nvgFillColor(vg, nvgRGBAf(nar, nag, nab, 0.92f));
    } else {
        nvgFillColor(vg, nvgRGBAf(nar, nag, nab, dark ? 0.24f : 0.22f));
    }
    nvgFill(vg);
    nvgStrokeColor(vg, show_saved
        ? nvgRGBAf(1.0f, 1.0f, 1.0f, 0.35f)
        : nvgRGBAf(fminf(1.0f, nar * 0.65f + 0.35f),
                   fminf(1.0f, nag * 0.65f + 0.35f),
                   fminf(1.0f, nab * 0.65f + 0.35f), 0.42f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    nvg_draw_text(vg, show_saved ? "Saved ✓" : "Save .txt", 10.5f, true,
                  1.0f, 1.0f, 1.0f, 0.96f, bx + bw * 0.5f, by + bh * 0.5f, true, true);

    // 5. Crisp accent-tinted header separator
    nvgBeginPath(vg);
    nvgMoveTo(vg, 12.0f, hdr_h);
    nvgLineTo(vg, fww - 12.0f, hdr_h);
    nvgStrokeColor(vg, nvgRGBAf(nar * 0.5f + 0.5f, nag * 0.5f + 0.5f, nab * 0.5f + 0.5f, dark ? 0.22f : 0.30f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    // 6. Exact line layout (nvgTextBreakLines) + baseline-aligned ruled lines + auto-scroll
    float body_x = 16.0f;
    float body_w = fww - 34.0f;
    float body_top = hdr_h + 6.0f;
    float footer_y = fwh - 22.0f;
    float line_h = 18.0f;
    int visible_lines = (int)((footer_y - body_top) / line_h);
    if (visible_lines < 1) visible_lines = 1;

    if (w->notes_cursor < 0) w->notes_cursor = 0;
    if (w->notes_cursor > w->notes_len) w->notes_cursor = w->notes_len;

    nvgSave(vg);
    nvgFontFace(vg, "sans");
    nvgFontSize(vg, 12.0f);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_BASELINE);

    NVGtextRow rows[256];
    int total_rows = 0;
    if (w->notes_len > 0) {
        total_rows = nvgTextBreakLines(vg, w->notes_text, w->notes_text + w->notes_len,
                                       body_w, rows, 255);
    }
    if (total_rows == 0 || (w->notes_len > 0 && w->notes_text[w->notes_len - 1] == '\n')) {
        if (total_rows < 256) {
            rows[total_rows].start = w->notes_text + w->notes_len;
            rows[total_rows].end   = w->notes_text + w->notes_len;
            rows[total_rows].next  = w->notes_text + w->notes_len;
            rows[total_rows].width = 0.0f;
            total_rows++;
        }
    }

    // Save visual row offsets for accurate mouse click/drag hit-testing
    w->notes_total_rows = total_rows;
    for (int r = 0; r < total_rows; r++) {
        w->notes_row_start[r] = (int)(rows[r].start - w->notes_text);
        w->notes_row_end[r]   = (int)(rows[r].end - w->notes_text);
    }

    // Locate which visual row contains notes_cursor
    const char *cur_ptr = w->notes_text + w->notes_cursor;
    int cursor_row = total_rows - 1;
    for (int r = 0; r < total_rows; r++) {
        bool is_last = (r == total_rows - 1);
        const char *row_limit = is_last ? (w->notes_text + w->notes_len) : rows[r + 1].start;
        if (cur_ptr >= rows[r].start && (cur_ptr < row_limit || is_last)) {
            cursor_row = r;
            break;
        }
    }

    // Keep cursor row inside visible viewport
    if (cursor_row < w->notes_scroll_line) {
        w->notes_scroll_line = cursor_row;
    } else if (cursor_row >= w->notes_scroll_line + visible_lines) {
        w->notes_scroll_line = cursor_row - visible_lines + 1;
    }
    int max_scroll = total_rows - visible_lines;
    if (max_scroll < 0) max_scroll = 0;
    if (w->notes_scroll_line > max_scroll) w->notes_scroll_line = max_scroll;
    if (w->notes_scroll_line < 0) w->notes_scroll_line = 0;

    // Draw ruled lines aligned directly under each text baseline
    for (int i = 0; i < visible_lines; i++) {
        float base_y = body_top + (float)(i + 1) * line_h - 4.0f;
        float rule_y = base_y + 3.5f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, body_x, rule_y);
        nvgLineTo(vg, fww - 16.0f, rule_y);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.065f : 0.11f));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    }

    // 7. Draw visible text lines (or placeholder) + selection highlight + crisp accent vertical caret
    if (w->notes_len == 0 && !w->notes_focused) {
        float base_y = body_top + line_h - 4.0f;
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.38f));
        nvgText(vg, body_x, base_y, "Click to write a note…", NULL);
    } else {
        int sel_a = -1, sel_b = -1;
        if (w->notes_sel_anchor >= 0 && w->notes_sel_anchor != w->notes_cursor) {
            sel_a = w->notes_sel_anchor < w->notes_cursor ? w->notes_sel_anchor : w->notes_cursor;
            sel_b = w->notes_sel_anchor < w->notes_cursor ? w->notes_cursor : w->notes_sel_anchor;
            if (sel_a < 0) sel_a = 0;
            if (sel_b > w->notes_len) sel_b = w->notes_len;
        }
        const char *sel_start_p = (sel_a >= 0) ? (w->notes_text + sel_a) : NULL;
        const char *sel_end_p   = (sel_b >= 0) ? (w->notes_text + sel_b) : NULL;

        for (int i = 0; i < visible_lines; i++) {
            int r = w->notes_scroll_line + i;
            if (r >= total_rows) break;
            float base_y = body_top + (float)(i + 1) * line_h - 4.0f;

            // Selection highlight for this visual row
            if (sel_start_p && sel_end_p && sel_end_p > sel_start_p) {
                const char *ov_s = sel_start_p > rows[r].start ? sel_start_p : rows[r].start;
                const char *ov_e = sel_end_p < rows[r].end ? sel_end_p : rows[r].end;
                bool spans_newline = (sel_start_p <= rows[r].end && sel_end_p > rows[r].end);
                if (ov_e > ov_s || spans_newline) {
                    float sx0 = body_x;
                    if (ov_s > rows[r].start) {
                        sx0 += nvgTextBounds(vg, 0, 0, rows[r].start, ov_s, NULL);
                    }
                    float sx1 = body_x;
                    if (ov_e > rows[r].start) {
                        sx1 += nvgTextBounds(vg, 0, 0, rows[r].start, ov_e, NULL);
                    }
                    if (spans_newline) sx1 += 5.0f;
                    if (sx1 > sx0 + 0.5f) {
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, sx0, base_y - 12.5f, sx1 - sx0, line_h - 1.5f, 3.0f);
                        nvgFillColor(vg, nvgRGBAf(nar, nag, nab, 0.42f));
                        nvgFill(vg);
                    }
                }
            }

            if (rows[r].end > rows[r].start) {
                nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.28f));
                nvgText(vg, body_x, base_y + 1.0f, rows[r].start, rows[r].end);
                nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.94f));
                nvgText(vg, body_x, base_y, rows[r].start, rows[r].end);
            }
            if (w->notes_focused && r == cursor_row) {
                const char *seg_end = cur_ptr;
                if (seg_end > rows[r].end) seg_end = rows[r].end;
                if (seg_end < rows[r].start) seg_end = rows[r].start;
                float cx = body_x;
                if (seg_end > rows[r].start) {
                    cx += nvgTextBounds(vg, 0.0f, 0.0f, rows[r].start, seg_end, NULL);
                }
                if (cx > body_x + body_w) cx = body_x + body_w;
                nvgBeginPath(vg);
                nvgRoundedRect(vg, cx, base_y - 11.5f, 1.6f, 13.5f, 0.8f);
                nvgFillColor(vg, nvgRGBAf(fminf(1.0f, nar * 0.75f + 0.25f),
                                          fminf(1.0f, nag * 0.75f + 0.25f),
                                          fminf(1.0f, nab * 0.75f + 0.25f), 0.98f));
                nvgFill(vg);
            }
        }
    }

    // Mini vertical scrollbar when note exceeds viewport height
    if (total_rows > visible_lines) {
        float track_h = (float)visible_lines * line_h - 4.0f;
        float track_y = body_top + 2.0f;
        float thumb_h = fmaxf(16.0f, track_h * ((float)visible_lines / (float)total_rows));
        float frac = (max_scroll > 0) ? ((float)w->notes_scroll_line / (float)max_scroll) : 0.0f;
        float thumb_y = track_y + frac * (track_h - thumb_h);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fww - 9.0f, thumb_y, 3.0f, thumb_h, 1.5f);
        nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.28f));
        nvgFill(vg);
    }
    nvgRestore(vg);

    // 8. Subtle bottom status strip (~/notes path + edit/char status)
    float fy = fwh - 13.0f;
    if (show_saved) {
        nvg_draw_text(vg, w->notes_saved_label[0] ? w->notes_saved_label : "Saved to ~/notes",
                      9.5f, true, fminf(1.0f, nar * 0.7f + 0.3f),
                      fminf(1.0f, nag * 0.7f + 0.3f),
                      fminf(1.0f, nab * 0.7f + 0.3f), 0.92f,
                      16.0f, fy, false, true);
    } else {
        nvg_draw_text(vg, "~/notes", 9.5f, false, 1.0f, 1.0f, 1.0f, 0.36f,
                      16.0f, fy, false, true);
    }

    char right_lbl[32];
    if (w->notes_focused) {
        snprintf(right_lbl, sizeof(right_lbl), "Editing · %d", w->notes_len);
    } else if (w->notes_len > 0) {
        snprintf(right_lbl, sizeof(right_lbl), "%d chars", w->notes_len);
    } else {
        snprintf(right_lbl, sizeof(right_lbl), "Click to edit");
    }
    float rw = nvg_text_width(vg, right_lbl, 9.5f, w->notes_focused);
    nvg_draw_text(vg, right_lbl, 9.5f, w->notes_focused,
                  w->notes_focused ? fminf(1.0f, nar * 0.7f + 0.3f) : 1.0f,
                  w->notes_focused ? fminf(1.0f, nag * 0.7f + 0.3f) : 1.0f,
                  w->notes_focused ? fminf(1.0f, nab * 0.7f + 0.3f) : 1.0f,
                  w->notes_focused ? 0.90f : 0.36f,
                  fww - 16.0f - rw, fy, false, true);
}

static void render_custom_widget(aurade_widgets_t *w, int idx, NVGcontext *vg, int ww, int wh, bool dark) {
    const char *title = w->server->config.widgets[idx].title;
    if (!title[0]) title = "Custom Widget";
    draw_text_nvg(vg, title, 13.0f, true, 1.0f, 1.0f, 1.0f, 0.96f,
                  16.0f, 14.0f, (float)ww - 72.0f, W_ALIGN_LEFT, 1, true);

    if (w->slots[idx].last_updated[0]) {
        draw_text_nvg(vg, w->slots[idx].last_updated, 10.0f, false, 1.0f, 1.0f, 1.0f, 0.65f,
                      (float)ww - 56.0f, 15.0f, 42.0f, W_ALIGN_RIGHT, 1, false);
    }

    nvgBeginPath(vg);
    nvgMoveTo(vg, 14.0f, 38.0f);
    nvgLineTo(vg, (float)ww - 14.0f, 38.0f);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.12f : 0.24f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    const char *body = w->slots[idx].output_text[0] ? w->slots[idx].output_text : "Loading...";
    draw_text_nvg(vg, body, 11.5f, false, 1.0f, 1.0f, 1.0f, 0.92f,
                  16.0f, 46.0f, (float)ww - 32.0f, W_ALIGN_LEFT, (wh - 58) / 16, true);
}

static void render_slot(aurade_widgets_t *w, int idx) {
    if (!w || !w->server || idx < 0 || idx >= MAX_DESKTOP_WIDGETS) return;
    widget_slot_t *sl = &w->slots[idx];
    if (!sl->buffer || !sl->scene_buffer) return;

    const aurade_config_t *cfg = &w->server->config;
    if (!cfg->widgets_enabled || idx >= cfg->widgets_count || !cfg->widgets[idx].enabled) {
        wlr_scene_node_set_enabled(&sl->scene_buffer->node, false);
        if (sl->blur_node) wlr_scene_node_set_enabled(&sl->blur_node->node, false);
        return;
    }

    bool dark = cfg->dark_mode;
    bool focused = (w->notes_focused && strcmp(cfg->widgets[idx].type, "notes") == 0);
    bool hovered = (w->hovered_idx == idx);

    NVGcontext *vg = nvg_buffer_begin(sl->buffer);
    if (!vg) return;
    draw_widget_glass_bg(vg, sl->width, sl->height, dark, hovered, focused, &cfg->glass_widgets,
                         w->server ? w->server->styles : NULL, cfg->widgets[idx].type);

    const char *t = cfg->widgets[idx].type;
    if (strcmp(t, "batteries") == 0) {
        render_batteries_widget(w, vg, sl->width, sl->height, dark);
    } else if (strcmp(t, "calendar") == 0) {
        render_calendar_widget(vg, sl->width, sl->height, dark);
    } else if (strcmp(t, "clock") == 0) {
        render_clock_widget(vg, sl->width, sl->height, dark);
    } else if (strcmp(t, "notes") == 0) {
        render_notes_widget(w, vg, sl->width, sl->height, dark);
    } else {
        render_custom_widget(w, idx, vg, sl->width, sl->height, dark);
    }

    nvg_buffer_end(sl->buffer, sl->scene_buffer);
    int bx = cfg->widgets[idx].x + w->swipe_x1;
    int by = cfg->widgets[idx].y;
    wlr_scene_node_set_position(&sl->scene_buffer->node, bx, by);
    bool show = (w->opacity > 0.005f);
    glass_element_t gw = cfg->glass_widgets;
    bool use_blur = (gw.blur > 0.01 || gw.liquid_glass);
    bool show_blur = show && use_blur;
    wlr_scene_buffer_set_opacity(sl->scene_buffer, w->opacity);
    wlr_scene_node_set_enabled(&sl->scene_buffer->node, show);
    if (sl->blur_node) {
        if (sl->blur_node->node.x != bx || sl->blur_node->node.y != by) {
            wlr_scene_node_set_position(&sl->blur_node->node, bx, by);
        }
        if (sl->blur_node->should_only_blur_bottom_layer) {
            wlr_scene_blur_set_should_only_blur_bottom_layer(sl->blur_node, false);
        }
        if (sl->blur_node->liquid_glass != gw.liquid_glass) {
            wlr_scene_blur_set_liquid_glass(sl->blur_node, gw.liquid_glass);
        }
        if (fabsf(sl->blur_node->strength - (float)gw.blur) > 1e-4f) {
            wlr_scene_blur_set_strength(sl->blur_node, (float)gw.blur);
        }
        wlr_scene_blur_set_alpha(sl->blur_node, w->opacity);
        if (sl->blur_node->node.enabled != show_blur) {
            wlr_scene_node_set_enabled(&sl->blur_node->node, show_blur);
        }
    }
    bool show2 = show && w->swipe_has_second && sl->buffer && sl->buffer->tex != 0;
    bool show2_blur = show2 && use_blur;
    if (sl->swipe_clone) {
        nvg_buffer_bind_scene(sl->buffer, sl->swipe_clone);
        wlr_scene_buffer_set_opacity(sl->swipe_clone, w->opacity);
        wlr_scene_node_set_position(&sl->swipe_clone->node, cfg->widgets[idx].x + w->swipe_x2, by);
        wlr_scene_node_set_enabled(&sl->swipe_clone->node, show2);
    }
    if (sl->swipe_blur_clone) {
        wlr_scene_node_set_position(&sl->swipe_blur_clone->node, cfg->widgets[idx].x + w->swipe_x2, by);
        if (sl->swipe_blur_clone->liquid_glass != gw.liquid_glass) {
            wlr_scene_blur_set_liquid_glass(sl->swipe_blur_clone, gw.liquid_glass);
        }
        if (fabsf(sl->swipe_blur_clone->strength - (float)gw.blur) > 1e-4f) {
            wlr_scene_blur_set_strength(sl->swipe_blur_clone, (float)gw.blur);
        }
        wlr_scene_blur_set_alpha(sl->swipe_blur_clone, w->opacity);
        wlr_scene_node_set_enabled(&sl->swipe_blur_clone->node, show2_blur);
    }
}

void widgets_set_opacity(aurade_widgets_t *w, float opacity) {
    if (!w || !w->server) return;
    if (opacity < 0.0f) opacity = 0.0f;
    if (opacity > 1.0f) opacity = 1.0f;
    w->opacity = opacity;
    const aurade_config_t *cfg = &w->server->config;
    bool show_global = cfg->widgets_enabled && (opacity > 0.005f);
    bool use_blur = (cfg->glass_widgets.blur > 0.01 || cfg->glass_widgets.liquid_glass);
    for (int i = 0; i < MAX_DESKTOP_WIDGETS; i++) {
        widget_slot_t *sl = &w->slots[i];
        bool active = show_global && i < cfg->widgets_count && cfg->widgets[i].enabled;
        bool active2 = active && w->swipe_has_second && sl->buffer && sl->buffer->tex != 0;
        if (sl->scene_buffer) {
            wlr_scene_buffer_set_opacity(sl->scene_buffer, opacity);
            wlr_scene_node_set_enabled(&sl->scene_buffer->node, active);
        }
        if (sl->blur_node) {
            wlr_scene_blur_set_alpha(sl->blur_node, opacity);
            wlr_scene_node_set_enabled(&sl->blur_node->node, active && use_blur);
        }
        if (sl->swipe_clone) {
            wlr_scene_buffer_set_opacity(sl->swipe_clone, opacity);
            wlr_scene_node_set_enabled(&sl->swipe_clone->node, active2);
        }
        if (sl->swipe_blur_clone) {
            wlr_scene_blur_set_alpha(sl->swipe_blur_clone, opacity);
            wlr_scene_node_set_enabled(&sl->swipe_blur_clone->node, active2 && use_blur);
        }
    }
}

void widgets_set_swipe_offset(aurade_widgets_t *w, int x1, bool has_second, int x2) {
    if (!w || !w->server) return;
    w->swipe_x1 = x1;
    w->swipe_has_second = has_second;
    w->swipe_x2 = x2;
    const aurade_config_t *cfg = &w->server->config;
    bool show_global = cfg->widgets_enabled && (w->opacity > 0.005f);
    bool use_blur = (cfg->glass_widgets.blur > 0.01 || cfg->glass_widgets.liquid_glass);
    for (int i = 0; i < MAX_DESKTOP_WIDGETS; i++) {
        widget_slot_t *sl = &w->slots[i];
        bool active = show_global && i < cfg->widgets_count && cfg->widgets[i].enabled;
        int bx1 = cfg->widgets[i].x + x1;
        int bx2 = cfg->widgets[i].x + x2;
        int by = cfg->widgets[i].y;
        if (sl->scene_buffer) {
            wlr_scene_node_set_position(&sl->scene_buffer->node, bx1, by);
        }
        if (sl->blur_node) {
            wlr_scene_node_set_position(&sl->blur_node->node, bx1, by);
        }
        bool active2 = active && has_second && sl->buffer && sl->buffer->tex != 0;
        if (sl->swipe_clone) {
            if (active2) {
                wlr_scene_buffer_set_opacity(sl->swipe_clone, w->opacity);
                wlr_scene_node_set_position(&sl->swipe_clone->node, bx2, by);
                wlr_scene_node_set_enabled(&sl->swipe_clone->node, true);
            } else {
                wlr_scene_node_set_enabled(&sl->swipe_clone->node, false);
            }
        }
        if (sl->swipe_blur_clone) {
            if (active2 && use_blur) {
                wlr_scene_blur_set_alpha(sl->swipe_blur_clone, w->opacity);
                wlr_scene_node_set_position(&sl->swipe_blur_clone->node, bx2, by);
                wlr_scene_node_set_enabled(&sl->swipe_blur_clone->node, true);
            } else {
                wlr_scene_node_set_enabled(&sl->swipe_blur_clone->node, false);
            }
        }
    }
}

/* ---- Lifecycle & Public API ---- */

aurade_widgets_t *widgets_create(aurade_server_t *server) {
    if (!server) return NULL;
    aurade_widgets_t *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->server = server;
    w->notes_sel_anchor = -1;
    w->hovered_idx = -1;
    w->drag_idx = -1;
    w->notes_widget_idx = -1;
    w->last_sec = -1;
    w->last_min = -1;
    w->last_day = -1;
    w->opacity = 1.0f;
    pthread_mutex_init(&w->bat_lock, NULL);

    notes_load(w, NULL);
    trigger_bat_poll(w);
    widgets_apply_config(w);
    return w;
}

void widgets_destroy(aurade_widgets_t *w) {
    if (!w) return;
    for (int i = 0; i < MAX_DESKTOP_WIDGETS; i++) {
        if (w->slots[i].scene_buffer) wlr_scene_node_destroy(&w->slots[i].scene_buffer->node);
        if (w->slots[i].blur_node) wlr_scene_node_destroy(&w->slots[i].blur_node->node);
        if (w->slots[i].swipe_clone) wlr_scene_node_destroy(&w->slots[i].swipe_clone->node);
        if (w->slots[i].swipe_blur_clone) wlr_scene_node_destroy(&w->slots[i].swipe_blur_clone->node);
        if (w->slots[i].buffer) nvg_buffer_destroy(w->slots[i].buffer);
    }
    if (w->snap_scene) wlr_scene_node_destroy(&w->snap_scene->node);
    if (w->snap_buffer) nvg_buffer_destroy(w->snap_buffer);
    pthread_mutex_destroy(&w->bat_lock);
    free(w);
}

void widgets_apply_config(aurade_widgets_t *w) {
    if (!w || !w->server) return;
    const aurade_config_t *cfg = &w->server->config;

    for (int i = 0; i < MAX_DESKTOP_WIDGETS; i++) {
        widget_slot_t *sl = &w->slots[i];
        bool active = cfg->widgets_enabled && i < cfg->widgets_count && cfg->widgets[i].enabled;
        if (!active) {
            if (sl->scene_buffer) wlr_scene_node_set_enabled(&sl->scene_buffer->node, false);
            if (sl->blur_node) wlr_scene_node_set_enabled(&sl->blur_node->node, false);
            if (sl->swipe_clone) wlr_scene_node_set_enabled(&sl->swipe_clone->node, false);
            if (sl->swipe_blur_clone) wlr_scene_node_set_enabled(&sl->swipe_blur_clone->node, false);
            continue;
        }
        int ww = widget_width_for_cfg(cfg, i);
        int wh = WIDGET_H;
        if (!sl->buffer) {
            sl->buffer = nvg_buffer_create(ww, wh);
            sl->scene_buffer = wlr_scene_buffer_create(w->server->wallpaper_tree, NULL);
            sl->blur_node = wlr_scene_blur_create(w->server->wallpaper_tree, ww, wh);
            if (sl->blur_node && sl->scene_buffer) {
                wlr_scene_node_place_below(&sl->blur_node->node, &sl->scene_buffer->node);
                wlr_scene_blur_set_corner_radius(sl->blur_node, WIDGET_RADIUS);
            }
            sl->swipe_clone = wlr_scene_buffer_create(w->server->wallpaper_tree, NULL);
            if (sl->swipe_clone) {
                wlr_scene_node_set_enabled(&sl->swipe_clone->node, false);
            }
            sl->swipe_blur_clone = wlr_scene_blur_create(w->server->wallpaper_tree, ww, wh);
            if (sl->swipe_blur_clone && sl->swipe_clone) {
                wlr_scene_node_place_below(&sl->swipe_blur_clone->node, &sl->swipe_clone->node);
                wlr_scene_blur_set_corner_radius(sl->swipe_blur_clone, WIDGET_RADIUS);
                wlr_scene_blur_set_should_only_blur_bottom_layer(sl->swipe_blur_clone, false);
                wlr_scene_blur_set_liquid_glass(sl->swipe_blur_clone, false);
                wlr_scene_blur_set_strength(sl->swipe_blur_clone, 1.0f);
                wlr_scene_node_set_enabled(&sl->swipe_blur_clone->node, false);
            }
            sl->width = ww;
            sl->height = wh;
        } else if (sl->width != ww || sl->height != wh) {
            nvg_buffer_resize(sl->buffer, ww, wh);
            if (sl->blur_node) wlr_scene_blur_set_size(sl->blur_node, ww, wh);
            if (sl->swipe_blur_clone) wlr_scene_blur_set_size(sl->swipe_blur_clone, ww, wh);
            sl->width = ww;
            sl->height = wh;
        }

        if (strcmp(cfg->widgets[i].type, "custom") == 0) {
            trigger_custom_exec(w, i);
        }
    }
    widgets_render_all(w);
    if (w->server && w->server->desktop_icons) {
        desktop_icons_reflow_around_widgets(w->server->desktop_icons);
    }
    schedule_all_outputs(w->server);
}

bool widgets_config_overlaps_rect(const aurade_config_t *cfg,
                                  double x, double y, double rw, double rh) {
    if (!cfg || !cfg->widgets_enabled) return false;
    const double pad = 6.0;
    for (int i = 0; i < cfg->widgets_count && i < MAX_DESKTOP_WIDGETS; i++) {
        if (!cfg->widgets[i].enabled) continue;
        double wx = (double)cfg->widgets[i].x - pad;
        double wy = (double)cfg->widgets[i].y - pad;
        double ww = (double)widget_width_for_cfg(cfg, i) + 2.0 * pad;
        double wh = (double)WIDGET_H + 2.0 * pad;
        if (x < wx + ww && x + rw > wx && y < wy + wh && y + rh > wy) {
            return true;
        }
    }
    return false;
}

void widgets_render_all(aurade_widgets_t *w) {
    if (!w || !w->server) return;
    for (int i = 0; i < MAX_DESKTOP_WIDGETS; i++) {
        render_slot(w, i);
    }
}

void widgets_tick_1s(aurade_widgets_t *w) {
    if (!w || !w->server || !w->server->config.widgets_enabled) return;
    if (w->server->topbar && !topbar_is_visible(w->server->topbar)) return;

    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);

    if (now - w->last_bat_poll >= 15) {
        trigger_bat_poll(w);
    }

    const aurade_config_t *cfg = &w->server->config;
    bool any_rendered = false;
    for (int i = 0; i < cfg->widgets_count && i < MAX_DESKTOP_WIDGETS; i++) {
        if (!cfg->widgets[i].enabled) continue;
        const char *t = cfg->widgets[i].type;
        if (strcmp(t, "clock") == 0 && tmv.tm_sec != w->last_sec) {
            render_slot(w, i);
            any_rendered = true;
        } else if (strcmp(t, "calendar") == 0 && tmv.tm_mday != w->last_day) {
            render_slot(w, i);
            any_rendered = true;
        } else if (strcmp(t, "batteries") == 0 && tmv.tm_sec % 5 == 0) {
            render_slot(w, i);
            any_rendered = true;
        } else if (strcmp(t, "notes") == 0 && w->notes_saved_until > 0 && now == w->notes_saved_until + 1) {
            w->notes_saved_until = 0;
            render_slot(w, i);
            any_rendered = true;
        } else if (strcmp(t, "custom") == 0) {
            int iv = cfg->widgets[i].interval_sec > 0 ? cfg->widgets[i].interval_sec : 10;
            if (now - w->slots[i].last_exec_time >= iv) {
                trigger_custom_exec(w, i);
                render_slot(w, i);
                any_rendered = true;
            }
        }
    }

    w->last_sec = tmv.tm_sec;
    w->last_min = tmv.tm_min;
    w->last_day = tmv.tm_mday;
    if (any_rendered) schedule_all_outputs(w->server);
}

static int hit_widget(const aurade_widgets_t *w, double lx, double ly) {
    const aurade_config_t *cfg = &w->server->config;
    if (!cfg->widgets_enabled) return -1;
    for (int i = cfg->widgets_count - 1; i >= 0; i--) {
        if (!cfg->widgets[i].enabled) continue;
        int ww = widget_width_for_cfg(cfg, i);
        int wh = WIDGET_H;
        if (lx >= cfg->widgets[i].x && lx <= cfg->widgets[i].x + ww &&
            ly >= cfg->widgets[i].y && ly <= cfg->widgets[i].y + wh) {
            return i;
        }
    }
    return -1;
}

static void widget_screen_bounds(const aurade_widgets_t *w, int *out_w, int *out_h) {
    struct wlr_box box = {0};
    if (w && w->server && w->server->output_layout) {
        wlr_output_layout_get_box(w->server->output_layout, NULL, &box);
    }
    *out_w = (box.width > 0) ? box.width : 1920;
    *out_h = (box.height > 0) ? box.height : 1080;
}

static bool widget_grid_pos_free(const aurade_widgets_t *w, int skip_idx, int x, int y, int ww, int wh) {
    const aurade_config_t *cfg = &w->server->config;
    for (int i = 0; i < cfg->widgets_count && i < MAX_DESKTOP_WIDGETS; i++) {
        if (i == skip_idx || !cfg->widgets[i].enabled) continue;
        int ow = widget_width_for_cfg(cfg, i);
        int oh = WIDGET_H;
        if (x < cfg->widgets[i].x + ow && x + ww > cfg->widgets[i].x &&
            y < cfg->widgets[i].y + oh && y + wh > cfg->widgets[i].y) {
            return false;
        }
    }
    return true;
}

static void widget_snap_to_grid(const aurade_widgets_t *w, int idx, int raw_x, int raw_y,
                                int *out_x, int *out_y) {
    int sw, sh;
    widget_screen_bounds(w, &sw, &sh);
    int ww = widget_width_for_cfg(&w->server->config, idx);
    int wh = WIDGET_H;

    int max_col = (sw - WIDGET_GRID_X0 - ww) / WIDGET_GRID_STEP;
    int max_row = (sh - 96 - WIDGET_GRID_Y0 - wh) / WIDGET_GRID_STEP;
    if (max_col < 0) max_col = 0;
    if (max_row < 0) max_row = 0;

    int col = (int)lround((double)(raw_x - WIDGET_GRID_X0) / WIDGET_GRID_STEP);
    int row = (int)lround((double)(raw_y - WIDGET_GRID_Y0) / WIDGET_GRID_STEP);
    if (col < 0) col = 0;
    if (col > max_col) col = max_col;
    if (row < 0) row = 0;
    if (row > max_row) row = max_row;

    int gx = WIDGET_GRID_X0 + col * WIDGET_GRID_STEP;
    int gy = WIDGET_GRID_Y0 + row * WIDGET_GRID_STEP;
    if (widget_grid_pos_free(w, idx, gx, gy, ww, wh)) {
        *out_x = gx;
        *out_y = gy;
        return;
    }

    // Find nearest free grid cell if target overlaps another widget
    int best_dist = 1000000;
    int best_x = gx, best_y = gy;
    for (int r = 0; r <= max_row; r++) {
        for (int c = 0; c <= max_col; c++) {
            int cx = WIDGET_GRID_X0 + c * WIDGET_GRID_STEP;
            int cy = WIDGET_GRID_Y0 + r * WIDGET_GRID_STEP;
            if (!widget_grid_pos_free(w, idx, cx, cy, ww, wh)) continue;
            int d = (c - col) * (c - col) + (r - row) * (r - row);
            if (d < best_dist) {
                best_dist = d;
                best_x = cx;
                best_y = cy;
            }
        }
    }
    *out_x = best_x;
    *out_y = best_y;
}

static void update_snap_preview(aurade_widgets_t *w, int idx) {
    if (!w || !w->server || idx < 0 || idx >= w->server->config.widgets_count) return;
    int ww = widget_width_for_cfg(&w->server->config, idx);
    int wh = WIDGET_H;
    int sx = 0, sy = 0;
    widget_snap_to_grid(w, idx, w->server->config.widgets[idx].x, w->server->config.widgets[idx].y, &sx, &sy);
    w->snap_x = sx;
    w->snap_y = sy;

    if (!nvg_renderer_available()) return;

    if (!w->snap_buffer) {
        w->snap_buffer = nvg_buffer_create(ww, wh);
        w->snap_scene = wlr_scene_buffer_create(w->server->wallpaper_tree, NULL);
        w->snap_w = ww;
        w->snap_h = wh;
    } else if (w->snap_w != ww || w->snap_h != wh) {
        nvg_buffer_resize(w->snap_buffer, ww, wh);
        w->snap_w = ww;
        w->snap_h = wh;
    }

    if (w->snap_buffer && w->snap_scene) {
        NVGcontext *vg = nvg_buffer_begin(w->snap_buffer);
        if (vg) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, 1.5f, 1.5f, (float)ww - 3.0f, (float)wh - 3.0f, (float)WIDGET_RADIUS);
            nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.10f));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.55f));
            nvgStrokeWidth(vg, 2.0f);
            nvgStroke(vg);

            nvg_buffer_end(w->snap_buffer, w->snap_scene);
            wlr_scene_node_set_position(&w->snap_scene->node, sx, sy);
            wlr_scene_node_set_enabled(&w->snap_scene->node, true);
            if (w->slots[idx].blur_node) {
                wlr_scene_node_place_below(&w->snap_scene->node, &w->slots[idx].blur_node->node);
            }
        }
    }
}

static void hide_snap_preview(aurade_widgets_t *w) {
    if (w && w->snap_scene) {
        wlr_scene_node_set_enabled(&w->snap_scene->node, false);
    }
}

static int notes_utf8_prev(const char *s, int pos);
static int notes_utf8_next(const char *s, int len, int pos);
static void notes_set_primary_from_selection(aurade_widgets_t *w);
static void notes_request_paste(aurade_widgets_t *w, bool primary);

static int notes_offset_from_xy(aurade_widgets_t *w, int idx, double lx, double ly) {
    if (!w || !w->server || idx < 0 || idx >= w->server->config.widgets_count) return w->notes_len;
    if (w->notes_total_rows <= 0 || w->notes_len <= 0) return 0;

    double rx = lx - w->server->config.widgets[idx].x;
    double ry = ly - w->server->config.widgets[idx].y;
    double body_x = 16.0;
    double body_top = 44.0 + 6.0;
    double line_h = 18.0;

    int vis_row = (int)floor((ry - body_top) / line_h);
    if (vis_row < 0) vis_row = 0;
    int r = w->notes_scroll_line + vis_row;
    if (r < 0) r = 0;
    if (r >= w->notes_total_rows) r = w->notes_total_rows - 1;

    int r_start = w->notes_row_start[r];
    int r_end = w->notes_row_end[r];
    if (r_start < 0) r_start = 0;
    if (r_end > w->notes_len) r_end = w->notes_len;
    if (r_end <= r_start) return r_start;

    double target_x = rx - body_x;
    if (target_x <= 0.0) return r_start;

    NVGcontext *vg = nvg_get_context();
    if (!vg) return r_end;

    nvgFontFace(vg, "sans");
    nvgFontSize(vg, 12.0f);

    int best = r_start;
    double prev_x = 0.0;
    for (int p = r_start; p < r_end; ) {
        int nxt = notes_utf8_next(w->notes_text, r_end, p);
        double cur_x = (double)nvgTextBounds(vg, 0, 0, w->notes_text + r_start,
                                             w->notes_text + nxt, NULL);
        double mid = (prev_x + cur_x) * 0.5;
        if (target_x < mid) {
            return p;
        }
        best = nxt;
        prev_x = cur_x;
        p = nxt;
    }
    return best;
}

bool widgets_handle_motion(aurade_widgets_t *w, double lx, double ly) {
    if (!w || !w->server || !w->server->config.widgets_enabled) return false;

    if (w->notes_selecting && w->notes_widget_idx >= 0 &&
        w->notes_widget_idx < w->server->config.widgets_count) {
        int pos = notes_offset_from_xy(w, w->notes_widget_idx, lx, ly);
        if (pos != w->notes_cursor) {
            w->notes_cursor = pos;
            render_slot(w, w->notes_widget_idx);
            schedule_all_outputs(w->server);
        }
        return true;
    }

    if (w->drag_pending || w->dragging) {
        double dist = hypot(lx - w->drag_start_x, ly - w->drag_start_y);
        if (w->drag_pending && dist > 6.0) {
            w->drag_pending = false;
            w->dragging = true;
        }
        if (w->dragging && w->drag_idx >= 0 && w->drag_idx < w->server->config.widgets_count) {
            w->server->config.widgets[w->drag_idx].x = (int)lround(w->drag_orig_x + (lx - w->drag_start_x));
            w->server->config.widgets[w->drag_idx].y = (int)lround(w->drag_orig_y + (ly - w->drag_start_y));
            if (w->server->config.widgets[w->drag_idx].y < 32) {
                w->server->config.widgets[w->drag_idx].y = 32;
            }
            update_snap_preview(w, w->drag_idx);
            render_slot(w, w->drag_idx);
            schedule_all_outputs(w->server);
            return true;
        }
    }

    int hit = hit_widget(w, lx, ly);
    if (hit != w->hovered_idx) {
        int prev = w->hovered_idx;
        w->hovered_idx = hit;
        if (prev >= 0) render_slot(w, prev);
        if (hit >= 0) render_slot(w, hit);
        schedule_all_outputs(w->server);
    }
    return false;
}

bool widgets_handle_button(aurade_widgets_t *w, double lx, double ly,
                           uint32_t button, bool pressed) {
    if (!w || !w->server || !w->server->config.widgets_enabled) return false;

    if (!pressed && w->notes_selecting) {
        w->notes_selecting = false;
        if (w->notes_sel_anchor == w->notes_cursor) {
            w->notes_sel_anchor = -1;
        } else {
            notes_set_primary_from_selection(w);
        }
        if (w->notes_widget_idx >= 0) {
            render_slot(w, w->notes_widget_idx);
            schedule_all_outputs(w->server);
        }
        return true;
    }

    if (!pressed && (w->drag_pending || w->dragging)) {
        bool was_dragging = w->dragging;
        int didx = w->drag_idx;
        w->drag_pending = false;
        w->dragging = false;
        w->drag_idx = -1;
        hide_snap_preview(w);
        if (was_dragging && didx >= 0 && didx < w->server->config.widgets_count) {
            int sx = 0, sy = 0;
            widget_snap_to_grid(w, didx, w->server->config.widgets[didx].x, w->server->config.widgets[didx].y, &sx, &sy);
            w->server->config.widgets[didx].x = sx;
            w->server->config.widgets[didx].y = sy;
            render_slot(w, didx);
            if (w->server->desktop_icons) {
                desktop_icons_reflow_around_widgets(w->server->desktop_icons);
            }
            schedule_all_outputs(w->server);
            config_save(&w->server->config, config_get_default_path());
            return true;
        }
        // Simple click without drag on Notes -> focus it
        if (didx >= 0 && didx < w->server->config.widgets_count &&
            strcmp(w->server->config.widgets[didx].type, "notes") == 0) {
            w->notes_focused = true;
            w->notes_widget_idx = didx;
            render_slot(w, didx);
            schedule_all_outputs(w->server);
            return true;
        }
        return false;
    }

    int hit = hit_widget(w, lx, ly);
    if (hit < 0) {
        if (pressed && w->notes_focused) {
            w->notes_focused = false;
            if (w->notes_widget_idx >= 0) render_slot(w, w->notes_widget_idx);
            schedule_all_outputs(w->server);
        }
        return false;
    }

    if (pressed && button == BTN_MIDDLE) {
        if (strcmp(w->server->config.widgets[hit].type, "notes") == 0) {
            w->notes_focused = true;
            w->notes_widget_idx = hit;
            double ry = ly - w->server->config.widgets[hit].y;
            if (ry > 44.0) {
                w->notes_cursor = notes_offset_from_xy(w, hit, lx, ly);
                w->notes_sel_anchor = -1;
            }
            notes_request_paste(w, true);
            render_slot(w, hit);
            schedule_all_outputs(w->server);
            return true;
        }
    }

    if (pressed && button == BTN_LEFT) {
        // Check "Save .txt" button and text body on Notes widget
        if (strcmp(w->server->config.widgets[hit].type, "notes") == 0) {
            int ww = widget_width_for_cfg(&w->server->config, hit);
            double rx = lx - w->server->config.widgets[hit].x;
            double ry = ly - w->server->config.widgets[hit].y;
            if (rx >= ww - 84.0 && rx <= ww - 14.0 && ry >= 10.0 && ry <= 34.0) {
                notes_export_desktop_txt(w);
                render_slot(w, hit);
                schedule_all_outputs(w->server);
                return true;
            }
            if (ry > 44.0) {
                w->notes_focused = true;
                w->notes_widget_idx = hit;
                int pos = notes_offset_from_xy(w, hit, lx, ly);
                w->notes_cursor = pos;
                w->notes_sel_anchor = pos;
                w->notes_selecting = true;
                render_slot(w, hit);
                schedule_all_outputs(w->server);
                return true;
            }
        } else if (strcmp(w->server->config.widgets[hit].type, "custom") == 0) {
            trigger_custom_exec(w, hit);
        }

        w->drag_idx = hit;
        w->drag_pending = true;
        w->dragging = false;
        w->drag_start_x = lx;
        w->drag_start_y = ly;
        w->drag_orig_x = w->server->config.widgets[hit].x;
        w->drag_orig_y = w->server->config.widgets[hit].y;
        return true;
    }
    return false;
}

static int notes_utf8_prev(const char *s, int pos) {
    if (pos <= 0) return 0;
    int p = pos - 1;
    while (p > 0 && (((unsigned char)s[p]) & 0xC0) == 0x80) p--;
    return p;
}

static int notes_utf8_next(const char *s, int len, int pos) {
    if (pos >= len) return len;
    int p = pos + 1;
    while (p < len && (((unsigned char)s[p]) & 0xC0) == 0x80) p++;
    return p;
}

static int notes_line_start(const char *s, int pos) {
    int p = pos;
    while (p > 0 && s[p - 1] != '\n') p--;
    return p;
}

static int notes_line_end(const char *s, int len, int pos) {
    int p = pos;
    while (p < len && s[p] != '\n') p++;
    return p;
}

static bool notes_get_sel_range(const aurade_widgets_t *w, int *out_a, int *out_b) {
    if (!w || w->notes_sel_anchor < 0 || w->notes_sel_anchor == w->notes_cursor) return false;
    int a = w->notes_sel_anchor < w->notes_cursor ? w->notes_sel_anchor : w->notes_cursor;
    int b = w->notes_sel_anchor < w->notes_cursor ? w->notes_cursor : w->notes_sel_anchor;
    if (a < 0) a = 0;
    if (b > w->notes_len) b = w->notes_len;
    if (b <= a) return false;
    *out_a = a;
    *out_b = b;
    return true;
}

static bool notes_delete_selection(aurade_widgets_t *w) {
    int a = 0, b = 0;
    if (!notes_get_sel_range(w, &a, &b)) return false;
    memmove(w->notes_text + a, w->notes_text + b, (size_t)(w->notes_len - b + 1));
    w->notes_len -= (b - a);
    w->notes_cursor = a;
    w->notes_sel_anchor = -1;
    return true;
}

static void notes_write_all(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n > 0) off += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else break;
    }
}

/* Clipboard source (Ctrl+C / Ctrl+X) */
typedef struct {
    struct wlr_data_source base;
    char *text;
} notes_clip_src_t;

static void notes_clip_send(struct wlr_data_source *src, const char *mime, int32_t fd) {
    (void)mime;
    notes_clip_src_t *ns = wl_container_of(src, ns, base);
    if (ns->text && ns->text[0]) notes_write_all(fd, ns->text, strlen(ns->text));
    close(fd);
}

static void notes_clip_destroy(struct wlr_data_source *src) {
    notes_clip_src_t *ns = wl_container_of(src, ns, base);
    free(ns->text);
    free(ns);
}

static const struct wlr_data_source_impl notes_clip_impl = {
    .send = notes_clip_send,
    .destroy = notes_clip_destroy,
};

/* Primary selection source (mouse drag select -> middle-click paste elsewhere) */
typedef struct {
    struct wlr_primary_selection_source base;
    char *text;
} notes_prim_src_t;

static void notes_prim_send(struct wlr_primary_selection_source *src, const char *mime, int fd) {
    (void)mime;
    notes_prim_src_t *ps = wl_container_of(src, ps, base);
    if (ps->text && ps->text[0]) notes_write_all(fd, ps->text, strlen(ps->text));
    close(fd);
}

static void notes_prim_destroy(struct wlr_primary_selection_source *src) {
    notes_prim_src_t *ps = wl_container_of(src, ps, base);
    free(ps->text);
    free(ps);
}

static const struct wlr_primary_selection_source_impl notes_prim_impl = {
    .send = notes_prim_send,
    .destroy = notes_prim_destroy,
};

static void notes_copy_selection(aurade_widgets_t *w, bool primary) {
    if (!w || !w->server || !w->server->seat) return;
    int a = 0, b = 0;
    if (!notes_get_sel_range(w, &a, &b)) return;
    size_t len = (size_t)(b - a);
    char *copy = malloc(len + 1);
    if (!copy) return;
    memcpy(copy, w->notes_text + a, len);
    copy[len] = '\0';

    uint32_t serial = wl_display_next_serial(w->server->wl_display);
    static const char *const mimes[] = { "text/plain;charset=utf-8", "text/plain", "UTF8_STRING", "STRING", NULL };
    if (primary) {
        notes_prim_src_t *ps = calloc(1, sizeof(*ps));
        if (!ps) { free(copy); return; }
        wlr_primary_selection_source_init(&ps->base, &notes_prim_impl);
        ps->text = copy;
        for (int i = 0; mimes[i]; i++) {
            char **p = wl_array_add(&ps->base.mime_types, sizeof(char *));
            if (p) *p = strdup(mimes[i]);
        }
        wlr_seat_set_primary_selection(w->server->seat, &ps->base, serial);
    } else {
        notes_clip_src_t *ns = calloc(1, sizeof(*ns));
        if (!ns) { free(copy); return; }
        wlr_data_source_init(&ns->base, &notes_clip_impl);
        ns->text = copy;
        for (int i = 0; mimes[i]; i++) {
            char **p = wl_array_add(&ns->base.mime_types, sizeof(char *));
            if (p) *p = strdup(mimes[i]);
        }
        wlr_seat_set_selection(w->server->seat, &ns->base, serial);
    }
}

static void notes_set_primary_from_selection(aurade_widgets_t *w) {
    notes_copy_selection(w, true);
}

/* Async paste from Wayland clipboard (Ctrl+V) or primary selection (BTN_MIDDLE) */
typedef struct {
    aurade_widgets_t *w;
    int fd;
    struct wl_event_source *src;
    char buf[2048];
    size_t len;
} notes_paste_read_t;

static int notes_on_paste_readable(int fd, uint32_t mask, void *data) {
    (void)mask;
    notes_paste_read_t *pr = data;
    while (pr->len + 1 < sizeof(pr->buf)) {
        ssize_t n = read(fd, pr->buf + pr->len, sizeof(pr->buf) - 1 - pr->len);
        if (n > 0) { pr->len += (size_t)n; continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return 0;
        break;
    }
    pr->buf[pr->len] = '\0';

    aurade_widgets_t *w = pr->w;
    if (w && w->server && pr->len > 0) {
        int idx = w->notes_widget_idx;
        if (idx >= 0 && idx < w->server->config.widgets_count) {
            notes_delete_selection(w);
            // Normalize \r\n -> \n and clamp to buffer space
            char clean[2048];
            size_t clen = 0;
            for (size_t i = 0; i < pr->len && clen + 1 < sizeof(clean); i++) {
                if (pr->buf[i] == '\r') continue;
                clean[clen++] = pr->buf[i];
            }
            clean[clen] = '\0';
            int avail = (int)sizeof(w->notes_text) - 1 - w->notes_len;
            if ((int)clen > avail) {
                clen = (size_t)(avail > 0 ? avail : 0);
                while (clen > 0 && (((unsigned char)clean[clen] & 0xC0) == 0x80)) clen--;
            }
            if (clen > 0) {
                memmove(w->notes_text + w->notes_cursor + clen,
                        w->notes_text + w->notes_cursor,
                        (size_t)(w->notes_len - w->notes_cursor + 1));
                memcpy(w->notes_text + w->notes_cursor, clean, clen);
                w->notes_cursor += (int)clen;
                w->notes_len += (int)clen;
                notes_save_internal(w, w->server->config.widgets[idx].command);
                render_slot(w, idx);
                schedule_all_outputs(w->server);
            }
        }
    }

    wl_event_source_remove(pr->src);
    close(fd);
    free(pr);
    return 0;
}

static const char *notes_pick_text_mime(struct wl_array *mimes) {
    if (!mimes) return NULL;
    static const char *const pref[] = {
        "text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "STRING", NULL
    };
    for (int i = 0; pref[i]; i++) {
        char **p;
        wl_array_for_each(p, mimes) {
            if (*p && strcmp(*p, pref[i]) == 0) return pref[i];
        }
    }
    return NULL;
}

static void notes_request_paste(aurade_widgets_t *w, bool primary) {
    if (!w || !w->server || !w->server->seat) return;
    const char *mime = NULL;
    if (primary) {
        if (!w->server->seat->primary_selection_source) return;
        mime = notes_pick_text_mime(&w->server->seat->primary_selection_source->mime_types);
    } else {
        if (!w->server->seat->selection_source) return;
        mime = notes_pick_text_mime(&w->server->seat->selection_source->mime_types);
    }
    if (!mime) return;

    int fds[2];
    if (pipe(fds) != 0) return;
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    notes_paste_read_t *pr = calloc(1, sizeof(*pr));
    if (!pr) { close(fds[0]); close(fds[1]); return; }
    pr->w = w;
    pr->fd = fds[0];
    struct wl_event_loop *loop = wl_display_get_event_loop(w->server->wl_display);
    pr->src = wl_event_loop_add_fd(loop, fds[0], WL_EVENT_READABLE | WL_EVENT_HANGUP,
                                   notes_on_paste_readable, pr);

    if (primary) {
        wlr_primary_selection_source_send(w->server->seat->primary_selection_source, mime, fds[1]);
    } else {
        wlr_data_source_send(w->server->seat->selection_source, mime, fds[1]);
    }
}

bool widgets_handle_key(aurade_widgets_t *w, xkb_keysym_t sym,
                        xkb_keysym_t latin_sym, struct xkb_state *xkb_state,
                        bool pressed) {
    if (!w || !w->notes_focused || !pressed) return false;
    int idx = w->notes_widget_idx;
    if (idx < 0 || idx >= w->server->config.widgets_count) {
        w->notes_focused = false;
        return false;
    }

    if (w->notes_cursor < 0) w->notes_cursor = 0;
    if (w->notes_cursor > w->notes_len) w->notes_cursor = w->notes_len;

    bool ctrl = xkb_state && xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CTRL,
                                                          XKB_STATE_MODS_EFFECTIVE) > 0;
    bool shift = xkb_state && xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_SHIFT,
                                                           XKB_STATE_MODS_EFFECTIVE) > 0;

    if (ctrl) {
        if (sym == XKB_KEY_a || sym == XKB_KEY_A || latin_sym == XKB_KEY_a || latin_sym == XKB_KEY_A) {
            w->notes_sel_anchor = 0;
            w->notes_cursor = w->notes_len;
            render_slot(w, idx);
            schedule_all_outputs(w->server);
            return true;
        }
        if (sym == XKB_KEY_c || sym == XKB_KEY_C || latin_sym == XKB_KEY_c || latin_sym == XKB_KEY_C) {
            notes_copy_selection(w, false);
            return true;
        }
        if (sym == XKB_KEY_x || sym == XKB_KEY_X || latin_sym == XKB_KEY_x || latin_sym == XKB_KEY_X) {
            notes_copy_selection(w, false);
            if (notes_delete_selection(w)) {
                notes_save_internal(w, w->server->config.widgets[idx].command);
                render_slot(w, idx);
                schedule_all_outputs(w->server);
            }
            return true;
        }
        if (sym == XKB_KEY_v || sym == XKB_KEY_V || latin_sym == XKB_KEY_v || latin_sym == XKB_KEY_V) {
            notes_request_paste(w, false);
            return true;
        }
        return true;
    }

    if (sym == XKB_KEY_Escape) {
        w->notes_focused = false;
        w->notes_sel_anchor = -1;
        render_slot(w, idx);
        schedule_all_outputs(w->server);
        return true;
    }

    if (sym == XKB_KEY_Left || sym == XKB_KEY_Right ||
        sym == XKB_KEY_Home || sym == XKB_KEY_End ||
        sym == XKB_KEY_Up || sym == XKB_KEY_Down) {
        if (shift) {
            if (w->notes_sel_anchor < 0) w->notes_sel_anchor = w->notes_cursor;
        } else {
            w->notes_sel_anchor = -1;
        }
    }

    if (sym == XKB_KEY_Left) {
        w->notes_cursor = notes_utf8_prev(w->notes_text, w->notes_cursor);
        render_slot(w, idx);
        schedule_all_outputs(w->server);
        return true;
    }
    if (sym == XKB_KEY_Right) {
        w->notes_cursor = notes_utf8_next(w->notes_text, w->notes_len, w->notes_cursor);
        render_slot(w, idx);
        schedule_all_outputs(w->server);
        return true;
    }
    if (sym == XKB_KEY_Home) {
        w->notes_cursor = notes_line_start(w->notes_text, w->notes_cursor);
        render_slot(w, idx);
        schedule_all_outputs(w->server);
        return true;
    }
    if (sym == XKB_KEY_End) {
        w->notes_cursor = notes_line_end(w->notes_text, w->notes_len, w->notes_cursor);
        render_slot(w, idx);
        schedule_all_outputs(w->server);
        return true;
    }
    if (sym == XKB_KEY_Up) {
        int ls = notes_line_start(w->notes_text, w->notes_cursor);
        if (ls > 0) {
            int col_chars = 0;
            for (int p = ls; p < w->notes_cursor; p = notes_utf8_next(w->notes_text, w->notes_len, p)) col_chars++;
            int prev_end = ls - 1; // '\n'
            int prev_start = notes_line_start(w->notes_text, prev_end);
            int p = prev_start;
            for (int c = 0; c < col_chars && p < prev_end; c++) p = notes_utf8_next(w->notes_text, prev_end, p);
            w->notes_cursor = p;
        } else {
            w->notes_cursor = 0;
        }
        render_slot(w, idx);
        schedule_all_outputs(w->server);
        return true;
    }
    if (sym == XKB_KEY_Down) {
        int ls = notes_line_start(w->notes_text, w->notes_cursor);
        int le = notes_line_end(w->notes_text, w->notes_len, w->notes_cursor);
        if (le < w->notes_len) {
            int col_chars = 0;
            for (int p = ls; p < w->notes_cursor; p = notes_utf8_next(w->notes_text, w->notes_len, p)) col_chars++;
            int next_start = le + 1;
            int next_end = notes_line_end(w->notes_text, w->notes_len, next_start);
            int p = next_start;
            for (int c = 0; c < col_chars && p < next_end; c++) p = notes_utf8_next(w->notes_text, next_end, p);
            w->notes_cursor = p;
        } else {
            w->notes_cursor = w->notes_len;
        }
        render_slot(w, idx);
        schedule_all_outputs(w->server);
        return true;
    }
    if (sym == XKB_KEY_BackSpace) {
        if (notes_delete_selection(w)) {
            notes_save_internal(w, w->server->config.widgets[idx].command);
            render_slot(w, idx);
            schedule_all_outputs(w->server);
        } else if (w->notes_cursor > 0) {
            int prev = notes_utf8_prev(w->notes_text, w->notes_cursor);
            int del = w->notes_cursor - prev;
            memmove(w->notes_text + prev, w->notes_text + w->notes_cursor,
                    (size_t)(w->notes_len - w->notes_cursor + 1));
            w->notes_len -= del;
            w->notes_cursor = prev;
            notes_save_internal(w, w->server->config.widgets[idx].command);
            render_slot(w, idx);
            schedule_all_outputs(w->server);
        }
        return true;
    }
    if (sym == XKB_KEY_Delete) {
        if (notes_delete_selection(w)) {
            notes_save_internal(w, w->server->config.widgets[idx].command);
            render_slot(w, idx);
            schedule_all_outputs(w->server);
        } else if (w->notes_cursor < w->notes_len) {
            int nxt = notes_utf8_next(w->notes_text, w->notes_len, w->notes_cursor);
            int del = nxt - w->notes_cursor;
            memmove(w->notes_text + w->notes_cursor, w->notes_text + nxt,
                    (size_t)(w->notes_len - nxt + 1));
            w->notes_len -= del;
            notes_save_internal(w, w->server->config.widgets[idx].command);
            render_slot(w, idx);
            schedule_all_outputs(w->server);
        }
        return true;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        notes_delete_selection(w);
        if (w->notes_len < (int)sizeof(w->notes_text) - 2) {
            memmove(w->notes_text + w->notes_cursor + 1, w->notes_text + w->notes_cursor,
                    (size_t)(w->notes_len - w->notes_cursor + 1));
            w->notes_text[w->notes_cursor++] = '\n';
            w->notes_len++;
            notes_save_internal(w, w->server->config.widgets[idx].command);
            render_slot(w, idx);
            schedule_all_outputs(w->server);
        }
        return true;
    }

    if (xkb_state) {
        uint32_t cp = xkb_keysym_to_utf32(sym);
        if (cp >= 32) {
            notes_delete_selection(w);
            gchar gbuf[8];
            int gl = g_unichar_to_utf8((gunichar)cp, gbuf);
            if (gl > 0 && w->notes_len + gl < (int)sizeof(w->notes_text) - 1) {
                memmove(w->notes_text + w->notes_cursor + gl, w->notes_text + w->notes_cursor,
                        (size_t)(w->notes_len - w->notes_cursor + 1));
                memcpy(w->notes_text + w->notes_cursor, gbuf, (size_t)gl);
                w->notes_cursor += gl;
                w->notes_len += gl;
                notes_save_internal(w, w->server->config.widgets[idx].command);
                render_slot(w, idx);
                schedule_all_outputs(w->server);
                return true;
            }
        }
    }
    return true;
}

bool widgets_is_notes_focused(const aurade_widgets_t *w) {
    return w && w->notes_focused;
}

void widgets_unfocus(aurade_widgets_t *w) {
    if (!w || !w->notes_focused) return;
    w->notes_focused = false;
    if (w->server && w->notes_widget_idx >= 0 &&
        w->notes_widget_idx < w->server->config.widgets_count) {
        render_slot(w, w->notes_widget_idx);
        schedule_all_outputs(w->server);
    }
}

bool widgets_is_dragging(const aurade_widgets_t *w) {
    return w && (w->drag_pending || w->dragging || w->notes_selecting);
}
