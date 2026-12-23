#include "style_css.h"

#include <ctype.h>
#include <dirent.h>
#include <lua.h>
#include <lauxlib.h>
#include <lualib.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

/* ============================================================================
// AuraDE Embedded Lua Theme Engine (~/.config/aurade/lua/*.lua)
 *
 * Replaces the old custom CSS parser with a real Lua 5.x runtime.
 * Every reload creates a fresh Lua VM and closes it cleanly (zero leaks).
 * Errors are logged to stderr and ~/.config/aurade/lua/theme.log.
 * ============================================================================ */

static void ensure_dir_recursive(const char *path) {
    char tmp[512];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    mkdir(tmp, 0755);
}

static bool parse_color_string(const char *s, style_color_t *out) {
    if (!s || !out) return false;
    while (*s && isspace((unsigned char)*s)) s++;
    if (strcasecmp(s, "transparent") == 0) {
        *out = (style_color_t){0.0f, 0.0f, 0.0f, 0.0f};
        return true;
    }
    if (s[0] == '#') {
        size_t len = strlen(s + 1);
        unsigned int r = 0, g = 0, b = 0, a = 255;
        if (len == 6 && sscanf(s + 1, "%02x%02x%02x", &r, &g, &b) == 3) {
            *out = (style_color_t){r / 255.0f, g / 255.0f, b / 255.0f, 1.0f};
            return true;
        }
        if (len == 8 && sscanf(s + 1, "%02x%02x%02x%02x", &r, &g, &b, &a) == 4) {
            *out = (style_color_t){r / 255.0f, g / 255.0f, b / 255.0f, a / 255.0f};
            return true;
        }
        if (len == 3) {
            unsigned int r1 = 0, g1 = 0, b1 = 0;
            if (sscanf(s + 1, "%1x%1x%1x", &r1, &g1, &b1) == 3) {
                *out = (style_color_t){(r1 * 17) / 255.0f, (g1 * 17) / 255.0f, (b1 * 17) / 255.0f, 1.0f};
                return true;
            }
        }
        return false;
    }
    if (strncasecmp(s, "rgba(", 5) == 0) {
        float r = 0, g = 0, b = 0, a = 1;
        if (sscanf(s + 5, "%f , %f , %f , %f", &r, &g, &b, &a) == 4) {
            if (r > 1.0f || g > 1.0f || b > 1.0f) { r /= 255.0f; g /= 255.0f; b /= 255.0f; }
            *out = (style_color_t){r, g, b, a};
            return true;
        }
    }
    if (strncasecmp(s, "rgb(", 4) == 0) {
        float r = 0, g = 0, b = 0;
        if (sscanf(s + 4, "%f , %f , %f", &r, &g, &b) == 3) {
            if (r > 1.0f || g > 1.0f || b > 1.0f) { r /= 255.0f; g /= 255.0f; b /= 255.0f; }
            *out = (style_color_t){r, g, b, 1.0f};
            return true;
        }
    }
    return false;
}

static bool lua_to_color(lua_State *L, int idx, style_color_t *out) {
    idx = lua_absindex(L, idx);
    if (lua_isstring(L, idx)) {
        return parse_color_string(lua_tostring(L, idx), out);
    }
    if (lua_istable(L, idx)) {
        float r = 0.0f, g = 0.0f, b = 0.0f, a = 1.0f;
        lua_getfield(L, idx, "r");
        bool named = lua_isnumber(L, -1);
        if (named) {
            r = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_getfield(L, idx, "g"); g = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_getfield(L, idx, "b"); b = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_getfield(L, idx, "a"); if (lua_isnumber(L, -1)) a = (float)lua_tonumber(L, -1); lua_pop(L, 1);
        } else {
            lua_pop(L, 1);
            lua_rawgeti(L, idx, 1); r = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_rawgeti(L, idx, 2); g = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_rawgeti(L, idx, 3); b = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_rawgeti(L, idx, 4); if (lua_isnumber(L, -1)) a = (float)lua_tonumber(L, -1); lua_pop(L, 1);
        }
        if (r > 1.0f || g > 1.0f || b > 1.0f) { r /= 255.0f; g /= 255.0f; b /= 255.0f; }
        *out = (style_color_t){r, g, b, a};
        return true;
    }
    return false;
}

