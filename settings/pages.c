#include "settings.h"
#include <sys/socket.h>
#include <sys/un.h>
#include <fcntl.h>
#include <sys/utsname.h>
#include <glob.h>
#include <dirent.h>
#include <sys/stat.h>
#include <gio/gdesktopappinfo.h>

const action_item_t GESTURE_ACTIONS[] = {
    { ACTION_MISSION_CONTROL, "mission_control", "Mission Control" },
    { ACTION_APP_EXPOSE,     "app_expose",      "App Exposé" },
    { ACTION_WORKSPACE_NEXT,  "workspace_next",  "Next Workspace" },
    { ACTION_WORKSPACE_PREV,  "workspace_prev",  "Previous Workspace" },
    { ACTION_LAUNCHPAD,       "launchpad",       "Launchpad" },
    { ACTION_SHOW_DESKTOP,    "show_desktop",    "Show Desktop" },
    { ACTION_CONTROL_CENTER,  "control_center",  "Control Center" },
    { ACTION_NONE,            "none",            "Disabled" },
};
const int GESTURE_ACTIONS_COUNT = sizeof(GESTURE_ACTIONS) / sizeof(GESTURE_ACTIONS[0]);

static const char *const ACTION_LABELS[] = {
    "Mission Control",
    "App Exposé",
    "Next Workspace",
    "Previous Workspace",
    "Launchpad",
    "Show Desktop",
    "Control Center",
    "Disabled",
    NULL
};

static int action_to_dropdown_index(gesture_action_type_t act) {
    for (int i = 0; i < GESTURE_ACTIONS_COUNT; i++) {
        if (GESTURE_ACTIONS[i].type == act) return i;
    }
    return GESTURE_ACTIONS_COUNT - 1; // Disabled
}

static gesture_action_type_t dropdown_index_to_action(int idx) {
    if (idx >= 0 && idx < GESTURE_ACTIONS_COUNT) {
        return GESTURE_ACTIONS[idx].type;
    }
    return ACTION_NONE;
}

// -------------------------------------------------------------
// PAGE: WI-FI
// -------------------------------------------------------------

static void on_wifi_power_toggled(bool active, gpointer user_data) {
    (void)user_data;
    if (active) {
        run_cmd_async("nmcli radio wifi on");
    } else {
        run_cmd_async("nmcli radio wifi off");
    }
}

static void on_wifi_disconnect_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    run_cmd_async("nmcli dev disconnect $(nmcli -t -f DEVICE,TYPE dev 2>/dev/null | grep ':wifi' | cut -d: -f1 | head -n1)");
}

typedef struct {
    char ssid[128];
    GtkWidget *entry;
    GtkWidget *popover;
} wifi_connect_data_t;

static void on_wifi_connect_submit(GtkButton *btn, gpointer user_data) {
    (void)btn;
    wifi_connect_data_t *d = user_data;
    const char *pw = gtk_editable_get_text(GTK_EDITABLE(d->entry));
    char cmd[512];
    if (pw && *pw) {
        snprintf(cmd, sizeof(cmd), "nmcli dev wifi connect \"%s\" password \"%s\" >/dev/null 2>&1 &", d->ssid, pw);
    } else {
        snprintf(cmd, sizeof(cmd), "nmcli dev wifi connect \"%s\" >/dev/null 2>&1 &", d->ssid);
    }
    run_cmd_async(cmd);
    if (d->popover) gtk_popover_popdown(GTK_POPOVER(d->popover));
}

static void on_wifi_connect_clicked(GtkButton *btn, gpointer user_data) {
    const char *ssid = (const char *)user_data;
    GtkWidget *pop = gtk_popover_new();
    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_start(box, 12);
    gtk_widget_set_margin_end(box, 12);
    gtk_widget_set_margin_top(box, 12);
    gtk_widget_set_margin_bottom(box, 12);

    char title_buf[196];
    snprintf(title_buf, sizeof(title_buf), "Connect to \"%s\"", ssid);
    GtkWidget *lbl = gtk_label_new(title_buf);
    gtk_label_set_wrap(GTK_LABEL(lbl), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(lbl), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(lbl, "title");
    gtk_box_append(GTK_BOX(box), lbl);

    GtkWidget *entry = gtk_password_entry_new();
    gtk_password_entry_set_show_peek_icon(GTK_PASSWORD_ENTRY(entry), TRUE);
    gtk_box_append(GTK_BOX(box), entry);

    wifi_connect_data_t *d = g_new0(wifi_connect_data_t, 1);
    strncpy(d->ssid, ssid, sizeof(d->ssid) - 1);
    d->entry = entry;
    d->popover = pop;

    GtkWidget *btn_conn = gtk_button_new_with_label("Connect");
    gtk_widget_add_css_class(btn_conn, "btn-primary");
    g_signal_connect(btn_conn, "clicked", G_CALLBACK(on_wifi_connect_submit), d);
    gtk_box_append(GTK_BOX(box), btn_conn);

    gtk_popover_set_child(GTK_POPOVER(pop), box);
    gtk_widget_set_parent(pop, GTK_WIDGET(btn));
    gtk_popover_popup(GTK_POPOVER(pop));
}

GtkWidget *build_page_wifi(void) {
    GtkWidget *page = ui_page_container("Wi-Fi", "Connect to wireless networks, manage internet connections and security.");

    // 1. Wi-Fi Power Switch Card
    char radio_out[32] = "";
    bool wifi_enabled = true;
    if (run_cmd_capture("nmcli radio wifi 2>/dev/null", radio_out, sizeof(radio_out))) {
        wifi_enabled = (strstr(radio_out, "enabled") != NULL);
    }
    GtkWidget *c_pwr = ui_card(page, NULL);
    GtkWidget *sw_pwr = ui_switch(wifi_enabled, on_wifi_power_toggled, NULL);
    ui_add_row(c_pwr, "Wi-Fi Power", "Turn Wi-Fi wireless networking on or off", sw_pwr, "network-wireless-symbolic", "badge-wifi");

    // 2. Active Connection Card
    char act_buf[256] = "";
    bool has_active = run_cmd_capture("nmcli -t -f TYPE,STATE,CONNECTION dev 2>/dev/null | grep '^wifi:connected' | cut -d: -f3",
                                      act_buf, sizeof(act_buf));
    if (has_active && act_buf[0]) {
        GtkWidget *c_act = ui_card(page, "CURRENT NETWORK");
        GtkWidget *btn_disc = gtk_button_new_with_label("Disconnect");
        gtk_widget_add_css_class(btn_disc, "btn-destructive");
        g_signal_connect(btn_disc, "clicked", G_CALLBACK(on_wifi_disconnect_clicked), NULL);
        ui_add_row(c_act, act_buf, "Connected and active", btn_disc, "network-wireless-symbolic", "badge-wifi");
    }

    // 3. Known / Available Networks Card
    GtkWidget *c_nets = ui_card(page, "AVAILABLE NETWORKS");
    char scan_buf[4096] = "";
    if (run_cmd_capture("nmcli dev wifi list --rescan no -t -f IN-USE,SSID,SIGNAL,SECURITY 2>/dev/null | head -n 12", scan_buf, sizeof(scan_buf))) {
        char *line = strtok(scan_buf, "\n");
        int count = 0;
        while (line && count < 8) {
            char in_use[8] = "", ssid[128] = "", sig[16] = "", sec[64] = "";
            char *colon1 = strchr(line, ':');
            if (colon1) {
                *colon1 = '\0';
                strncpy(in_use, line, sizeof(in_use) - 1);
                char *colon2 = strchr(colon1 + 1, ':');
                if (colon2) {
                    *colon2 = '\0';
                    strncpy(ssid, colon1 + 1, sizeof(ssid) - 1);
                    char *colon3 = strchr(colon2 + 1, ':');
                    if (colon3) {
                        *colon3 = '\0';
                        strncpy(sig, colon2 + 1, sizeof(sig) - 1);
                        strncpy(sec, colon3 + 1, sizeof(sec) - 1);
                    }
                }
            }
            if (ssid[0] != '\0') {
                char sub_buf[128];
                snprintf(sub_buf, sizeof(sub_buf), "Signal: %s%%  •  Security: %s", sig, sec[0] ? sec : "Open");

                GtkWidget *btn = gtk_button_new_with_label("Connect");
                gtk_widget_add_css_class(btn, "btn-primary");
                g_signal_connect(btn, "clicked", G_CALLBACK(on_wifi_connect_clicked), g_strdup(ssid));

                const char *icon = (strstr(sec, "WPA") || strstr(sec, "WEP")) ? "network-wireless-encrypted-symbolic" : "network-wireless-symbolic";
                ui_add_row(c_nets, ssid, sub_buf, btn, icon, "badge-wifi");
                count++;
            }
            line = strtok(NULL, "\n");
        }
        if (count == 0) {
            ui_add_row(c_nets, "No Wi-Fi Networks Found", "Ensure Wi-Fi is enabled and in range", NULL, "network-wireless-offline-symbolic", "badge-wifi");
        }
    } else {
        ui_add_row(c_nets, "Scanning for Wi-Fi Networks...", "Please wait a moment", NULL, "network-wireless-symbolic", "badge-wifi");
    }

    return page;
}

// -------------------------------------------------------------
// PAGE: BLUETOOTH
// -------------------------------------------------------------

static void on_bt_power_toggled(bool active, gpointer user_data) {
    (void)user_data;
    if (active) run_cmd_async("bluetoothctl power on");
    else run_cmd_async("bluetoothctl power off");
}

static void on_bt_disc_toggled(bool active, gpointer user_data) {
    (void)user_data;
    if (active) run_cmd_async("bluetoothctl discoverable on");
    else run_cmd_async("bluetoothctl discoverable off");
}

static void on_bt_device_action(GtkButton *btn, gpointer user_data) {
    (void)btn;
    const char *action_and_mac = (const char *)user_data;
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "bluetoothctl %s >/dev/null 2>&1 &", action_and_mac);
    run_cmd_async(cmd);
}

typedef struct {
    char *card;
    char *dev_name;
    char **profiles;
    char **labels;
    int count;
} bt_codec_ui_t;

static void free_bt_codec_ui(gpointer data) {
    bt_codec_ui_t *s = (bt_codec_ui_t *)data;
    if (!s) return;
    g_free(s->card);
    g_free(s->dev_name);
    for (int i = 0; i < s->count; i++) {
        g_free(s->profiles[i]);
        g_free(s->labels[i]);
    }
    g_free(s->profiles);
    g_free(s->labels);
    g_free(s);
}

static void on_bt_codec_selected(int idx, gpointer ud) {
    bt_codec_ui_t *s = (bt_codec_ui_t *)ud;
    if (!s || idx < 0 || idx >= s->count) return;
    char cmd[256];
    snprintf(cmd, sizeof(cmd), "pactl set-card-profile \"%s\" \"%s\" 2>/dev/null",
             s->card, s->profiles[idx]);
    run_cmd_async(cmd);
    if (g_status_label) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Codec for %s set to %s", s->dev_name, s->labels[idx]);
        gtk_label_set_text(GTK_LABEL(g_status_label), msg);
    }
}

GtkWidget *build_page_bluetooth(void) {
    GtkWidget *page = ui_page_container("Bluetooth", "Connect wireless headphones, mice, keyboards and accessories.");

    // Power & Discoverable
    char bt_show[1024] = "";
    bool powered = true, disc = false;
    if (run_cmd_capture("bluetoothctl show 2>/dev/null", bt_show, sizeof(bt_show))) {
        powered = (strstr(bt_show, "Powered: yes") != NULL);
        disc = (strstr(bt_show, "Discoverable: yes") != NULL);
    }

    GtkWidget *c_pwr = ui_card(page, NULL);
    GtkWidget *sw_pwr = ui_switch(powered, on_bt_power_toggled, NULL);
    ui_add_row(c_pwr, "Bluetooth Power", "Enable or disable Bluetooth radio adapter", sw_pwr, "bluetooth-symbolic", "badge-bluetooth");

    GtkWidget *sw_disc = ui_switch(disc, on_bt_disc_toggled, NULL);
    ui_add_row(c_pwr, "Discoverable", "Allow other devices to discover this computer", sw_disc, "bluetooth-active-symbolic", "badge-bluetooth");

    // Paired Devices
    GtkWidget *c_devs = ui_card(page, "MY DEVICES");
    char dev_buf[2048] = "";
    int dev_count = 0;
    if (run_cmd_capture("bluetoothctl devices Paired 2>/dev/null || bluetoothctl devices 2>/dev/null", dev_buf, sizeof(dev_buf))) {
        char *line = strtok(dev_buf, "\n");
        while (line && dev_count < 8) {
            if (strncmp(line, "Device ", 7) == 0) {
                char mac[32] = {0};
                char name[128] = {0};
                sscanf(line + 7, "%31s %[^\n]", mac, name);
                if (mac[0] && name[0]) {
                    GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
                    GtkWidget *btn_conn = gtk_button_new_with_label("Connect");
                    gtk_widget_add_css_class(btn_conn, "btn-primary");
                    char *arg_conn = g_strdup_printf("connect %s", mac);
                    g_signal_connect(btn_conn, "clicked", G_CALLBACK(on_bt_device_action), arg_conn);
                    gtk_box_append(GTK_BOX(box), btn_conn);

                    GtkWidget *btn_disc = gtk_button_new_with_label("Disconnect");
                    char *arg_disc = g_strdup_printf("disconnect %s", mac);
                    g_signal_connect(btn_disc, "clicked", G_CALLBACK(on_bt_device_action), arg_disc);
                    gtk_box_append(GTK_BOX(box), btn_disc);

                    GtkWidget *btn_rem = gtk_button_new_with_label("Forget");
                    gtk_widget_add_css_class(btn_rem, "btn-destructive");
                    char *arg_rem = g_strdup_printf("remove %s", mac);
                    g_signal_connect(btn_rem, "clicked", G_CALLBACK(on_bt_device_action), arg_rem);
                    gtk_box_append(GTK_BOX(box), btn_rem);

                    ui_add_row(c_devs, name, mac, box, "audio-headphones-symbolic", "badge-bluetooth");
                    dev_count++;
                }
            }
            line = strtok(NULL, "\n");
        }
    }
    if (dev_count == 0) {
        ui_add_row(c_devs, "No Paired Devices", "Put your Bluetooth device into pairing mode to connect", NULL, "bluetooth-symbolic", "badge-bluetooth");
    }

    // Audio Codecs for connected Bluetooth headphones/headsets
    GtkWidget *c_codecs = ui_card(page, "AUDIO CODECS");
    int codec_dev_count = 0;
    char cards_buf[32768] = {0};
    if (run_cmd_capture("pactl -f json list cards 2>/dev/null", cards_buf, sizeof(cards_buf))) {
        struct json_object *root = json_tokener_parse(cards_buf);
        if (root && json_object_is_type(root, json_type_array)) {
            int len = json_object_array_length(root);
            for (int i = 0; i < len; i++) {
                struct json_object *card = json_object_array_get_idx(root, i);
                struct json_object *jname = NULL, *jactive = NULL, *jprofiles = NULL, *jprops = NULL;
                if (!json_object_object_get_ex(card, "name", &jname)) continue;
                const char *cname = json_object_get_string(jname);
                if (!cname || strncmp(cname, "bluez_card.", 11) != 0) continue;
                if (!json_object_object_get_ex(card, "profiles", &jprofiles) ||
                    !json_object_is_type(jprofiles, json_type_object)) continue;

                const char *active_prof = json_object_object_get_ex(card, "active_profile", &jactive)
                                          ? json_object_get_string(jactive) : "";

                const char *prof_names[16];
                const char *prof_labels[16];
                char label_bufs[16][48];
                int pcnt = 0;
                int sel = 0;

                json_object_object_foreach(jprofiles, key, val) {
                    if (!key || strcmp(key, "off") == 0) continue;
                    struct json_object *javail = NULL;
                    if (json_object_is_type(val, json_type_object) &&
                        json_object_object_get_ex(val, "available", &javail)) {
                        const char *av = json_object_get_string(javail);
                        if (av && strcmp(av, "no") == 0) continue;
                    }
                    if (pcnt < 15) {
                        prof_names[pcnt] = key;
                        if (strcmp(key, "a2dp-sink-ldac") == 0) snprintf(label_bufs[pcnt], 48, "LDAC (High Quality)");
                        else if (strcmp(key, "a2dp-sink-aptx_hd") == 0) snprintf(label_bufs[pcnt], 48, "aptX HD");
                        else if (strcmp(key, "a2dp-sink-aptx_ll") == 0) snprintf(label_bufs[pcnt], 48, "aptX Low Latency");
                        else if (strcmp(key, "a2dp-sink-aptx") == 0) snprintf(label_bufs[pcnt], 48, "aptX");
                        else if (strcmp(key, "a2dp-sink-aac") == 0) snprintf(label_bufs[pcnt], 48, "AAC");
                        else if (strcmp(key, "a2dp-sink-sbc_xq") == 0) snprintf(label_bufs[pcnt], 48, "SBC-XQ");
                        else if (strcmp(key, "a2dp-sink-sbc") == 0) snprintf(label_bufs[pcnt], 48, "SBC");
                        else if (strcmp(key, "a2dp-sink") == 0) snprintf(label_bufs[pcnt], 48, "A2DP (Default)");
                        else if (strcmp(key, "a2dp-auto-prefer-quality") == 0) snprintf(label_bufs[pcnt], 48, "Auto (Prefer Quality)");
                        else if (strcmp(key, "a2dp-auto-prefer-latency") == 0) snprintf(label_bufs[pcnt], 48, "Auto (Low Latency)");
                        else if (strncmp(key, "a2dp-sink-opus", 14) == 0) snprintf(label_bufs[pcnt], 48, "Opus");
                        else if (strcmp(key, "headset-head-unit-cvsd") == 0) snprintf(label_bufs[pcnt], 48, "HFP / Mic (CVSD)");
                        else if (strcmp(key, "headset-head-unit-msbc") == 0) snprintf(label_bufs[pcnt], 48, "HFP / Mic (mSBC)");
                        else if (strcmp(key, "headset-head-unit") == 0) snprintf(label_bufs[pcnt], 48, "HFP / Mic");
                        else snprintf(label_bufs[pcnt], 48, "%s", key);
                        prof_labels[pcnt] = label_bufs[pcnt];
                        if (active_prof && strcmp(key, active_prof) == 0) sel = pcnt;
                        pcnt++;
                    }
                }

                if (pcnt > 1) {
                    const char *dev_title = cname + 11;
                    if (json_object_object_get_ex(card, "properties", &jprops) &&
                        json_object_is_type(jprops, json_type_object)) {
                        struct json_object *jdesc = NULL;
                        if (json_object_object_get_ex(jprops, "device.description", &jdesc) ||
                            json_object_object_get_ex(jprops, "api.bluez5.name", &jdesc)) {
                            const char *dn = json_object_get_string(jdesc);
                            if (dn && dn[0]) dev_title = dn;
                        }
                    }

                    bt_codec_ui_t *st = g_new0(bt_codec_ui_t, 1);
                    st->card = g_strdup(cname);
                    st->dev_name = g_strdup(dev_title);
                    st->count = pcnt;
                    st->profiles = g_new0(char *, pcnt);
                    st->labels = g_new0(char *, pcnt);
                    for (int p = 0; p < pcnt; p++) {
                        st->profiles[p] = g_strdup(prof_names[p]);
                        st->labels[p] = g_strdup(prof_labels[p]);
                    }
                    prof_labels[pcnt] = NULL;

                    GtkWidget *dd = ui_dropdown(prof_labels, pcnt, sel, on_bt_codec_selected, st);
                    g_signal_connect_swapped(dd, "destroy", G_CALLBACK(free_bt_codec_ui), st);
                    ui_add_row(c_codecs, dev_title, "Select Bluetooth audio codec / profile", dd, "audio-headphones-symbolic", "badge-bluetooth");
                    codec_dev_count++;
                }
            }
            json_object_put(root);
        } else if (root) {
            json_object_put(root);
        }
    }
    if (codec_dev_count == 0) {
        ui_add_row(c_codecs, "No Bluetooth Audio Devices", "Connect headphones or a speaker to switch codecs (LDAC, aptX, AAC, SBC)", NULL, "audio-headphones-symbolic", "badge-bluetooth");
    }

    return page;
}

// -------------------------------------------------------------
// PAGE: SOUND
// -------------------------------------------------------------

static void on_sound_vol_changed(double val, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SINK@ %.2f 2>/dev/null || pactl set-sink-volume @DEFAULT_SINK@ %d%% 2>/dev/null",
             val / 100.0, (int)val);
    run_cmd_async(cmd);
}

