/*
 * Aura Player — Lightweight GTK4 Audio & Video Player for AuraDE
 * Supports MP4, MP3, M4A, WebM, FLAC, WAV, OGG, OPUS, MKV, MOV via GTK4/GStreamer.
 * Includes playlist, folder scan, drag-and-drop, keyboard shortcuts, Monet theme,
 * and MPRIS2 D-Bus integration for AuraDE's Dynamic Bar.
 */

#include <ctype.h>
#include <dirent.h>
#include <gtk/gtk.h>
#include <math.h>
#include <pwd.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    char *path;
    char *title;
    char *ext;
} track_t;

typedef struct {
    GtkApplication *app;
    GtkWidget *win;
    GtkWidget *stage_stack;
    GtkWidget *video_pic;
    GtkWidget *audio_title;
    GtkWidget *audio_sub;
    GtkWidget *audio_badge;
    GtkWidget *playlist_box;
    GtkWidget *playlist_revealer;
    GtkWidget *btn_play;
    GtkWidget *btn_mute;
    GtkWidget *btn_repeat;
    GtkWidget *btn_shuffle;
    GtkWidget *lbl_elapsed;
    GtkWidget *lbl_duration;
    GtkWidget *seek_scale;
    GtkWidget *vol_scale;
    GtkCssProvider *css_provider;

    GtkMediaFile *media;
    GPtrArray *tracks; /* track_t* */
    int current_idx;
    bool updating_seek;
    bool repeat_one;
    bool shuffle;
    bool muted;
    double saved_vol;

    bool dark_mode;
    char accent_color[32];

    /* MPRIS2 D-Bus */
    GDBusConnection *dbus;
    guint mpris_name_id;
    guint mpris_reg_id_root;
    guint mpris_reg_id_player;
} player_t;

static player_t g_pl;

/* ------------------------------------------------------------------------- */
/* Helpers                                                                   */
/* ------------------------------------------------------------------------- */

static bool is_audio_ext(const char *ext) {
    if (!ext || !*ext) return false;
    static const char *EXTS[] = { "mp3", "m4a", "flac", "wav", "ogg", "opus", "aac", NULL };
    for (int i = 0; EXTS[i]; i++) {
        if (strcasecmp(ext, EXTS[i]) == 0) return true;
    }
    return false;
}

static bool is_video_ext(const char *ext) {
    if (!ext || !*ext) return false;
    static const char *EXTS[] = { "mp4", "webm", "mkv", "mov", "avi", "m4v", NULL };
    for (int i = 0; EXTS[i]; i++) {
        if (strcasecmp(ext, EXTS[i]) == 0) return true;
    }
    return false;
}

static bool is_media_ext(const char *ext) {
    return is_audio_ext(ext) || is_video_ext(ext);
}

static void format_time_us(gint64 us, char *buf, size_t cap) {
    if (us < 0) us = 0;
    long long sec = us / G_USEC_PER_SEC;
    long long h = sec / 3600;
    long long m = (sec % 3600) / 60;
    long long s = sec % 60;
    if (h > 0) snprintf(buf, cap, "%lld:%02lld:%02lld", h, m, s);
    else snprintf(buf, cap, "%lld:%02lld", m, s);
}

static void track_free(gpointer p) {
    track_t *t = p;
    if (!t) return;
    g_free(t->path);
    g_free(t->title);
    g_free(t->ext);
    g_free(t);
}

static track_t *track_new_from_path(const char *path) {
    track_t *t = g_new0(track_t, 1);
    t->path = g_strdup(path);
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    const char *dot = strrchr(base, '.');
    if (dot && dot > base) {
        t->title = g_strndup(base, (gsize)(dot - base));
        t->ext = g_ascii_strup(dot + 1, -1);
    } else {
        t->title = g_strdup(base);
        t->ext = g_strdup("MEDIA");
    }
    return t;
}

static void play_index(int idx);
static void toggle_play_pause(void);
static void play_next(void);
static void play_prev(void);
static void mpris_emit_props(void);

/* ------------------------------------------------------------------------- */
/* MPRIS2 D-Bus (for AuraDE Dynamic Bar integration)                         */
/* ------------------------------------------------------------------------- */

static const char *MPRIS_INTROSPECT_XML =
    "<node>"
    "  <interface name='org.mpris.MediaPlayer2'>"
    "    <method name='Raise'/>"
    "    <method name='Quit'/>"
    "    <property name='CanQuit' type='b' access='read'/>"
    "    <property name='CanRaise' type='b' access='read'/>"
    "    <property name='Identity' type='s' access='read'/>"
    "  </interface>"
    "  <interface name='org.mpris.MediaPlayer2.Player'>"
    "    <method name='Next'/>"
    "    <method name='Previous'/>"
    "    <method name='Pause'/>"
    "    <method name='PlayPause'/>"
    "    <method name='Stop'/>"
    "    <method name='Play'/>"
    "    <property name='PlaybackStatus' type='s' access='read'/>"
    "    <property name='Metadata' type='a{sv}' access='read'/>"
    "    <property name='Position' type='x' access='read'/>"
    "    <property name='CanGoNext' type='b' access='read'/>"
    "    <property name='CanGoPrevious' type='b' access='read'/>"
    "    <property name='CanPlay' type='b' access='read'/>"
    "    <property name='CanPause' type='b' access='read'/>"
    "    <property name='CanControl' type='b' access='read'/>"
    "  </interface>"
    "</node>";

static GVariant *build_mpris_metadata(void) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    if (g_pl.current_idx >= 0 && g_pl.current_idx < (int)g_pl.tracks->len) {
        track_t *t = g_ptr_array_index(g_pl.tracks, g_pl.current_idx);
        char tid[64];
        snprintf(tid, sizeof(tid), "/org/aurade/player/track/%d", g_pl.current_idx);
        g_variant_builder_add(&b, "{sv}", "mpris:trackid", g_variant_new_object_path(tid));
        g_variant_builder_add(&b, "{sv}", "xesam:title", g_variant_new_string(t->title));
        const char *artists[2] = { t->ext, NULL };
        g_variant_builder_add(&b, "{sv}", "xesam:artist", g_variant_new_strv(artists, 1));
        if (g_pl.media) {
            gint64 dur = gtk_media_stream_get_duration(GTK_MEDIA_STREAM(g_pl.media));
            if (dur > 0) g_variant_builder_add(&b, "{sv}", "mpris:length", g_variant_new_int64(dur));
        }
    }
    return g_variant_builder_end(&b);
}

