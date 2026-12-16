#include "style_css.h"
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <math.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

static void trim_inplace(char *s) {
    if (!s) return;
    char *p = s;
    while (*p && isspace((unsigned char)*p)) p++;
    if (p != s) memmove(s, p, strlen(p) + 1);
    size_t len = strlen(s);
    while (len > 0 && isspace((unsigned char)s[len - 1])) {
        s[--len] = '\0';
    }
}

static bool parse_hex_nibble(char c, int *out) {
    if (c >= '0' && c <= '9') { *out = c - '0'; return true; }
    if (c >= 'a' && c <= 'f') { *out = 10 + (c - 'a'); return true; }
    if (c >= 'A' && c <= 'F') { *out = 10 + (c - 'A'); return true; }
    return false;
}

static bool parse_color(const char *raw, style_color_t *out) {
    if (!raw || !out) return false;
    char buf[128];
    snprintf(buf, sizeof(buf), "%s", raw);
    trim_inplace(buf);
    if (!buf[0]) return false;

    if (strcasecmp(buf, "transparent") == 0) {
        *out = (style_color_t){ 0.0f, 0.0f, 0.0f, 0.0f };
        return true;
    }
    if (strcasecmp(buf, "white") == 0) {
        *out = (style_color_t){ 1.0f, 1.0f, 1.0f, 1.0f };
        return true;
    }
    if (strcasecmp(buf, "black") == 0) {
        *out = (style_color_t){ 0.0f, 0.0f, 0.0f, 1.0f };
        return true;
    }

    if (buf[0] == '#') {
        const char *h = buf + 1;
        size_t n = strlen(h);
        int d[8];
        if (n == 3 || n == 4) {
            for (size_t i = 0; i < n; i++) {
                if (!parse_hex_nibble(h[i], &d[i])) return false;
            }
            out->r = (float)(d[0] * 17) / 255.0f;
            out->g = (float)(d[1] * 17) / 255.0f;
            out->b = (float)(d[2] * 17) / 255.0f;
            out->a = (n == 4) ? ((float)(d[3] * 17) / 255.0f) : 1.0f;
            return true;
        }
        if (n == 6 || n == 8) {
            for (size_t i = 0; i < n; i++) {
                if (!parse_hex_nibble(h[i], &d[i])) return false;
            }
            out->r = (float)(d[0] * 16 + d[1]) / 255.0f;
            out->g = (float)(d[2] * 16 + d[3]) / 255.0f;
            out->b = (float)(d[4] * 16 + d[5]) / 255.0f;
            out->a = (n == 8) ? ((float)(d[6] * 16 + d[7]) / 255.0f) : 1.0f;
            return true;
        }
        return false;
    }

    if (strncasecmp(buf, "rgba(", 5) == 0 || strncasecmp(buf, "rgb(", 4) == 0) {
        const char *p = strchr(buf, '(');
        if (!p) return false;
        p++;
        double r = 0, g = 0, b = 0, a = 1.0;
        int n = sscanf(p, " %lf , %lf , %lf , %lf", &r, &g, &b, &a);
        if (n < 3) {
            n = sscanf(p, " %lf %lf %lf / %lf", &r, &g, &b, &a);
        }
        if (n >= 3) {
            if (r > 1.0 || g > 1.0 || b > 1.0) {
                r /= 255.0; g /= 255.0; b /= 255.0;
            }
            if (n == 4 && a > 1.0) a /= 100.0;
            if (r < 0.0) r = 0.0; if (r > 1.0) r = 1.0;
            if (g < 0.0) g = 0.0; if (g > 1.0) g = 1.0;
            if (b < 0.0) b = 0.0; if (b > 1.0) b = 1.0;
            if (a < 0.0) a = 0.0; if (a > 1.0) a = 1.0;
            *out = (style_color_t){ (float)r, (float)g, (float)b, (float)a };
            return true;
        }
    }
    return false;
}

static bool parse_linear_gradient(const char *val, float *out_angle,
                                  style_color_t *out_start, style_color_t *out_end) {
    if (!val || strncasecmp(val, "linear-gradient(", 16) != 0) return false;
    const char *p = val + 16;
    const char *end = strrchr(p, ')');
    if (!end || end <= p) return false;

    char inner[256];
    size_t len = (size_t)(end - p);
    if (len >= sizeof(inner)) len = sizeof(inner) - 1;
    memcpy(inner, p, len);
    inner[len] = '\0';

    // Split top-level commas (ignoring commas inside rgb()/rgba())
    char *parts[4] = {0};
    int np = 0;
    int depth = 0;
    char *start = inner;
    for (char *c = inner; *c && np < 4; c++) {
        if (*c == '(') depth++;
        else if (*c == ')' && depth > 0) depth--;
        else if (*c == ',' && depth == 0) {
            *c = '\0';
            parts[np++] = start;
            start = c + 1;
        }
    }
    if (np < 4) parts[np++] = start;
    for (int i = 0; i < np; i++) trim_inplace(parts[i]);

    float angle = 180.0f;
    int ci = 0;
    if (np >= 3) {
        if (strstr(parts[0], "deg")) {
            angle = (float)atof(parts[0]);
            ci = 1;
        } else if (strncasecmp(parts[0], "to ", 3) == 0) {
            if (strcasestr(parts[0], "right")) angle = 90.0f;
            else if (strcasestr(parts[0], "left")) angle = 270.0f;
            else if (strcasestr(parts[0], "top")) angle = 0.0f;
            else angle = 180.0f;
            ci = 1;
        }
    }
    if (np - ci < 2) return false;

    // Strip optional percentage stop (e.g. "#fff 0%")
    char c1[128], c2[128];
    snprintf(c1, sizeof(c1), "%s", parts[ci]);
    snprintf(c2, sizeof(c2), "%s", parts[ci + 1]);
    char *sp1 = strrchr(c1, ' ');
    if (sp1 && strchr(sp1, '%')) *sp1 = '\0';
    char *sp2 = strrchr(c2, ' ');
    if (sp2 && strchr(sp2, '%')) *sp2 = '\0';

    style_color_t s, e;
    if (!parse_color(c1, &s) || !parse_color(c2, &e)) return false;
    *out_angle = angle;
    *out_start = s;
    *out_end = e;
    return true;
}

