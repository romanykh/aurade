#include "lockscreen.h"
#include "wallpaper.h"
#include "../util/apps.h"
#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <pwd.h>
#include <pthread.h>
#include <security/pam_appl.h>

static int utf8_codepoint_count(const char *s) {
    if (!s) return 0;
    int count = 0;
    while (*s) {
        if (((unsigned char)*s & 0xC0) != 0x80) {
            count++;
        }
        s++;
    }
    return count;
}

static void utf8_remove_last_char(char *s, int *len) {
    if (!s || !len || *len <= 0) return;
    int l = *len;
    do {
        l--;
    } while (l > 0 && (((unsigned char)s[l]) & 0xC0) == 0x80);
    s[l] = '\0';
    *len = l;
}

static int pam_conv_cb(int num_msg, const struct pam_message **msg,
                       struct pam_response **resp, void *appdata_ptr) {
    if (num_msg <= 0) return PAM_CONV_ERR;
    struct pam_response *r = calloc(num_msg, sizeof(struct pam_response));
    if (!r) return PAM_BUF_ERR;
    const char *pass = (const char *)appdata_ptr;
    for (int i = 0; i < num_msg; i++) {
        if (msg[i]->msg_style == PAM_PROMPT_ECHO_OFF ||
            msg[i]->msg_style == PAM_PROMPT_ECHO_ON) {
            r[i].resp = strdup(pass ? pass : "");
            r[i].resp_retcode = 0;
        }
    }
    *resp = r;
    return PAM_SUCCESS;
}

static void *pam_worker_thread(void *arg) {
    pam_task_t *task = (pam_task_t *)arg;
    struct pam_conv conv = {
        .conv = pam_conv_cb,
        .appdata_ptr = task->password
    };
    pam_handle_t *pamh = NULL;
    int rc = pam_start("login", task->username, &conv, &pamh);
    if (rc != PAM_SUCCESS) {
        rc = pam_start("hyprlock", task->username, &conv, &pamh);
    }
    if (rc == PAM_SUCCESS) {
        rc = pam_authenticate(pamh, 0);
        if (rc == PAM_SUCCESS) {
            rc = pam_acct_mgmt(pamh, 0);
        }
        pam_end(pamh, rc);
    }

    task->success = (rc == PAM_SUCCESS);
    memset(task->password, 0, sizeof(task->password));
    __atomic_store_n(&task->done, true, __ATOMIC_RELEASE);
    return NULL;
}

static void lockscreen_start_pam_task(aurade_lockscreen_t *ls) {
    if (ls->pam_task || ls->authenticating) return;
    pam_task_t *task = calloc(1, sizeof(pam_task_t));
    if (!task) return;

    snprintf(task->username, sizeof(task->username), "%s", ls->username);
    snprintf(task->password, sizeof(task->password), "%s", ls->password);
    task->done = false;
    task->success = false;
    ls->pam_task = task;
    ls->authenticating = true;
    ls->spinner_angle = 0.0;
    ls->needs_render = true;

    if (pthread_create(&task->thread, NULL, pam_worker_thread, task) != 0) {
        free(task);
        ls->pam_task = NULL;
        ls->authenticating = false;
    }
}

aurade_lockscreen_t *lockscreen_create(aurade_server_t *server) {
    if (!server || !server->lock_tree) return NULL;
    aurade_lockscreen_t *ls = calloc(1, sizeof(*ls));
    if (!ls) return NULL;

    ls->server = server;
    ls->width = 1920;
    ls->height = 1080;
    if (!wl_list_empty(&server->outputs)) {
        aurade_output_t *out = wl_container_of(server->outputs.next, out, link);
        if (out->width > 0 && out->height > 0) {
            ls->width = out->width;
            ls->height = out->height;
        }
    }

    struct passwd *pw = getpwuid(getuid());
    if (pw) {
        snprintf(ls->username, sizeof(ls->username), "%s", pw->pw_name);
        if (pw->pw_gecos && *pw->pw_gecos) {
            char *comma = strchr(pw->pw_gecos, ',');
            if (comma) {
                int len = (int)(comma - pw->pw_gecos);
                if (len >= (int)sizeof(ls->display_name)) len = sizeof(ls->display_name) - 1;
                strncpy(ls->display_name, pw->pw_gecos, len);
                ls->display_name[len] = '\0';
            } else {
                snprintf(ls->display_name, sizeof(ls->display_name), "%s", pw->pw_gecos);
            }
        } else {
            snprintf(ls->display_name, sizeof(ls->display_name), "%s", pw->pw_name);
        }
    } else {
        snprintf(ls->username, sizeof(ls->username), "user");
        snprintf(ls->display_name, sizeof(ls->display_name), "User");
    }

    ls->state = LOCKSCREEN_STATE_UNLOCKED;
    ls->progress = 0.0;

    if (nvg_renderer_available()) {
        ls->nvg_buf = nvg_buffer_create(1, 1);
    }
    ls->scene_tree = wlr_scene_tree_create(server->lock_tree);
    ls->scene_buffer = wlr_scene_buffer_create(ls->scene_tree, NULL);
    wlr_scene_node_set_enabled(&ls->scene_tree->node, false);

    return ls;
}

