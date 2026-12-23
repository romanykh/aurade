#include "clipboard_menu.h"
#include "topbar.h"
#include "../util/apps.h"

#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wlr/types/wlr_data_device.h>

#define CB_PANEL_W        380
#define CB_PANEL_H        540
#define CB_SHADOW_PAD      24
#define CB_CORNER_R      20.0f
#define CB_HEADER_H        48
#define CB_TABS_H          34
#define CB_DROPZONE_H      40
#define CB_LIST_PAD_X      16
#define CB_LIST_TOP       (CB_HEADER_H + CB_TABS_H + CB_DROPZONE_H + 14)
#define CB_LIST_BOTTOM     14
#define CB_GRID_COLS        3
#define CB_TILE_H          84
#define CB_TILE_GAP         8
#define CB_DRAG_SPRITE_W  120
#define CB_DRAG_SPRITE_H   92
#define CB_MAX_READ_BYTES 65536

static void cb_render(aurade_clipboard_menu_t *cb);

static inline cb_item_t *cb_tab_items(aurade_clipboard_menu_t *cb, int tab) {
    return (tab == 1) ? cb->shared_items : cb->items;
}
static inline const cb_item_t *cb_tab_items_const(const aurade_clipboard_menu_t *cb, int tab) {
    return (tab == 1) ? cb->shared_items : cb->items;
}
static inline int *cb_tab_count(aurade_clipboard_menu_t *cb, int tab) {
    return (tab == 1) ? &cb->shared_count : &cb->count;
}
static inline int cb_tab_count_const(const aurade_clipboard_menu_t *cb, int tab) {
    return (tab == 1) ? cb->shared_count : cb->count;
}
static inline cb_item_t *cb_cur_items(aurade_clipboard_menu_t *cb) {
    return cb_tab_items(cb, cb->active_tab);
}
static inline const cb_item_t *cb_cur_items_const(const aurade_clipboard_menu_t *cb) {
    return cb_tab_items_const(cb, cb->active_tab);
}
static inline int *cb_cur_count(aurade_clipboard_menu_t *cb) {
    return cb_tab_count(cb, cb->active_tab);
}
static inline int cb_cur_count_const(const aurade_clipboard_menu_t *cb) {
    return cb_tab_count_const(cb, cb->active_tab);
}
static inline int *cb_cur_selected(aurade_clipboard_menu_t *cb) {
    return (cb->active_tab == 1) ? &cb->shared_selected : &cb->selected;
}
static inline double *cb_cur_scroll(aurade_clipboard_menu_t *cb) {
    return (cb->active_tab == 1) ? &cb->shared_scroll_y : &cb->scroll_y;
}

static uint64_t cb_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)(ts.tv_nsec / 1000000ULL);
}

/* -------------------------------------------------------------------------
 * URI encoding / decoding helpers
 * ------------------------------------------------------------------------- */

static void cb_uri_decode(char *dst, size_t cap, const char *src, size_t slen) {
    size_t o = 0;
    for (size_t i = 0; i < slen && o + 1 < cap; i++) {
        if (src[i] == '%' && i + 2 < slen &&
            isxdigit((unsigned char)src[i + 1]) && isxdigit((unsigned char)src[i + 2])) {
            char hex[3] = { src[i + 1], src[i + 2], '\0' };
            char ch = (char)strtol(hex, NULL, 16);
            if (ch == '\0') break;
            dst[o++] = ch;
            i += 2;
        } else {
            dst[o++] = src[i];
        }
    }
    dst[o] = '\0';
}

static char *cb_uri_encode_file(const char *path) {
    if (!path) return strdup("");
    size_t plen = strlen(path);
    size_t cap = 8 + plen * 3 + 4;
    char *out = malloc(cap);
    if (!out) return NULL;

    size_t o = 0;
    memcpy(out, "file://", 7);
    o = 7;
    for (size_t i = 0; i < plen && o + 4 < cap; i++) {
        unsigned char c = (unsigned char)path[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
            (c >= '0' && c <= '9') || c == '/' || c == '-' ||
            c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            static const char hex[] = "0123456789ABCDEF";
            out[o++] = '%';
            out[o++] = hex[(c >> 4) & 0xF];
            out[o++] = hex[c & 0xF];
        }
    }
    out[o] = '\0';
    return out;
}

static char *cb_build_uri_list(char **paths, int count, bool gnome_prefix) {
    if (!paths || count <= 0) return strdup("");
    size_t cap = 64;
    for (int i = 0; i < count; i++) {
        cap += strlen(paths[i]) * 3 + 16;
    }
    char *buf = malloc(cap);
    if (!buf) return NULL;
    size_t off = 0;
    if (gnome_prefix) {
        memcpy(buf, "copy\n", 5);
        off = 5;
    }
    for (int i = 0; i < count; i++) {
        char *uri = cb_uri_encode_file(paths[i]);
        if (!uri) continue;
        size_t ulen = strlen(uri);
        if (off + ulen + 3 < cap) {
            memcpy(buf + off, uri, ulen);
            off += ulen;
            if (gnome_prefix) {
                if (i + 1 < count) buf[off++] = '\n';
            } else {
                buf[off++] = '\r';
                buf[off++] = '\n';
            }
        }
        free(uri);
    }
    buf[off] = '\0';
    return buf;
}