static void on_sound_mute_changed(bool active, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-mute @DEFAULT_AUDIO_SINK@ %d 2>/dev/null || pactl set-sink-mute @DEFAULT_SINK@ %d 2>/dev/null",
             active ? 1 : 0, active ? 1 : 0);
    run_cmd_async(cmd);
}

static void on_sound_in_vol_changed(double val, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-volume -l 1.0 @DEFAULT_AUDIO_SOURCE@ %.2f 2>/dev/null || pactl set-source-volume @DEFAULT_SOURCE@ %d%% 2>/dev/null",
             val / 100.0, (int)val);
    run_cmd_async(cmd);
}

static void on_sound_in_mute_changed(bool active, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-mute @DEFAULT_AUDIO_SOURCE@ %d 2>/dev/null || pactl set-source-mute @DEFAULT_SOURCE@ %d 2>/dev/null",
             active ? 1 : 0, active ? 1 : 0);
    run_cmd_async(cmd);
}

static void on_sound_test_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    run_cmd_async("canberra-gtk-play -i bell 2>/dev/null || paplay /usr/share/sounds/freedesktop/stereo/bell.oga 2>/dev/null || speaker-test -t sine -f 440 -l 1 >/dev/null 2>&1 &");
}

static void on_set_default_sound_device(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int dev_id = GPOINTER_TO_INT(user_data);
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "wpctl set-default %d 2>/dev/null", dev_id);
    run_cmd_async(cmd);
    if (g_status_label) {
        gtk_label_set_text(GTK_LABEL(g_status_label), "Audio device set");
    }
}

typedef struct {
    GtkWidget *sc_vol;
    GtkWidget *sw_mute;
    GtkWidget *sc_in;
    GtkWidget *sw_in_mute;
} sound_live_t;

static gboolean on_sound_auto_refresh(gpointer user_data) {
    sound_live_t *s = user_data;
    if (!g_stack) return G_SOURCE_CONTINUE;
    const char *vis = gtk_stack_get_visible_child_name(GTK_STACK(g_stack));
    if (!vis || strcmp(vis, "sound") != 0) return G_SOURCE_CONTINUE;

    char buf[128] = "";
    g_ui_syncing = true;
    if (run_cmd_capture("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", buf, sizeof(buf))) {
        double v = 0.0;
        if (sscanf(buf, "Volume: %lf", &v) == 1) {
            double pct = v * 100.0;
            if (fabs(gtk_range_get_value(GTK_RANGE(s->sc_vol)) - pct) >= 1.0)
                gtk_range_set_value(GTK_RANGE(s->sc_vol), pct);
            gtk_switch_set_active(GTK_SWITCH(s->sw_mute), strstr(buf, "[MUTED]") != NULL);
        }
    }
    if (run_cmd_capture("wpctl get-volume @DEFAULT_AUDIO_SOURCE@ 2>/dev/null", buf, sizeof(buf))) {
        double v = 0.0;
        if (sscanf(buf, "Volume: %lf", &v) == 1) {
            double pct = v * 100.0;
            if (fabs(gtk_range_get_value(GTK_RANGE(s->sc_in)) - pct) >= 1.0)
                gtk_range_set_value(GTK_RANGE(s->sc_in), pct);
            gtk_switch_set_active(GTK_SWITCH(s->sw_in_mute), strstr(buf, "[MUTED]") != NULL);
        }
    }
    g_ui_syncing = false;
    return G_SOURCE_CONTINUE;
}

GtkWidget *build_page_sound(void) {
    GtkWidget *page = ui_page_container("Sound", "Configure speaker volume, microphones, and audio output devices.");

    double cur_vol = 50.0;
    bool is_muted = false;
    char vol_buf[128] = "";
    if (run_cmd_capture("wpctl get-volume @DEFAULT_AUDIO_SINK@ 2>/dev/null", vol_buf, sizeof(vol_buf))) {
        double v = 0.0;
        if (sscanf(vol_buf, "Volume: %lf", &v) == 1) {
            cur_vol = v * 100.0;
            is_muted = (strstr(vol_buf, "[MUTED]") != NULL);
        }
    }

    double cur_in_vol = 65.0;
    bool is_in_muted = false;
    char in_vol_buf[128] = "";
    if (run_cmd_capture("wpctl get-volume @DEFAULT_AUDIO_SOURCE@ 2>/dev/null", in_vol_buf, sizeof(in_vol_buf))) {
        double v = 0.0;
        if (sscanf(in_vol_buf, "Volume: %lf", &v) == 1) {
            cur_in_vol = v * 100.0;
            is_in_muted = (strstr(in_vol_buf, "[MUTED]") != NULL);
        }
    }

    // Output Card
    GtkWidget *c_out = ui_card(page, "OUTPUT & SPEAKERS");
    GtkWidget *sc_vol = ui_scale(cur_vol, 0.0, 100.0, 1.0, 0, on_sound_vol_changed, NULL);
    ui_add_row(c_out, "Output Volume", "Master system playback volume", sc_vol, "audio-volume-high-symbolic", "badge-sound");

    GtkWidget *sw_mute = ui_switch(is_muted, on_sound_mute_changed, NULL);
    ui_add_row(c_out, "Mute Audio", "Mute all sound output immediately", sw_mute, "audio-volume-muted-symbolic", "badge-sound");

    GtkWidget *btn_test = gtk_button_new_with_label("Play Alert Sound");
    gtk_widget_add_css_class(btn_test, "btn-primary");
    g_signal_connect(btn_test, "clicked", G_CALLBACK(on_sound_test_clicked), NULL);
    ui_add_row(c_out, "Sound Test", "Verify audio playback and speaker balance", btn_test, "audio-speakers-symbolic", "badge-sound");

    // Output Devices Card
    GtkWidget *c_sinks = ui_card(page, "OUTPUT DEVICES");

    // Input Card
    GtkWidget *c_in = ui_card(page, "INPUT & MICROPHONE");
    GtkWidget *sc_in = ui_scale(cur_in_vol, 0.0, 100.0, 1.0, 0, on_sound_in_vol_changed, NULL);
    ui_add_row(c_in, "Microphone Volume", "Default recording and microphone input level", sc_in, "audio-input-microphone-symbolic", "badge-sound");

    GtkWidget *sw_in_mute = ui_switch(is_in_muted, on_sound_in_mute_changed, NULL);
    ui_add_row(c_in, "Mute Microphone", "Silence input microphone stream", sw_in_mute, "audio-input-microphone-symbolic", "badge-sound");

    sound_live_t *sl = g_new0(sound_live_t, 1);
    sl->sc_vol = sc_vol;
    sl->sw_mute = sw_mute;
    sl->sc_in = sc_in;
    sl->sw_in_mute = sw_in_mute;
    g_timeout_add(2000, on_sound_auto_refresh, sl);

    // Input Devices Card
    GtkWidget *c_sources = ui_card(page, "INPUT DEVICES");

    // Parse wpctl status for sinks and sources
    char st_buf[8192] = "";
    if (run_cmd_capture("wpctl status 2>/dev/null", st_buf, sizeof(st_buf))) {
        char *line = strtok(st_buf, "\n");
        int section = 0; // 1 = Sinks, 2 = Sources
        int sink_count = 0, source_count = 0;

        while (line) {
            char clean[256];
            strncpy(clean, line, sizeof(clean) - 1);
            clean[sizeof(clean) - 1] = '\0';

            if (strstr(clean, "Sinks:")) {
                section = 1;
            } else if (strstr(clean, "Sources:")) {
                section = 2;
            } else if (strstr(clean, "Filters:") || strstr(clean, "Streams:") || strstr(clean, "Video")) {
                section = 0;
            } else if (section != 0) {
                // Check if line contains a device: e.g. " │  *   60. Built-in Audio Analog Stereo        [vol: 0.06]"
                char *dot = strchr(clean, '.');
                if (dot && dot > clean) {
                    bool is_def = (strchr(clean, '*') != NULL);
                    // Find digit before dot
                    char *p = dot - 1;
                    while (p >= clean && (*p == ' ' || *p == '*' || *p == '|')) p--;
                    char *num_end = p + 1;
                    while (p >= clean && *p >= '0' && *p <= '9') p--;
                    char *num_start = p + 1;

                    if (num_start < num_end) {
                        int dev_id = atoi(num_start);
                        char *name_start = dot + 1;
                        while (*name_start == ' ') name_start++;
                        char dev_name[128] = "";
                        strncpy(dev_name, name_start, sizeof(dev_name) - 1);
                        char *bracket = strchr(dev_name, '[');
                        if (bracket) *bracket = '\0';
                        // Trim trailing spaces
                        size_t nlen = strlen(dev_name);
                        while (nlen > 0 && dev_name[nlen - 1] == ' ') dev_name[--nlen] = '\0';

                        if (dev_name[0]) {
                            GtkWidget *ctrl;
                            if (is_def) {
                                ctrl = gtk_label_new("Default");
                                gtk_widget_add_css_class(ctrl, "connected-pill");
                            } else {
                                ctrl = gtk_button_new_with_label("Use Device");
                                g_signal_connect(ctrl, "clicked", G_CALLBACK(on_set_default_sound_device), GINT_TO_POINTER(dev_id));
                            }

                            if (section == 1) {
                                ui_add_row(c_sinks, dev_name, "PipeWire Audio Output", ctrl, "audio-speakers-symbolic",
                                           is_def ? "badge-sound" : "badge-about");
                                sink_count++;
                            } else if (section == 2) {
                                ui_add_row(c_sources, dev_name, "PipeWire Audio Input", ctrl, "audio-input-microphone-symbolic",
                                           is_def ? "badge-wifi" : "badge-about");
                                source_count++;
                            }
                        }
                    }
                }
            }
            line = strtok(NULL, "\n");
        }

        if (sink_count == 0) {
            ui_add_row(c_sinks, "Default Output Device", "Active system sink", NULL, "audio-speakers-symbolic", "badge-sound");
        }
        if (source_count == 0) {
            ui_add_row(c_sources, "Default Input Device", "Active system source", NULL, "audio-input-microphone-symbolic", "badge-wifi");
        }
    }

    return page;
}

// -------------------------------------------------------------
// PAGE: DISPLAYS
// -------------------------------------------------------------

static void on_brightness_changed(double val, gpointer user_data) {
    (void)user_data;
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "brightnessctl set %d%% 2>/dev/null", (int)val);
    run_cmd_async(cmd);
}

static void on_night_light_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.night_light = active;
    gsettings_set_bool("org.gnome.settings-daemon.plugins.color", "night-light-enabled", active);
}

static void on_night_light_temp_changed(double val, gpointer user_data) {
    (void)user_data;
    g_config.night_light_temp = (int)val;
    gsettings_set_int("org.gnome.settings-daemon.plugins.color", "night-light-temperature", (int)val);
}

static void on_ui_scale_changed(int idx, gpointer user_data) {
    (void)idx; (void)user_data;
    if (g_status_label) {
        static const char *const scales[] = {"100%", "125%", "150%", "200%"};
        if (idx >= 0 && idx < 4) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Display scale set to %s", scales[idx]);
            gtk_label_set_text(GTK_LABEL(g_status_label), msg);
        }
    }
}

static gboolean on_disp_auto_refresh(gpointer user_data) {
    GtkWidget *sc_br = GTK_WIDGET(user_data);
    if (!g_stack || !sc_br) return G_SOURCE_CONTINUE;
    const char *vis = gtk_stack_get_visible_child_name(GTK_STACK(g_stack));
    if (!vis || strcmp(vis, "display") != 0) return G_SOURCE_CONTINUE;

    char br_buf[128] = "";
    if (run_cmd_capture("brightnessctl -m 2>/dev/null", br_buf, sizeof(br_buf))) {
        char *pct_str = strrchr(br_buf, ',');
        if (pct_str) {
            int p = atoi(pct_str + 1);
            if (p >= 5 && p <= 100 && fabs(gtk_range_get_value(GTK_RANGE(sc_br)) - p) >= 1.0) {
                g_ui_syncing = true;
                gtk_range_set_value(GTK_RANGE(sc_br), p);
                g_ui_syncing = false;
            }
        }
    }
    return G_SOURCE_CONTINUE;
}

GtkWidget *build_page_display(void) {
    GtkWidget *page = ui_page_container("Displays", "Screen resolution, brightness, Night Light and display scaling.");

    double cur_br = 80.0;
    char br_buf[128] = "";
    if (run_cmd_capture("brightnessctl -m 2>/dev/null", br_buf, sizeof(br_buf))) {
        char *pct_str = strrchr(br_buf, ',');
        if (pct_str) {
            int p = atoi(pct_str + 1);
            if (p > 0 && p <= 100) cur_br = p;
        }
    }

    GtkWidget *c_disp = ui_card(page, "SCREEN BRIGHTNESS & RESOLUTION");
    GtkWidget *sc_br = ui_scale(cur_br, 5.0, 100.0, 1.0, 0, on_brightness_changed, NULL);
    ui_add_row(c_disp, "Screen Brightness", "Adjust built-in panel backlighting", sc_br, "display-brightness-symbolic", "badge-display");
    g_timeout_add(2000, on_disp_auto_refresh, sc_br);

    // Dynamic Display Resolution modes
    glob_t globbuf;
    char *modes[32] = {NULL};
    int mode_count = 0;
    if (glob("/sys/class/drm/*/modes", 0, NULL, &globbuf) == 0) {
        for (size_t i = 0; i < globbuf.gl_pathc && mode_count < 30; i++) {
            FILE *f = fopen(globbuf.gl_pathv[i], "r");
            if (f) {
                char mline[64];
                while (fgets(mline, sizeof(mline), f) && mode_count < 30) {
                    char *nl = strchr(mline, '\n');
                    if (nl) *nl = '\0';
                    if (mline[0]) {
                        bool exists = false;
                        for (int k = 0; k < mode_count; k++) {
                            if (strcmp(modes[k], mline) == 0) { exists = true; break; }
                        }
                        if (!exists) {
                            modes[mode_count++] = g_strdup(mline);
                        }
                    }
                }
                fclose(f);
            }
        }
        globfree(&globbuf);
    }
    if (mode_count == 0) {
        modes[0] = g_strdup("1920x1080");
        modes[1] = g_strdup("1366x768");
        modes[2] = g_strdup("1280x720");
        mode_count = 3;
    }
    modes[mode_count] = NULL;

    GtkWidget *mode_dd = ui_dropdown((const char *const *)modes, mode_count, 0, NULL, NULL);
    ui_add_row(c_disp, "Display Resolution", "Active monitor video resolution mode", mode_dd, "video-display-symbolic", "badge-display");

    // Night Light Card
    GtkWidget *c_nl = ui_card(page, "NIGHT LIGHT");
    bool nl_active = g_config.night_light;
    GtkWidget *sw_nl = ui_switch(nl_active, on_night_light_toggled, NULL);
    ui_add_row(c_nl, "Night Light", "Makes screen colours warmer to help prevent eye strain", sw_nl, "weather-clear-night-symbolic", "badge-display");

    int cur_temp = g_config.night_light_temp;
    GtkWidget *sc_temp = ui_scale(cur_temp >= 1700 && cur_temp <= 6500 ? cur_temp : 3500, 1700.0, 5000.0, 100.0, 0, on_night_light_temp_changed, NULL);
    gtk_widget_set_size_request(sc_temp, 160, -1);
    ui_add_row(c_nl, "Color Temperature", "Warmer colours reduce blue light emission", sc_temp, "preferences-system-symbolic", "badge-display");

    // Display Scaling Card
    GtkWidget *c_scale = ui_card(page, "DISPLAY SCALING");
    static const char *const SCALING_OPTIONS[] = { "100% (Standard)", "125%", "150%", "200% (HiDPI / Retina)", NULL };
    GtkWidget *dd_scale = ui_dropdown(SCALING_OPTIONS, 4, 0, on_ui_scale_changed, NULL);
    ui_add_row(c_scale, "UI Scale Factor", "Enlarge interface items for higher DPI screens", dd_scale, "zoom-fit-best-symbolic", "badge-display");

    return page;
}

// -------------------------------------------------------------
// PAGE: WORKSPACES
// -------------------------------------------------------------

static GtkWidget *g_ws_cards_box = NULL;
static GtkWidget *g_ws_spin = NULL;

static void refresh_workspace_cards(void);

static void on_ws_spin_changed(GtkSpinButton *spin, gpointer user_data) {
    (void)user_data;
    int count = gtk_spin_button_get_value_as_int(spin);
    if (count < 1) count = 1;
    if (count > 16) count = 16;
    if (count != g_config.num_workspaces) {
        g_config.num_workspaces = count;
        refresh_workspace_cards();
        settings_schedule_save();
    }
}

static void on_delete_space_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    if (g_config.num_workspaces > 1) {
        g_config.num_workspaces--;
        if (g_ws_spin) gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_ws_spin), g_config.num_workspaces);
        refresh_workspace_cards();
        settings_schedule_save();
    }
}

static void on_add_space_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    if (g_config.num_workspaces < 16) {
        g_config.num_workspaces++;
        if (g_ws_spin) gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_ws_spin), g_config.num_workspaces);
        refresh_workspace_cards();
        settings_schedule_save();
    }
}

static void refresh_workspace_cards(void) {
    if (!g_ws_cards_box) return;
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(g_ws_cards_box)) != NULL) {
        gtk_box_remove(GTK_BOX(g_ws_cards_box), child);
    }

    int count = g_config.num_workspaces;
    if (count < 1) count = 1;
    if (count > 16) count = 16;

    for (int i = 1; i <= count; i++) {
        GtkWidget *c = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        gtk_widget_add_css_class(c, "workspace-card");
        gtk_widget_set_size_request(c, 130, 110);

        GtkWidget *top_row = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *icon = gtk_image_new_from_icon_name("video-display-symbolic");
        gtk_box_append(GTK_BOX(top_row), icon);

        char title_buf[32];
        snprintf(title_buf, sizeof(title_buf), "Space %d", i);
        GtkWidget *lbl_title = gtk_label_new(title_buf);
        gtk_label_set_xalign(GTK_LABEL(lbl_title), 0.0f);
        gtk_widget_add_css_class(lbl_title, "title");
        gtk_widget_set_hexpand(lbl_title, TRUE);
        gtk_box_append(GTK_BOX(top_row), lbl_title);
        gtk_box_append(GTK_BOX(c), top_row);

        GtkWidget *sub = gtk_label_new(i == 1 ? "Primary Desktop" : "Virtual Desktop");
        gtk_label_set_xalign(GTK_LABEL(sub), 0.0f);
        gtk_widget_add_css_class(sub, "subtitle");
        gtk_box_append(GTK_BOX(c), sub);

        GtkWidget *bottom_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 4);
        gtk_widget_set_vexpand(bottom_box, TRUE);
        gtk_widget_set_valign(bottom_box, GTK_ALIGN_END);

        if (count > 1) {
            GtkWidget *btn_del = gtk_button_new_with_label("Delete");
            gtk_widget_add_css_class(btn_del, "btn-destructive");
            g_signal_connect(btn_del, "clicked", G_CALLBACK(on_delete_space_clicked), NULL);
            gtk_box_append(GTK_BOX(bottom_box), btn_del);
        } else {
            GtkWidget *lbl_min = gtk_label_new("Primary");
            gtk_widget_add_css_class(lbl_min, "subtitle");
            gtk_box_append(GTK_BOX(bottom_box), lbl_min);
        }
        gtk_box_append(GTK_BOX(c), bottom_box);

        gtk_box_append(GTK_BOX(g_ws_cards_box), c);
    }

    if (count < 16) {
        GtkWidget *c_add = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
        gtk_widget_add_css_class(c_add, "workspace-card-add");
        gtk_widget_set_size_request(c_add, 120, 110);
        gtk_widget_set_valign(c_add, GTK_ALIGN_CENTER);

        GtkWidget *btn_plus = gtk_button_new_with_label("+ Add Space");
        gtk_widget_add_css_class(btn_plus, "btn-primary");
        gtk_widget_set_valign(btn_plus, GTK_ALIGN_CENTER);
        gtk_widget_set_vexpand(btn_plus, TRUE);
        g_signal_connect(btn_plus, "clicked", G_CALLBACK(on_add_space_clicked), NULL);
        gtk_box_append(GTK_BOX(c_add), btn_plus);

        gtk_box_append(GTK_BOX(g_ws_cards_box), c_add);
    }
}

static void on_autofocus_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.workspace_auto_focus = active;
}

static void on_tiling_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.tiling_enabled = active;
}

