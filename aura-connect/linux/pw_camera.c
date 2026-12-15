/*
 * Native PipeWire Virtual Camera Source ("Aura Connect Camera")
 * Exposes phone Continuity Camera directly to GNOME Camera (Snapshot),
 * Firefox, Chrome, OBS, Discord, and any PipeWire video consumer.
 */

#include "pw_camera.h"

#include <pipewire/pipewire.h>
#include <spa/param/video/format-utils.h>
#include <spa/param/props.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    struct pw_thread_loop *loop;
    struct pw_stream *stream;
    struct spa_hook stream_listener;
    struct spa_source *timer;

    bool initialized;
    volatile bool streaming;

    /* Negotiated PipeWire output format */
    struct spa_video_info_raw format;
    int neg_w;
    int neg_h;
    int neg_bpp;
    int neg_stride;
    uint64_t out_seq;

    /* Latest RGB24 frame staged from Aura Connect H.264 decoder */
    pthread_mutex_t frame_lock;
    unsigned char *rgb_buf;
    size_t rgb_cap;
    int rgb_w;
    int rgb_h;
    int rotation_deg;
    uint64_t frame_seq;
} pw_cam_t;

static pw_cam_t g_pw;

static int format_bpp(enum spa_video_format fmt) {
    switch (fmt) {
        case SPA_VIDEO_FORMAT_RGB:
        case SPA_VIDEO_FORMAT_BGR:
            return 3;
        case SPA_VIDEO_FORMAT_RGBA:
        case SPA_VIDEO_FORMAT_RGBx:
        case SPA_VIDEO_FORMAT_BGRA:
        case SPA_VIDEO_FORMAT_BGRx:
            return 4;
        default:
            return 3;
    }
}

