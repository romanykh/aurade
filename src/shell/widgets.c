#include "widgets.h"
#include "topbar.h"
#include <cairo.h>
#include <pango/pangocairo.h>
#include <gio/gio.h>
#include <linux/input-event-codes.h>
#include <xkbcommon/xkbcommon-keysyms.h>
#include <dirent.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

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
#define WIDGET_FONT      "Inter, SF Pro Display, Noto Sans, sans-serif"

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
    cairo_buffer_t *buffer;
    struct wlr_scene_buffer *scene_buffer;
    struct wlr_scene_blur *blur_node;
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
    cairo_buffer_t *snap_buffer;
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
};

static void draw_text_pango(cairo_t *cr, const char *text, double size_px, bool bold,
                            double r, double g, double b, double a,
                            double x, double y, double w, PangoAlignment align,
                            int max_lines, bool shadow) {
    if (!text) text = "";
    PangoLayout *layout = pango_cairo_create_layout(cr);
    PangoFontDescription *fd = pango_font_description_new();
    pango_font_description_set_family(fd, WIDGET_FONT);
    pango_font_description_set_weight(fd, bold ? PANGO_WEIGHT_SEMIBOLD : PANGO_WEIGHT_NORMAL);
    pango_font_description_set_absolute_size(fd, size_px * PANGO_SCALE);
    pango_layout_set_font_description(layout, fd);
    pango_layout_set_text(layout, text, -1);
    if (w > 0) {
        pango_layout_set_width(layout, (int)(w * PANGO_SCALE));
        pango_layout_set_wrap(layout, PANGO_WRAP_WORD_CHAR);
        pango_layout_set_ellipsize(layout, PANGO_ELLIPSIZE_END);
    }
    if (max_lines > 0) {
        pango_layout_set_height(layout, -max_lines);
    }
    pango_layout_set_alignment(layout, align);

    if (shadow) {
        cairo_save(cr);
        cairo_set_source_rgba(cr, 0, 0, 0, 0.35 * a);
        cairo_move_to(cr, x, y + 1.0);
        pango_cairo_show_layout(cr, layout);
        cairo_new_path(cr);
        cairo_restore(cr);
    }

    cairo_save(cr);
    cairo_set_source_rgba(cr, r, g, b, a);
    cairo_move_to(cr, x, y);
    pango_cairo_show_layout(cr, layout);
    cairo_new_path(cr);
    cairo_restore(cr);

    pango_font_description_free(fd);
    g_object_unref(layout);
}

static int widget_width_for_cfg(const aurade_config_t *cfg, int idx) {
    if (strcmp(cfg->widgets[idx].size, "medium") == 0) return WIDGET_MEDIUM_W;
    return WIDGET_SMALL_W;
}

static void notes_default_path(char *out, size_t cap) {
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    snprintf(out, cap, "%s/.config/aurade/quick_note.txt", home);
}

