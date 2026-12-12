/*
 * hud.c - in-game settings overlay (see hud.h). Self-contained: own 5x7 font, draws straight into
 * the ARGB framebuffer that the host presents. No SDL dependency (the host forwards keys).
 */
#include "hud.h"
#include "art.h"
#include "safe_file.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>

/* ---- 5x7 font, ASCII 32..126 (lower case with descenders in an 8th row). Each glyph: 8 rows, bit 4 =
 * leftmost pixel. Drawn for this project (no external font data). */
static const uint8_t k_font[96][8] = {
    {0,0,0,0,0,0,0,0},                                  /* ' ' */
    {0x04,0x04,0x04,0x04,0x04,0x00,0x04,0x00},             /* ! */
    {0x0A,0x0A,0x00,0x00,0x00,0x00,0x00,0x00},             /* " */
    {0x0A,0x1F,0x0A,0x0A,0x0A,0x1F,0x0A,0x00},             /* # */
    {0x04,0x0F,0x14,0x0E,0x05,0x1E,0x04,0x00},             /* $ */
    {0x18,0x19,0x02,0x04,0x08,0x13,0x03,0x00},             /* % */
    {0x08,0x14,0x14,0x08,0x15,0x12,0x0D,0x00},             /* & */
    {0x04,0x04,0x00,0x00,0x00,0x00,0x00,0x00},             /* ' */
    {0x02,0x04,0x08,0x08,0x08,0x04,0x02,0x00},             /* ( */
    {0x08,0x04,0x02,0x02,0x02,0x04,0x08,0x00},             /* ) */
    {0x00,0x04,0x15,0x0E,0x15,0x04,0x00,0x00},             /* * */
    {0x00,0x04,0x04,0x1F,0x04,0x04,0x00,0x00},             /* + */
    {0x00,0x00,0x00,0x00,0x06,0x04,0x08,0x00},             /* , */
    {0x00,0x00,0x00,0x1F,0x00,0x00,0x00,0x00},             /* - */
    {0x00,0x00,0x00,0x00,0x00,0x0C,0x0C,0x00},             /* . */
    {0x00,0x01,0x02,0x04,0x08,0x10,0x00,0x00},             /* / */
    {0x0E,0x11,0x13,0x15,0x19,0x11,0x0E,0x00},             /* 0 */
    {0x04,0x0C,0x04,0x04,0x04,0x04,0x0E,0x00},             /* 1 */
    {0x0E,0x11,0x01,0x02,0x04,0x08,0x1F,0x00},             /* 2 */
    {0x1F,0x02,0x04,0x02,0x01,0x11,0x0E,0x00},             /* 3 */
    {0x02,0x06,0x0A,0x12,0x1F,0x02,0x02,0x00},             /* 4 */
    {0x1F,0x10,0x1E,0x01,0x01,0x11,0x0E,0x00},             /* 5 */
    {0x06,0x08,0x10,0x1E,0x11,0x11,0x0E,0x00},             /* 6 */
    {0x1F,0x01,0x02,0x04,0x08,0x08,0x08,0x00},             /* 7 */
    {0x0E,0x11,0x11,0x0E,0x11,0x11,0x0E,0x00},             /* 8 */
    {0x0E,0x11,0x11,0x0F,0x01,0x02,0x0C,0x00},             /* 9 */
    {0x00,0x0C,0x0C,0x00,0x0C,0x0C,0x00,0x00},             /* : */
    {0x00,0x0C,0x0C,0x00,0x0C,0x04,0x08,0x00},             /* ; */
    {0x02,0x04,0x08,0x10,0x08,0x04,0x02,0x00},             /* < */
    {0x00,0x00,0x1F,0x00,0x1F,0x00,0x00,0x00},             /* = */
    {0x08,0x04,0x02,0x01,0x02,0x04,0x08,0x00},             /* > */
    {0x0E,0x11,0x01,0x02,0x04,0x00,0x04,0x00},             /* ? */
    {0x0E,0x11,0x01,0x0D,0x15,0x15,0x0E,0x00},             /* @ */
    {0x0E,0x11,0x11,0x11,0x1F,0x11,0x11,0x00},             /* A */
    {0x1E,0x11,0x11,0x1E,0x11,0x11,0x1E,0x00},             /* B */
    {0x0E,0x11,0x10,0x10,0x10,0x11,0x0E,0x00},             /* C */
    {0x1C,0x12,0x11,0x11,0x11,0x12,0x1C,0x00},             /* D */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x1F,0x00},             /* E */
    {0x1F,0x10,0x10,0x1E,0x10,0x10,0x10,0x00},             /* F */
    {0x0E,0x11,0x10,0x17,0x11,0x11,0x0F,0x00},             /* G */
    {0x11,0x11,0x11,0x1F,0x11,0x11,0x11,0x00},             /* H */
    {0x0E,0x04,0x04,0x04,0x04,0x04,0x0E,0x00},             /* I */
    {0x07,0x02,0x02,0x02,0x02,0x12,0x0C,0x00},             /* J */
    {0x11,0x12,0x14,0x18,0x14,0x12,0x11,0x00},             /* K */
    {0x10,0x10,0x10,0x10,0x10,0x10,0x1F,0x00},             /* L */
    {0x11,0x1B,0x15,0x15,0x11,0x11,0x11,0x00},             /* M */
    {0x11,0x11,0x19,0x15,0x13,0x11,0x11,0x00},             /* N */
    {0x0E,0x11,0x11,0x11,0x11,0x11,0x0E,0x00},             /* O */
    {0x1E,0x11,0x11,0x1E,0x10,0x10,0x10,0x00},             /* P */
    {0x0E,0x11,0x11,0x11,0x15,0x12,0x0D,0x00},             /* Q */
    {0x1E,0x11,0x11,0x1E,0x14,0x12,0x11,0x00},             /* R */
    {0x0F,0x10,0x10,0x0E,0x01,0x01,0x1E,0x00},             /* S */
    {0x1F,0x04,0x04,0x04,0x04,0x04,0x04,0x00},             /* T */
    {0x11,0x11,0x11,0x11,0x11,0x11,0x0E,0x00},             /* U */
    {0x11,0x11,0x11,0x11,0x11,0x0A,0x04,0x00},             /* V */
    {0x11,0x11,0x11,0x15,0x15,0x15,0x0A,0x00},             /* W */
    {0x11,0x11,0x0A,0x04,0x0A,0x11,0x11,0x00},             /* X */
    {0x11,0x11,0x11,0x0A,0x04,0x04,0x04,0x00},             /* Y */
    {0x1F,0x01,0x02,0x04,0x08,0x10,0x1F,0x00},             /* Z */
    {0x0E,0x08,0x08,0x08,0x08,0x08,0x0E,0x00},             /* [ */
    {0x00,0x10,0x08,0x04,0x02,0x01,0x00,0x00},             /* \ */
    {0x0E,0x02,0x02,0x02,0x02,0x02,0x0E,0x00},             /* ] */
    {0x04,0x0A,0x11,0x00,0x00,0x00,0x00,0x00},             /* ^ */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x1F,0x00},             /* _ */
    {0x08,0x04,0x00,0x00,0x00,0x00,0x00,0x00},              /* ` */
    {0x00,0x00,0x0E,0x01,0x0F,0x11,0x0F,0x00},              /* a */
    {0x10,0x10,0x16,0x19,0x11,0x11,0x1E,0x00},              /* b */
    {0x00,0x00,0x0E,0x10,0x10,0x11,0x0E,0x00},              /* c */
    {0x01,0x01,0x0D,0x13,0x11,0x11,0x0F,0x00},              /* d */
    {0x00,0x00,0x0E,0x11,0x1F,0x10,0x0E,0x00},              /* e */
    {0x06,0x09,0x08,0x1C,0x08,0x08,0x08,0x00},              /* f */
    {0x00,0x00,0x0F,0x11,0x11,0x0F,0x01,0x0E},              /* g */
    {0x10,0x10,0x16,0x19,0x11,0x11,0x11,0x00},              /* h */
    {0x04,0x00,0x0C,0x04,0x04,0x04,0x0E,0x00},              /* i */
    {0x02,0x00,0x06,0x02,0x02,0x02,0x12,0x0C},              /* j */
    {0x10,0x10,0x12,0x14,0x18,0x14,0x12,0x00},              /* k */
    {0x0C,0x04,0x04,0x04,0x04,0x04,0x0E,0x00},              /* l */
    {0x00,0x00,0x1A,0x15,0x15,0x11,0x11,0x00},              /* m */
    {0x00,0x00,0x16,0x19,0x11,0x11,0x11,0x00},              /* n */
    {0x00,0x00,0x0E,0x11,0x11,0x11,0x0E,0x00},              /* o */
    {0x00,0x00,0x1E,0x11,0x11,0x1E,0x10,0x10},              /* p */
    {0x00,0x00,0x0F,0x11,0x11,0x0F,0x01,0x01},              /* q */
    {0x00,0x00,0x16,0x19,0x10,0x10,0x10,0x00},              /* r */
    {0x00,0x00,0x0F,0x10,0x0E,0x01,0x1E,0x00},              /* s */
    {0x08,0x08,0x1C,0x08,0x08,0x09,0x06,0x00},              /* t */
    {0x00,0x00,0x11,0x11,0x11,0x13,0x0D,0x00},              /* u */
    {0x00,0x00,0x11,0x11,0x11,0x0A,0x04,0x00},              /* v */
    {0x00,0x00,0x11,0x11,0x15,0x15,0x0A,0x00},              /* w */
    {0x00,0x00,0x11,0x0A,0x04,0x0A,0x11,0x00},              /* x */
    {0x00,0x00,0x11,0x11,0x11,0x0F,0x01,0x0E},              /* y */
    {0x00,0x00,0x1F,0x02,0x04,0x08,0x1F,0x00},              /* z */
    {0x02,0x04,0x04,0x08,0x04,0x04,0x02,0x00},              /* { */
    {0x04,0x04,0x04,0x04,0x04,0x04,0x04,0x00},              /* | */
    {0x08,0x04,0x04,0x02,0x04,0x04,0x08,0x00},              /* } */
    {0x00,0x00,0x08,0x15,0x02,0x00,0x00,0x00},              /* ~ */
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00},              /* DEL */
};

