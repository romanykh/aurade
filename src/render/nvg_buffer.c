#include "nvg_buffer.h"

#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <scenefx/render/fx_renderer/fx_renderer.h>
#include <gdk-pixbuf/gdk-pixbuf.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pixman.h>

#define NANOVG_GLES2_IMPLEMENTATION
#include "nanovg_gl.h"

static struct wlr_renderer *g_wlr_renderer = NULL;
static NVGcontext *g_nvg = NULL;
static int g_font_regular = -1;
static int g_font_bold = -1;
static double g_glass_light = 1.0;
static bool g_icon_tint_enabled = false;
static float g_icon_tint_r = 0.0f;
static float g_icon_tint_g = 0.48f;
static float g_icon_tint_b = 1.0f;
static uint32_t g_icon_tint_rgb = 0x007AFFu;

void nvg_set_glass_light(double intensity) {
    if (intensity < 0.0) intensity = 0.0;
    if (intensity > 2.0) intensity = 2.0;
    g_glass_light = intensity;
}

double nvg_get_glass_light(void) {
    return g_glass_light;
}

void nvg_set_icon_tint(bool enabled, float r, float g, float b) {
    if (r < 0.0f) r = 0.0f; else if (r > 1.0f) r = 1.0f;
    if (g < 0.0f) g = 0.0f; else if (g > 1.0f) g = 1.0f;
    if (b < 0.0f) b = 0.0f; else if (b > 1.0f) b = 1.0f;
    g_icon_tint_enabled = enabled;
    g_icon_tint_r = r;
    g_icon_tint_g = g;
    g_icon_tint_b = b;
    uint32_t ri = (uint32_t)lroundf(r * 255.0f) & 0xFFu;
    uint32_t gi = (uint32_t)lroundf(g * 255.0f) & 0xFFu;
    uint32_t bi = (uint32_t)lroundf(b * 255.0f) & 0xFFu;
    g_icon_tint_rgb = (ri << 16) | (gi << 8) | bi;
}

bool nvg_get_icon_tint(float *r, float *g, float *b) {
    if (r) *r = g_icon_tint_r;
    if (g) *g = g_icon_tint_g;
    if (b) *b = g_icon_tint_b;
    return g_icon_tint_enabled;
}

void nvg_get_accent_color(float *r, float *g, float *b) {
    if (r) *r = g_icon_tint_r;
    if (g) *g = g_icon_tint_g;
    if (b) *b = g_icon_tint_b;
}

// ---------------------------------------------------------------------------
// aura_image_t -> NanoVG GPU texture cache (256 slots)
// ---------------------------------------------------------------------------

#define NVG_IMG_CACHE_SIZE 256

typedef struct {
    bool valid;
    aura_image_t *img;
    int w;
    int h;
    bool tinted;
    uint32_t tint_rgb;
    int nvg_id;
    uint64_t last_used;
} nvg_img_entry_t;

static nvg_img_entry_t g_img_cache[NVG_IMG_CACHE_SIZE];
static uint64_t g_img_clock = 0;

static void load_system_fonts(NVGcontext *vg) {
    static const char *regular_paths[] = {
        "/usr/share/fonts/TTF/OpenSans-Regular.ttf",
        "/usr/share/fonts/noto/NotoSans-Regular.ttf",
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans.ttf",
        "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Regular.ttf",
        "/usr/share/fonts/gnu-free/FreeSans.otf",
        NULL
    };
    static const char *bold_paths[] = {
        "/usr/share/fonts/TTF/OpenSans-SemiBold.ttf",
        "/usr/share/fonts/noto/NotoSans-Medium.ttf",
        "/usr/share/fonts/noto/NotoSans-Bold.ttf",
        "/usr/share/fonts/TTF/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/dejavu/DejaVuSans-Bold.ttf",
        "/usr/share/fonts/TTF/OpenSans-Bold.ttf",
        "/usr/share/fonts/liberation/LiberationSans-Bold.ttf",
        "/usr/share/fonts/gnu-free/FreeSansBold.otf",
        NULL
    };
    static const char *fallback_paths[] = {
        "/usr/share/fonts/TTF/DejaVuSans.ttf",
        "/usr/share/fonts/Adwaita/AdwaitaSans-Regular.ttf",
        "/usr/share/fonts/gnu-free/FreeSans.otf",
        "/usr/share/fonts/noto/NotoSansSymbols2-Regular.ttf",
        "/usr/share/fonts/noto/NotoSansSymbols-Regular.ttf",
        "/usr/share/fonts/noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/google-noto-cjk/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/noto-cjk/NotoSansCJKjp-Regular.otf",
        "/usr/share/fonts/TTF/NotoSansCJK-Regular.ttc",
        "/usr/share/fonts/wenquanyi/wqy-zenhei/wqy-zenhei.ttc",
        NULL
    };

    for (int i = 0; regular_paths[i]; i++) {
        if (access(regular_paths[i], R_OK) == 0) {
            g_font_regular = nvgCreateFont(vg, "sans", regular_paths[i]);
            if (g_font_regular >= 0) {
                fprintf(stderr, "[AuraDE NanoVG] Loaded regular font: %s\n", regular_paths[i]);
                break;
            }
        }
    }
    for (int i = 0; bold_paths[i]; i++) {
        if (access(bold_paths[i], R_OK) == 0) {
            g_font_bold = nvgCreateFont(vg, "sans-bold", bold_paths[i]);
            if (g_font_bold >= 0) {
                fprintf(stderr, "[AuraDE NanoVG] Loaded bold font: %s\n", bold_paths[i]);
                break;
            }
        }
    }
    if (g_font_regular < 0) {
        FILE *fp = popen("fc-match sans-serif -f '%{file}' 2>/dev/null", "r");
        if (fp) {
            char p[512] = {0};
            if (fgets(p, sizeof(p), fp)) {
                p[strcspn(p, "\r\n")] = '\0';
                if (p[0] && access(p, R_OK) == 0) {
                    g_font_regular = nvgCreateFont(vg, "sans", p);
                    if (g_font_regular >= 0) {
                        fprintf(stderr, "[AuraDE NanoVG] Loaded regular font (fc-match): %s\n", p);
                    }
                }
            }
            pclose(fp);
        }
    }
    if (g_font_bold < 0) {
        FILE *fp = popen("fc-match \"sans-serif:bold\" -f '%{file}' 2>/dev/null", "r");
        if (fp) {
            char p[512] = {0};
            if (fgets(p, sizeof(p), fp)) {
                p[strcspn(p, "\r\n")] = '\0';
                if (p[0] && access(p, R_OK) == 0) {
                    g_font_bold = nvgCreateFont(vg, "sans-bold", p);
                    if (g_font_bold >= 0) {
                        fprintf(stderr, "[AuraDE NanoVG] Loaded bold font (fc-match): %s\n", p);
                    }
                }
            }
            pclose(fp);
        }
    }
    if (g_font_bold < 0) g_font_bold = g_font_regular;

    int fb_idx = 0;
    bool cjk_loaded = false;
    for (int i = 0; fallback_paths[i]; i++) {
        if (access(fallback_paths[i], R_OK) == 0) {
            bool is_cjk = (strstr(fallback_paths[i], "CJK") != NULL ||
                           strstr(fallback_paths[i], "wqy") != NULL);
            if (is_cjk && cjk_loaded) continue;
            char fb_name[32];
            snprintf(fb_name, sizeof(fb_name), "fallback-%d", fb_idx++);
            int fb = nvgCreateFont(vg, fb_name, fallback_paths[i]);
            if (fb >= 0) {
                if (g_font_regular >= 0) nvgAddFallbackFontId(vg, g_font_regular, fb);
                if (g_font_bold >= 0 && g_font_bold != g_font_regular) {
                    nvgAddFallbackFontId(vg, g_font_bold, fb);
                }
                if (is_cjk) {
                    cjk_loaded = true;
                    fprintf(stderr, "[AuraDE NanoVG] Loaded CJK fallback font: %s\n", fallback_paths[i]);
                }
            }
        }
    }

    if (!cjk_loaded) {
        FILE *fp = popen("fc-match :lang=ja -f '%{file}' 2>/dev/null", "r");
        if (fp) {
            char cjk_path[512] = {0};
            if (fgets(cjk_path, sizeof(cjk_path), fp)) {
                cjk_path[strcspn(cjk_path, "\r\n")] = '\0';
                if (cjk_path[0] && access(cjk_path, R_OK) == 0) {
                    int fb = nvgCreateFont(vg, "fallback-cjk", cjk_path);
                    if (fb >= 0) {
                        if (g_font_regular >= 0) nvgAddFallbackFontId(vg, g_font_regular, fb);
                        if (g_font_bold >= 0 && g_font_bold != g_font_regular) {
                            nvgAddFallbackFontId(vg, g_font_bold, fb);
                        }
                        fprintf(stderr, "[AuraDE NanoVG] Loaded CJK fallback font (fc-match): %s\n", cjk_path);
                    }
                }
            }
            pclose(fp);
        }
    }
}