static void notes_load(aurade_widgets_t *w, const char *custom_path) {
    char path[512];
    if (custom_path && *custom_path && strchr(custom_path, '/')) {
        snprintf(path, sizeof(path), "%s", custom_path);
    } else {
        notes_default_path(path, sizeof(path));
    }
    FILE *f = fopen(path, "r");
    if (!f) {
        snprintf(w->notes_text, sizeof(w->notes_text), "Click to type a quick note...\nPress Save .txt to export.");
        w->notes_len = (int)strlen(w->notes_text);
        return;
    }
    size_t n = fread(w->notes_text, 1, sizeof(w->notes_text) - 1, f);
    fclose(f);
    w->notes_text[n] = '\0';
    w->notes_len = (int)n;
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
    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    char desk_dir[512];
    snprintf(desk_dir, sizeof(desk_dir), "%s/Desktop", home);
    mkdir(desk_dir, 0755);

    time_t now = time(NULL);
    struct tm tm_now;
    localtime_r(&now, &tm_now);
    char fname[128], full[640];
    strftime(fname, sizeof(fname), "Note_%Y-%m-%d_%H-%M-%S.txt", &tm_now);
    snprintf(full, sizeof(full), "%s/%s", desk_dir, fname);

    FILE *f = fopen(full, "w");
    if (f) {
        fwrite(w->notes_text, 1, (size_t)w->notes_len, f);
        fclose(f);
        w->notes_saved_until = now + 3;
        snprintf(w->notes_saved_label, sizeof(w->notes_saved_label), "Saved to Desktop");
    }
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

static void draw_widget_glass_bg(cairo_t *cr, int w, int h, bool dark, bool hovered, bool focused) {
    draw_rounded_rect(cr, 0.5, 0.5, w - 1.0, h - 1.0, WIDGET_RADIUS);

    cairo_pattern_t *pat = cairo_pattern_create_linear(0, 0, 0, h);
    if (dark) {
        cairo_pattern_add_color_stop_rgba(pat, 0.0, 0.11, 0.12, 0.16, 0.64);
        cairo_pattern_add_color_stop_rgba(pat, 1.0, 0.07, 0.08, 0.11, 0.72);
    } else {
        cairo_pattern_add_color_stop_rgba(pat, 0.0, 1.0, 1.0, 1.0, 0.30);
        cairo_pattern_add_color_stop_rgba(pat, 1.0, 0.92, 0.94, 0.98, 0.22);
    }
    cairo_set_source(cr, pat);
    cairo_fill_preserve(cr);
    cairo_pattern_destroy(pat);

    if (focused) {
        cairo_set_source_rgba(cr, 0.28, 0.62, 1.0, 0.85);
        cairo_set_line_width(cr, 2.0);
    } else if (hovered) {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.28 : 0.62);
        cairo_set_line_width(cr, 1.3);
    } else {
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.14 : 0.42);
        cairo_set_line_width(cr, 1.0);
    }
    cairo_stroke(cr);
}

static void draw_device_glyph(cairo_t *cr, bat_dev_kind_t kind, double cx, double cy, bool dark) {
    cairo_save(cr);
    if (dark) cairo_set_source_rgba(cr, 1, 1, 1, 0.92);
    else cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
    cairo_set_line_width(cr, 1.8);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);

    if (kind == DEV_KIND_HEADPHONES) {
        // Headphones / Earbuds icon
        cairo_arc(cr, cx, cy - 1.0, 9.0, M_PI, 2.0 * M_PI);
        cairo_stroke(cr);
        draw_rounded_rect(cr, cx - 11.0, cy - 1.0, 4.5, 9.0, 2.0);
        cairo_fill(cr);
        draw_rounded_rect(cr, cx + 6.5, cy - 1.0, 4.5, 9.0, 2.0);
        cairo_fill(cr);
    } else if (kind == DEV_KIND_KEYBOARD) {
        draw_rounded_rect(cr, cx - 11.0, cy - 6.0, 22.0, 12.0, 2.5);
        cairo_stroke(cr);
        for (int kx = -7; kx <= 7; kx += 4) {
            cairo_rectangle(cr, cx + kx - 1.0, cy - 3.0, 2.0, 2.0);
        }
        cairo_rectangle(cr, cx - 5.0, cy + 1.5, 10.0, 2.0);
        cairo_fill(cr);
    } else if (kind == DEV_KIND_MOUSE) {
        draw_rounded_rect(cr, cx - 6.5, cy - 9.5, 13.0, 19.0, 6.0);
        cairo_stroke(cr);
        cairo_move_to(cr, cx, cy - 6.0);
        cairo_line_to(cr, cx, cy - 2.0);
        cairo_stroke(cr);
    } else {
        // Laptop icon
        draw_rounded_rect(cr, cx - 10.0, cy - 7.5, 20.0, 12.5, 2.0);
        cairo_stroke(cr);
        cairo_move_to(cr, cx - 13.0, cy + 7.5);
        cairo_line_to(cr, cx + 13.0, cy + 7.5);
        cairo_stroke(cr);
    }
    cairo_restore(cr);
}

