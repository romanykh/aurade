#define _GNU_SOURCE
#define POLKIT_AGENT_I_KNOW_API_IS_SUBJECT_TO_CHANGE

#include <gtk/gtk.h>
#include <polkit/polkit.h>
#include <polkitagent/polkitagent.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* ---------------------------------------------------------------------------
 * AuraDE Native Polkit Authentication Agent (GTK4 + libpolkit-agent-1)
 * --------------------------------------------------------------------------- */

typedef struct {
    GTask *task;
    PolkitAgentSession *session;
    GCancellable *cancellable;
    gulong cancel_hid;

    char *cookie;
    char *action_id;
    char *message;
    GList *identities;          /* GList<PolkitIdentity*> (owned refs) */
    guint selected_idx;

    GtkWidget *window;
    GtkWidget *identity_box;
    GtkWidget *identity_dropdown;
    GtkWidget *prompt_label;
    GtkWidget *password_entry;
    GtkWidget *status_label;
    GtkWidget *cancel_btn;
    GtkWidget *auth_btn;

    gboolean dismissed;
    gboolean completed;
    gboolean awaiting_response;
} auth_dialog_t;

static GtkApplication *g_app = NULL;

static const char *AURADE_POLKIT_CSS_DARK =
    "window.polkit-window {\n"
    "    background-color: #1f2026;\n"
    "    color: #f5f5f7;\n"
    "    border-radius: 16px;\n"
    "    font-family: 'SF Pro Text', 'Inter', sans-serif;\n"
    "}\n"
    ".polkit-root {\n"
    "    padding: 22px 24px 20px 24px;\n"
    "}\n"
    ".polkit-badge {\n"
    "    min-width: 48px;\n"
    "    min-height: 48px;\n"
    "    border-radius: 24px;\n"
    "    background: linear-gradient(145deg, #0A84FF, #5E5CE6);\n"
    "    box-shadow: 0 4px 14px rgba(10, 132, 255, 0.35);\n"
    "}\n"
    ".polkit-badge image {\n"
    "    color: #ffffff;\n"
    "    -gtk-icon-size: 24px;\n"
    "}\n"
    ".polkit-title {\n"
    "    font-size: 16px;\n"
    "    font-weight: 700;\n"
    "    color: #f5f5f7;\n"
    "}\n"
    ".polkit-message {\n"
    "    font-size: 13px;\n"
    "    color: rgba(235, 235, 245, 0.78);\n"
    "}\n"
    ".polkit-user-pill {\n"
    "    background-color: rgba(255, 255, 255, 0.08);\n"
    "    border: 1px solid rgba(255, 255, 255, 0.14);\n"
    "    border-radius: 10px;\n"
    "    padding: 7px 12px;\n"
    "    font-size: 13px;\n"
    "    font-weight: 600;\n"
    "    color: #f5f5f7;\n"
    "}\n"
    ".polkit-prompt {\n"
    "    font-size: 12.5px;\n"
    "    font-weight: 600;\n"
    "    color: rgba(235, 235, 245, 0.72);\n"
    "}\n"
    "passwordentry.polkit-entry {\n"
    "    background-color: rgba(0, 0, 0, 0.32);\n"
    "    color: #f5f5f7;\n"
    "    border: 1px solid rgba(255, 255, 255, 0.16);\n"
    "    border-radius: 10px;\n"
    "    padding: 6px 10px;\n"
    "    font-size: 13.5px;\n"
    "}\n"
    "passwordentry.polkit-entry:focus-within {\n"
    "    border-color: #0A84FF;\n"
    "    box-shadow: 0 0 0 2px rgba(10, 132, 255, 0.28);\n"
    "}\n"
    ".polkit-status {\n"
    "    font-size: 12px;\n"
    "    color: rgba(235, 235, 245, 0.72);\n"
    "}\n"
    ".polkit-status-err {\n"
    "    font-size: 12px;\n"
    "    font-weight: 600;\n"
    "    color: #FF6961;\n"
    "}\n"
    ".polkit-btn-cancel {\n"
    "    background-color: rgba(255, 255, 255, 0.10);\n"
    "    color: #f5f5f7;\n"
    "    border: 1px solid rgba(255, 255, 255, 0.14);\n"
    "    border-radius: 10px;\n"
    "    padding: 7px 18px;\n"
    "    font-weight: 600;\n"
    "    font-size: 13px;\n"
    "}\n"
    ".polkit-btn-cancel:hover {\n"
    "    background-color: rgba(255, 255, 255, 0.18);\n"
    "}\n"
    ".polkit-btn-auth {\n"
    "    background: linear-gradient(180deg, #1A89FF 0%, #007AFF 100%);\n"
    "    color: #ffffff;\n"
    "    border: none;\n"
    "    border-radius: 10px;\n"
    "    padding: 7px 20px;\n"
    "    font-weight: 600;\n"
    "    font-size: 13px;\n"
    "}\n"
    ".polkit-btn-auth:hover {\n"
    "    background: linear-gradient(180deg, #3399FF 0%, #0A84FF 100%);\n"
    "}\n";