void lockscreen_destroy(aurade_lockscreen_t *ls) {
    if (!ls) return;
    if (ls->pam_task) {
        pthread_join(ls->pam_task->thread, NULL);
        free(ls->pam_task);
        ls->pam_task = NULL;
    }
    if (ls->bg_blur_node) {
        wlr_scene_node_destroy(&ls->bg_blur_node->node);
        ls->bg_blur_node = NULL;
    }
    if (ls->nvg_buf) {
        nvg_buffer_destroy(ls->nvg_buf);
        ls->nvg_buf = NULL;
    }
    free(ls);
}

static void lockscreen_sync_bg_buffer(aurade_lockscreen_t *ls) {
    if (!ls || !ls->server || !ls->scene_tree || !ls->scene_buffer) return;
    aurade_wallpaper_t *wp = ls->server->wallpaper;
    if (!wp || !wp->nvg_buf || wp->nvg_buf->tex == 0) return;

    if (!ls->bg_scene_buffer) {
        ls->bg_scene_buffer = wlr_scene_buffer_create(ls->scene_tree, NULL);
        if (ls->bg_scene_buffer) {
            wlr_scene_node_place_below(&ls->bg_scene_buffer->node, &ls->scene_buffer->node);
        }
    }
    if (ls->bg_scene_buffer) {
        wlr_scene_buffer_set_transform(ls->bg_scene_buffer, WL_OUTPUT_TRANSFORM_FLIPPED_180);
        wlr_scene_buffer_set_gl_texture(ls->bg_scene_buffer, ls->server->renderer,
                                        wp->nvg_buf->tex, wp->nvg_buf->width, wp->nvg_buf->height, NULL);
        if (ls->width > 0 && ls->height > 0) {
            wlr_scene_buffer_set_dest_size(ls->bg_scene_buffer, ls->width, ls->height);
        }
    }

    glass_element_t gl = ls->server->config.glass_lockscreen;
    bool want_blur = (gl.blur > 0.01 || gl.liquid_glass);
    if (want_blur) {
        int bw = ls->width > 0 ? ls->width : 1920;
        int bh = ls->height > 0 ? ls->height : 1080;
        if (!ls->bg_blur_node) {
            ls->bg_blur_node = wlr_scene_blur_create(ls->scene_tree, bw, bh);
            if (ls->bg_blur_node) {
                wlr_scene_blur_set_corner_radius(ls->bg_blur_node, 0);
                wlr_scene_node_place_below(&ls->bg_blur_node->node, &ls->scene_buffer->node);
            }
        } else {
            wlr_scene_blur_set_size(ls->bg_blur_node, bw, bh);
        }
        if (ls->bg_blur_node) {
            wlr_scene_blur_set_strength(ls->bg_blur_node, (float)gl.blur);
            wlr_scene_blur_set_liquid_glass(ls->bg_blur_node, gl.liquid_glass);
            wlr_scene_node_set_enabled(&ls->bg_blur_node->node, true);
        }
    } else if (ls->bg_blur_node) {
        wlr_scene_node_set_enabled(&ls->bg_blur_node->node, false);
    }
}