static void render_batteries_widget(aurade_widgets_t *w, cairo_t *cr, int ww, int wh, bool dark) {
    int max_slots = (ww >= WIDGET_MEDIUM_W) ? 4 : 2;

    bat_device_t devs[4];
    int cnt = 0;
    pthread_mutex_lock(&w->bat_lock);
    cnt = w->bat_count;
    if (cnt > max_slots) cnt = max_slots;
    for (int i = 0; i < cnt; i++) devs[i] = w->bat_devices[i];
    pthread_mutex_unlock(&w->bat_lock);

    double pad_x = 20.0;
    double step = (ww - 2.0 * pad_x) / max_slots;
    double ring_r = 28.0;
    double cy = wh * 0.42;

    for (int i = 0; i < max_slots; i++) {
        double cx = pad_x + step * (i + 0.5);
        // Track ring
        cairo_save(cr);
        cairo_new_sub_path(cr);
        cairo_arc(cr, cx, cy, ring_r, 0, 2.0 * M_PI);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.14 : 0.24);
        cairo_set_line_width(cr, 5.5);
        cairo_stroke(cr);
        cairo_restore(cr);

        if (i < cnt) {
            double frac = devs[i].percent / 100.0;
            if (frac < 0.02) frac = 0.02;
            cairo_save(cr);
            cairo_new_sub_path(cr);
            cairo_arc(cr, cx, cy, ring_r, -M_PI / 2.0, -M_PI / 2.0 + frac * 2.0 * M_PI);
            if (devs[i].charging) {
                cairo_set_source_rgba(cr, 0.22, 0.85, 0.45, 0.96);
            } else if (devs[i].percent <= 15) {
                cairo_set_source_rgba(cr, 1.0, 0.28, 0.24, 0.96);
            } else if (devs[i].percent <= 30) {
                cairo_set_source_rgba(cr, 1.0, 0.65, 0.08, 0.96);
            } else if (dark) {
                cairo_set_source_rgba(cr, 0.30, 0.86, 0.52, 0.95);
            } else {
                cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.95);
            }
            cairo_set_line_width(cr, 5.5);
            cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            cairo_stroke(cr);
            cairo_restore(cr);

            draw_device_glyph(cr, devs[i].kind, cx, cy, dark);

            if (devs[i].charging) {
                // Tiny lightning bolt at top of ring
                cairo_save(cr);
                cairo_set_source_rgba(cr, 0.25, 0.92, 0.50, 1.0);
                cairo_move_to(cr, cx + 1.5, cy - ring_r - 5.0);
                cairo_line_to(cr, cx - 2.5, cy - ring_r + 1.0);
                cairo_line_to(cr, cx + 0.5, cy - ring_r + 1.0);
                cairo_line_to(cr, cx - 1.5, cy - ring_r + 6.0);
                cairo_line_to(cr, cx + 3.0, cy - ring_r - 0.5);
                cairo_line_to(cr, cx + 0.2, cy - ring_r - 0.5);
                cairo_close_path(cr);
                cairo_fill(cr);
                cairo_restore(cr);
            }

            char pct_str[16];
            snprintf(pct_str, sizeof(pct_str), "%d%%", devs[i].percent);
            draw_text_pango(cr, pct_str, 15.0, true, 1.0, 1.0, 1.0, 0.96,
                            cx - step / 2.0, cy + ring_r + 14.0, step,
                            PANGO_ALIGN_CENTER, 1, true);
        }
    }
}

static void render_calendar_widget(cairo_t *cr, int ww, int wh, bool dark) {
    (void)wh;
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);

    static const char *MONTHS[] = {
        "JANUARY", "FEBRUARY", "MARCH", "APRIL", "MAY", "JUNE",
        "JULY", "AUGUST", "SEPTEMBER", "OCTOBER", "NOVEMBER", "DECEMBER"
    };
    draw_text_pango(cr, MONTHS[tmv.tm_mon % 12], 11.5, true,
                    1.0, dark ? 0.36 : 0.96, dark ? 0.34 : 0.96, 0.96,
                    16.0, 14.0, ww - 32.0, PANGO_ALIGN_LEFT, 1, !dark);

    static const char *DOW[] = { "S", "M", "T", "W", "T", "F", "S" };
    double gx = 14.0;
    double cw = (ww - 28.0) / 7.0;
    for (int c = 0; c < 7; c++) {
        draw_text_pango(cr, DOW[c], 9.5, true, 1.0, 1.0, 1.0, 0.65,
                        gx + c * cw, 34.0, cw, PANGO_ALIGN_CENTER, 1, false);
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

    double gy = 52.0;
    double rh = 19.0;
    for (int d = 1; d <= dim; d++) {
        int slot = start_wd + (d - 1);
        int col = slot % 7;
        int row = slot / 7;
        double dx = gx + col * cw;
        double dy = gy + row * rh;
        bool today = (d == tmv.tm_mday);

        if (today) {
            cairo_save(cr);
            cairo_arc(cr, dx + cw / 2.0, dy + 7.5, 9.0, 0, 2.0 * M_PI);
            if (dark) cairo_set_source_rgba(cr, 1.0, 0.27, 0.23, 0.96);
            else cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.95);
            cairo_fill(cr);
            cairo_restore(cr);
        }

        char ds[16];
        snprintf(ds, sizeof(ds), "%d", d);
        if (today && !dark) {
            draw_text_pango(cr, ds, 10.5, true, 0.15, 0.15, 0.20, 0.98,
                            dx, dy, cw, PANGO_ALIGN_CENTER, 1, false);
        } else {
            draw_text_pango(cr, ds, 10.5, today, 1.0, 1.0, 1.0, today ? 1.0 : 0.92,
                            dx, dy, cw, PANGO_ALIGN_CENTER, 1, !today);
        }
    }
}