static void on_tiling_gap_changed(double val, gpointer user_data) {
    (void)user_data;
    g_config.tiling_gap = (int)val;
}

GtkWidget *build_page_workspaces(void) {
    GtkWidget *page = ui_page_container("Workspaces", "Configure virtual workspaces, add or delete spaces, and customize desktop switching.");

    // Workspace Count Card
    GtkWidget *c_cnt = ui_card(page, "WORKSPACE COUNT");
    int cur_ws = g_config.num_workspaces > 0 ? g_config.num_workspaces : 4;
    g_ws_spin = gtk_spin_button_new_with_range(1, 16, 1);
    gtk_spin_button_set_value(GTK_SPIN_BUTTON(g_ws_spin), cur_ws);
    g_signal_connect(g_ws_spin, "value-changed", G_CALLBACK(on_ws_spin_changed), NULL);
    ui_add_row(c_cnt, "Number of Spaces", "Choose between 1 and 16 virtual desktops", g_ws_spin, "view-grid-symbolic", "badge-workspaces");

    // Spaces Overview Card
    GtkWidget *c_visual = ui_card(page, "SPACES OVERVIEW");
    GtkWidget *scroll = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_AUTOMATIC, GTK_POLICY_NEVER);
    gtk_scrolled_window_set_propagate_natural_width(GTK_SCROLLED_WINDOW(scroll), FALSE);
    gtk_scrolled_window_set_min_content_width(GTK_SCROLLED_WINDOW(scroll), 100);
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll), 140);

    g_ws_cards_box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 12);
    gtk_widget_set_margin_top(g_ws_cards_box, 8);
    gtk_widget_set_margin_bottom(g_ws_cards_box, 12);
    gtk_widget_set_margin_start(g_ws_cards_box, 4);
    gtk_widget_set_margin_end(g_ws_cards_box, 4);

    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll), g_ws_cards_box);
    gtk_box_append(GTK_BOX(c_visual), scroll);

    refresh_workspace_cards();

    // Window Tiling Card
    GtkWidget *c_tile = ui_card(page, "WINDOW TILING (HYPRLAND STYLE)");
    GtkWidget *sw_tile = ui_switch(g_config.tiling_enabled, on_tiling_toggled, NULL);
    ui_add_row(c_tile, "Dynamic Window Tiling",
               "Automatically arrange windows in a Hyprland-style Dwindle spiral layout (off by default). Press Super + V to float/tile, or Super + Drag to swap tiles.",
               sw_tile, "view-grid-symbolic", "badge-workspaces");

    GtkWidget *sc_gap = ui_scale(g_config.tiling_gap >= 0 ? g_config.tiling_gap : 10, 0, 32, 1, 0, on_tiling_gap_changed, NULL);
    ui_add_row(c_tile, "Tiling Window Gaps", "Spacing in pixels between tiled windows and screen edges (0–32 px)",
               sc_gap, "preferences-system-windows-symbolic", "badge-appearance");

    // Focus Card
    GtkWidget *c_focus = ui_card(page, "WINDOW FOCUS");
    GtkWidget *sw_af = ui_switch(g_config.workspace_auto_focus, on_autofocus_toggled, NULL);
    ui_add_row(c_focus, "Auto-Focus on Space Switch", "Automatically focus the frontmost window when switching between workspaces",
               sw_af, "preferences-system-windows-symbolic", "badge-workspaces");

    // Navigation Guide Card
    GtkWidget *c_nav = ui_card(page, "GESTURES & NAVIGATION");
    ui_add_row(c_nav, "Trackpad Switching", "Swipe left or right with 3 fingers to move smoothly between adjacent workspaces", NULL, "input-touchpad-symbolic", "badge-gestures");
    ui_add_row(c_nav, "Mission Control", "Swipe up with 3 fingers to view all active workspaces in the top Spaces bar", NULL, "view-grid-symbolic", "badge-workspaces");
    ui_add_row(c_nav, "Keyboard Navigation", "Use Ctrl + Alt + Left/Right arrows to instantly switch workspaces", NULL, "input-keyboard-symbolic", "badge-keyboard");

    return page;
}

// -------------------------------------------------------------
// PAGE: MOUSE & TOUCHPAD
// -------------------------------------------------------------

static void on_tp_tap_to_click(bool active, gpointer user_data) {
    (void)user_data;
    gsettings_set_bool("org.gnome.desktop.peripherals.touchpad", "tap-to-click", active);
}

static void on_natural_scroll_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.natural_scroll = active;
    gsettings_set_bool("org.gnome.desktop.peripherals.touchpad", "natural-scroll", active);
}

static void on_dwt_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.disable_while_typing = active;
    gsettings_set_bool("org.gnome.desktop.peripherals.touchpad", "disable-while-typing", active);
}

static void on_touchpad_speed_changed(double val, gpointer user_data) {
    (void)user_data;
    gsettings_set_double("org.gnome.desktop.peripherals.touchpad", "speed", val);
    g_config.sensitivity = 1.0 + val;
}

static void on_mouse_speed_changed(double val, gpointer user_data) {
    (void)user_data;
    gsettings_set_double("org.gnome.desktop.peripherals.mouse", "speed", val);
}

static void on_mouse_left_handed_toggled(bool active, gpointer user_data) {
    (void)user_data;
    gsettings_set_bool("org.gnome.desktop.peripherals.mouse", "left-handed", active);
}

static void on_mouse_natural_scroll_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.mouse_natural_scroll = active;
    gsettings_set_bool("org.gnome.desktop.peripherals.mouse", "natural-scroll", active);
}

static void on_smooth_wheel_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.smooth_wheel_scroll = active;
}

static void on_mouse_accel_changed(int idx, gpointer user_data) {
    (void)user_data;
    const char *mode = (idx == 1) ? "flat" : (idx == 2) ? "adaptive" : "default";
    gsettings_set_string("org.gnome.desktop.peripherals.mouse", "accel-profile", mode);
}

GtkWidget *build_page_mouse(void) {
    GtkWidget *page = ui_page_container("Mouse & Touchpad", "Pointer speed, natural scrolling, tap-to-click and gesture acceleration.");

    // Touchpad Card
    GtkWidget *c_tp = ui_card(page, "TOUCHPAD");

    bool tap = gsettings_get_bool("org.gnome.desktop.peripherals.touchpad", "tap-to-click", true);
    GtkWidget *sw_tap = ui_switch(tap, on_tp_tap_to_click, NULL);
    ui_add_row(c_tp, "Tap to Click", "Tap with one finger to click, two fingers to right-click", sw_tap, "input-mouse-symbolic", "badge-mouse");

    GtkWidget *sw_nat = ui_switch(g_config.natural_scroll, on_natural_scroll_toggled, NULL);
    ui_add_row(c_tp, "Natural Scrolling (Touchpad)", "Content tracks finger movement directly (reverse direction)", sw_nat, "input-mouse-symbolic", "badge-mouse");

    double tp_speed = gsettings_get_double("org.gnome.desktop.peripherals.touchpad", "speed", 0.0);
    GtkWidget *sc_tp_speed = ui_scale(tp_speed, -1.0, 1.0, 0.05, 2, on_touchpad_speed_changed, NULL);
    ui_add_row(c_tp, "Tracking Speed", "Adjust cursor motion sensitivity and precision", sc_tp_speed, "preferences-system-symbolic", "badge-mouse");

    GtkWidget *sw_dwt = ui_switch(g_config.disable_while_typing, on_dwt_toggled, NULL);
    ui_add_row(c_tp, "Lock While Typing", "Prevent accidental palm taps while working on the keyboard", sw_dwt, "input-keyboard-symbolic", "badge-mouse");

    // Physical Mouse Card
    GtkWidget *c_mouse = ui_card(page, "PHYSICAL MOUSE");

    double m_speed = gsettings_get_double("org.gnome.desktop.peripherals.mouse", "speed", 0.0);
    GtkWidget *sc_m_speed = ui_scale(m_speed, -1.0, 1.0, 0.05, 2, on_mouse_speed_changed, NULL);
    ui_add_row(c_mouse, "Mouse Speed", "Primary pointer tracking velocity", sc_m_speed, "input-mouse-symbolic", "badge-mouse");

    bool left_handed = gsettings_get_bool("org.gnome.desktop.peripherals.mouse", "left-handed", false);
    GtkWidget *sw_left = ui_switch(left_handed, on_mouse_left_handed_toggled, NULL);
    ui_add_row(c_mouse, "Left-Handed Mouse", "Swap primary left and right click buttons", sw_left, "input-mouse-symbolic", "badge-mouse");

    GtkWidget *sw_mouse_nat = ui_switch(g_config.mouse_natural_scroll, on_mouse_natural_scroll_toggled, NULL);
    ui_add_row(c_mouse, "Natural Scrolling (Mouse)", "Invert physical mouse wheel scroll direction independently from touchpad", sw_mouse_nat, "input-mouse-symbolic", "badge-mouse");

    GtkWidget *sw_wheel = ui_switch(g_config.smooth_wheel_scroll, on_smooth_wheel_toggled, NULL);
    ui_add_row(c_mouse, "Smooth Mouse Wheel Scroll", "Kinetic inertia for mouse wheel (auto-paused in locked-pointer games)", sw_wheel, "input-mouse-symbolic", "badge-mouse");

    static const char *const ACCEL_MODES[] = { "Default", "Flat (No Acceleration)", "Adaptive", NULL };
    char *cur_accel = gsettings_get_string("org.gnome.desktop.peripherals.mouse", "accel-profile", "default");
    int accel_idx = (strcmp(cur_accel, "flat") == 0) ? 1 : (strcmp(cur_accel, "adaptive") == 0) ? 2 : 0;
    g_free(cur_accel);

    GtkWidget *dd_accel = ui_dropdown(ACCEL_MODES, 3, accel_idx, on_mouse_accel_changed, NULL);
    ui_add_row(c_mouse, "Acceleration Profile", "Control pointer acceleration curves", dd_accel, "preferences-system-symbolic", "badge-mouse");

    return page;
}

// -------------------------------------------------------------
// PAGE: KEYBOARD
// -------------------------------------------------------------

static void on_layout_changed(const char *text, gpointer user_data) {
    (void)user_data;
    strncpy(g_config.kb_layout, text, sizeof(g_config.kb_layout) - 1);
}

static void on_variant_changed(const char *text, gpointer user_data) {
    (void)user_data;
    strncpy(g_config.kb_variant, text, sizeof(g_config.kb_variant) - 1);
}

static void on_model_changed(const char *text, gpointer user_data) {
    (void)user_data;
    strncpy(g_config.kb_model, text, sizeof(g_config.kb_model) - 1);
}

static void on_options_changed(const char *text, gpointer user_data) {
    (void)user_data;
    strncpy(g_config.kb_options, text, sizeof(g_config.kb_options) - 1);
}

static void on_key_repeat_delay_changed(double val, gpointer user_data) {
    (void)user_data;
    gsettings_set_int("org.gnome.desktop.peripherals.keyboard", "delay", (int)val);
}

static void on_key_repeat_interval_changed(double val, gpointer user_data) {
    (void)user_data;
    gsettings_set_int("org.gnome.desktop.peripherals.keyboard", "repeat-interval", (int)val);
}

static GtkWidget *g_custom_shortcuts_card = NULL;

static void on_remove_custom_shortcut_clicked(GtkButton *btn, gpointer user_data);
static void rebuild_custom_shortcuts_list(void);

static void on_remove_custom_shortcut_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    if (idx < 0 || idx >= g_config.custom_shortcuts_count) return;

    for (int i = idx; i < g_config.custom_shortcuts_count - 1; i++) {
        g_config.custom_shortcuts[i] = g_config.custom_shortcuts[i + 1];
    }
    g_config.custom_shortcuts_count--;
    memset(&g_config.custom_shortcuts[g_config.custom_shortcuts_count], 0, sizeof(custom_shortcut_t));

    settings_schedule_save();
    rebuild_custom_shortcuts_list();
}

static void rebuild_custom_shortcuts_list(void) {
    if (!g_custom_shortcuts_card) return;

    GtkWidget *child = gtk_widget_get_first_child(g_custom_shortcuts_card);
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(GTK_BOX(g_custom_shortcuts_card), child);
        child = next;
    }

    if (g_config.custom_shortcuts_count == 0) {
        ui_add_row(g_custom_shortcuts_card, "No Custom Shortcuts", "Use the form below to configure custom hotkeys.", NULL, "input-keyboard-symbolic", "badge-keyboard");
        return;
    }

    for (int i = 0; i < g_config.custom_shortcuts_count; i++) {
        GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_set_valign(ctrl, GTK_ALIGN_CENTER);

        GtkWidget *slbl = gtk_label_new(g_config.custom_shortcuts[i].combo);
        gtk_widget_add_css_class(slbl, "mono");
        gtk_box_append(GTK_BOX(ctrl), slbl);

        GtkWidget *btn_del = gtk_button_new_with_label("Delete");
        gtk_widget_add_css_class(btn_del, "btn-destructive");
        g_signal_connect(btn_del, "clicked", G_CALLBACK(on_remove_custom_shortcut_clicked), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(ctrl), btn_del);

        char sub[320];
        snprintf(sub, sizeof(sub), "Command: %s", g_config.custom_shortcuts[i].command);
        ui_add_row(g_custom_shortcuts_card, g_config.custom_shortcuts[i].name, sub, ctrl, "input-keyboard-symbolic", "badge-keyboard");
    }
}

typedef struct {
    GtkWidget *en_name;
    GtkWidget *en_combo;
    GtkWidget *en_cmd;
} shortcut_form_t;

static void on_add_custom_shortcut_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    shortcut_form_t *form = (shortcut_form_t *)user_data;
    if (!form) return;

    const char *name = gtk_editable_get_text(GTK_EDITABLE(form->en_name));
    const char *combo = gtk_editable_get_text(GTK_EDITABLE(form->en_combo));
    const char *cmd = gtk_editable_get_text(GTK_EDITABLE(form->en_cmd));

    if (!combo || !*combo || !cmd || !*cmd) return;
    if (g_config.custom_shortcuts_count >= MAX_CUSTOM_SHORTCUTS) return;

    int idx = g_config.custom_shortcuts_count++;
    snprintf(g_config.custom_shortcuts[idx].name, sizeof(g_config.custom_shortcuts[0].name),
             "%s", (name && *name) ? name : cmd);
    snprintf(g_config.custom_shortcuts[idx].combo, sizeof(g_config.custom_shortcuts[0].combo),
             "%s", combo);
    snprintf(g_config.custom_shortcuts[idx].command, sizeof(g_config.custom_shortcuts[0].command),
             "%s", cmd);

    settings_schedule_save();

    gtk_editable_set_text(GTK_EDITABLE(form->en_name), "");
    gtk_editable_set_text(GTK_EDITABLE(form->en_combo), "");
    gtk_editable_set_text(GTK_EDITABLE(form->en_cmd), "");

    rebuild_custom_shortcuts_list();
}

GtkWidget *build_page_keyboard(void) {
    GtkWidget *page = ui_page_container("Keyboard", "Configure layout, input sources, key repeat delays and system shortcuts.");

    // Input Sources & Layout Card
    GtkWidget *c_layout = ui_card(page, "INPUT SOURCES & LAYOUT");
    GtkWidget *en_lay = ui_entry(g_config.kb_layout[0] ? g_config.kb_layout : "us,ua", "e.g. us,ua", on_layout_changed, NULL);
    ui_add_row(c_layout, "Layouts", "Comma separated XKB layouts, e.g. us,ua", en_lay, "input-keyboard-symbolic", "badge-keyboard");

    GtkWidget *en_var = ui_entry(g_config.kb_variant, "e.g. ,winkeysenhanced", on_variant_changed, NULL);
    ui_add_row(c_layout, "Variants", "One variant per layout, e.g. ,winkeysenhanced", en_var, "preferences-system-symbolic", "badge-keyboard");

    GtkWidget *en_mod = ui_entry(g_config.kb_model[0] ? g_config.kb_model : "pc105", "Usually pc105", on_model_changed, NULL);
    ui_add_row(c_layout, "Model", "Hardware keyboard model definition", en_mod, "input-keyboard-symbolic", "badge-keyboard");

    GtkWidget *en_opt = ui_entry(g_config.kb_options, "e.g. grp:alt_shift_toggle", on_options_changed, NULL);
    ui_add_row(c_layout, "Options", "XKB options for layout switching", en_opt, "preferences-system-symbolic", "badge-keyboard");

    // Key Repeat Card
    GtkWidget *c_repeat = ui_card(page, "KEY REPEAT");
    int cur_delay = gsettings_get_int("org.gnome.desktop.peripherals.keyboard", "delay", 500);
    GtkWidget *sc_delay = ui_scale(cur_delay >= 150 && cur_delay <= 1000 ? cur_delay : 500, 150.0, 1000.0, 25.0, 0, on_key_repeat_delay_changed, NULL);
    ui_add_row(c_repeat, "Repeat Delay", "Delay until repeated key strokes begin (ms)", sc_delay, "preferences-system-symbolic", "badge-keyboard");

    int cur_rep = gsettings_get_int("org.gnome.desktop.peripherals.keyboard", "repeat-interval", 30);
    GtkWidget *sc_rep = ui_scale(cur_rep >= 10 && cur_rep <= 100 ? cur_rep : 30, 10.0, 100.0, 5.0, 0, on_key_repeat_interval_changed, NULL);
    ui_add_row(c_repeat, "Repeat Interval", "Speed at which keys repeat while held down (ms)", sc_rep, "preferences-system-symbolic", "badge-keyboard");

    // Custom Shortcuts Card
    GtkWidget *c_custom = ui_card(page, "CUSTOM KEYBOARD SHORTCUTS");
    g_custom_shortcuts_card = c_custom;
    rebuild_custom_shortcuts_list();

    // Add Custom Shortcut Card
    GtkWidget *c_add = ui_card(page, "ADD CUSTOM SHORTCUT");
    shortcut_form_t *form = g_new0(shortcut_form_t, 1);

    form->en_name = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(form->en_name), "e.g. Browser, File Manager, Music");
    gtk_widget_set_hexpand(form->en_name, FALSE);
    gtk_widget_set_size_request(form->en_name, 220, -1);
    ui_add_row(c_add, "Shortcut Name", "Friendly title for this shortcut action", form->en_name, "document-properties-symbolic", "badge-keyboard");

    form->en_combo = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(form->en_combo), "e.g. Super+Return, Ctrl+Alt+T, Super+B");
    gtk_widget_set_hexpand(form->en_combo, FALSE);
    gtk_widget_set_size_request(form->en_combo, 220, -1);
    ui_add_row(c_add, "Key Combination", "Modifiers (Super, Ctrl, Alt, Shift) + Key", form->en_combo, "preferences-desktop-keyboard-shortcuts-symbolic", "badge-keyboard");

    form->en_cmd = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(form->en_cmd), "e.g. foot, firefox, nautilus, btop");
    gtk_widget_set_hexpand(form->en_cmd, FALSE);
    gtk_widget_set_size_request(form->en_cmd, 220, -1);
    ui_add_row(c_add, "Command", "Application executable or shell command to run", form->en_cmd, "utilities-terminal-symbolic", "badge-keyboard");

    GtkWidget *btn_add = gtk_button_new_with_label("+ Add Shortcut");
    gtk_widget_add_css_class(btn_add, "btn-primary");
    g_signal_connect(btn_add, "clicked", G_CALLBACK(on_add_custom_shortcut_clicked), form);
    g_signal_connect(form->en_name, "activate", G_CALLBACK(on_add_custom_shortcut_clicked), form);
    g_signal_connect(form->en_combo, "activate", G_CALLBACK(on_add_custom_shortcut_clicked), form);
    g_signal_connect(form->en_cmd, "activate", G_CALLBACK(on_add_custom_shortcut_clicked), form);

    ui_add_row(c_add, "Save Shortcut", "Register and activate this hotkey across AuraDE", btn_add, "emblem-default-symbolic", "badge-keyboard");

    // System & Gesture Shortcuts Reference Card
    GtkWidget *c_shortcuts = ui_card(page, "SYSTEM & GESTURE SHORTCUTS (BUILT-IN)");
    static const struct { const char *name; const char *shortcut; } SHORTCUTS[] = {
        { "Switch Layout", "Super + Space" },
        { "Toggle Floating (Tiling)", "Super + V" },
        { "Mission Control", "Swipe 3 fingers Up · F3" },
        { "App Exposé", "Swipe 3 fingers Down" },
        { "Switch Workspaces", "Swipe 3 fingers Left / Right" },
        { "Launchpad", "Pinch 4 fingers In · F4" },
        { "Show Desktop", "Spread 4 fingers Out" },
        { "Control Center", "Super + C · Click Topbar Pill" },
        { "Full Screenshot", "Print" },
        { "Area Screenshot", "Shift + Print" },
        { "Lock Screen", "Super + L" },
    };
    for (size_t i = 0; i < sizeof(SHORTCUTS) / sizeof(SHORTCUTS[0]); i++) {
        GtkWidget *slbl = gtk_label_new(SHORTCUTS[i].shortcut);
        gtk_widget_add_css_class(slbl, "mono");
        gtk_label_set_wrap(GTK_LABEL(slbl), TRUE);
        gtk_label_set_wrap_mode(GTK_LABEL(slbl), PANGO_WRAP_WORD_CHAR);
        gtk_label_set_ellipsize(GTK_LABEL(slbl), PANGO_ELLIPSIZE_END);
        ui_add_row(c_shortcuts, SHORTCUTS[i].name, NULL, slbl, "input-keyboard-symbolic", "badge-keyboard");
    }

    return page;
}