static style_pos_t parse_position_str(const char *s) {
    if (!s) return STYLE_POS_DEFAULT;
    if (strcasecmp(s, "top") == 0) return STYLE_POS_TOP;
    if (strcasecmp(s, "bottom") == 0) return STYLE_POS_BOTTOM;
    if (strcasecmp(s, "center") == 0) return STYLE_POS_CENTER;
    if (strcasecmp(s, "top-left") == 0) return STYLE_POS_TOP_LEFT;
    if (strcasecmp(s, "top-right") == 0) return STYLE_POS_TOP_RIGHT;
    if (strcasecmp(s, "bottom-left") == 0) return STYLE_POS_BOTTOM_LEFT;
    if (strcasecmp(s, "bottom-right") == 0) return STYLE_POS_BOTTOM_RIGHT;
    if (strcasecmp(s, "left") == 0) return STYLE_POS_LEFT;
    if (strcasecmp(s, "right") == 0) return STYLE_POS_RIGHT;
    return STYLE_POS_DEFAULT;
}

static style_rule_t *find_or_create_rule(aurade_styles_t *st, const char *raw_sel) {
    char name[48];
    style_state_t state = STYLE_STATE_NORMAL;

    const char *colon = strchr(raw_sel, ':');
    if (colon) {
        size_t n = (size_t)(colon - raw_sel);
        if (n >= sizeof(name)) n = sizeof(name) - 1;
        memcpy(name, raw_sel, n);
        name[n] = '\0';
        const char *st_str = colon + 1;
        if (strcasecmp(st_str, "hover") == 0) state = STYLE_STATE_HOVER;
        else if (strcasecmp(st_str, "selected") == 0) state = STYLE_STATE_SELECTED;
        else if (strcasecmp(st_str, "active") == 0) state = STYLE_STATE_ACTIVE;
    } else {
        snprintf(name, sizeof(name), "%s", raw_sel);
    }

    for (int i = 0; i < st->rule_count; i++) {
        if (strcasecmp(st->rules[i].selector, name) == 0 && st->rules[i].state == state) {
            return &st->rules[i];
        }
    }
    if (st->rule_count >= STYLE_MAX_RULES) {
        fprintf(stderr, "[AuraDE Lua] Rule limit (%d) reached, ignoring '%s'\n", STYLE_MAX_RULES, raw_sel);
        return NULL;
    }
    style_rule_t *r = &st->rules[st->rule_count++];
    memset(r, 0, sizeof(*r));
    snprintf(r->selector, sizeof(r->selector), "%s", name);
    r->state = state;
    return r;
}

/* ---- Lua C API functions exposed under `aura.*` ---- */

static int l_aura_rgba(lua_State *L) {
    double r = luaL_checknumber(L, 1);
    double g = luaL_checknumber(L, 2);
    double b = luaL_checknumber(L, 3);
    double a = luaL_optnumber(L, 4, 1.0);
    if (r > 1.0 || g > 1.0 || b > 1.0) { r /= 255.0; g /= 255.0; b /= 255.0; }
    lua_newtable(L);
    lua_pushnumber(L, r); lua_setfield(L, -2, "r");
    lua_pushnumber(L, g); lua_setfield(L, -2, "g");
    lua_pushnumber(L, b); lua_setfield(L, -2, "b");
    lua_pushnumber(L, a); lua_setfield(L, -2, "a");
    return 1;
}

static int l_aura_hex(lua_State *L) {
    const char *hex = luaL_checkstring(L, 1);
    double alpha = luaL_optnumber(L, 2, -1.0);
    style_color_t c = {0, 0, 0, 1};
    parse_color_string(hex, &c);
    if (alpha >= 0.0) c.a = (float)alpha;
    lua_newtable(L);
    lua_pushnumber(L, c.r); lua_setfield(L, -2, "r");
    lua_pushnumber(L, c.g); lua_setfield(L, -2, "g");
    lua_pushnumber(L, c.b); lua_setfield(L, -2, "b");
    lua_pushnumber(L, c.a); lua_setfield(L, -2, "a");
    return 1;
}