bool nvg_renderer_init(struct wlr_renderer *renderer) {
    if (!renderer) return false;
    if (g_nvg) return true;

    g_wlr_renderer = renderer;
    if (!fx_renderer_make_current(renderer)) {
        fprintf(stderr, "[AuraDE NanoVG] Failed to make EGL context current\n");
        g_wlr_renderer = NULL;
        return false;
    }

    g_nvg = nvgCreateGLES2(NVG_ANTIALIAS | NVG_STENCIL_STROKES);
    if (!g_nvg) {
        fprintf(stderr, "[AuraDE NanoVG] nvgCreateGLES2 failed\n");
        fx_renderer_unset_current(renderer);
        g_wlr_renderer = NULL;
        return false;
    }

    load_system_fonts(g_nvg);
    memset(g_img_cache, 0, sizeof(g_img_cache));

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glUseProgram(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    fx_renderer_unset_current(renderer);

    fprintf(stderr, "[AuraDE NanoVG] GPU renderer initialized (GLES2)\n");
    return true;
}

void nvg_renderer_fini(void) {
    if (!g_nvg || !g_wlr_renderer) return;
    if (fx_renderer_make_current(g_wlr_renderer)) {
        for (int i = 0; i < NVG_IMG_CACHE_SIZE; i++) {
            if (g_img_cache[i].valid && g_img_cache[i].nvg_id > 0) {
                nvgDeleteImage(g_nvg, g_img_cache[i].nvg_id);
            }
            g_img_cache[i].valid = false;
        }
        nvgDeleteGLES2(g_nvg);
        fx_renderer_unset_current(g_wlr_renderer);
    }
    g_nvg = NULL;
    g_wlr_renderer = NULL;
    g_font_regular = -1;
    g_font_bold = -1;
}

bool nvg_renderer_available(void) {
    return g_nvg != NULL && g_wlr_renderer != NULL;
}

NVGcontext *nvg_get_context(void) {
    return g_nvg;
}

// ---------------------------------------------------------------------------
// Offscreen FBO management
// ---------------------------------------------------------------------------

static float g_ui_scale = 1.0f;

void nvg_set_ui_scale(float scale) {
    if (scale < 0.5f) scale = 0.5f;
    if (scale > 3.0f) scale = 3.0f;
    g_ui_scale = scale;
}

float nvg_get_ui_scale(void) {
    return g_ui_scale;
}

static void nvg_fbo_allocate(nvg_buffer_t *buf, int width, int height) {
    if (width < 1) width = 1;
    if (height < 1) height = 1;

    float sc = g_ui_scale >= 0.5f ? g_ui_scale : 1.0f;
    int pw = (int)roundf((float)width * sc);
    int ph = (int)roundf((float)height * sc);
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;

    if (!g_wlr_renderer || !fx_renderer_make_current(g_wlr_renderer)) return;

    if (buf->fbo == 0) glGenFramebuffers(1, &buf->fbo);
    if (buf->tex == 0) glGenTextures(1, &buf->tex);
    if (buf->rbo_stencil == 0) glGenRenderbuffers(1, &buf->rbo_stencil);

    glBindTexture(GL_TEXTURE_2D, buf->tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, pw, ph, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindTexture(GL_TEXTURE_2D, 0);

    glBindRenderbuffer(GL_RENDERBUFFER, buf->rbo_stencil);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_STENCIL_INDEX8, pw, ph);
    glBindRenderbuffer(GL_RENDERBUFFER, 0);

    glBindFramebuffer(GL_FRAMEBUFFER, buf->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, buf->tex, 0);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_STENCIL_ATTACHMENT, GL_RENDERBUFFER, buf->rbo_stencil);

    GLenum status = glCheckFramebufferStatus(GL_FRAMEBUFFER);
    if (status != GL_FRAMEBUFFER_COMPLETE) {
        fprintf(stderr, "[AuraDE NanoVG] FBO incomplete (%dx%d): 0x%x\n", pw, ph, status);
    } else {
        glViewport(0, 0, pw, ph);
        glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
        glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    fx_renderer_unset_current(g_wlr_renderer);

    buf->width = width;
    buf->height = height;
    buf->phys_width = pw;
    buf->phys_height = ph;
    buf->scale = sc;
}

nvg_buffer_t *nvg_buffer_create(int width, int height) {
    nvg_buffer_t *buf = calloc(1, sizeof(*buf));
    if (!buf) return NULL;
    nvg_fbo_allocate(buf, width, height);
    return buf;
}

void nvg_buffer_resize(nvg_buffer_t *buf, int width, int height) {
    if (!buf) return;
    if (width < 1) width = 1;
    if (height < 1) height = 1;
    if (buf->width == width && buf->height == height && buf->fbo != 0 &&
        fabsf(buf->scale - g_ui_scale) < 0.001f) return;
    nvg_fbo_allocate(buf, width, height);
}

void nvg_buffer_destroy(nvg_buffer_t *buf) {
    if (!buf) return;
    if (g_wlr_renderer && fx_renderer_make_current(g_wlr_renderer)) {
        if (buf->fbo) glDeleteFramebuffers(1, &buf->fbo);
        if (buf->tex) glDeleteTextures(1, &buf->tex);
        if (buf->rbo_stencil) glDeleteRenderbuffers(1, &buf->rbo_stencil);
        fx_renderer_unset_current(g_wlr_renderer);
    }
    free(buf);
}

NVGcontext *nvg_buffer_begin(nvg_buffer_t *buf) {
    if (!buf || !g_nvg || !g_wlr_renderer || buf->fbo == 0) return NULL;
    if (fabsf(buf->scale - g_ui_scale) > 0.001f) {
        nvg_fbo_allocate(buf, buf->width, buf->height);
    }
    if (!fx_renderer_make_current(g_wlr_renderer)) return NULL;

    glBindFramebuffer(GL_FRAMEBUFFER, buf->fbo);
    glViewport(0, 0, buf->phys_width, buf->phys_height);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glStencilMask(0xff);
    glClearColor(0.0f, 0.0f, 0.0f, 0.0f);
    glClearStencil(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);

    nvgBeginFrame(g_nvg, (float)buf->width, (float)buf->height, buf->scale);
    return g_nvg;
}

static void nvg_buffer_finish_gl(void) {
    nvgEndFrame(g_nvg);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glUseProgram(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DEPTH_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    fx_renderer_unset_current(g_wlr_renderer);
}

static void nvg_apply_scene_dest_size(nvg_buffer_t *buf, struct wlr_scene_buffer *scene_buf) {
    if (!buf || !scene_buf) return;
    if (buf->phys_width == buf->width && buf->phys_height == buf->height) return;
    /* Do not clobber a custom animated dest_size (e.g. Control Center open/close scale) */
    if (scene_buf->dst_width == 0 ||
        (scene_buf->dst_width == buf->last_dest_w && scene_buf->dst_height == buf->last_dest_h)) {
        wlr_scene_buffer_set_dest_size(scene_buf, buf->width, buf->height);
        buf->last_dest_w = buf->width;
        buf->last_dest_h = buf->height;
    }
}

void nvg_buffer_end(nvg_buffer_t *buf, struct wlr_scene_buffer *scene_buf) {
    if (!buf || !g_nvg || !g_wlr_renderer) return;
    nvg_buffer_finish_gl();
    if (scene_buf) {
        wlr_scene_buffer_set_transform(scene_buf, WL_OUTPUT_TRANSFORM_FLIPPED_180);
        wlr_scene_buffer_set_gl_texture(scene_buf, g_wlr_renderer,
                                        buf->tex, buf->phys_width, buf->phys_height, NULL);
        nvg_apply_scene_dest_size(buf, scene_buf);
    }
}

void nvg_buffer_bind_scene(nvg_buffer_t *buf, struct wlr_scene_buffer *scene_buf) {
    if (!buf || !scene_buf || !g_wlr_renderer || buf->tex == 0) return;
    wlr_scene_buffer_set_transform(scene_buf, WL_OUTPUT_TRANSFORM_FLIPPED_180);
    wlr_scene_buffer_set_gl_texture(scene_buf, g_wlr_renderer,
                                    buf->tex, buf->phys_width, buf->phys_height, NULL);
    nvg_apply_scene_dest_size(buf, scene_buf);
}

void nvg_buffer_end_damage(nvg_buffer_t *buf, struct wlr_scene_buffer *scene_buf,
                           int x, int y, int w, int h) {
    if (!buf || !g_nvg || !g_wlr_renderer) return;
    nvg_buffer_finish_gl();
    if (!scene_buf) return;

    wlr_scene_buffer_set_transform(scene_buf, WL_OUTPUT_TRANSFORM_FLIPPED_180);
    if (w <= 0 || h <= 0) {
        wlr_scene_buffer_set_gl_texture(scene_buf, g_wlr_renderer,
                                        buf->tex, buf->phys_width, buf->phys_height, NULL);
        nvg_apply_scene_dest_size(buf, scene_buf);
        return;
    }
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > buf->width) w = buf->width - x;
    if (y + h > buf->height) h = buf->height - y;
    if (w <= 0 || h <= 0) return;

    // Scale logical damage rect to physical FBO texture coordinates (vertically flipped)
    float sc = buf->scale >= 0.5f ? buf->scale : 1.0f;
    int px = (int)floorf((float)x * sc);
    int py_top = (int)floorf((float)y * sc);
    int pw = (int)ceilf((float)w * sc) + 2;
    int ph = (int)ceilf((float)h * sc) + 2;
    if (px < 0) px = 0;
    if (py_top < 0) py_top = 0;
    if (px + pw > buf->phys_width) pw = buf->phys_width - px;
    if (py_top + ph > buf->phys_height) ph = buf->phys_height - py_top;
    int fy = buf->phys_height - (py_top + ph);
    if (fy < 0) fy = 0;
    pixman_region32_t damage;
    pixman_region32_init_rect(&damage, px, fy, pw, ph);
    wlr_scene_buffer_set_gl_texture(scene_buf, g_wlr_renderer,
                                    buf->tex, buf->phys_width, buf->phys_height, &damage);
    nvg_apply_scene_dest_size(buf, scene_buf);
    pixman_region32_fini(&damage);
}

// ---------------------------------------------------------------------------
// aura_image_t lifecycle & GdkPixbuf loader (PNG/JPG/WebP/SVG -> RGBA8888)
// ---------------------------------------------------------------------------

aura_image_t *aura_image_create(int width, int height) {
    if (width <= 0 || height <= 0) return NULL;
    aura_image_t *img = calloc(1, sizeof(*img));
    if (!img) return NULL;
    img->rgba = calloc((size_t)width * (size_t)height, 4);
    if (!img->rgba) {
        free(img);
        return NULL;
    }
    img->width = width;
    img->height = height;
    img->refcount = 1;
    return img;
}

aura_image_t *aura_image_ref(aura_image_t *img) {
    if (!img) return NULL;
    img->refcount++;
    return img;
}

void aura_image_unref(aura_image_t *img) {
    if (!img) return;
    if (--img->refcount > 0) return;
    nvg_image_invalidate_aura(img);
    free(img->rgba);
    free(img);
}

aura_image_t *aura_image_from_file(const char *path, int target_w, int target_h) {
    if (!path || !*path || access(path, R_OK) != 0) return NULL;
    GError *err = NULL;
    GdkPixbuf *pb = NULL;
    if (target_w > 0 && target_h > 0) {
        pb = gdk_pixbuf_new_from_file_at_scale(path, target_w, target_h, TRUE, &err);
    } else {
        pb = gdk_pixbuf_new_from_file(path, &err);
    }
    if (err) {
        g_error_free(err);
    }
    if (!pb) return NULL;

    int w = gdk_pixbuf_get_width(pb);
    int h = gdk_pixbuf_get_height(pb);
    int ch = gdk_pixbuf_get_n_channels(pb);
    int rowstride = gdk_pixbuf_get_rowstride(pb);
    const guchar *pixels = gdk_pixbuf_get_pixels(pb);

    if (w <= 0 || h <= 0 || !pixels || (ch != 3 && ch != 4)) {
        g_object_unref(pb);
        return NULL;
    }

    aura_image_t *img = aura_image_create(w, h);
    if (!img) {
        g_object_unref(pb);
        return NULL;
    }

    for (int y = 0; y < h; y++) {
        const guchar *src = pixels + (size_t)y * (size_t)rowstride;
        uint8_t *dst = img->rgba + (size_t)y * (size_t)w * 4;
        if (ch == 4) {
            memcpy(dst, src, (size_t)w * 4);
        } else {
            for (int x = 0; x < w; x++) {
                dst[0] = src[0];
                dst[1] = src[1];
                dst[2] = src[2];
                dst[3] = 255;
                src += 3;
                dst += 4;
            }
        }
    }

    g_object_unref(pb);
    return img;
}

// ---------------------------------------------------------------------------
// aura_image_t -> NanoVG GPU image texture cache (direct RGBA8888, zero swizzle)
// ---------------------------------------------------------------------------

static int nvg_image_from_aura_internal(NVGcontext *vg, aura_image_t *img, bool tinted) {
    if (!vg || !img || !img->rgba || img->width <= 0 || img->height <= 0) return 0;

    uint32_t trgb = tinted ? g_icon_tint_rgb : 0u;
    uint64_t clk = ++g_img_clock;
    int victim = 0;
    uint64_t oldest = UINT64_MAX;
    for (int i = 0; i < NVG_IMG_CACHE_SIZE; i++) {
        nvg_img_entry_t *e = &g_img_cache[i];
        if (e->valid && e->img == img && e->w == img->width && e->h == img->height &&
            e->tinted == tinted && (!tinted || e->tint_rgb == trgb)) {
            e->last_used = clk;
            return e->nvg_id;
        }
        if (!e->valid) {
            victim = i;
            oldest = 0;
        } else if (e->last_used < oldest) {
            oldest = e->last_used;
            victim = i;
        }
    }

    int img_id = 0;
    if (!tinted) {
        img_id = nvgCreateImageRGBA(vg, img->width, img->height, 0, img->rgba);
    } else {
        size_t px_count = (size_t)img->width * (size_t)img->height;
        uint8_t *tmp = malloc(px_count * 4);
        if (!tmp) return 0;

        float ar = g_icon_tint_r;
        float ag = g_icon_tint_g;
        float ab = g_icon_tint_b;
        const uint8_t *src = img->rgba;
        uint8_t *dst = tmp;

        for (size_t i = 0; i < px_count; i++) {
            uint8_t a = src[3];
            if (a == 0) {
                dst[0] = 0; dst[1] = 0; dst[2] = 0; dst[3] = 0;
            } else {
                float r = src[0] * (1.0f / 255.0f);
                float g = src[1] * (1.0f / 255.0f);
                float b = src[2] * (1.0f / 255.0f);
                float lum = 0.2126f * r + 0.7152f * g + 0.0722f * b;
                float l = powf(lum, 0.88f);
                float or_, og_, ob_;
                if (l <= 0.65f) {
                    float t = l * (1.0f / 0.65f);
                    float k = 0.16f + 0.89f * t;
                    or_ = ar * k;
                    og_ = ag * k;
                    ob_ = ab * k;
                } else {
                    float t = (l - 0.65f) * (1.0f / 0.35f);
                    float k = 1.05f - 0.63f * t;
                    float lift = 0.58f * t;
                    or_ = ar * k + lift;
                    og_ = ag * k + lift;
                    ob_ = ab * k + lift;
                }
                if (or_ > 1.0f) or_ = 1.0f; else if (or_ < 0.0f) or_ = 0.0f;
                if (og_ > 1.0f) og_ = 1.0f; else if (og_ < 0.0f) og_ = 0.0f;
                if (ob_ > 1.0f) ob_ = 1.0f; else if (ob_ < 0.0f) ob_ = 0.0f;
                dst[0] = (uint8_t)lroundf(or_ * 255.0f);
                dst[1] = (uint8_t)lroundf(og_ * 255.0f);
                dst[2] = (uint8_t)lroundf(ob_ * 255.0f);
                dst[3] = a;
            }
            src += 4;
            dst += 4;
        }
        img_id = nvgCreateImageRGBA(vg, img->width, img->height, 0, tmp);
        free(tmp);
    }
    if (img_id <= 0) return 0;

    nvg_img_entry_t *e = &g_img_cache[victim];
    if (e->valid && e->nvg_id > 0) {
        nvgDeleteImage(vg, e->nvg_id);
    }
    e->valid = true;
    e->img = img;
    e->w = img->width;
    e->h = img->height;
    e->tinted = tinted;
    e->tint_rgb = trgb;
    e->nvg_id = img_id;
    e->last_used = clk;
    return img_id;
}

int nvg_image_from_aura(NVGcontext *vg, aura_image_t *img) {
    return nvg_image_from_aura_internal(vg, img, false);
}

int nvg_icon_image_from_aura(NVGcontext *vg, aura_image_t *img) {
    return nvg_image_from_aura_internal(vg, img, g_icon_tint_enabled);
}

void nvg_image_invalidate_aura(aura_image_t *img) {
    if (!img || !g_nvg || !g_wlr_renderer) return;
    bool made_current = false;
    for (int i = 0; i < NVG_IMG_CACHE_SIZE; i++) {
        if (g_img_cache[i].valid && g_img_cache[i].img == img) {
            if (!made_current) {
                if (!fx_renderer_make_current(g_wlr_renderer)) return;
                made_current = true;
            }
            if (g_img_cache[i].nvg_id > 0) {
                nvgDeleteImage(g_nvg, g_img_cache[i].nvg_id);
            }
            g_img_cache[i].valid = false;
            g_img_cache[i].img = NULL;
            g_img_cache[i].nvg_id = 0;
        }
    }
    if (made_current) {
        fx_renderer_unset_current(g_wlr_renderer);
    }
}

// ---------------------------------------------------------------------------
// AuraDE GPU visual primitives
// ---------------------------------------------------------------------------

void nvg_draw_drop_shadow(NVGcontext *vg, float x, float y, float w, float h,
                          float r, float blur_size, float max_alpha) {
    if (!vg || blur_size <= 0.0f || max_alpha <= 0.0f || w <= 0.0f || h <= 0.0f) return;
    float spread = blur_size;
    NVGpaint shadow = nvgBoxGradient(vg, x + 1.0f, y + spread * 0.35f, w, h,
                                     r + spread * 0.35f, spread * 1.4f,
                                     nvgRGBAf(0.0f, 0.0f, 0.0f, max_alpha * 0.72f),
                                     nvgRGBAf(0.0f, 0.0f, 0.0f, 0.0f));
    nvgBeginPath(vg);
    nvgRect(vg, x - spread * 1.2f, y - spread * 0.9f,
            w + spread * 2.4f, h + spread * 2.4f);
    nvgFillPaint(vg, shadow);
    nvgFill(vg);
}

void nvg_draw_refractive_glass_rim(NVGcontext *vg, float x, float y, float w, float h,
                                   float r, float edge_a) {
    if (!vg) return;
    edge_a *= (float)nvg_get_glass_light();
    if (w <= 4.0f || h <= 4.0f || edge_a <= 0.005f) return;
    if (r > w * 0.5f) r = w * 0.5f;
    if (r > h * 0.5f) r = h * 0.5f;

    nvgSave(vg);

    // 1. Soft inner refractive lens cushion (inset strokes)
    NVGpaint inner_cushion = nvgLinearGradient(vg, x, y, x + w, y + h,
                                               nvgRGBAf(1.0f, 1.0f, 1.0f, 0.24f * edge_a),
                                               nvgRGBAf(1.0f, 1.0f, 1.0f, 0.05f * edge_a));
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 1.5f, y + 1.5f, w - 3.0f, h - 3.0f, r > 1.5f ? r - 1.5f : r);
    nvgStrokePaint(vg, inner_cushion);
    nvgStrokeWidth(vg, 3.0f);
    nvgStroke(vg);

    NVGpaint inner_bright = nvgLinearGradient(vg, x, y, x + w, y + h,
                                              nvgRGBAf(1.0f, 1.0f, 1.0f, 0.34f * edge_a),
                                              nvgRGBAf(1.0f, 1.0f, 1.0f, 0.06f * edge_a));
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.75f, y + 0.75f, w - 1.5f, h - 1.5f, r > 0.75f ? r - 0.75f : r);
    nvgStrokePaint(vg, inner_bright);
    nvgStrokeWidth(vg, 1.5f);
    nvgStroke(vg);

    // 2. Crisp 45-degree dual directional specular rim highlights (top-left + bottom-right bounce)
    NVGpaint outer_tl = nvgLinearGradient(vg, x, y, x + w * 0.65f, y + h * 0.65f,
                                          nvgRGBAf(1.0f, 1.0f, 1.0f, 0.72f * edge_a),
                                          nvgRGBAf(1.0f, 1.0f, 1.0f, 0.04f * edge_a));
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, r > 0.5f ? r - 0.5f : r);
    nvgStrokePaint(vg, outer_tl);
    nvgStrokeWidth(vg, 1.25f);
    nvgStroke(vg);

    NVGpaint outer_br = nvgLinearGradient(vg, x + w, y + h, x + w * 0.35f, y + h * 0.35f,
                                          nvgRGBAf(1.0f, 1.0f, 1.0f, 0.50f * edge_a),
                                          nvgRGBAf(1.0f, 1.0f, 1.0f, 0.02f * edge_a));
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.5f, y + 0.5f, w - 1.0f, h - 1.0f, r > 0.5f ? r - 0.5f : r);
    nvgStrokePaint(vg, outer_br);
    nvgStrokeWidth(vg, 1.1f);
    nvgStroke(vg);

    // 3. Top specular crest
    if (w > 2.0f * r) {
        NVGpaint crest = nvgLinearGradient(vg, x + r, y, x + w - r, y,
                                           nvgRGBAf(1.0f, 1.0f, 1.0f, 0.18f * edge_a),
                                           nvgRGBAf(1.0f, 1.0f, 1.0f, 0.52f * edge_a));
        nvgBeginPath(vg);
        nvgMoveTo(vg, x + r, y + 0.5f);
        nvgLineTo(vg, x + w - r, y + 0.5f);
        nvgStrokePaint(vg, crest);
        nvgStrokeWidth(vg, 1.2f);
        nvgStroke(vg);
    }

    // 4. Bottom grounding hairline
    if (w > 2.0f * r && h > 8.0f && edge_a > 0.10f) {
        nvgBeginPath(vg);
        nvgMoveTo(vg, x + r, y + h - 0.5f);
        nvgLineTo(vg, x + w - r, y + h - 0.5f);
        nvgStrokeColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, 0.25f * edge_a));
        nvgStrokeWidth(vg, 1.0f);
        nvgStroke(vg);
    }

    nvgRestore(vg);
}