static bool parse_float_unit(const char *val, float *out) {
    if (!val || !out) return false;
    char *ep = NULL;
    double v = strtod(val, &ep);
    if (ep == val) return false;
    *out = (float)v;
    return true;
}

static bool parse_duration_sec(const char *val, double *out) {
    if (!val || !out) return false;
    char *ep = NULL;
    double v = strtod(val, &ep);
    if (ep == val) return false;
    while (*ep && isspace((unsigned char)*ep)) ep++;
    if (strncasecmp(ep, "ms", 2) == 0) v /= 1000.0;
    if (v < 0.0) v = 0.0;
    if (v > 3.0) v = 3.0;
    *out = v;
    return true;
}

static const char *resolve_var(const aurade_styles_t *st, const char *val, char *buf, size_t cap) {
    if (!st || !val) return val;
    const char *vp = strstr(val, "var(");
    if (!vp) return val;

    size_t out_i = 0;
    const char *cur = val;
    while (*cur && out_i + 1 < cap) {
        const char *hit = strstr(cur, "var(");
        if (!hit) {
            size_t rem = strlen(cur);
            if (out_i + rem >= cap) rem = cap - out_i - 1;
            memcpy(buf + out_i, cur, rem);
            out_i += rem;
            break;
        }
        size_t pre = (size_t)(hit - cur);
        if (out_i + pre >= cap) pre = cap - out_i - 1;
        memcpy(buf + out_i, cur, pre);
        out_i += pre;

        const char *close = strchr(hit + 4, ')');
        if (!close) break;
        char vname[64];
        size_t vn = (size_t)(close - (hit + 4));
        if (vn >= sizeof(vname)) vn = sizeof(vname) - 1;
        memcpy(vname, hit + 4, vn);
        vname[vn] = '\0';
        trim_inplace(vname);

        const char *found = NULL;
        for (int i = st->var_count - 1; i >= 0; i--) {
            if (strcmp(st->vars[i].name, vname) == 0) {
                found = st->vars[i].value;
                break;
            }
        }
        if (found) {
            size_t fl = strlen(found);
            if (out_i + fl >= cap) fl = cap - out_i - 1;
            memcpy(buf + out_i, found, fl);
            out_i += fl;
        }
        cur = close + 1;
    }
    buf[out_i] = '\0';
    return buf;
}

static style_rule_t *find_or_add_rule(aurade_styles_t *st, const char *sel, style_state_t state) {
    for (int i = 0; i < st->rule_count; i++) {
        if (st->rules[i].state == state && strcasecmp(st->rules[i].selector, sel) == 0) {
            return &st->rules[i];
        }
    }
    if (st->rule_count >= STYLE_MAX_RULES) return NULL;
    style_rule_t *r = &st->rules[st->rule_count++];
    memset(r, 0, sizeof(*r));
    snprintf(r->selector, sizeof(r->selector), "%s", sel);
    r->state = state;
    return r;
}

static void parse_box_shorthand(const char *val,
                                bool *ht, float *t, bool *hr, float *r,
                                bool *hb, float *b, bool *hl, float *l) {
    float v[4] = {0};
    int n = 0;
    const char *p = val;
    while (*p && n < 4) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *ep = NULL;
        double d = strtod(p, &ep);
        if (ep == p) {
            while (*p && !isspace((unsigned char)*p)) p++;
            continue;
        }
        v[n++] = (float)d;
        p = ep;
        while (*p && !isspace((unsigned char)*p)) p++;
    }
    if (n == 1) {
        *t = *r = *b = *l = v[0];
        *ht = *hr = *hb = *hl = true;
    } else if (n == 2) {
        *t = *b = v[0]; *r = *l = v[1];
        *ht = *hr = *hb = *hl = true;
    } else if (n == 3) {
        *t = v[0]; *r = *l = v[1]; *b = v[2];
        *ht = *hr = *hb = *hl = true;
    } else if (n == 4) {
        *t = v[0]; *r = v[1]; *b = v[2]; *l = v[3];
        *ht = *hr = *hb = *hl = true;
    }
}