static const char *AURADE_POLKIT_CSS_LIGHT =
    "window.polkit-window {\n"
    "    background-color: #f5f5f7;\n"
    "    color: #1d1d1f;\n"
    "    border-radius: 16px;\n"
    "    font-family: 'SF Pro Text', 'Inter', sans-serif;\n"
    "}\n"
    ".polkit-root {\n"
    "    padding: 22px 24px 20px 24px;\n"
    "}\n"
    ".polkit-badge {\n"
    "    min-width: 48px;\n"
    "    min-height: 48px;\n"
    "    border-radius: 24px;\n"
    "    background: linear-gradient(145deg, #007AFF, #5856D6);\n"
    "}\n"
    ".polkit-badge image {\n"
    "    color: #ffffff;\n"
    "    -gtk-icon-size: 24px;\n"
    "}\n"
    ".polkit-title {\n"
    "    font-size: 16px;\n"
    "    font-weight: 700;\n"
    "    color: #1d1d1f;\n"
    "}\n"
    ".polkit-message {\n"
    "    font-size: 13px;\n"
    "    color: rgba(29, 29, 31, 0.76);\n"
    "}\n"
    ".polkit-user-pill {\n"
    "    background-color: rgba(0, 0, 0, 0.05);\n"
    "    border: 1px solid rgba(0, 0, 0, 0.10);\n"
    "    border-radius: 10px;\n"
    "    padding: 7px 12px;\n"
    "    font-size: 13px;\n"
    "    font-weight: 600;\n"
    "    color: #1d1d1f;\n"
    "}\n"
    ".polkit-prompt {\n"
    "    font-size: 12.5px;\n"
    "    font-weight: 600;\n"
    "    color: rgba(29, 29, 31, 0.68);\n"
    "}\n"
    "passwordentry.polkit-entry {\n"
    "    background-color: #ffffff;\n"
    "    color: #1d1d1f;\n"
    "    border: 1px solid rgba(0, 0, 0, 0.16);\n"
    "    border-radius: 10px;\n"
    "    padding: 6px 10px;\n"
    "    font-size: 13.5px;\n"
    "}\n"
    "passwordentry.polkit-entry:focus-within {\n"
    "    border-color: #007AFF;\n"
    "    box-shadow: 0 0 0 2px rgba(0, 122, 255, 0.22);\n"
    "}\n"
    ".polkit-status {\n"
    "    font-size: 12px;\n"
    "    color: rgba(29, 29, 31, 0.68);\n"
    "}\n"
    ".polkit-status-err {\n"
    "    font-size: 12px;\n"
    "    font-weight: 600;\n"
    "    color: #D70015;\n"
    "}\n"
    ".polkit-btn-cancel {\n"
    "    background-color: rgba(0, 0, 0, 0.07);\n"
    "    color: #1d1d1f;\n"
    "    border: 1px solid rgba(0, 0, 0, 0.12);\n"
    "    border-radius: 10px;\n"
    "    padding: 7px 18px;\n"
    "    font-weight: 600;\n"
    "    font-size: 13px;\n"
    "}\n"
    ".polkit-btn-auth {\n"
    "    background: linear-gradient(180deg, #1A89FF 0%, #007AFF 100%);\n"
    "    color: #ffffff;\n"
    "    border: none;\n"
    "    border-radius: 10px;\n"
    "    padding: 7px 20px;\n"
    "    font-weight: 600;\n"
    "    font-size: 13px;\n"
    "}\n";