static void nvg_setup_font(NVGcontext *vg, float size, bool bold) {
    int fid = (bold && g_font_bold >= 0) ? g_font_bold : g_font_regular;
    if (fid >= 0) nvgFontFaceId(vg, fid);
    nvgFontSize(vg, size * 1.04f);
    nvgFontBlur(vg, 0.0f);
}

float nvg_text_width(NVGcontext *vg, const char *text, float size, bool bold) {
    if (!vg || !text || !*text) return 0.0f;
    nvg_setup_font(vg, size, bold);
    return nvgTextBounds(vg, 0.0f, 0.0f, text, NULL, NULL);
}

void nvg_draw_text(NVGcontext *vg, const char *text, float size, bool bold,
                   float r, float g, float b, float a,
                   float x, float y, bool center_x, bool center_y) {
    if (!vg || !text || !*text || a <= 0.0f) return;
    nvg_setup_font(vg, size, bold);
    int align = (center_x ? NVG_ALIGN_CENTER : NVG_ALIGN_LEFT) |
                (center_y ? NVG_ALIGN_MIDDLE : NVG_ALIGN_TOP);
    nvgTextAlign(vg, align);
    nvgFillColor(vg, nvgRGBAf(r, g, b, a));
    nvgText(vg, floorf(x + 0.5f), floorf(y + 0.5f), text, NULL);
}