static const char *mpris_playback_status(void) {
    if (!g_pl.media || g_pl.current_idx < 0) return "Stopped";
    return gtk_media_stream_get_playing(GTK_MEDIA_STREAM(g_pl.media)) ? "Playing" : "Paused";
}

static void mpris_emit_props(void) {
    if (!g_pl.dbus) return;
    GVariantBuilder changed;
    g_variant_builder_init(&changed, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&changed, "{sv}", "PlaybackStatus", g_variant_new_string(mpris_playback_status()));
    g_variant_builder_add(&changed, "{sv}", "Metadata", build_mpris_metadata());
    g_dbus_connection_emit_signal(
        g_pl.dbus, NULL, "/org/mpris/MediaPlayer2",
        "org.freedesktop.DBus.Properties", "PropertiesChanged",
        g_variant_new("(sa{sv}as)", "org.mpris.MediaPlayer2.Player", &changed, NULL), NULL);
}

static void mpris_handle_method(GDBusConnection *c, const gchar *sender, const gchar *obj_path,
                                const gchar *iface, const gchar *method, GVariant *params,
                                GDBusMethodInvocation *inv, gpointer data) {
    (void)c; (void)sender; (void)obj_path; (void)iface; (void)params; (void)data;
    if (strcmp(method, "Raise") == 0 && g_pl.win) gtk_window_present(GTK_WINDOW(g_pl.win));
    else if (strcmp(method, "Quit") == 0 && g_pl.win) gtk_window_close(GTK_WINDOW(g_pl.win));
    else if (strcmp(method, "PlayPause") == 0) toggle_play_pause();
    else if (strcmp(method, "Play") == 0 && g_pl.media) gtk_media_stream_set_playing(GTK_MEDIA_STREAM(g_pl.media), TRUE);
    else if (strcmp(method, "Pause") == 0 && g_pl.media) gtk_media_stream_set_playing(GTK_MEDIA_STREAM(g_pl.media), FALSE);
    else if (strcmp(method, "Stop") == 0 && g_pl.media) {
        gtk_media_stream_set_playing(GTK_MEDIA_STREAM(g_pl.media), FALSE);
        gtk_media_stream_seek(GTK_MEDIA_STREAM(g_pl.media), 0);
    } else if (strcmp(method, "Next") == 0) play_next();
    else if (strcmp(method, "Previous") == 0) play_prev();
    g_dbus_method_invocation_return_value(inv, NULL);
}

static GVariant *mpris_get_prop(GDBusConnection *c, const gchar *sender, const gchar *obj_path,
                                const gchar *iface, const gchar *prop, GError **err, gpointer data) {
    (void)c; (void)sender; (void)obj_path; (void)iface; (void)err; (void)data;
    if (strcmp(prop, "Identity") == 0) return g_variant_new_string("Aura Player");
    if (strcmp(prop, "CanQuit") == 0 || strcmp(prop, "CanRaise") == 0 ||
        strcmp(prop, "CanPlay") == 0 || strcmp(prop, "CanPause") == 0 ||
        strcmp(prop, "CanGoNext") == 0 || strcmp(prop, "CanGoPrevious") == 0 ||
        strcmp(prop, "CanControl") == 0) return g_variant_new_boolean(TRUE);
    if (strcmp(prop, "PlaybackStatus") == 0) return g_variant_new_string(mpris_playback_status());
    if (strcmp(prop, "Metadata") == 0) return build_mpris_metadata();
    if (strcmp(prop, "Position") == 0) {
        gint64 pos = g_pl.media ? gtk_media_stream_get_timestamp(GTK_MEDIA_STREAM(g_pl.media)) : 0;
        return g_variant_new_int64(pos);
    }
    return NULL;
}

static void on_mpris_bus_acquired(GDBusConnection *conn, const gchar *name, gpointer data) {
    (void)name; (void)data;
    g_pl.dbus = conn;
    static const GDBusInterfaceVTable vt = { mpris_handle_method, mpris_get_prop, NULL, {0} };
    GDBusNodeInfo *info = g_dbus_node_info_new_for_xml(MPRIS_INTROSPECT_XML, NULL);
    if (!info) return;
    g_pl.mpris_reg_id_root = g_dbus_connection_register_object(
        conn, "/org/mpris/MediaPlayer2", info->interfaces[0], &vt, NULL, NULL, NULL);
    g_pl.mpris_reg_id_player = g_dbus_connection_register_object(
        conn, "/org/mpris/MediaPlayer2", info->interfaces[1], &vt, NULL, NULL, NULL);
    g_dbus_node_info_unref(info);
}

/* ------------------------------------------------------------------------- */
/* Theme & CSS                                                               */
/* ------------------------------------------------------------------------- */