static void apply_property(aurade_styles_t *st, style_rule_t *rule, const char *prop, const char *raw_val) {
    char resolved[256];
    const char *val = resolve_var(st, raw_val, resolved, sizeof(resolved));
    float fv = 0.0f;

    if (strcasecmp(prop, "background") == 0 || strcasecmp(prop, "background-color") == 0) {
        float ang = 180.0f;
        style_color_t gs, ge, col;
        if (parse_linear_gradient(val, &ang, &gs, &ge)) {
            rule->has_bg_grad = true;
            rule->bg_grad_angle = ang;
            rule->bg_grad_start = gs;
            rule->bg_grad_end = ge;
            rule->has_bg = true;
            rule->bg = gs;
        } else if (parse_color(val, &col)) {
            rule->has_bg = true;
            rule->bg = col;
            rule->has_bg_grad = false;
        }
    } else if (strcasecmp(prop, "color") == 0) {
        if (parse_color(val, &rule->color)) rule->has_color = true;
    } else if (strcasecmp(prop, "border-color") == 0) {
        if (parse_color(val, &rule->border_color)) rule->has_border_color = true;
    } else if (strcasecmp(prop, "border-width") == 0) {
        if (parse_float_unit(val, &fv)) { rule->border_width = fv; rule->has_border_width = true; }
    } else if (strcasecmp(prop, "border") == 0) {
        // Shorthand: "1px solid rgba(...)"
        if (parse_float_unit(val, &fv)) { rule->border_width = fv; rule->has_border_width = true; }
        const char *cstart = strchr(val, '#');
        if (!cstart) cstart = strcasestr(val, "rgb");
        if (!cstart) cstart = strcasestr(val, "transparent");
        if (cstart && parse_color(cstart, &rule->border_color)) {
            rule->has_border_color = true;
        }
    } else if (strcasecmp(prop, "border-radius") == 0) {
        if (parse_float_unit(val, &fv)) { rule->border_radius = fv; rule->has_border_radius = true; }
    } else if (strcasecmp(prop, "opacity") == 0) {
        if (parse_float_unit(val, &fv)) {
            if (fv < 0.0f) fv = 0.0f;
            if (fv > 1.0f) fv = 1.0f;
            rule->opacity = fv;
            rule->has_opacity = true;
        }
    } else if (strcasecmp(prop, "font-size") == 0) {
        if (parse_float_unit(val, &fv) && fv >= 6.0f && fv <= 96.0f) {
            rule->font_size = fv;
            rule->has_font_size = true;
        }
    } else if (strcasecmp(prop, "width") == 0) {
        if (parse_float_unit(val, &fv) && fv > 0.0f) {
            bool pct = (strchr(val, '%') != NULL);
            if (pct && fv <= 100.0f) {
                rule->width = fv;
                rule->width_percent = true;
                rule->has_width = true;
            } else if (!pct && fv > 20.0f) {
                rule->width = fv;
                rule->width_percent = false;
                rule->has_width = true;
            }
        }
    } else if (strcasecmp(prop, "height") == 0) {
        if (parse_float_unit(val, &fv) && fv > 12.0f) { rule->height = fv; rule->has_height = true; }
    } else if (strcasecmp(prop, "display") == 0) {
        rule->has_display = true;
        rule->display_none = (strcasecmp(val, "none") == 0);
    } else if (strcasecmp(prop, "merge") == 0 || strcasecmp(prop, "merge-with") == 0) {
        rule->has_merge_dock = true;
        rule->merge_dock = (strcasecmp(val, "dock") == 0 || strcasecmp(val, "true") == 0 || strcmp(val, "1") == 0);
    } else if (strcasecmp(prop, "padding") == 0) {
        parse_box_shorthand(val, &rule->has_pad_top, &rule->pad_top,
                            &rule->has_pad_right, &rule->pad_right,
                            &rule->has_pad_bottom, &rule->pad_bottom,
                            &rule->has_pad_left, &rule->pad_left);
    } else if (strcasecmp(prop, "padding-top") == 0 && parse_float_unit(val, &fv)) {
        rule->pad_top = fv; rule->has_pad_top = true;
    } else if (strcasecmp(prop, "padding-right") == 0 && parse_float_unit(val, &fv)) {
        rule->pad_right = fv; rule->has_pad_right = true;
    } else if (strcasecmp(prop, "padding-bottom") == 0 && parse_float_unit(val, &fv)) {
        rule->pad_bottom = fv; rule->has_pad_bottom = true;
    } else if (strcasecmp(prop, "padding-left") == 0 && parse_float_unit(val, &fv)) {
        rule->pad_left = fv; rule->has_pad_left = true;
    } else if (strcasecmp(prop, "margin") == 0) {
        parse_box_shorthand(val, &rule->has_margin_top, &rule->margin_top,
                            &rule->has_margin_right, &rule->margin_right,
                            &rule->has_margin_bottom, &rule->margin_bottom,
                            &rule->has_margin_left, &rule->margin_left);
    } else if (strcasecmp(prop, "margin-top") == 0 && parse_float_unit(val, &fv)) {
        rule->margin_top = fv; rule->has_margin_top = true;
    } else if (strcasecmp(prop, "margin-right") == 0 && parse_float_unit(val, &fv)) {
        rule->margin_right = fv; rule->has_margin_right = true;
    } else if (strcasecmp(prop, "margin-bottom") == 0 && parse_float_unit(val, &fv)) {
        rule->margin_bottom = fv; rule->has_margin_bottom = true;
    } else if (strcasecmp(prop, "margin-left") == 0 && parse_float_unit(val, &fv)) {
        rule->margin_left = fv; rule->has_margin_left = true;
    } else if (strcasecmp(prop, "box-shadow") == 0) {
        if (strcasecmp(val, "none") == 0) {
            rule->has_shadow = true;
            rule->shadow_blur = 0.0f;
            rule->shadow_alpha = 0.0f;
            rule->shadow_y = 0.0f;
        } else {
            double sx = 0, sy = 8, sb = 20;
            sscanf(val, " %lfpx %lfpx %lfpx", &sx, &sy, &sb);
            style_color_t sc = { 0, 0, 0, 0.45f };
            const char *cstart = strcasestr(val, "rgb");
            if (!cstart) cstart = strchr(val, '#');
            if (cstart) parse_color(cstart, &sc);
            rule->has_shadow = true;
            rule->shadow_y = (float)sy;
            rule->shadow_blur = (float)sb;
            rule->shadow_alpha = sc.a;
        }
    } else if (strcasecmp(prop, "position") == 0 || strcasecmp(prop, "align") == 0) {
        if (strcasecmp(val, "top-left") == 0)          { rule->position = STYLE_POS_TOP_LEFT;     rule->has_position = true; }
        else if (strcasecmp(val, "top-right") == 0)    { rule->position = STYLE_POS_TOP_RIGHT;    rule->has_position = true; }
        else if (strcasecmp(val, "bottom-left") == 0)  { rule->position = STYLE_POS_BOTTOM_LEFT;  rule->has_position = true; }
        else if (strcasecmp(val, "bottom-right") == 0) { rule->position = STYLE_POS_BOTTOM_RIGHT; rule->has_position = true; }
        else if (strcasecmp(val, "top") == 0)          { rule->position = STYLE_POS_TOP;          rule->has_position = true; }
        else if (strcasecmp(val, "bottom") == 0)       { rule->position = STYLE_POS_BOTTOM;       rule->has_position = true; }
        else if (strcasecmp(val, "left") == 0)         { rule->position = STYLE_POS_LEFT;         rule->has_position = true; }
        else if (strcasecmp(val, "right") == 0)        { rule->position = STYLE_POS_RIGHT;        rule->has_position = true; }
        else if (strcasecmp(val, "center") == 0)       { rule->position = STYLE_POS_CENTER;       rule->has_position = true; }
    } else if (strcasecmp(prop, "zoom") == 0 || strcasecmp(prop, "magnification") == 0 || strcasecmp(prop, "dock-zoom") == 0) {
        rule->has_zoom = true;
        if (strcasecmp(val, "none") == 0 || strcasecmp(val, "false") == 0 ||
            strcasecmp(val, "off") == 0 || strcmp(val, "0") == 0) {
            rule->zoom_enabled = false;
        } else {
            rule->zoom_enabled = true;
        }
    } else if (strcasecmp(prop, "icon") == 0) {
        const char *p = val;
        if (strncasecmp(p, "url(", 4) == 0) p += 4;
        while (*p && (isspace((unsigned char)*p) || *p == '"' || *p == '\'')) p++;
        char tmp[256];
        snprintf(tmp, sizeof(tmp), "%s", p);
        size_t len = strlen(tmp);
        while (len > 0 && (isspace((unsigned char)tmp[len - 1]) || tmp[len - 1] == ')' ||
                           tmp[len - 1] == '"' || tmp[len - 1] == '\'')) {
            tmp[--len] = '\0';
        }
        if (tmp[0]) {
            snprintf(rule->icon_path, sizeof(rule->icon_path), "%s", tmp);
            rule->has_icon = true;
        }
    } else if (strcasecmp(prop, "icon-size") == 0) {
        if (parse_float_unit(val, &fv) && fv >= 16.0f && fv <= 128.0f) {
            rule->icon_size = fv;
            rule->has_icon_size = true;
        }
    } else if (strcasecmp(prop, "layout") == 0) {
        snprintf(rule->layout, sizeof(rule->layout), "%s", val);
        rule->has_layout = true;
    } else if (strcasecmp(prop, "grid-columns") == 0 || strcasecmp(prop, "columns") == 0) {
        int c = atoi(val);
        if (c >= 1 && c <= 8) { rule->grid_cols = c; rule->has_grid_cols = true; }
    } else if (strcasecmp(prop, "grid-column") == 0) {
        int col = 1, span = 1;
        const char *sp = strcasestr(val, "span");
        if (sscanf(val, "%d", &col) == 1 && col >= 1 && col <= 8) {
            if (sp) {
                int s = atoi(sp + 4);
                if (s >= 1 && s <= 8) span = s;
            }
            rule->grid_col = col;
            rule->grid_col_span = span;
            rule->has_grid_col = true;
        }
    } else if (strcasecmp(prop, "grid-row") == 0) {
        int row = 1, span = 1;
        const char *sp = strcasestr(val, "span");
        if (sscanf(val, "%d", &row) == 1 && row >= 1 && row <= 12) {
            if (sp) {
                int s = atoi(sp + 4);
                if (s >= 1 && s <= 8) span = s;
            }
            rule->grid_row = row;
            rule->grid_row_span = span;
            rule->has_grid_row = true;
        }
    } else if (strcasecmp(prop, "gap") == 0) {
        if (parse_float_unit(val, &fv) && fv >= 0.0f && fv <= 48.0f) {
            rule->gap = fv;
            rule->has_gap = true;
        }
    } else if (strcasecmp(prop, "shape") == 0) {
        snprintf(rule->shape, sizeof(rule->shape), "%s", val);
        rule->has_shape = true;
    } else if (strcasecmp(prop, "slider-style") == 0) {
        rule->has_slider_style = true;
        rule->slider_thin = (strcasecmp(val, "thin") == 0 || strcasecmp(val, "tahoe") == 0 || strcasecmp(val, "line") == 0);
    } else if (strcasecmp(prop, "order") == 0) {
        rule->order = atoi(val);
        rule->has_order = true;
    } else if (strcasecmp(prop, "transition-duration") == 0 || strcasecmp(prop, "animation-duration") == 0) {
        double sec = 0.2;
        if (parse_duration_sec(val, &sec)) { rule->duration_sec = sec; rule->has_duration = true; }
    } else if (strcasecmp(prop, "transform") == 0) {
        const char *sc = strcasestr(val, "scale(");
        if (sc) {
            double sv = atof(sc + 6);
            if (sv >= 0.2 && sv <= 2.0) { rule->anim_scale = sv; rule->has_scale = true; }
        }
        const char *tx = strcasestr(val, "translateX(");
        if (tx) { rule->anim_tx = atof(tx + 11); rule->has_translate_x = true; }
        const char *ty = strcasestr(val, "translateY(");
        if (ty) { rule->anim_ty = atof(ty + 11); rule->has_translate_y = true; }
    } else if (strcasecmp(prop, "spring-stiffness") == 0) {
        if (parse_float_unit(val, &fv) && fv >= 50.0f && fv <= 2000.0f) {
            rule->spring_stiffness = fv;
            rule->has_spring_stiffness = true;
        }
    } else if (strcasecmp(prop, "spring-damping") == 0) {
        if (parse_float_unit(val, &fv) && fv >= 0.2f && fv <= 2.5f) {
            rule->spring_damping = fv;
            rule->has_spring_damping = true;
        }
    }
}