void nvg_draw_text_shadowed(NVGcontext *vg, const char *text, float size, bool bold,
                            float r, float g, float b, float a, float shadow_a,
                            float x, float y, bool center_x, bool center_y) {
    if (!vg || !text || !*text) return;
    nvg_setup_font(vg, size, bold);
    int align = (center_x ? NVG_ALIGN_CENTER : NVG_ALIGN_LEFT) |
                (center_y ? NVG_ALIGN_MIDDLE : NVG_ALIGN_TOP);
    nvgTextAlign(vg, align);
    float rx = floorf(x + 0.5f);
    float ry = floorf(y + 0.5f);
    if (shadow_a > 0.0f) {
        nvgFillColor(vg, nvgRGBAf(0.0f, 0.0f, 0.0f, shadow_a));
        nvgText(vg, rx, ry + 1.0f, text, NULL);
    }
    if (a > 0.0f) {
        nvgFillColor(vg, nvgRGBAf(r, g, b, a));
        nvgText(vg, rx, ry, text, NULL);
    }
}

void nvg_draw_text_clamped(NVGcontext *vg, const char *text, float size, bool bold,
                           float r, float g, float b, float a,
                           float x, float y, float max_w) {
    if (!vg || !text || !*text || a <= 0.0f || max_w <= 1.0f) return;
    nvg_setup_font(vg, size, bold);
    nvgTextAlign(vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
    nvgFillColor(vg, nvgRGBAf(r, g, b, a));

    float full_w = nvgTextBounds(vg, 0.0f, 0.0f, text, NULL, NULL);
    if (full_w <= max_w) {
        nvgText(vg, floorf(x + 0.5f), floorf(y + 0.5f), text, NULL);
        return;
    }

    float ell_w = nvgTextBounds(vg, 0.0f, 0.0f, "…", NULL, NULL);
    float avail = max_w - ell_w;
    if (avail <= 0.0f) {
        nvgText(vg, floorf(x + 0.5f), floorf(y + 0.5f), "…", NULL);
        return;
    }

    NVGglyphPosition glyphs[128];
    int nglyphs = nvgTextGlyphPositions(vg, 0.0f, 0.0f, text, NULL, glyphs, 128);
    const char *cut = text;
    for (int i = 0; i < nglyphs; i++) {
        if (glyphs[i].maxx > avail) break;
        cut = glyphs[i].str;
        // Advance past this UTF-8 codepoint
        const unsigned char *p = (const unsigned char *)cut;
        if (*p) {
            p++;
            while ((*p & 0xC0) == 0x80) p++;
            cut = (const char *)p;
        }
    }

    char buf[256];
    size_t len = (size_t)(cut - text);
    if (len > sizeof(buf) - 5) len = sizeof(buf) - 5;
    memcpy(buf, text, len);
    memcpy(buf + len, "…", 4); // UTF-8 ellipsis + NUL
    nvgText(vg, floorf(x + 0.5f), floorf(y + 0.5f), buf, NULL);
}

void nvg_draw_glass_panel(NVGcontext *vg, float x, float y, float w, float h, float r,
                          float r_bg, float g_bg, float b_bg, float a_bg) {
    if (!vg || w <= 0.0f || h <= 0.0f) return;
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x, y, w, h, r);
    nvgFillColor(vg, nvgRGBAf(r_bg, g_bg, b_bg, a_bg));
    nvgFill(vg);
    nvgStrokeColor(vg, nvgRGBAf(1.0f, 1.0f, 1.0f, 0.16f * a_bg));
    nvgStrokeWidth(vg, 1.0f);
    nvgStroke(vg);
}

