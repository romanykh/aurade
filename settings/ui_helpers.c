#include "settings.h"
#include <sys/wait.h>

bool run_cmd_capture(const char *cmd, char *out, size_t size) {
    if (!out || size < 2) return false;
    out[0] = '\0';
    FILE *fp = popen(cmd, "r");
    if (!fp) return false;
    size_t n = fread(out, 1, size - 1, fp);
    out[n] = '\0';
    int status = pclose(fp);
    if (status != 0 || n == 0) return false;
    while (n > 0 && (out[n - 1] == '\n' || out[n - 1] == '\r' ||
                     out[n - 1] == ' ' || out[n - 1] == '\t')) {
        out[--n] = '\0';
    }
    return true;
}

void run_cmd_async(const char *cmd) {
    if (!cmd || !*cmd) return;
    if (fork() == 0) {
        setsid();
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
}

static void trim_copy_output(const char *src, char *dst, size_t dst_sz) {
    if (!dst || dst_sz == 0) return;
    dst[0] = '\0';
    if (!src) return;
    snprintf(dst, dst_sz, "%s", src);
    size_t n = strlen(dst);
    while (n > 0 && (dst[n - 1] == '\n' || dst[n - 1] == '\r' ||
                     dst[n - 1] == ' ' || dst[n - 1] == '\t')) {
        dst[--n] = '\0';
    }
}

bool run_argv_capture(const char *const *argv, char *out, size_t out_sz, char *err, size_t err_sz) {
    if (out && out_sz > 0) out[0] = '\0';
    if (err && err_sz > 0) err[0] = '\0';
    if (!argv || !argv[0]) return false;

    gchar *stdout_buf = NULL;
    gchar *stderr_buf = NULL;
    gint exit_status = 0;
    GError *gerr = NULL;

    gboolean spawned = g_spawn_sync(
        NULL, (gchar **)argv, NULL, G_SPAWN_SEARCH_PATH,
        NULL, NULL, &stdout_buf, &stderr_buf, &exit_status, &gerr);

    if (out && out_sz > 0) trim_copy_output(stdout_buf, out, out_sz);
    if (err && err_sz > 0) {
        if (stderr_buf && *stderr_buf) trim_copy_output(stderr_buf, err, err_sz);
        else if (gerr && gerr->message) trim_copy_output(gerr->message, err, err_sz);
    }

    bool ok = (spawned == TRUE) && WIFEXITED(exit_status) && (WEXITSTATUS(exit_status) == 0);
    g_free(stdout_buf);
    g_free(stderr_buf);
    if (gerr) g_error_free(gerr);
    return ok;
}

#include <gio/gio.h>

static GSettings *get_settings_if_exists(const char *schema_id) {
    GSettingsSchemaSource *source = g_settings_schema_source_get_default();
    if (!source) return NULL;
    GSettingsSchema *schema = g_settings_schema_source_lookup(source, schema_id, TRUE);
    if (!schema) return NULL;
    g_settings_schema_unref(schema);
    return g_settings_new(schema_id);
}

bool gsettings_get_bool(const char *schema, const char *key, bool def) {
    GSettings *st = get_settings_if_exists(schema);
    if (!st) return def;
    gboolean val = g_settings_get_boolean(st, key);
    g_object_unref(st);
    return val;
}

void gsettings_set_bool(const char *schema, const char *key, bool val) {
    GSettings *st = get_settings_if_exists(schema);
    if (!st) return;
    g_settings_set_boolean(st, key, val);
    g_object_unref(st);
}

int gsettings_get_int(const char *schema, const char *key, int def) {
    GSettings *st = get_settings_if_exists(schema);
    if (!st) return def;
    GVariant *v = g_settings_get_value(st, key);
    int val = def;
    if (v) {
        if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) val = g_variant_get_int32(v);
        else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) val = (int)g_variant_get_uint32(v);
        else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT64)) val = (int)g_variant_get_int64(v);
        else if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE)) val = (int)g_variant_get_double(v);
        g_variant_unref(v);
    }
    g_object_unref(st);
    return val;
}

void gsettings_set_int(const char *schema, const char *key, int val) {
    GSettings *st = get_settings_if_exists(schema);
    if (!st) return;
    GVariant *v = g_settings_get_value(st, key);
    if (v) {
        if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) {
            g_settings_set_uint(st, key, (guint)val);
        } else {
            g_settings_set_int(st, key, val);
        }
        g_variant_unref(v);
    } else {
        g_settings_set_int(st, key, val);
    }
    g_object_unref(st);
}

