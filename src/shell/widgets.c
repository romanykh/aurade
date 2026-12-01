#include "widgets.h"
#include "desktop_icons.h"
#include "topbar.h"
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

static void draw_widget_glass_bg(NVGcontext *vg, int w, int h, bool dark,
                                 bool hovered, bool focused, const glass_element_t *gw) {
    float op = gw ? (float)gw->opacity : 0.68f;
    if (op < 0.0f) op = 0.0f;
    if (op > 1.0f) op = 1.0f;
    bool lg = gw ? gw->liquid_glass : false;

    nvgBeginPath(vg);
    nvgRoundedRect(vg, 0.5f, 0.5f, (float)w - 1.0f, (float)h - 1.0f, (float)WIDGET_RADIUS);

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

    if (lg) {
        float gl = (float)nvg_get_glass_light();
        NVGpaint rim = nvgLinearGradient(vg, 0.0f, 0.0f, 0.0f, (float)h,
                                         nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.36f : 0.68f) * gl),
                                         nvgRGBAf(1.0f, 1.0f, 1.0f, (dark ? 0.08f : 0.24f) * gl));
        nvgBeginPath(vg);
        nvgRoundedRect(vg, 0.75f, 0.75f, (float)w - 1.5f, (float)h - 1.5f, (float)WIDGET_RADIUS - 0.5f);
        nvgStrokePaint(vg, rim);
        nvgStrokeWidth(vg, 1.25f);
        nvgStroke(vg);
    }

    if (focused) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, 0.5f, 0.5f, (float)w - 1.0f, (float)h - 1.0f, (float)WIDGET_RADIUS);
        nvgStrokeColor(vg, nvgRGBAf(0.28f, 0.62f, 1.0f, 0.85f));
        nvgStrokeWidth(vg, 2.0f);
        nvgStroke(vg);
    } else if (hovered) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, 0.5f, 0.5f, (float)w - 1.0f, (float)h - 1.0f, (float)WIDGET_RADIUS);
        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.28f : 0.62f));
        nvgStrokeWidth(vg, 1.3f);
        nvgStroke(vg);
    } else if (!lg) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, 0.5f, 0.5f, (float)w - 1.0f, (float)h - 1.0f, (float)WIDGET_RADIUS);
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
            if (devs[i].charging) {
                nvgStrokeColor(vg, nvgRGBAf(0.22f, 0.85f, 0.45f, 0.96f));
            } else if (devs[i].percent <= 15) {
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 0.28f, 0.24f, 0.96f));
            } else if (devs[i].percent <= 30) {
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 0.65f, 0.08f, 0.96f));
            } else if (dark) {
                nvgStrokeColor(vg, nvgRGBAf(0.30f, 0.86f, 0.52f, 0.95f));
            } else {
                nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.95f));
            }
            nvgStrokeWidth(vg, 5.5f);
            nvgLineCap(vg, NVG_ROUND);
            nvgStroke(vg);
            nvgRestore(vg);

            draw_device_glyph(vg, devs[i].kind, cx, cy, dark);

            if (devs[i].charging) {
                // Tiny lightning bolt at top of ring
                nvgBeginPath(vg);
                nvgMoveTo(vg, cx + 1.5f, cy - ring_r - 5.0f);
                nvgLineTo(vg, cx - 2.5f, cy - ring_r + 1.0f);
                nvgLineTo(vg, cx + 0.5f, cy - ring_r + 1.0f);
                nvgLineTo(vg, cx - 1.5f, cy - ring_r + 6.0f);
                nvgLineTo(vg, cx + 3.0f, cy - ring_r - 0.5f);
                nvgLineTo(vg, cx + 0.2f, cy - ring_r - 0.5f);
                nvgClosePath(vg);
                nvgFillColor(vg, nvgRGBAf(0.25f, 0.92f, 0.50f, 1.0f));
                nvgFill(vg);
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
    (void)wh;
    time_t now = time(NULL);
    struct tm tmv;
    localtime_r(&now, &tmv);

    static const char *MONTHS[] = {
        "JANUARY", "FEBRUARY", "MARCH", "APRIL", "MAY", "JUNE",
        "JULY", "AUGUST", "SEPTEMBER", "OCTOBER", "NOVEMBER", "DECEMBER"
    };
    draw_text_nvg(vg, MONTHS[tmv.tm_mon % 12], 11.5f, true,
                  1.0f, dark ? 0.36f : 0.96f, dark ? 0.34f : 0.96f, 0.96f,
                  16.0f, 14.0f, (float)ww - 32.0f, W_ALIGN_LEFT, 1, !dark);

    static const char *DOW[] = { "S", "M", "T", "W", "T", "F", "S" };
    float gx = 14.0f;
    float cw = ((float)ww - 28.0f) / 7.0f;
    for (int c = 0; c < 7; c++) {
        draw_text_nvg(vg, DOW[c], 9.5f, true, 1.0f, 1.0f, 1.0f, 0.65f,
                      gx + (float)c * cw, 34.0f, cw, W_ALIGN_CENTER, 1, false);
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

    float gy = 52.0f;
    float rh = 19.0f;
    for (int d = 1; d <= dim; d++) {
        int slot = start_wd + (d - 1);
        int col = slot % 7;
        int row = slot / 7;
        float dx = gx + (float)col * cw;
        float dy = gy + (float)row * rh;
        bool today = (d == tmv.tm_mday);

        if (today) {
            nvgBeginPath(vg);
            nvgCircle(vg, dx + cw * 0.5f, dy + 6.5f, 9.0f);
            if (dark) nvgFillColor(vg, nvgRGBAf(1.0f, 0.27f, 0.23f, 0.96f));
            else nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.95f));
            nvgFill(vg);
        }

        char ds[16];
        snprintf(ds, sizeof(ds), "%d", d);
        if (today && !dark) {
            draw_text_nvg(vg, ds, 10.5f, true, 0.15f, 0.15f, 0.20f, 0.98f,
                          dx, dy, cw, W_ALIGN_CENTER, 1, false);
        } else {
            draw_text_nvg(vg, ds, 10.5f, today, 1.0f, 1.0f, 1.0f, today ? 1.0f : 0.92f,
                          dx, dy, cw, W_ALIGN_CENTER, 1, !today);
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
    NVGcolor sec_col = nvgRGBAf(1.0f, 0.55f, 0.08f, 0.98f);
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
    // Header bar with yellow Notes accent
    nvgBeginPath(vg);
    nvgRoundedRect(vg, 14.0f, 14.0f, 18.0f, 18.0f, 5.0f);
    nvgFillColor(vg, nvgRGBAf(1.0f, 0.80f, 0.12f, 0.95f));
    nvgFill(vg);

    draw_text_nvg(vg, "Quick Notes", 13.0f, true, 1.0f, 1.0f, 1.0f, 0.96f,
                  38.0f, 14.0f, (float)ww - 130.0f, W_ALIGN_LEFT, 1, true);

    // "Save .txt" pill button in top-right
    time_t now = time(NULL);
    bool show_saved = (now <= w->notes_saved_until);
    float bx = (float)ww - 84.0f, by = 11.0f, bw = 70.0f, bh = 22.0f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, bx, by, bw, bh, 11.0f);
    if (show_saved) nvgFillColor(vg, nvgRGBAf(0.20f, 0.78f, 0.42f, 0.85f));
    else nvgFillColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.18f : 0.30f));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.24f : 0.55f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    draw_text_nvg(vg, show_saved ? "Saved!" : "Save .txt", 10.5f, true,
                  1.0f, 1.0f, 1.0f, 0.96f, bx, by + 4.0f, bw, W_ALIGN_CENTER, 1, false);

    // Subtle divider
    nvgBeginPath(vg);
    nvgMoveTo(vg, 14.0f, 40.0f);
    nvgLineTo(vg, (float)ww - 14.0f, 40.0f);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, dark ? 0.12f : 0.24f));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);

    char display[2060];
    if (w->notes_focused) {
        snprintf(display, sizeof(display), "%s|", w->notes_text);
    } else {
        snprintf(display, sizeof(display), "%s", w->notes_text);
    }
    draw_text_nvg(vg, display, 12.0f, false, 1.0f, 1.0f, 1.0f, 0.94f,
                  16.0f, 48.0f, (float)ww - 32.0f, W_ALIGN_LEFT, (wh - 60) / 17, true);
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
    draw_widget_glass_bg(vg, sl->width, sl->height, dark, hovered, focused, &cfg->glass_widgets);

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