// ---------------------------------------------------------------------------
// Shared GPU vector UI icons
// ---------------------------------------------------------------------------

void nvg_draw_wifi_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float s = size * 0.5f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgLineCap(vg, NVG_ROUND);
    nvgStrokeWidth(vg, size * 0.115f);
    float base_y = cy + s * 0.52f;
    float a0 = (float)(-M_PI * 0.76);
    float a1 = (float)(-M_PI * 0.24);
    for (int i = 0; i < 3; i++) {
        float rad = s * (0.48f + i * 0.42f);
        nvgBeginPath(vg);
        nvgArc(vg, cx, base_y, rad, a0, a1, NVG_CW);
        nvgStroke(vg);
    }
    nvgBeginPath(vg);
    nvgCircle(vg, cx, base_y - s * 0.08f, size * 0.085f);
    nvgFill(vg);
    nvgRestore(vg);
}

void nvg_draw_bluetooth_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float s = size * 0.42f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, size * 0.105f);
    nvgLineCap(vg, NVG_ROUND);
    nvgLineJoin(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - s * 0.55f, cy - s * 0.42f);
    nvgLineTo(vg, cx + s * 0.58f, cy + s * 0.42f);
    nvgLineTo(vg, cx, cy + s * 0.95f);
    nvgLineTo(vg, cx, cy - s * 0.95f);
    nvgLineTo(vg, cx + s * 0.58f, cy - s * 0.42f);
    nvgLineTo(vg, cx - s * 0.55f, cy + s * 0.42f);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_hotspot_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float s = size * 0.22f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, size * 0.11f);
    nvgBeginPath(vg);
    nvgCircle(vg, cx - s * 0.75f, cy, s * 1.15f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgCircle(vg, cx + s * 0.75f, cy, s * 1.15f);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_sun_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float r = size * 0.22f;
    nvgSave(vg);
    nvgFillColor(vg, col);
    nvgStrokeColor(vg, col);
    nvgLineCap(vg, NVG_ROUND);
    nvgStrokeWidth(vg, size * 0.095f);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, r);
    nvgFill(vg);
    for (int i = 0; i < 8; i++) {
        float ang = (float)i * (float)(M_PI / 4.0);
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx + cosf(ang) * (size * 0.34f), cy + sinf(ang) * (size * 0.34f));
        nvgLineTo(vg, cx + cosf(ang) * (size * 0.48f), cy + sinf(ang) * (size * 0.48f));
        nvgStroke(vg);
    }
    nvgRestore(vg);
}