static void cb_write_all(int fd, const char *data, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, data + off, len - off);
        if (n > 0) {
            off += (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

/* -------------------------------------------------------------------------
 * Custom wlr_data_source to push selected item back into Wayland clipboard
 * ------------------------------------------------------------------------- */

static void cb_stream_file_to_fd(const char *path, int fd) {
    if (!path || !path[0]) return;
    int in_fd = open(path, O_RDONLY);
    if (in_fd < 0) return;
    char buf[16384];
    ssize_t n;
    while ((n = read(in_fd, buf, sizeof(buf))) > 0) {
        cb_write_all(fd, buf, (size_t)n);
    }
    close(in_fd);
}

typedef struct {
    struct wlr_data_source base;
    cb_item_kind_t kind;
    char *text;
    char *uri_list;
    char *gnome_files;
    char *image_path;
    char image_mime[32];
} cb_data_source_t;

static void cb_ds_send(struct wlr_data_source *source, const char *mime_type, int32_t fd) {
    cb_data_source_t *ds = wl_container_of(source, ds, base);
    if (ds->image_path && ds->image_mime[0] && mime_type &&
        strcmp(mime_type, ds->image_mime) == 0) {
        cb_stream_file_to_fd(ds->image_path, fd);
        close(fd);
        return;
    }
    const char *payload = ds->text;
    if (ds->kind == CB_ITEM_FILES && mime_type) {
        if (strcmp(mime_type, "text/uri-list") == 0) {
            payload = ds->uri_list;
        } else if (strcmp(mime_type, "x-special/gnome-copied-files") == 0) {
            payload = ds->gnome_files;
        }
    }
    if (payload && payload[0]) {
        cb_write_all(fd, payload, strlen(payload));
    }
    close(fd);
}

static void cb_ds_destroy(struct wlr_data_source *source) {
    cb_data_source_t *ds = wl_container_of(source, ds, base);
    free(ds->text);
    free(ds->uri_list);
    free(ds->gnome_files);
    free(ds->image_path);
    free(ds);
}

static const struct wlr_data_source_impl cb_data_source_impl = {
    .send = cb_ds_send,
    .destroy = cb_ds_destroy,
};

static void cb_ds_add_mime(struct wlr_data_source *source, const char *mime) {
    char **p = wl_array_add(&source->mime_types, sizeof(char *));
    if (p) *p = strdup(mime);
}

static void cb_sync_write_to_phone(aurade_clipboard_menu_t *cb, const char *text);

static void cb_copy_item_to_clipboard(aurade_clipboard_menu_t *cb, int idx) {
    if (!cb || !cb->server || !cb->server->seat) return;
    int cnt = cb_cur_count_const(cb);
    if (idx < 0 || idx >= cnt) return;

    const cb_item_t *it = &cb_cur_items_const(cb)[idx];
    cb_data_source_t *ds = calloc(1, sizeof(*ds));
    if (!ds) return;

    wlr_data_source_init(&ds->base, &cb_data_source_impl);
    ds->kind = it->kind;
    ds->text = strdup(it->text ? it->text : "");

    if (it->kind == CB_ITEM_FILES && it->path_count > 0) {
        ds->uri_list = cb_build_uri_list(it->paths, it->path_count, false);
        ds->gnome_files = cb_build_uri_list(it->paths, it->path_count, true);
        if (it->is_image && it->image_mime[0] && it->paths[0]) {
            ds->image_path = strdup(it->paths[0]);
            snprintf(ds->image_mime, sizeof(ds->image_mime), "%s", it->image_mime);
            cb_ds_add_mime(&ds->base, ds->image_mime);
        }
        cb_ds_add_mime(&ds->base, "text/uri-list");
        cb_ds_add_mime(&ds->base, "x-special/gnome-copied-files");
        cb_ds_add_mime(&ds->base, "text/plain;charset=utf-8");
        cb_ds_add_mime(&ds->base, "text/plain");
    } else {
        cb_ds_add_mime(&ds->base, "text/plain;charset=utf-8");
        cb_ds_add_mime(&ds->base, "text/plain");
        cb_ds_add_mime(&ds->base, "UTF8_STRING");
        cb_ds_add_mime(&ds->base, "STRING");
    }

    uint32_t serial = wl_display_next_serial(cb->server->wl_display);
    wlr_seat_set_selection(cb->server->seat, &ds->base, serial);

    if (it->kind == CB_ITEM_TEXT && it->text && it->text[0] && !cb->suppress_phone_sync) {
        cb_sync_write_to_phone(cb, it->text);
    }
}

/* -------------------------------------------------------------------------
 * Compositor-to-client Wayland DnD offer (drag text or files OUT into apps)
 * ------------------------------------------------------------------------- */

typedef struct {
    cb_item_kind_t kind;
    char *text;
    char *uri_list;
    char *gnome_files;
    char *image_path;
    char image_mime[32];
} cb_dnd_offer_data_t;

static void cb_offer_accept(struct wl_client *c, struct wl_resource *r,
                            uint32_t serial, const char *mime) {
    (void)c; (void)r; (void)serial; (void)mime;
}

static void cb_offer_receive(struct wl_client *c, struct wl_resource *r,
                             const char *mime, int32_t fd) {
    (void)c;
    cb_dnd_offer_data_t *d = wl_resource_get_user_data(r);
    if (d) {
        if (d->image_path && d->image_mime[0] && mime &&
            strcmp(mime, d->image_mime) == 0) {
            cb_stream_file_to_fd(d->image_path, fd);
            close(fd);
            return;
        }
        const char *payload = d->text;
        if (d->kind == CB_ITEM_FILES && mime) {
            if (strcmp(mime, "text/uri-list") == 0) {
                payload = d->uri_list;
            } else if (strcmp(mime, "x-special/gnome-copied-files") == 0) {
                payload = d->gnome_files;
            }
        }
        if (payload && payload[0]) {
            cb_write_all(fd, payload, strlen(payload));
        }
    }
    close(fd);
}

static void cb_offer_destroy(struct wl_client *c, struct wl_resource *r) {
    (void)c;
    wl_resource_destroy(r);
}

static void cb_offer_finish(struct wl_client *c, struct wl_resource *r) {
    (void)c; (void)r;
}

static void cb_offer_set_actions(struct wl_client *c, struct wl_resource *r,
                                 uint32_t dnd_actions, uint32_t preferred_action) {
    (void)c; (void)r; (void)dnd_actions; (void)preferred_action;
}

static const struct wl_data_offer_interface cb_offer_impl = {
    .accept = cb_offer_accept,
    .receive = cb_offer_receive,
    .destroy = cb_offer_destroy,
    .finish = cb_offer_finish,
    .set_actions = cb_offer_set_actions,
};

static void cb_offer_res_destroy(struct wl_resource *r) {
    cb_dnd_offer_data_t *d = wl_resource_get_user_data(r);
    if (!d) return;
    free(d->text);
    free(d->uri_list);
    free(d->gnome_files);
    free(d->image_path);
    free(d);
}

static void cb_dnd_leave(aurade_clipboard_menu_t *cb) {
    if (!cb) return;
    if (cb->dnd_dd_res) {
        wl_data_device_send_leave(cb->dnd_dd_res);
    }
    cb->dnd_surface = NULL;
    cb->dnd_dd_res = NULL;
    cb->dnd_offer = NULL;
}

/* -------------------------------------------------------------------------
 * Item management (dedup, add, delete, clear)
 * ------------------------------------------------------------------------- */

static void cb_item_free_fields(cb_item_t *it) {
    if (!it) return;
    free(it->text);
    it->text = NULL;
    if (it->paths) {
        for (int i = 0; i < it->path_count; i++) {
            free(it->paths[i]);
        }
        free(it->paths);
        it->paths = NULL;
    }
    it->path_count = 0;
}

static void cb_move_to_top_tab(aurade_clipboard_menu_t *cb, int tab, int idx) {
    int cnt = cb_tab_count_const(cb, tab);
    if (!cb || idx <= 0 || idx >= cnt) return;
    cb_item_t *arr = cb_tab_items(cb, tab);
    cb_item_t tmp = arr[idx];
    memmove(&arr[1], &arr[0], (size_t)idx * sizeof(cb_item_t));
    arr[0] = tmp;
}

static void cb_move_to_top(aurade_clipboard_menu_t *cb, int idx) {
    cb_move_to_top_tab(cb, 0, idx);
}

static void cb_remove_item(aurade_clipboard_menu_t *cb, int idx) {
    if (!cb) return;
    int *cnt = cb_cur_count(cb);
    if (idx < 0 || idx >= *cnt) return;
    cb_item_t *arr = cb_cur_items(cb);
    cb_item_free_fields(&arr[idx]);
    if (idx < *cnt - 1) {
        memmove(&arr[idx], &arr[idx + 1],
                (size_t)(*cnt - 1 - idx) * sizeof(cb_item_t));
    }
    (*cnt)--;
    memset(&arr[*cnt], 0, sizeof(cb_item_t));
    int *sel = cb_cur_selected(cb);
    if (*sel >= *cnt) *sel = *cnt - 1;
    if (*sel < 0 && *cnt > 0) *sel = 0;
    cb->copied_idx = -1;
}

static void cb_clear_tab(aurade_clipboard_menu_t *cb, int tab) {
    if (!cb) return;
    cb_item_t *arr = cb_tab_items(cb, tab);
    int *cnt = cb_tab_count(cb, tab);
    for (int i = 0; i < *cnt; i++) {
        cb_item_free_fields(&arr[i]);
    }
    *cnt = 0;
    if (tab == 1) {
        cb->shared_selected = 0;
        cb->shared_scroll_y = 0.0;
        cb->shared_unread = false;
    } else {
        cb->selected = 0;
        cb->scroll_y = 0.0;
    }
    cb->copied_idx = -1;
    cb->hover_item = -1;
}

static void cb_clear_all(aurade_clipboard_menu_t *cb) {
    if (!cb) return;
    cb_clear_tab(cb, cb->active_tab);
}

static void cb_format_text_preview(const char *src, char *title, size_t tsz,
                                   char *subtitle, size_t ssz) {
    title[0] = '\0';
    subtitle[0] = '\0';
    if (!src) return;

    const char *p = src;
    while (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n') p++;

    size_t ti = 0;
    while (*p && *p != '\n' && *p != '\r' && ti + 1 < tsz) {
        title[ti++] = (*p == '\t') ? ' ' : *p;
        p++;
    }
    title[ti] = '\0';
    if (!title[0]) snprintf(title, tsz, "(empty text)");

    size_t len = strlen(src);
    snprintf(subtitle, ssz, "%zu chars", len);
}

static void cb_extract_ext(const char *filename, char *ext, size_t esz) {
    ext[0] = '\0';
    if (!filename) return;
    const char *dot = strrchr(filename, '.');
    if (!dot || dot == filename || !dot[1]) return;
    size_t len = strlen(dot + 1);
    if (len == 0 || len > 4) return;
    size_t o = 0;
    for (size_t i = 0; i < len && o + 1 < esz; i++) {
        unsigned char c = (unsigned char)dot[1 + i];
        if (!isalnum(c)) { ext[0] = '\0'; return; }
        ext[o++] = (char)toupper(c);
    }
    ext[o] = '\0';
}

static void cb_sync_write_to_phone(aurade_clipboard_menu_t *cb, const char *text) {
    if (!cb || !text || !text[0] || cb->suppress_phone_sync || !cb->sync_dir[0]) return;
    char tmp_path[600], dst_path[600];
    snprintf(tmp_path, sizeof(tmp_path), "%s/.to_phone.tmp", cb->sync_dir);
    snprintf(dst_path, sizeof(dst_path), "%s/to_phone.txt", cb->sync_dir);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    size_t len = strlen(text);
    if (len > CB_MAX_READ_BYTES) len = CB_MAX_READ_BYTES;
    cb_write_all(fd, text, len);
    close(fd);
    rename(tmp_path, dst_path);
}

static void cb_add_files_to_tab(aurade_clipboard_menu_t *cb, int tab, char **paths, int count);

static void cb_sync_write_files_to_phone(aurade_clipboard_menu_t *cb, char **paths, int count) {
    if (!cb || !paths || count <= 0 || !cb->sync_dir[0]) return;
    char tmp_path[600], dst_path[600];
    snprintf(tmp_path, sizeof(tmp_path), "%s/.to_phone_file.tmp", cb->sync_dir);
    snprintf(dst_path, sizeof(dst_path), "%s/to_phone_file.txt", cb->sync_dir);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    for (int i = 0; i < count; i++) {
        if (paths[i] && paths[i][0]) {
            cb_write_all(fd, paths[i], strlen(paths[i]));
            cb_write_all(fd, "\n", 1);
        }
    }
    close(fd);
    rename(tmp_path, dst_path);
}

static int cb_sync_on_inotify(int fd, uint32_t mask, void *data) {
    (void)mask;
    aurade_clipboard_menu_t *cb = data;
    char evbuf[4096] __attribute__((aligned(__alignof__(struct inotify_event))));
    bool got_from_phone = false;
    bool got_from_phone_file = false;
    for (;;) {
        ssize_t n = read(fd, evbuf, sizeof(evbuf));
        if (n <= 0) break;
        for (char *p = evbuf; p < evbuf + n; ) {
            struct inotify_event *ev = (struct inotify_event *)p;
            if (ev->len > 0) {
                if (strcmp(ev->name, "from_phone.txt") == 0) got_from_phone = true;
                else if (strcmp(ev->name, "from_phone_file.txt") == 0) got_from_phone_file = true;
            }
            p += sizeof(struct inotify_event) + ev->len;
        }
    }
    if (!cb || !cb->sync_dir[0]) return 0;

    if (got_from_phone_file) {
        char fpath_src[600];
        snprintf(fpath_src, sizeof(fpath_src), "%s/from_phone_file.txt", cb->sync_dir);
        FILE *fp = fopen(fpath_src, "r");
        if (fp) {
            char line[1024];
            while (fgets(line, sizeof(line), fp)) {
                size_t l = strlen(line);
                while (l > 0 && (line[l - 1] == '\n' || line[l - 1] == '\r')) line[--l] = '\0';
                if (l > 0 && line[0] == '/') {
                    char *arr[1] = { line };
                    cb_add_files_to_tab(cb, 1, arr, 1);
                    if (cb->active_tab != 1) cb->shared_unread = true;
                }
            }
            fclose(fp);
            if (cb->open) {
                cb_render(cb);
                if (cb->server) schedule_all_outputs(cb->server);
            }
        }
    }

    if (!got_from_phone) return 0;

    char src_path[600];
    snprintf(src_path, sizeof(src_path), "%s/from_phone.txt", cb->sync_dir);
    int rfd = open(src_path, O_RDONLY | O_CLOEXEC);
    if (rfd < 0) return 0;
    char *buf = malloc(CB_MAX_READ_BYTES + 1);
    if (!buf) {
        close(rfd);
        return 0;
    }
    size_t total = 0;
    while (total < CB_MAX_READ_BYTES) {
        ssize_t r = read(rfd, buf + total, CB_MAX_READ_BYTES - total);
        if (r > 0) total += (size_t)r;
        else if (r < 0 && errno == EINTR) continue;
        else break;
    }
    close(rfd);
    buf[total] = '\0';

    if (total > 0) {
        cb->suppress_phone_sync = true;
        int prev_tab = cb->active_tab;
        cb->active_tab = 0;
        clipboard_menu_add_text(cb, buf);
        if (cb->count > 0) {
            cb_copy_item_to_clipboard(cb, 0);
        }
        cb->active_tab = prev_tab;
        cb->suppress_phone_sync = false;
    }
    free(buf);
    return 0;
}

static void cb_sync_init(aurade_clipboard_menu_t *cb) {
    cb->sync_inotify_fd = -1;
    cb->sync_wd = -1;
    const char *home = getenv("HOME");
    if (!home || !home[0] || !cb->server || !cb->server->wl_display) return;
    char p1[512], p2[512];
    snprintf(p1, sizeof(p1), "%s/.cache", home);
    mkdir(p1, 0755);
    snprintf(p2, sizeof(p2), "%s/.cache/aurade", home);
    mkdir(p2, 0755);
    snprintf(cb->sync_dir, sizeof(cb->sync_dir), "%s/.cache/aurade/clip_sync", home);
    mkdir(cb->sync_dir, 0700);

    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) return;
    int wd = inotify_add_watch(ifd, cb->sync_dir, IN_MOVED_TO | IN_CLOSE_WRITE);
    if (wd < 0) {
        close(ifd);
        return;
    }
    cb->sync_inotify_fd = ifd;
    cb->sync_wd = wd;
    struct wl_event_loop *loop = wl_display_get_event_loop(cb->server->wl_display);
    cb->sync_event_src = wl_event_loop_add_fd(loop, ifd, WL_EVENT_READABLE, cb_sync_on_inotify, cb);
}

void clipboard_menu_add_text(aurade_clipboard_menu_t *cb, const char *text) {
    if (!cb || !text || !text[0]) return;

    bool has_non_ws = false;
    for (const char *s = text; *s; s++) {
        if (!isspace((unsigned char)*s)) { has_non_ws = true; break; }
    }
    if (!has_non_ws) return;

    for (int i = 0; i < cb->count; i++) {
        if (cb->items[i].kind == CB_ITEM_TEXT && cb->items[i].text &&
            strcmp(cb->items[i].text, text) == 0) {
            cb_move_to_top(cb, i);
            cb->selected = 0;
            cb->copied_idx = -1;
            if (cb->open) {
                cb_render(cb);
                if (cb->server) schedule_all_outputs(cb->server);
            }
            return;
        }
    }

    if (cb->count >= CB_MAX_ITEMS) {
        cb_item_free_fields(&cb->items[CB_MAX_ITEMS - 1]);
        cb->count = CB_MAX_ITEMS - 1;
    }
    if (cb->count > 0) {
        memmove(&cb->items[1], &cb->items[0], (size_t)cb->count * sizeof(cb_item_t));
    }

    cb_item_t *it = &cb->items[0];
    memset(it, 0, sizeof(*it));
    it->kind = CB_ITEM_TEXT;
    it->text = strdup(text);
    cb_format_text_preview(text, it->title, sizeof(it->title),
                           it->subtitle, sizeof(it->subtitle));
    cb->count++;
    cb->selected = 0;
    cb->copied_idx = -1;

    if (cb->open) {
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
    }
    if (!cb->suppress_phone_sync) {
        cb_sync_write_to_phone(cb, text);
    }
}

static void cb_add_files_to_tab(aurade_clipboard_menu_t *cb, int tab, char **paths, int count) {
    if (!cb || !paths || count <= 0) return;
    if (count > CB_MAX_FILES_PER_ITEM) count = CB_MAX_FILES_PER_ITEM;

    cb_item_t *arr = cb_tab_items(cb, tab);
    int *cnt = cb_tab_count(cb, tab);

    size_t total_len = 1;
    for (int i = 0; i < count; i++) total_len += strlen(paths[i]) + 1;
    char *joined = malloc(total_len);
    if (!joined) return;
    size_t off = 0;
    for (int i = 0; i < count; i++) {
        size_t l = strlen(paths[i]);
        memcpy(joined + off, paths[i], l);
        off += l;
        if (i + 1 < count) joined[off++] = '\n';
    }
    joined[off] = '\0';

    for (int i = 0; i < *cnt; i++) {
        if (arr[i].kind == CB_ITEM_FILES && arr[i].text &&
            strcmp(arr[i].text, joined) == 0) {
            free(joined);
            cb_move_to_top_tab(cb, tab, i);
            if (tab == 1) cb->shared_selected = 0;
            else cb->selected = 0;
            cb->copied_idx = -1;
            if (cb->open) {
                cb_render(cb);
                if (cb->server) schedule_all_outputs(cb->server);
            }
            return;
        }
    }

    if (*cnt >= CB_MAX_ITEMS) {
        cb_item_free_fields(&arr[CB_MAX_ITEMS - 1]);
        *cnt = CB_MAX_ITEMS - 1;
    }
    if (*cnt > 0) {
        memmove(&arr[1], &arr[0], (size_t)(*cnt) * sizeof(cb_item_t));
    }

    cb_item_t *it = &arr[0];
    memset(it, 0, sizeof(*it));
    it->kind = CB_ITEM_FILES;
    it->text = joined;
    it->paths = calloc((size_t)count, sizeof(char *));
    it->path_count = 0;
    if (it->paths) {
        for (int i = 0; i < count; i++) {
            it->paths[it->path_count++] = strdup(paths[i]);
        }
    }

    const char *first = paths[0];
    const char *slash = strrchr(first, '/');
    const char *base = (slash && slash[1]) ? slash + 1 : first;

    struct stat st;
    it->is_dir = (count == 1 && stat(first, &st) == 0 && S_ISDIR(st.st_mode));
    if (!it->is_dir) {
        cb_extract_ext(base, it->ext, sizeof(it->ext));
    }

    if (count == 1) {
        snprintf(it->title, sizeof(it->title), "%s", base);
        snprintf(it->subtitle, sizeof(it->subtitle), "%s", it->is_dir ? "Folder" : "File");
    } else {
        snprintf(it->title, sizeof(it->title), "%s", base);
        snprintf(it->subtitle, sizeof(it->subtitle), "%d files", count);
    }

    (*cnt)++;
    if (tab == 1) cb->shared_selected = 0;
    else cb->selected = 0;
    cb->copied_idx = -1;

    if (cb->open) {
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
    }
}

static void cb_add_files_array(aurade_clipboard_menu_t *cb, char **paths, int count) {
    cb_add_files_to_tab(cb, 0, paths, count);
}

void clipboard_menu_add_file(aurade_clipboard_menu_t *cb, const char *path) {
    if (!cb || !path || !path[0]) return;
    char *arr[1] = { (char *)path };
    if (cb->open && cb->active_tab == 1) {
        cb_add_files_to_tab(cb, 1, arr, 1);
        cb_sync_write_files_to_phone(cb, arr, 1);
    } else {
        cb_add_files_to_tab(cb, 0, arr, 1);
    }
}

/* -------------------------------------------------------------------------
 * Async pipe reader for Wayland selection and external drag-and-drop
 * ------------------------------------------------------------------------- */

typedef struct {
    struct wl_list link;
    aurade_clipboard_menu_t *cb;
    int fd;
    struct wl_event_source *src;
    bool is_uri_list;
    bool is_image;
    bool is_drop;
    char image_mime[32];
    char *buf;
    size_t len;
    size_t cap;
} cb_pipe_read_t;

static void cb_pipe_read_finish(cb_pipe_read_t *pr) {
    if (!pr) return;
    wl_list_remove(&pr->link);
    if (pr->src) wl_event_source_remove(pr->src);
    if (pr->fd >= 0) close(pr->fd);
    free(pr->buf);
    free(pr);
}

static void cb_parse_uri_list_payload(aurade_clipboard_menu_t *cb, const char *data, bool is_drop) {
    if (!cb || !data || !data[0]) return;

    char *paths[CB_MAX_FILES_PER_ITEM];
    int pcount = 0;

    const char *p = data;
    while (*p && pcount < CB_MAX_FILES_PER_ITEM) {
        const char *nl = strpbrk(p, "\r\n");
        size_t l = nl ? (size_t)(nl - p) : strlen(p);

        if (l > 0 && p[0] != '#') {
            if (l > 7 && strncmp(p, "file://", 7) == 0) {
                const char *uri_path = p + 7;
                size_t uri_len = l - 7;
                if (uri_len > 9 && strncmp(uri_path, "localhost/", 10) == 0) {
                    uri_path += 9;
                    uri_len -= 9;
                }
                char decoded[1024];
                cb_uri_decode(decoded, sizeof(decoded), uri_path, uri_len);
                if (decoded[0] == '/') {
                    paths[pcount++] = strdup(decoded);
                }
            }
        }

        if (!nl) break;
        p = nl + 1;
        while (*p == '\r' || *p == '\n') p++;
    }

    if (pcount > 0) {
        if (is_drop && cb->open && cb->active_tab == 1) {
            cb_add_files_to_tab(cb, 1, paths, pcount);
            cb_sync_write_files_to_phone(cb, paths, pcount);
        } else {
            cb_add_files_array(cb, paths, pcount);
        }
        for (int i = 0; i < pcount; i++) free(paths[i]);
    }
}

static void cb_save_and_add_image(aurade_clipboard_menu_t *cb, const char *data, size_t len, const char *mime) {
    if (!cb || !data || len < 8 || !mime) return;
    const char *home = getenv("HOME");
    if (!home || !home[0]) return;

    char dir[512];
    snprintf(dir, sizeof(dir), "%s/.cache", home);
    mkdir(dir, 0755);
    snprintf(dir, sizeof(dir), "%s/.cache/aurade", home);
    mkdir(dir, 0755);
    snprintf(dir, sizeof(dir), "%s/.cache/aurade/clipboard", home);
    mkdir(dir, 0755);

    const char *ext = "png";
    if (strstr(mime, "jpeg") || strstr(mime, "jpg")) ext = "jpg";
    else if (strstr(mime, "webp")) ext = "webp";

    static unsigned img_seq = 0;
    time_t now = time(NULL);
    struct tm tm;
    localtime_r(&now, &tm);
    char path[640];
    snprintf(path, sizeof(path), "%s/clip_%04d%02d%02d_%02d%02d%02d_%u.%s",
             dir, tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
             tm.tm_hour, tm.tm_min, tm.tm_sec, ++img_seq, ext);

    int out_fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (out_fd < 0) return;
    cb_write_all(out_fd, data, len);
    close(out_fd);

    char *arr[1] = { path };
    cb_add_files_array(cb, arr, 1);
    if (cb->count > 0) {
        cb->items[0].is_image = true;
        snprintf(cb->items[0].image_mime, sizeof(cb->items[0].image_mime), "%s", mime);
        snprintf(cb->items[0].title, sizeof(cb->items[0].title), "Image %02d:%02d", tm.tm_hour, tm.tm_min);
        if (cb->open) {
            cb_render(cb);
            if (cb->server) schedule_all_outputs(cb->server);
        }
    }
}

static int cb_on_pipe_readable(int fd, uint32_t mask, void *data) {
    (void)mask;
    cb_pipe_read_t *pr = data;
    size_t max_cap = pr->is_image ? (16 * 1024 * 1024) : CB_MAX_READ_BYTES;

    while (1) {
        if (pr->len + 1 >= pr->cap) {
            if (pr->cap >= max_cap) break;
            size_t new_cap = pr->cap * 2;
            if (new_cap > max_cap) new_cap = max_cap;
            char *nb = realloc(pr->buf, new_cap);
            if (!nb) break;
            pr->buf = nb;
            pr->cap = new_cap;
        }
        ssize_t n = read(fd, pr->buf + pr->len, pr->cap - 1 - pr->len);
        if (n > 0) {
            pr->len += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return 0;
        }
        break;
    }

    pr->buf[pr->len] = '\0';
    if (pr->len > 0 && pr->cb) {
        if (pr->is_image) {
            cb_save_and_add_image(pr->cb, pr->buf, pr->len, pr->image_mime);
        } else if (pr->is_uri_list) {
            cb_parse_uri_list_payload(pr->cb, pr->buf, pr->is_drop);
        } else {
            clipboard_menu_add_text(pr->cb, pr->buf);
        }
    }

    cb_pipe_read_finish(pr);
    return 0;
}

static bool cb_source_has_mime(struct wlr_data_source *source, const char *target) {
    if (!source || !target) return false;
    char **mime_ptr;
    wl_array_for_each(mime_ptr, &source->mime_types) {
        if (*mime_ptr && strcmp(*mime_ptr, target) == 0) {
            return true;
        }
    }
    return false;
}

const char *clipboard_menu_pick_drag_mime(struct wlr_data_source *source) {
    if (!source) return NULL;
    static const char *const preferred[] = {
        "text/uri-list",
        "x-special/gnome-copied-files",
        "image/png",
        "image/jpeg",
        "image/webp",
        "text/plain;charset=utf-8",
        "UTF8_STRING",
        "text/plain",
        NULL
    };
    for (int i = 0; preferred[i]; i++) {
        if (cb_source_has_mime(source, preferred[i])) {
            return preferred[i];
        }
    }
    return NULL;
}

static void cb_receive_data_source_internal(aurade_clipboard_menu_t *cb,
                                            struct wlr_data_source *source,
                                            bool is_drop) {
    if (!cb || !cb->server || !source) return;
    if (source->impl == &cb_data_source_impl) return;

    const char *mime = clipboard_menu_pick_drag_mime(source);
    if (!mime) return;

    int fds[2];
    if (pipe(fds) != 0) return;
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    fcntl(fds[1], F_SETFD, FD_CLOEXEC);

    cb_pipe_read_t *pr = calloc(1, sizeof(*pr));
    if (!pr) {
        close(fds[0]);
        close(fds[1]);
        return;
    }
    pr->cb = cb;
    pr->fd = fds[0];
    pr->is_drop = is_drop;
    pr->is_image = (strncmp(mime, "image/", 6) == 0);
    if (pr->is_image) {
        snprintf(pr->image_mime, sizeof(pr->image_mime), "%s", mime);
        pr->cap = 256 * 1024;
    } else {
        pr->cap = CB_MAX_READ_BYTES;
    }
    pr->buf = malloc(pr->cap);
    if (!pr->buf) {
        free(pr);
        close(fds[0]);
        close(fds[1]);
        return;
    }
    pr->is_uri_list = (strcmp(mime, "text/uri-list") == 0 ||
                       strcmp(mime, "x-special/gnome-copied-files") == 0);

    struct wl_event_loop *loop = wl_display_get_event_loop(cb->server->wl_display);
    pr->src = wl_event_loop_add_fd(loop, fds[0], WL_EVENT_READABLE | WL_EVENT_HANGUP,
                                   cb_on_pipe_readable, pr);
    wl_list_insert(&cb->pending_reads, &pr->link);

    wlr_data_source_send(source, mime, fds[1]);
}

void clipboard_menu_receive_data_source(aurade_clipboard_menu_t *cb,
                                        struct wlr_data_source *source) {
    cb_receive_data_source_internal(cb, source, true);
}

static int cb_sel_defer_cb(void *data) {
    aurade_clipboard_menu_t *cb = data;
    if (!cb || !cb->server || !cb->server->seat) return 0;
    struct wlr_data_source *src = cb->server->seat->selection_source;
    if (!src || src->impl == &cb_data_source_impl) return 0;
    cb_receive_data_source_internal(cb, src, false);
    return 0;
}

static void cb_handle_set_selection(struct wl_listener *listener, void *data) {
    (void)data;
    aurade_clipboard_menu_t *cb = wl_container_of(listener, cb, set_selection);
    if (!cb || !cb->server || !cb->server->seat) return;
    struct wlr_data_source *src = cb->server->seat->selection_source;
    if (!src || src->impl == &cb_data_source_impl) return;
    if (!cb->sel_defer_timer) {
        struct wl_event_loop *loop = wl_display_get_event_loop(cb->server->wl_display);
        cb->sel_defer_timer = wl_event_loop_add_timer(loop, cb_sel_defer_cb, cb);
    }
    if (cb->sel_defer_timer) {
        wl_event_source_timer_update(cb->sel_defer_timer, 40);
    }
}

/* -------------------------------------------------------------------------
 * Geometry, Compact Layout (File Icon Grid + Compact Text Cards) & Rendering
 * ------------------------------------------------------------------------- */

static void cb_update_geom(aurade_clipboard_menu_t *cb) {
    int sw = cb->screen_width > 0 ? cb->screen_width : 1920;
    int sh = cb->screen_height > 0 ? cb->screen_height : 1080;

    const style_rule_t *sr_cb = cb->server ? styles_get(cb->server->styles, "clipboard", STYLE_STATE_NORMAL) : NULL;
    cb->panel_w = (sr_cb && sr_cb->has_width) ? (int)roundf(sr_cb->width) : CB_PANEL_W;
    if (cb->panel_w > sw - 24) cb->panel_w = sw - 24;
    if (cb->panel_w < 260) cb->panel_w = 260;

    cb->panel_h = (sr_cb && sr_cb->has_height) ? (int)roundf(sr_cb->height) : CB_PANEL_H;
    if (cb->panel_h > sh - TOPBAR_HEIGHT - 36) cb->panel_h = sh - TOPBAR_HEIGHT - 36;
    if (cb->panel_h < 260) cb->panel_h = 260;

    if (!cb->custom_pos) {
        cb->panel_x = sw - cb->panel_w - 20;
        cb->panel_y = (sh - cb->panel_h) / 2;
    }

    int max_x = sw - cb->panel_w - 8;
    int max_y = sh - cb->panel_h - 8;
    if (max_x < 8) max_x = 8;
    if (max_y < TOPBAR_HEIGHT + 6) max_y = TOPBAR_HEIGHT + 6;
    if (cb->panel_x < 8) cb->panel_x = 8;
    if (cb->panel_x > max_x) cb->panel_x = max_x;
    if (cb->panel_y < TOPBAR_HEIGHT + 6) cb->panel_y = TOPBAR_HEIGHT + 6;
    if (cb->panel_y > max_y) cb->panel_y = max_y;
}

static double cb_list_viewport_h(const aurade_clipboard_menu_t *cb) {
    double vh = (double)(cb->panel_h - CB_LIST_TOP - CB_LIST_BOTTOM);
    return vh > 40.0 ? vh : 40.0;
}

static void cb_compute_item_rects(aurade_clipboard_menu_t *cb) {
    double lw = (double)(cb->panel_w - CB_LIST_PAD_X * 2);
    double tile_w = (lw - (CB_GRID_COLS - 1) * CB_TILE_GAP) / (double)CB_GRID_COLS;
    cb_item_t *arr = cb_cur_items(cb);
    int cnt = cb_cur_count_const(cb);

    double y = 0.0;
    int col = 0;
    for (int i = 0; i < cnt; i++) {
        arr[i].rx = col * (tile_w + CB_TILE_GAP);
        arr[i].ry = y;
        arr[i].rw = tile_w;
        arr[i].rh = CB_TILE_H;
        col++;
        if (col >= CB_GRID_COLS) {
            col = 0;
            y += CB_TILE_H + CB_TILE_GAP;
        }
    }
    if (col > 0) {
        y += CB_TILE_H + CB_TILE_GAP;
    }
    cb->content_h = y;
}

static double cb_max_scroll(const aurade_clipboard_menu_t *cb) {
    double max_s = cb->content_h - cb_list_viewport_h(cb);
    return max_s > 0.0 ? max_s : 0.0;
}

static void cb_clamp_scroll(aurade_clipboard_menu_t *cb) {
    double max_s = cb_max_scroll(cb);
    double *sy = cb_cur_scroll(cb);
    if (*sy < 0.0) *sy = 0.0;
    if (*sy > max_s) *sy = max_s;
}

static void cb_ensure_selected_visible(aurade_clipboard_menu_t *cb) {
    int cnt = cb_cur_count_const(cb);
    int sel = *cb_cur_selected(cb);
    if (sel < 0 || sel >= cnt) return;
    cb_compute_item_rects(cb);
    cb_item_t *arr = cb_cur_items(cb);
    double *sy = cb_cur_scroll(cb);
    double top = arr[sel].ry;
    double bot = top + arr[sel].rh;
    double vh = cb_list_viewport_h(cb);
    if (top < *sy) *sy = top;
    else if (bot > *sy + vh) *sy = bot - vh;
    cb_clamp_scroll(cb);
}

static void cb_ellipsize_utf8(NVGcontext *vg, const char *src, float font_size, bool bold,
                              float max_w, char *out, size_t out_sz) {
    if (!out || out_sz == 0) return;
    out[0] = '\0';
    if (!src || !src[0]) return;

    snprintf(out, out_sz, "%s", src);
    if (!vg || nvg_text_width(vg, out, font_size, bold) <= max_w) return;

    size_t len = strlen(src);
    if (len >= out_sz) len = out_sz - 1;
    while (len > 0) {
        len--;
        while (len > 0 && (((unsigned char)src[len] & 0xC0) == 0x80)) len--;
        if (len + 4 > out_sz) continue;
        memcpy(out, src, len);
        memcpy(out + len, "...", 4);
        if (nvg_text_width(vg, out, font_size, bold) <= max_w) return;
    }
    snprintf(out, out_sz, "...");
}

static void cb_draw_file_icon(NVGcontext *vg, const cb_item_t *it,
                              float cx, float cy, float acc_r, float acc_g, float acc_b) {
    if (it->is_dir) {
        // Compact macOS-style blue folder glyph (40x32)
        float fx = cx - 20.0f, fy = cy - 15.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, 17.0f, 10.0f, 3.0f);
        nvgFillColor(vg, nvgRGBAf(acc_r * 0.85f, acc_g * 0.85f, acc_b * 0.95f, 0.92f));
        nvgFill(vg);

        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy + 5.0f, 40.0f, 26.0f, 5.0f);
        nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy + 5.0f, fx, fy + 31.0f,
                                           nvgRGBAf(acc_r * 1.05f, acc_g * 1.05f, acc_b * 1.05f, 0.96f),
                                           nvgRGBAf(acc_r * 0.72f, acc_g * 0.72f, acc_b * 0.88f, 0.96f)));
        nvgFill(vg);
    } else {
        // Compact document icon (32x38) with folded corner and extension badge
        float dx = cx - 16.0f, dy = cy - 19.0f, dw = 32.0f, dh = 38.0f;
        nvgBeginPath(vg);
        nvgMoveTo(vg, dx + 4.0f, dy);
        nvgLineTo(vg, dx + dw - 9.0f, dy);
        nvgLineTo(vg, dx + dw, dy + 9.0f);
        nvgLineTo(vg, dx + dw, dy + dh - 4.0f);
        nvgQuadTo(vg, dx + dw, dy + dh, dx + dw - 4.0f, dy + dh);
        nvgLineTo(vg, dx + 4.0f, dy + dh);
        nvgQuadTo(vg, dx, dy + dh, dx, dy + dh - 4.0f);
        nvgLineTo(vg, dx, dy + 4.0f);
        nvgQuadTo(vg, dx, dy, dx + 4.0f, dy);
        nvgClosePath(vg);
        nvgFillPaint(vg, nvgLinearGradient(vg, dx, dy, dx, dy + dh,
                                           nvgRGBAf(0.94f, 0.96f, 1.0f, 0.94f),
                                           nvgRGBAf(0.80f, 0.84f, 0.92f, 0.94f)));
        nvgFill(vg);

        // Folded ear
        nvgBeginPath(vg);
        nvgMoveTo(vg, dx + dw - 9.0f, dy);
        nvgLineTo(vg, dx + dw - 9.0f, dy + 9.0f);
        nvgLineTo(vg, dx + dw, dy + 9.0f);
        nvgClosePath(vg);
        nvgFillColor(vg, nvgRGBAf(0.65f, 0.70f, 0.80f, 0.85f));
        nvgFill(vg);

        if (it->ext[0]) {
            float pw = 26.0f, ph = 12.0f;
            nvgBeginPath(vg);
            nvgRoundedRect(vg, cx - pw * 0.5f, dy + dh - 16.0f, pw, ph, 3.0f);
            nvgFillColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.92f));
            nvgFill(vg);
            nvg_draw_text(vg, it->ext, 8.0f, true, 1.0f, 1.0f, 1.0f, 0.98f,
                          cx, dy + dh - 10.0f, true, true);
        }
    }

    if (it->path_count > 1) {
        char badge[16];
        snprintf(badge, sizeof(badge), "+%d", it->path_count - 1);
        float bw = 22.0f, bh = 15.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cx + 8.0f, cy - 22.0f, bw, bh, 7.5f);
        nvgFillColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.95f));
        nvgFill(vg);
        nvg_draw_text(vg, badge, 9.5f, true, 1.0f, 1.0f, 1.0f, 0.98f,
                      cx + 8.0f + bw * 0.5f, cy - 22.0f + bh * 0.5f, true, true);
    }
}