static gboolean is_dark_theme(void) {
    GSettingsSchemaSource *src = g_settings_schema_source_get_default();
    if (src) {
        GSettingsSchema *schema = g_settings_schema_source_lookup(src, "org.gnome.desktop.interface", TRUE);
        if (schema) {
            GSettings *gs = g_settings_new("org.gnome.desktop.interface");
            char *scheme = g_settings_get_string(gs, "color-scheme");
            gboolean dark = !(scheme && strcmp(scheme, "prefer-light") == 0);
            g_free(scheme);
            g_object_unref(gs);
            g_settings_schema_unref(schema);
            return dark;
        }
    }
    return TRUE;
}

static char *identity_display_name(PolkitIdentity *id) {
    if (POLKIT_IS_UNIX_USER(id)) {
        uid_t uid = polkit_unix_user_get_uid(POLKIT_UNIX_USER(id));
        struct passwd *pw = getpwuid(uid);
        if (pw && pw->pw_name) {
            if (pw->pw_gecos && pw->pw_gecos[0]) {
                char *comma = strchr(pw->pw_gecos, ',');
                size_t len = comma ? (size_t)(comma - pw->pw_gecos) : strlen(pw->pw_gecos);
                if (len > 0) {
                    char *real = g_strndup(pw->pw_gecos, len);
                    char *out = g_strdup_printf("%s (%s)", real, pw->pw_name);
                    g_free(real);
                    return out;
                }
            }
            return g_strdup(pw->pw_name);
        }
        return g_strdup_printf("uid %u", (unsigned)uid);
    }
    return polkit_identity_to_string(id);
}

static void auth_dialog_start_session(auth_dialog_t *d);

static void auth_dialog_finish(auth_dialog_t *d, gboolean authorized, const char *err_msg) {
    if (d->completed) return;
    d->completed = TRUE;

    if (d->cancellable && d->cancel_hid > 0) {
        g_cancellable_disconnect(d->cancellable, d->cancel_hid);
        d->cancel_hid = 0;
    }
    if (d->session) {
        g_signal_handlers_disconnect_by_data(d->session, d);
        if (!authorized) {
            polkit_agent_session_cancel(d->session);
        }
        g_clear_object(&d->session);
    }
    if (d->window) {
        GtkWidget *w = d->window;
        d->window = NULL;
        gtk_window_destroy(GTK_WINDOW(w));
    }

    if (d->task) {
        GTask *task = d->task;
        d->task = NULL;
        if (authorized) {
            g_task_return_boolean(task, TRUE);
        } else {
            g_task_return_new_error(task, POLKIT_ERROR, POLKIT_ERROR_CANCELLED,
                                    "%s", err_msg ? err_msg : "Authentication dismissed");
        }
        g_object_unref(task);
    }

    g_free(d->cookie);
    g_free(d->action_id);
    g_free(d->message);
    g_list_free_full(d->identities, g_object_unref);
    g_free(d);
}

static void set_status(auth_dialog_t *d, const char *text, gboolean is_error) {
    if (!d->status_label) return;
    gtk_label_set_text(GTK_LABEL(d->status_label), text ? text : "");
    gtk_widget_set_visible(d->status_label, text && text[0] != '\0');
    gtk_widget_remove_css_class(d->status_label, "polkit-status");
    gtk_widget_remove_css_class(d->status_label, "polkit-status-err");
    gtk_widget_add_css_class(d->status_label, is_error ? "polkit-status-err" : "polkit-status");
}

static void on_session_request(PolkitAgentSession *session, const char *request,
                               gboolean echo_on, gpointer user_data) {
    (void)session;
    (void)echo_on;
    auth_dialog_t *d = user_data;
    if (d->completed || !d->window) return;

    d->awaiting_response = TRUE;
    if (request && request[0]) {
        gtk_label_set_text(GTK_LABEL(d->prompt_label), request);
    } else {
        gtk_label_set_text(GTK_LABEL(d->prompt_label), "Password:");
    }
    gtk_widget_set_sensitive(d->password_entry, TRUE);
    gtk_widget_set_sensitive(d->auth_btn, TRUE);
    gtk_editable_set_text(GTK_EDITABLE(d->password_entry), "");
    gtk_widget_grab_focus(d->password_entry);
}