// -------------------------------------------------------------
// PAGE: APPEARANCE
// -------------------------------------------------------------

static GtkWidget *g_wallpaper_label = NULL;
static GtkWidget *g_win_opacity_box = NULL;

static void on_dark_mode_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.dark_mode = active;
    apply_theme(active);
    gsettings_set_string("org.gnome.desktop.interface", "color-scheme", active ? "prefer-dark" : "prefer-light");
}

static GtkWidget *g_accent_color_btn = NULL;
static gboolean g_updating_accent_btn = FALSE;

static void apply_accent_hex(const char *hex, gboolean update_picker) {
    if (!hex || !hex[0]) return;
    snprintf(g_config.accent_color, sizeof(g_config.accent_color), "%s", hex);
    if (update_picker && g_accent_color_btn) {
        GdkRGBA rgba;
        if (gdk_rgba_parse(&rgba, hex)) {
            g_updating_accent_btn = TRUE;
            gtk_color_dialog_button_set_rgba(GTK_COLOR_DIALOG_BUTTON(g_accent_color_btn), &rgba);
            g_updating_accent_btn = FALSE;
        }
    }
    settings_schedule_save();
}

static void on_accent_color_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    apply_accent_hex((const char *)user_data, TRUE);
}

static void on_custom_accent_rgba_changed(GObject *obj, GParamSpec *pspec, gpointer user_data) {
    (void)pspec;
    (void)user_data;
    if (g_updating_accent_btn) return;
    const GdkRGBA *rgba = gtk_color_dialog_button_get_rgba(GTK_COLOR_DIALOG_BUTTON(obj));
    if (!rgba) return;
    int r = (int)(rgba->red * 255.0 + 0.5);
    int g = (int)(rgba->green * 255.0 + 0.5);
    int b = (int)(rgba->blue * 255.0 + 0.5);
    if (r < 0) r = 0; else if (r > 255) r = 255;
    if (g < 0) g = 0; else if (g > 255) g = 255;
    if (b < 0) b = 0; else if (b > 255) b = 255;
    char hex[16];
    snprintf(hex, sizeof(hex), "#%02X%02X%02X", r, g, b);
    apply_accent_hex(hex, FALSE);
}

static void on_tinted_icons_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.tinted_icons = active;
    settings_schedule_save();
}

#define MAX_CURSOR_THEMES 48
static char g_cursor_theme_buf[MAX_CURSOR_THEMES][64];
static const char *g_cursor_themes[MAX_CURSOR_THEMES + 1];
static int g_cursor_theme_count = 0;

static void scan_cursor_themes(void) {
    g_cursor_theme_count = 0;
    const char *home = getenv("HOME");
    char p1[512] = "", p2[512] = "";
    if (home && *home) {
        snprintf(p1, sizeof(p1), "%s/.local/share/icons", home);
        snprintf(p2, sizeof(p2), "%s/.icons", home);
    }
    const char *dirs[] = { p1, p2, "/usr/local/share/icons", "/usr/share/icons", NULL };
    for (int d = 0; dirs[d]; d++) {
        if (!dirs[d][0]) continue;
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *ent;
        while ((ent = readdir(dir)) != NULL && g_cursor_theme_count < MAX_CURSOR_THEMES) {
            if (ent->d_name[0] == '.') continue;
            if (strcmp(ent->d_name, "default") == 0) continue;
            char cdir[768];
            snprintf(cdir, sizeof(cdir), "%s/%s/cursors", dirs[d], ent->d_name);
            struct stat st;
            if (stat(cdir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;
            bool dup = false;
            for (int i = 0; i < g_cursor_theme_count; i++) {
                if (strcmp(g_cursor_theme_buf[i], ent->d_name) == 0) { dup = true; break; }
            }
            if (!dup) {
                snprintf(g_cursor_theme_buf[g_cursor_theme_count], sizeof(g_cursor_theme_buf[0]), "%s", ent->d_name);
                g_cursor_themes[g_cursor_theme_count] = g_cursor_theme_buf[g_cursor_theme_count];
                g_cursor_theme_count++;
            }
        }
        closedir(dir);
    }
    if (g_cursor_theme_count == 0) {
        static const char *const fallback[] = { "Aura-Circle", "Adwaita" };
        for (int i = 0; i < 2; i++) {
            snprintf(g_cursor_theme_buf[i], sizeof(g_cursor_theme_buf[0]), "%s", fallback[i]);
            g_cursor_themes[i] = g_cursor_theme_buf[i];
        }
        g_cursor_theme_count = 2;
    }
    g_cursor_themes[g_cursor_theme_count] = NULL;
}

static void on_cursor_theme_changed(int idx, gpointer user_data) {
    (void)user_data;
    if (idx >= 0 && idx < g_cursor_theme_count) {
        const char *theme = g_cursor_themes[idx];
        gsettings_set_string("org.gnome.desktop.interface", "cursor-theme", theme);
        snprintf(g_config.cursor_theme, sizeof(g_config.cursor_theme), "%s", theme);
        settings_schedule_save();
        if (g_status_label) {
            char msg[96];
            snprintf(msg, sizeof(msg), "Cursor theme set to %s", theme);
            gtk_label_set_text(GTK_LABEL(g_status_label), msg);
        }
    }
}

static void on_cursor_size_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const int sizes[] = {24, 32, 48, 64};
    if (idx >= 0 && idx < 4) {
        gsettings_set_int("org.gnome.desktop.interface", "cursor-size", sizes[idx]);
        g_config.cursor_size = sizes[idx];
        settings_schedule_save();
        if (g_status_label) {
            char msg[64];
            snprintf(msg, sizeof(msg), "Cursor size set to %dpx", sizes[idx]);
            gtk_label_set_text(GTK_LABEL(g_status_label), msg);
        }
    }
}

static void on_wallpaper_file_chosen(GtkFileDialog *dialog, GAsyncResult *res, gpointer user_data) {
    (void)user_data;
    GFile *file = gtk_file_dialog_open_finish(dialog, res, NULL);
    if (file) {
        char *path = g_file_get_path(file);
        if (path) {
            strncpy(g_config.wallpaper_path, path, sizeof(g_config.wallpaper_path) - 1);
            if (g_wallpaper_label) {
                gtk_label_set_text(GTK_LABEL(g_wallpaper_label), path);
            }
            settings_schedule_save();
            g_free(path);
        }
        g_object_unref(file);
    }
}

static void on_choose_wallpaper_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    GtkFileDialog *dialog = gtk_file_dialog_new();
    gtk_file_dialog_set_title(dialog, "Choose a desktop wallpaper");
    gtk_file_dialog_open(dialog, GTK_WINDOW(g_main_window), NULL, (GAsyncReadyCallback)on_wallpaper_file_chosen, NULL);
}

static void on_clear_wallpaper_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    g_config.wallpaper_path[0] = '\0';
    if (g_wallpaper_label) {
        gtk_label_set_text(GTK_LABEL(g_wallpaper_label), "Built-in dynamic gradient");
    }
    settings_schedule_save();
}

static void on_music_pill_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.music_pill_enabled = active;
}

static void on_music_pill_pos_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const char *const pos_values[] = {"topbar_center", "dock_left", "dock_right", "disabled"};
    if (idx >= 0 && idx < 4) {
        strncpy(g_config.music_pill_position, pos_values[idx], sizeof(g_config.music_pill_position) - 1);
    }
}

static void on_desktop_icons_enabled_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.desktop_icons_enabled = active;
}

static void on_desktop_icon_size_changed(double val, gpointer user_data) {
    (void)user_data;
    g_config.desktop_icon_size = (int)lround(val);
}

static void on_launchpad_style_changed(int idx, gpointer user_data) {
    (void)user_data;
    snprintf(g_config.launchpad_style, sizeof(g_config.launchpad_style), "%s",
             (idx == 1) ? "fullscreen" : "window");
}

static void on_blur_radius_changed(double val, gpointer user_data) { (void)user_data; g_config.blur_radius = (int)lround(val); }
static void on_blur_passes_changed(double val, gpointer user_data) { (void)user_data; g_config.blur_passes = (int)lround(val); }
static void on_blur_saturation_changed(double val, gpointer user_data) { (void)user_data; g_config.blur_saturation = val; }
static void on_glass_light_changed(double val, gpointer user_data) { (void)user_data; g_config.glass_light = val; }
static void on_glass_bezel_changed(double val, gpointer user_data) { (void)user_data; g_config.glass_bezel = val; }
static void on_glass_refraction_changed(double val, gpointer user_data) { (void)user_data; g_config.glass_refraction = val; }

// Running Windows Opacity Helpers
static void populate_running_windows(GtkWidget *card);

typedef struct {
    char app_id[128];
    GtkWidget *scale;
    GtkWidget *label;
} win_rule_ctx_t;

static void on_win_opacity_slider_changed(double val, gpointer user_data) {
    win_rule_ctx_t *ctx = user_data;
    for (int i = 0; i < g_config.window_rules_count; i++) {
        if (strcmp(g_config.window_rules[i].app_id, ctx->app_id) == 0) {
            g_config.window_rules[i].opacity = val;
            char pct[16];
            snprintf(pct, sizeof(pct), "%d%%", (int)(val * 100.0));
            gtk_label_set_text(GTK_LABEL(ctx->label), pct);
            settings_schedule_save();
            return;
        }
    }
    if (g_config.window_rules_count < 64) {
        snprintf(g_config.window_rules[g_config.window_rules_count].app_id,
                 sizeof(g_config.window_rules[0].app_id), "%s", ctx->app_id);
        g_config.window_rules[g_config.window_rules_count].title[0] = '\0';
        g_config.window_rules[g_config.window_rules_count].opacity = val;
        g_config.window_rules_count++;
        char pct[16];
        snprintf(pct, sizeof(pct), "%d%%", (int)(val * 100.0));
        gtk_label_set_text(GTK_LABEL(ctx->label), pct);
        settings_schedule_save();
    }
}

static void on_win_opacity_reset_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    win_rule_ctx_t *ctx = user_data;
    gtk_range_set_value(GTK_RANGE(ctx->scale), 1.0);
    on_win_opacity_slider_changed(1.0, ctx);
}

static void on_win_rule_remove_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    const char *app_id = (const char *)user_data;
    for (int i = 0; i < g_config.window_rules_count; i++) {
        if (strcmp(g_config.window_rules[i].app_id, app_id) == 0) {
            for (int j = i; j < g_config.window_rules_count - 1; j++) {
                g_config.window_rules[j] = g_config.window_rules[j + 1];
            }
            g_config.window_rules_count--;
            settings_schedule_save();
            break;
        }
    }
    if (g_win_opacity_box) {
        populate_running_windows(g_win_opacity_box);
    }
}

static void populate_running_windows(GtkWidget *card) {
    GtkWidget *child;
    while ((child = gtk_widget_get_first_child(card)) != NULL) {
        gtk_box_remove(GTK_BOX(card), child);
    }

    char seen_apps[64][128];
    int seen_count = 0;

    // Load running windows from /tmp/aurade-windows.json
    struct json_object *arr = json_object_from_file("/tmp/aurade-windows.json");
    if (arr && json_object_is_type(arr, json_type_array)) {
        size_t len = json_object_array_length(arr);
        for (size_t i = 0; i < len; i++) {
            struct json_object *obj = json_object_array_get_idx(arr, i);
            if (!obj) continue;
            struct json_object *aid_o, *title_o, *op_o;
            json_object_object_get_ex(obj, "app_id", &aid_o);
            json_object_object_get_ex(obj, "title", &title_o);
            json_object_object_get_ex(obj, "opacity", &op_o);

            const char *aid = aid_o ? json_object_get_string(aid_o) : "";
            const char *title = title_o ? json_object_get_string(title_o) : aid;
            if (!aid[0] && !title[0]) continue;
            const char *app_key = aid[0] ? aid : title;

            bool already_seen = false;
            for (int k = 0; k < seen_count; k++) {
                if (strcmp(seen_apps[k], app_key) == 0) { already_seen = true; break; }
            }
            if (already_seen) continue;
            if (seen_count < 64) {
                strncpy(seen_apps[seen_count++], app_key, 127);
            }

            double cur_op = 1.0;
            for (int r = 0; r < g_config.window_rules_count; r++) {
                if (strcmp(g_config.window_rules[r].app_id, app_key) == 0) {
                    cur_op = g_config.window_rules[r].opacity;
                    break;
                }
            }
            if (op_o && cur_op == 1.0) cur_op = json_object_get_double(op_o);
            if (cur_op < 0.3) cur_op = 1.0;

            win_rule_ctx_t *ctx = g_new0(win_rule_ctx_t, 1);
            strncpy(ctx->app_id, app_key, sizeof(ctx->app_id) - 1);

            GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
            GtkWidget *sc = ui_scale(cur_op, 0.30, 1.00, 0.05, 2, on_win_opacity_slider_changed, ctx);
            ctx->scale = sc;

            char pct_str[16];
            snprintf(pct_str, sizeof(pct_str), "%d%%", (int)(cur_op * 100.0));
            GtkWidget *lbl_pct = gtk_label_new(pct_str);
            gtk_widget_add_css_class(lbl_pct, "mono");
            ctx->label = lbl_pct;

            GtkWidget *btn_rst = gtk_button_new_with_label("Reset");
            gtk_widget_add_css_class(btn_rst, "btn-destructive");
            g_signal_connect(btn_rst, "clicked", G_CALLBACK(on_win_opacity_reset_clicked), ctx);

            gtk_box_append(GTK_BOX(ctrl), sc);
            gtk_box_append(GTK_BOX(ctrl), lbl_pct);
            gtk_box_append(GTK_BOX(ctrl), btn_rst);

            char sub[196];
            snprintf(sub, sizeof(sub), "%s • Running", app_key);
            ui_add_row(card, title[0] ? title : app_key, sub, ctrl, "preferences-system-windows-symbolic", "badge-appearance");
        }
        json_object_put(arr);
    }

    // Also list saved rules that are not currently running
    for (int r = 0; r < g_config.window_rules_count; r++) {
        const char *saved_app = g_config.window_rules[r].app_id;
        if (!saved_app[0]) continue;
        bool already_shown = false;
        for (int k = 0; k < seen_count; k++) {
            if (strcmp(seen_apps[k], saved_app) == 0) { already_shown = true; break; }
        }
        if (already_shown) continue;

        win_rule_ctx_t *ctx = g_new0(win_rule_ctx_t, 1);
        strncpy(ctx->app_id, saved_app, sizeof(ctx->app_id) - 1);

        double cur_op = g_config.window_rules[r].opacity;
        GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
        GtkWidget *sc = ui_scale(cur_op, 0.30, 1.00, 0.05, 2, on_win_opacity_slider_changed, ctx);
        ctx->scale = sc;

        char pct_str[16];
        snprintf(pct_str, sizeof(pct_str), "%d%%", (int)(cur_op * 100.0));
        GtkWidget *lbl_pct = gtk_label_new(pct_str);
        gtk_widget_add_css_class(lbl_pct, "mono");
        ctx->label = lbl_pct;

        GtkWidget *btn_rem = gtk_button_new_with_label("Remove");
        gtk_widget_add_css_class(btn_rem, "btn-destructive");
        g_signal_connect(btn_rem, "clicked", G_CALLBACK(on_win_rule_remove_clicked), g_strdup(saved_app));

        gtk_box_append(GTK_BOX(ctrl), sc);
        gtk_box_append(GTK_BOX(ctrl), lbl_pct);
        gtk_box_append(GTK_BOX(ctrl), btn_rem);

        char sub[196];
        snprintf(sub, sizeof(sub), "%s • (Saved Rule)", saved_app);
        ui_add_row(card, saved_app, sub, ctrl, "preferences-system-windows-symbolic", "badge-appearance");
    }

    if (gtk_widget_get_first_child(card) == NULL) {
        ui_add_row(card, "No Active Application Windows", "Launch applications to adjust per-window opacity", NULL, "view-dual-symbolic", "badge-appearance");
    }
}