static void cb_draw_text_icon(NVGcontext *vg, float cx, float cy) {
    float dx = cx - 16.0f, dy = cy - 19.0f, dw = 32.0f, dh = 38.0f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, dx, dy, dw, dh, 6.0f);
    nvgFillPaint(vg, nvgLinearGradient(vg, dx, dy, dx, dy + dh,
                                       nvgRGBAf(0.56f, 0.44f, 0.96f, 0.92f),
                                       nvgRGBAf(0.38f, 0.28f, 0.78f, 0.94f)));
    nvgFill(vg);

    // Subtle text lines inside note card
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.42f));
    nvgStrokeWidth(vg, 1.6f);
    nvgLineCap(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgMoveTo(vg, dx + 6.5f, dy + 24.5f);
    nvgLineTo(vg, dx + dw - 6.5f, dy + 24.5f);
    nvgMoveTo(vg, dx + 6.5f, dy + 29.5f);
    nvgLineTo(vg, dx + dw - 11.5f, dy + 29.5f);
    nvgStroke(vg);

    nvg_draw_text(vg, "T", 15.0f, true, 1.0f, 1.0f, 1.0f, 0.96f,
                  cx, dy + 13.0f, true, true);
}

static void cb_render_drag_sprite(aurade_clipboard_menu_t *cb) {
    int cnt = cb ? cb_cur_count_const(cb) : 0;
    if (!cb || !cb->dragging || cb->drag_idx < 0 || cb->drag_idx >= cnt) return;
    if (!cb->drag_scene || !nvg_renderer_available()) return;

    if (!cb->drag_buf) {
        cb->drag_buf = nvg_buffer_create(CB_DRAG_SPRITE_W, CB_DRAG_SPRITE_H);
    }
    if (!cb->drag_buf) return;

    NVGcontext *vg = nvg_buffer_begin(cb->drag_buf);
    if (!vg) return;

    const cb_item_t *it = &cb_cur_items_const(cb)[cb->drag_idx];
    float acc_r = 0.28f, acc_g = 0.58f, acc_b = 1.0f;
    nvg_get_accent_color(&acc_r, &acc_g, &acc_b);

    float w = 104.0f, h = 78.0f;
    float x = (CB_DRAG_SPRITE_W - w) * 0.5f;
    float y = (CB_DRAG_SPRITE_H - h) * 0.5f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, w, h, 14.0f);
    nvgFillColor(vg, nvgRGBAf(0.12f, 0.14f, 0.18f, 0.90f));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.92f));
    nvgStrokeWidth(vg, 1.5f);
    nvgStroke(vg);

    if (it->kind == CB_ITEM_FILES) {
        cb_draw_file_icon(vg, it, x + w * 0.5f, y + 30.0f, acc_r, acc_g, acc_b);
    } else {
        cb_draw_text_icon(vg, x + w * 0.5f, y + 30.0f);
    }
    char lbl[128];
    cb_ellipsize_utf8(vg, it->title, 11.0f, true, w - 12.0f, lbl, sizeof(lbl));
    nvg_draw_text(vg, lbl, 11.0f, true, 1.0f, 1.0f, 1.0f, 0.95f,
                  x + w * 0.5f, y + h - 13.0f, true, true);

    nvg_buffer_end(cb->drag_buf, cb->drag_scene);
    wlr_scene_node_set_enabled(&cb->drag_scene->node, true);
    wlr_scene_node_raise_to_top(&cb->drag_scene->node);
}