static void parse_css_file(aurade_styles_t *st, const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) return;
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    if (sz <= 0 || sz > 512 * 1024) { fclose(f); return; }
    fseek(f, 0, SEEK_SET);

    char *raw = malloc((size_t)sz + 1);
    if (!raw) { fclose(f); return; }
    size_t nr = fread(raw, 1, (size_t)sz, f);
    raw[nr] = '\0';
    fclose(f);

    // Strip /* ... */ comments
    char *clean = malloc(nr + 1);
    if (!clean) { free(raw); return; }
    size_t ci = 0;
    for (size_t i = 0; i < nr; ) {
        if (raw[i] == '/' && i + 1 < nr && raw[i + 1] == '*') {
            i += 2;
            while (i + 1 < nr && !(raw[i] == '*' && raw[i + 1] == '/')) i++;
            i += (i + 1 < nr) ? 2 : 1;
        } else {
            clean[ci++] = raw[i++];
        }
    }
    clean[ci] = '\0';
    free(raw);

    char *p = clean;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        char *lbrace = strchr(p, '{');
        if (!lbrace) break;
        char *rbrace = strchr(lbrace + 1, '}');
        if (!rbrace) break;

        *lbrace = '\0';
        *rbrace = '\0';
        char sel_list[256];
        snprintf(sel_list, sizeof(sel_list), "%s", p);
        trim_inplace(sel_list);
        char *body = lbrace + 1;

        bool is_root = (strcasecmp(sel_list, ":root") == 0);

        if (is_root) {
            char *decl = body;
            while (*decl) {
                char *semi = strchr(decl, ';');
                if (semi) *semi = '\0';
                char *colon = strchr(decl, ':');
                if (colon) {
                    *colon = '\0';
                    char k[48], v[160];
                    snprintf(k, sizeof(k), "%s", decl);
                    snprintf(v, sizeof(v), "%s", colon + 1);
                    trim_inplace(k);
                    trim_inplace(v);
                    if (k[0] == '-' && k[1] == '-' && v[0]) {
                        int idx = -1;
                        for (int i = 0; i < st->var_count; i++) {
                            if (strcmp(st->vars[i].name, k) == 0) { idx = i; break; }
                        }
                        if (idx < 0 && st->var_count < STYLE_MAX_VARS) idx = st->var_count++;
                        if (idx >= 0) {
                            snprintf(st->vars[idx].name, sizeof(st->vars[idx].name), "%s", k);
                            snprintf(st->vars[idx].value, sizeof(st->vars[idx].value), "%s", v);
                        }
                    }
                }
                if (!semi) break;
                decl = semi + 1;
            }
        } else if (sel_list[0]) {
            // Support comma-separated selectors: "dock, topbar { ... }"
            char *sp = sel_list;
            while (*sp) {
                char *comma = strchr(sp, ',');
                if (comma) *comma = '\0';
                char one[64];
                snprintf(one, sizeof(one), "%s", sp);
                trim_inplace(one);
                // Strip leading '.' or '#' if user wrote ".dock" or "#dock"
                char *name = one;
                if (*name == '.' || *name == '#') name++;

                style_state_t state = STYLE_STATE_NORMAL;
                char *pseudo = strchr(name, ':');
                if (pseudo) {
                    *pseudo = '\0';
                    const char *ps = pseudo + 1;
                    if (strcasecmp(ps, "hover") == 0) state = STYLE_STATE_HOVER;
                    else if (strcasecmp(ps, "selected") == 0) state = STYLE_STATE_SELECTED;
                    else if (strcasecmp(ps, "active") == 0) state = STYLE_STATE_ACTIVE;
                }
                trim_inplace(name);

                style_rule_t *rule = name[0] ? find_or_add_rule(st, name, state) : NULL;
                if (rule) {
                    char *bcopy = strdup(body);
                    if (bcopy) {
                        char *decl = bcopy;
                        while (*decl) {
                            char *semi = strchr(decl, ';');
                            if (semi) *semi = '\0';
                            char *colon = strchr(decl, ':');
                            if (colon) {
                                *colon = '\0';
                                char k[64], v[256];
                                snprintf(k, sizeof(k), "%s", decl);
                                snprintf(v, sizeof(v), "%s", colon + 1);
                                trim_inplace(k);
                                trim_inplace(v);
                                if (k[0] && v[0]) {
                                    apply_property(st, rule, k, v);
                                }
                            }
                            if (!semi) break;
                            decl = semi + 1;
                        }
                        free(bcopy);
                    }
                }
                if (!comma) break;
                sp = comma + 1;
            }
        }
        p = rbrace + 1;
    }

    free(clean);
}