static void load_aurade_theme(void) {
    g_pl.dark_mode = true;
    snprintf(g_pl.accent_color, sizeof(g_pl.accent_color), "#007AFF");
    const char *home = getenv("HOME");
    if (!home || !*home) {
        struct passwd *pw = getpwuid(getuid());
        home = pw ? pw->pw_dir : "/tmp";
    }
    char path[512];
    snprintf(path, sizeof(path), "%s/.config/aurade/aurade.conf", home);
    FILE *fp = fopen(path, "r");
    if (!fp) return;
    char line[256];
    while (fgets(line, sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\0' || *p == '\n') continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';
        char *k = p;
        char *kend = eq - 1;
        while (kend >= k && (*kend == ' ' || *kend == '\t')) *kend-- = '\0';
        char *v = eq + 1;
        while (*v == ' ' || *v == '\t') v++;
        v[strcspn(v, "\r\n")] = '\0';
        if (strcmp(k, "theme.dark_mode") == 0)
            g_pl.dark_mode = (strcmp(v, "true") == 0 || strcmp(v, "1") == 0);
        else if (strcmp(k, "theme.accent_color") == 0 && v[0] == '#')
            snprintf(g_pl.accent_color, sizeof(g_pl.accent_color), "%s", v);
    }
    fclose(fp);
}

static void apply_css(void) {
    load_aurade_theme();
    const char *acc = g_pl.accent_color;
    bool d = g_pl.dark_mode;
    char *css = g_strdup_printf(
        "* { font-family: 'Open Sans', sans-serif; }\n"
        "window, window.csd, window.background { background-color: %s; color: %s; }\n"
        "headerbar { background-color: %s; border-bottom: 1px solid %s; min-height: 40px; padding: 0 12px; }\n"
        "headerbar > windowhandle > box { padding: 0; margin: 0; }\n"
        "headerbar windowcontrols { padding: 0; margin: 0; border-spacing: 8px; }\n"
        ".hdr-title { font-size: 14px; font-weight: 700; color: %s; }\n"
        ".stage { background-color: #0b0c10; border-radius: 14px; margin: 12px; }\n"
        ".art-box { min-width: 156px; min-height: 156px; border-radius: 22px;\n"
        "  background: linear-gradient(145deg, %s, shade(%s, 0.58));\n"
        "  box-shadow: 0 12px 32px rgba(0,0,0,0.42); }\n"
        ".art-box image { color: #ffffff; -gtk-icon-size: 64px; }\n"
        ".track-title { font-size: 20px; font-weight: 700; color: #f5f5f7; }\n"
        ".track-sub { font-size: 13px; color: rgba(235,235,245,0.62); }\n"
        ".fmt-badge { background-color: rgba(255,255,255,0.12); color: #f5f5f7; border-radius: 999px;\n"
        "  padding: 3px 10px; font-size: 11px; font-weight: 700; }\n"
        ".controls-bar { background-color: %s; border-top: 1px solid %s; padding: 10px 18px 14px 18px; }\n"
        ".time-lbl { font-size: 11px; font-variant-numeric: tabular-nums; color: %s; min-width: 42px; }\n"
        ".btn-play { background: linear-gradient(180deg, shade(%s, 1.12), %s); color: #ffffff;\n"
        "  border-radius: 999px; min-width: 42px; min-height: 42px; padding: 0; border: none;\n"
        "  box-shadow: 0 3px 10px rgba(0,0,0,0.28); }\n"
        ".btn-ctrl { background-color: %s; color: %s; border-radius: 999px; min-width: 34px; min-height: 34px; padding: 0; border: none; }\n"
        ".btn-ctrl:hover { background-color: %s; }\n"
        ".btn-ctrl.active-toggle { background-color: %s; color: #ffffff; }\n"
        ".btn-hdr { background-color: %s; color: %s; border-radius: 8px; min-height: 0; padding: 4px 10px; font-size: 12px; font-weight: 600; border: 1px solid %s; }\n"
        ".playlist-pane { background-color: %s; border-left: 1px solid %s; }\n"
        ".playlist-pane list { background: transparent; padding: 8px; }\n"
        ".playlist-pane row { border-radius: 8px; padding: 7px 10px; margin: 2px 0; }\n"
        ".playlist-pane row:selected { background-color: %s; color: #ffffff; }\n"
        ".playlist-pane row:selected label { color: #ffffff; }\n"
        "scale highlight { background-color: %s; }\n",
        d ? "#181920" : "#f2f3f7", d ? "#f5f5f7" : "#1d1d1f",
        d ? "#20222b" : "#e8e9ef", d ? "rgba(255,255,255,0.08)" : "rgba(0,0,0,0.08)",
        d ? "#f5f5f7" : "#1d1d1f",
        acc, acc,
        d ? "#1e2028" : "#e9eaef", d ? "rgba(255,255,255,0.08)" : "rgba(0,0,0,0.08)",
        d ? "rgba(235,235,245,0.68)" : "rgba(60,60,67,0.72)",
        acc, acc,
        d ? "rgba(255,255,255,0.08)" : "rgba(0,0,0,0.07)", d ? "#f5f5f7" : "#1d1d1f",
        d ? "rgba(255,255,255,0.16)" : "rgba(0,0,0,0.13)",
        acc,
        d ? "rgba(255,255,255,0.08)" : "rgba(0,0,0,0.06)", d ? "#f5f5f7" : "#1d1d1f",
        d ? "rgba(255,255,255,0.12)" : "rgba(0,0,0,0.10)",
        d ? "#1c1e26" : "#eceef3", d ? "rgba(255,255,255,0.08)" : "rgba(0,0,0,0.08)",
        acc, acc);
    g_pl.css_provider = gtk_css_provider_new();
    gtk_css_provider_load_from_string(g_pl.css_provider, css);
    gtk_style_context_add_provider_for_display(
        gdk_display_get_default(), GTK_STYLE_PROVIDER(g_pl.css_provider),
        GTK_STYLE_PROVIDER_PRIORITY_USER + 1);
    g_free(css);
}

/* ------------------------------------------------------------------------- */
/* Playback & Playlist Logic                                                 */
/* ------------------------------------------------------------------------- */

static void update_play_icon(void) {
    bool playing = g_pl.media && gtk_media_stream_get_playing(GTK_MEDIA_STREAM(g_pl.media));
    gtk_button_set_icon_name(GTK_BUTTON(g_pl.btn_play),
                             playing ? "media-playback-pause-symbolic" : "media-playback-start-symbolic");
}

static void on_media_playing_notify(GObject *obj, GParamSpec *ps, gpointer data) {
    (void)obj; (void)ps; (void)data;
    update_play_icon();
    mpris_emit_props();
}

static void on_media_has_video_notify(GObject *obj, GParamSpec *ps, gpointer data) {
    (void)ps; (void)data;
    bool has_v = gtk_media_stream_has_video(GTK_MEDIA_STREAM(obj));
    gtk_stack_set_visible_child_name(GTK_STACK(g_pl.stage_stack), has_v ? "video" : "audio");
}

static void on_media_ended_notify(GObject *obj, GParamSpec *ps, gpointer data) {
    (void)ps; (void)data;
    if (!gtk_media_stream_get_ended(GTK_MEDIA_STREAM(obj))) return;
    if (g_pl.repeat_one) {
        gtk_media_stream_seek(GTK_MEDIA_STREAM(obj), 0);
        gtk_media_stream_set_playing(GTK_MEDIA_STREAM(obj), TRUE);
    } else if (g_pl.tracks->len > 1) {
        play_next();
    } else {
        update_play_icon();
        mpris_emit_props();
    }
}

static void play_index(int idx) {
    if (idx < 0 || idx >= (int)g_pl.tracks->len) return;
    g_pl.current_idx = idx;
    track_t *t = g_ptr_array_index(g_pl.tracks, idx);

    if (g_pl.media) {
        gtk_media_stream_set_playing(GTK_MEDIA_STREAM(g_pl.media), FALSE);
        g_clear_object(&g_pl.media);
    }

    GFile *file = g_file_new_for_path(t->path);
    g_pl.media = GTK_MEDIA_FILE(gtk_media_file_new_for_file(file));
    g_object_unref(file);

    double vol = gtk_range_get_value(GTK_RANGE(g_pl.vol_scale));
    gtk_media_stream_set_volume(GTK_MEDIA_STREAM(g_pl.media), g_pl.muted ? 0.0 : vol);
    gtk_media_stream_set_muted(GTK_MEDIA_STREAM(g_pl.media), g_pl.muted);

    g_signal_connect(g_pl.media, "notify::playing", G_CALLBACK(on_media_playing_notify), NULL);
    g_signal_connect(g_pl.media, "notify::has-video", G_CALLBACK(on_media_has_video_notify), NULL);
    g_signal_connect(g_pl.media, "notify::ended", G_CALLBACK(on_media_ended_notify), NULL);

    gtk_picture_set_paintable(GTK_PICTURE(g_pl.video_pic), GDK_PAINTABLE(g_pl.media));
    gtk_stack_set_visible_child_name(GTK_STACK(g_pl.stage_stack),
        gtk_media_stream_has_video(GTK_MEDIA_STREAM(g_pl.media)) ? "video" : "audio");

    gtk_label_set_text(GTK_LABEL(g_pl.audio_title), t->title);
    gtk_label_set_text(GTK_LABEL(g_pl.audio_sub), t->path);
    gtk_label_set_text(GTK_LABEL(g_pl.audio_badge), t->ext);
    gtk_window_set_title(GTK_WINDOW(g_pl.win), t->title);

    GtkListBoxRow *row = gtk_list_box_get_row_at_index(GTK_LIST_BOX(g_pl.playlist_box), idx);
    if (row) gtk_list_box_select_row(GTK_LIST_BOX(g_pl.playlist_box), row);

    gtk_media_stream_set_playing(GTK_MEDIA_STREAM(g_pl.media), TRUE);
    update_play_icon();
    mpris_emit_props();
}

static void toggle_play_pause(void) {
    if (!g_pl.media) {
        if (g_pl.tracks->len > 0) play_index(0);
        return;
    }
    bool playing = gtk_media_stream_get_playing(GTK_MEDIA_STREAM(g_pl.media));
    gtk_media_stream_set_playing(GTK_MEDIA_STREAM(g_pl.media), !playing);
}

static void play_next(void) {
    if (g_pl.tracks->len == 0) return;
    int next = g_pl.shuffle ? (int)(g_random_int_range(0, (gint32)g_pl.tracks->len))
                            : (g_pl.current_idx + 1) % (int)g_pl.tracks->len;
    play_index(next);
}

static void play_prev(void) {
    if (g_pl.tracks->len == 0) return;
    if (g_pl.media && gtk_media_stream_get_timestamp(GTK_MEDIA_STREAM(g_pl.media)) > 3 * G_USEC_PER_SEC) {
        gtk_media_stream_seek(GTK_MEDIA_STREAM(g_pl.media), 0);
        return;
    }
    int prev = (g_pl.current_idx - 1 + (int)g_pl.tracks->len) % (int)g_pl.tracks->len;
    play_index(prev);
}

static void add_track_path(const char *path, bool autoplay_if_empty) {
    if (!path || !*path) return;
    track_t *t = track_new_from_path(path);
    int idx = (int)g_pl.tracks->len;
    g_ptr_array_add(g_pl.tracks, t);

    GtkWidget *row_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *lbl = gtk_label_new(t->title);
    gtk_label_set_xalign(GTK_LABEL(lbl), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(lbl), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(lbl, TRUE);
    GtkWidget *ext = gtk_label_new(t->ext);
    gtk_widget_add_css_class(ext, "fmt-badge");
    gtk_box_append(GTK_BOX(row_box), lbl);
    gtk_box_append(GTK_BOX(row_box), ext);

    GtkWidget *row = gtk_list_box_row_new();
    g_object_set_data(G_OBJECT(row), "idx", GINT_TO_POINTER(idx));
    gtk_list_box_row_set_child(GTK_LIST_BOX_ROW(row), row_box);
    gtk_list_box_append(GTK_LIST_BOX(g_pl.playlist_box), row);

    if (autoplay_if_empty && g_pl.current_idx < 0) {
        play_index(idx);
    }
}

static void clear_playlist(void) {
    g_ptr_array_set_size(g_pl.tracks, 0);
    g_pl.current_idx = -1;
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(g_pl.playlist_box)) != NULL) {
        gtk_list_box_remove(GTK_LIST_BOX(g_pl.playlist_box), child);
    }
}