GtkWidget *build_page_appearance(void) {
    GtkWidget *page = ui_page_container("Appearance", "Theme, accent colour, cursor styling and desktop wallpaper.");

    // Theme & Colors Card
    GtkWidget *c_theme = ui_card(page, "THEME & COLORS");
    char *live_dark = gsettings_get_string("org.gnome.desktop.interface", "color-scheme", "");
    bool is_dark = (strstr(live_dark, "dark") != NULL) || g_config.dark_mode;
    g_free(live_dark);

    GtkWidget *sw_dark = ui_switch(is_dark, on_dark_mode_toggled, NULL);
    ui_add_row(c_theme, "Dark Mode", "Switch between dark glass and light glass aesthetic", sw_dark, "weather-clear-night-symbolic", "badge-appearance");

    GtkWidget *box_accents = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    static const struct { const char *hex; const char *name; } ACCENTS[] = {
        {"#007AFF", "Blue"},
        {"#AF52DE", "Purple"},
        {"#FF2D55", "Pink"},
        {"#FF9500", "Orange"},
        {"#34C759", "Green"},
        {"#8E8E93", "Graphite"},
    };
    for (size_t i = 0; i < sizeof(ACCENTS)/sizeof(ACCENTS[0]); i++) {
        GtkWidget *b = gtk_button_new_with_label(ACCENTS[i].name);
        g_signal_connect(b, "clicked", G_CALLBACK(on_accent_color_clicked), (gpointer)ACCENTS[i].hex);
        gtk_box_append(GTK_BOX(box_accents), b);
    }
    GtkColorDialog *color_dlg = gtk_color_dialog_new();
    gtk_color_dialog_set_title(color_dlg, "Custom Accent Colour");
    gtk_color_dialog_set_with_alpha(color_dlg, FALSE);
    g_accent_color_btn = gtk_color_dialog_button_new(color_dlg);
    GdkRGBA init_rgba;
    if (!gdk_rgba_parse(&init_rgba, g_config.accent_color[0] ? g_config.accent_color : "#007AFF")) {
        gdk_rgba_parse(&init_rgba, "#007AFF");
    }
    gtk_color_dialog_button_set_rgba(GTK_COLOR_DIALOG_BUTTON(g_accent_color_btn), &init_rgba);
    gtk_widget_set_tooltip_text(g_accent_color_btn, "Choose custom accent colour");
    g_signal_connect(g_accent_color_btn, "notify::rgba", G_CALLBACK(on_custom_accent_rgba_changed), NULL);
    gtk_box_append(GTK_BOX(box_accents), g_accent_color_btn);
    ui_add_row(c_theme, "Accent Colour", "Used for toggles, highlights and Control Center controls", NULL, "applications-graphics-symbolic", "badge-wifi");
    gtk_widget_set_margin_start(box_accents, 56);
    gtk_widget_set_margin_end(box_accents, 16);
    gtk_widget_set_margin_bottom(box_accents, 12);
    gtk_box_append(GTK_BOX(c_theme), box_accents);

    GtkWidget *sw_tinted = ui_switch(g_config.tinted_icons, on_tinted_icons_toggled, NULL);
    ui_add_row(c_theme, "Tinted App Icons", "Stylize Dock, Launchpad and desktop icons with the selected accent colour", sw_tinted, "preferences-desktop-theme-symbolic", "badge-appearance");

    // Cursor Theme & Size Card
    GtkWidget *c_cursor = ui_card(page, "CURSOR & POINTER");
    scan_cursor_themes();
    char *gs_theme = gsettings_get_string("org.gnome.desktop.interface", "cursor-theme", "Aura-Circle");
    const char *cur_theme = g_config.cursor_theme[0] ? g_config.cursor_theme : gs_theme;
    int c_idx = 0;
    for (int i = 0; i < g_cursor_theme_count; i++) {
        if (strcmp(cur_theme, g_cursor_themes[i]) == 0) { c_idx = i; break; }
    }
    g_free(gs_theme);
    GtkWidget *dd_ct = ui_dropdown(g_cursor_themes, g_cursor_theme_count, c_idx, on_cursor_theme_changed, NULL);
    ui_add_row(c_cursor, "Cursor Theme", "Choose the system-wide pointer appearance", dd_ct, "input-mouse-symbolic", "badge-mouse");

    static const char *const CURSOR_SIZES[] = { "24 px", "32 px", "48 px", "64 px", NULL };
    int cur_size = (g_config.cursor_size >= 16) ? g_config.cursor_size
                   : gsettings_get_int("org.gnome.desktop.interface", "cursor-size", 24);
    int s_idx = (cur_size <= 24) ? 0 : (cur_size <= 32) ? 1 : (cur_size <= 48) ? 2 : 3;
    GtkWidget *dd_cs = ui_dropdown(CURSOR_SIZES, 4, s_idx, on_cursor_size_changed, NULL);
    ui_add_row(c_cursor, "Cursor Size", "Scale pointer icon size for readability", dd_cs, "zoom-fit-best-symbolic", "badge-workspaces");

    // Wallpaper Card
    GtkWidget *c_wp = ui_card(page, "DESKTOP WALLPAPER");
    g_wallpaper_label = gtk_label_new(g_config.wallpaper_path[0] ? g_config.wallpaper_path : "Built-in dynamic gradient");
    gtk_widget_add_css_class(g_wallpaper_label, "mono");
    gtk_label_set_ellipsize(GTK_LABEL(g_wallpaper_label), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(g_wallpaper_label), 24);

    GtkWidget *wp_buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget *btn_choose = gtk_button_new_with_label("Choose…");
    gtk_widget_add_css_class(btn_choose, "btn-primary");
    g_signal_connect(btn_choose, "clicked", G_CALLBACK(on_choose_wallpaper_clicked), NULL);
    gtk_box_append(GTK_BOX(wp_buttons), btn_choose);

    GtkWidget *btn_clear = gtk_button_new_with_label("Default");
    g_signal_connect(btn_clear, "clicked", G_CALLBACK(on_clear_wallpaper_clicked), NULL);
    gtk_box_append(GTK_BOX(wp_buttons), btn_clear);

    ui_add_row(c_wp, "Current Image", "Custom image or dynamic wallpaper", g_wallpaper_label, "preferences-desktop-wallpaper-symbolic", "badge-appearance");
    ui_add_row(c_wp, "Wallpaper Source", "Select custom wallpaper file or reset to default", wp_buttons, "folder-pictures-symbolic", "badge-appearance");

    // Music Pill Card
    GtkWidget *c_pill = ui_card(page, "MUSIC PILL (DYNAMIC ISLAND)");
    GtkWidget *sw_mp = ui_switch(g_config.music_pill_enabled, on_music_pill_toggled, NULL);
    ui_add_row(c_pill, "Show Music Pill", "Display an interactive dynamic island music pill when media is playing", sw_mp, "audio-x-generic-symbolic", "badge-sound");

    static const char *const PILL_POSITIONS[] = { "Top Bar (Center)", "Dock (Left)", "Dock (Right)", "Disabled", NULL };
    int pill_idx = (strcmp(g_config.music_pill_position, "dock_left") == 0) ? 1 :
                   (strcmp(g_config.music_pill_position, "dock_right") == 0) ? 2 :
                   (strcmp(g_config.music_pill_position, "disabled") == 0) ? 3 : 0;
    GtkWidget *dd_mp = ui_dropdown(PILL_POSITIONS, 4, pill_idx, on_music_pill_pos_changed, NULL);
    ui_add_row(c_pill, "Pill Placement", "Choose where the Dynamic Island appears (Top Bar Center, Dock Left or Right)", dd_mp, "preferences-system-symbolic", "badge-appearance");

    // Desktop Icons Card
    GtkWidget *c_di = ui_card(page, "DESKTOP ICONS");
    GtkWidget *sw_di = ui_switch(g_config.desktop_icons_enabled, on_desktop_icons_enabled_toggled, NULL);
    ui_add_row(c_di, "Show Desktop Icons", "Display files and folders from ~/Desktop on the wallpaper", sw_di, "user-desktop-symbolic", "badge-appearance");
    GtkWidget *sc_di_sz = ui_scale((double)g_config.desktop_icon_size, 32.0, 96.0, 4.0, 0, on_desktop_icon_size_changed, NULL);
    ui_add_row(c_di, "Icon Size", "Adjust desktop icon size in pixels (32–96 px)", sc_di_sz, "zoom-in-symbolic", "badge-appearance");

    // Launchpad Theme Card
    GtkWidget *c_lp = ui_card(page, "LAUNCHPAD");
    static const char *const LP_STYLES[] = { "Compact Glass Window", "Fullscreen Menu", NULL };
    int lp_idx = (strcmp(g_config.launchpad_style, "fullscreen") == 0) ? 1 : 0;
    GtkWidget *dd_lp = ui_dropdown(LP_STYLES, 2, lp_idx, on_launchpad_style_changed, NULL);
    ui_add_row(c_lp, "Launchpad Theme", "Choose between a floating glass window or classic fullscreen app launcher", dd_lp, "view-app-grid-symbolic", "badge-appearance");

    return page;
}

// -------------------------------------------------------------
// PAGE: BLUR & GLASS
// -------------------------------------------------------------

static void on_elem_opacity_changed(double val, gpointer user_data) {
    glass_element_t *el = (glass_element_t *)user_data;
    if (el) el->opacity = val;
}

static void on_elem_blur_changed(double val, gpointer user_data) {
    glass_element_t *el = (glass_element_t *)user_data;
    if (el) el->blur = val;
}

static void on_elem_liquid_glass_toggled(bool active, gpointer user_data) {
    glass_element_t *el = (glass_element_t *)user_data;
    if (el) el->liquid_glass = active;
}