static void write_template_if_missing(const char *dir, const char *filename, const char *content) {
    char path[640];
    snprintf(path, sizeof(path), "%s/%s", dir, filename);
    if (access(path, F_OK) == 0) return;
    FILE *f = fopen(path, "w");
    if (!f) return;
    fputs(content, f);
    fclose(f);
}

static void styles_ensure_templates(const char *dir) {
    mkdir(dir, 0755);

    write_template_if_missing(dir, "theme.css",
        "/* AuraDE Global CSS Variables (loaded first, hot-reloads on save) */\n"
        "/* Uncomment and edit to customize your whole desktop theme:\n"
        ":root {\n"
        "    --accent: #3b82f6;\n"
        "    --surface: rgba(20, 22, 32, 0.86);\n"
        "    --border: rgba(255, 255, 255, 0.22);\n"
        "    --text: #ffffff;\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "dock.css",
        "/* AuraDE Dock Style (hot-reloads automatically on save)\n"
        "dock {\n"
        "    background: linear-gradient(180deg, rgba(28, 32, 48, 0.82), rgba(14, 16, 26, 0.90));\n"
        "    border-color: rgba(255, 255, 255, 0.22);\n"
        "    border-width: 1px;\n"
        "    border-radius: 22px;\n"
        "    margin-bottom: 10px;\n"
        "}\n"
        "dock-indicator {\n"
        "    background-color: #60a5fa;\n"
        "}\n"
        "dock-menu {\n"
        "    background-color: rgba(18, 20, 30, 0.92);\n"
        "    border-color: rgba(255, 255, 255, 0.20);\n"
        "    border-radius: 12px;\n"
        "    color: #ffffff;\n"
        "}\n"
        "dock-menu-item:hover {\n"
        "    background-color: rgba(59, 130, 246, 0.90);\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "topbar.css",
        "/* AuraDE Topbar Style (hot-reloads automatically on save)\n"
        "topbar {\n"
        "    background: linear-gradient(180deg, rgba(22, 24, 34, 0.80), rgba(14, 16, 24, 0.85));\n"
        "    color: #ffffff;\n"
        "    border-color: rgba(255, 255, 255, 0.16);\n"
        "    border-radius: 12px;\n"
        "    margin-top: 6px;\n"
        "    margin-left: 12px;\n"
        "    margin-right: 12px;\n"
        "    font-size: 13px;\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "notifications.css",
        "/* AuraDE Notifications Style (hot-reloads automatically on save)\n"
        "notification {\n"
        "    background: linear-gradient(180deg, rgba(26, 30, 44, 0.90), rgba(16, 18, 28, 0.94));\n"
        "    border-color: rgba(255, 255, 255, 0.22);\n"
        "    border-radius: 16px;\n"
        "    color: #ffffff;\n"
        "    position: top-right;   // top-right | top-left | bottom-right | bottom-left\n"
        "    margin-top: 14px;\n"
        "    margin-right: 16px;\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "clipboard.css",
        "/* AuraDE Clipboard / Drop-Shelf Style (hot-reloads automatically on save)\n"
        "clipboard {\n"
        "    background: linear-gradient(180deg, rgba(24, 27, 40, 0.88), rgba(14, 16, 24, 0.92));\n"
        "    border-color: rgba(255, 255, 255, 0.22);\n"
        "    border-radius: 20px;\n"
        "    color: #ffffff;\n"
        "    width: 390px;\n"
        "    height: 520px;\n"
        "    animation-duration: 200ms;\n"
        "    transform: scale(0.82) translateY(16px);\n"
        "    spring-stiffness: 380;\n"
        "    spring-damping: 0.86;\n"
        "}\n"
        "clipboard-tile {\n"
        "    background-color: rgba(255, 255, 255, 0.08);\n"
        "    border-radius: 12px;\n"
        "}\n"
        "clipboard-tile:selected {\n"
        "    border-color: #3b82f6;\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "osd.css",
        "/* AuraDE OSD (Volume / Brightness) Style\n"
        "osd {\n"
        "    background-color: rgba(20, 22, 32, 0.86);\n"
        "    border-color: rgba(255, 255, 255, 0.22);\n"
        "    border-radius: 18px;\n"
        "    color: #ffffff;\n"
        "    position: bottom;   // bottom | top | center\n"
        "    margin-bottom: 96px;\n"
        "}\n"
        "osd-fill {\n"
        "    background-color: #3b82f6;\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "window-switcher.css",
        "/* AuraDE Alt+Tab Window Switcher Style\n"
        "window-switcher {\n"
        "    background-color: rgba(20, 22, 32, 0.88);\n"
        "    border-color: rgba(255, 255, 255, 0.22);\n"
        "    border-radius: 22px;\n"
        "    color: #ffffff;\n"
        "}\n"
        "window-switcher-item:selected {\n"
        "    background-color: rgba(59, 130, 246, 0.34);\n"
        "    border-color: rgba(96, 165, 250, 0.85);\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "control-center.css",
        "/* AuraDE Control Center Style (hot-reloads automatically on save)\n"
        "control-center {\n"
        "    background: linear-gradient(180deg, rgba(24, 27, 40, 0.88), rgba(14, 16, 24, 0.94));\n"
        "    border-color: rgba(255, 255, 255, 0.22);\n"
        "    border-width: 1px;\n"
        "    border-radius: 22px;\n"
        "    color: #ffffff;\n"
        "}\n"
        "control-center-card {\n"
        "    background-color: rgba(255, 255, 255, 0.08);\n"
        "}\n"
        "control-center-active {\n"
        "    background-color: #3b82f6;\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "launchpad.css",
        "/* AuraDE Launchpad Style (hot-reloads automatically on save)\n"
        "launchpad {\n"
        "    background: linear-gradient(180deg, rgba(16, 18, 28, 0.86), rgba(10, 12, 20, 0.92));\n"
        "    border-color: rgba(255, 255, 255, 0.20);\n"
        "    border-radius: 26px;\n"
        "    color: #ffffff;\n"
        "}\n"
        "launchpad-search {\n"
        "    background-color: rgba(255, 255, 255, 0.10);\n"
        "    border-color: rgba(255, 255, 255, 0.24);\n"
        "    border-radius: 16px;\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "widgets.css",
        "/* AuraDE Desktop Widgets Style (hot-reloads automatically on save)\n"
        "widget {\n"
        "    background: linear-gradient(180deg, rgba(22, 25, 36, 0.78), rgba(12, 14, 22, 0.86));\n"
        "    border-color: rgba(255, 255, 255, 0.22);\n"
        "    border-width: 1.2px;\n"
        "    border-radius: 22px;\n"
        "}\n"
        "widget:hover {\n"
        "    border-color: rgba(255, 255, 255, 0.42);\n"
        "}\n"
        "widget-notes {\n"
        "    background-color: rgba(28, 26, 18, 0.82);\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "music-pill.css",
        "/* AuraDE Music Pill / Dynamic Island Style\n"
        "music-pill {\n"
        "    background: linear-gradient(180deg, rgba(22, 24, 34, 0.88), rgba(10, 12, 18, 0.94));\n"
        "    border-color: rgba(255, 255, 255, 0.22);\n"
        "    border-width: 1px;\n"
        "    border-radius: 22px;\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "lockscreen.css",
        "/* AuraDE Lockscreen Style\n"
        "lockscreen {\n"
        "    background: linear-gradient(180deg, rgba(6, 8, 16, 0.40), rgba(4, 6, 12, 0.58));\n"
        "}\n"
        "lockscreen-clock {\n"
        "    color: #ffffff;\n"
        "    font-size: 88px;\n"
        "}\n"
        "*/\n");

    write_template_if_missing(dir, "settings.css",
        "/* AuraDE System Settings (GTK4 CSS — loaded automatically by aurade-settings)\n"
        ".sidebar {\n"
        "    border-radius: 18px;\n"
        "}\n"
        "*/\n");
}