int hud_text(uint32_t *fb, int w, int h, int x, int y, const char *s, uint32_t argb){
    for (; *s; s++, x += 6){
        int c = (unsigned char)*s;
        if (c < 32 || c > 127) c = '?';
        const uint8_t *g = k_font[c - 32];
        for (int r = 0; r < 8; r++)
            for (int b = 0; b < 5; b++)
                if (g[r] & (0x10 >> b)){
                    int px = x + b, py = y + r;
                    if (px >= 0 && py >= 0 && px < w && py < h) fb[py * w + px] = argb;
                }
    }
    return x;
}

int hud_text_scaled(uint32_t *fb, int w, int h, int x, int y, const char *s, uint32_t argb, int k){
    if (k <= 1) return hud_text(fb, w, h, x, y, s, argb);
    for (; *s; s++, x += 6 * k){
        int c = (unsigned char)*s;
        if (c < 32 || c > 127) c = '?';
        const uint8_t *g = k_font[c - 32];
        for (int r = 0; r < 8 * k; r++)
            for (int b = 0; b < 5 * k; b++)
                if (g[r / k] & (0x10 >> (b / k))){
                    int px = x + b, py = y + r;
                    if (px >= 0 && py >= 0 && px < w && py < h) fb[py * w + px] = argb;
                }
    }
    return x;
}