static void on_session_show_info(PolkitAgentSession *session, const char *text, gpointer user_data) {
    (void)session;
    auth_dialog_t *d = user_data;
    if (d->completed) return;
    set_status(d, text, FALSE);
}

static void on_session_show_error(PolkitAgentSession *session, const char *text, gpointer user_data) {
    (void)session;
    auth_dialog_t *d = user_data;
    if (d->completed) return;
    set_status(d, text, TRUE);
}

static void on_session_completed(PolkitAgentSession *session, gboolean gained_authorization,
                                 gpointer user_data) {
    (void)session;
    auth_dialog_t *d = user_data;
    if (d->completed) return;

    d->awaiting_response = FALSE;
    if (gained_authorization) {
        auth_dialog_finish(d, TRUE, NULL);
        return;
    }

    if (d->dismissed) {
        auth_dialog_finish(d, FALSE, "Authentication dismissed by user");
        return;
    }

    /* Wrong password: let the user retry cleanly */
    set_status(d, "Incorrect password. Please try again.", TRUE);
    gtk_editable_set_text(GTK_EDITABLE(d->password_entry), "");
    auth_dialog_start_session(d);
}

static void auth_dialog_start_session(auth_dialog_t *d) {
    if (d->session) {
        g_signal_handlers_disconnect_by_data(d->session, d);
        polkit_agent_session_cancel(d->session);
        g_clear_object(&d->session);
    }

    PolkitIdentity *id = g_list_nth_data(d->identities, d->selected_idx);
    if (!id) id = g_list_nth_data(d->identities, 0);
    if (!id) {
        auth_dialog_finish(d, FALSE, "No authentication identity available");
        return;
    }

    d->awaiting_response = FALSE;
    gtk_widget_set_sensitive(d->password_entry, FALSE);
    gtk_widget_set_sensitive(d->auth_btn, FALSE);

    d->session = polkit_agent_session_new(id, d->cookie);
    g_signal_connect(d->session, "request", G_CALLBACK(on_session_request), d);
    g_signal_connect(d->session, "show-info", G_CALLBACK(on_session_show_info), d);
    g_signal_connect(d->session, "show-error", G_CALLBACK(on_session_show_error), d);
    g_signal_connect(d->session, "completed", G_CALLBACK(on_session_completed), d);
    polkit_agent_session_initiate(d->session);
}

static void on_submit(GtkWidget *w, gpointer user_data) {
    (void)w;
    auth_dialog_t *d = user_data;
    if (d->completed || !d->session || !d->awaiting_response) return;

    const char *pw = gtk_editable_get_text(GTK_EDITABLE(d->password_entry));
    d->awaiting_response = FALSE;
    gtk_widget_set_sensitive(d->password_entry, FALSE);
    gtk_widget_set_sensitive(d->auth_btn, FALSE);
    set_status(d, "Authenticating…", FALSE);
    polkit_agent_session_response(d->session, pw ? pw : "");
}

static void on_cancel_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    auth_dialog_t *d = user_data;
    d->dismissed = TRUE;
    auth_dialog_finish(d, FALSE, "Authentication dismissed by user");
}

static gboolean on_window_close(GtkWindow *win, gpointer user_data) {
    (void)win;
    auth_dialog_t *d = user_data;
    d->dismissed = TRUE;
    auth_dialog_finish(d, FALSE, "Authentication dismissed by user");
    return TRUE;
}

static gboolean on_key_pressed(GtkEventControllerKey *ctrl, guint keyval,
                               guint keycode, GdkModifierType state, gpointer user_data) {
    (void)ctrl; (void)keycode; (void)state;
    auth_dialog_t *d = user_data;
    if (keyval == GDK_KEY_Escape) {
        d->dismissed = TRUE;
        auth_dialog_finish(d, FALSE, "Authentication dismissed by user");
        return TRUE;
    }
    return FALSE;
}

static void on_identity_changed(GObject *dropdown, GParamSpec *pspec, gpointer user_data) {
    (void)pspec;
    auth_dialog_t *d = user_data;
    guint idx = gtk_drop_down_get_selected(GTK_DROP_DOWN(dropdown));
    if (idx != d->selected_idx) {
        d->selected_idx = idx;
        set_status(d, "", FALSE);
        auth_dialog_start_session(d);
    }
}