static void cb_apply_anim_transform(aurade_clipboard_menu_t *cb) {
    if (!cb) return;
    double scale = cb->anim_scale > 0.05 ? cb->anim_scale : 1.0;
    double opacity = cb->anim_opacity;
    if (opacity < 0.0) opacity = 0.0;
    if (opacity > 1.0) opacity = 1.0;
    double y_off = cb->anim_y_offset;

    int full_buf_w = cb->panel_w + CB_SHADOW_PAD * 2;
    int full_buf_h = cb->panel_h + CB_SHADOW_PAD * 2;
    int cur_buf_w = (int)round(full_buf_w * scale);
    int cur_buf_h = (int)round(full_buf_h * scale);
    if (cur_buf_w < 1) cur_buf_w = 1;
    if (cur_buf_h < 1) cur_buf_h = 1;

    double cx = cb->panel_x + cb->panel_w * 0.5;
    double cy = cb->panel_y + cb->panel_h * 0.5;
    int bx = (int)round(cx - cur_buf_w * 0.5);
    int by = (int)round(cy - cur_buf_h * 0.5 + y_off);

    if (cb->scene_buffer) {
        wlr_scene_node_set_position(&cb->scene_buffer->node, bx, by);
        wlr_scene_buffer_set_dest_size(cb->scene_buffer, cur_buf_w, cur_buf_h);
        wlr_scene_buffer_set_opacity(cb->scene_buffer, (float)opacity);
    }

    glass_element_t go = cb->server ? cb->server->config.glass_control_center
                                    : (glass_element_t){ 0.85, 1.0, true };
    bool blur_enabled = (go.blur > 0.01 || go.liquid_glass);
    if (cb->blur_node) {
        if (blur_enabled && opacity > 0.05) {
            int cur_pw = (int)round(cb->panel_w * scale);
            int cur_ph = (int)round(cb->panel_h * scale);
            if (cur_pw < 1) cur_pw = 1;
            if (cur_ph < 1) cur_ph = 1;
            int px = (int)round(cx - cur_pw * 0.5);
            int py = (int)round(cy - cur_ph * 0.5 + y_off);
            int rad = (int)round(CB_CORNER_R * scale);
            if (rad < 1) rad = 1;
            wlr_scene_blur_set_size(cb->blur_node, cur_pw, cur_ph);
            wlr_scene_blur_set_corner_radius(cb->blur_node, rad);
            wlr_scene_blur_set_alpha(cb->blur_node, (float)opacity);
            wlr_scene_node_set_position(&cb->blur_node->node, px, py);
            wlr_scene_node_set_enabled(&cb->blur_node->node, true);
            if (cb->scene_buffer) {
                wlr_scene_node_place_below(&cb->blur_node->node, &cb->scene_buffer->node);
            }
        } else {
            wlr_scene_node_set_enabled(&cb->blur_node->node, false);
        }
    }
}