double gsettings_get_double(const char *schema, const char *key, double def) {
    GSettings *st = get_settings_if_exists(schema);
    if (!st) return def;
    GVariant *v = g_settings_get_value(st, key);
    double val = def;
    if (v) {
        if (g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE)) val = g_variant_get_double(v);
        else if (g_variant_is_of_type(v, G_VARIANT_TYPE_INT32)) val = (double)g_variant_get_int32(v);
        else if (g_variant_is_of_type(v, G_VARIANT_TYPE_UINT32)) val = (double)g_variant_get_uint32(v);
        g_variant_unref(v);
    }
    g_object_unref(st);
    return val;
}

void gsettings_set_double(const char *schema, const char *key, double val) {
    GSettings *st = get_settings_if_exists(schema);
    if (!st) return;
    g_settings_set_double(st, key, val);
    g_object_unref(st);
}

char *gsettings_get_string(const char *schema, const char *key, const char *def) {
    GSettings *st = get_settings_if_exists(schema);
    if (!st) return g_strdup(def ? def : "");
    char *val = g_settings_get_string(st, key);
    g_object_unref(st);
    return val ? val : g_strdup(def ? def : "");
}

void gsettings_set_string(const char *schema, const char *key, const char *val) {
    GSettings *st = get_settings_if_exists(schema);
    if (!st) return;
    g_settings_set_string(st, key, val ? val : "");
    g_object_unref(st);
}