static void on_cancellable_cancelled(GCancellable *cancellable, gpointer user_data) {
    (void)cancellable;
    auth_dialog_t *d = user_data;
    d->dismissed = TRUE;
    auth_dialog_finish(d, FALSE, "Authentication cancelled by caller");
}

static void apply_polkit_css(void) {
    static GtkCssProvider *prov = NULL;
    if (!prov) {
        prov = gtk_css_provider_new();
        gtk_style_context_add_provider_for_display(
            gdk_display_get_default(),
            GTK_STYLE_PROVIDER(prov),
            GTK_STYLE_PROVIDER_PRIORITY_APPLICATION + 10);
    }
    gtk_css_provider_load_from_string(prov, is_dark_theme() ? AURADE_POLKIT_CSS_DARK : AURADE_POLKIT_CSS_LIGHT);
}

/* ---------------------------------------------------------------------------
 * PolkitAgentListener subclass
 * --------------------------------------------------------------------------- */

#define AURA_TYPE_POLKIT_LISTENER (aura_polkit_listener_get_type())
G_DECLARE_FINAL_TYPE(AuraPolkitListener, aura_polkit_listener, AURA, POLKIT_LISTENER, PolkitAgentListener)

struct _AuraPolkitListener {
    PolkitAgentListener parent_instance;
};

G_DEFINE_TYPE(AuraPolkitListener, aura_polkit_listener, POLKIT_AGENT_TYPE_LISTENER)