static void cb_render(aurade_clipboard_menu_t *cb) {
    if (!cb || !cb->open) return;

    cb_update_geom(cb);
    cb_compute_item_rects(cb);
    cb_clamp_scroll(cb);

    int buf_w = cb->panel_w + CB_SHADOW_PAD * 2;
    int buf_h = cb->panel_h + CB_SHADOW_PAD * 2;

    if (nvg_renderer_available()) {
        if (!cb->nvg_buf) {
            cb->nvg_buf = nvg_buffer_create(buf_w, buf_h);
        } else if (cb->nvg_buf->width != buf_w || cb->nvg_buf->height != buf_h) {
            nvg_buffer_resize(cb->nvg_buf, buf_w, buf_h);
        }
    }

    glass_element_t go = cb->server ? cb->server->config.glass_control_center
                                    : (glass_element_t){ 0.85, 1.0, true };
    bool liquid = go.liquid_glass;
    bool blur_enabled = (go.blur > 0.01 || liquid);

    if (cb->scene_buffer) {
        wlr_scene_node_set_position(&cb->scene_buffer->node,
                                    cb->panel_x - CB_SHADOW_PAD,
                                    cb->panel_y - CB_SHADOW_PAD);
        wlr_scene_node_set_enabled(&cb->scene_buffer->node, true);
        wlr_scene_node_raise_to_top(&cb->scene_buffer->node);
    }

    if (cb->blur_node) {
        if (blur_enabled) {
            wlr_scene_blur_set_size(cb->blur_node, cb->panel_w, cb->panel_h);
            wlr_scene_blur_set_corner_radius(cb->blur_node, (int)CB_CORNER_R);
            wlr_scene_blur_set_liquid_glass(cb->blur_node, liquid);
            wlr_scene_blur_set_strength(cb->blur_node, (float)go.blur);
            wlr_scene_blur_set_alpha(cb->blur_node, 1.0f);
            wlr_scene_node_set_position(&cb->blur_node->node, cb->panel_x, cb->panel_y);
            wlr_scene_node_set_enabled(&cb->blur_node->node, true);
            if (cb->scene_buffer) {
                wlr_scene_node_place_below(&cb->blur_node->node, &cb->scene_buffer->node);
            }
        } else {
            wlr_scene_node_set_enabled(&cb->blur_node->node, false);
        }
    }

    if (!cb->nvg_buf || !nvg_renderer_available()) return;
    NVGcontext *vg = nvg_buffer_begin(cb->nvg_buf);
    if (!vg) return;

    const style_rule_t *sr_cb = cb->server ? styles_get(cb->server->styles, "clipboard", STYLE_STATE_NORMAL) : NULL;
    float fx = (float)CB_SHADOW_PAD;
    float fy = (float)CB_SHADOW_PAD;
    float fw = (float)cb->panel_w;
    float fh = (float)cb->panel_h;
    float fr = (sr_cb && sr_cb->has_border_radius) ? sr_cb->border_radius : CB_CORNER_R;
    float fop = (float)go.opacity;
    if (fop < 0.72f) fop = 0.72f;
    if (fop > 1.0f) fop = 1.0f;

    float acc_r = 0.28f, acc_g = 0.58f, acc_b = 1.0f;
    nvg_get_accent_color(&acc_r, &acc_g, &acc_b);

    bool dark = !cb->server || cb->server->config.dark_mode;
    float tr = dark ? 1.0f : 0.10f, tg = dark ? 1.0f : 0.11f, tb = dark ? 1.0f : 0.14f;
    float hr = dark ? 1.0f : 0.0f;

    nvg_draw_drop_shadow(vg, fx, fy + 2.0f, fw, fh, fr, 16.0f, dark ? 0.44f : 0.22f);

    if (sr_cb && (sr_cb->has_bg || sr_cb->has_bg_grad)) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh, fr);
        if (sr_cb->has_bg_grad) {
            nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh,
                                               nvgRGBAf(sr_cb->bg_grad_start.r, sr_cb->bg_grad_start.g,
                                                        sr_cb->bg_grad_start.b, sr_cb->bg_grad_start.a),
                                               nvgRGBAf(sr_cb->bg_grad_end.r, sr_cb->bg_grad_end.g,
                                                        sr_cb->bg_grad_end.b, sr_cb->bg_grad_end.a)));
        } else {
            nvgFillColor(vg, nvgRGBAf(sr_cb->bg.r, sr_cb->bg.g, sr_cb->bg.b, sr_cb->bg.a));
        }
        nvgFill(vg);
        style_color_t bc = sr_cb->has_border_color ? sr_cb->border_color : (style_color_t){1, 1, 1, 0.18f};
        nvgStrokeColor(vg, nvgRGBAf(bc.r, bc.g, bc.b, bc.a));
        nvgStrokeWidth(vg, sr_cb->has_border_width ? sr_cb->border_width : 1.0f);
        nvgStroke(vg);
    } else if (liquid) {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh, fr);
        nvgFillPaint(vg, nvgLinearGradient(vg, fx, fy, fx, fy + fh,
                                           dark ? nvgRGBAf(0.14f, 0.16f, 0.22f, 0.48f * fop)
                                                : nvgRGBAf(0.96f, 0.97f, 0.99f, 0.80f * fop),
                                           dark ? nvgRGBAf(0.06f, 0.07f, 0.10f, 0.62f * fop)
                                                : nvgRGBAf(0.90f, 0.92f, 0.96f, 0.88f * fop)));
        nvgFill(vg);
        nvg_draw_refractive_glass_rim(vg, fx, fy, fw, fh, fr, 0.90f * fop);
    } else {
        nvgBeginPath(vg);
        nvgRoundedRect(vg, fx, fy, fw, fh, fr);
        nvgFillColor(vg, dark ? nvgRGBAf(0.11f, 0.12f, 0.15f, 0.95f)
                              : nvgRGBAf(0.95f, 0.96f, 0.98f, 0.96f));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.16f : 0.12f));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    }

    // Header
    int cur_cnt = cb_cur_count_const(cb);
    int cur_sel = *cb_cur_selected(cb);
    double cur_scroll = *cb_cur_scroll(cb);
    cb_item_t *cur_arr = cb_cur_items(cb);

    float hy = fy + CB_HEADER_H * 0.5f;
    nvg_draw_text(vg, cb->active_tab == 1 ? "Shared" : "Clipboard", 16.0f, true, tr, tg, tb, 0.96f,
                  fx + 18.0f, hy, false, true);

    char cnt_str[16];
    snprintf(cnt_str, sizeof(cnt_str), "%d", cur_cnt);
    float pill_x = fx + (cb->active_tab == 1 ? 84.0f : 104.0f);
    float pill_w = 24.0f + (cur_cnt >= 10 ? 6.0f : 0.0f);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, pill_x, hy - 10.0f, pill_w, 20.0f, 10.0f);
    nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.13f : 0.09f));
    nvgFill(vg);
    nvg_draw_text(vg, cnt_str, 11.5f, true, tr, tg, tb, 0.84f,
                  pill_x + pill_w * 0.5f, hy + 0.5f, true, true);

    if (cb->copied_idx >= 0 && cb->copied_idx < cur_cnt) {
        float cp_x = pill_x + pill_w + 8.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, cp_x, hy - 10.0f, 54.0f, 20.0f, 10.0f);
        nvgFillColor(vg, nvgRGBAf(0.20f, 0.78f, 0.42f, dark ? 0.28f : 0.22f));
        nvgFill(vg);
        nvg_draw_text(vg, "Copied", 11.0f, true, dark ? 0.55f : 0.08f, dark ? 1.0f : 0.58f, dark ? 0.72f : 0.24f, 0.96f,
                      cp_x + 27.0f, hy + 0.5f, true, true);
    }

    float close_x = fx + fw - 38.0f;
    float close_y = hy - 12.0f;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, close_x, close_y, 24.0f, 24.0f, 12.0f);
    nvgFillColor(vg, nvgRGBAf(hr, hr, hr, cb->hover_close ? (dark ? 0.22f : 0.14f) : (dark ? 0.10f : 0.07f)));
    nvgFill(vg);
    nvg_draw_text(vg, "x", 13.0f, true, tr, tg, tb, 0.90f,
                  close_x + 12.0f, close_y + 11.5f, true, true);

    if (cur_cnt > 0) {
        float clr_w = 54.0f;
        float clr_x = close_x - clr_w - 8.0f;
        float clr_y = hy - 12.0f;
        nvgBeginPath(vg);
        nvgRoundedRect(vg, clr_x, clr_y, clr_w, 24.0f, 12.0f);
        nvgFillColor(vg, nvgRGBAf(hr, hr, hr, cb->hover_clear ? (dark ? 0.22f : 0.14f) : (dark ? 0.11f : 0.07f)));
        nvgFill(vg);
        nvg_draw_text(vg, "Clear", 12.0f, true, tr, tg, tb, 0.90f,
                      clr_x + clr_w * 0.5f, clr_y + 12.0f, true, true);
    }

    // Segmented Tabs: Clipboard | Shared
    float tab_x = fx + (float)CB_LIST_PAD_X;
    float tab_y = fy + (float)CB_HEADER_H;
    float tab_w = fw - (float)(CB_LIST_PAD_X * 2);
    float tab_h = (float)(CB_TABS_H - 4);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, tab_x, tab_y, tab_w, tab_h, 10.0f);
    nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.07f : 0.06f));
    nvgFill(vg);

    float half_w = (tab_w - 6.0f) * 0.5f;
    for (int t = 0; t < 2; t++) {
        float bx = tab_x + 3.0f + (float)t * half_w;
        float by = tab_y + 3.0f;
        float bh = tab_h - 6.0f;
        bool active = (cb->active_tab == t);
        bool hovered = (cb->hover_tab == t);
        if (active || hovered) {
            nvgBeginPath(vg);
            nvgRoundedRect(vg, bx, by, half_w, bh, 7.5f);
            if (active) {
                nvgFillColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.90f));
            } else {
                nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.08f : 0.06f));
            }
            nvgFill(vg);
        }
        char tlbl[32];
        if (t == 0) snprintf(tlbl, sizeof(tlbl), "Clipboard (%d)", cb->count);
        else snprintf(tlbl, sizeof(tlbl), "Shared (%d)", cb->shared_count);
        nvg_draw_text(vg, tlbl, 11.5f, active,
                      active ? 1.0f : tr, active ? 1.0f : tg, active ? 1.0f : tb, active ? 0.98f : 0.72f,
                      bx + half_w * 0.5f, by + bh * 0.5f, true, true);
        if (t == 1 && cb->shared_unread && !active) {
            nvgBeginPath(vg);
            nvgCircle(vg, bx + half_w - 14.0f, by + bh * 0.5f, 3.5f);
            nvgFillColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.98f));
            nvgFill(vg);
        }
    }

    // Drop zone banner
    float dz_x = fx + (float)CB_LIST_PAD_X;
    float dz_y = fy + (float)(CB_HEADER_H + CB_TABS_H) + 2.0f;
    float dz_w = fw - (float)(CB_LIST_PAD_X * 2);
    float dz_h = (float)CB_DROPZONE_H;

    nvgBeginPath(vg);
    nvgRoundedRect(vg, dz_x, dz_y, dz_w, dz_h, 11.0f);
    if (cb->drag_hover) {
        nvgFillColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.28f));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.95f));
        nvgStrokeWidth(vg, 2.0f);
        nvgStroke(vg);
    } else {
        nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.06f : 0.05f));
        nvgFill(vg);
        nvgStrokeColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.15f : 0.12f));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    }
    const char *dz_txt = (cb->active_tab == 1)
        ? (cb->drag_hover ? "Release to AirDrop to phone" : "Drop files here to AirDrop · Drag out to use")
        : (cb->drag_hover ? "Release to add to Clipboard" : "Drop files/text here · Drag items out to paste");
    nvg_draw_text(vg, dz_txt,
                  11.5f, cb->drag_hover,
                  tr, tg, tb, cb->drag_hover ? 0.98f : 0.70f,
                  dz_x + dz_w * 0.5f, dz_y + dz_h * 0.5f, true, true);

    // List viewport
    float lx = fx + (float)CB_LIST_PAD_X;
    float ly = fy + (float)CB_LIST_TOP;
    float lw = fw - (float)(CB_LIST_PAD_X * 2);
    float lh = (float)cb_list_viewport_h(cb);

    if (cur_cnt == 0) {
        nvg_draw_text(vg, cb->active_tab == 1 ? "No shared files yet" : "Clipboard is empty", 14.5f, true,
                      tr, tg, tb, 0.76f,
                      lx + lw * 0.5f, ly + lh * 0.42f, true, true);
        nvg_draw_text(vg, cb->active_tab == 1
                              ? "Drag files in Aura Connect on Android or drop here"
                              : "Copy or drop files & text here, then drag out",
                      12.0f, false,
                      tr, tg, tb, 0.52f,
                      lx + lw * 0.5f, ly + lh * 0.42f + 24.0f, true, true);
    } else {
        nvgSave(vg);
        nvgScissor(vg, fx + 4.0f, ly, fw - 8.0f, lh);

        for (int i = 0; i < cur_cnt; i++) {
            cb_item_t *it = &cur_arr[i];
            float ix = lx + (float)it->rx;
            float iy = ly + (float)(it->ry - cur_scroll);
            float iw = (float)it->rw;
            float ih = (float)it->rh;
            if (iy + ih < ly - 4.0f || iy > ly + lh + 4.0f) continue;

            bool is_sel = (i == cur_sel && cb->kb_focused);
            bool is_hov = (i == cb->hover_item);
            bool is_dragged = (cb->dragging && i == cb->drag_idx);

            nvgBeginPath(vg);
            nvgRoundedRect(vg, ix, iy, iw, ih, 11.0f);
            if (is_dragged) {
                nvgFillColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.22f));
            } else if (is_sel || is_hov) {
                nvgFillColor(vg, nvgRGBAf(hr, hr, hr, is_sel ? (dark ? 0.16f : 0.12f) : (dark ? 0.12f : 0.09f)));
            } else {
                nvgFillColor(vg, nvgRGBAf(hr, hr, hr, dark ? 0.06f : 0.05f));
            }
            nvgFill(vg);

            if (is_sel || is_dragged) {
                nvgBeginPath(vg);
                nvgRoundedRect(vg, ix + 0.75f, iy + 0.75f, iw - 1.5f, ih - 1.5f, 10.5f);
                nvgStrokeColor(vg, nvgRGBAf(acc_r, acc_g, acc_b, 0.88f));
                nvgStrokeWidth(vg, 1.4f);
                nvgStroke(vg);
            }

            bool drew_thumb = false;
            if (it->kind == CB_ITEM_FILES && it->path_count == 1 && it->paths && it->paths[0] &&
                (it->is_image || strcasecmp(it->ext, "PNG") == 0 ||
                 strcasecmp(it->ext, "JPG") == 0 || strcasecmp(it->ext, "JPEG") == 0)) {
                if (!it->thumb_tried) {
                    it->thumb_tried = true;
                    it->thumb_img = nvgCreateImage(vg, it->paths[0], 0);
                }
                if (it->thumb_img > 0) {
                    int img_w = 0, img_h = 0;
                    nvgImageSize(vg, it->thumb_img, &img_w, &img_h);
                    if (img_w > 0 && img_h > 0) {
                        float tw = iw - 16.0f;
                        float th = 46.0f;
                        float tx = ix + 8.0f;
                        float ty = iy + 8.0f;
                        float sc = fmaxf(tw / (float)img_w, th / (float)img_h);
                        float dw = (float)img_w * sc;
                        float dh = (float)img_h * sc;
                        float ox = tx + (tw - dw) * 0.5f;
                        float oy = ty + (th - dh) * 0.5f;
                        NVGpaint pat = nvgImagePattern(vg, ox, oy, dw, dh, 0.0f, it->thumb_img, 1.0f);
                        nvgBeginPath(vg);
                        nvgRoundedRect(vg, tx, ty, tw, th, 7.0f);
                        nvgFillPaint(vg, pat);
                        nvgFill(vg);
                        nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.16f));
                        nvgStrokeWidth(vg, 1.0f);
                        nvgStroke(vg);
                        drew_thumb = true;
                    }
                }
            }
            if (!drew_thumb) {
                if (it->kind == CB_ITEM_FILES) {
                    cb_draw_file_icon(vg, it, ix + iw * 0.5f, iy + 31.0f, acc_r, acc_g, acc_b);
                } else {
                    cb_draw_text_icon(vg, ix + iw * 0.5f, iy + 31.0f);
                }
            }

            char short_name[128];
            cb_ellipsize_utf8(vg, it->title, 11.0f, is_sel || is_hov,
                              iw - 10.0f, short_name, sizeof(short_name));
            nvg_draw_text(vg, short_name, 11.0f, is_sel || is_hov,
                          tr, tg, tb, 0.92f,
                          ix + iw * 0.5f, iy + ih - 13.0f, true, true);

            if (is_hov || is_sel) {
                float dx = ix + iw - 20.0f;
                float dy = iy + 4.0f;
                bool del_hov = (is_hov && cb->hover_delete);
                nvgBeginPath(vg);
                nvgRoundedRect(vg, dx, dy, 16.0f, 16.0f, 8.0f);
                nvgFillColor(vg, del_hov ? nvgRGBAf(0.95f, 0.30f, 0.30f, 0.65f)
                                         : nvgRGBAf(0.0f, 0.0f, 0.0f, 0.42f));
                nvgFill(vg);
                nvg_draw_text(vg, "x", 10.0f, true, 1.0f, 1.0f, 1.0f, 0.92f,
                              dx + 8.0f, dy + 7.5f, true, true);
            }
        }

        nvgRestore(vg);

        double max_s = cb_max_scroll(cb);
        if (max_s > 1.0) {
            double total = max_s + lh;
            float bar_h = (float)(lh * (lh / total));
            if (bar_h < 28.0f) bar_h = 28.0f;
            float bar_y = ly + (float)((cur_scroll / max_s) * (lh - bar_h));
            nvgBeginPath(vg);
            nvgRoundedRect(vg, fx + fw - 7.0f, bar_y, 3.5f, bar_h, 1.75f);
            nvgFillColor(vg, nvgRGBAf(hr, hr, hr, 0.28f));
            nvgFill(vg);
        }
    }

    nvg_buffer_end(cb->nvg_buf, cb->scene_buffer);
    cb_apply_anim_transform(cb);
}