static void load_file_with_siblings(const char *file_path) {
    if (!file_path || !*file_path) return;
    const char *base = strrchr(file_path, '/');
    const char *dot = base ? strrchr(base, '.') : strrchr(file_path, '.');
    bool want_video = dot && is_video_ext(dot + 1);
    bool want_audio = dot && is_audio_ext(dot + 1);

    clear_playlist();

    if (!base || (!want_video && !want_audio)) {
        add_track_path(file_path, false);
        play_index(0);
        return;
    }

    char *dir_path = g_path_get_dirname(file_path);
    DIR *d = opendir(dir_path);
    if (!d) {
        g_free(dir_path);
        add_track_path(file_path, false);
        play_index(0);
        return;
    }

    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        const char *edot = strrchr(ent->d_name, '.');
        if (!edot) continue;
        if (want_video && !is_video_ext(edot + 1)) continue;
        if (want_audio && !is_audio_ext(edot + 1)) continue;
        char *full = g_build_filename(dir_path, ent->d_name, NULL);
        g_ptr_array_add(paths, full);
    }
    closedir(d);
    g_free(dir_path);

    g_ptr_array_sort(paths, (GCompareFunc)g_strcmp0);
    int target_idx = 0;
    bool found = false;
    for (guint i = 0; i < paths->len; i++) {
        const char *p = g_ptr_array_index(paths, i);
        if (strcmp(p, file_path) == 0) {
            target_idx = (int)i;
            found = true;
        }
        add_track_path(p, false);
    }
    if (!found) {
        target_idx = (int)g_pl.tracks->len;
        add_track_path(file_path, false);
    }
    g_ptr_array_free(paths, TRUE);
    play_index(target_idx);
}