aurade_styles_t *styles_create(void) {
    aurade_styles_t *st = calloc(1, sizeof(*st));
    if (!st) return NULL;
    st->enabled = true;

    const char *home = getenv("HOME");
    if (!home) {
        struct passwd *pw = getpwuid(getuid());
        if (pw) home = pw->pw_dir;
    }
    if (home && home[0]) {
        char base[512];
        snprintf(base, sizeof(base), "%s/.config", home);
        mkdir(base, 0755);
        snprintf(base, sizeof(base), "%s/.config/aurade", home);
        mkdir(base, 0755);
        snprintf(st->dir, sizeof(st->dir), "%s/.config/aurade/configs", home);
        styles_ensure_templates(st->dir);
    }
    styles_reload(st);
    return st;
}

void styles_destroy(aurade_styles_t *st) {
    free(st);
}

void styles_reload(aurade_styles_t *st) {
    if (!st || !st->dir[0]) return;
    st->var_count = 0;
    st->rule_count = 0;

    // 1. Load theme.css first so global :root variables are available to all other files
    char theme_path[640];
    snprintf(theme_path, sizeof(theme_path), "%s/theme.css", st->dir);
    parse_css_file(st, theme_path);

    // 2. Load all other *.css files (except settings.css which is GTK4-only)
    DIR *d = opendir(st->dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        size_t nl = strlen(ent->d_name);
        if (nl < 5 || strcmp(ent->d_name + nl - 4, ".css") != 0) continue;
        if (strcmp(ent->d_name, "theme.css") == 0) continue;
        if (strcmp(ent->d_name, "settings.css") == 0) continue;
        char full[640];
        snprintf(full, sizeof(full), "%s/%s", st->dir, ent->d_name);
        parse_css_file(st, full);
    }
    closedir(d);
}