/* -------------------------------------------------------------------------
 * Public lifecycle & interaction API
 * ------------------------------------------------------------------------- */

aurade_clipboard_menu_t *clipboard_menu_create(aurade_server_t *server) {
    aurade_clipboard_menu_t *cb = calloc(1, sizeof(*cb));
    if (!cb) return NULL;
    cb->server = server;
    cb->screen_width = server->screen_width > 0 ? server->screen_width : 1920;
    cb->screen_height = server->screen_height > 0 ? server->screen_height : 1080;
    cb->hover_item = -1;
    cb->hover_tab = -1;
    cb->copied_idx = -1;
    cb->drag_idx = -1;
    wl_list_init(&cb->pending_reads);
    cb_update_geom(cb);

    cb->scene_buffer = wlr_scene_buffer_create(server->overlay_tree, NULL);
    cb->blur_node = wlr_scene_blur_create(server->overlay_tree, cb->panel_w, cb->panel_h);
    if (cb->scene_buffer) wlr_scene_node_set_enabled(&cb->scene_buffer->node, false);
    if (cb->blur_node) wlr_scene_node_set_enabled(&cb->blur_node->node, false);

    if (server->drag_tree) {
        cb->drag_scene = wlr_scene_buffer_create(server->drag_tree, NULL);
        if (cb->drag_scene) wlr_scene_node_set_enabled(&cb->drag_scene->node, false);
    }

    if (server->seat) {
        cb->set_selection.notify = cb_handle_set_selection;
        wl_signal_add(&server->seat->events.set_selection, &cb->set_selection);
    }
    cb_sync_init(cb);
    return cb;
}

void clipboard_menu_destroy(aurade_clipboard_menu_t *cb) {
    if (!cb) return;
    if (cb->sync_event_src) {
        wl_event_source_remove(cb->sync_event_src);
        cb->sync_event_src = NULL;
    }
    if (cb->sync_inotify_fd >= 0) {
        close(cb->sync_inotify_fd);
        cb->sync_inotify_fd = -1;
    }
    cb_dnd_leave(cb);
    if (cb->sel_defer_timer) {
        wl_event_source_remove(cb->sel_defer_timer);
        cb->sel_defer_timer = NULL;
    }
    if (cb->set_selection.link.next) {
        wl_list_remove(&cb->set_selection.link);
    }
    cb_pipe_read_t *pr, *tmp;
    wl_list_for_each_safe(pr, tmp, &cb->pending_reads, link) {
        cb_pipe_read_finish(pr);
    }
    cb_clear_tab(cb, 0);
    cb_clear_tab(cb, 1);
    if (cb->drag_buf) {
        nvg_buffer_destroy(cb->drag_buf);
        cb->drag_buf = NULL;
    }
    if (cb->nvg_buf) {
        nvg_buffer_destroy(cb->nvg_buf);
        cb->nvg_buf = NULL;
    }
    free(cb);
}