static void lockscreen_apply_animation(aurade_lockscreen_t *ls) {
    if (!ls || !ls->scene_buffer) return;
    double p = ls->progress;
    if (p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;

    // Stage 1 (0.0 -> 0.62): Wallpaper slides down from top (reverse on unlock: slides back up)
    double bg_t = p / 0.62;
    if (bg_t > 1.0) bg_t = 1.0;
    double bg_e = 1.0 - pow(1.0 - bg_t, 3.0);
    int h = ls->height > 0 ? ls->height : 1080;
    int bg_y = (int)llround(-(1.0 - bg_e) * (double)h);
    if (ls->bg_scene_buffer) {
        wlr_scene_node_set_position(&ls->bg_scene_buffer->node, 0, bg_y);
    }
    if (ls->bg_blur_node) {
        wlr_scene_node_set_position(&ls->bg_blur_node->node, 0, bg_y);
    }

    // Stage 2 (0.45 -> 1.0): Lockscreen UI fades in smoothly (reverse on unlock: fades out first)
    double ui_t = (p - 0.45) / 0.55;
    if (ui_t < 0.0) ui_t = 0.0;
    if (ui_t > 1.0) ui_t = 1.0;
    double ui_e = ui_t * ui_t * (3.0 - 2.0 * ui_t);
    int ui_y = (int)llround(-(1.0 - ui_e) * 24.0);
    wlr_scene_node_set_position(&ls->scene_buffer->node, 0, ui_y);
    wlr_scene_buffer_set_opacity(ls->scene_buffer, (float)ui_e);
}

void lockscreen_resize(aurade_lockscreen_t *ls, int width, int height) {
    if (!ls || (ls->width == width && ls->height == height)) return;
    ls->width = width;
    ls->height = height;
    if (ls->state != LOCKSCREEN_STATE_UNLOCKED) {
        lockscreen_sync_bg_buffer(ls);
        lockscreen_apply_animation(ls);
        ls->needs_render = true;
    }
}

static void lockscreen_prepare_show(aurade_lockscreen_t *ls, lockscreen_state_t state, double progress) {
    ls->state = state;
    ls->progress = progress;
    ls->password_len = 0;
    ls->password[0] = '\0';
    ls->error_msg[0] = '\0';
    ls->shake_active = false;
    ls->shake_offset = 0.0;
    ls->authenticating = false;
    ls->hover_submit = false;
    ls->hover_action = 0;
    ls->needs_render = false;

    lockscreen_sync_bg_buffer(ls);
    lockscreen_render(ls);
    lockscreen_apply_animation(ls);

    wlr_scene_node_set_enabled(&ls->scene_tree->node, true);
    wlr_scene_node_raise_to_top(&ls->scene_tree->node);
}

void lockscreen_show(aurade_lockscreen_t *ls) {
    if (!ls) return;
    lockscreen_prepare_show(ls, LOCKSCREEN_STATE_LOCKING, 0.0);
    schedule_all_outputs(ls->server);
}

void lockscreen_show_immediate(aurade_lockscreen_t *ls) {
    if (!ls) return;
    lockscreen_prepare_show(ls, LOCKSCREEN_STATE_LOCKED, 1.0);
    schedule_all_outputs(ls->server);
}

void lockscreen_unlock(aurade_lockscreen_t *ls) {
    if (!ls || ls->state == LOCKSCREEN_STATE_UNLOCKED) return;
    ls->state = LOCKSCREEN_STATE_UNLOCKING;
    ls->progress = 1.0;
    ls->password_len = 0;
    memset(ls->password, 0, sizeof(ls->password));
    lockscreen_apply_animation(ls);
    schedule_all_outputs(ls->server);
}

bool lockscreen_is_active(const aurade_lockscreen_t *ls) {
    return ls && ls->state != LOCKSCREEN_STATE_UNLOCKED;
}

bool lockscreen_is_animating(const aurade_lockscreen_t *ls) {
    if (!ls) return false;
    if (ls->state == LOCKSCREEN_STATE_LOCKING || ls->state == LOCKSCREEN_STATE_UNLOCKING) return true;
    if (ls->shake_active || ls->authenticating) return true;
    return false;
}

void lockscreen_tick(aurade_lockscreen_t *ls, double dt) {
    if (!ls || ls->state == LOCKSCREEN_STATE_UNLOCKED) return;

    if (ls->state == LOCKSCREEN_STATE_LOCKING) {
        ls->progress += dt / 0.55;
        if (ls->progress >= 1.0) {
            ls->progress = 1.0;
            ls->state = LOCKSCREEN_STATE_LOCKED;
        }
        lockscreen_apply_animation(ls);
    } else if (ls->state == LOCKSCREEN_STATE_UNLOCKING) {
        ls->progress -= dt / 0.48;
        if (ls->progress <= 0.0) {
            ls->progress = 0.0;
            ls->state = LOCKSCREEN_STATE_UNLOCKED;
            lockscreen_apply_animation(ls);
            wlr_scene_node_set_enabled(&ls->scene_tree->node, false);
            if (ls->nvg_buf) nvg_buffer_resize(ls->nvg_buf, 1, 1);
        } else {
            lockscreen_apply_animation(ls);
        }
    }

    if (ls->shake_active) {
        ls->shake_time += dt;
        double dur = 0.40;
        if (ls->shake_time >= dur) {
            ls->shake_active = false;
            ls->shake_offset = 0.0;
        } else {
            double p = ls->shake_time / dur;
            ls->shake_offset = sin(p * 5.0 * 2.0 * M_PI) * (1.0 - p) * 16.0;
        }
        ls->needs_render = true;
    }

    if (ls->authenticating) {
        ls->spinner_angle += dt * 8.0;
        ls->needs_render = true;
    }

    if (ls->pam_task && __atomic_load_n(&ls->pam_task->done, __ATOMIC_ACQUIRE)) {
        pthread_join(ls->pam_task->thread, NULL);
        bool ok = ls->pam_task->success;
        free(ls->pam_task);
        ls->pam_task = NULL;
        ls->authenticating = false;

        if (ok) {
            lockscreen_unlock(ls);
        } else {
            ls->shake_active = true;
            ls->shake_time = 0.0;
            ls->password_len = 0;
            memset(ls->password, 0, sizeof(ls->password));
            snprintf(ls->error_msg, sizeof(ls->error_msg), "Incorrect password. Try again.");
            ls->needs_render = true;
            schedule_all_outputs(ls->server);
        }
    }
}

static bool read_battery_status(int *capacity, bool *charging) {
    FILE *f_cap = fopen("/sys/class/power_supply/BAT0/capacity", "r");
    if (!f_cap) f_cap = fopen("/sys/class/power_supply/BAT1/capacity", "r");
    if (!f_cap) return false;
    if (fscanf(f_cap, "%d", capacity) != 1) {
        fclose(f_cap);
        return false;
    }
    fclose(f_cap);

    FILE *f_st = fopen("/sys/class/power_supply/BAT0/status", "r");
    if (!f_st) f_st = fopen("/sys/class/power_supply/BAT1/status", "r");
    *charging = false;
    if (f_st) {
        char buf[32] = {0};
        if (fscanf(f_st, "%31s", buf) == 1) {
            if (strcmp(buf, "Charging") == 0 || strcmp(buf, "Full") == 0) {
                *charging = true;
            }
        }
        fclose(f_st);
    }
    return true;
}

void lockscreen_render(aurade_lockscreen_t *ls) {
    if (!ls || !ls->nvg_buf) return;
    ls->needs_render = false;

    int w = ls->width > 0 ? ls->width : 1920;
    int h = ls->height > 0 ? ls->height : 1080;

    if (ls->nvg_buf && nvg_renderer_available()) {
        if (ls->nvg_buf->width != w || ls->nvg_buf->height != h) {
            nvg_buffer_resize(ls->nvg_buf, w, h);
        }
        NVGcontext *vg = nvg_buffer_begin(ls->nvg_buf);
        if (vg) {
            float fw = (float)w, fh = (float)h;

            const style_rule_t *sr_ls = ls->server ? styles_get(ls->server->styles, "lockscreen", STYLE_STATE_NORMAL) : NULL;
            const style_rule_t *sr_lsc = ls->server ? styles_get(ls->server->styles, "lockscreen-clock", STYLE_STATE_NORMAL) : NULL;
            // 1. Subtle cinematic vertical vignette (or lockscreen.css background)
            nvgBeginPath(vg);
            nvgRect(vg, 0, 0, fw, fh);
            if (sr_ls && sr_ls->has_bg_grad) {
                nvgFillPaint(vg, nvgLinearGradient(vg, 0, 0, 0, fh,
                                                   nvgRGBAf(sr_ls->bg_grad_start.r, sr_ls->bg_grad_start.g,
                                                            sr_ls->bg_grad_start.b, sr_ls->bg_grad_start.a),
                                                   nvgRGBAf(sr_ls->bg_grad_end.r, sr_ls->bg_grad_end.g,
                                                            sr_ls->bg_grad_end.b, sr_ls->bg_grad_end.a)));
            } else if (sr_ls && sr_ls->has_bg) {
                nvgFillColor(vg, nvgRGBAf(sr_ls->bg.r, sr_ls->bg.g, sr_ls->bg.b, sr_ls->bg.a));
            } else {
                nvgFillPaint(vg, nvgLinearGradient(vg, 0, 0, 0, fh,
                                                   nvgRGBAf(0.02f, 0.03f, 0.06f, 0.34f),
                                                   nvgRGBAf(0.02f, 0.03f, 0.06f, 0.44f)));
            }
            nvgFill(vg);

            // 2. Top status indicators
            float top_y = 22.0f, cur_right = fw - 28.0f;
            int bat_cap = 0; bool bat_chg = false;
            if (read_battery_status(&bat_cap, &bat_chg)) {
                float bw = 24.0f, bh = 11.5f;
                cur_right -= bw;
                nvg_draw_battery_icon(vg, cur_right, top_y - bh * 0.5f, bw, bh, bat_cap, bat_chg, nvgRGBAf(1, 1, 1, 0.90f));
                char cap_str[16];
                snprintf(cap_str, sizeof(cap_str), "%d%%", bat_cap);
                float tw = nvg_text_width(vg, cap_str, 11.5f, true);
                cur_right -= (tw + 6.0f);
                nvg_draw_text(vg, cap_str, 11.5f, true, 1, 1, 1, 0.88f, cur_right, top_y, false, true);
                cur_right -= 18.0f;
            }
            nvg_draw_wifi_icon(vg, cur_right - 8.0f, top_y, 16.0f, nvgRGBAf(1, 1, 1, 0.90f));
            cur_right -= 30.0f;

            const char *layout_str = "ABC";
            if (ls->server && ls->server->seat && ls->server->seat->keyboard_state.keyboard) {
                struct wlr_keyboard *kbd = ls->server->seat->keyboard_state.keyboard;
                if (kbd->keymap) {
                    xkb_layout_index_t grp = xkb_state_serialize_layout(kbd->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
                    const char *name = xkb_keymap_layout_get_name(kbd->keymap, grp);
                    if (name) {
                        if (strstr(name, "Ukrainian") || strstr(name, "Ukraine")) layout_str = "UA";
                        else if (strstr(name, "English") || strstr(name, "US")) layout_str = "EN";
                        else if (strstr(name, "German")) layout_str = "DE";
                    }
                }
            }
            float pill_tw = nvg_text_width(vg, layout_str, 10.5f, true);
            float lay_w = pill_tw + 14.0f, lay_h = 19.0f;
            cur_right -= lay_w;
            ls->layout_x = cur_right; ls->layout_y = top_y - lay_h * 0.5f; ls->layout_w = lay_w; ls->layout_h = lay_h;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, cur_right, top_y - lay_h * 0.5f, lay_w, lay_h, 5.0f);
            nvgFillColor(vg, nvgRGBAf(1, 1, 1, ls->hover_layout ? 0.30f : 0.18f));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 0.28f));
            nvgStrokeWidth(vg, 0.8f);
            nvgStroke(vg);
            nvg_draw_text(vg, layout_str, 10.5f, true, 1, 1, 1, 0.95f, cur_right + lay_w * 0.5f, top_y, true, true);

            // 3. Time & Date
            time_t now = time(NULL);
            struct tm tm; localtime_r(&now, &tm);
            char time_str[32], date_str[64];
            strftime(time_str, sizeof(time_str), "%H:%M", &tm);
            strftime(date_str, sizeof(date_str), "%A, %B %-d", &tm);
            float cx = fw * 0.5f, time_y = fh * 0.18f;
            float clk_sz = (sr_lsc && sr_lsc->has_font_size) ? sr_lsc->font_size : 84.0f;
            style_color_t clk_col = (sr_lsc && sr_lsc->has_color) ? sr_lsc->color : (style_color_t){1.0f, 1.0f, 1.0f, 0.98f};
            nvg_draw_text_shadowed(vg, date_str, 17.5f, true, clk_col.r, clk_col.g, clk_col.b, 0.90f * clk_col.a, 0.42f, cx, time_y - 54.0f, true, true);
            nvg_draw_text_shadowed(vg, time_str, clk_sz, true, clk_col.r, clk_col.g, clk_col.b, clk_col.a, 0.48f, cx, time_y + 4.0f, true, true);

            // 4. Avatar & Display Name
            float avatar_y = fh * 0.43f, avatar_r = 44.0f;
            nvg_draw_drop_shadow(vg, cx - avatar_r, avatar_y - avatar_r + 2.0f, avatar_r * 2.0f, avatar_r * 2.0f, avatar_r, 14.0f, 0.45f);
            nvgBeginPath(vg);
            nvgCircle(vg, cx, avatar_y, avatar_r);
            nvgFillColor(vg, nvgRGBAf(0.18f, 0.20f, 0.26f, 0.88f));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 0.35f));
            nvgStrokeWidth(vg, 1.5f);
            nvgStroke(vg);
            nvg_draw_user_profile_icon(vg, cx, avatar_y + 2.0f, 52.0f, nvgRGBAf(1, 1, 1, 0.85f));

            float name_y = avatar_y + avatar_r + 20.0f;
            nvg_draw_text_shadowed(vg, ls->display_name, 18.0f, true, 1, 1, 1, 0.98f, 0.45f, cx, name_y, true, true);

            // 5. Password Pill
            float shake_x = cx + (float)ls->shake_offset;
            float pill_w = 216.0f, pill_h = 34.0f, pill_r = pill_h * 0.5f;
            float pill_x = shake_x - pill_w * 0.5f, pill_y = name_y + 36.0f;
            ls->input_x = pill_x; ls->input_y = pill_y; ls->input_w = pill_w; ls->input_h = pill_h;

            nvg_draw_drop_shadow(vg, pill_x, pill_y + 1.0f, pill_w, pill_h, pill_r, 8.0f, 0.35f);
            nvgBeginPath(vg);
            nvgRoundedRect(vg, pill_x, pill_y, pill_w, pill_h, pill_r);
            nvgFillColor(vg, nvgRGBAf(0.12f, 0.14f, 0.18f, 0.65f));
            nvgFill(vg);
            nvgStrokeColor(vg, nvgRGBAf(0.28f, 0.68f, 1.0f, 0.85f));
            nvgStrokeWidth(vg, 1.5f);
            nvgStroke(vg);

            float btn_cx = pill_x + pill_w - 18.0f, btn_cy = pill_y + pill_h * 0.5f, btn_r = 11.5f;
            ls->submit_x = btn_cx; ls->submit_y = btn_cy; ls->submit_r = btn_r;
            if (ls->password_len > 0) {
                nvgBeginPath(vg);
                nvgCircle(vg, btn_cx, btn_cy, btn_r);
                nvgFillColor(vg, nvgRGBAf(1, 1, 1, ls->hover_submit ? 0.45f : 0.24f));
                nvgFill(vg);
                if (ls->authenticating) {
                    nvgSave(vg);
                    nvgTranslate(vg, btn_cx, btn_cy);
                    nvgRotate(vg, (float)ls->spinner_angle);
                    nvgBeginPath(vg);
                    nvgArc(vg, 0, 0, 6.0f, 0, (float)(1.5 * M_PI), NVG_CW);
                    nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 0.95f));
                    nvgStrokeWidth(vg, 1.8f);
                    nvgLineCap(vg, NVG_ROUND);
                    nvgStroke(vg);
                    nvgRestore(vg);
                } else {
                    nvgBeginPath(vg);
                    nvgMoveTo(vg, btn_cx - 3.5f, btn_cy);
                    nvgLineTo(vg, btn_cx + 3.0f, btn_cy);
                    nvgMoveTo(vg, btn_cx - 0.5f, btn_cy - 3.5f);
                    nvgLineTo(vg, btn_cx + 3.0f, btn_cy);
                    nvgLineTo(vg, btn_cx - 0.5f, btn_cy + 3.5f);
                    nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 0.95f));
                    nvgStrokeWidth(vg, 1.5f);
                    nvgLineCap(vg, NVG_ROUND);
                    nvgStroke(vg);
                }
            }

            if (ls->caps_lock) {
                float ccx = btn_cx - 24.0f, ccy = btn_cy;
                nvgBeginPath(vg);
                nvgRoundedRect(vg, ccx - 8.0f, ccy - 8.0f, 16.0f, 16.0f, 4.0f);
                nvgFillColor(vg, nvgRGBAf(1, 1, 1, 0.22f));
                nvgFill(vg);
                nvg_draw_text(vg, "⇪", 11.0f, true, 1, 1, 1, 0.95f, ccx, ccy, true, true);
            }

            int dot_count = utf8_codepoint_count(ls->password);
            if (dot_count == 0) {
                nvg_draw_text(vg, "Enter Password", 12.5f, false, 0.75f, 0.78f, 0.84f, 0.60f,
                              pill_x + 18.0f, pill_y + pill_h * 0.5f, false, true);
            } else {
                float sp = 11.0f, total_w = (dot_count - 1) * sp;
                float sx = shake_x - total_w * 0.5f;
                if (sx + total_w > btn_cx - 20.0f) sx = btn_cx - 20.0f - total_w;
                nvgFillColor(vg, nvgRGBAf(1, 1, 1, 0.96f));
                for (int i = 0; i < dot_count; i++) {
                    nvgBeginPath(vg);
                    nvgCircle(vg, sx + i * sp, pill_y + pill_h * 0.5f, 3.2f);
                    nvgFill(vg);
                }
            }

            if (ls->error_msg[0]) {
                nvg_draw_text(vg, ls->error_msg, 12.0f, true, 1.0f, 0.35f, 0.35f, 0.95f, cx, pill_y + pill_h + 16.0f, true, true);
            }

            // 6. Bottom Power Controls
            float bottom_y = fh - 68.0f, spacing = 96.0f;
            ls->btn_sleep_x = cx - spacing; ls->btn_sleep_y = bottom_y;
            ls->btn_restart_x = cx;         ls->btn_restart_y = bottom_y;
            ls->btn_power_x = cx + spacing; ls->btn_power_y = bottom_y;
            ls->btn_r = 19.0;
            struct { float x; const char *label; int id; } acts[3] = {
                { cx - spacing, "Sleep", 1 }, { cx, "Restart", 2 }, { cx + spacing, "Shut Down", 3 }
            };
            for (int i = 0; i < 3; i++) {
                bool hov = (ls->hover_action == acts[i].id);
                nvgBeginPath(vg);
                nvgCircle(vg, acts[i].x, bottom_y, 19.0f);
                nvgFillColor(vg, nvgRGBAf(1, 1, 1, hov ? 0.30f : 0.15f));
                nvgFill(vg);
                nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 0.28f));
                nvgStrokeWidth(vg, 1.0f);
                nvgStroke(vg);
                if (acts[i].id == 1) {
                    nvg_draw_moon_icon(vg, acts[i].x, bottom_y, 14.0f, nvgRGBAf(1, 1, 1, 0.92f));
                } else if (acts[i].id == 2) {
                    nvgBeginPath(vg);
                    nvgArc(vg, acts[i].x, bottom_y, 6.0f, (float)(-0.6 * M_PI), (float)(1.2 * M_PI), NVG_CW);
                    nvgStrokeColor(vg, nvgRGBAf(1, 1, 1, 0.92f));
                    nvgStrokeWidth(vg, 1.5f);
                    nvgLineCap(vg, NVG_ROUND);
                    nvgStroke(vg);
                } else {
                    nvg_draw_power_icon(vg, acts[i].x, bottom_y, 14.0f, nvgRGBAf(1, 1, 1, 0.92f));
                }
                nvg_draw_text_shadowed(vg, acts[i].label, 11.5f, true, 1, 1, 1, 0.88f, 0.40f,
                                       acts[i].x, bottom_y + 32.0f, true, true);
            }

            nvg_buffer_end(ls->nvg_buf, ls->scene_buffer);
            return;
        }
    }
}