static void render_clock_widget(cairo_t *cr, int ww, int wh, bool dark) {
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);

    double cx = ww / 2.0;
    double cy = wh / 2.0;
    double r = fmin(ww, wh) * 0.40;

    // Dial face
    cairo_save(cr);
    cairo_arc(cr, cx, cy, r, 0, 2.0 * M_PI);
    if (dark) cairo_set_source_rgba(cr, 0.08, 0.09, 0.13, 0.78);
    else cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.88);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.16 : 0.55);
    cairo_set_line_width(cr, 1.2);
    cairo_stroke(cr);
    cairo_restore(cr);

    // 12 hour ticks
    for (int i = 0; i < 12; i++) {
        double ang = (i * 30.0 - 90.0) * M_PI / 180.0;
        double r1 = (i % 3 == 0) ? r * 0.78 : r * 0.84;
        double r2 = r * 0.92;
        cairo_save(cr);
        cairo_move_to(cr, cx + cos(ang) * r1, cy + sin(ang) * r1);
        cairo_line_to(cr, cx + cos(ang) * r2, cy + sin(ang) * r2);
        if (dark) cairo_set_source_rgba(cr, 1, 1, 1, (i % 3 == 0) ? 0.9 : 0.45);
        else cairo_set_source_rgba(cr, 0.12, 0.14, 0.18, (i % 3 == 0) ? 0.88 : 0.42);
        cairo_set_line_width(cr, (i % 3 == 0) ? 2.2 : 1.3);
        cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
        cairo_stroke(cr);
        cairo_restore(cr);
    }

    // Hour, minute, second hands
    double sec_ang = (tmv.tm_sec * 6.0 - 90.0) * M_PI / 180.0;
    double min_ang = ((tmv.tm_min + tmv.tm_sec / 60.0) * 6.0 - 90.0) * M_PI / 180.0;
    double hr_ang  = (((tmv.tm_hour % 12) + tmv.tm_min / 60.0) * 30.0 - 90.0) * M_PI / 180.0;

    cairo_save(cr);
    cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    // Hour
    cairo_move_to(cr, cx, cy);
    cairo_line_to(cr, cx + cos(hr_ang) * r * 0.50, cy + sin(hr_ang) * r * 0.50);
    if (dark) cairo_set_source_rgba(cr, 1, 1, 1, 0.96);
    else cairo_set_source_rgba(cr, 0.10, 0.12, 0.16, 0.94);
    cairo_set_line_width(cr, 3.8);
    cairo_stroke(cr);

    // Minute
    cairo_move_to(cr, cx, cy);
    cairo_line_to(cr, cx + cos(min_ang) * r * 0.74, cy + sin(min_ang) * r * 0.74);
    cairo_set_line_width(cr, 2.6);
    cairo_stroke(cr);

    // Second
    cairo_move_to(cr, cx - cos(sec_ang) * r * 0.16, cy - sin(sec_ang) * r * 0.16);
    cairo_line_to(cr, cx + cos(sec_ang) * r * 0.82, cy + sin(sec_ang) * r * 0.82);
    cairo_set_source_rgba(cr, 1.0, 0.55, 0.08, 0.98);
    cairo_set_line_width(cr, 1.5);
    cairo_stroke(cr);

    // Center cap
    cairo_arc(cr, cx, cy, 3.2, 0, 2.0 * M_PI);
    cairo_fill(cr);
    cairo_restore(cr);
}