GtkWidget *build_page_blur_glass(void) {
    GtkWidget *page = ui_page_container("Blur & Glass", "Per-element opacity, frosted blur, Liquid Glass refraction, and optical tuning.");

    GtkWidget *perf_note = gtk_label_new("Blur and liquid glass effects increase GPU load and power consumption. Disable these options on lower-end hardware to maintain smooth performance.");
    gtk_label_set_xalign(GTK_LABEL(perf_note), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(perf_note), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(perf_note), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(perf_note, "subtitle");
    gtk_box_append(GTK_BOX(page), perf_note);

    // Optical Blur Tuning Card
    GtkWidget *c_opt = ui_card(page, "OPTICAL BLUR TUNING");
    GtkWidget *sc_rad = ui_scale(g_config.blur_radius > 0 ? g_config.blur_radius : 3, 1, 8, 1, 0, on_blur_radius_changed, NULL);
    ui_add_row(c_opt, "Diffusion Radius", "Base optical diffusion radius in pixels (1 = crisp, 8 = heavy diffusion)", sc_rad, "preferences-desktop-display-symbolic", "badge-appearance");

    GtkWidget *sc_pass = ui_scale(g_config.blur_passes > 0 ? g_config.blur_passes : 2, 1, 4, 1, 0, on_blur_passes_changed, NULL);
    ui_add_row(c_opt, "Blur Passes", "Number of Kawase downsample / upsample filter iterations (1 = fastest, 4 = smoothest)", sc_pass, "emblem-system-symbolic", "badge-appearance");

    GtkWidget *sc_sat = ui_scale(g_config.blur_saturation > 0.1 ? g_config.blur_saturation : 1.25, 0.50, 2.00, 0.05, 2, on_blur_saturation_changed, NULL);
    ui_add_row(c_opt, "Vibrancy Saturation", "Color vibrance and saturation enhancement for backdrop lighting", sc_sat, "color-management-symbolic", "badge-appearance");

    GtkWidget *sc_light = ui_scale(g_config.glass_light >= 0.0 ? g_config.glass_light : 1.00, 0.00, 4.00, 0.10, 2, on_glass_light_changed, NULL);
    ui_add_row(c_opt, "Glass Effect", "Refractive edge rim, specular crest, and surface sheen on glass elements (0.00 = off, 4.00 = ultra)", sc_light, "weather-clear-symbolic", "badge-appearance");

    GtkWidget *sc_bezel = ui_scale(g_config.glass_bezel >= 4.0 ? g_config.glass_bezel : 28.0, 4.0, 64.0, 2.0, 0, on_glass_bezel_changed, NULL);
    ui_add_row(c_opt, "Glass Distortion Zone", "Width in pixels of the curved refraction band along glass edges (4 = thin, 64 = wide)", sc_bezel, "zoom-in-symbolic", "badge-appearance");

    GtkWidget *sc_refract = ui_scale(g_config.glass_refraction >= 0.0 ? g_config.glass_refraction : 22.0, 0.0, 48.0, 2.0, 0, on_glass_refraction_changed, NULL);
    ui_add_row(c_opt, "Glass Refraction", "Strength of edge lens bending and optical distortion (0 = flat, 48 = extreme)", sc_refract, "applications-graphics-symbolic", "badge-appearance");

    // Per-element Opacity, Blur & Liquid Glass Cards
    struct {
        const char *header;
        const char *icon;
        const char *badge;
        glass_element_t *cfg;
        bool has_liquid_glass;
    } elements[] = {
        { "WINDOWS",               "preferences-system-windows-symbolic",      "badge-appearance", &g_config.glass_windows,            true },
        { "DOCK",                  "view-paged-symbolic",                      "badge-dock",       &g_config.glass_dock,               true },
        { "TOP BAR",               "preferences-desktop-wallpaper-symbolic",   "badge-appearance", &g_config.glass_topbar,             true },
        { "CONTROL CENTER",        "preferences-system-symbolic",              "badge-appearance", &g_config.glass_control_center,     true },
        { "POWER MENU",            "system-shutdown-symbolic",                 "badge-appearance", &g_config.glass_power_menu,         true },
        { "NOTIFICATIONS",         "preferences-system-notifications-symbolic","badge-appearance", &g_config.glass_notifications,      true },
        { "NOTIFICATION CENTER",   "notifications-symbolic",                   "badge-appearance", &g_config.glass_notification_center,true },
        { "VOLUME & BRIGHTNESS OSD","audio-volume-high-symbolic",              "badge-sound",      &g_config.glass_osd,                true },
        { "MUSIC PILL",            "audio-x-generic-symbolic",                 "badge-appearance", &g_config.glass_music_pill,         true },
        { "LOCK SCREEN",           "system-lock-screen-symbolic",              "badge-appearance", &g_config.glass_lockscreen,         false },
        { "LAUNCHPAD",             "view-grid-symbolic",                       "badge-workspaces", &g_config.glass_launchpad,          true },
        { "WORKSPACE OVERVIEW",    "preferences-desktop-display-symbolic",     "badge-appearance", &g_config.glass_workspace_overview, false },
        { "DESKTOP WIDGETS",       "view-app-grid-symbolic",                   "badge-appearance", &g_config.glass_widgets,            true },
    };

    for (size_t i = 0; i < sizeof(elements) / sizeof(elements[0]); i++) {
        GtkWidget *card = ui_card(page, elements[i].header);
        glass_element_t *el = elements[i].cfg;

        GtkWidget *sc_op = ui_scale(el->opacity, 0.0, 1.0, 0.05, 2, on_elem_opacity_changed, el);
        ui_add_row(card, "Opacity", "Background opacity (0.00 = clear, 1.00 = solid)", sc_op, "preferences-color-symbolic", elements[i].badge);

        GtkWidget *sc_bl = ui_scale(el->blur, 0.0, 2.50, 0.05, 2, on_elem_blur_changed, el);
        ui_add_row(card, "Blur Strength", "Frosted backdrop blur intensity (0.00 = disabled)", sc_bl, "preferences-desktop-theme-symbolic", elements[i].badge);

        if (elements[i].has_liquid_glass) {
            GtkWidget *sw_lg = ui_switch(el->liquid_glass, on_elem_liquid_glass_toggled, el);
            ui_add_row(card, "Liquid Glass", "Specular refractive edge rim and hardware vibrancy", sw_lg, "applications-graphics-symbolic", elements[i].badge);
        }
    }

    // Running Windows Opacity Card
    GtkWidget *c_winop = ui_card(page, "RUNNING WINDOWS OPACITY");
    g_win_opacity_box = c_winop;
    populate_running_windows(c_winop);

    return page;
}

// -------------------------------------------------------------
// PAGE: DOCK
// -------------------------------------------------------------

static void on_dock_enabled_toggled(bool active, gpointer user_data) { (void)user_data; g_config.dock_enabled = active; }
static void on_dock_autohide_toggled(bool active, gpointer user_data) { (void)user_data; g_config.dock_autohide = active; }
static void on_dock_intellihide_toggled(bool active, gpointer user_data) { (void)user_data; g_config.dock_intellihide = active; }
static void on_dock_magnification_toggled(bool active, gpointer user_data) { (void)user_data; g_config.dock_magnification = active; }

static void on_dock_size_changed(double val, gpointer user_data) { (void)user_data; g_config.dock_icon_size = (int)val; }
static void on_dock_max_scale_changed(double val, gpointer user_data) { (void)user_data; g_config.dock_max_scale = val; }
static void on_dock_mag_radius_changed(double val, gpointer user_data) { (void)user_data; g_config.dock_mag_radius = val; }

static void on_dock_theme_changed(int idx, gpointer user_data) {
    (void)user_data;
    if (idx == 0) strncpy(g_config.dock_theme, DOCK_THEME_MODERN, sizeof(g_config.dock_theme) - 1);
    else if (idx == 1) strncpy(g_config.dock_theme, DOCK_THEME_TABLE_3D, sizeof(g_config.dock_theme) - 1);
    else if (idx == 2) strncpy(g_config.dock_theme, DOCK_THEME_PLANK, sizeof(g_config.dock_theme) - 1);
}

GtkWidget *build_page_dock(void) {
    GtkWidget *page = ui_page_container("Dock", "Autohide, intellihide, icon sizing, and magnification.");

    // Theme & Style Card
    GtkWidget *c_look = ui_card(page, "THEME & STYLE");
    static const char *const DOCK_THEMES[] = { "Modern Floating Glass Pill", "Classic 3D Glass Shelf (Table)", "Plank Base Shelf", NULL };
    int sel_theme = 0;
    if (strcmp(g_config.dock_theme, DOCK_THEME_TABLE_3D) == 0) sel_theme = 1;
    else if (strcmp(g_config.dock_theme, DOCK_THEME_PLANK) == 0) sel_theme = 2;
    GtkWidget *dd_th = ui_dropdown(DOCK_THEMES, 3, sel_theme, on_dock_theme_changed, NULL);
    ui_add_row(c_look, "Dock Theme", "Choose between modern floating pill, classic 3D glass table shelf, or Plank shelf", dd_th, "preferences-desktop-theme-symbolic", "badge-appearance");

    // Behaviour Card
    GtkWidget *c_behave = ui_card(page, "BEHAVIOUR");
    GtkWidget *sw_en = ui_switch(g_config.dock_enabled, on_dock_enabled_toggled, NULL);
    ui_add_row(c_behave, "Show the Dock", "Display the application dock along the bottom edge", sw_en, "view-paged-symbolic", "badge-dock");

    GtkWidget *sw_ah = ui_switch(g_config.dock_autohide, on_dock_autohide_toggled, NULL);
    ui_add_row(c_behave, "Automatically Hide", "Hide the dock until the pointer reaches the bottom edge", sw_ah, "view-reveal-symbolic", "badge-wifi");

    GtkWidget *sw_ih = ui_switch(g_config.dock_intellihide, on_dock_intellihide_toggled, NULL);
    ui_add_row(c_behave, "Intelligent Autohide", "Hide the dock only when a window overlaps it", sw_ih, "preferences-system-windows-symbolic", "badge-workspaces");

    // Size & Magnification Card
    GtkWidget *c_mag = ui_card(page, "SIZE & MAGNIFICATION");
    GtkWidget *sc_sz = ui_scale(g_config.dock_icon_size >= 32 ? g_config.dock_icon_size : 52, 32, 96, 1, 0, on_dock_size_changed, NULL);
    ui_add_row(c_mag, "Icon Size", "Base icon size in pixels (32–96)", sc_sz, "preferences-system-symbolic", "badge-dock");

    GtkWidget *sw_mag = ui_switch(g_config.dock_magnification, on_dock_magnification_toggled, NULL);
    ui_add_row(c_mag, "Magnification", "Grow icons under the pointer", sw_mag, "zoom-in-symbolic", "badge-dock");

    GtkWidget *sc_max = ui_scale(g_config.dock_max_scale >= 1.0 ? g_config.dock_max_scale : 1.5, 1.0, 2.2, 0.05, 2, on_dock_max_scale_changed, NULL);
    ui_add_row(c_mag, "Maximum Scale", "How large an icon grows under the pointer", sc_max, "zoom-fit-best-symbolic", "badge-dock");

    GtkWidget *sc_rad = ui_scale(g_config.dock_mag_radius >= 40.0 ? g_config.dock_mag_radius : 120.0, 40, 300, 5, 0, on_dock_mag_radius_changed, NULL);
    ui_add_row(c_mag, "Magnification Range", "Radius of the magnification hump in pixels", sc_rad, "preferences-system-symbolic", "badge-dock");

    // Dynamic Island / Music Pill Card
    GtkWidget *c_music = ui_card(page, "MUSIC PILL (DYNAMIC ISLAND)");
    GtkWidget *sw_mp = ui_switch(g_config.music_pill_enabled, on_music_pill_toggled, NULL);
    ui_add_row(c_music, "Show Music Pill", "Display an interactive dynamic island music pill when media is playing", sw_mp, "audio-x-generic-symbolic", "badge-sound");

    static const char *const PILL_POSITIONS[] = { "Top Bar (Center)", "Dock (Left)", "Dock (Right)", "Disabled", NULL };
    int pill_idx = (strcmp(g_config.music_pill_position, "dock_left") == 0) ? 1 :
                   (strcmp(g_config.music_pill_position, "dock_right") == 0) ? 2 :
                   (strcmp(g_config.music_pill_position, "disabled") == 0) ? 3 : 0;
    GtkWidget *dd_mp = ui_dropdown(PILL_POSITIONS, 4, pill_idx, on_music_pill_pos_changed, NULL);
    ui_add_row(c_music, "Pill Placement", "Choose where the Dynamic Island appears (Top Bar Center, Dock Left or Right)", dd_mp, "preferences-system-symbolic", "badge-appearance");

    return page;
}

// -------------------------------------------------------------
// PAGE: GESTURES
// -------------------------------------------------------------

static void on_gesture_3_up(int idx, gpointer user_data) { (void)user_data; g_config.swipe_up_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_down(int idx, gpointer user_data) { (void)user_data; g_config.swipe_down_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_left(int idx, gpointer user_data) { (void)user_data; g_config.swipe_left_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_right(int idx, gpointer user_data) { (void)user_data; g_config.swipe_right_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_pin(int idx, gpointer user_data) { (void)user_data; g_config.pinch_in_3.type = dropdown_index_to_action(idx); }
static void on_gesture_3_pout(int idx, gpointer user_data) { (void)user_data; g_config.pinch_out_3.type = dropdown_index_to_action(idx); }

static void on_gesture_4_up(int idx, gpointer user_data) { (void)user_data; g_config.swipe_up_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_down(int idx, gpointer user_data) { (void)user_data; g_config.swipe_down_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_left(int idx, gpointer user_data) { (void)user_data; g_config.swipe_left_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_right(int idx, gpointer user_data) { (void)user_data; g_config.swipe_right_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_pin(int idx, gpointer user_data) { (void)user_data; g_config.pinch_in_4.type = dropdown_index_to_action(idx); }
static void on_gesture_4_pout(int idx, gpointer user_data) { (void)user_data; g_config.pinch_out_4.type = dropdown_index_to_action(idx); }

static void on_gesture_edge_rt(int idx, gpointer user_data) { (void)user_data; g_config.edge_swipe_right.type = dropdown_index_to_action(idx); }
static void on_nc_side_changed(int idx, gpointer user_data) { (void)user_data; g_config.notif_center_left = (idx == 1); }

static void on_spring_stiff_changed(double val, gpointer user_data) { (void)user_data; g_config.spring.stiffness = val; }
static void on_spring_damp_changed(double val, gpointer user_data) { (void)user_data; g_config.spring.damping = val; }
static void on_spring_mass_changed(double val, gpointer user_data) { (void)user_data; g_config.spring.mass = val; }
static void on_gest_sens_changed(double val, gpointer user_data) { (void)user_data; g_config.sensitivity = val; }
static void on_gest_snap_changed(double val, gpointer user_data) { (void)user_data; g_config.snap_threshold = val; }
static void on_gest_deadzone_changed(double val, gpointer user_data) { (void)user_data; g_config.deadzone_px = val; }
static void on_gest_flick_changed(double val, gpointer user_data) { (void)user_data; g_config.flick_velocity_threshold = val; }
static void on_gest_rubber_changed(double val, gpointer user_data) { (void)user_data; g_config.rubber_band_limit = val; }

typedef struct {
    GtkWidget *bar;
    GtkWidget *lbl_fingers;
    GtkWidget *lbl_gesture;
    int fd;
} telemetry_ui_t;

static gboolean on_telemetry_socket_data(GIOChannel *source, GIOCondition cond, gpointer user_data) {
    (void)source;
    telemetry_ui_t *t = user_data;
    if (cond & (G_IO_HUP | G_IO_ERR)) return FALSE;

    char buf[1024];
    ssize_t n = read(t->fd, buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = '\0';
        char *line = strtok(buf, "\n");
        while (line) {
            struct json_object *obj = json_tokener_parse(line);
            if (obj) {
                struct json_object *fingers_obj, *gesture_obj, *prog_obj;
                if (json_object_object_get_ex(obj, "fingers", &fingers_obj) &&
                    json_object_object_get_ex(obj, "gesture", &gesture_obj) &&
                    json_object_object_get_ex(obj, "progress", &prog_obj)) {
                    int fingers = json_object_get_int(fingers_obj);
                    const char *gest = json_object_get_string(gesture_obj);
                    double prog = json_object_get_double(prog_obj);
                    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(t->bar), prog > 1.0 ? 1.0 : (prog < 0.0 ? 0.0 : prog));

                    char f_txt[32], g_txt[64];
                    snprintf(f_txt, sizeof(f_txt), "Fingers: %d", fingers);
                    snprintf(g_txt, sizeof(g_txt), "Gesture: %s", gest);
                    gtk_label_set_text(GTK_LABEL(t->lbl_fingers), f_txt);
                    gtk_label_set_text(GTK_LABEL(t->lbl_gesture), g_txt);
                }
                json_object_put(obj);
            }
            line = strtok(NULL, "\n");
        }
    }
    return TRUE;
}

GtkWidget *build_page_gestures(void) {
    GtkWidget *page = ui_page_container("Gestures", "Touchpad trackpad swipes, pinches, edge gestures, and physics tuning.");

    // Three-finger gestures
    GtkWidget *c_3f = ui_card(page, "THREE-FINGER GESTURES");
    GtkWidget *d_up3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_up_3.type), on_gesture_3_up, NULL);
    ui_add_row(c_3f, "Swipe Up", "Three fingers sliding upwards", d_up3, "go-up-symbolic", "badge-gestures");

    GtkWidget *d_dn3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_down_3.type), on_gesture_3_down, NULL);
    ui_add_row(c_3f, "Swipe Down", "Three fingers sliding downwards", d_dn3, "go-down-symbolic", "badge-gestures");

    GtkWidget *d_lf3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_left_3.type), on_gesture_3_left, NULL);
    ui_add_row(c_3f, "Swipe Left", "Three fingers sliding to the left", d_lf3, "go-previous-symbolic", "badge-gestures");

    GtkWidget *d_rt3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_right_3.type), on_gesture_3_right, NULL);
    ui_add_row(c_3f, "Swipe Right", "Three fingers sliding to the right", d_rt3, "go-next-symbolic", "badge-gestures");

    GtkWidget *d_pi3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.pinch_in_3.type), on_gesture_3_pin, NULL);
    ui_add_row(c_3f, "Pinch In", "Thumb and fingers closing inward", d_pi3, "zoom-in-symbolic", "badge-gestures");

    GtkWidget *d_po3 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.pinch_out_3.type), on_gesture_3_pout, NULL);
    ui_add_row(c_3f, "Pinch Out", "Thumb and fingers spreading outward", d_po3, "zoom-out-symbolic", "badge-gestures");

    // Four-finger gestures
    GtkWidget *c_4f = ui_card(page, "FOUR-FINGER GESTURES");
    GtkWidget *d_up4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_up_4.type), on_gesture_4_up, NULL);
    ui_add_row(c_4f, "Swipe Up", "Four fingers sliding upwards", d_up4, "go-up-symbolic", "badge-gestures");

    GtkWidget *d_dn4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_down_4.type), on_gesture_4_down, NULL);
    ui_add_row(c_4f, "Swipe Down", "Four fingers sliding downwards", d_dn4, "go-down-symbolic", "badge-gestures");

    GtkWidget *d_lf4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_left_4.type), on_gesture_4_left, NULL);
    ui_add_row(c_4f, "Swipe Left", "Four fingers sliding to the left", d_lf4, "go-previous-symbolic", "badge-gestures");

    GtkWidget *d_rt4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.swipe_right_4.type), on_gesture_4_right, NULL);
    ui_add_row(c_4f, "Swipe Right", "Four fingers sliding to the right", d_rt4, "go-next-symbolic", "badge-gestures");

    GtkWidget *d_pi4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.pinch_in_4.type), on_gesture_4_pin, NULL);
    ui_add_row(c_4f, "Pinch In", "Thumb and fingers closing inward", d_pi4, "zoom-in-symbolic", "badge-gestures");

    GtkWidget *d_po4 = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.pinch_out_4.type), on_gesture_4_pout, NULL);
    ui_add_row(c_4f, "Pinch Out / Spread", "Thumb and fingers spreading outward", d_po4, "zoom-out-symbolic", "badge-gestures");

    // Edge Gestures Card
    GtkWidget *c_edge = ui_card(page, "EDGE GESTURES");
    GtkWidget *d_ert = ui_dropdown(ACTION_LABELS, GESTURE_ACTIONS_COUNT, action_to_dropdown_index(g_config.edge_swipe_right.type), on_gesture_edge_rt, NULL);
    ui_add_row(c_edge, "Right Edge Swipe", "Swipe inward from the right trackpad edge (Control Center)", d_ert, "go-previous-symbolic", "badge-gestures");

    static const char *const NC_SIDE_LABELS[] = { "Right Edge", "Left Edge" };
    GtkWidget *d_nc_side = ui_dropdown(NC_SIDE_LABELS, 2, g_config.notif_center_left ? 1 : 0, on_nc_side_changed, NULL);
    ui_add_row(c_edge, "Notification Center Swipe Side", "Small edge zone where a 2-finger horizontal swipe slides open Notification Center", d_nc_side, "preferences-system-notifications-symbolic", "badge-gestures");

    // Physics Tuning Card
    GtkWidget *c_phys = ui_card(page, "PHYSICS & SPRINGS");
    GtkWidget *sc_st = ui_scale(g_config.spring.stiffness >= 80.0 ? g_config.spring.stiffness : 280.0, 80.0, 600.0, 10.0, 0, on_spring_stiff_changed, NULL);
    ui_add_row(c_phys, "Spring Stiffness", "Higher values snap back faster with snappier response", sc_st, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_da = ui_scale(g_config.spring.damping >= 0.4 ? g_config.spring.damping : 0.92, 0.40, 1.30, 0.02, 2, on_spring_damp_changed, NULL);
    ui_add_row(c_phys, "Spring Damping", "Ratio of friction. Under 1.0 produces subtle natural overshoot bounce", sc_da, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_ma = ui_scale(g_config.spring.mass >= 0.5 ? g_config.spring.mass : 1.0, 0.5, 3.0, 0.1, 1, on_spring_mass_changed, NULL);
    ui_add_row(c_phys, "Virtual Mass", "Apparent weight of desktop windows during spring simulation", sc_ma, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_gsens = ui_scale(g_config.sensitivity >= 0.3 ? g_config.sensitivity : 1.0, 0.30, 2.50, 0.05, 2, on_gest_sens_changed, NULL);
    ui_add_row(c_phys, "Gesture Sensitivity", "Touchpad tracking speed multiplier for trackpad motions", sc_gsens, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_snap = ui_scale(g_config.snap_threshold >= 0.1 ? g_config.snap_threshold : 0.35, 0.10, 0.70, 0.02, 2, on_gest_snap_changed, NULL);
    ui_add_row(c_phys, "Snap Threshold", "Fraction of screen distance required to commit a gesture transition", sc_snap, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_dead = ui_scale(g_config.deadzone_px >= 1.0 ? g_config.deadzone_px : 8.0, 1.0, 25.0, 1.0, 0, on_gest_deadzone_changed, NULL);
    ui_add_row(c_phys, "Recognition Deadzone", "Ignore accidental micro-movements smaller than this threshold (px)", sc_dead, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_flk = ui_scale(g_config.flick_velocity_threshold >= 150.0 ? g_config.flick_velocity_threshold : 350.0, 150.0, 1500.0, 25.0, 0, on_gest_flick_changed, NULL);
    ui_add_row(c_phys, "Flick Speed Threshold", "Speed required to trigger an instant momentum flick", sc_flk, "preferences-system-symbolic", "badge-gestures");

    GtkWidget *sc_rub = ui_scale(g_config.rubber_band_limit >= 30.0 ? g_config.rubber_band_limit : 180.0, 30.0, 300.0, 10.0, 0, on_gest_rubber_changed, NULL);
    ui_add_row(c_phys, "Rubber-band Limit", "Maximum resistance stretch distance beyond screen bounds (px)", sc_rub, "preferences-system-symbolic", "badge-gestures");

    // Live Telemetry Socket Card
    GtkWidget *c_tel = ui_card(page, "LIVE TOUCHPAD TELEMETRY");
    GtkWidget *t_box = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_margin_top(t_box, 10);
    gtk_widget_set_margin_bottom(t_box, 10);
    gtk_widget_set_margin_start(t_box, 14);
    gtk_widget_set_margin_end(t_box, 14);

    GtkWidget *t_sub = gtk_label_new("Touch the pad with 3 or 4 fingers to inspect live gesture recognition.");
    gtk_widget_add_css_class(t_sub, "subtitle");
    gtk_label_set_xalign(GTK_LABEL(t_sub), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(t_sub), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(t_sub), PANGO_WRAP_WORD_CHAR);
    gtk_box_append(GTK_BOX(t_box), t_sub);

    GtkWidget *stat_lbls = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget *lbl_fin = gtk_label_new("Fingers: —");
    gtk_widget_add_css_class(lbl_fin, "mono");
    gtk_label_set_xalign(GTK_LABEL(lbl_fin), 0.0f);
    gtk_box_append(GTK_BOX(stat_lbls), lbl_fin);

    GtkWidget *lbl_gst = gtk_label_new("Gesture: —");
    gtk_widget_add_css_class(lbl_gst, "mono");
    gtk_label_set_xalign(GTK_LABEL(lbl_gst), 0.0f);
    gtk_widget_set_hexpand(lbl_gst, TRUE);
    gtk_box_append(GTK_BOX(stat_lbls), lbl_gst);
    gtk_box_append(GTK_BOX(t_box), stat_lbls);

    GtkWidget *pbar = gtk_progress_bar_new();
    gtk_widget_set_hexpand(pbar, TRUE);
    gtk_widget_set_valign(pbar, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(t_box), pbar);

    gtk_box_append(GTK_BOX(c_tel), t_box);

    int sock = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0);
    if (sock >= 0) {
        struct sockaddr_un addr;
        memset(&addr, 0, sizeof(addr));
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, "/tmp/aurade-gesture.sock", sizeof(addr.sun_path) - 1);
        if (connect(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            telemetry_ui_t *t = g_new0(telemetry_ui_t, 1);
            t->bar = pbar;
            t->lbl_fingers = lbl_fin;
            t->lbl_gesture = lbl_gst;
            t->fd = sock;
            GIOChannel *chan = g_io_channel_unix_new(sock);
            g_io_add_watch(chan, G_IO_IN | G_IO_HUP, on_telemetry_socket_data, t);
            g_io_channel_unref(chan);
        } else {
            close(sock);
        }
    }

    return page;
}

// -------------------------------------------------------------
// PAGE: ABOUT
// -------------------------------------------------------------

static void on_save_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    settings_save_now();
}

static void on_open_folder_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    run_cmd_async("xdg-open ~/.config/aurade >/dev/null 2>&1 &");
}

static void on_reset_defaults_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    settings_reset_defaults();
}

GtkWidget *build_page_about(void) {
    GtkWidget *page = ui_page_container("About This Computer", "AuraDE — a fluid glass-inspired Wayland desktop environment.");

    char hostname[64] = "AuraDE";
    gethostname(hostname, sizeof(hostname) - 1);

    struct utsname uts;
    memset(&uts, 0, sizeof(uts));
    uname(&uts);

    // Hero Banner (AuraDE About This Computer style)
    GtkWidget *hero = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_widget_add_css_class(hero, "hero-banner");

    GtkWidget *hero_badge = ui_make_badge("computer-symbolic", "badge-wifi", "row-badge");
    gtk_box_append(GTK_BOX(hero), hero_badge);

    GtkWidget *hcol = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
    gtk_widget_set_hexpand(hcol, TRUE);

    char ht_buf[128];
    snprintf(ht_buf, sizeof(ht_buf), "%s • AuraDE Desktop", hostname);
    GtkWidget *ht = gtk_label_new(ht_buf);
    gtk_label_set_xalign(GTK_LABEL(ht), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(ht), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(ht), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(ht, "title");
    gtk_box_append(GTK_BOX(hcol), ht);

    char hs_buf[196];
    snprintf(hs_buf, sizeof(hs_buf), "Arch Linux  •  Wayland Native Compositor  •  Kernel %s", uts.release);
    GtkWidget *hs = gtk_label_new(hs_buf);
    gtk_label_set_xalign(GTK_LABEL(hs), 0.0f);
    gtk_label_set_wrap(GTK_LABEL(hs), TRUE);
    gtk_label_set_wrap_mode(GTK_LABEL(hs), PANGO_WRAP_WORD_CHAR);
    gtk_widget_add_css_class(hs, "subtitle");
    gtk_box_append(GTK_BOX(hcol), hs);
    gtk_box_append(GTK_BOX(hero), hcol);

    GtkWidget *ver_pill = gtk_label_new("AuraDE 2.0");
    gtk_widget_add_css_class(ver_pill, "connected-pill");
    gtk_widget_set_valign(ver_pill, GTK_ALIGN_CENTER);
    gtk_box_append(GTK_BOX(hero), ver_pill);

    gtk_box_append(GTK_BOX(page), hero);

    // Hardware & System Specifications Card
    GtkWidget *c_sys = ui_card(page, "HARDWARE & SYSTEM SPECIFICATIONS");

    char cpu_model[128] = "Unknown Processor";
    FILE *fcpu = fopen("/proc/cpuinfo", "r");
    if (fcpu) {
        char line[256];
        while (fgets(line, sizeof(line), fcpu)) {
            if (strncmp(line, "model name", 10) == 0) {
                char *colon = strchr(line, ':');
                if (colon) {
                    strncpy(cpu_model, colon + 2, sizeof(cpu_model) - 1);
                    char *nl = strchr(cpu_model, '\n');
                    if (nl) *nl = '\0';
                    break;
                }
            }
        }
        fclose(fcpu);
    }

    char ram_str[64] = "Unknown RAM";
    FILE *fmem = fopen("/proc/meminfo", "r");
    if (fmem) {
        char line[256];
        while (fgets(line, sizeof(line), fmem)) {
            if (strncmp(line, "MemTotal:", 9) == 0) {
                long long kb = 0;
                if (sscanf(line + 9, "%lld", &kb) == 1) {
                    snprintf(ram_str, sizeof(ram_str), "%.1f GB", (double)kb / (1024.0 * 1024.0));
                    break;
                }
            }
        }
        fclose(fmem);
    }

    char kver_str[256];
    snprintf(kver_str, sizeof(kver_str), "%s (%s)", uts.release, uts.machine);

    static const struct {
        const char *name;
        const char *val;
        const char *icon;
        const char *badge;
    } SYS_ITEMS[] = {
        { "Computer Name", NULL, "computer-symbolic", "badge-wifi" },
        { "Operating System", "Arch Linux", "applications-system-symbolic", "badge-display" },
        { "Desktop Environment", "AuraDE (Wayland Native)", "preferences-desktop-display-symbolic", "badge-workspaces" },
        { "Kernel Version", NULL, "utilities-terminal-symbolic", "badge-keyboard" },
        { "Processor", NULL, "preferences-system-symbolic", "badge-dock" },
        { "Memory (RAM)", NULL, "drive-harddisk-solidstate-symbolic", "badge-gestures" },
    };

    for (size_t i = 0; i < sizeof(SYS_ITEMS) / sizeof(SYS_ITEMS[0]); i++) {
        const char *val = SYS_ITEMS[i].val;
        if (i == 0) val = hostname;
        else if (i == 3) val = kver_str;
        else if (i == 4) val = cpu_model;
        else if (i == 5) val = ram_str;

        GtkWidget *vl = gtk_label_new(val);
        gtk_widget_add_css_class(vl, "subtitle");
        gtk_label_set_ellipsize(GTK_LABEL(vl), PANGO_ELLIPSIZE_END);
        gtk_label_set_max_width_chars(GTK_LABEL(vl), 28);
        ui_add_row(c_sys, SYS_ITEMS[i].name, NULL, vl, SYS_ITEMS[i].icon, SYS_ITEMS[i].badge);
    }

    // Configuration & Diagnostics Card
    GtkWidget *c_cfg = ui_card(page, "CONFIGURATION & DIAGNOSTICS");
    const char *cfg_path = config_get_default_path();
    GtkWidget *path_lbl = gtk_label_new(cfg_path);
    gtk_widget_add_css_class(path_lbl, "mono");
    gtk_label_set_selectable(GTK_LABEL(path_lbl), TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(path_lbl), PANGO_ELLIPSIZE_MIDDLE);
    gtk_label_set_max_width_chars(GTK_LABEL(path_lbl), 24);

    GtkWidget *buttons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    GtkWidget *save = gtk_button_new_with_label("Save");
    gtk_widget_add_css_class(save, "btn-primary");
    g_signal_connect(save, "clicked", G_CALLBACK(on_save_clicked), NULL);
    gtk_box_append(GTK_BOX(buttons), save);

    GtkWidget *folder = gtk_button_new_with_label("Folder");
    g_signal_connect(folder, "clicked", G_CALLBACK(on_open_folder_clicked), NULL);
    gtk_box_append(GTK_BOX(buttons), folder);

    GtkWidget *reset = gtk_button_new_with_label("Defaults");
    gtk_widget_add_css_class(reset, "btn-destructive");
    g_signal_connect(reset, "clicked", G_CALLBACK(on_reset_defaults_clicked), NULL);
    gtk_box_append(GTK_BOX(buttons), reset);

    ui_add_row(c_cfg, "Configuration File", "JSON configuration live-reloaded by the AuraDE compositor", path_lbl, "document-properties-symbolic", "badge-about");
    ui_add_row(c_cfg, "Profile Actions", "Save, inspect, or reset all AuraDE settings to factory defaults", buttons, "preferences-system-symbolic", "badge-about");

    return page;
}

typedef struct {
    const char *title;
    const char *subtitle;
    const char *icon;
    const char *badge;
    const char *mimes[8];
    bool is_terminal;
} default_app_cat_t;

typedef struct {
    char *title;
    GPtrArray *apps; /* GAppInfo* */
    const char *mimes[8];
    bool is_terminal;
} default_app_state_t;

static void free_default_app_state(gpointer data) {
    default_app_state_t *st = (default_app_state_t *)data;
    if (!st) return;
    if (st->apps) g_ptr_array_unref(st->apps);
    g_free(st->title);
    g_free(st);
}

static void on_default_app_changed(int idx, gpointer user_data) {
    default_app_state_t *st = (default_app_state_t *)user_data;
    if (!st || !st->apps || idx < 0 || (guint)idx >= st->apps->len) return;

    GAppInfo *app = G_APP_INFO(g_ptr_array_index(st->apps, (guint)idx));
    const char *name = g_app_info_get_display_name(app);
    const char *id = g_app_info_get_id(app);

    if (st->is_terminal) {
        if (id) {
            const char *cfg_dir = g_get_user_config_dir();
            g_mkdir_with_parents(cfg_dir, 0755);
            char *path = g_build_filename(cfg_dir, "xdg-terminals.list", NULL);
            g_file_set_contents(path, id, -1, NULL);
            g_free(path);
        }
        const char *exec_bin = g_app_info_get_executable(app);
        if (exec_bin && exec_bin[0]) {
            gsettings_set_string("org.gnome.desktop.default-applications.terminal", "exec", exec_bin);
        }
    } else {
        for (int i = 0; st->mimes[i] != NULL; i++) {
            g_app_info_set_as_default_for_type(app, st->mimes[i], NULL);
        }
    }

    if (g_status_label && name) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Default %s set to %s", st->title, name);
        gtk_label_set_text(GTK_LABEL(g_status_label), msg);
    }
}

static bool app_in_ptr_array(GPtrArray *arr, const char *id) {
    if (!id) return false;
    for (guint i = 0; i < arr->len; i++) {
        GAppInfo *a = G_APP_INFO(g_ptr_array_index(arr, i));
        const char *aid = g_app_info_get_id(a);
        if (aid && strcmp(aid, id) == 0) return true;
    }
    return false;
}

static void add_default_app_row(GtkWidget *card, const default_app_cat_t *cat) {
    GPtrArray *apps = g_ptr_array_new_with_free_func(g_object_unref);
    int selected = 0;

    if (cat->is_terminal) {
        char *cur_term_id = NULL;
        char *list_path = g_build_filename(g_get_user_config_dir(), "xdg-terminals.list", NULL);
        char *contents = NULL;
        if (g_file_get_contents(list_path, &contents, NULL, NULL) && contents) {
            char **lines = g_strsplit(contents, "\n", -1);
            for (int i = 0; lines && lines[i]; i++) {
                char *trimmed = g_strstrip(lines[i]);
                if (trimmed[0] && trimmed[0] != '#') {
                    cur_term_id = g_strdup(trimmed);
                    break;
                }
            }
            g_strfreev(lines);
            g_free(contents);
        }
        g_free(list_path);

        char *gs_exec = gsettings_get_string("org.gnome.desktop.default-applications.terminal", "exec", "");

        GList *all = g_app_info_get_all();
        for (GList *l = all; l != NULL; l = l->next) {
            GAppInfo *app = G_APP_INFO(l->data);
            if (!G_IS_DESKTOP_APP_INFO(app) || !g_app_info_should_show(app)) continue;
            const char *cats = g_desktop_app_info_get_categories(G_DESKTOP_APP_INFO(app));
            if (!cats || !strstr(cats, "TerminalEmulator")) continue;
            const char *id = g_app_info_get_id(app);
            if (!id || app_in_ptr_array(apps, id)) continue;

            if (cur_term_id && strcmp(id, cur_term_id) == 0) {
                selected = (int)apps->len;
            } else if (!cur_term_id && gs_exec && gs_exec[0]) {
                const char *exe = g_app_info_get_executable(app);
                if (exe && g_str_has_suffix(exe, gs_exec)) {
                    selected = (int)apps->len;
                }
            }
            g_ptr_array_add(apps, g_object_ref(app));
        }
        g_list_free_full(all, g_object_unref);
        g_free(cur_term_id);
        g_free(gs_exec);
    } else {
        GAppInfo *def_app = g_app_info_get_default_for_type(cat->mimes[0], FALSE);
        const char *def_id = def_app ? g_app_info_get_id(def_app) : NULL;

        GList *list = g_app_info_get_all_for_type(cat->mimes[0]);
        for (GList *l = list; l != NULL; l = l->next) {
            GAppInfo *app = G_APP_INFO(l->data);
            const char *id = g_app_info_get_id(app);
            if (!id || app_in_ptr_array(apps, id)) continue;
            if (def_id && strcmp(id, def_id) == 0) {
                selected = (int)apps->len;
            }
            g_ptr_array_add(apps, g_object_ref(app));
        }
        g_list_free_full(list, g_object_unref);
        if (def_app) g_object_unref(def_app);
    }

    if (apps->len == 0) {
        g_ptr_array_unref(apps);
        GtkWidget *none_lbl = gtk_label_new("No apps installed");
        gtk_widget_add_css_class(none_lbl, "subtitle");
        ui_add_row(card, cat->title, cat->subtitle, none_lbl, cat->icon, cat->badge);
        return;
    }

    const char **labels = g_new0(const char *, apps->len + 1);
    for (guint i = 0; i < apps->len; i++) {
        GAppInfo *app = G_APP_INFO(g_ptr_array_index(apps, i));
        labels[i] = g_app_info_get_display_name(app);
    }

    default_app_state_t *st = g_new0(default_app_state_t, 1);
    st->title = g_strdup(cat->title);
    st->apps = apps;
    st->is_terminal = cat->is_terminal;
    for (int i = 0; i < 8 && cat->mimes[i]; i++) {
        st->mimes[i] = cat->mimes[i];
    }

    GtkWidget *dd = ui_dropdown(labels, (int)apps->len, selected, on_default_app_changed, st);
    g_signal_connect_swapped(dd, "destroy", G_CALLBACK(free_default_app_state), st);
    g_free(labels);

    ui_add_row(card, cat->title, cat->subtitle, dd, cat->icon, cat->badge);
}

GtkWidget *build_page_default_apps(void) {
    GtkWidget *page = ui_page_container("Default Apps", "Choose preferred applications for files, links, media, and terminal");

    GtkWidget *c_sys = ui_card(page, "System & Internet");
    static const default_app_cat_t SYS_CATS[] = {
        {
            "File Manager",
            "Opens folders and downloads (e.g. Nautilus, Dolphin, Thunar)",
            "system-file-manager-symbolic",
            "badge-wifi",
            { "inode/directory", NULL },
            false
        },
        {
            "Web Browser",
            "Opens web links and HTML documents",
            "web-browser-symbolic",
            "badge-bluetooth",
            { "x-scheme-handler/https", "x-scheme-handler/http", "text/html", "application/xhtml+xml", NULL },
            false
        },
        {
            "Terminal",
            "Default terminal emulator",
            "utilities-terminal-symbolic",
            "badge-keyboard",
            { NULL },
            true
        },
        {
            "Mail Client",
            "Opens mailto: links and email messages",
            "mail-unread-symbolic",
            "badge-sound",
            { "x-scheme-handler/mailto", NULL },
            false
        },
    };
    for (size_t i = 0; i < sizeof(SYS_CATS) / sizeof(SYS_CATS[0]); i++) {
        add_default_app_row(c_sys, &SYS_CATS[i]);
    }

    GtkWidget *c_media = ui_card(page, "Media & Documents");
    static const default_app_cat_t MEDIA_CATS[] = {
        {
            "Video Player",
            "Plays MP4, MKV, WebM, AVI and MOV video files",
            "video-x-generic-symbolic",
            "badge-display",
            { "video/mp4", "video/x-matroska", "video/webm", "video/x-msvideo", "video/quicktime", NULL },
            false
        },
        {
            "Music Player",
            "Plays MP3, FLAC, OGG, WAV and AAC audio files",
            "audio-x-generic-symbolic",
            "badge-sound",
            { "audio/mpeg", "audio/flac", "audio/ogg", "audio/x-wav", "audio/mp4", "audio/aac", NULL },
            false
        },
        {
            "Photo Viewer",
            "Opens PNG, JPEG, WebP, GIF and SVG images",
            "image-x-generic-symbolic",
            "badge-appearance",
            { "image/png", "image/jpeg", "image/webp", "image/gif", "image/bmp", "image/svg+xml", NULL },
            false
        },
        {
            "PDF & Document Viewer",
            "Opens PDF documents",
            "x-office-document-symbolic",
            "badge-workspaces",
            { "application/pdf", NULL },
            false
        },
        {
            "Text & Code Editor",
            "Opens plain text and configuration files",
            "accessories-text-editor-symbolic",
            "badge-mouse",
            { "text/plain", NULL },
            false
        },
        {
            "Archive Manager",
            "Opens ZIP, TAR, GZ, 7Z and RAR archives",
            "package-x-generic-symbolic",
            "badge-dock",
            { "application/zip", "application/x-tar", "application/gzip", "application/x-7z-compressed", "application/vnd.rar", NULL },
            false
        },
    };
    for (size_t i = 0; i < sizeof(MEDIA_CATS) / sizeof(MEDIA_CATS[0]); i++) {
        add_default_app_row(c_media, &MEDIA_CATS[i]);
    }

    return page;
}

static void on_ext_reenable_clicked(GtkButton *btn, gpointer user_data) {
    GtkWidget *status_lbl = GTK_WIDGET(user_data);
    const char *home = getenv("HOME");
    if (home && *home) {
        char path[512];
        snprintf(path, sizeof(path), "%s/.config/aurade/ext_disabled", home);
        unlink(path);
    }
    gtk_widget_set_sensitive(GTK_WIDGET(btn), FALSE);
    gtk_button_set_label(btn, "Re-enabled (Restart DE)");
    if (status_lbl) {
        gtk_label_set_text(GTK_LABEL(status_lbl), "Safe Mode cleared. Restart AuraDE to load extensions.");
    }
}

static void on_ext_open_dir_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    const char *home = getenv("HOME");
    if (home && *home) {
        char cmd[512];
        snprintf(cmd, sizeof(cmd), "mkdir -p '%s/.local/share/aurade/extensions' && xdg-open '%s/.local/share/aurade/extensions' >/dev/null 2>&1 &", home, home);
        run_cmd_async(cmd);
    }
}