/* ---- side panel ---- */
static HudPanelDraw s_panel_draw;
static bool         s_panel_on;
void hud_set_panel(HudPanelDraw draw){ s_panel_draw = draw; }
void hud_set_panel_enabled(bool on){ s_panel_on = on; }
bool hud_panel_active(void){ return s_panel_draw && s_panel_on; }
static void (*s_panel_cb)(bool);
void hud_set_on_panel_toggle(void (*cb)(bool on)){ s_panel_cb = cb; }
void hud_toggle_panel(void){
    if (!s_panel_draw) return;
    s_panel_on = !s_panel_on;
    if (s_panel_cb) s_panel_cb(s_panel_on);
}
bool hud_has_panel(void){ return s_panel_draw != NULL; }
static bool s_start_is_start;                       /* Game Gear: pad Start = Start, not Pause */
void hud_set_start_is_start(bool gg){ s_start_is_start = gg; }
void hud_panel_render(uint32_t *buf, int w, int h){
    if (s_panel_draw) s_panel_draw(buf, w, h);
    else for (int i = 0; i < w * h; i++) buf[i] = 0xFF000000u;
}

/* ---- high-resolution layers (drawn by the SDL host) ---- */
#define MAX_LAYERS 128
static HudLayer s_layers[MAX_LAYERS];
static int      s_nlayers;
static bool     s_hires;
/* while a page draws into the menu canvas, the layers it queues in canvas units are mapped onto the
   frame's viewport (s_vx, s_vy; one canvas pixel = s_ks frame pixels) */
static bool     s_xf;
static float    s_vx, s_vy, s_ks = 1;
static int      s_view_x, s_view_y, s_view_w, s_view_h;
void hud_set_view(int x, int y, int w, int h){ s_view_x = x; s_view_y = y; s_view_w = w; s_view_h = h; }
static void to_frame(int space, float *x, float *y){
    if (!s_xf || space != HUD_SPACE_GAME) return;
    *x = s_vx + *x * s_ks; *y = s_vy + *y * s_ks;
}
static float frame_len(int space, float v){ return s_xf && space == HUD_SPACE_GAME ? v * s_ks : v; }
bool hud_hires(void){ return s_hires; }
void hud_set_hires(bool on){ s_hires = on; }

static double s_turbo = 4.0;
void   hud_set_turbo_speed(double mult){ s_turbo = (mult > 0.05) ? mult : 4.0; }
double hud_turbo_speed(void){ return s_turbo; }

static void (*s_overlay)(uint32_t *, int, int);
void hud_set_overlay(void (*draw)(uint32_t *fb, int w, int h)){ s_overlay = draw; }
bool hud_has_overlay(void){ return s_overlay != NULL; }
void hud_draw_overlay(uint32_t *fb, int w, int h){ if (s_overlay) s_overlay(fb, w, h); }

static uint8_t s_extra;
uint8_t hud_extra_buttons(void){ return s_extra; }
void    hud_set_extra_buttons(uint8_t mask){ s_extra = mask; }
void hud_image(int space, float x, float y, float w, float h, const uint32_t *img, int iw, int ih,
               int sx, int sy, int sw, int sh, bool wrap, uint32_t gen){
    if (!s_hires || !img || s_nlayers >= MAX_LAYERS || iw <= 0 || ih <= 0 || sw <= 0 || sh <= 0) return;
    HudLayer *l = &s_layers[s_nlayers++];
    memset(l, 0, sizeof *l);
    to_frame(space, &x, &y);
    l->space = space; l->x = x; l->y = y; l->w = frame_len(space, w); l->h = frame_len(space, h);
    l->img = img; l->iw = iw; l->ih = ih; l->sx = sx; l->sy = sy; l->sw = sw; l->sh = sh; l->wrap = wrap; l->gen = gen;
}
void hud_image_alpha(int space, float x, float y, float w, float h, const uint32_t *img, int iw, int ih, uint32_t gen){
    int n0 = s_nlayers;
    hud_image(space, x, y, w, h, img, iw, ih, 0, 0, iw, ih, false, gen);
    if (s_nlayers > n0) s_layers[n0].alpha = true;
}

/* ---- game logo (art.c finds it: Images/<title> (logo).png, outlined) ---- */
static uint32_t *s_logo; static int s_logo_w, s_logo_h;
static uint32_t *s_logo_small; static int s_logo_sw, s_logo_sh;    /* software copy at the last size */
void hud_set_logo(uint32_t *img, int w, int h){
    free(s_logo); free(s_logo_small); s_logo_small = NULL; s_logo_sw = s_logo_sh = 0;
    s_logo = img; s_logo_w = img ? w : 0; s_logo_h = img ? h : 0;
}
const uint32_t *hud_logo(int *w, int *h){ if (w) *w = s_logo_w; if (h) *h = s_logo_h; return s_logo; }
float hud_draw_logo(uint32_t *fb, int fw, int fh, int space, float x, float y, float bw, float bh, bool centre){
    if (!s_logo || bw <= 0 || bh <= 0) return 0;
    float s = bw / s_logo_w < bh / s_logo_h ? bw / s_logo_w : bh / s_logo_h;
    if (s > 1) s = 1;
    float dw = s_logo_w * s, dh = s_logo_h * s;
    if (centre) x += (bw - dw) / 2;
    y += (bh - dh) / 2;
    if (s_hires){ hud_image_alpha(space, x, y, dw, dh, s_logo, s_logo_w, s_logo_h, 1); return dw; }
    int iw = (int)(dw + 0.5f), ih = (int)(dh + 0.5f);
    if (iw < 1 || ih < 1) return 0;
    if (!s_logo_small || s_logo_sw != iw || s_logo_sh != ih){
        free(s_logo_small);
        s_logo_small = art_shrink(s_logo, s_logo_w, s_logo_h, iw, ih);
        s_logo_sw = s_logo_small ? iw : 0; s_logo_sh = s_logo_small ? ih : 0;
        if (!s_logo_small) return 0;
    }
    art_blend(fb, fw, fh, (int)(x + 0.5f), (int)(y + 0.5f), s_logo_small, iw, ih);
    return dw;
}