static void render_notes_widget(aurade_widgets_t *w, cairo_t *cr, int ww, int wh, bool dark) {
    // Header bar with yellow Notes accent
    cairo_save(cr);
    draw_rounded_rect(cr, 14.0, 14.0, 18.0, 18.0, 5.0);
    cairo_set_source_rgba(cr, 1.0, 0.80, 0.12, 0.95);
    cairo_fill(cr);
    cairo_restore(cr);

    draw_text_pango(cr, "Quick Notes", 13.0, true, 1.0, 1.0, 1.0, 0.96,
                    38.0, 14.0, ww - 130.0, PANGO_ALIGN_LEFT, 1, true);

    // "Save .txt" pill button in top-right
    time_t now = time(NULL);
    bool show_saved = (now <= w->notes_saved_until);
    double bx = ww - 84.0, by = 11.0, bw = 70.0, bh = 22.0;
    cairo_save(cr);
    draw_rounded_rect(cr, bx, by, bw, bh, 11.0);
    if (show_saved) cairo_set_source_rgba(cr, 0.20, 0.78, 0.42, 0.85);
    else cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.18 : 0.30);
    cairo_fill_preserve(cr);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.24 : 0.55);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
    cairo_restore(cr);

    draw_text_pango(cr, show_saved ? "Saved!" : "Save .txt", 10.5, true,
                    1.0, 1.0, 1.0, 0.96, bx, by + 4.0, bw, PANGO_ALIGN_CENTER, 1, false);

    // Subtle divider
    cairo_save(cr);
    cairo_move_to(cr, 14.0, 40.0);
    cairo_line_to(cr, ww - 14.0, 40.0);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.12 : 0.24);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
    cairo_restore(cr);

    char display[2060];
    if (w->notes_focused) {
        snprintf(display, sizeof(display), "%s|", w->notes_text);
    } else {
        snprintf(display, sizeof(display), "%s", w->notes_text);
    }
    draw_text_pango(cr, display, 12.0, false, 1.0, 1.0, 1.0, 0.94,
                    16.0, 48.0, ww - 32.0, PANGO_ALIGN_LEFT, (wh - 60) / 17, true);
}

static void render_custom_widget(aurade_widgets_t *w, int idx, cairo_t *cr, int ww, int wh, bool dark) {
    const char *title = w->server->config.widgets[idx].title;
    if (!title[0]) title = "Custom Widget";
    draw_text_pango(cr, title, 13.0, true, 1.0, 1.0, 1.0, 0.96,
                    16.0, 14.0, ww - 72.0, PANGO_ALIGN_LEFT, 1, true);

    if (w->slots[idx].last_updated[0]) {
        draw_text_pango(cr, w->slots[idx].last_updated, 10.0, false, 1.0, 1.0, 1.0, 0.65,
                        ww - 56.0, 15.0, 42.0, PANGO_ALIGN_RIGHT, 1, false);
    }

    cairo_save(cr);
    cairo_move_to(cr, 14.0, 38.0);
    cairo_line_to(cr, ww - 14.0, 38.0);
    cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, dark ? 0.12 : 0.24);
    cairo_set_line_width(cr, 1.0);
    cairo_stroke(cr);
    cairo_restore(cr);

    const char *body = w->slots[idx].output_text[0] ? w->slots[idx].output_text : "Loading...";
    draw_text_pango(cr, body, 11.5, false, 1.0, 1.0, 1.0, 0.92,
                    16.0, 46.0, ww - 32.0, PANGO_ALIGN_LEFT, (wh - 58) / 16, true);
}