static void add_folder_path(const char *dir_path) {
    DIR *d = opendir(dir_path);
    if (!d) return;
    GPtrArray *paths = g_ptr_array_new_with_free_func(g_free);
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (ent->d_name[0] == '.') continue;
        const char *dot = strrchr(ent->d_name, '.');
        if (!dot || !is_media_ext(dot + 1)) continue;
        char *full = g_build_filename(dir_path, ent->d_name, NULL);
        g_ptr_array_add(paths, full);
    }
    closedir(d);
    g_ptr_array_sort(paths, (GCompareFunc)g_strcmp0);
    for (guint i = 0; i < paths->len; i++) {
        add_track_path(g_ptr_array_index(paths, i), i == 0);
    }
    g_ptr_array_free(paths, TRUE);
}

/* ------------------------------------------------------------------------- */
/* UI Callbacks                                                              */
/* ------------------------------------------------------------------------- */

static gboolean tick_progress(gpointer data) {
    (void)data;
    if (!g_pl.media) return G_SOURCE_CONTINUE;
    gint64 dur = gtk_media_stream_get_duration(GTK_MEDIA_STREAM(g_pl.media));
    gint64 pos = gtk_media_stream_get_timestamp(GTK_MEDIA_STREAM(g_pl.media));

    char s_pos[32], s_dur[32];
    format_time_us(pos, s_pos, sizeof(s_pos));
    format_time_us(dur, s_dur, sizeof(s_dur));
    gtk_label_set_text(GTK_LABEL(g_pl.lbl_elapsed), s_pos);
    gtk_label_set_text(GTK_LABEL(g_pl.lbl_duration), dur > 0 ? s_dur : "--:--");

    if (dur > 0) {
        g_pl.updating_seek = true;
        gtk_range_set_value(GTK_RANGE(g_pl.seek_scale), (double)pos / (double)dur);
        g_pl.updating_seek = false;
    }
    return G_SOURCE_CONTINUE;
}

static void on_seek_changed(GtkRange *range, gpointer data) {
    (void)data;
    if (g_pl.updating_seek || !g_pl.media) return;
    gint64 dur = gtk_media_stream_get_duration(GTK_MEDIA_STREAM(g_pl.media));
    if (dur > 0) {
        double frac = gtk_range_get_value(range);
        gtk_media_stream_seek(GTK_MEDIA_STREAM(g_pl.media), (gint64)(frac * (double)dur));
    }
}

static void on_vol_changed(GtkRange *range, gpointer data) {
    (void)data;
    double v = gtk_range_get_value(range);
    g_pl.muted = (v <= 0.001);
    if (g_pl.media) {
        gtk_media_stream_set_volume(GTK_MEDIA_STREAM(g_pl.media), v);
        gtk_media_stream_set_muted(GTK_MEDIA_STREAM(g_pl.media), g_pl.muted);
    }
    gtk_button_set_icon_name(GTK_BUTTON(g_pl.btn_mute),
                             g_pl.muted ? "audio-volume-muted-symbolic" : "audio-volume-high-symbolic");
}

static void on_mute_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    if (!g_pl.muted) {
        g_pl.saved_vol = gtk_range_get_value(GTK_RANGE(g_pl.vol_scale));
        if (g_pl.saved_vol < 0.05) g_pl.saved_vol = 0.8;
        gtk_range_set_value(GTK_RANGE(g_pl.vol_scale), 0.0);
    } else {
        gtk_range_set_value(GTK_RANGE(g_pl.vol_scale), g_pl.saved_vol > 0.05 ? g_pl.saved_vol : 0.8);
    }
}

static void on_repeat_clicked(GtkButton *btn, gpointer data) {
    (void)data;
    g_pl.repeat_one = !g_pl.repeat_one;
    if (g_pl.repeat_one) gtk_widget_add_css_class(GTK_WIDGET(btn), "active-toggle");
    else gtk_widget_remove_css_class(GTK_WIDGET(btn), "active-toggle");
}

static void on_shuffle_clicked(GtkButton *btn, gpointer data) {
    (void)data;
    g_pl.shuffle = !g_pl.shuffle;
    if (g_pl.shuffle) gtk_widget_add_css_class(GTK_WIDGET(btn), "active-toggle");
    else gtk_widget_remove_css_class(GTK_WIDGET(btn), "active-toggle");
}

static void on_toggle_playlist_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    bool cur = gtk_revealer_get_reveal_child(GTK_REVEALER(g_pl.playlist_revealer));
    gtk_revealer_set_reveal_child(GTK_REVEALER(g_pl.playlist_revealer), !cur);
}

static void on_playlist_row_activated(GtkListBox *box, GtkListBoxRow *row, gpointer data) {
    (void)box; (void)data;
    if (!row) return;
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(row), "idx"));
    play_index(idx);
}

static void on_open_files_done(GObject *src, GAsyncResult *res, gpointer data) {
    (void)data;
    GListModel *files = gtk_file_dialog_open_multiple_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (files) {
        guint n = g_list_model_get_n_items(files);
        if (n == 1) {
            GFile *f = g_list_model_get_item(files, 0);
            char *p = g_file_get_path(f);
            if (p) { load_file_with_siblings(p); g_free(p); }
            g_object_unref(f);
        } else {
            int first_new = (int)g_pl.tracks->len;
            for (guint i = 0; i < n; i++) {
                GFile *f = g_list_model_get_item(files, i);
                char *p = g_file_get_path(f);
                if (p) { add_track_path(p, false); g_free(p); }
                g_object_unref(f);
            }
            if (n > 0) play_index(first_new);
        }
        g_object_unref(files);
    }
    g_object_unref(src);
}