void hud_rect(int space, float x, float y, float w, float h, uint32_t argb){
    if (!s_hires || s_nlayers >= MAX_LAYERS) return;
    HudLayer *l = &s_layers[s_nlayers++];
    memset(l, 0, sizeof *l);
    to_frame(space, &x, &y);
    l->space = space; l->x = x; l->y = y; l->w = frame_len(space, w); l->h = frame_len(space, h); l->argb = argb;
}
void hud_marker(int space, float cx, float cy, float r, float rim, uint32_t fill_argb, uint32_t rim_argb){
    if (!s_hires || s_nlayers >= MAX_LAYERS) return;
    HudLayer *l = &s_layers[s_nlayers++];
    memset(l, 0, sizeof *l);
    to_frame(space, &cx, &cy);
    l->space = space; l->x = cx; l->y = cy; l->w = frame_len(space, r); l->h = frame_len(space, rim); l->argb = fill_argb;
    l->marker = true; l->rim_argb = rim_argb;
}
const HudLayer *hud_layers(int *n){ *n = s_nlayers; return s_layers; }
void hud_layers_clear(void){ s_nlayers = 0; }

/* ---- state ----
 * The menu is a vertical list (RESUME, the pages, QUIT GAME) with the highlighted page in a box to its
 * right. A page is an option page or a drawn page; page 0 = GAMEPLAY (hud_set_options). "Inside" =
 * the keys belong to the page. A map page takes the whole screen while inside. */
#define MAX_PAGES 12
typedef struct {
    const char      *name;
    const HudOption *opts; int nopts; int sel;     /* option page */
    HudPageDraw      draw;                         /* drawn page (NULL for option pages) */
    void           (*key)(int key);
    int            (*back)(void);                  /* 1 = the page used Back itself */
    bool             map;                          /* full screen while inside; SELECT / Back opens it */
    bool             in_box;                       /* draws itself into the box at any width */
} HudPage;
enum { ROW_RESUME = -1, ROW_QUIT = -2 };
static const char *s_title = "SETTINGS";
static void      (*s_on_close)(void);
static bool        s_open, s_inside, s_ready, s_quit, s_preview;
static HudPage     s_pages[MAX_PAGES] = { { "GAMEPLAY" } };
static int         s_npages = 1;                   /* including page 0 */
static int         s_row;                          /* menu entry */
static int       (*s_open_page)(void);
static const HudShortcut *s_short; static int s_nshort;

void hud_set_title(const char *t){ s_title = t ? t : "SETTINGS"; }
void hud_set_options(const HudOption *o, int n){
    for (int i = 0; i < s_npages; i++) if (!strcmp(s_pages[i].name, "GAMEPLAY")){
        s_pages[i].opts = o; s_pages[i].nopts = n; if (s_pages[i].sel >= n) s_pages[i].sel = 0;
    }
}
void hud_set_on_close(void (*f)(void)){ s_on_close = f; }
bool hud_is_open(void){ return s_open; }
bool hud_preview(void){ return s_preview; }
void hud_set_shortcuts(const HudShortcut *rows, int n){ s_short = rows; s_nshort = n; }
bool hud_has_shortcuts(void){ return s_nshort > 0; }
bool hud_take_quit_request(void){ bool q = s_quit; s_quit = false; return q; }
static HudPage *new_page(const char *name){
    if (s_npages >= MAX_PAGES) return NULL;
    HudPage *p = &s_pages[s_npages++]; memset(p, 0, sizeof *p); p->name = name; return p;
}
void hud_add_page(const char *name, HudPageDraw draw, void (*key)(int key)){
    if (!draw) return;
    HudPage *p = new_page(name); if (!p) return;
    p->draw = draw; p->key = key;
}
void hud_add_map_page(const char *name, HudPageDraw draw, void (*key)(int key), int (*back)(void)){
    HudPage *p;
    int n = s_npages;
    hud_add_page(name, draw, key);
    if (s_npages > n){ p = &s_pages[n]; p->map = true; p->back = back; }
}
int hud_page_index(const char *name){
    for (int i = 0; name && i < s_npages; i++) if (!strcmp(s_pages[i].name, name)) return i;
    return -1;
}
void hud_set_page_back(const char *name, int (*back)(void)){
    int i = hud_page_index(name); if (i >= 0) s_pages[i].back = back;
}
void hud_add_option_page(const char *name, const HudOption *opts, int n){
    HudPage *p = new_page(name); if (!p) return;
    p->opts = opts; p->nopts = n;
}
void hud_set_page_order(const char *const *names, int n){
    HudPage out[MAX_PAGES]; bool used[MAX_PAGES] = { false }; int k = 0;
    for (int j = 0; j < n; j++){
        int i = hud_page_index(names[j]);
        if (i < 0 || used[i]) continue;
        used[i] = true; out[k++] = s_pages[i];
    }
    for (int i = 0; i < s_npages; i++) if (!used[i]) out[k++] = s_pages[i];
    memcpy(s_pages, out, sizeof(HudPage) * (size_t)s_npages);
}
void hud_set_open_page(int (*f)(void)){ s_open_page = f; }