void styles_set_enabled(aurade_styles_t *st, bool enabled) {
    if (!st) return;
    st->enabled = enabled;
}

const style_rule_t *styles_get(const aurade_styles_t *st, const char *selector, style_state_t state) {
    if (!st || !st->enabled || !selector) return NULL;
    for (int i = 0; i < st->rule_count; i++) {
        if (st->rules[i].state == state && strcasecmp(st->rules[i].selector, selector) == 0) {
            return &st->rules[i];
        }
    }
    return NULL;
}

style_color_t styles_bg_color(const aurade_styles_t *st, const char *selector, style_state_t state,
                              float fr, float fg, float fb, float fa) {
    const style_rule_t *r = styles_get(st, selector, state);
    if (r && r->has_bg) return r->bg;
    if (state != STYLE_STATE_NORMAL) {
        r = styles_get(st, selector, STYLE_STATE_NORMAL);
        if (r && r->has_bg) return r->bg;
    }
    return (style_color_t){ fr, fg, fb, fa };
}

style_color_t styles_text_color(const aurade_styles_t *st, const char *selector, style_state_t state,
                                float fr, float fg, float fb, float fa) {
    const style_rule_t *r = styles_get(st, selector, state);
    if (r && r->has_color) return r->color;
    if (state != STYLE_STATE_NORMAL) {
        r = styles_get(st, selector, STYLE_STATE_NORMAL);
        if (r && r->has_color) return r->color;
    }
    return (style_color_t){ fr, fg, fb, fa };
}