static void on_open_files_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Open Audio / Video Files");
    GtkFileFilter *flt = gtk_file_filter_new();
    gtk_file_filter_set_name(flt, "Media Files (MP4, MP3, M4A, WebM, FLAC, WAV)");
    static const char *PATS[] = { "*.mp4", "*.mp3", "*.m4a", "*.webm", "*.flac", "*.wav", "*.ogg", "*.opus", "*.mkv", "*.mov", NULL };
    for (int i = 0; PATS[i]; i++) gtk_file_filter_add_pattern(flt, PATS[i]);
    GListStore *filters = g_list_store_new(GTK_TYPE_FILE_FILTER);
    g_list_store_append(filters, flt);
    gtk_file_dialog_set_filters(dlg, G_LIST_MODEL(filters));
    g_object_unref(flt);
    g_object_unref(filters);
    gtk_file_dialog_open_multiple(dlg, GTK_WINDOW(g_pl.win), NULL, on_open_files_done, NULL);
}

static void on_open_folder_done(GObject *src, GAsyncResult *res, gpointer data) {
    (void)data;
    GFile *f = gtk_file_dialog_select_folder_finish(GTK_FILE_DIALOG(src), res, NULL);
    if (f) {
        char *p = g_file_get_path(f);
        if (p) { add_folder_path(p); g_free(p); }
        g_object_unref(f);
    }
    g_object_unref(src);
}

static void on_open_folder_clicked(GtkButton *btn, gpointer data) {
    (void)btn; (void)data;
    GtkFileDialog *dlg = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dlg, "Open Media Folder");
    gtk_file_dialog_select_folder(dlg, GTK_WINDOW(g_pl.win), NULL, on_open_folder_done, NULL);
}

static gboolean on_drop_file(GtkDropTarget *target, const GValue *val, double x, double y, gpointer data) {
    (void)target; (void)x; (void)y; (void)data;
    if (G_VALUE_HOLDS(val, G_TYPE_FILE)) {
        GFile *f = g_value_get_object(val);
        char *p = g_file_get_path(f);
        if (p) {
            struct stat st;
            if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) add_folder_path(p);
            else load_file_with_siblings(p);
            g_free(p);
        }
        return TRUE;
    }
    return FALSE;
}

static gboolean on_key_pressed(GtkEventControllerKey *ctrl, guint keyval, guint keycode, GdkModifierType mods, gpointer data) {
    (void)ctrl; (void)keycode; (void)mods; (void)data;
    if (keyval == GDK_KEY_space) { toggle_play_pause(); return TRUE; }
    if (keyval == GDK_KEY_Right && g_pl.media) {
        gint64 pos = gtk_media_stream_get_timestamp(GTK_MEDIA_STREAM(g_pl.media));
        gtk_media_stream_seek(GTK_MEDIA_STREAM(g_pl.media), pos + 5 * G_USEC_PER_SEC);
        return TRUE;
    }
    if (keyval == GDK_KEY_Left && g_pl.media) {
        gint64 pos = gtk_media_stream_get_timestamp(GTK_MEDIA_STREAM(g_pl.media));
        gtk_media_stream_seek(GTK_MEDIA_STREAM(g_pl.media), pos > 5 * G_USEC_PER_SEC ? pos - 5 * G_USEC_PER_SEC : 0);
        return TRUE;
    }
    if (keyval == GDK_KEY_n || keyval == GDK_KEY_N) { play_next(); return TRUE; }
    if (keyval == GDK_KEY_p || keyval == GDK_KEY_P) { play_prev(); return TRUE; }
    if (keyval == GDK_KEY_o || keyval == GDK_KEY_O) { on_open_files_clicked(NULL, NULL); return TRUE; }
    return FALSE;
}

/* ------------------------------------------------------------------------- */
/* Window Build & App Lifecycle                                              */
/* ------------------------------------------------------------------------- */