bool lockscreen_handle_key(aurade_lockscreen_t *ls, xkb_keysym_t sym,
                           struct xkb_state *xkb_state, bool pressed) {
    if (!ls || ls->state == LOCKSCREEN_STATE_UNLOCKED) return false;

    if (xkb_state) {
        bool caps = xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CAPS,
                                                 XKB_STATE_MODS_EFFECTIVE) > 0;
        if (caps != ls->caps_lock) {
            ls->caps_lock = caps;
            ls->needs_render = true;
            schedule_all_outputs(ls->server);
        }
    }

    if (!pressed) return true; // Consume key release events unconditionally

    bool ctrl = xkb_state && xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_CTRL,
                                                          XKB_STATE_MODS_EFFECTIVE) > 0;
    bool alt = xkb_state && xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_ALT,
                                                         XKB_STATE_MODS_EFFECTIVE) > 0;
    bool logo = xkb_state && xkb_state_mod_name_is_active(xkb_state, XKB_MOD_NAME_LOGO,
                                                          XKB_STATE_MODS_EFFECTIVE) > 0;

    if (ctrl && (sym == XKB_KEY_u || sym == XKB_KEY_U)) {
        ls->password_len = 0;
        ls->password[0] = '\0';
        ls->error_msg[0] = '\0';
        ls->needs_render = true;
        schedule_all_outputs(ls->server);
        return true;
    }

    if (sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) {
        if (!ls->authenticating) {
            if (ls->password_len == 0) {
                ls->shake_active = true;
                ls->shake_time = 0.0;
                snprintf(ls->error_msg, sizeof(ls->error_msg), "Password required");
                ls->needs_render = true;
                schedule_all_outputs(ls->server);
            } else {
                lockscreen_start_pam_task(ls);
            }
        }
        return true;
    }

    if (sym == XKB_KEY_BackSpace) {
        if (ls->password_len > 0) {
            utf8_remove_last_char(ls->password, &ls->password_len);
            ls->error_msg[0] = '\0';
            ls->needs_render = true;
            schedule_all_outputs(ls->server);
        }
        return true;
    }

    if (sym == XKB_KEY_Escape) {
        ls->password_len = 0;
        ls->password[0] = '\0';
        ls->error_msg[0] = '\0';
        ls->needs_render = true;
        schedule_all_outputs(ls->server);
        return true;
    }

    // Do not append characters if modifiers are pressed (Ctrl, Alt, Super/Logo)
    if (ctrl || alt || logo) {
        return true;
    }

    // Convert keysym to UTF-8
    char utf8[16] = {0};
    int ret = xkb_keysym_to_utf8(sym, utf8, sizeof(utf8));
    // xkb_keysym_to_utf8 returns size INCLUDING null terminator, so ret > 1 means characters exist
    if (ret > 1 && (unsigned char)utf8[0] >= 32 && (unsigned char)utf8[0] != 127) {
        int byte_len = (int)strlen(utf8);
        if (ls->password_len + byte_len < (int)sizeof(ls->password) - 1) {
            memcpy(ls->password + ls->password_len, utf8, byte_len);
            ls->password_len += byte_len;
            ls->password[ls->password_len] = '\0';
            ls->error_msg[0] = '\0';
            ls->needs_render = true;
            schedule_all_outputs(ls->server);
        }
    }

    return true; // All key strokes are swallowed while locked
}