static void render_slot(aurade_widgets_t *w, int idx) {
    if (!w || !w->server || idx < 0 || idx >= MAX_DESKTOP_WIDGETS) return;
    widget_slot_t *sl = &w->slots[idx];
    if (!sl->buffer || !sl->buffer->cr || !sl->scene_buffer) return;

    const aurade_config_t *cfg = &w->server->config;
    if (!cfg->widgets_enabled || idx >= cfg->widgets_count || !cfg->widgets[idx].enabled) {
        wlr_scene_node_set_enabled(&sl->scene_buffer->node, false);
        if (sl->blur_node) wlr_scene_node_set_enabled(&sl->blur_node->node, false);
        return;
    }

    bool dark = cfg->dark_mode;
    bool focused = (w->notes_focused && strcmp(cfg->widgets[idx].type, "notes") == 0);
    bool hovered = (w->hovered_idx == idx);

    cairo_t *cr = sl->buffer->cr;
    cairo_buffer_clear(sl->buffer);
    draw_widget_glass_bg(cr, sl->width, sl->height, dark, hovered, focused);

    const char *t = cfg->widgets[idx].type;
    if (strcmp(t, "batteries") == 0) {
        render_batteries_widget(w, cr, sl->width, sl->height, dark);
    } else if (strcmp(t, "calendar") == 0) {
        render_calendar_widget(cr, sl->width, sl->height, dark);
    } else if (strcmp(t, "clock") == 0) {
        render_clock_widget(cr, sl->width, sl->height, dark);
    } else if (strcmp(t, "notes") == 0) {
        render_notes_widget(w, cr, sl->width, sl->height, dark);
    } else {
        render_custom_widget(w, idx, cr, sl->width, sl->height, dark);
    }

    cairo_buffer_apply_to_scene(sl->buffer, sl->scene_buffer);
    wlr_scene_node_set_position(&sl->scene_buffer->node, cfg->widgets[idx].x, cfg->widgets[idx].y);
    wlr_scene_node_set_enabled(&sl->scene_buffer->node, true);
    if (sl->blur_node) {
        if (sl->blur_node->node.x != cfg->widgets[idx].x ||
            sl->blur_node->node.y != cfg->widgets[idx].y) {
            wlr_scene_node_set_position(&sl->blur_node->node, cfg->widgets[idx].x, cfg->widgets[idx].y);
        }
        if (!sl->blur_node->should_only_blur_bottom_layer) {
            wlr_scene_blur_set_should_only_blur_bottom_layer(sl->blur_node, true);
        }
        if (sl->blur_node->liquid_glass) {
            wlr_scene_blur_set_liquid_glass(sl->blur_node, false);
        }
        if (sl->blur_node->strength != 1.0f) {
            wlr_scene_blur_set_strength(sl->blur_node, 1.0f);
        }
        if (!sl->blur_node->node.enabled) {
            wlr_scene_node_set_enabled(&sl->blur_node->node, true);
        }
    }
}

/* ---- Lifecycle & Public API ---- */

aurade_widgets_t *widgets_create(aurade_server_t *server) {
    if (!server) return NULL;
    aurade_widgets_t *w = calloc(1, sizeof(*w));
    if (!w) return NULL;
    w->server = server;
    w->hovered_idx = -1;
    w->drag_idx = -1;
    w->notes_widget_idx = -1;
    w->last_sec = -1;
    w->last_min = -1;
    w->last_day = -1;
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
        if (w->slots[i].buffer) wlr_buffer_drop(&w->slots[i].buffer->base);
    }
    if (w->snap_scene) wlr_scene_node_destroy(&w->snap_scene->node);
    if (w->snap_buffer) wlr_buffer_drop(&w->snap_buffer->base);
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
            continue;
        }
        int ww = widget_width_for_cfg(cfg, i);
        int wh = WIDGET_H;
        if (!sl->buffer) {
            sl->buffer = cairo_buffer_create(ww, wh);
            sl->scene_buffer = wlr_scene_buffer_create(w->server->wallpaper_tree, &sl->buffer->base);
            sl->blur_node = wlr_scene_blur_create(w->server->wallpaper_tree, ww, wh);
            if (sl->blur_node && sl->scene_buffer) {
                wlr_scene_node_place_below(&sl->blur_node->node, &sl->scene_buffer->node);
                wlr_scene_blur_set_corner_radius(sl->blur_node, WIDGET_RADIUS);
            }
            sl->width = ww;
            sl->height = wh;
        } else if (sl->width != ww || sl->height != wh) {
            cairo_buffer_resize(sl->buffer, ww, wh);
            if (sl->blur_node) wlr_scene_blur_set_size(sl->blur_node, ww, wh);
            sl->width = ww;
            sl->height = wh;
        }

        if (strcmp(cfg->widgets[i].type, "custom") == 0) {
            trigger_custom_exec(w, i);
        }
    }
    widgets_render_all(w);
    schedule_all_outputs(w->server);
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

    if (!w->snap_buffer) {
        w->snap_buffer = cairo_buffer_create(ww, wh);
        w->snap_scene = wlr_scene_buffer_create(w->server->wallpaper_tree, &w->snap_buffer->base);
        w->snap_w = ww;
        w->snap_h = wh;
    } else if (w->snap_w != ww || w->snap_h != wh) {
        cairo_buffer_resize(w->snap_buffer, ww, wh);
        w->snap_w = ww;
        w->snap_h = wh;
    }

    if (w->snap_buffer && w->snap_buffer->cr && w->snap_scene) {
        cairo_t *cr = w->snap_buffer->cr;
        cairo_buffer_clear(w->snap_buffer);
        draw_rounded_rect(cr, 1.5, 1.5, ww - 3.0, wh - 3.0, WIDGET_RADIUS);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.10);
        cairo_fill_preserve(cr);
        double dashes[] = { 8.0, 6.0 };
        cairo_set_dash(cr, dashes, 2, 0.0);
        cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.55);
        cairo_set_line_width(cr, 2.0);
        cairo_stroke(cr);
        cairo_set_dash(cr, NULL, 0, 0.0);

        cairo_buffer_apply_to_scene(w->snap_buffer, w->snap_scene);
        wlr_scene_node_set_position(&w->snap_scene->node, sx, sy);
        wlr_scene_node_set_enabled(&w->snap_scene->node, true);
        if (w->slots[idx].blur_node) {
            wlr_scene_node_place_below(&w->snap_scene->node, &w->slots[idx].blur_node->node);
        }
    }
}