static void ensure_window(GtkApplication *app) {
    if (g_pl.win) {
        gtk_window_present(GTK_WINDOW(g_pl.win));
        return;
    }
    g_pl.app = app;
    g_pl.tracks = g_ptr_array_new_with_free_func(track_free);
    g_pl.current_idx = -1;
    g_pl.saved_vol = 0.85;

    apply_css();

    g_pl.win = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(g_pl.win), "Aura Player");
    gtk_window_set_default_icon_name("multimedia-player");
    gtk_window_set_default_size(GTK_WINDOW(g_pl.win), 860, 560);

    GtkWidget *hdr = gtk_header_bar_new();
    gtk_header_bar_set_show_title_buttons(GTK_HEADER_BAR(hdr), TRUE);

    GtkWidget *btn_open = gtk_button_new_with_label("Open Files");
    gtk_widget_add_css_class(btn_open, "btn-hdr");
    gtk_widget_set_valign(btn_open, GTK_ALIGN_CENTER);
    g_signal_connect(btn_open, "clicked", G_CALLBACK(on_open_files_clicked), NULL);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hdr), btn_open);

    GtkWidget *btn_dir = gtk_button_new_with_label("Folder");
    gtk_widget_add_css_class(btn_dir, "btn-hdr");
    gtk_widget_set_valign(btn_dir, GTK_ALIGN_CENTER);
    g_signal_connect(btn_dir, "clicked", G_CALLBACK(on_open_folder_clicked), NULL);
    gtk_header_bar_pack_start(GTK_HEADER_BAR(hdr), btn_dir);

    GtkWidget *htitle = gtk_label_new("Aura Player");
    gtk_widget_add_css_class(htitle, "hdr-title");
    gtk_header_bar_set_title_widget(GTK_HEADER_BAR(hdr), htitle);

    GtkWidget *btn_pl = gtk_button_new_from_icon_name("view-list-symbolic");
    gtk_widget_add_css_class(btn_pl, "btn-hdr");
    gtk_widget_set_valign(btn_pl, GTK_ALIGN_CENTER);
    gtk_widget_set_tooltip_text(btn_pl, "Toggle Playlist");
    g_signal_connect(btn_pl, "clicked", G_CALLBACK(on_toggle_playlist_clicked), NULL);
    gtk_header_bar_pack_end(GTK_HEADER_BAR(hdr), btn_pl);

    gtk_window_set_titlebar(GTK_WINDOW(g_pl.win), hdr);

    /* Main vertical layout: Stage+Playlist on top, Controls bar on bottom */
    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    GtkWidget *mid = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_vexpand(mid, TRUE);

    /* Stage Stack (Audio cover view vs Video view) */
    g_pl.stage_stack = gtk_stack_new();
    gtk_widget_add_css_class(g_pl.stage_stack, "stage");
    gtk_widget_set_hexpand(g_pl.stage_stack, TRUE);
    gtk_widget_set_vexpand(g_pl.stage_stack, TRUE);

    GtkWidget *audio_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_halign(audio_box, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(audio_box, GTK_ALIGN_CENTER);

    GtkWidget *art = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(art, "art-box");
    gtk_widget_set_halign(art, GTK_ALIGN_CENTER);
    GtkWidget *note = gtk_image_new_from_icon_name("audio-x-generic-symbolic");
    gtk_widget_set_halign(note, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(note, GTK_ALIGN_CENTER);
    gtk_widget_set_hexpand(note, TRUE);
    gtk_widget_set_vexpand(note, TRUE);
    gtk_box_append(GTK_BOX(art), note);
    gtk_box_append(GTK_BOX(audio_box), art);

    g_pl.audio_title = gtk_label_new("Drop Audio or Video Here");
    gtk_widget_add_css_class(g_pl.audio_title, "track-title");
    gtk_label_set_ellipsize(GTK_LABEL(g_pl.audio_title), PANGO_ELLIPSIZE_END);
    gtk_label_set_max_width_chars(GTK_LABEL(g_pl.audio_title), 42);
    gtk_box_append(GTK_BOX(audio_box), g_pl.audio_title);

    g_pl.audio_sub = gtk_label_new("MP4 • MP3 • M4A • WebM • FLAC • WAV");
    gtk_widget_add_css_class(g_pl.audio_sub, "track-sub");
    gtk_label_set_ellipsize(GTK_LABEL(g_pl.audio_sub), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(g_pl.audio_sub), 54);
    gtk_box_append(GTK_BOX(audio_box), g_pl.audio_sub);

    g_pl.audio_badge = gtk_label_new("READY");
    gtk_widget_add_css_class(g_pl.audio_badge, "fmt-badge");
    gtk_widget_set_halign(g_pl.audio_badge, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(audio_box), g_pl.audio_badge);

    gtk_stack_add_named(GTK_STACK(g_pl.stage_stack), audio_box, "audio");

    g_pl.video_pic = gtk_picture_new();
    gtk_picture_set_can_shrink(GTK_PICTURE(g_pl.video_pic), TRUE);
    gtk_picture_set_content_fit(GTK_PICTURE(g_pl.video_pic), GTK_CONTENT_FIT_CONTAIN);
    gtk_stack_add_named(GTK_STACK(g_pl.stage_stack), g_pl.video_pic, "video");
    gtk_stack_set_visible_child_name(GTK_STACK(g_pl.stage_stack), "audio");
    gtk_box_append(GTK_BOX(mid), g_pl.stage_stack);

    /* Right Playlist Drawer */
    g_pl.playlist_revealer = gtk_revealer_new();
    gtk_revealer_set_transition_type(GTK_REVEALER(g_pl.playlist_revealer), GTK_REVEALER_TRANSITION_TYPE_SLIDE_LEFT);
    gtk_revealer_set_reveal_child(GTK_REVEALER(g_pl.playlist_revealer), TRUE);

    GtkWidget *pl_scroll = gtk_scrolled_window_new();
    gtk_widget_add_css_class(pl_scroll, "playlist-pane");
    gtk_widget_set_size_request(pl_scroll, 240, -1);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(pl_scroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    g_pl.playlist_box = gtk_list_box_new();
    g_signal_connect(g_pl.playlist_box, "row-activated", G_CALLBACK(on_playlist_row_activated), NULL);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(pl_scroll), g_pl.playlist_box);
    gtk_revealer_set_child(GTK_REVEALER(g_pl.playlist_revealer), pl_scroll);
    gtk_box_append(GTK_BOX(mid), g_pl.playlist_revealer);
    gtk_box_append(GTK_BOX(root), mid);

    /* Bottom Controls Bar */
    GtkWidget *ctrl_bar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_add_css_class(ctrl_bar, "controls-bar");

    GtkWidget *seek_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    g_pl.lbl_elapsed = gtk_label_new("0:00");
    gtk_widget_add_css_class(g_pl.lbl_elapsed, "time-lbl");
    g_pl.seek_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 0.002);
    gtk_scale_set_draw_value(GTK_SCALE(g_pl.seek_scale), FALSE);
    gtk_widget_set_hexpand(g_pl.seek_scale, TRUE);
    g_signal_connect(g_pl.seek_scale, "value-changed", G_CALLBACK(on_seek_changed), NULL);
    g_pl.lbl_duration = gtk_label_new("--:--");
    gtk_widget_add_css_class(g_pl.lbl_duration, "time-lbl");
    gtk_box_append(GTK_BOX(seek_row), g_pl.lbl_elapsed);
    gtk_box_append(GTK_BOX(seek_row), g_pl.seek_scale);
    gtk_box_append(GTK_BOX(seek_row), g_pl.lbl_duration);
    gtk_box_append(GTK_BOX(ctrl_bar), seek_row);

    GtkWidget *btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    g_pl.btn_shuffle = gtk_button_new_from_icon_name("media-playlist-shuffle-symbolic");
    gtk_widget_add_css_class(g_pl.btn_shuffle, "btn-ctrl");
    gtk_widget_set_valign(g_pl.btn_shuffle, GTK_ALIGN_CENTER);
    g_signal_connect(g_pl.btn_shuffle, "clicked", G_CALLBACK(on_shuffle_clicked), NULL);

    g_pl.btn_repeat = gtk_button_new_from_icon_name("media-playlist-repeat-song-symbolic");
    gtk_widget_add_css_class(g_pl.btn_repeat, "btn-ctrl");
    gtk_widget_set_valign(g_pl.btn_repeat, GTK_ALIGN_CENTER);
    g_signal_connect(g_pl.btn_repeat, "clicked", G_CALLBACK(on_repeat_clicked), NULL);

    GtkWidget *spacer_l = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer_l, TRUE);

    GtkWidget *btn_prev = gtk_button_new_from_icon_name("media-skip-backward-symbolic");
    gtk_widget_add_css_class(btn_prev, "btn-ctrl");
    gtk_widget_set_valign(btn_prev, GTK_ALIGN_CENTER);
    g_signal_connect(btn_prev, "clicked", G_CALLBACK(play_prev), NULL);

    g_pl.btn_play = gtk_button_new_from_icon_name("media-playback-start-symbolic");
    gtk_widget_add_css_class(g_pl.btn_play, "btn-play");
    gtk_widget_set_valign(g_pl.btn_play, GTK_ALIGN_CENTER);
    g_signal_connect(g_pl.btn_play, "clicked", G_CALLBACK(toggle_play_pause), NULL);

    GtkWidget *btn_next = gtk_button_new_from_icon_name("media-skip-forward-symbolic");
    gtk_widget_add_css_class(btn_next, "btn-ctrl");
    gtk_widget_set_valign(btn_next, GTK_ALIGN_CENTER);
    g_signal_connect(btn_next, "clicked", G_CALLBACK(play_next), NULL);

    GtkWidget *spacer_r = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_set_hexpand(spacer_r, TRUE);

    g_pl.btn_mute = gtk_button_new_from_icon_name("audio-volume-high-symbolic");
    gtk_widget_add_css_class(g_pl.btn_mute, "btn-ctrl");
    gtk_widget_set_valign(g_pl.btn_mute, GTK_ALIGN_CENTER);
    g_signal_connect(g_pl.btn_mute, "clicked", G_CALLBACK(on_mute_clicked), NULL);

    g_pl.vol_scale = gtk_scale_new_with_range(GTK_ORIENTATION_HORIZONTAL, 0.0, 1.0, 0.02);
    gtk_scale_set_draw_value(GTK_SCALE(g_pl.vol_scale), FALSE);
    gtk_widget_set_size_request(g_pl.vol_scale, 100, -1);
    gtk_range_set_value(GTK_RANGE(g_pl.vol_scale), 0.85);
    g_signal_connect(g_pl.vol_scale, "value-changed", G_CALLBACK(on_vol_changed), NULL);

    gtk_box_append(GTK_BOX(btn_row), g_pl.btn_shuffle);
    gtk_box_append(GTK_BOX(btn_row), g_pl.btn_repeat);
    gtk_box_append(GTK_BOX(btn_row), spacer_l);
    gtk_box_append(GTK_BOX(btn_row), btn_prev);
    gtk_box_append(GTK_BOX(btn_row), g_pl.btn_play);
    gtk_box_append(GTK_BOX(btn_row), btn_next);
    gtk_box_append(GTK_BOX(btn_row), spacer_r);
    gtk_box_append(GTK_BOX(btn_row), g_pl.btn_mute);
    gtk_box_append(GTK_BOX(btn_row), g_pl.vol_scale);
    gtk_box_append(GTK_BOX(ctrl_bar), btn_row);
    gtk_box_append(GTK_BOX(root), ctrl_bar);

    /* Drag & drop + keyboard shortcuts */
    GtkDropTarget *drop = gtk_drop_target_new(G_TYPE_FILE, GDK_ACTION_COPY);
    g_signal_connect(drop, "drop", G_CALLBACK(on_drop_file), NULL);
    gtk_widget_add_controller(g_pl.win, GTK_EVENT_CONTROLLER(drop));

    GtkEventController *keys = gtk_event_controller_key_new();
    g_signal_connect(keys, "key-pressed", G_CALLBACK(on_key_pressed), NULL);
    gtk_widget_add_controller(g_pl.win, keys);

    gtk_window_set_child(GTK_WINDOW(g_pl.win), root);

    g_pl.mpris_name_id = g_bus_own_name(
        G_BUS_TYPE_SESSION, "org.mpris.MediaPlayer2.auraplayer",
        G_BUS_NAME_OWNER_FLAGS_NONE, on_mpris_bus_acquired, NULL, NULL, NULL, NULL);

    g_timeout_add(200, tick_progress, NULL);
    gtk_window_present(GTK_WINDOW(g_pl.win));
}