static int l_aura_gradient(lua_State *L) {
    double angle = luaL_checknumber(L, 1);
    style_color_t c1 = {0, 0, 0, 1}, c2 = {0, 0, 0, 1};
    lua_to_color(L, 2, &c1);
    lua_to_color(L, 3, &c2);
    lua_newtable(L);
    lua_pushboolean(L, 1); lua_setfield(L, -2, "_gradient");
    lua_pushnumber(L, angle); lua_setfield(L, -2, "angle");

    lua_newtable(L);
    lua_pushnumber(L, c1.r); lua_setfield(L, -2, "r");
    lua_pushnumber(L, c1.g); lua_setfield(L, -2, "g");
    lua_pushnumber(L, c1.b); lua_setfield(L, -2, "b");
    lua_pushnumber(L, c1.a); lua_setfield(L, -2, "a");
    lua_setfield(L, -2, "start");

    lua_newtable(L);
    lua_pushnumber(L, c2.r); lua_setfield(L, -2, "r");
    lua_pushnumber(L, c2.g); lua_setfield(L, -2, "g");
    lua_pushnumber(L, c2.b); lua_setfield(L, -2, "b");
    lua_pushnumber(L, c2.a); lua_setfield(L, -2, "a");
    lua_setfield(L, -2, "stop");
    return 1;
}

static int l_aura_log(lua_State *L) {
    const char *msg = luaL_checkstring(L, 1);
    fprintf(stderr, "[AuraDE Lua] %s\n", msg);
    return 0;
}