style_color_t styles_border_color(const aurade_styles_t *st, const char *selector, style_state_t state,
                                  float fr, float fg, float fb, float fa) {
    const style_rule_t *r = styles_get(st, selector, state);
    if (r && r->has_border_color) return r->border_color;
    if (state != STYLE_STATE_NORMAL) {
        r = styles_get(st, selector, STYLE_STATE_NORMAL);
        if (r && r->has_border_color) return r->border_color;
    }
    return (style_color_t){ fr, fg, fb, fa };
}

float styles_float(const aurade_styles_t *st, const char *selector, style_state_t state,
                   const char *prop, float fallback) {
    const style_rule_t *r = styles_get(st, selector, state);
    if (!r && state != STYLE_STATE_NORMAL) r = styles_get(st, selector, STYLE_STATE_NORMAL);
    if (!r || !prop) return fallback;
    if (strcmp(prop, "border-radius") == 0 && r->has_border_radius) return r->border_radius;
    if (strcmp(prop, "border-width") == 0 && r->has_border_width) return r->border_width;
    if (strcmp(prop, "opacity") == 0 && r->has_opacity) return r->opacity;
    if (strcmp(prop, "font-size") == 0 && r->has_font_size) return r->font_size;
    if (strcmp(prop, "width") == 0 && r->has_width) return r->width;
    if (strcmp(prop, "height") == 0 && r->has_height) return r->height;
    if (strcmp(prop, "margin-top") == 0 && r->has_margin_top) return r->margin_top;
    if (strcmp(prop, "margin-right") == 0 && r->has_margin_right) return r->margin_right;
    if (strcmp(prop, "margin-bottom") == 0 && r->has_margin_bottom) return r->margin_bottom;
    if (strcmp(prop, "margin-left") == 0 && r->has_margin_left) return r->margin_left;
    if (strcmp(prop, "padding-top") == 0 && r->has_pad_top) return r->pad_top;
    if (strcmp(prop, "padding-right") == 0 && r->has_pad_right) return r->pad_right;
    if (strcmp(prop, "padding-bottom") == 0 && r->has_pad_bottom) return r->pad_bottom;
    if (strcmp(prop, "padding-left") == 0 && r->has_pad_left) return r->pad_left;
    return fallback;
}