GtkWidget *ui_make_badge(const char *icon_name, const char *color_class, const char *size_class) {
    GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(badge, size_class ? size_class : "sidebar-badge");
    if (color_class) gtk_widget_add_css_class(badge, color_class);
    gtk_widget_set_halign(badge, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(badge, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(badge, FALSE);
    gtk_widget_set_vexpand(badge, FALSE);

    GtkWidget *icon = gtk_image_new_from_icon_name(icon_name);
    gtk_widget_set_halign(icon, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(icon, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(badge), icon);
    return badge;
}

GtkWidget *ui_page_container(const char *title, const char *lead) {
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_set_margin_start(box, 16);
    gtk_widget_set_margin_end(box, 16);
    gtk_widget_set_margin_top(box, 16);
    gtk_widget_set_margin_bottom(box, 16);

    GtkWidget *h = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(h), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(h), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(h), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(h, "headline");
    gtk_box_append(GTK_BOX(box), h);

    if (lead) {
        GtkWidget *l = gtk_label_new(lead);
        gtk_label_set_xalign(GTK_LABEL(l), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(l), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(l), PANGO_WRAP_WORD_CHAR);
        gtk_widget_add_css_class(l, "lead");
        gtk_box_append(GTK_BOX(box), l);
    }
    return box;
}

GtkWidget *ui_card(GtkWidget *parent, const char *section_title) {
    if (section_title) {
        GtkWidget *lbl = gtk_label_new(section_title);
        gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(lbl), PANGO_WRAP_WORD_CHAR);
        gtk_widget_add_css_class(lbl, "section");
        gtk_box_append(GTK_BOX(parent), lbl);
    }
    GtkWidget *card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_widget_add_css_class(card, "card");
    gtk_box_append(GTK_BOX(parent), card);
    return card;
}

GtkWidget *ui_add_row(GtkWidget *card, const char *title, const char *subtitle,
                      GtkWidget *control, const char *icon_name, const char *badge_class) {
    if (gtk_widget_get_first_child(card) != NULL) {
        GtkWidget *sep = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
        gtk_widget_add_css_class(sep, "mac-sep");
        gtk_box_append(GTK_BOX(card), sep);
    }

    GtkWidget *row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_add_css_class(row, "row");

    if (icon_name) {
        GtkWidget *badge = ui_make_badge(icon_name, badge_class ? badge_class : "badge-wifi", "row-badge");
        gtk_box_append(GTK_BOX(row), badge);
    }

    GtkWidget *label_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_valign(label_box, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(label_box, TRUE);

    GtkWidget *t = gtk_label_new(title);
    gtk_label_set_xalign(GTK_LABEL(t), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(t), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(t), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(t, "title");
    gtk_box_append(GTK_BOX(label_box), t);

    if (subtitle) {
        GtkWidget *s = gtk_label_new(subtitle);
        gtk_label_set_xalign(GTK_LABEL(s), 0.0f);
        gtk_label_set_wrap(GTK_LABEL(s), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(s), PANGO_WRAP_WORD_CHAR);
        gtk_widget_add_css_class(s, "subtitle");
        gtk_box_append(GTK_BOX(label_box), s);
    }
    gtk_box_append(GTK_BOX(row), label_box);

    if (control) {
        gtk_widget_set_valign(control, GTK_ALIGN_CENTER);
        gtk_box_append(GTK_BOX(row), control);
    }

    gtk_box_append(GTK_BOX(card), row);
    return row;
}

typedef struct {
    void (*cb)(bool, gpointer);
    gpointer data;
} switch_closure_t;

static void free_closure(gpointer data, GClosure *closure) {
    (void)closure;
    g_free(data);
}

bool g_ui_syncing = false;

static void on_switch_notify(GObject *obj, GParamSpec *pspec, gpointer user_data) {
    (void)pspec;
    if (g_ui_syncing) return;
    switch_closure_t *cl = user_data;
    gboolean active = gtk_switch_get_active(GTK_SWITCH(obj));
    if (cl && cl->cb) {
        cl->cb(active, cl->data);
    }
    settings_schedule_save();
}

GtkWidget *ui_switch(bool initial, void (*callback)(bool active, gpointer user_data), gpointer user_data) {
    GtkWidget *sw = gtk_switch_new();
    gtk_switch_set_active(GTK_SWITCH(sw), initial);
    if (callback) {
        switch_closure_t *cl = g_new0(switch_closure_t, 1);
        cl->cb = callback;
        cl->data = user_data;
        g_signal_connect_data(sw, "notify::active", G_CALLBACK(on_switch_notify), cl, free_closure, 0);
    }
    return sw;
}

typedef struct {
    GtkWidget *scale;
    void (*cb)(double, gpointer);
    gpointer data;
    double min;
    double max;
    double step;
    double start_x;
    bool dragging;
    bool dirty;
} scale_closure_t;

static void scale_apply_x(scale_closure_t *cl, double x) {
    if (!cl || !cl->scale) return;
    GdkRectangle r = {0, 0, 0, 0};
    gtk_range_get_range_rect(GTK_RANGE(cl->scale), &r);
    double pad = 8.0;
    double usable = (double)r.width - 2.0 * pad;
    if (usable < 10.0) {
        r.x = 0;
        usable = (double)gtk_widget_get_width(cl->scale) - 54.0;
        if (usable < 10.0) usable = 10.0;
    }
    double frac = (x - ((double)r.x + pad)) / usable;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;

    double val = cl->min + frac * (cl->max - cl->min);
    if (cl->step > 0.0) {
        val = cl->min + round((val - cl->min) / cl->step) * cl->step;
        if (val < cl->min) val = cl->min;
        if (val > cl->max) val = cl->max;
    }
    cl->dirty = true;
    gtk_range_set_value(GTK_RANGE(cl->scale), val);
}

static void on_scale_drag_begin(GtkGestureDrag *gesture, double start_x, double start_y, gpointer user_data) {
    (void)start_y;
    scale_closure_t *cl = user_data;
    if (!cl) return;
    cl->dragging = true;
    cl->dirty = false;
    cl->start_x = start_x;
    gtk_gesture_set_state(GTK_GESTURE(gesture), GTK_EVENT_SEQUENCE_CLAIMED);
    scale_apply_x(cl, start_x);
}

static void on_scale_drag_update(GtkGestureDrag *gesture, double offset_x, double offset_y, gpointer user_data) {
    (void)gesture; (void)offset_y;
    scale_closure_t *cl = user_data;
    if (!cl || !cl->dragging) return;
    scale_apply_x(cl, cl->start_x + offset_x);
}

static void scale_commit_drag(scale_closure_t *cl) {
    if (!cl || !cl->dragging) return;
    cl->dragging = false;
    if (!cl->dirty || g_ui_syncing) return;
    cl->dirty = false;
    double val = gtk_range_get_value(GTK_RANGE(cl->scale));
    if (cl->cb) {
        cl->cb(val, cl->data);
    }
    settings_save_now();
}

static void on_scale_drag_end(GtkGestureDrag *gesture, double offset_x, double offset_y, gpointer user_data) {
    (void)gesture; (void)offset_y;
    scale_closure_t *cl = user_data;
    if (!cl || !cl->dragging) return;
    scale_apply_x(cl, cl->start_x + offset_x);
    scale_commit_drag(cl);
}

static void on_scale_drag_cancel(GtkGesture *gesture, GdkEventSequence *seq, gpointer user_data) {
    (void)gesture; (void)seq;
    scale_commit_drag((scale_closure_t *)user_data);
}

static void on_scale_value_changed(GtkRange *range, gpointer user_data) {
    if (g_ui_syncing) return;
    scale_closure_t *cl = user_data;
    if (cl && cl->dragging) return;
    double val = gtk_range_get_value(range);
    if (cl && cl->cb) {
        cl->cb(val, cl->data);
    }
    settings_schedule_save();
}

GtkWidget *ui_scale(double val, double min, double max, double step, int digits,
                    void (*callback)(double value, gpointer user_data), gpointer user_data) {
    GtkWidget *sc = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, min, max, step);
    gtk_scale_set_digits(GTK_SCALE(sc), digits);
    gtk_scale_set_draw_value(GTK_SCALE(sc), TRUE);
    gtk_scale_set_value_pos(GTK_SCALE(sc), GTK_POS_RIGHT);
    gtk_widget_set_size_request(sc, 165, -1);
    gtk_range_set_value(GTK_RANGE(sc), val);

    scale_closure_t *cl = g_new0(scale_closure_t, 1);
    cl->scale = sc;
    cl->cb = callback;
    cl->data = user_data;
    cl->min = min;
    cl->max = max;
    cl->step = step;

    GtkGesture *drag = gtk_gesture_drag_new();
    gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(drag), 1);
    gtk_event_controller_set_propagation_phase(GTK_EVENT_CONTROLLER(drag), GTK_PHASE_CAPTURE);
    g_signal_connect(drag, "drag-begin", G_CALLBACK(on_scale_drag_begin), cl);
    g_signal_connect(drag, "drag-update", G_CALLBACK(on_scale_drag_update), cl);
    g_signal_connect(drag, "drag-end", G_CALLBACK(on_scale_drag_end), cl);
    g_signal_connect(drag, "cancel", G_CALLBACK(on_scale_drag_cancel), cl);
    gtk_widget_add_controller(sc, GTK_EVENT_CONTROLLER(drag));

    g_signal_connect_data(sc, "value-changed", G_CALLBACK(on_scale_value_changed), cl, free_closure, 0);
    return sc;
}

typedef struct {
    void (*cb)(int, gpointer);
    gpointer data;
} dropdown_closure_t;

static void on_dropdown_notify(GObject *obj, GParamSpec *pspec, gpointer user_data) {
    (void)pspec;
    if (g_ui_syncing) return;
    dropdown_closure_t *cl = user_data;
    guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(obj));
    if (cl && cl->cb) {
        cl->cb((int)idx, cl->data);
    }
    settings_schedule_save();
}

GtkWidget *ui_dropdown(const char *const *labels, int count, int selected,
                       void (*callback)(int selected_idx, gpointer user_data), gpointer user_data) {
    (void)count;
    GtkWidget *dd = gtk_drop_down_new_from_strings(labels);
    if (selected >= 0) {
        gtk_drop_down_set_selected(GTK_DROP_DOWN(dd), selected);
    }
    if (callback) {
        dropdown_closure_t *cl = g_new0(dropdown_closure_t, 1);
        cl->cb = callback;
        cl->data = user_data;
        g_signal_connect_data(dd, "notify::selected", G_CALLBACK(on_dropdown_notify), cl, free_closure, 0);
    }
    return dd;
}

typedef struct {
    void (*cb)(const char *, gpointer);
    gpointer data;
} entry_closure_t;

static void on_entry_changed(GtkEditable *editable, gpointer user_data) {
    entry_closure_t *cl = user_data;
    const char *text = gtk_editable_get_text(editable);
    if (cl && cl->cb) {
        cl->cb(text, cl->data);
    }
    settings_schedule_save();
}

GtkWidget *ui_entry(const char *text, const char *placeholder,
                    void (*callback)(const char *text, gpointer user_data), gpointer user_data) {
    GtkWidget *entry = gtk_entry_new();
    if (text) gtk_editable_set_text(GTK_EDITABLE(entry), text);
    if (placeholder) gtk_entry_set_placeholder_text(GTK_ENTRY(entry), placeholder);
    gtk_widget_set_size_request(entry, 100, -1);

    if (callback) {
        entry_closure_t *cl = g_new0(entry_closure_t, 1);
        cl->cb = callback;
        cl->data = user_data;
        g_signal_connect_data(entry, "changed", G_CALLBACK(on_entry_changed), cl, free_closure, 0);
    }
    return entry;
}