void nvg_draw_speaker_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float s = size * 0.5f;
    nvgSave(vg);
    nvgFillColor(vg, col);
    nvgStrokeColor(vg, col);
    nvgLineCap(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - s * 0.78f, cy - s * 0.28f);
    nvgLineTo(vg, cx - s * 0.40f, cy - s * 0.28f);
    nvgLineTo(vg, cx + s * 0.08f, cy - s * 0.68f);
    nvgLineTo(vg, cx + s * 0.08f, cy + s * 0.68f);
    nvgLineTo(vg, cx - s * 0.40f, cy + s * 0.28f);
    nvgLineTo(vg, cx - s * 0.78f, cy + s * 0.28f);
    nvgClosePath(vg);
    nvgFill(vg);

    nvgStrokeWidth(vg, size * 0.095f);
    nvgBeginPath(vg);
    nvgArc(vg, cx + s * 0.14f, cy, s * 0.40f, -0.72f, 0.72f, NVG_CW);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgArc(vg, cx + s * 0.14f, cy, s * 0.72f, -0.76f, 0.76f, NVG_CW);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_moon_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    /* Crisp single-path crescent moon using two intersecting arcs (no NVG_HOLE artifacts) */
    float r = size * 0.42f;
    float ox = cx + r * 0.38f;
    float oy = cy - r * 0.24f;
    float r2 = r * 0.78f;
    float dx = ox - cx, dy = oy - cy;
    float d = sqrtf(dx * dx + dy * dy);
    float base_a = atan2f(dy, dx);
    float cos_a1 = (r * r + d * d - r2 * r2) / (2.0f * r * d);
    float cos_a2 = (r2 * r2 + d * d - r * r) / (2.0f * r2 * d);
    if (cos_a1 < -1.0f) cos_a1 = -1.0f; if (cos_a1 > 1.0f) cos_a1 = 1.0f;
    if (cos_a2 < -1.0f) cos_a2 = -1.0f; if (cos_a2 > 1.0f) cos_a2 = 1.0f;
    float a1 = acosf(cos_a1);
    float a2 = acosf(cos_a2);
    float opp_a = base_a + (float)M_PI;

    nvgSave(vg);
    nvgFillColor(vg, col);
    nvgBeginPath(vg);
    nvgArc(vg, cx, cy, r, base_a + a1, base_a - a1 + (float)(2.0 * M_PI), NVG_CW);
    nvgArc(vg, ox, oy, r2, opp_a + a2, opp_a - a2, NVG_CCW);
    nvgClosePath(vg);
    nvgFill(vg);
    nvgRestore(vg);
}

