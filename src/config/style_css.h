#ifndef AURADE_STYLE_CSS_H
#define AURADE_STYLE_CSS_H

#include <stdbool.h>
#include <stdint.h>

#define STYLE_MAX_RULES 128
#define STYLE_MAX_VARS  64

typedef enum {
    STYLE_STATE_NORMAL   = 0,
    STYLE_STATE_HOVER    = 1,
    STYLE_STATE_SELECTED = 2,
    STYLE_STATE_ACTIVE   = 3,
} style_state_t;

typedef enum {
    STYLE_POS_DEFAULT      = 0,
    STYLE_POS_TOP          = 1,
    STYLE_POS_BOTTOM       = 2,
    STYLE_POS_CENTER       = 3,
    STYLE_POS_TOP_LEFT     = 4,
    STYLE_POS_TOP_RIGHT    = 5,
    STYLE_POS_BOTTOM_LEFT  = 6,
    STYLE_POS_BOTTOM_RIGHT = 7,
    STYLE_POS_LEFT         = 8,
    STYLE_POS_RIGHT        = 9,
} style_pos_t;

typedef struct {
    float r, g, b, a;
} style_color_t;

typedef struct {
    char selector[48];
    style_state_t state;

    bool has_bg;
    style_color_t bg;

    bool has_bg_grad;
    float bg_grad_angle;
    style_color_t bg_grad_start;
    style_color_t bg_grad_end;

    bool has_color;
    style_color_t color;

    bool has_border_color;
    style_color_t border_color;

    bool has_border_width;
    float border_width;

    bool has_border_radius;
    float border_radius;

    bool has_opacity;
    float opacity;

    bool has_font_size;
    float font_size;

    bool has_width;
    float width;
    bool width_percent;
    bool has_height;
    float height;
    bool has_display;
    bool display_none;
    bool has_merge_dock;
    bool merge_dock;

    bool has_pad_top, has_pad_right, has_pad_bottom, has_pad_left;
    float pad_top, pad_right, pad_bottom, pad_left;

    bool has_margin_top, has_margin_right, has_margin_bottom, has_margin_left;
    float margin_top, margin_right, margin_bottom, margin_left;

    bool has_shadow;
    float shadow_blur;
    float shadow_alpha;
    float shadow_y;

    bool has_position;
    style_pos_t position;

    bool has_zoom;
    bool zoom_enabled;

    // Custom icon & size (e.g. dock-launchpad { icon: "..."; icon-size: 44px; })
    bool has_icon;
    char icon_path[256];
    bool has_icon_size;
    float icon_size;

    // Generic menu layout / grid / module customization
    bool has_layout;
    char layout[24];        // "floating", "tahoe", "grid", "horizontal", "vertical"
    bool has_grid_cols;
    int grid_cols;
    bool has_grid_col;
    int grid_col;           // 1-based column start
    int grid_col_span;      // >= 1
    bool has_grid_row;
    int grid_row;           // 1-based row start
    int grid_row_span;      // >= 1
    bool has_gap;
    float gap;
    bool has_shape;
    char shape[16];         // "circle", "pill", "card"
    bool has_slider_style;
    bool slider_thin;
    bool has_order;
    int order;

    // Animation properties
    bool has_duration;
    double duration_sec;
    bool has_scale;
    double anim_scale;
    bool has_translate_x;
    double anim_tx;
    bool has_translate_y;
    double anim_ty;
    bool has_spring_stiffness;
    double spring_stiffness;
    bool has_spring_damping;
    double spring_damping;
} style_rule_t;

typedef struct {
    char name[48];
    char value[160];
} style_var_t;

typedef struct aurade_styles {
    bool enabled;
    char dir[512];
    style_var_t vars[STYLE_MAX_VARS];
    int var_count;
    style_rule_t rules[STYLE_MAX_RULES];
    int rule_count;
} aurade_styles_t;

// Create/destroy styles store. Loads all *.css files from ~/.config/aurade/configs/
// and creates commented starter templates if they don't exist yet.
aurade_styles_t *styles_create(void);
void styles_destroy(aurade_styles_t *st);

// Reload all CSS files from the configs directory.
void styles_reload(aurade_styles_t *st);
void styles_set_enabled(aurade_styles_t *st, bool enabled);

// Look up a rule by element name and state. Returns NULL if no rule defined.
const style_rule_t *styles_get(const aurade_styles_t *st, const char *selector, style_state_t state);

// Convenience helpers that return fallback when rule or property is unset.
style_color_t styles_bg_color(const aurade_styles_t *st, const char *selector, style_state_t state,
                              float fr, float fg, float fb, float fa);
style_color_t styles_text_color(const aurade_styles_t *st, const char *selector, style_state_t state,
                                float fr, float fg, float fb, float fa);
style_color_t styles_border_color(const aurade_styles_t *st, const char *selector, style_state_t state,
                                  float fr, float fg, float fb, float fa);
float styles_float(const aurade_styles_t *st, const char *selector, style_state_t state,
                   const char *prop, float fallback);

#endif // AURADE_STYLE_CSS_H