void clipboard_menu_resize(aurade_clipboard_menu_t *cb, int width, int height) {
    if (!cb) return;
    cb->screen_width = width > 0 ? width : 1920;
    cb->screen_height = height > 0 ? height : 1080;
    cb_update_geom(cb);
    if (cb->open) cb_render(cb);
}

bool clipboard_menu_is_open(const aurade_clipboard_menu_t *cb) {
    return cb && cb->open;
}

bool clipboard_menu_is_kb_focused(const aurade_clipboard_menu_t *cb) {
    return cb && cb->open && cb->kb_focused;
}

bool clipboard_menu_is_dragging(const aurade_clipboard_menu_t *cb) {
    return cb && (cb->drag_pending || cb->dragging || cb->panel_dragging);
}

void clipboard_menu_set_kb_focused(aurade_clipboard_menu_t *cb, bool focused) {
    if (!cb || cb->kb_focused == focused) return;
    cb->kb_focused = focused;
    if (cb->open) {
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
    }
}

void clipboard_menu_open(aurade_clipboard_menu_t *cb) {
    if (!cb) return;
    cb->open = true;
    cb->kb_focused = true;
    cb->drag_hover = false;
    cb->hover_item = -1;
    cb->hover_tab = -1;
    cb->hover_delete = false;
    cb->hover_clear = false;
    cb->hover_close = false;
    cb->copied_idx = -1;
    int *sel = cb_cur_selected(cb);
    if (*sel >= cb_cur_count_const(cb)) *sel = 0;

    // Window-style pop-in spring animation (tunable via clipboard.css)
    const style_rule_t *sr_cb = cb->server ? styles_get(cb->server->styles, "clipboard", STYLE_STATE_NORMAL) : NULL;
    spring_config_t open_cfg = {
        .mass = 1.0,
        .stiffness = (sr_cb && sr_cb->has_spring_stiffness) ? sr_cb->spring_stiffness : 380.0,
        .damping = (sr_cb && sr_cb->has_spring_damping) ? sr_cb->spring_damping : 0.86,
        .velocity_threshold = 0.005,
        .position_threshold = 0.001,
    };
    spring_simulation_start(&cb->anim_spring, &open_cfg, 0.0, 1.0, 0.0);
    cb->anim_mode = CB_ANIM_OPEN;
    cb->anim_scale = (sr_cb && sr_cb->has_scale) ? sr_cb->anim_scale : 0.78;
    cb->anim_opacity = 0.0;
    cb->anim_y_offset = (sr_cb && sr_cb->has_translate_y) ? sr_cb->anim_ty : 16.0;

    cb_render(cb);
    if (cb->server) schedule_all_outputs(cb->server);
}

void clipboard_menu_cancel_drag(aurade_clipboard_menu_t *cb) {
    if (!cb) return;
    cb->panel_dragging = false;
    cb_dnd_leave(cb);
    if (cb->drag_scene) wlr_scene_node_set_enabled(&cb->drag_scene->node, false);
    if (!cb->dragging && !cb->drag_pending) return;
    cb->dragging = false;
    cb->drag_pending = false;
    cb->drag_idx = -1;
    if (cb->open) cb_render(cb);
    if (cb->server) schedule_all_outputs(cb->server);
}

void clipboard_menu_close(aurade_clipboard_menu_t *cb) {
    if (!cb || !cb->open) return;
    clipboard_menu_cancel_drag(cb);
    cb->open = false;
    cb->kb_focused = false;
    cb->drag_hover = false;
    cb->copied_idx = -1;

    // Window-style shrink & fade-out animation (tunable via clipboard.css)
    const style_rule_t *sr_cb = cb->server ? styles_get(cb->server->styles, "clipboard", STYLE_STATE_NORMAL) : NULL;
    cb->anim_mode = CB_ANIM_CLOSE;
    cb->anim_elapsed = 0.0;
    cb->anim_duration = (sr_cb && sr_cb->has_duration) ? sr_cb->duration_sec : 0.20;
    cb->anim_scale = 1.0;
    cb->anim_opacity = 1.0;
    cb->anim_y_offset = 0.0;
    cb_apply_anim_transform(cb);
    if (cb->server) schedule_all_outputs(cb->server);
}

bool clipboard_menu_is_animating(const aurade_clipboard_menu_t *cb) {
    return cb && cb->anim_mode != CB_ANIM_NONE;
}

void clipboard_menu_tick(aurade_clipboard_menu_t *cb, double dt) {
    if (!cb || cb->anim_mode == CB_ANIM_NONE) return;

    if (cb->anim_mode == CB_ANIM_OPEN) {
        bool active = spring_simulation_step(&cb->anim_spring, dt);
        double p = cb->anim_spring.current_pos;
        double p_clamp = p < 0.0 ? 0.0 : (p > 1.0 ? 1.0 : p);
        cb->anim_scale = 0.78 + 0.22 * p;
        if (cb->anim_scale < 0.1) cb->anim_scale = 0.1;
        cb->anim_opacity = p_clamp * 1.8;
        if (cb->anim_opacity > 1.0) cb->anim_opacity = 1.0;
        cb->anim_y_offset = (1.0 - p) * 16.0;

        if (!active) {
            cb->anim_mode = CB_ANIM_NONE;
            cb->anim_scale = 1.0;
            cb->anim_opacity = 1.0;
            cb->anim_y_offset = 0.0;
        }
        cb_apply_anim_transform(cb);
        return;
    }

    if (cb->anim_mode == CB_ANIM_CLOSE) {
        cb->anim_elapsed += dt;
        double p = cb->anim_elapsed / (cb->anim_duration > 0.01 ? cb->anim_duration : 0.20);
        if (p >= 1.0) {
            cb->anim_mode = CB_ANIM_NONE;
            cb->anim_scale = 1.0;
            cb->anim_opacity = 1.0;
            cb->anim_y_offset = 0.0;
            if (cb->scene_buffer) {
                wlr_scene_node_set_enabled(&cb->scene_buffer->node, false);
                wlr_scene_buffer_set_opacity(cb->scene_buffer, 1.0f);
            }
            if (cb->blur_node) {
                wlr_scene_node_set_enabled(&cb->blur_node->node, false);
            }
            return;
        }
        double ease = 1.0 - pow(1.0 - p, 2.4);
        cb->anim_scale = 1.0 - 0.24 * ease;
        if (cb->anim_scale < 0.1) cb->anim_scale = 0.1;
        cb->anim_opacity = 1.0 - pow(p, 1.35);
        if (cb->anim_opacity < 0.0) cb->anim_opacity = 0.0;
        cb->anim_y_offset = 14.0 * ease;
        cb_apply_anim_transform(cb);
    }
}

void clipboard_menu_toggle(aurade_clipboard_menu_t *cb) {
    if (!cb) return;
    if (cb->open) clipboard_menu_close(cb);
    else clipboard_menu_open(cb);
}

bool clipboard_menu_contains(const aurade_clipboard_menu_t *cb, double lx, double ly) {
    if (!cb || !cb->open) return false;
    return lx >= cb->panel_x && lx <= cb->panel_x + cb->panel_w &&
           ly >= cb->panel_y && ly <= cb->panel_y + cb->panel_h;
}

void clipboard_menu_set_drag_hover(aurade_clipboard_menu_t *cb, bool hovered) {
    if (!cb || !cb->open || cb->drag_hover == hovered) return;
    cb->drag_hover = hovered;
    cb_render(cb);
    if (cb->server) schedule_all_outputs(cb->server);
}

static void cb_hit_test(const aurade_clipboard_menu_t *cb, double lx, double ly,
                        int *out_item, int *out_tab, bool *out_delete, bool *out_clear, bool *out_close) {
    *out_item = -1;
    *out_tab = -1;
    *out_delete = false;
    *out_clear = false;
    *out_close = false;
    if (!cb || !cb->open) return;

    double rx = lx - (double)cb->panel_x;
    double ry = ly - (double)cb->panel_y;
    if (rx < 0 || ry < 0 || rx > cb->panel_w || ry > cb->panel_h) return;

    int cur_cnt = cb_cur_count_const(cb);
    double hy = CB_HEADER_H * 0.5;
    double close_x = cb->panel_w - 38.0;
    if (rx >= close_x && rx <= close_x + 24.0 && ry >= hy - 12.0 && ry <= hy + 12.0) {
        *out_close = true;
        return;
    }
    if (cur_cnt > 0) {
        double clr_x = close_x - 54.0 - 8.0;
        if (rx >= clr_x && rx <= clr_x + 54.0 && ry >= hy - 12.0 && ry <= hy + 12.0) {
            *out_clear = true;
            return;
        }
    }

    // Tabs hit-test
    double tab_x = CB_LIST_PAD_X;
    double tab_y = CB_HEADER_H;
    double tab_w = cb->panel_w - CB_LIST_PAD_X * 2;
    double tab_h = CB_TABS_H - 4;
    if (rx >= tab_x && rx <= tab_x + tab_w && ry >= tab_y && ry <= tab_y + tab_h) {
        *out_tab = (rx < tab_x + tab_w * 0.5) ? 0 : 1;
        return;
    }

    double vh = cb_list_viewport_h(cb);
    double cur_scroll = (cb->active_tab == 1) ? cb->shared_scroll_y : cb->scroll_y;
    const cb_item_t *cur_arr = cb_cur_items_const(cb);
    if (rx >= CB_LIST_PAD_X && rx <= cb->panel_w - CB_LIST_PAD_X &&
        ry >= CB_LIST_TOP && ry <= CB_LIST_TOP + vh) {
        double list_x = rx - CB_LIST_PAD_X;
        double list_y = (ry - CB_LIST_TOP) + cur_scroll;
        for (int i = 0; i < cur_cnt; i++) {
            const cb_item_t *it = &cur_arr[i];
            if (list_x >= it->rx && list_x <= it->rx + it->rw &&
                list_y >= it->ry && list_y <= it->ry + it->rh) {
                *out_item = i;
                double dx = it->rx + it->rw - 20.0;
                double dy = it->ry + 4.0;
                if (list_x >= dx && list_x <= dx + 16.0 &&
                    list_y >= dy && list_y <= dy + 16.0) {
                    *out_delete = true;
                }
                return;
            }
        }
    }
}

void clipboard_menu_handle_motion(aurade_clipboard_menu_t *cb, double lx, double ly) {
    if (!cb || !cb->open) return;

    if (cb->panel_dragging) {
        int sw = cb->screen_width > 0 ? cb->screen_width : 1920;
        int sh = cb->screen_height > 0 ? cb->screen_height : 1080;
        int nx = (int)lround(lx - cb->panel_drag_off_x);
        int ny = (int)lround(ly - cb->panel_drag_off_y);
        int max_x = sw - cb->panel_w - 8;
        int max_y = sh - cb->panel_h - 8;
        if (max_x < 8) max_x = 8;
        if (max_y < TOPBAR_HEIGHT + 6) max_y = TOPBAR_HEIGHT + 6;
        if (nx < 8) nx = 8;
        if (nx > max_x) nx = max_x;
        if (ny < TOPBAR_HEIGHT + 6) ny = TOPBAR_HEIGHT + 6;
        if (ny > max_y) ny = max_y;
        if (nx != cb->panel_x || ny != cb->panel_y) {
            cb->panel_x = nx;
            cb->panel_y = ny;
            cb_apply_anim_transform(cb);
            if (cb->server) schedule_all_outputs(cb->server);
        }
        return;
    }

    if (cb->drag_pending || cb->dragging) {
        if (cb->drag_pending && hypot(lx - cb->drag_start_x, ly - cb->drag_start_y) >= 6.0) {
            cb->drag_pending = false;
            cb->dragging = true;
            cb->copied_idx = -1;
            cb_render_drag_sprite(cb);
            cb_render(cb);
            if (cb->server) schedule_all_outputs(cb->server);
        }
        if (cb->dragging && cb->drag_scene) {
            wlr_scene_node_set_position(&cb->drag_scene->node,
                                        (int)(lx - CB_DRAG_SPRITE_W * 0.5),
                                        (int)(ly - CB_DRAG_SPRITE_H * 0.5));
            if (cb->server) schedule_all_outputs(cb->server);
        }
        return;
    }

    int item = -1, tab = -1;
    bool del = false, clr = false, cls = false;
    cb_hit_test(cb, lx, ly, &item, &tab, &del, &clr, &cls);
    if (item != cb->hover_item || tab != cb->hover_tab || del != cb->hover_delete ||
        clr != cb->hover_clear || cls != cb->hover_close) {
        cb->hover_item = item;
        cb->hover_tab = tab;
        cb->hover_delete = del;
        cb->hover_clear = clr;
        cb->hover_close = cls;
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
    }
}