static void fill_output_buffer(unsigned char *dst, int dw, int dh, int stride, enum spa_video_format fmt) {
    pthread_mutex_lock(&g_pw.frame_lock);
    const unsigned char *src = g_pw.rgb_buf;
    int sw = g_pw.rgb_w;
    int sh = g_pw.rgb_h;
    int rot = g_pw.rotation_deg;

    if (!src || sw <= 0 || sh <= 0) {
        pthread_mutex_unlock(&g_pw.frame_lock);
        int bpp = format_bpp(fmt);
        for (int y = 0; y < dh; y++) {
            unsigned char *row = dst + (size_t)y * (size_t)stride;
            for (int x = 0; x < dw; x++) {
                if (bpp == 3) {
                    row[x * 3 + 0] = 0x16;
                    row[x * 3 + 1] = 0x18;
                    row[x * 3 + 2] = 0x22;
                } else {
                    row[x * 4 + 0] = 0x22;
                    row[x * 4 + 1] = 0x18;
                    row[x * 4 + 2] = 0x16;
                    row[x * 4 + 3] = 0xFF;
                }
            }
        }
        return;
    }

    if (rot == 0 && fmt == SPA_VIDEO_FORMAT_RGB && sw == dw && sh == dh && stride == dw * 3) {
        memcpy(dst, src, (size_t)dw * (size_t)dh * 3);
        pthread_mutex_unlock(&g_pw.frame_lock);
        return;
    }

    int bpp = format_bpp(fmt);
    bool swap_rb = (fmt == SPA_VIDEO_FORMAT_BGR || fmt == SPA_VIDEO_FORMAT_BGRA || fmt == SPA_VIDEO_FORMAT_BGRx);

    if (rot == 90 || rot == 270) {
        /* Rotated portrait image centered inside landscape 1280x720 with dark pillarbox */
        int rw = sh;
        int rh = sw;
        int fit_h = dh;
        int fit_w = (rw * fit_h) / rh;
        if (fit_w > dw) {
            fit_w = dw;
            fit_h = (rh * fit_w) / rw;
        }
        int off_x = (dw - fit_w) / 2;
        int off_y = (dh - fit_h) / 2;
        memset(dst, 0x10, (size_t)dh * (size_t)stride);
        for (int y = 0; y < fit_h; y++) {
            int ry = (y * rh) / fit_h;
            unsigned char *drow = dst + (size_t)(y + off_y) * (size_t)stride;
            for (int x = 0; x < fit_w; x++) {
                int rx = (x * rw) / fit_w;
                int sx = (rot == 90) ? ry : (sw - 1 - ry);
                int sy = (rot == 90) ? (sh - 1 - rx) : rx;
                const unsigned char *sp = src + ((size_t)sy * (size_t)sw + (size_t)sx) * 3;
                int dx = x + off_x;
                if (bpp == 3) {
                    drow[dx * 3 + 0] = swap_rb ? sp[2] : sp[0];
                    drow[dx * 3 + 1] = sp[1];
                    drow[dx * 3 + 2] = swap_rb ? sp[0] : sp[2];
                } else {
                    drow[dx * 4 + 0] = swap_rb ? sp[2] : sp[0];
                    drow[dx * 4 + 1] = sp[1];
                    drow[dx * 4 + 2] = swap_rb ? sp[0] : sp[2];
                    drow[dx * 4 + 3] = 0xFF;
                }
            }
        }
        pthread_mutex_unlock(&g_pw.frame_lock);
        return;
    }

    for (int y = 0; y < dh; y++) {
        int sy = (rot == 180) ? (sh - 1 - (y * sh) / dh) : ((y * sh) / dh);
        const unsigned char *srow = src + (size_t)sy * (size_t)sw * 3;
        unsigned char *drow = dst + (size_t)y * (size_t)stride;
        if (rot == 0 && sw == dw) {
            if (!swap_rb && bpp == 3) {
                memcpy(drow, srow, (size_t)dw * 3);
            } else if (swap_rb && bpp == 4) {
                for (int x = 0; x < dw; x++) {
                    drow[x * 4 + 0] = srow[x * 3 + 2];
                    drow[x * 4 + 1] = srow[x * 3 + 1];
                    drow[x * 4 + 2] = srow[x * 3 + 0];
                    drow[x * 4 + 3] = 0xFF;
                }
            } else if (!swap_rb && bpp == 4) {
                for (int x = 0; x < dw; x++) {
                    drow[x * 4 + 0] = srow[x * 3 + 0];
                    drow[x * 4 + 1] = srow[x * 3 + 1];
                    drow[x * 4 + 2] = srow[x * 3 + 2];
                    drow[x * 4 + 3] = 0xFF;
                }
            } else {
                for (int x = 0; x < dw; x++) {
                    drow[x * 3 + 0] = srow[x * 3 + 2];
                    drow[x * 3 + 1] = srow[x * 3 + 1];
                    drow[x * 3 + 2] = srow[x * 3 + 0];
                }
            }
        } else {
            for (int x = 0; x < dw; x++) {
                int sx = (rot == 180) ? (sw - 1 - (x * sw) / dw) : ((x * sw) / dw);
                unsigned char r = srow[sx * 3 + 0];
                unsigned char g = srow[sx * 3 + 1];
                unsigned char b = srow[sx * 3 + 2];
                if (bpp == 3) {
                    drow[x * 3 + 0] = swap_rb ? b : r;
                    drow[x * 3 + 1] = g;
                    drow[x * 3 + 2] = swap_rb ? r : b;
                } else {
                    drow[x * 4 + 0] = swap_rb ? b : r;
                    drow[x * 4 + 1] = g;
                    drow[x * 4 + 2] = swap_rb ? r : b;
                    drow[x * 4 + 3] = 0xFF;
                }
            }
        }
    }
    pthread_mutex_unlock(&g_pw.frame_lock);
}

static void on_process(void *userdata) {
    (void)userdata;
    if (!g_pw.stream || !g_pw.streaming || g_pw.neg_w <= 0 || g_pw.neg_h <= 0) return;

    struct pw_buffer *b = pw_stream_dequeue_buffer(g_pw.stream);
    if (!b) return;

    struct spa_buffer *buf = b->buffer;
    unsigned char *dst = buf->datas[0].data;
    uint32_t need_sz = (uint32_t)(g_pw.neg_stride * g_pw.neg_h);
    if (dst && buf->datas[0].maxsize >= need_sz) {
        fill_output_buffer(dst, g_pw.neg_w, g_pw.neg_h, g_pw.neg_stride, g_pw.format.format);
        struct spa_meta_header *h = spa_buffer_find_meta_data(buf, SPA_META_Header, sizeof(*h));
        if (h) {
            h->flags = 0;
            h->offset = 0;
            h->seq = g_pw.out_seq++;
            h->pts = pw_stream_get_nsec(g_pw.stream);
            h->dts_offset = 0;
        }
        buf->datas[0].chunk->offset = 0;
        buf->datas[0].chunk->stride = g_pw.neg_stride;
        buf->datas[0].chunk->size = need_sz;
        buf->datas[0].chunk->flags = SPA_CHUNK_FLAG_NONE;
    } else {
        buf->datas[0].chunk->size = 0;
    }
    pw_stream_queue_buffer(g_pw.stream, b);
}