/* the menu's entries: page indices and ROW_*; option pages without options are left out */
static int menu_rows(int *rows){
    int n = 0;
    rows[n++] = ROW_RESUME;
    for (int i = 0; i < s_npages; i++) if (s_pages[i].draw || s_pages[i].nopts > 0) rows[n++] = i;
    rows[n++] = ROW_QUIT;
    return n;
}
static int row_of(int page){
    int rows[MAX_PAGES + 2], n = menu_rows(rows);
    for (int r = 0; r < n; r++) if (rows[r] == page) return r;
    return 0;
}

/* ---- the CONTROLS page (the engine's own) ---- */
static void controls_draw(uint32_t *fb, int w, int h, int x0, int y0, int x1, int y1){
    const uint32_t WHITE = 0xFFFFFFFF, CYAN = 0xFF60D0FF, GREY = 0xFFA0A0B0, YEL = 0xFFFFE040;
    bool keys = x1 - x0 >= 6 * 38, map = false;
    for (int i = 0; i < s_npages; i++) map |= s_pages[i].map;
    const HudShortcut fixed[] = {
        { "D-PAD",  "MOVE",         "ARROWS" },
        { "A / B",  "BUTTON 1 / 2", "Z / X" },
        { "L1",     "THIS MENU",    "F1" },
        { "R1",     hud_has_panel() ? "SIDE PANEL" : NULL, "F2" },
        { "SELECT", map ? "MAP" : NULL, "-" },
        { "START",  s_start_is_start ? "START" : "PAUSE", "ENTER" },
        { "R2",     "FAST FORWARD", "TAB" },
        { "L2",     "SLOW X0.5",    "-" },
        { "-",      "FULLSCREEN",   "F11" },
        { "-",      "QUIT",         "ESC" },
    };
    const HudShortcut in_map[] = {
        { "L2 / R2", "ZOOM OUT / IN", "- / =" },
        { "X / Y",   "PREVIOUS / NEXT", "Q / E" },
    };
    /* narrow box (drawn into a small frame): pad buttons only, so the rows without one are left out */
    int px = keys ? x0 + 4 : x0, ax = x0 + (keys ? 52 : 48), kx = x0 + 164, y = y0;
    int step = (y1 - y0) / 18; if (step > 11) step = 11; if (step < 9) step = 9;
    #define ROW(p, a, k, c) do { if (y + 7 <= y1){ hud_text(fb, w, h, px, y, p, CYAN); hud_text(fb, w, h, ax, y, a, c); \
        if (keys) hud_text(fb, w, h, kx, y, k, GREY); \
        y += step; } } while (0)
    for (size_t i = 0; i < sizeof fixed / sizeof fixed[0]; i++) if (fixed[i].what && (keys || strcmp(fixed[i].pad, "-"))) ROW(fixed[i].pad, fixed[i].what, fixed[i].key, WHITE);
    if (s_nshort){
        y += 3; if (y + 7 <= y1){ hud_text(fb, w, h, px, y, "IN THE GAME", YEL); y += step; }
        for (int i = 0; i < s_nshort; i++) ROW(s_short[i].pad, s_short[i].what, s_short[i].key, WHITE);
    }
    if (map){
        y += 3; if (y + 7 <= y1){ hud_text(fb, w, h, px, y, "ON THE MAP", YEL); y += step; }
        for (size_t i = 0; i < sizeof in_map / sizeof in_map[0]; i++) ROW(in_map[i].pad, in_map[i].what, in_map[i].key, WHITE);
    }
    #undef ROW
}
/* ---- SCREEN BORDER (the engine's own setting) ---- */
static const char *const k_border_names[] = { "OFF", "SMALL", "MEDIUM", "LARGE" };
static const int k_border_px[] = { 0, 2, 4, 8 };
#define N_BORDER 4
static int s_border_i = 1, s_border_saved = -1;
static const HudOption k_border_opt =
    { "SCREEN BORDER", k_border_names, N_BORDER, &s_border_i, NULL, "A black frame around the picture." };
static int border_of(int px){
    int best = 0;
    for (int i = 1; i < N_BORDER; i++) if (abs(k_border_px[i] - px) < abs(k_border_px[best] - px)) best = i;
    return best;
}
void hud_border_load(void){
    FILE *f = fopen("display.ini", "r");
    if (f){
        char line[160]; int v;
        while (fgets(line, sizeof line, f))
            if (sscanf(line, " screen_border = %d", &v) == 1) s_border_i = border_of(v);
        fclose(f);
    }
    const char *e = getenv("SMS_BORDER");                 /* test: frame width in game pixels */
    if (e) s_border_i = border_of(atoi(e));
    s_border_saved = s_border_i;
}
static void border_save(void){
    if (s_border_i == s_border_saved || getenv("SMS_NO_SAVE")) return;
    FILE *f = safe_fopen_w("display.ini", "w"); if (!f) return;
    fprintf(f, "; Window options, all games (also in game: F1 / gamepad L1, DISPLAY).\n");
    fprintf(f, "screen_border = %d     ; black frame around the picture, in game pixels (0 = off, 2, 4 or 8)\n",
            k_border_px[s_border_i]);
    safe_fclose(f, "display.ini");
    s_border_saved = s_border_i;
}
int hud_border_px(void){ return k_border_px[s_border_i]; }
static void add_border_option(void){
    static HudOption rows[24];
    int i = hud_page_index("DISPLAY");
    if (i < 0){ hud_add_option_page("DISPLAY", &k_border_opt, 1); return; }
    int n = s_pages[i].nopts;
    if (n > 23) return;
    memcpy(rows, s_pages[i].opts, sizeof(HudOption) * (size_t)n);
    rows[n] = k_border_opt;
    s_pages[i].opts = rows; s_pages[i].nopts = n + 1;
}
/* the pages the engine adds after the game's own, at the first opening */
static void finish_pages(void){
    if (s_ready) return;
    s_ready = true;
    add_border_option();
    hud_add_page("CONTROLS", controls_draw, NULL);
    int i = hud_page_index("CONTROLS"); if (i >= 0) s_pages[i].in_box = true;
}