void clipboard_menu_update_dnd(aurade_clipboard_menu_t *cb, double lx, double ly,
                               struct wlr_surface *surface, double sx, double sy,
                               uint32_t time_msec) {
    int cur_cnt = cb_cur_count_const(cb);
    if (!cb || !cb->dragging || !cb->server || !cb->server->seat) return;
    if (cb->drag_idx < 0 || cb->drag_idx >= cur_cnt) return;

    // Don't offer DnD back onto our own panel
    if (clipboard_menu_contains(cb, lx, ly)) {
        cb_dnd_leave(cb);
        return;
    }

    if (surface != cb->dnd_surface) {
        cb_dnd_leave(cb);
        if (surface && surface->resource) {
            struct wl_client *client = wl_resource_get_client(surface->resource);
            struct wlr_seat_client *sc = wlr_seat_client_for_wl_client(cb->server->seat, client);
            if (sc && !wl_list_empty(&sc->data_devices)) {
                struct wl_resource *dd_res = wl_resource_from_link(sc->data_devices.next);
                uint32_t ver = (uint32_t)wl_resource_get_version(dd_res);
                struct wl_resource *offer = wl_resource_create(client, &wl_data_offer_interface, ver, 0);
                if (offer) {
                    const cb_item_t *it = &cb_cur_items_const(cb)[cb->drag_idx];
                    cb_dnd_offer_data_t *od = calloc(1, sizeof(*od));
                    if (od) {
                        od->kind = it->kind;
                        od->text = strdup(it->text ? it->text : "");
                        if (it->kind == CB_ITEM_FILES && it->path_count > 0) {
                            od->uri_list = cb_build_uri_list(it->paths, it->path_count, false);
                            od->gnome_files = cb_build_uri_list(it->paths, it->path_count, true);
                            if (it->is_image && it->image_mime[0] && it->paths[0]) {
                                od->image_path = strdup(it->paths[0]);
                                snprintf(od->image_mime, sizeof(od->image_mime), "%s", it->image_mime);
                            }
                        }
                        wl_resource_set_implementation(offer, &cb_offer_impl, od, cb_offer_res_destroy);

                        wl_data_device_send_data_offer(dd_res, offer);
                        if (it->kind == CB_ITEM_FILES) {
                            if (od->image_path && od->image_mime[0]) {
                                wl_data_offer_send_offer(offer, od->image_mime);
                            }
                            wl_data_offer_send_offer(offer, "text/uri-list");
                            wl_data_offer_send_offer(offer, "x-special/gnome-copied-files");
                            wl_data_offer_send_offer(offer, "text/plain;charset=utf-8");
                            wl_data_offer_send_offer(offer, "text/plain");
                        } else {
                            wl_data_offer_send_offer(offer, "text/plain;charset=utf-8");
                            wl_data_offer_send_offer(offer, "text/plain");
                            wl_data_offer_send_offer(offer, "UTF8_STRING");
                            wl_data_offer_send_offer(offer, "STRING");
                        }
                        if (ver >= WL_DATA_OFFER_SOURCE_ACTIONS_SINCE_VERSION) {
                            wl_data_offer_send_source_actions(offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                            wl_data_offer_send_action(offer, WL_DATA_DEVICE_MANAGER_DND_ACTION_COPY);
                        }
                        uint32_t serial = wl_display_next_serial(cb->server->wl_display);
                        wl_data_device_send_enter(dd_res, serial, surface->resource,
                                                  wl_fixed_from_double(sx), wl_fixed_from_double(sy), offer);
                        cb->dnd_surface = surface;
                        cb->dnd_dd_res = dd_res;
                        cb->dnd_offer = offer;
                    } else {
                        wl_resource_destroy(offer);
                    }
                }
            }
        }
    } else if (surface && cb->dnd_dd_res) {
        wl_data_device_send_motion(cb->dnd_dd_res, time_msec,
                                   wl_fixed_from_double(sx), wl_fixed_from_double(sy));
    }
}

void clipboard_menu_handle_press(aurade_clipboard_menu_t *cb, double lx, double ly) {
    if (!cb || !cb->open) return;
    int item = -1, tab = -1;
    bool del = false, clr = false, cls = false;
    cb_hit_test(cb, lx, ly, &item, &tab, &del, &clr, &cls);

    if (cls) {
        clipboard_menu_close(cb);
        return;
    }
    if (clr) {
        cb_clear_all(cb);
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
        return;
    }
    if (tab >= 0 && tab <= 1) {
        if (cb->active_tab != tab) {
            cb->active_tab = tab;
            if (tab == 1) cb->shared_unread = false;
            cb->copied_idx = -1;
            cb->hover_item = -1;
            cb_render(cb);
            if (cb->server) schedule_all_outputs(cb->server);
        }
        return;
    }

    double ry = ly - (double)cb->panel_y;
    if (ry >= 0.0 && ry <= (double)CB_HEADER_H) {
        cb->panel_dragging = true;
        cb->custom_pos = true;
        cb->panel_drag_off_x = lx - (double)cb->panel_x;
        cb->panel_drag_off_y = ly - (double)cb->panel_y;
        cb->kb_focused = true;
        return;
    }
    int cur_cnt = cb_cur_count_const(cb);
    if (item >= 0 && item < cur_cnt) {
        if (del) {
            cb_remove_item(cb, item);
            cb->hover_item = -1;
            cb->hover_delete = false;
            cb_render(cb);
            if (cb->server) schedule_all_outputs(cb->server);
            return;
        }
        // Start pending drag (short click copies without closing; drag drops into any window!)
        cb->drag_pending = true;
        cb->dragging = false;
        cb->drag_idx = item;
        cb->drag_start_x = lx;
        cb->drag_start_y = ly;
        *cb_cur_selected(cb) = item;
        cb->kb_focused = true;
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
    }
}

void clipboard_menu_handle_release(aurade_clipboard_menu_t *cb, double lx, double ly,
                                   struct wlr_surface *surface, double sx, double sy) {
    if (!cb) return;
    if (cb->panel_dragging) {
        cb->panel_dragging = false;
        return;
    }
    if (!cb->drag_pending && !cb->dragging) return;

    int idx = cb->drag_idx;
    bool was_dragging = cb->dragging;
    int cur_cnt = cb_cur_count_const(cb);
    const cb_item_t *cur_arr = cb_cur_items_const(cb);

    if (was_dragging && idx >= 0 && idx < cur_cnt && !clipboard_menu_contains(cb, lx, ly)) {
        if (surface) {
            if (surface != cb->dnd_surface) {
                clipboard_menu_update_dnd(cb, lx, ly, surface, sx, sy, (uint32_t)cb_now_ms());
            }
            if (cb->dnd_dd_res) {
                wl_data_device_send_drop(cb->dnd_dd_res);
                wl_data_device_send_leave(cb->dnd_dd_res);
                cb->dnd_surface = NULL;
                cb->dnd_dd_res = NULL;
                cb->dnd_offer = NULL;
            }
        } else if (cur_arr[idx].kind == CB_ITEM_FILES && cur_arr[idx].path_count > 0) {
            // Dropped file(s) onto empty desktop -> copy to ~/Desktop
            const char *home = getenv("HOME");
            if (home && home[0]) {
                for (int k = 0; k < cur_arr[idx].path_count; k++) {
                    const char *src_path = cur_arr[idx].paths[k];
                    const char *base = strrchr(src_path, '/');
                    if (base && base[1]) {
                        char dst_path[1024];
                        snprintf(dst_path, sizeof(dst_path), "%s/Desktop/%s", home, base + 1);
                        const char *argv[] = { "cp", "-rn", "--", src_path, dst_path, NULL };
                        app_launch_argv(argv);
                    }
                }
            }
        }
    } else if (!was_dragging && idx >= 0 && idx < cur_cnt) {
        // Short click without drag: copy to clipboard and keep menu open!
        cb_copy_item_to_clipboard(cb, idx);
        cb->copied_idx = idx;
    }

    cb_dnd_leave(cb);
    if (cb->drag_scene) wlr_scene_node_set_enabled(&cb->drag_scene->node, false);
    cb->dragging = false;
    cb->drag_pending = false;
    cb->drag_idx = -1;

    if (cb->open) {
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
    }
}

void clipboard_menu_handle_scroll(aurade_clipboard_menu_t *cb, double delta) {
    if (!cb || !cb->open || cb_cur_count_const(cb) <= 0) return;
    double *sy = cb_cur_scroll(cb);
    double prev = *sy;
    *sy += delta * 2.5;
    cb_clamp_scroll(cb);
    if (fabs(*sy - prev) > 0.25) {
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
    }
}

bool clipboard_menu_handle_key(aurade_clipboard_menu_t *cb, xkb_keysym_t sym, bool pressed) {
    if (!cb || !cb->open || !cb->kb_focused) return false;
    if (!pressed) {
        return (sym == XKB_KEY_Escape || sym == XKB_KEY_Tab ||
                sym == XKB_KEY_Up || sym == XKB_KEY_Down ||
                sym == XKB_KEY_Left || sym == XKB_KEY_Right ||
                sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter ||
                sym == XKB_KEY_Delete || sym == XKB_KEY_BackSpace);
    }

    if (sym == XKB_KEY_Escape) {
        clipboard_menu_close(cb);
        return true;
    }
    if (sym == XKB_KEY_Tab) {
        cb->active_tab = (cb->active_tab == 0) ? 1 : 0;
        if (cb->active_tab == 1) cb->shared_unread = false;
        cb->copied_idx = -1;
        cb->hover_item = -1;
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
        return true;
    }
    int cur_cnt = cb_cur_count_const(cb);
    int *sel = cb_cur_selected(cb);
    if (sym == XKB_KEY_Left && cur_cnt > 0) {
        *sel = (*sel - 1 + cur_cnt) % cur_cnt;
        cb_ensure_selected_visible(cb);
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
        return true;
    }
    if (sym == XKB_KEY_Right && cur_cnt > 0) {
        *sel = (*sel + 1) % cur_cnt;
        cb_ensure_selected_visible(cb);
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
        return true;
    }
    if (sym == XKB_KEY_Up && cur_cnt > 0) {
        int step = cur_cnt >= CB_GRID_COLS ? CB_GRID_COLS : 1;
        *sel = (*sel - step + cur_cnt) % cur_cnt;
        cb_ensure_selected_visible(cb);
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
        return true;
    }
    if (sym == XKB_KEY_Down && cur_cnt > 0) {
        int step = cur_cnt >= CB_GRID_COLS ? CB_GRID_COLS : 1;
        *sel = (*sel + step) % cur_cnt;
        cb_ensure_selected_visible(cb);
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
        return true;
    }
    if ((sym == XKB_KEY_Return || sym == XKB_KEY_KP_Enter) &&
        *sel >= 0 && *sel < cur_cnt) {
        cb_copy_item_to_clipboard(cb, *sel);
        cb->copied_idx = *sel;
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
        return true;
    }
    if ((sym == XKB_KEY_Delete || sym == XKB_KEY_BackSpace) &&
        *sel >= 0 && *sel < cur_cnt) {
        cb_remove_item(cb, *sel);
        cb_render(cb);
        if (cb->server) schedule_all_outputs(cb->server);
        return true;
    }
    return false;
}