void lockscreen_handle_pointer_motion(aurade_lockscreen_t *ls, double x, double y) {
    if (!ls || ls->state == LOCKSCREEN_STATE_UNLOCKED) return;

    bool prev_sub = ls->hover_submit;
    int prev_act = ls->hover_action;
    bool prev_lay = ls->hover_layout;

    ls->hover_submit = (hypot(x - ls->submit_x, y - ls->submit_y) <= ls->submit_r + 4.0);

    ls->hover_layout = (x >= ls->layout_x && x <= ls->layout_x + ls->layout_w &&
                        y >= ls->layout_y && y <= ls->layout_y + ls->layout_h);

    ls->hover_action = 0;
    if (hypot(x - ls->btn_sleep_x, y - ls->btn_sleep_y) <= ls->btn_r + 6.0) {
        ls->hover_action = 1;
    } else if (hypot(x - ls->btn_restart_x, y - ls->btn_restart_y) <= ls->btn_r + 6.0) {
        ls->hover_action = 2;
    } else if (hypot(x - ls->btn_power_x, y - ls->btn_power_y) <= ls->btn_r + 6.0) {
        ls->hover_action = 3;
    }

    if (ls->hover_submit != prev_sub || ls->hover_action != prev_act || ls->hover_layout != prev_lay) {
        ls->needs_render = true;
        schedule_all_outputs(ls->server);
    }
}