static void open_menu(void){
    finish_pages();
    s_open = true; s_inside = false; s_quit = false;
    if (s_open_page){ int p = s_open_page(); if (p >= 0 && p < s_npages) s_row = row_of(p); }
}
static void close_menu(void){
    s_open = false; s_inside = false;
    border_save();
    if (s_on_close) s_on_close();
}

void hud_key(int key){
    if (key == HUD_KEY_TOGGLE){ if (s_open) close_menu(); else open_menu(); return; }
    if (key == HUD_KEY_MAP){                              /* SELECT: straight to the map */
        if (s_open){ close_menu(); return; }
        int m = -1;
        for (int i = 0; i < s_npages; i++) if (s_pages[i].map){ m = i; break; }
        if (m >= 0){ open_menu(); s_row = row_of(m); s_inside = true; }
        return;
    }
    if (!s_open) return;
    if (key == HUD_KEY_CLOSE){ close_menu(); return; }
    int rows[MAX_PAGES + 2], n = menu_rows(rows);
    if (s_row < 0 || s_row >= n) s_row = 0;
    int id = rows[s_row];
    HudPage *pg = id >= 0 ? &s_pages[id] : NULL;
    if (!s_inside){
        bool enter = key == HUD_KEY_SELECT || key == HUD_KEY_RIGHT;
        if (key == HUD_KEY_UP)        s_row = (s_row + n - 1) % n;
        else if (key == HUD_KEY_DOWN) s_row = (s_row + 1) % n;
        else if (key == HUD_KEY_BACK) close_menu();
        else if (key == HUD_KEY_SELECT && id == ROW_RESUME) close_menu();
        else if (key == HUD_KEY_SELECT && id == ROW_QUIT){ close_menu(); s_quit = true; }
        else if (enter && pg && (!pg->draw || pg->key)) s_inside = true;
        return;
    }
    if (!pg){ s_inside = false; return; }
    if (key == HUD_KEY_BACK){
        if (pg->back && pg->back()) return;
        s_inside = false; return;
    }
    if (pg->draw){ if (pg->key) pg->key(key); return; }
    if (pg->nopts <= 0) return;
    if (key == HUD_KEY_UP)   pg->sel = (pg->sel + pg->nopts - 1) % pg->nopts;
    if (key == HUD_KEY_DOWN) pg->sel = (pg->sel + 1) % pg->nopts;
    if (key == HUD_KEY_LEFT || key == HUD_KEY_RIGHT || key == HUD_KEY_SELECT){
        const HudOption *o = &pg->opts[pg->sel];
        if (!o->value || o->nchoices <= 0) return;
        int v = *o->value + (key == HUD_KEY_LEFT ? -1 : 1);
        if (key == HUD_KEY_SELECT) v = v >= o->nchoices ? 0 : v;       /* confirm goes round */
        else if (v < 0) v = 0;
        else if (v >= o->nchoices) v = o->nchoices - 1;
        if (v != *o->value){ *o->value = v; if (o->changed) o->changed(); }
    }
}

static void fill(uint32_t *fb, int w, int h, int x0, int y0, int x1, int y1, uint32_t argb, bool blend){
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++){
        if (x < 0 || y < 0 || x >= w || y >= h) continue;
        uint32_t *p = &fb[y * w + x];
        if (blend){   /* 25% of what is below shows through (alpha: on the menu canvas the game itself) */
            uint32_t s = *p, a = 0xC0 + ((s >> 24) >> 2);
            uint32_t r = (((s >> 16) & 0xFF) + 3 * ((argb >> 16) & 0xFF)) / 4;
            uint32_t g = (((s >> 8) & 0xFF) + 3 * ((argb >> 8) & 0xFF)) / 4;
            uint32_t b = ((s & 0xFF) + 3 * (argb & 0xFF)) / 4;
            if (a > 255) a = 255;
            *p = a << 24 | (r << 16) | (g << 8) | b;
        } else *p = argb;
    }
}

void hud_fill(uint32_t *fb, int w, int h, int x0, int y0, int x1, int y1, uint32_t argb, bool blend){
    fill(fb, w, h, x0, y0, x1, y1, argb, blend);
}

/* "quit the game?" box in the middle of the frame (Esc / QUIT GAME, host_quit_asking); narrow enough
   for the Game Gear's 160 px picture */