static void on_timer(void *userdata, uint64_t expirations) {
    (void)userdata;
    (void)expirations;
    if (g_pw.stream && g_pw.streaming) {
        pw_stream_trigger_process(g_pw.stream);
    }
}

static void on_state_changed(void *userdata, enum pw_stream_state old,
                             enum pw_stream_state state, const char *error) {
    (void)userdata;
    (void)old;
    (void)error;
    g_pw.streaming = (state == PW_STREAM_STATE_STREAMING);
    if (g_pw.timer && g_pw.loop) {
        struct timespec val = { 0, g_pw.streaming ? 50000000L : 0L }; /* 20 Hz */
        struct timespec itv = { 0, g_pw.streaming ? 50000000L : 0L };
        pw_loop_update_timer(pw_thread_loop_get_loop(g_pw.loop), g_pw.timer, &val, &itv, false);
    }
}

static void on_param_changed(void *userdata, uint32_t id, const struct spa_pod *param) {
    (void)userdata;
    if (!param || id != SPA_PARAM_Format) return;

    if (spa_format_video_raw_parse(param, &g_pw.format) < 0) return;
    g_pw.neg_w = (int)g_pw.format.size.width;
    g_pw.neg_h = (int)g_pw.format.size.height;
    g_pw.neg_bpp = format_bpp(g_pw.format.format);
    g_pw.neg_stride = (g_pw.neg_w * g_pw.neg_bpp + 3) & ~3;

    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[2];
    params[0] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers,
        SPA_PARAM_BUFFERS_buffers, SPA_POD_CHOICE_RANGE_Int(4, 2, 8),
        SPA_PARAM_BUFFERS_blocks,  SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size,    SPA_POD_Int(g_pw.neg_stride * g_pw.neg_h),
        SPA_PARAM_BUFFERS_stride,  SPA_POD_Int(g_pw.neg_stride),
        SPA_PARAM_BUFFERS_dataType, SPA_POD_CHOICE_FLAGS_Int(1 << SPA_DATA_MemFd));
    params[1] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta,
        SPA_PARAM_META_type, SPA_POD_Id(SPA_META_Header),
        SPA_PARAM_META_size, SPA_POD_Int(sizeof(struct spa_meta_header)));

    pw_stream_update_params(g_pw.stream, params, 2);
}

static const struct pw_stream_events g_stream_events = {
    PW_VERSION_STREAM_EVENTS,
    .state_changed = on_state_changed,
    .param_changed = on_param_changed,
    .process = on_process,
};