static void hide_snap_preview(aurade_widgets_t *w) {
    if (w && w->snap_scene) {
        wlr_scene_node_set_enabled(&w->snap_scene->node, false);
    }
}

bool widgets_handle_motion(aurade_widgets_t *w, double lx, double ly) {
    if (!w || !w->server || !w->server->config.widgets_enabled) return false;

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

    if (pressed && button == BTN_LEFT) {
        // Check "Save .txt" button on Notes widget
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

bool widgets_handle_key(aurade_widgets_t *w, xkb_keysym_t sym,
                        struct xkb_state *xkb_state, bool pressed) {
    if (!w || !w->notes_focused || !pressed) return false;
    int idx = w->notes_widget_idx;
    if (idx < 0 || idx >= w->server->config.widgets_count) {
        w->notes_focused = false;
        return false;
    }

    if (sym == XKB_KEY_Escape) {
        w->notes_focused = false;
        render_slot(w, idx);
        schedule_all_outputs(w->server);
        return true;
    }
    if (sym == XKB_KEY_BackSpace) {
        if (w->notes_len > 0) {
            int l = w->notes_len;
            do { l--; } while (l > 0 && (((unsigned char)w->notes_text[l]) & 0xC0) == 0x80);
            w->notes_text[l] = '\0';
            w->notes_len = l;
            notes_save_internal(w, w->server->config.widgets[idx].command);
            render_slot(w, idx);
            schedule_all_outputs(w->server);
        }
        return true;
    }
    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        if (w->notes_len < (int)sizeof(w->notes_text) - 2) {
            w->notes_text[w->notes_len++] = '\n';
            w->notes_text[w->notes_len] = '\0';
            notes_save_internal(w, w->server->config.widgets[idx].command);
            render_slot(w, idx);
            schedule_all_outputs(w->server);
        }
        return true;
    }

    if (xkb_state) {
        char utf8[16] = "";
        int n = xkb_state_key_get_utf8(xkb_state, xkb_keysym_to_utf32(sym) ? 0 : 0, utf8, sizeof(utf8));
        (void)n;
        uint32_t cp = xkb_keysym_to_utf32(sym);
        if (cp >= 32) {
            gchar gbuf[8];
            int gl = g_unichar_to_utf8((gunichar)cp, gbuf);
            if (gl > 0 && w->notes_len + gl < (int)sizeof(w->notes_text) - 1) {
                memcpy(w->notes_text + w->notes_len, gbuf, (size_t)gl);
                w->notes_len += gl;
                w->notes_text[w->notes_len] = '\0';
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
    return w && (w->drag_pending || w->dragging);
}