static void aura_polkit_initiate(PolkitAgentListener *listener,
                                 const char *action_id,
                                 const char *message,
                                 const char *icon_name,
                                 PolkitDetails *details,
                                 const char *cookie,
                                 GList *identities,
                                 GCancellable *cancellable,
                                 GAsyncReadyCallback callback,
                                 gpointer user_data) {
    (void)icon_name;
    (void)details;

    GTask *task = g_task_new(listener, cancellable, callback, user_data);
    if (!identities) {
        g_task_return_new_error(task, POLKIT_ERROR, POLKIT_ERROR_FAILED,
                                "No identities provided for authentication");
        g_object_unref(task);
        return;
    }

    apply_polkit_css();

    auth_dialog_t *d = g_new0(auth_dialog_t, 1);
    d->task = task;
    d->cookie = g_strdup(cookie);
    d->action_id = g_strdup(action_id ? action_id : "");
    d->message = g_strdup(message && message[0] ? message : "Authentication is required to perform this action.");
    d->cancellable = cancellable;

    uid_t my_uid = getuid();
    guint idx = 0;
    for (GList *l = identities; l; l = l->next, idx++) {
        PolkitIdentity *id = POLKIT_IDENTITY(l->data);
        d->identities = g_list_append(d->identities, g_object_ref(id));
        if (POLKIT_IS_UNIX_USER(id) && polkit_unix_user_get_uid(POLKIT_UNIX_USER(id)) == my_uid) {
            d->selected_idx = idx;
        }
    }

    /* Build GTK4 dialog window */
    d->window = gtk_application_window_new(g_app);
    gtk_window_set_title(GTK_WINDOW(d->window), "Authentication Required");
    gtk_window_set_default_size(GTK_WINDOW(d->window), 420, -1);
    gtk_window_set_resizable(GTK_WINDOW(d->window), FALSE);
    gtk_window_set_modal(GTK_WINDOW(d->window), TRUE);
    gtk_widget_add_css_class(d->window, "polkit-window");

    GtkEventController *key_ctrl = gtk_event_controller_key_new();
    g_signal_connect(key_ctrl, "key-pressed", G_CALLBACK(on_key_pressed), d);
    gtk_widget_add_controller(d->window, key_ctrl);
    g_signal_connect(d->window, "close-request", G_CALLBACK(on_window_close), d);

    GtkWidget *root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_widget_add_css_class(root, "polkit-root");
    gtk_window_set_child(GTK_WINDOW(d->window), root);

    /* Top header row: icon badge + title & message */
    GtkWidget *hdr = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_widget_set_valign(hdr, GTK_ALIGN_START);
    gtk_box_append(GTK_BOX(root), hdr);

    GtkWidget *badge = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(badge, "polkit-badge");
    gtk_widget_set_valign(badge, GTK_ALIGN_START);
    gtk_widget_set_halign(badge, GTK_ALIGN_CENTER);
    GtkWidget *lock_ico = gtk_image_new_from_icon_name("dialog-password-symbolic");
    gtk_widget_set_hexpand(lock_ico, TRUE);
    gtk_widget_set_vexpand(lock_ico, TRUE);
    gtk_widget_set_halign(lock_ico, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(lock_ico, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(badge), lock_ico);
    gtk_box_append(GTK_BOX(hdr), badge);

    GtkWidget *title_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_hexpand(title_box, TRUE);
    gtk_box_append(GTK_BOX(hdr), title_box);

    GtkWidget *title = gtk_label_new("Authentication Required");
    gtk_widget_add_css_class(title, "polkit-title");
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    gtk_box_append(GTK_BOX(title_box), title);

    GtkWidget *msg = gtk_label_new(d->message);
    gtk_widget_add_css_class(msg, "polkit-message");
    gtk_label_set_xalign(GTK_LABEL(msg), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(msg), TRUE);
    gtk_label_set_max_width_chars(GTK_LABEL(msg), 42);
    gtk_box_append(GTK_BOX(title_box), msg);

    /* Identity row */
    guint n_ids = g_list_length(d->identities);
    if (n_ids == 1) {
        char *uname = identity_display_name(POLKIT_IDENTITY(d->identities->data));
        GtkWidget *user_pill = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_add_css_class(user_pill, "polkit-user-pill");
        GtkWidget *uico = gtk_image_new_from_icon_name("avatar-default-symbolic");
        GtkWidget *ulbl = gtk_label_new(uname);
        gtk_label_set_xalign(GTK_LABEL(ulbl), 0.0f);
        gtk_box_append(GTK_BOX(user_pill), uico);
        gtk_box_append(GTK_BOX(user_pill), ulbl);
        gtk_box_append(GTK_BOX(root), user_pill);
        g_free(uname);
    } else {
        GtkStringList *list = gtk_string_list_new(NULL);
        for (GList *l = d->identities; l; l = l->next) {
            char *uname = identity_display_name(POLKIT_IDENTITY(l->data));
            gtk_string_list_append(list, uname);
            g_free(uname);
        }
        d->identity_dropdown = gtk_drop_down_new(G_LIST_MODEL(list), NULL);
        gtk_drop_down_set_selected(GTK_DROP_DOWN(d->identity_dropdown), d->selected_idx);
        g_signal_connect(d->identity_dropdown, "notify::selected", G_CALLBACK(on_identity_changed), d);
        gtk_box_append(GTK_BOX(root), d->identity_dropdown);
    }

    /* Prompt + password entry */
    GtkWidget *pw_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_box_append(GTK_BOX(root), pw_box);

    d->prompt_label = gtk_label_new("Password:");
    gtk_widget_add_css_class(d->prompt_label, "polkit-prompt");
    gtk_label_set_xalign(GTK_LABEL(d->prompt_label), 0.0f);
    gtk_box_append(GTK_BOX(pw_box), d->prompt_label);

    d->password_entry = gtk_password_entry_new();
    gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(d->password_entry), TRUE);
    gtk_widget_add_css_class(d->password_entry, "polkit-entry");
    g_signal_connect(d->password_entry, "activate", G_CALLBACK(on_submit), d);
    gtk_box_append(GTK_BOX(pw_box), d->password_entry);

    d->status_label = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(d->status_label), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(d->status_label), TRUE);
    gtk_widget_set_visible(d->status_label, FALSE);
    gtk_box_append(GTK_BOX(root), d->status_label);

    /* Action buttons */
    GtkWidget *btn_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_halign(btn_row, GTK_ALIGN_END);
    gtk_widget_set_margin_top(btn_row, 4);
    gtk_box_append(GTK_BOX(root), btn_row);

    d->cancel_btn = gtk_button_new_with_label("Cancel");
    gtk_widget_add_css_class(d->cancel_btn, "polkit-btn-cancel");
    g_signal_connect(d->cancel_btn, "clicked", G_CALLBACK(on_cancel_clicked), d);
    gtk_box_append(GTK_BOX(btn_row), d->cancel_btn);

    d->auth_btn = gtk_button_new_with_label("Authenticate");
    gtk_widget_add_css_class(d->auth_btn, "polkit-btn-auth");
    g_signal_connect(d->auth_btn, "clicked", G_CALLBACK(on_submit), d);
    gtk_box_append(GTK_BOX(btn_row), d->auth_btn);

    if (cancellable) {
        d->cancel_hid = g_cancellable_connect(cancellable, G_CALLBACK(on_cancellable_cancelled), d, NULL);
    }

    gtk_window_present(GTK_WINDOW(d->window));
    auth_dialog_start_session(d);
}