GtkWidget *build_page_extensions(void) {
    GtkWidget *page = ui_page_container("Extensions", "Native .so modules that extend AuraDE UI or modify compositor behavior.");

    const char *home = getenv("HOME");
    char flag_path[512] = {0};
    bool safe_mode = false;
    char crash_info[256] = {0};
    if (home && *home) {
        snprintf(flag_path, sizeof(flag_path), "%s/.config/aurade/ext_disabled", home);
        FILE *fp = fopen(flag_path, "r");
        if (fp) {
            safe_mode = true;
            size_t r = fread(crash_info, 1, sizeof(crash_info) - 1, fp);
            crash_info[r] = '\0';
            fclose(fp);
        }
    }

    GtkWidget *c_status = ui_card(page, "EXTENSION RUNTIME");
    if (safe_mode) {
        char msg[320];
        snprintf(msg, sizeof(msg), "All extensions disabled after a crash (%s).",
                 crash_info[0] ? crash_info : "unknown module");
        GtkWidget *btn = gtk_button_new_with_label("Re-enable Extensions");
        gtk_widget_add_css_class(btn, "suggested-action");
        GtkWidget *row = ui_add_row(c_status, "Safe Mode Active", msg, btn,
                                    "dialog-warning-symbolic", "badge-gestures");
        (void)row;
        g_signal_connect(btn, "clicked", G_CALLBACK(on_ext_reenable_clicked), NULL);
    } else {
        GtkWidget *btn_open = gtk_button_new_with_label("Open Folder");
        ui_add_row(c_status, "Extension Engine Active",
                   "Place compiled .so modules in ~/.local/share/aurade/extensions/",
                   btn_open, "application-x-addon-symbolic", "badge-appearance");
        g_signal_connect(btn_open, "clicked", G_CALLBACK(on_ext_open_dir_clicked), NULL);
    }

    GtkWidget *c_list = ui_card(page, "INSTALLED MODULES");
    const char *dirs[2] = { NULL, "/usr/local/share/aurade/extensions" };
    char user_dir[512] = {0};
    if (home && *home) {
        snprintf(user_dir, sizeof(user_dir), "%s/.local/share/aurade/extensions", home);
        dirs[0] = user_dir;
    }

    int found = 0;
    for (int d_idx = 0; d_idx < 2; d_idx++) {
        if (!dirs[d_idx]) continue;
        GDir *dir = g_dir_open(dirs[d_idx], 0, NULL);
        if (!dir) continue;
        const char *name;
        while ((name = g_dir_read_name(dir)) != NULL) {
            if (!g_str_has_suffix(name, ".so")) continue;
            found++;
            GtkWidget *pill = gtk_label_new(safe_mode ? "Disabled (Safe Mode)" : "Enabled");
            gtk_widget_add_css_class(pill, safe_mode ? "disconnected-pill" : "connected-pill");
            ui_add_row(c_list, name, dirs[d_idx], pill, "application-x-addon-symbolic", "badge-appearance");
        }
        g_dir_close(dir);
    }
    if (found == 0) {
        ui_add_row(c_list, "No Extensions Installed",
                   "SDK header: src/ext/aurade_ext.h (compile with gcc -shared -fPIC)",
                   NULL, "emblem-documents-symbolic", "badge-about");
    }

    return page;
}

// -------------------------------------------------------------
// PAGE: BATTERY & POWER
// -------------------------------------------------------------

static long pwr_read_sysfs_long(const char *dir, const char *file) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, file);
    FILE *f = fopen(p, "r");
    if (!f) return -1;
    long v = -1;
    if (fscanf(f, "%ld", &v) != 1) v = -1;
    fclose(f);
    return v;
}

static bool pwr_read_sysfs_str(const char *dir, const char *file, char *out, size_t sz) {
    char p[512];
    snprintf(p, sizeof(p), "%s/%s", dir, file);
    FILE *f = fopen(p, "r");
    if (!f) return false;
    bool ok = (fgets(out, (int)sz, f) != NULL);
    fclose(f);
    if (ok) out[strcspn(out, "\r\n")] = '\0';
    return ok && out[0] != '\0';
}

static bool pwr_find_battery_dir(char *out, size_t sz) {
    GDir *d = g_dir_open("/sys/class/power_supply", 0, NULL);
    if (!d) return false;
    const char *name;
    bool found = false;
    while ((name = g_dir_read_name(d)) != NULL) {
        if (g_str_has_prefix(name, "BAT")) {
            snprintf(out, sz, "/sys/class/power_supply/%s", name);
            found = true;
            break;
        }
    }
    g_dir_close(d);
    return found;
}

static void on_pwr_profile_changed(int idx, gpointer user_data) {
    (void)user_data;
    const char *prof = (idx == 0) ? "power-saver" : (idx == 2 ? "performance" : "balanced");
    char cmd[128];
    snprintf(cmd, sizeof(cmd), "powerprofilesctl set %s 2>/dev/null", prof);
    run_cmd_async(cmd);
}

static void on_pwr_topbar_pct_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.topbar_battery_percent = active;
}

static void on_pwr_low_res_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.low_resources_mode = active;
}

static void on_pwr_low_res_auto_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.low_resources_auto_battery = active;
}

static void on_pwr_charge_limit_changed(int idx, gpointer user_data) {
    const char *bat_dir = (const char *)user_data;
    static const int limits[4] = { 60, 80, 90, 100 };
    if (!bat_dir || idx < 0 || idx > 3) return;
    char cmd[512];
    snprintf(cmd, sizeof(cmd),
             "sh -c 'echo %d > \"%s/charge_control_end_threshold\" 2>/dev/null || "
             "pkexec sh -c \"echo %d > %s/charge_control_end_threshold\"'",
             limits[idx], bat_dir, limits[idx], bat_dir);
    run_cmd_async(cmd);
}

static void on_pwr_dim_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const int vals[6] = { 0, 2, 5, 10, 15, 30 };
    if (idx >= 0 && idx < 6) {
        g_config.power_idle_dim_min = vals[idx];
        gsettings_set_bool("org.gnome.settings-daemon.plugins.power", "idle-dim", vals[idx] > 0);
    }
}

static void on_pwr_lock_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const int vals[7] = { 0, 1, 2, 5, 10, 15, 30 };
    if (idx >= 0 && idx < 7) {
        g_config.power_idle_lock_min = vals[idx];
    }
}

static void on_pwr_suspend_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const int vals[5] = { 0, 10, 15, 30, 60 };
    if (idx >= 0 && idx < 5) {
        g_config.power_idle_suspend_min = vals[idx];
        gsettings_set_int("org.gnome.settings-daemon.plugins.power", "sleep-inactive-battery-timeout", vals[idx] * 60);
    }
}

static void on_pwr_lid_changed(int idx, gpointer user_data) {
    (void)user_data;
    static const char *vals[3] = { "suspend", "lock", "nothing" };
    if (idx >= 0 && idx < 3) {
        strncpy(g_config.power_lid_action, vals[idx], sizeof(g_config.power_lid_action) - 1);
    }
}

static void on_pwr_low_bat_changed(double val, gpointer user_data) {
    (void)user_data;
    g_config.power_low_battery_pct = (int)lround(val);
}

typedef struct {
    GtkWidget *pct_lbl;
    GtkWidget *prog;
    GtkWidget *rate_lbl;
    GtkWidget *health_lbl;
    GtkWidget *dd_prof;
    char bat_dir[256];
} pwr_status_widgets_t;

static void pwr_refresh_status(pwr_status_widgets_t *w) {
    if (!w) return;
    if (w->bat_dir[0] && w->pct_lbl) {
        long cap = pwr_read_sysfs_long(w->bat_dir, "capacity");
        char status[64] = "Unknown";
        pwr_read_sysfs_str(w->bat_dir, "status", status, sizeof(status));

        long p_now = pwr_read_sysfs_long(w->bat_dir, "power_now");
        long e_now = pwr_read_sysfs_long(w->bat_dir, "energy_now");
        long e_full = pwr_read_sysfs_long(w->bat_dir, "energy_full");
        long e_des = pwr_read_sysfs_long(w->bat_dir, "energy_full_design");

        long c_now = pwr_read_sysfs_long(w->bat_dir, "current_now");
        long v_now = pwr_read_sysfs_long(w->bat_dir, "voltage_now");
        long ch_now = pwr_read_sysfs_long(w->bat_dir, "charge_now");
        long ch_full = pwr_read_sysfs_long(w->bat_dir, "charge_full");
        long ch_des = pwr_read_sysfs_long(w->bat_dir, "charge_full_design");
        long cycles = pwr_read_sysfs_long(w->bat_dir, "cycle_count");

        double watts = 0.0;
        if (p_now > 0) watts = (double)p_now / 1e6;
        else if (c_now > 0 && v_now > 0) watts = ((double)c_now / 1e6) * ((double)v_now / 1e6);

        int mins = -1;
        bool charging = (strcmp(status, "Charging") == 0);
        if (strcmp(status, "Discharging") == 0) {
            if (e_now > 0 && p_now > 0) mins = (int)lround(((double)e_now / (double)p_now) * 60.0);
            else if (ch_now > 0 && c_now > 0) mins = (int)lround(((double)ch_now / (double)c_now) * 60.0);
        } else if (charging) {
            if (e_full > e_now && p_now > 0) mins = (int)lround(((double)(e_full - e_now) / (double)p_now) * 60.0);
            else if (ch_full > ch_now && c_now > 0) mins = (int)lround(((double)(ch_full - ch_now) / (double)c_now) * 60.0);
        }

        char pct_buf[64];
        snprintf(pct_buf, sizeof(pct_buf), "%ld%% (%s)", cap >= 0 ? cap : 0, status);
        gtk_label_set_text(GTK_LABEL(w->pct_lbl), pct_buf);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(w->prog), cap >= 0 ? (double)cap / 100.0 : 0.0);

        char rate_buf[128];
        if (watts > 0.2 && mins > 0) {
            int h = mins / 60, m = mins % 60;
            if (h > 0) snprintf(rate_buf, sizeof(rate_buf), "%.1f W • %dh %dm %s", watts, h, m, charging ? "to full" : "remaining");
            else snprintf(rate_buf, sizeof(rate_buf), "%.1f W • %dm %s", watts, m, charging ? "to full" : "remaining");
        } else if (watts > 0.2) {
            snprintf(rate_buf, sizeof(rate_buf), "%.1f W (%s)", watts, status);
        } else {
            snprintf(rate_buf, sizeof(rate_buf), "%s", status);
        }
        gtk_label_set_text(GTK_LABEL(w->rate_lbl), rate_buf);

        int health = -1;
        if (e_full > 0 && e_des > 0) health = (int)lround(100.0 * (double)e_full / (double)e_des);
        else if (ch_full > 0 && ch_des > 0) health = (int)lround(100.0 * (double)ch_full / (double)ch_des);
        if (health > 100) health = 100;

        char hbuf[128];
        if (health >= 0 && cycles > 0) snprintf(hbuf, sizeof(hbuf), "%d%% • %ld cycles", health, cycles);
        else if (health >= 0) snprintf(hbuf, sizeof(hbuf), "%d%% of design capacity", health);
        else snprintf(hbuf, sizeof(hbuf), "Unavailable");
        gtk_label_set_text(GTK_LABEL(w->health_lbl), hbuf);
    }

    if (w->dd_prof) {
        char pbuf[64] = {0};
        if (run_cmd_capture("powerprofilesctl get 2>/dev/null", pbuf, sizeof(pbuf))) {
            guint cur = 1;
            if (strcmp(pbuf, "power-saver") == 0) cur = 0;
            else if (strcmp(pbuf, "performance") == 0) cur = 2;
            if (gtk_drop_down_get_selected(GTK_DROP_DOWN(w->dd_prof)) != cur) {
                g_ui_syncing = true;
                gtk_drop_down_set_selected(GTK_DROP_DOWN(w->dd_prof), cur);
                g_ui_syncing = false;
            }
        }
    }
}