static int l_aura_style(lua_State *L) {
    aurade_styles_t *st = (aurade_styles_t *)lua_touserdata(L, lua_upvalueindex(1));
    const char *sel = luaL_checkstring(L, 1);
    luaL_checktype(L, 2, LUA_TTABLE);

    style_rule_t *r = find_or_create_rule(st, sel);
    if (!r) return 0;

    lua_pushnil(L);
    while (lua_next(L, 2) != 0) {
        if (!lua_isstring(L, -2)) {
            lua_pop(L, 1);
            continue;
        }
        const char *k = lua_tostring(L, -2);
        int vidx = lua_gettop(L);

        if (strcmp(k, "bg") == 0 || strcmp(k, "background") == 0 || strcmp(k, "background_color") == 0) {
            bool is_grad = false;
            if (lua_istable(L, vidx)) {
                lua_getfield(L, vidx, "_gradient");
                is_grad = lua_toboolean(L, -1);
                lua_pop(L, 1);
            }
            if (is_grad) {
                lua_getfield(L, vidx, "angle"); r->bg_grad_angle = (float)lua_tonumber(L, -1); lua_pop(L, 1);
                lua_getfield(L, vidx, "start"); lua_to_color(L, -1, &r->bg_grad_start); lua_pop(L, 1);
                lua_getfield(L, vidx, "stop");  lua_to_color(L, -1, &r->bg_grad_end); lua_pop(L, 1);
                r->has_bg_grad = true;
                r->bg = r->bg_grad_start;
                r->has_bg = true;
            } else if (lua_to_color(L, vidx, &r->bg)) {
                r->has_bg = true;
                r->has_bg_grad = false;
            }
        } else if (strcmp(k, "color") == 0) {
            if (lua_to_color(L, vidx, &r->color)) r->has_color = true;
        } else if (strcmp(k, "border_color") == 0) {
            if (lua_to_color(L, vidx, &r->border_color)) r->has_border_color = true;
        } else if (strcmp(k, "border_width") == 0 && lua_isnumber(L, vidx)) {
            r->border_width = (float)lua_tonumber(L, vidx); r->has_border_width = true;
        } else if ((strcmp(k, "radius") == 0 || strcmp(k, "border_radius") == 0) && lua_isnumber(L, vidx)) {
            r->border_radius = (float)lua_tonumber(L, vidx); r->has_border_radius = true;
        } else if (strcmp(k, "opacity") == 0 && lua_isnumber(L, vidx)) {
            r->opacity = (float)lua_tonumber(L, vidx); r->has_opacity = true;
        } else if (strcmp(k, "font_size") == 0 && lua_isnumber(L, vidx)) {
            r->font_size = (float)lua_tonumber(L, vidx); r->has_font_size = true;
        } else if (strcmp(k, "width") == 0) {
            if (lua_isnumber(L, vidx)) {
                r->width = (float)lua_tonumber(L, vidx); r->width_percent = false; r->has_width = true;
            } else if (lua_isstring(L, vidx)) {
                const char *ws = lua_tostring(L, vidx);
                r->width = (float)atof(ws);
                r->width_percent = (strchr(ws, '%') != NULL);
                r->has_width = true;
            }
        } else if (strcmp(k, "height") == 0 && lua_isnumber(L, vidx)) {
            r->height = (float)lua_tonumber(L, vidx); r->has_height = true;
        } else if (strcmp(k, "display") == 0) {
            r->has_display = true;
            if (lua_isboolean(L, vidx)) r->display_none = !lua_toboolean(L, vidx);
            else if (lua_isstring(L, vidx)) r->display_none = (strcasecmp(lua_tostring(L, vidx), "none") == 0);
        } else if (strcmp(k, "merge_dock") == 0) {
            r->has_merge_dock = true;
            r->merge_dock = lua_toboolean(L, vidx);
        } else if (strcmp(k, "padding") == 0 && lua_isnumber(L, vidx)) {
            float p = (float)lua_tonumber(L, vidx);
            r->pad_top = r->pad_right = r->pad_bottom = r->pad_left = p;
            r->has_pad_top = r->has_pad_right = r->has_pad_bottom = r->has_pad_left = true;
        } else if (strcmp(k, "pad_top") == 0 && lua_isnumber(L, vidx)) {
            r->pad_top = (float)lua_tonumber(L, vidx); r->has_pad_top = true;
        } else if (strcmp(k, "pad_right") == 0 && lua_isnumber(L, vidx)) {
            r->pad_right = (float)lua_tonumber(L, vidx); r->has_pad_right = true;
        } else if (strcmp(k, "pad_bottom") == 0 && lua_isnumber(L, vidx)) {
            r->pad_bottom = (float)lua_tonumber(L, vidx); r->has_pad_bottom = true;
        } else if (strcmp(k, "pad_left") == 0 && lua_isnumber(L, vidx)) {
            r->pad_left = (float)lua_tonumber(L, vidx); r->has_pad_left = true;
        } else if (strcmp(k, "margin") == 0 && lua_isnumber(L, vidx)) {
            float m = (float)lua_tonumber(L, vidx);
            r->margin_top = r->margin_right = r->margin_bottom = r->margin_left = m;
            r->has_margin_top = r->has_margin_right = r->has_margin_bottom = r->has_margin_left = true;
        } else if (strcmp(k, "margin_top") == 0 && lua_isnumber(L, vidx)) {
            r->margin_top = (float)lua_tonumber(L, vidx); r->has_margin_top = true;
        } else if (strcmp(k, "margin_right") == 0 && lua_isnumber(L, vidx)) {
            r->margin_right = (float)lua_tonumber(L, vidx); r->has_margin_right = true;
        } else if (strcmp(k, "margin_bottom") == 0 && lua_isnumber(L, vidx)) {
            r->margin_bottom = (float)lua_tonumber(L, vidx); r->has_margin_bottom = true;
        } else if (strcmp(k, "margin_left") == 0 && lua_isnumber(L, vidx)) {
            r->margin_left = (float)lua_tonumber(L, vidx); r->has_margin_left = true;
        } else if (strcmp(k, "shadow") == 0 && lua_istable(L, vidx)) {
            r->has_shadow = true;
            r->shadow_blur = 16.0f; r->shadow_alpha = 0.40f; r->shadow_y = 6.0f;
            lua_getfield(L, vidx, "blur");  if (lua_isnumber(L, -1)) r->shadow_blur  = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_getfield(L, vidx, "alpha"); if (lua_isnumber(L, -1)) r->shadow_alpha = (float)lua_tonumber(L, -1); lua_pop(L, 1);
            lua_getfield(L, vidx, "y");     if (lua_isnumber(L, -1)) r->shadow_y     = (float)lua_tonumber(L, -1); lua_pop(L, 1);
        } else if (strcmp(k, "position") == 0 && lua_isstring(L, vidx)) {
            r->position = parse_position_str(lua_tostring(L, vidx)); r->has_position = true;
        } else if (strcmp(k, "zoom") == 0) {
            r->has_zoom = true;
            r->zoom_enabled = lua_isboolean(L, vidx) ? lua_toboolean(L, vidx) : true;
        } else if (strcmp(k, "icon") == 0 && lua_isstring(L, vidx)) {
            snprintf(r->icon_path, sizeof(r->icon_path), "%s", lua_tostring(L, vidx)); r->has_icon = true;
        } else if (strcmp(k, "icon_size") == 0 && lua_isnumber(L, vidx)) {
            r->icon_size = (float)lua_tonumber(L, vidx); r->has_icon_size = true;
        } else if (strcmp(k, "layout") == 0 && lua_isstring(L, vidx)) {
            snprintf(r->layout, sizeof(r->layout), "%s", lua_tostring(L, vidx)); r->has_layout = true;
        } else if (strcmp(k, "grid_cols") == 0 && lua_isnumber(L, vidx)) {
            r->grid_cols = (int)lua_tointeger(L, vidx); r->has_grid_cols = true;
        } else if (strcmp(k, "grid_col") == 0) {
            r->has_grid_col = true;
            if (lua_istable(L, vidx)) {
                lua_rawgeti(L, vidx, 1); r->grid_col = (int)lua_tointeger(L, -1); lua_pop(L, 1);
                lua_rawgeti(L, vidx, 2); r->grid_col_span = lua_isnumber(L, -1) ? (int)lua_tointeger(L, -1) : 1; lua_pop(L, 1);
            } else {
                r->grid_col = (int)lua_tointeger(L, vidx); r->grid_col_span = 1;
            }
        } else if (strcmp(k, "grid_row") == 0) {
            r->has_grid_row = true;
            if (lua_istable(L, vidx)) {
                lua_rawgeti(L, vidx, 1); r->grid_row = (int)lua_tointeger(L, -1); lua_pop(L, 1);
                lua_rawgeti(L, vidx, 2); r->grid_row_span = lua_isnumber(L, -1) ? (int)lua_tointeger(L, -1) : 1; lua_pop(L, 1);
            } else {
                r->grid_row = (int)lua_tointeger(L, vidx); r->grid_row_span = 1;
            }
        } else if (strcmp(k, "gap") == 0 && lua_isnumber(L, vidx)) {
            r->gap = (float)lua_tonumber(L, vidx); r->has_gap = true;
        } else if (strcmp(k, "shape") == 0 && lua_isstring(L, vidx)) {
            snprintf(r->shape, sizeof(r->shape), "%s", lua_tostring(L, vidx)); r->has_shape = true;
        } else if (strcmp(k, "slider_thin") == 0) {
            r->has_slider_style = true; r->slider_thin = lua_toboolean(L, vidx);
        } else if (strcmp(k, "order") == 0 && lua_isnumber(L, vidx)) {
            r->order = (int)lua_tointeger(L, vidx); r->has_order = true;
        } else if (strcmp(k, "duration") == 0 && lua_isnumber(L, vidx)) {
            r->duration_sec = lua_tonumber(L, vidx); r->has_duration = true;
        } else if (strcmp(k, "scale") == 0 && lua_isnumber(L, vidx)) {
            r->anim_scale = lua_tonumber(L, vidx); r->has_scale = true;
        } else if (strcmp(k, "translate_x") == 0 && lua_isnumber(L, vidx)) {
            r->anim_tx = lua_tonumber(L, vidx); r->has_translate_x = true;
        } else if (strcmp(k, "translate_y") == 0 && lua_isnumber(L, vidx)) {
            r->anim_ty = lua_tonumber(L, vidx); r->has_translate_y = true;
        } else if (strcmp(k, "spring_stiffness") == 0 && lua_isnumber(L, vidx)) {
            r->spring_stiffness = lua_tonumber(L, vidx); r->has_spring_stiffness = true;
        } else if (strcmp(k, "spring_damping") == 0 && lua_isnumber(L, vidx)) {
            r->spring_damping = lua_tonumber(L, vidx); r->has_spring_damping = true;
        } else {
            fprintf(stderr, "[AuraDE Lua] Warning: unknown property '%s' on '%s'\n", k, sel);
        }

        lua_pop(L, 1);
    }
    return 0;
}