void nvg_draw_half_circle_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float r = size * 0.40f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgStrokeWidth(vg, size * 0.10f);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, r);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgArc(vg, cx, cy, r, (float)(-M_PI * 0.5), (float)(M_PI * 0.5), NVG_CW);
    nvgClosePath(vg);
    nvgFill(vg);
    nvgRestore(vg);
}

void nvg_draw_gear_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float r = size * 0.24f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, size * 0.11f);
    nvgLineCap(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy, r);
    nvgStroke(vg);
    for (int i = 0; i < 8; i++) {
        float ang = (float)i * (float)(M_PI / 4.0);
        nvgBeginPath(vg);
        nvgMoveTo(vg, cx + cosf(ang) * (size * 0.28f), cy + sinf(ang) * (size * 0.28f));
        nvgLineTo(vg, cx + cosf(ang) * (size * 0.44f), cy + sinf(ang) * (size * 0.44f));
        nvgStroke(vg);
    }
    nvgRestore(vg);
}

void nvg_draw_sliders_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float half = size * 0.42f;
    float y0 = cy - size * 0.20f;
    float y1 = cy + size * 0.20f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgStrokeWidth(vg, size * 0.10f);
    nvgLineCap(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - half, y0);
    nvgLineTo(vg, cx + half, y0);
    nvgMoveTo(vg, cx - half, y1);
    nvgLineTo(vg, cx + half, y1);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgCircle(vg, cx - half * 0.35f, y0, size * 0.13f);
    nvgCircle(vg, cx + half * 0.35f, y1, size * 0.13f);
    nvgFill(vg);
    nvgRestore(vg);
}

void nvg_draw_music_note_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float s = size * 0.42f;
    nvgSave(vg);
    nvgFillColor(vg, col);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, size * 0.11f);
    nvgLineCap(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgCircle(vg, cx - s * 0.55f, cy + s * 0.52f, size * 0.14f);
    nvgCircle(vg, cx + s * 0.55f, cy + s * 0.34f, size * 0.14f);
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - s * 0.36f, cy + s * 0.48f);
    nvgLineTo(vg, cx - s * 0.36f, cy - s * 0.52f);
    nvgLineTo(vg, cx + s * 0.74f, cy - s * 0.72f);
    nvgLineTo(vg, cx + s * 0.74f, cy + s * 0.30f);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_user_profile_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgStrokeWidth(vg, size * 0.10f);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy - size * 0.16f, size * 0.17f);
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgArc(vg, cx, cy + size * 0.46f, size * 0.34f, (float)(M_PI * 1.15), (float)(M_PI * 1.85), NVG_CW);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_accessibility_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgStrokeWidth(vg, size * 0.10f);
    nvgLineCap(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy - size * 0.30f, size * 0.10f);
    nvgFill(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - size * 0.34f, cy - size * 0.08f);
    nvgLineTo(vg, cx + size * 0.34f, cy - size * 0.08f);
    nvgMoveTo(vg, cx, cy - size * 0.08f);
    nvgLineTo(vg, cx, cy + size * 0.14f);
    nvgLineTo(vg, cx - size * 0.20f, cy + size * 0.42f);
    nvgMoveTo(vg, cx, cy + size * 0.14f);
    nvgLineTo(vg, cx + size * 0.20f, cy + size * 0.42f);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_aura_connect_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float w = size * 0.50f, h = size * 0.80f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgStrokeWidth(vg, size * 0.10f);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, cx - w * 0.5f, cy - h * 0.5f, w, h, size * 0.12f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgCircle(vg, cx, cy + h * 0.32f, size * 0.06f);
    nvgFill(vg);
    nvgRestore(vg);
}