static void on_activate(GtkApplication *app, gpointer data) {
    (void)data;
    ensure_window(app);
}

static void on_open(GtkApplication *app, GFile **files, gint n_files, const gchar *hint, gpointer data) {
    (void)hint; (void)data;
    ensure_window(app);
    if (n_files == 1) {
        char *p = g_file_get_path(files[0]);
        if (p) {
            struct stat st;
            if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) add_folder_path(p);
            else load_file_with_siblings(p);
            g_free(p);
        }
        return;
    }
    int first_new = (int)g_pl.tracks->len;
    for (gint i = 0; i < n_files; i++) {
        char *p = g_file_get_path(files[i]);
        if (p) {
            struct stat st;
            if (stat(p, &st) == 0 && S_ISDIR(st.st_mode)) add_folder_path(p);
            else add_track_path(p, false);
            g_free(p);
        }
    }
    if (g_pl.tracks->len > (guint)first_new) play_index(first_new);
}

int main(int argc, char **argv) {
    GtkApplication *app = gtk_application_new("com.aurade.Player", G_APPLICATION_HANDLES_OPEN);
    g_signal_connect(app, "activate", G_CALLBACK(on_activate), NULL);
    g_signal_connect(app, "open", G_CALLBACK(on_open), NULL);
    int rc = g_application_run(G_APPLICATION(app), argc, argv);
    if (g_pl.mpris_name_id) g_bus_unown_name(g_pl.mpris_name_id);
    if (g_pl.media) g_object_unref(g_pl.media);
    if (g_pl.tracks) g_ptr_array_free(g_pl.tracks, TRUE);
    g_object_unref(app);
    return rc;
}