static void write_starter_lua(const char *dir) {
    char path[540];
    snprintf(path, sizeof(path), "%s/init.lua", dir);
    if (access(path, F_OK) == 0) return;

    FILE *f = fopen(path, "w");
    if (!f) return;
    fprintf(f,
        "-- AuraDE Lua Theme (~/.config/aurade/lua/init.lua)\n"
        "-- Save this file to hot-reload styles instantly!\n"
        "--\n"
        "-- Available helpers:\n"
        "--   aura.rgba(r, g, b, a)          -- 0..255 or 0..1\n"
        "--   aura.hex(\"#rrggbb\", alpha)\n"
        "--   aura.gradient(angle, c1, c2)\n"
        "--   aura.style(selector, { ... })  -- supports :hover, :active, :selected\n"
        "--   aura.log(\"message\")\n\n"
        "-- Example (uncomment to customize):\n"
        "-- aura.style(\"dock\", {\n"
        "--     bg = aura.rgba(24, 28, 36, 0.72),\n"
        "--     border_color = aura.rgba(255, 255, 255, 0.25),\n"
        "--     border_width = 1.2,\n"
        "--     radius = 26,\n"
        "--     zoom = true,\n"
        "-- })\n");
    fclose(f);
}

static int cmp_str_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    if (strcmp(sa, "init.lua") == 0) return -1;
    if (strcmp(sb, "init.lua") == 0) return 1;
    return strcmp(sa, sb);
}