bool lockscreen_handle_button(aurade_lockscreen_t *ls, double x, double y,
                              uint32_t button, bool pressed) {
    if (!ls || ls->state == LOCKSCREEN_STATE_UNLOCKED) return false;
    (void)button;

    if (pressed) {
        if (x >= ls->layout_x && x <= ls->layout_x + ls->layout_w &&
            y >= ls->layout_y && y <= ls->layout_y + ls->layout_h) {
            server_cycle_keyboard_layout(ls->server);
            ls->needs_render = true;
            schedule_all_outputs(ls->server);
            return true;
        }

        if (hypot(x - ls->submit_x, y - ls->submit_y) <= ls->submit_r + 4.0) {
            if (!ls->authenticating && ls->password_len > 0) {
                lockscreen_start_pam_task(ls);
            }
            return true;
        }

        if (hypot(x - ls->btn_sleep_x, y - ls->btn_sleep_y) <= ls->btn_r + 6.0) {
            app_launch_command("loginctl suspend 2>/dev/null || "
                               "systemctl suspend 2>/dev/null || "
                               "zzz 2>/dev/null || "
                               "pm-suspend 2>/dev/null");
            return true;
        }
        if (hypot(x - ls->btn_restart_x, y - ls->btn_restart_y) <= ls->btn_r + 6.0) {
            app_launch_command("loginctl reboot 2>/dev/null || "
                               "systemctl reboot 2>/dev/null || "
                               "openrc-shutdown -r now 2>/dev/null || "
                               "reboot 2>/dev/null");
            return true;
        }
        if (hypot(x - ls->btn_power_x, y - ls->btn_power_y) <= ls->btn_r + 6.0) {
            app_launch_command("loginctl poweroff 2>/dev/null || "
                               "systemctl poweroff 2>/dev/null || "
                               "openrc-shutdown -p now 2>/dev/null || "
                               "poweroff 2>/dev/null");
            return true;
        }
    }

    return true; // Swallowed
}