void nvg_draw_screen_keyboard_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float w = size * 0.84f, h = size * 0.56f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgStrokeWidth(vg, size * 0.095f);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, cx - w * 0.5f, cy - h * 0.5f, w, h, size * 0.10f);
    nvgStroke(vg);
    float kw = w * 0.12f, kh = h * 0.16f;
    for (int i = -1; i <= 1; i++) {
        nvgBeginPath(vg);
        nvgRect(vg, cx + i * w * 0.22f - kw * 0.5f, cy - h * 0.18f, kw, kh);
        nvgFill(vg);
    }
    nvgBeginPath(vg);
    nvgRect(vg, cx - w * 0.26f, cy + h * 0.12f, w * 0.52f, kh);
    nvgFill(vg);
    nvgRestore(vg);
}

void nvg_draw_display_badge_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float w = size * 0.80f, h = size * 0.54f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, size * 0.10f);
    nvgLineCap(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, cx - w * 0.5f, cy - h * 0.58f, w, h, size * 0.08f);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - w * 0.24f, cy + h * 0.34f);
    nvgLineTo(vg, cx + w * 0.24f, cy + h * 0.34f);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_airplay_audio_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float s = size * 0.45f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgStrokeWidth(vg, size * 0.10f);
    nvgLineCap(vg, NVG_ROUND);
    for (int i = 0; i < 2; i++) {
        float rad = s * (0.48f + i * 0.45f);
        nvgBeginPath(vg);
        nvgArc(vg, cx, cy, rad, (float)(-M_PI * 1.15), (float)(M_PI * 0.15), NVG_CW);
        nvgStroke(vg);
    }
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx, cy + s * 0.18f);
    nvgLineTo(vg, cx - s * 0.52f, cy + s * 0.85f);
    nvgLineTo(vg, cx + s * 0.52f, cy + s * 0.85f);
    nvgClosePath(vg);
    nvgFill(vg);
    nvgRestore(vg);
}

void nvg_draw_battery_icon(NVGcontext *vg, float x, float y, float w, float h,
                           int percent, bool charging, NVGcolor col) {
    if (percent < 0) percent = 0;
    if (percent > 100) percent = 100;
    float bw = w - 3.0f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, 1.2f);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + 0.5f, y + 0.5f, bw - 1.0f, h - 1.0f, 3.0f);
    nvgStroke(vg);
    // Terminal nub
    nvgBeginPath(vg);
    nvgRoundedRect(vg, x + bw + 0.5f, y + h * 0.28f, 2.2f, h * 0.44f, 1.0f);
    nvgFillColor(vg, col);
    nvgFill(vg);
    // Fill bar
    float pad = 2.2f;
    float max_fw = bw - pad * 2.0f;
    float fw = max_fw * ((float)percent / 100.0f);
    if (fw > 1.0f) {
        NVGcolor fill = col;
        if (charging) fill = nvgRGBAf(0.22f, 0.86f, 0.42f, col.a);
        else if (percent <= 20) fill = nvgRGBAf(1.0f, 0.28f, 0.25f, col.a);
        nvgBeginPath(vg);
        nvgRoundedRect(vg, x + pad, y + pad, fw, h - pad * 2.0f, 1.5f);
        nvgFillColor(vg, fill);
        nvgFill(vg);
    }
    nvgRestore(vg);
}

void nvg_draw_power_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float r = size * 0.38f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, size * 0.12f);
    nvgLineCap(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgArc(vg, cx, cy, r, (float)(-M_PI * 0.28), (float)(M_PI * 1.28), NVG_CW);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx, cy - r * 1.25f);
    nvgLineTo(vg, cx, cy - r * 0.15f);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_chevron_icon(NVGcontext *vg, float cx, float cy, NVGcolor col) {
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, 1.5f);
    nvgLineCap(vg, NVG_ROUND);
    nvgLineJoin(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx - 2.5f, cy - 4.5f);
    nvgLineTo(vg, cx + 2.0f, cy);
    nvgLineTo(vg, cx - 2.5f, cy + 4.5f);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_back_chevron_icon(NVGcontext *vg, float cx, float cy, NVGcolor col) {
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, 1.8f);
    nvgLineCap(vg, NVG_ROUND);
    nvgLineJoin(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx + 2.5f, cy - 5.0f);
    nvgLineTo(vg, cx - 2.5f, cy);
    nvgLineTo(vg, cx + 2.5f, cy + 5.0f);
    nvgStroke(vg);
    nvgRestore(vg);
}

void nvg_draw_lock_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float bw = size * 0.64f, bh = size * 0.48f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgFillColor(vg, col);
    nvgStrokeWidth(vg, size * 0.11f);
    nvgBeginPath(vg);
    nvgArc(vg, cx, cy - bh * 0.20f, bw * 0.32f, (float)M_PI, (float)(2.0 * M_PI), NVG_CW);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgRoundedRect(vg, cx - bw * 0.5f, cy - bh * 0.18f, bw, bh, size * 0.10f);
    nvgFill(vg);
    nvgRestore(vg);
}

void nvg_draw_search_icon(NVGcontext *vg, float cx, float cy, float size, NVGcolor col) {
    float r = size * 0.28f;
    nvgSave(vg);
    nvgStrokeColor(vg, col);
    nvgStrokeWidth(vg, size * 0.12f);
    nvgLineCap(vg, NVG_ROUND);
    nvgBeginPath(vg);
    nvgCircle(vg, cx - size * 0.08f, cy - size * 0.08f, r);
    nvgStroke(vg);
    nvgBeginPath(vg);
    nvgMoveTo(vg, cx + size * 0.12f, cy + size * 0.12f);
    nvgLineTo(vg, cx + size * 0.38f, cy + size * 0.38f);
    nvgStroke(vg);
    nvgRestore(vg);
}