void hud_draw_quit_prompt(uint32_t *fb, int w, int h){
    static const char *const l[3] = { "QUIT THE GAME?", "ENTER / A  QUIT", "ESC / B  KEEP PLAYING" };
    const uint32_t col[3] = { 0xFFFFE040, 0xFFFFFFFF, 0xFFFFFFFF }, CYAN = 0xFF60D0FF;
    int bw = 6 * 21 + 16, bh = 3 * 12 + 14, x0 = (w - bw) / 2, y0 = (h - bh) / 2, x1 = x0 + bw, y1 = y0 + bh;
    fill(fb, w, h, x0, y0, x1, y1, 0xFF101830, false);   /* solid: the game must not show through the text */
    fill(fb, w, h, x0, y0, x1, y0 + 1, CYAN, false); fill(fb, w, h, x0, y1 - 1, x1, y1, CYAN, false);
    fill(fb, w, h, x0, y0, x0 + 1, y1, CYAN, false); fill(fb, w, h, x1 - 1, y0, x1, y1, CYAN, false);
    for (int i = 0; i < 3; i++){
        int tw = 6 * (int)strlen(l[i]) - 1;
        hud_text(fb, w, h, x0 + (bw - tw) / 2, y0 + 8 + i * 12 + (i ? 2 : 0), l[i], col[i]);
    }
}