static void log_lua_error(const char *dir, const char *file, const char *err) {
    fprintf(stderr, "[AuraDE Lua] Error in %s: %s\n", file, err ? err : "unknown");
    char lpath[540];
    snprintf(lpath, sizeof(lpath), "%s/theme.log", dir);
    FILE *lf = fopen(lpath, "a");
    if (lf) {
        fprintf(lf, "Error in %s: %s\n", file, err ? err : "unknown");
        fclose(lf);
    }
}

void styles_reload(aurade_styles_t *st) {
    if (!st) return;
    st->rule_count = 0;
    st->var_count = 0;

    /* Clear previous theme.log */
    char lpath[540];
    snprintf(lpath, sizeof(lpath), "%s/theme.log", st->dir);
    unlink(lpath);

    char *files[128];
    int nfiles = 0;
    if (st->enabled) {
        DIR *d = opendir(st->dir);
        if (d) {
            struct dirent *ent;
            while ((ent = readdir(d)) != NULL && nfiles < 128) {
                size_t len = strlen(ent->d_name);
                if (len > 4 && strcmp(ent->d_name + len - 4, ".lua") == 0) {
                    files[nfiles++] = strdup(ent->d_name);
                }
            }
            closedir(d);
            if (nfiles > 1) qsort(files, (size_t)nfiles, sizeof(char *), cmp_str_ptr);
        }
    }

    const char *sys_design = "/usr/share/aurade/design.lua";
    bool has_sys = (access(sys_design, R_OK) == 0);
    if (!has_sys && nfiles == 0) return;

    lua_State *L = luaL_newstate();
    if (!L) {
        for (int i = 0; i < nfiles; i++) free(files[i]);
        return;
    }

    /* Open safe standard Lua libraries (math, string, table, utf8, base) */
    luaL_requiref(L, "_G", luaopen_base, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_TABLIBNAME, luaopen_table, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_STRLIBNAME, luaopen_string, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_MATHLIBNAME, luaopen_math, 1); lua_pop(L, 1);
    luaL_requiref(L, LUA_UTF8LIBNAME, luaopen_utf8, 1); lua_pop(L, 1);

    /* Expose `aura` global table */
    lua_newtable(L);
    lua_pushlightuserdata(L, st);
    lua_pushcclosure(L, l_aura_style, 1);
    lua_setfield(L, -2, "style");
    lua_pushcfunction(L, l_aura_rgba);     lua_setfield(L, -2, "rgba");
    lua_pushcfunction(L, l_aura_hex);      lua_setfield(L, -2, "hex");
    lua_pushcfunction(L, l_aura_gradient); lua_setfield(L, -2, "gradient");
    lua_pushcfunction(L, l_aura_log);      lua_setfield(L, -2, "log");
    lua_setglobal(L, "aura");

    /* Layer 1: System base design (/usr/share/aurade/design.lua) — always active */
    if (has_sys) {
        if (luaL_dofile(L, sys_design) != LUA_OK) {
            log_lua_error(st->dir, "system design.lua", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    }

    // Layer 2: User custom Lua themes (~/.config/aurade/lua/*.lua) — only when enabled
    for (int i = 0; i < nfiles; i++) {
        char fpath[600];
        snprintf(fpath, sizeof(fpath), "%s/%s", st->dir, files[i]);
        if (luaL_dofile(L, fpath) != LUA_OK) {
            log_lua_error(st->dir, files[i], lua_tostring(L, -1));
            lua_pop(L, 1);
        }
        free(files[i]);
    }

    lua_close(L);
    fprintf(stderr, "[AuraDE Lua] Loaded %d style rules (sys=%d, user=%d)\n",
            st->rule_count, has_sys ? 1 : 0, nfiles);
}

aurade_styles_t *styles_create(void) {
    aurade_styles_t *st = calloc(1, sizeof(*st));
    if (!st) return NULL;
    st->enabled = true;

    const char *home = getenv("HOME");
    if (!home) home = "/tmp";
    snprintf(st->dir, sizeof(st->dir), "%s/.config/aurade/lua", home);
    ensure_dir_recursive(st->dir);
    write_starter_lua(st->dir);
    styles_reload(st);
    return st;
}

void styles_destroy(aurade_styles_t *st) {
    free(st);
}

void styles_set_enabled(aurade_styles_t *st, bool enabled) {
    if (!st) return;
    if (st->enabled != enabled) {
        st->enabled = enabled;
        styles_reload(st);
    }
}

const style_rule_t *styles_get(const aurade_styles_t *st, const char *selector, style_state_t state) {
    if (!st || !selector) return NULL;
    for (int i = 0; i < st->rule_count; i++) {
        if (strcasecmp(st->rules[i].selector, selector) == 0 && st->rules[i].state == state) {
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
    return (style_color_t){fr, fg, fb, fa};
}

style_color_t styles_text_color(const aurade_styles_t *st, const char *selector, style_state_t state,
                                float fr, float fg, float fb, float fa) {
    const style_rule_t *r = styles_get(st, selector, state);
    if (r && r->has_color) return r->color;
    if (state != STYLE_STATE_NORMAL) {
        r = styles_get(st, selector, STYLE_STATE_NORMAL);
        if (r && r->has_color) return r->color;
    }
    return (style_color_t){fr, fg, fb, fa};
}

style_color_t styles_border_color(const aurade_styles_t *st, const char *selector, style_state_t state,
                                  float fr, float fg, float fb, float fa) {
    const style_rule_t *r = styles_get(st, selector, state);
    if (r && r->has_border_color) return r->border_color;
    if (state != STYLE_STATE_NORMAL) {
        r = styles_get(st, selector, STYLE_STATE_NORMAL);
        if (r && r->has_border_color) return r->border_color;
    }
    return (style_color_t){fr, fg, fb, fa};
}

float styles_float(const aurade_styles_t *st, const char *selector, style_state_t state,
                   const char *prop, float fallback) {
    const style_rule_t *r = styles_get(st, selector, state);
    if (!r && state != STYLE_STATE_NORMAL) r = styles_get(st, selector, STYLE_STATE_NORMAL);
    if (!r || !prop) return fallback;
    if (strcmp(prop, "border-radius") == 0 || strcmp(prop, "radius") == 0) return r->has_border_radius ? r->border_radius : fallback;
    if (strcmp(prop, "border-width") == 0)  return r->has_border_width ? r->border_width : fallback;
    if (strcmp(prop, "opacity") == 0)       return r->has_opacity ? r->opacity : fallback;
    if (strcmp(prop, "font-size") == 0)     return r->has_font_size ? r->font_size : fallback;
    if (strcmp(prop, "width") == 0)         return r->has_width ? r->width : fallback;
    if (strcmp(prop, "height") == 0)        return r->has_height ? r->height : fallback;
    if (strcmp(prop, "gap") == 0)           return r->has_gap ? r->gap : fallback;
    if (strcmp(prop, "margin-top") == 0)    return r->has_margin_top ? r->margin_top : fallback;
    if (strcmp(prop, "margin-right") == 0)  return r->has_margin_right ? r->margin_right : fallback;
    if (strcmp(prop, "margin-bottom") == 0) return r->has_margin_bottom ? r->margin_bottom : fallback;
    if (strcmp(prop, "margin-left") == 0)   return r->has_margin_left ? r->margin_left : fallback;
    if (strcmp(prop, "padding-top") == 0)   return r->has_pad_top ? r->pad_top : fallback;
    if (strcmp(prop, "padding-right") == 0) return r->has_pad_right ? r->pad_right : fallback;
    if (strcmp(prop, "padding-bottom") == 0)return r->has_pad_bottom ? r->pad_bottom : fallback;
    if (strcmp(prop, "padding-left") == 0)  return r->has_pad_left ? r->pad_left : fallback;
    return fallback;
}