static gboolean aura_polkit_initiate_finish(PolkitAgentListener *listener,
                                            GAsyncResult *res,
                                            GError **error) {
    (void)listener;
    return g_task_propagate_boolean(G_TASK(res), error);
}

static void aura_polkit_listener_class_init(AuraPolkitListenerClass *klass) {
    PolkitAgentListenerClass *lclass = POLKIT_AGENT_LISTENER_CLASS(klass);
    lclass->initiate_authentication = aura_polkit_initiate;
    lclass->initiate_authentication_finish = aura_polkit_initiate_finish;
}

static void aura_polkit_listener_init(AuraPolkitListener *self) {
    (void)self;
}

/* ---------------------------------------------------------------------------
 * Session lookup + app lifecycle
 * --------------------------------------------------------------------------- */

static PolkitSubject *find_session_subject(void) {
    GError *err = NULL;
    PolkitSubject *subj = polkit_unix_session_new_for_process_sync(getpid(), NULL, &err);
    if (subj) return subj;
    if (err) {
        g_clear_error(&err);
    }

    const char *sid = getenv("XDG_SESSION_ID");
    if (sid && sid[0]) {
        subj = polkit_unix_session_new(sid);
        if (subj) return subj;
    }

    /* Fallback: ask loginctl for the user's active graphical/seat0 session */
    FILE *fp = popen("loginctl list-sessions --no-legend 2>/dev/null", "r");
    if (fp) {
        char line[256];
        uid_t my_uid = getuid();
        char best_sid[64] = {0};
        while (fgets(line, sizeof(line), fp)) {
            char s_id[64] = {0}, s_user[64] = {0}, s_seat[64] = {0};
            unsigned s_uid = 0;
            if (sscanf(line, "%63s %u %63s %63s", s_id, &s_uid, s_user, s_seat) >= 4) {
                if ((uid_t)s_uid == my_uid && strcmp(s_seat, "-") != 0) {
                    snprintf(best_sid, sizeof(best_sid), "%s", s_id);
                }
            }
        }
        pclose(fp);
        if (best_sid[0]) {
            subj = polkit_unix_session_new(best_sid);
            if (subj) return subj;
        }
    }

    return polkit_unix_process_new_for_owner(getpid(), 0, getuid());
}

static gpointer g_reg_handle = NULL;
static AuraPolkitListener *g_listener = NULL;

static void on_activate(GtkApplication *app, gpointer user_data) {
    (void)user_data;
    static gboolean registered = FALSE;
    if (registered) return;
    registered = TRUE;

    g_application_hold(G_APPLICATION(app));

    g_listener = g_object_new(AURA_TYPE_POLKIT_LISTENER, NULL);
    PolkitSubject *subj = find_session_subject();
    GError *err = NULL;
    g_reg_handle = polkit_agent_listener_register(
        POLKIT_AGENT_LISTENER(g_listener),
        POLKIT_AGENT_REGISTER_FLAGS_NONE,
        subj,
        "/org/aurade/PolicyKit1/AuthenticationAgent",
        NULL,
        &err);
    g_object_unref(subj);

    if (!g_reg_handle) {
        fprintf(stderr, "[aurade-polkit-agent] Failed to register polkit listener: %s\n",
                err ? err->message : "unknown error");
        g_clear_error(&err);
        g_application_release(G_APPLICATION(app));
        return;
    }

    fprintf(stderr, "[aurade-polkit-agent] Registered native AuraDE Polkit Authentication Agent\n");
}

int main(int argc, char **argv) {
    g_app = gtk_application_new("org.aurade.PolkitAgent", G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(g_app, "activate", G_CALLBACK(on_activate), NULL);
    int status = g_application_run(G_APPLICATION(g_app), argc, argv);
    if (g_reg_handle) {
        polkit_agent_listener_unregister(g_reg_handle);
        g_reg_handle = NULL;
    }
    g_clear_object(&g_listener);
    g_object_unref(g_app);
    return status;
}