static gboolean on_pwr_auto_refresh(gpointer user_data) {
    if (!g_stack) return G_SOURCE_CONTINUE;
    const char *vis = gtk_stack_get_visible_child_name(GTK_STACK(g_stack));
    if (!vis || strcmp(vis, "power") != 0) return G_SOURCE_CONTINUE;
    pwr_refresh_status((pwr_status_widgets_t *)user_data);
    return G_SOURCE_CONTINUE;
}

static void on_pwr_refresh_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    pwr_refresh_status((pwr_status_widgets_t *)user_data);
}

GtkWidget *build_page_power(void) {
    GtkWidget *page = ui_page_container("Battery & Power", "Battery health, charging telemetry, power profiles, and sleep behavior.");

    char bat_dir[256] = {0};
    bool has_bat = pwr_find_battery_dir(bat_dir, sizeof(bat_dir));
    pwr_status_widgets_t *st = g_new0(pwr_status_widgets_t, 1);

    // 1. Battery Status Card
    GtkWidget *c_stat = ui_card(page, "BATTERY STATUS");
    if (has_bat) {
        strncpy(st->bat_dir, bat_dir, sizeof(st->bat_dir) - 1);

        st->pct_lbl = gtk_label_new("...");
        gtk_widget_add_css_class(st->pct_lbl, "connected-pill");
        ui_add_row(c_stat, "Charge Level", "Current battery percentage and charging state", st->pct_lbl, "battery-full-charged-symbolic", "badge-sound");

        st->prog = gtk_progress_bar_new();
        gtk_widget_set_size_request(st->prog, 140, 8);
        ui_add_row(c_stat, "Charge Bar", "Visual battery charge indicator", st->prog, "battery-good-symbolic", "badge-sound");

        st->rate_lbl = gtk_label_new("...");
        ui_add_row(c_stat, "Charging & Power Draw", "Live wattage and estimated time remaining", st->rate_lbl, "weather-storm-symbolic", "badge-appearance");

        char model[128] = "System Battery";
        char mfg[64] = {0}, mdl[64] = {0};
        bool hm = pwr_read_sysfs_str(bat_dir, "manufacturer", mfg, sizeof(mfg));
        bool hd = pwr_read_sysfs_str(bat_dir, "model_name", mdl, sizeof(mdl));
        if (hm && hd) snprintf(model, sizeof(model), "%s %s", mfg, mdl);
        else if (hd) snprintf(model, sizeof(model), "%s", mdl);

        st->health_lbl = gtk_label_new("...");
        ui_add_row(c_stat, "Battery Health", model, st->health_lbl, "emblem-ok-symbolic", "badge-sound");

        GtkWidget *btn_ref = gtk_button_new_with_label("Refresh");
        ui_add_row(c_stat, "Update Telemetry", "Re-read live power and charging values from sysfs", btn_ref, "view-refresh-symbolic", "badge-appearance");
        g_signal_connect(btn_ref, "clicked", G_CALLBACK(on_pwr_refresh_clicked), st);
    } else {
        ui_add_row(c_stat, "AC Power (No Battery Detected)", "Running on desktop / external power supply", NULL, "ac-adapter-symbolic", "badge-sound");
    }

    // 2. Power Mode Card
    GtkWidget *c_mode = ui_card(page, "POWER MODE");
    static const char *const PROFILES[] = { "Power Saver", "Balanced", "Performance", NULL };
    int cur_prof = 1;
    char pbuf[64] = {0};
    if (run_cmd_capture("powerprofilesctl get 2>/dev/null", pbuf, sizeof(pbuf))) {
        if (strcmp(pbuf, "power-saver") == 0) cur_prof = 0;
        else if (strcmp(pbuf, "performance") == 0) cur_prof = 2;
    }
    GtkWidget *dd_prof = ui_dropdown(PROFILES, 3, cur_prof, on_pwr_profile_changed, NULL);
    st->dd_prof = dd_prof;
    ui_add_row(c_mode, "Active Power Profile", "Adjust CPU governor and platform thermal/power profile", dd_prof, "speedometer-symbolic", "badge-gestures");

    pwr_refresh_status(st);
    g_timeout_add(2000, on_pwr_auto_refresh, st);

    GtkWidget *sw_pct = ui_switch(g_config.topbar_battery_percent, on_pwr_topbar_pct_toggled, NULL);
    ui_add_row(c_mode, "Show Percentage in Top Bar", "Display numeric battery percentage next to the topbar battery icon", sw_pct, "preferences-desktop-display-symbolic", "badge-appearance");

    GtkWidget *sw_lowres = ui_switch(g_config.low_resources_mode, on_pwr_low_res_toggled, NULL);
    ui_add_row(c_mode, "Low-Resources Mode", "Turn off all blur, liquid glass and transparency to save CPU/GPU and battery", sw_lowres, "battery-level-30-symbolic", "badge-gestures");

    GtkWidget *sw_lowres_auto = ui_switch(g_config.low_resources_auto_battery, on_pwr_low_res_auto_toggled, NULL);
    ui_add_row(c_mode, "Auto Low-Resources on Battery", "Enable Low-Resources Mode automatically while running on battery power", sw_lowres_auto, "battery-caution-symbolic", "badge-gestures");


    // 3. Power Management Card
    GtkWidget *c_mgmt = ui_card(page, "POWER & BATTERY MANAGEMENT");

    if (has_bat) {
        long cur_lim = pwr_read_sysfs_long(bat_dir, "charge_control_end_threshold");
        if (cur_lim > 0 && cur_lim <= 100) {
            static const char *const LIMITS[] = { "60% (Max Longevity)", "80% (Balanced)", "90% (High)", "100% (Full)", NULL };
            int sel_lim = 3;
            if (cur_lim <= 65) sel_lim = 0;
            else if (cur_lim <= 85) sel_lim = 1;
            else if (cur_lim <= 95) sel_lim = 2;
            char *dir_copy = g_strdup(bat_dir);
            GtkWidget *dd_lim = ui_dropdown(LIMITS, 4, sel_lim, on_pwr_charge_limit_changed, dir_copy);
            ui_add_row(c_mgmt, "Battery Charge Limit", "Stop charging at threshold to preserve battery lifespan", dd_lim, "battery-full-charged-symbolic", "badge-sound");
        }
    }

    static const char *const DIM_LABELS[] = { "Never", "2 minutes", "5 minutes", "10 minutes", "15 minutes", "30 minutes", NULL };
    static const int DIM_VALS[6] = { 0, 2, 5, 10, 15, 30 };
    int sel_dim = 2;
    for (int i = 0; i < 6; i++) if (DIM_VALS[i] == g_config.power_idle_dim_min) sel_dim = i;
    GtkWidget *dd_dim = ui_dropdown(DIM_LABELS, 6, sel_dim, on_pwr_dim_changed, NULL);
    ui_add_row(c_mgmt, "Dim Screen After", "Automatically dim display when idle on battery", dd_dim, "display-brightness-symbolic", "badge-display");

    static const char *const LOCK_LABELS[] = { "Never", "1 minute", "2 minutes", "5 minutes", "10 minutes", "15 minutes", "30 minutes", NULL };
    static const int LOCK_VALS[7] = { 0, 1, 2, 5, 10, 15, 30 };
    int sel_lock = 3;
    for (int i = 0; i < 7; i++) if (LOCK_VALS[i] == g_config.power_idle_lock_min) sel_lock = i;
    GtkWidget *dd_lock = ui_dropdown(LOCK_LABELS, 7, sel_lock, on_pwr_lock_changed, NULL);
    ui_add_row(c_mgmt, "Lock Screen After", "Automatically lock screen after inactivity", dd_lock, "system-lock-screen-symbolic", "badge-workspaces");

    static const char *const SUSP_LABELS[] = { "Never", "10 minutes", "15 minutes", "30 minutes", "1 hour", NULL };
    static const int SUSP_VALS[5] = { 0, 10, 15, 30, 60 };
    int sel_susp = 3;
    for (int i = 0; i < 5; i++) if (SUSP_VALS[i] == g_config.power_idle_suspend_min) sel_susp = i;
    GtkWidget *dd_susp = ui_dropdown(SUSP_LABELS, 5, sel_susp, on_pwr_suspend_changed, NULL);
    ui_add_row(c_mgmt, "Auto-Suspend After", "Put system to sleep after inactivity on battery", dd_susp, "weather-clear-night-symbolic", "badge-workspaces");

    static const char *const LID_LABELS[] = { "Suspend", "Lock Screen", "Do Nothing", NULL };
    int sel_lid = 0;
    if (strcmp(g_config.power_lid_action, "lock") == 0) sel_lid = 1;
    else if (strcmp(g_config.power_lid_action, "nothing") == 0) sel_lid = 2;
    GtkWidget *dd_lid = ui_dropdown(LID_LABELS, 3, sel_lid, on_pwr_lid_changed, NULL);
    ui_add_row(c_mgmt, "When Lid is Closed", "Action performed when laptop lid closes", dd_lid, "computer-laptop-symbolic", "badge-display");

    GtkWidget *sc_low = ui_scale(g_config.power_low_battery_pct > 0 ? g_config.power_low_battery_pct : 20, 10, 30, 5, 0, on_pwr_low_bat_changed, NULL);
    ui_add_row(c_mgmt, "Low Battery Warning (%)", "Highlight battery indicator when charge falls below threshold", sc_low, "battery-caution-symbolic", "badge-gestures");

    return page;
}

// -------------------------------------------------------------
// PAGE: WIDGETS
// -------------------------------------------------------------

static GtkWidget *g_widgets_list_box = NULL;
static GtkWidget *g_cw_title_entry = NULL;
static GtkWidget *g_cw_cmd_entry = NULL;
static int g_cw_size_idx = 0;
static int g_cw_interval_sec = 10;

static void rebuild_widgets_list(void);

static void on_widgets_enabled_toggled(bool active, gpointer user_data) {
    (void)user_data;
    g_config.widgets_enabled = active;
}

static void on_widget_item_toggled(bool active, gpointer user_data) {
    int idx = GPOINTER_TO_INT(user_data);
    if (idx >= 0 && idx < g_config.widgets_count) {
        g_config.widgets[idx].enabled = active;
    }
}

static void on_widget_size_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    if (idx >= 0 && idx < g_config.widgets_count) {
        if (strcmp(g_config.widgets[idx].size, "medium") == 0) {
            snprintf(g_config.widgets[idx].size, sizeof(g_config.widgets[idx].size), "small");
        } else {
            snprintf(g_config.widgets[idx].size, sizeof(g_config.widgets[idx].size), "medium");
        }
        settings_schedule_save();
        rebuild_widgets_list();
    }
}

static void on_widget_remove_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    int idx = GPOINTER_TO_INT(user_data);
    if (idx >= 0 && idx < g_config.widgets_count) {
        for (int i = idx; i < g_config.widgets_count - 1; i++) {
            g_config.widgets[i] = g_config.widgets[i + 1];
        }
        g_config.widgets_count--;
        settings_schedule_save();
        rebuild_widgets_list();
    }
}

static void add_widget_entry(const char *type, const char *title, const char *cmd, const char *size, int interval_sec) {
    if (g_config.widgets_count >= MAX_DESKTOP_WIDGETS) return;
    int idx = g_config.widgets_count++;
    memset(&g_config.widgets[idx], 0, sizeof(g_config.widgets[idx]));
    snprintf(g_config.widgets[idx].type, sizeof(g_config.widgets[idx].type), "%s", type);
    snprintf(g_config.widgets[idx].title, sizeof(g_config.widgets[idx].title), "%s", title);
    snprintf(g_config.widgets[idx].command, sizeof(g_config.widgets[idx].command), "%s", cmd ? cmd : "");
    snprintf(g_config.widgets[idx].size, sizeof(g_config.widgets[idx].size), "%s", size ? size : "small");
    g_config.widgets[idx].x = 24 + (idx % 3) * 190;
    g_config.widgets[idx].y = 54 + (idx / 3) * 190;
    g_config.widgets[idx].interval_sec = interval_sec > 0 ? interval_sec : 10;
    g_config.widgets[idx].enabled = true;
    settings_schedule_save();
    rebuild_widgets_list();
}

static void on_add_builtin_widget_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn;
    const char *kind = (const char *)user_data;
    if (strcmp(kind, "batteries") == 0) add_widget_entry("batteries", "Batteries", "", "medium", 10);
    else if (strcmp(kind, "clock") == 0) add_widget_entry("clock", "Clock", "", "small", 1);
    else if (strcmp(kind, "calendar") == 0) add_widget_entry("calendar", "Calendar", "", "small", 60);
    else if (strcmp(kind, "notes") == 0) add_widget_entry("notes", "Quick Notes", "", "medium", 10);
}

static void on_cw_size_changed(int idx, gpointer user_data) {
    (void)user_data;
    g_cw_size_idx = idx;
}

static void on_cw_interval_changed(double val, gpointer user_data) {
    (void)user_data;
    g_cw_interval_sec = (int)lround(val);
}

static void on_add_custom_widget_clicked(GtkButton *btn, gpointer user_data) {
    (void)btn; (void)user_data;
    if (!g_cw_title_entry || !g_cw_cmd_entry) return;
    const char *title = gtk_editable_get_text(GTK_EDITABLE(g_cw_title_entry));
    const char *cmd = gtk_editable_get_text(GTK_EDITABLE(g_cw_cmd_entry));
    if (!cmd || !*cmd) return;
    if (!title || !*title) title = "Custom Widget";
    add_widget_entry("custom", title, cmd, (g_cw_size_idx == 1) ? "medium" : "small", g_cw_interval_sec);
    gtk_editable_set_text(GTK_EDITABLE(g_cw_title_entry), "");
    gtk_editable_set_text(GTK_EDITABLE(g_cw_cmd_entry), "");
}

static void rebuild_widgets_list(void) {
    if (!g_widgets_list_box) return;
    GtkWidget *child = gtk_widget_get_first_child(g_widgets_list_box);
    while (child) {
        GtkWidget *next = gtk_widget_get_next_sibling(child);
        gtk_box_remove(GTK_BOX(g_widgets_list_box), child);
        child = next;
    }

    if (g_config.widgets_count == 0) {
        GtkWidget *empty = gtk_label_new("No desktop widgets added yet.");
        gtk_widget_add_css_class(empty, "row-subtitle");
        gtk_widget_set_margin_top(empty, 12);
        gtk_widget_set_margin_bottom(empty, 12);
        gtk_box_append(GTK_BOX(g_widgets_list_box), empty);
        return;
    }

    for (int i = 0; i < g_config.widgets_count; i++) {
        GtkWidget *ctrl = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_widget_set_valign(ctrl, GTK_ALIGN_CENTER);

        const char *sz_lbl = (strcmp(g_config.widgets[i].size, "medium") == 0) ? "Medium" : "Small";
        GtkWidget *btn_sz = gtk_button_new_with_label(sz_lbl);
        gtk_widget_add_css_class(btn_sz, "pill-btn");
        g_signal_connect(btn_sz, "clicked", G_CALLBACK(on_widget_size_clicked), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(ctrl), btn_sz);

        GtkWidget *sw = ui_switch(g_config.widgets[i].enabled, on_widget_item_toggled, GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(ctrl), sw);

        GtkWidget *btn_rm = gtk_button_new_from_icon_name("user-trash-symbolic");
        gtk_widget_add_css_class(btn_rm, "pill-btn");
        g_signal_connect(btn_rm, "clicked", G_CALLBACK(on_widget_remove_clicked), GINT_TO_POINTER(i));
        gtk_box_append(GTK_BOX(ctrl), btn_rm);

        char sub[320];
        if (strcmp(g_config.widgets[i].type, "custom") == 0) {
            snprintf(sub, sizeof(sub), "Custom • %s • %ds", g_config.widgets[i].command, g_config.widgets[i].interval_sec);
        } else {
            snprintf(sub, sizeof(sub), "Type: %s • Drag on desktop to reposition (%d, %d)",
                     g_config.widgets[i].type, g_config.widgets[i].x, g_config.widgets[i].y);
        }
        const char *title = g_config.widgets[i].title[0] ? g_config.widgets[i].title : g_config.widgets[i].type;
        ui_add_row(g_widgets_list_box, title, sub, ctrl, "view-app-grid-symbolic", "badge-appearance");
    }
}

GtkWidget *build_page_widgets(void) {
    GtkWidget *page = ui_page_container("Widgets", "Glass desktop widgets for batteries & headphones, analog clock, calendar, quick .txt notes, and custom scripts.");

    // General Card
    GtkWidget *c_gen = ui_card(page, "DESKTOP WIDGETS");
    GtkWidget *sw_en = ui_switch(g_config.widgets_enabled, on_widgets_enabled_toggled, NULL);
    ui_add_row(c_gen, "Show Desktop Widgets", "Display interactive glass widgets on the wallpaper (adapts to Light & Dark mode)", sw_en, "view-app-grid-symbolic", "badge-appearance");

    // Active Widgets Card
    g_widgets_list_box = ui_card(page, "ACTIVE WIDGETS");
    rebuild_widgets_list();

    // Quick Add Built-in Widgets
    GtkWidget *c_add = ui_card(page, "ADD BUILT-IN WIDGET");
    GtkWidget *row_btns = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_margin_top(row_btns, 8);
    gtk_widget_set_margin_bottom(row_btns, 8);
    gtk_widget_set_margin_start(row_btns, 12);
    gtk_widget_set_margin_end(row_btns, 12);

    const struct { const char *label; const char *kind; } builtins[] = {
        { "+ Batteries & Headphones", "batteries" },
        { "+ Analog Clock", "clock" },
        { "+ Calendar", "calendar" },
        { "+ Quick Notes (.txt)", "notes" },
    };
    for (int i = 0; i < 4; i++) {
        GtkWidget *b = gtk_button_new_with_label(builtins[i].label);
        gtk_widget_add_css_class(b, "pill-btn");
        g_signal_connect(b, "clicked", G_CALLBACK(on_add_builtin_widget_clicked), (gpointer)builtins[i].kind);
        gtk_box_append(GTK_BOX(row_btns), b);
    }
    gtk_box_append(GTK_BOX(c_add), row_btns);

    // Custom Widget Builder Card
    GtkWidget *c_custom = ui_card(page, "CREATE CUSTOM WIDGET");
    g_cw_title_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(g_cw_title_entry), "e.g. System Uptime");
    gtk_widget_set_size_request(g_cw_title_entry, 220, -1);
    ui_add_row(c_custom, "Widget Title", "Header shown at the top of your custom widget", g_cw_title_entry, "document-edit-symbolic", "badge-appearance");

    g_cw_cmd_entry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(g_cw_cmd_entry), "e.g. uptime -p || sensors | head -n 4");
    gtk_widget_set_size_request(g_cw_cmd_entry, 260, -1);
    ui_add_row(c_custom, "Shell Command", "Command whose output is rendered inside the glass widget", g_cw_cmd_entry, "utilities-terminal-symbolic", "badge-keyboard");

    static const char *const CW_SIZES[] = { "Small (176x176)", "Medium (364x176)", NULL };
    GtkWidget *dd_sz = ui_dropdown(CW_SIZES, 2, g_cw_size_idx, on_cw_size_changed, NULL);
    ui_add_row(c_custom, "Widget Size", "Choose compact square or wide medium card", dd_sz, "view-fullscreen-symbolic", "badge-display");

    GtkWidget *sc_iv = ui_scale((double)g_cw_interval_sec, 1.0, 120.0, 1.0, 0, on_cw_interval_changed, NULL);
    ui_add_row(c_custom, "Refresh Interval (sec)", "How often the command re-runs in the background", sc_iv, "view-refresh-symbolic", "badge-workspaces");

    GtkWidget *btn_add_cw = gtk_button_new_with_label("Add Custom Widget");
    gtk_widget_add_css_class(btn_add_cw, "pill-btn-primary");
    g_signal_connect(btn_add_cw, "clicked", G_CALLBACK(on_add_custom_widget_clicked), NULL);
    ui_add_row(c_custom, "Add to Desktop", "Append this custom widget to your desktop", btn_add_cw, "list-add-symbolic", "badge-appearance");

    return page;
}