bool pw_camera_init(void) {
    if (g_pw.initialized) return true;
    memset(&g_pw, 0, sizeof(g_pw));
    pthread_mutex_init(&g_pw.frame_lock, NULL);

    pw_init(NULL, NULL);

    g_pw.loop = pw_thread_loop_new("aura-pw-cam", NULL);
    if (!g_pw.loop) return false;

    pw_thread_loop_lock(g_pw.loop);

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video",
        PW_KEY_MEDIA_CATEGORY, "Source",
        PW_KEY_MEDIA_ROLE, "Camera",
        PW_KEY_MEDIA_CLASS, "Video/Source",
        PW_KEY_NODE_NAME, "aura_connect_camera",
        PW_KEY_NODE_DESCRIPTION, "Aura Connect Camera",
        PW_KEY_NODE_NICK, "Aura Connect Camera",
        NULL);

    g_pw.stream = pw_stream_new_simple(
        pw_thread_loop_get_loop(g_pw.loop),
        "Aura Connect Camera",
        props,
        &g_stream_events,
        NULL);

    if (!g_pw.stream) {
        pw_thread_loop_unlock(g_pw.loop);
        pw_thread_loop_destroy(g_pw.loop);
        g_pw.loop = NULL;
        return false;
    }

    g_pw.timer = pw_loop_add_timer(pw_thread_loop_get_loop(g_pw.loop), on_timer, NULL);

    uint8_t buffer[1024];
    struct spa_pod_builder b = SPA_POD_BUILDER_INIT(buffer, sizeof(buffer));
    const struct spa_pod *params[1];
    params[0] = spa_pod_builder_add_object(&b,
        SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat,
        SPA_FORMAT_mediaType, SPA_POD_Id(SPA_MEDIA_TYPE_video),
        SPA_FORMAT_mediaSubtype, SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw),
        SPA_FORMAT_VIDEO_format, SPA_POD_CHOICE_ENUM_Id(5,
            SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_BGRx,
            SPA_VIDEO_FORMAT_RGBA,
            SPA_VIDEO_FORMAT_BGRA,
            SPA_VIDEO_FORMAT_RGB),
        SPA_FORMAT_VIDEO_size, SPA_POD_Rectangle(&SPA_RECTANGLE(1280, 720)),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(
            &SPA_FRACTION(20, 1),
            &SPA_FRACTION(10, 1),
            &SPA_FRACTION(30, 1)));

    int res = pw_stream_connect(g_pw.stream,
        PW_DIRECTION_OUTPUT,
        PW_ID_ANY,
        PW_STREAM_FLAG_DRIVER | PW_STREAM_FLAG_MAP_BUFFERS,
        params, 1);

    pw_thread_loop_unlock(g_pw.loop);

    if (res < 0) {
        fprintf(stderr, "[AuraConnect] PipeWire camera connect failed (%d)\n", res);
        pw_camera_shutdown();
        return false;
    }

    if (pw_thread_loop_start(g_pw.loop) < 0) {
        pw_camera_shutdown();
        return false;
    }

    g_pw.initialized = true;
    printf("[AuraConnect] PipeWire virtual camera 'Aura Connect Camera' ready.\n");
    fflush(stdout);
    return true;
}

void pw_camera_push_rgb(const unsigned char *rgb, int width, int height) {
    if (!g_pw.initialized || !rgb || width <= 0 || height <= 0) return;

    size_t need = (size_t)width * (size_t)height * 3;
    pthread_mutex_lock(&g_pw.frame_lock);
    if (g_pw.rgb_cap < need) {
        unsigned char *nb = realloc(g_pw.rgb_buf, need);
        if (nb) {
            g_pw.rgb_buf = nb;
            g_pw.rgb_cap = need;
        }
    }
    if (g_pw.rgb_buf && g_pw.rgb_cap >= need) {
        memcpy(g_pw.rgb_buf, rgb, need);
        g_pw.rgb_w = width;
        g_pw.rgb_h = height;
        g_pw.frame_seq++;
    }
    pthread_mutex_unlock(&g_pw.frame_lock);

    if (g_pw.streaming && g_pw.loop && g_pw.stream) {
        pw_thread_loop_lock(g_pw.loop);
        if (g_pw.streaming && g_pw.stream) {
            pw_stream_trigger_process(g_pw.stream);
        }
        pw_thread_loop_unlock(g_pw.loop);
    }
}

void pw_camera_set_rotation(int degrees) {
    int r = ((degrees % 360) + 360) % 360;
    if (r != 0 && r != 90 && r != 180 && r != 270) r = 0;
    pthread_mutex_lock(&g_pw.frame_lock);
    g_pw.rotation_deg = r;
    pthread_mutex_unlock(&g_pw.frame_lock);
}

void pw_camera_shutdown(void) {
    if (g_pw.loop) {
        pw_thread_loop_stop(g_pw.loop);
        if (g_pw.stream) {
            pw_stream_destroy(g_pw.stream);
            g_pw.stream = NULL;
        }
        pw_thread_loop_destroy(g_pw.loop);
        g_pw.loop = NULL;
    }
    pthread_mutex_lock(&g_pw.frame_lock);
    free(g_pw.rgb_buf);
    g_pw.rgb_buf = NULL;
    g_pw.rgb_cap = 0;
    pthread_mutex_unlock(&g_pw.frame_lock);
    g_pw.initialized = false;
    g_pw.streaming = false;
}