/* ---- drawing ---- */
#define C_WHITE 0xFFFFFFFFu
#define C_GREY  0xFFA0A0B0u
#define C_YEL   0xFFFFE040u
#define C_CYAN  0xFF60D0FFu
#define C_DIM   0xFF3C5878u
#define C_BOX   0xFF101830u
static void box(uint32_t *fb, int w, int h, int x0, int y0, int x1, int y1, uint32_t edge){
    fill(fb, w, h, x0, y0, x1, y1, C_BOX, false);       /* solid: bright game text must not show through */
    fill(fb, w, h, x0, y0, x1, y0 + 1, edge, false); fill(fb, w, h, x0, y1 - 1, x1, y1, edge, false);
    fill(fb, w, h, x0, y0, x0 + 1, y1, edge, false); fill(fb, w, h, x1 - 1, y0, x1, y1, edge, false);
}
/* `s` in lines of at most `cols` characters, broken at spaces; returns the y below the last line */
static int text_wrapped(uint32_t *fb, int w, int h, int x, int y, int cols, int max, const char *s, uint32_t c){
    char line[64];
    if (cols > 62) cols = 62;
    for (int k = 0; k < max && s && *s; k++, y += 9){
        int n = (int)strlen(s);
        if (n > cols){ n = cols; while (n > 0 && s[n] != ' ') n--; if (!n) n = cols; }
        memcpy(line, s, (size_t)n); line[n] = 0;
        hud_text(fb, w, h, x, y, line, c);
        s += n; while (*s == ' ') s++;
    }
    return y;
}
/* small triangle pointing up or down */
static void more(uint32_t *fb, int w, int h, int x, int y, bool down){
    for (int i = 0; i < 3; i++){
        int yy = down ? y + 2 - i : y + i;
        fill(fb, w, h, x - i, yy, x + i + 1, yy + 1, C_CYAN, false);
    }
}
static void options_draw(uint32_t *fb, int w, int h, const HudPage *pg, int x0, int y0, int x1, int y1){
    int bw = x1 - x0, cols = (bw - 16) / 6, one = w < 320 ? 11 : 13, two = 20;
    bool help = false;
    for (int i = 0; i < pg->nopts; i++) help |= pg->opts[i].help != NULL;
    int help_h = help ? 34 : 0, bottom = y1 - help_h;
    static int size[128];
    int n = pg->nopts < 128 ? pg->nopts : 128;
    for (int i = 0; i < n; i++){
        const HudOption *o = &pg->opts[i];
        int v = o->value ? *o->value : 0; if (v < 0) v = 0; if (v >= o->nchoices) v = o->nchoices - 1;
        int len = (int)strlen(o->label) + (o->nchoices > 0 ? (int)strlen(o->choices[v]) + 5 : 0);
        size[i] = len > cols ? two : one;
    }
    int first = 0;                                       /* scroll: the selected row stays visible */
    while (s_inside && first < pg->sel){
        int sum = 0; for (int i = first; i <= pg->sel && i < n; i++) sum += size[i];
        if (sum <= bottom - y0) break;
        first++;
    }
    int y = y0, i = first;
    for (; i < n && y + size[i] <= bottom; i++){
        const HudOption *o = &pg->opts[i];
        bool sel = s_inside && i == pg->sel;
        if (sel) hud_text(fb, w, h, x0 + 1, y, ">", C_YEL);
        hud_text(fb, w, h, x0 + 8, y, o->label, sel ? C_YEL : C_WHITE);
        if (o->value && o->nchoices > 0){
            int v = *o->value; if (v < 0) v = 0; if (v >= o->nchoices) v = o->nchoices - 1;
            char buf[48]; snprintf(buf, sizeof buf, "%s%s%s", v > 0 ? "< " : "  ", o->choices[v], v < o->nchoices - 1 ? " >" : "  ");
            hud_text(fb, w, h, x1 - 2 - 6 * (int)strlen(buf), y + (size[i] == two ? 9 : 0), buf, sel ? C_YEL : C_CYAN);
        }
        y += size[i];
    }
    if (first > 0) more(fb, w, h, x1 - 4, y0 - 5, false);
    if (i < n) more(fb, w, h, x1 - 4, bottom - 4, true);
    if (help){
        fill(fb, w, h, x0, bottom + 1, x1, bottom + 2, C_DIM, false);
        if (s_inside && pg->sel < n) text_wrapped(fb, w, h, x0 + 2, bottom + 6, (bw - 4) / 6, 3, pg->opts[pg->sel].help, C_GREY);
    }
}
static void footer(uint32_t *fb, int w, int h, int x, int y, const char *t){
    hud_text(fb, w, h, x, y, t, C_GREY);
}
static void draw_menu(uint32_t *fb, int w, int h){
    int rows[MAX_PAGES + 2], n = menu_rows(rows);
    if (s_row < 0 || s_row >= n) s_row = 0;
    int id = rows[s_row];
    HudPage *pg = id >= 0 ? &s_pages[id] : NULL;
    bool big = w < 320;                                  /* drawn into the frame itself (no hi-res layers) */
    int longest = 9;                                     /* "QUIT GAME" */
    for (int i = 0; i < s_npages; i++){ int l = (int)strlen(s_pages[i].name); if (l > longest) longest = l; }
    int mw = longest * 6 + (big ? 16 : 26), bx = 8 + mw + 4, bw = w - 8 - bx, bottom = h - 18;
    bool fits = bw - 8 >= 232;                           /* the game pages are laid out for this width */
    s_preview = false;
    if (s_inside && pg && pg->draw && (pg->map || (!fits && !pg->in_box))){       /* the whole screen */
        box(fb, w, h, 8, 8, w - 8, h - 8, C_CYAN);
        pg->draw(fb, w, h, 12, 13, w - 12, h - 21);
        footer(fb, w, h, 14, h - 18, "B BACK   L1 CLOSE");
        return;
    }
    box(fb, w, h, 8, 8, 8 + mw, bottom, C_CYAN);
    int step = (bottom - 8 - 10) / n; if (step > (big ? 16 : 20)) step = big ? 16 : 20;
    for (int r = 0, y = 15; r < n; r++, y += step){
        const char *name = rows[r] == ROW_RESUME ? "RESUME" : rows[r] == ROW_QUIT ? "QUIT GAME" : s_pages[rows[r]].name;
        bool sel = r == s_row;
        if (sel) fill(fb, w, h, 11, y - 3, 8 + mw - 3, y + 10, s_inside ? 0xFF26345Cu : 0xFF3A4A80u, false);
        if (sel && !s_inside) hud_text(fb, w, h, 12, y, ">", C_YEL);
        hud_text(fb, w, h, big ? 19 : 22, y, name, sel ? C_YEL : C_WHITE);
    }
    box(fb, w, h, bx, 8, bx + bw, bottom, s_inside ? C_CYAN : C_DIM);
    int cx0 = bx + 6, cx1 = bx + bw - 6, cy0 = 30, cy1 = bottom - 5, cols = (cx1 - cx0) / 6;
    if (id == ROW_RESUME){
        char title[64]; snprintf(title, sizeof title, "%s", s_title);
        char *dash = strstr(title, " - "); if (dash) *dash = 0;
        int y = 16;
        if (s_logo){
            hud_draw_logo(fb, w, h, HUD_SPACE_GAME, (float)cx0, 16.f, (float)(cx1 - cx0), big ? 40.f : 64.f, true);
            y = 16 + (big ? 46 : 74);
        } else { y = text_wrapped(fb, w, h, cx0, y, cols, 2, title, C_CYAN) + 8; }
        text_wrapped(fb, w, h, cx0, y, cols, 4, "Close the menu and continue playing.", C_GREY);
    } else {
        const char *name = id == ROW_QUIT ? "QUIT GAME" : pg->name;
        hud_text(fb, w, h, cx0, 14, name, C_CYAN);
        fill(fb, w, h, cx0, 25, cx1, 26, C_DIM, false);
        if (id == ROW_QUIT)
            text_wrapped(fb, w, h, cx0, cy0, cols, 6, "Leave the game. You are asked once more before it quits.", C_GREY);
        else if (!pg->draw) options_draw(fb, w, h, pg, cx0, cy0 + 2, cx1, cy1);
        else if (fits || pg->in_box){
            s_preview = !s_inside;
            pg->draw(fb, w, h, bx + 4, cy0, bx + bw - 4, s_preview && pg->key ? cy1 - 11 : cy1);
            if (s_preview && pg->key) footer(fb, w, h, cx0, cy1 - 7, pg->map ? "A  FULL SCREEN MAP" : "A  OPEN");
            s_preview = false;
        } else text_wrapped(fb, w, h, cx0, cy0 + 2, cols, 3, "A  OPEN", C_GREY);
    }
    const char *hint = !s_inside ? (big ? "A OPEN   B CLOSE" : "UP/DOWN SELECT   A OPEN   B OR L1 CLOSE")
                     : pg && pg->draw ? "B BACK   L1 CLOSE"
                     : big ? "LEFT/RIGHT CHANGE   B BACK" : "UP/DOWN SELECT   LEFT/RIGHT CHANGE   B BACK";
    fill(fb, w, h, 8, h - 16, w - 8, h - 5, C_BOX, false);
    footer(fb, w, h, 12, h - 14, hint);
}

/* the menu canvas: finer than the game picture (1.5 x) */
#define CANVAS_MAX (384 * 288)
static uint32_t s_canvas[CANVAS_MAX];
void hud_draw(uint32_t *fb, int w, int h){
    if (!s_open) return;
    if (!s_hires){ draw_menu(fb, w, h); return; }        /* headless / GPU path: straight into the frame */
    int vw = s_view_w ? s_view_w : w, vh = s_view_h ? s_view_h : h;
    int cw = vw * 3 / 2, ch = vh * 3 / 2;
    if (cw * ch > CANVAS_MAX){ cw = vw; ch = vh; }
    for (int i = 0; i < cw * ch; i++) s_canvas[i] = 0xC0000000u;          /* the game dimmed behind (margins only) */
    static uint32_t gen = 1000;
    hud_image_alpha(HUD_SPACE_GAME, (float)s_view_x, (float)s_view_y, (float)vw, (float)vh, s_canvas, cw, ch, ++gen);
    s_xf = true; s_vx = (float)s_view_x; s_vy = (float)s_view_y; s_ks = (float)vw / (float)cw;
    draw_menu(s_canvas, cw, ch);
    s_xf = false;
}
