/*
 * hud.h - in-game overlay menu (HUD) for recompiled games.
 *
 * Generic: a game's hook code (e.g. Common/PhantasyStar/ps_qol.c, from its on_post_reset hook)
 * registers options and pages; the runner draws them over the game with a built-in 5x7 font and
 * pauses the emulation while the menu is open. Layout: a vertical list (RESUME, the pages, QUIT
 * GAME) and the highlighted page in a box to its right; a map page takes the whole screen while
 * the player is inside it.
 *
 * Open / close: pad L1, keyboard F1. In the menu: D-pad / arrows, pad A / Z / Enter / Space confirm,
 * pad B / X / Esc / Backspace back, pad Start closes. Pad Select opens the map directly.
 * In a map: pad X / Y (Q / E) previous / next map, L2 / R2 (- / =) zoom out / in.
 * While playing: pad R1 (F2) side panel, R2 (Tab) fast forward, L2 x0.5, Start = the console's Pause
 * button (Game Gear: Start).
 *
 * With nothing registered the menu still has CONTROLS, so every game gets it.
 */
#ifndef SMSGG_HUD_H
#define SMSGG_HUD_H
#include <stdint.h>
#include <stdbool.h>

typedef struct {
    const char         *label;      /* shown left, upper-case recommended */
    const char *const  *choices;    /* value names shown right */
    int                 nchoices;
    int                *value;      /* index into choices, owned by the game */
    void              (*changed)(void);   /* called after *value changed (may be NULL) */
    const char         *help;       /* one or two sentences shown under the list (may be NULL) */
} HudOption;

/* Registration (call once, e.g. from on_post_reset). The arrays must stay valid. */
void hud_set_title(const char *title);                     /* shown on RESUME (up to " - ") */
void hud_set_options(const HudOption *opts, int n);        /* the GAMEPLAY page */
/* Called when the menu closes (e.g. to save the settings file). */
void hud_set_on_close(void (*on_close)(void));

/* Pages, listed in the order added (up to 12 with the engine's own CONTROLS).
 * Option page: a list of options, with its own selection (not listed while it has none).
 * Drawn page: `draw` paints the page body into the box (x0,y0)-(x1,y1) of the w x h canvas; while
 * the player is inside, `key` (may be NULL = view only) receives UP / DOWN / LEFT / RIGHT / SELECT /
 * PREV / NEXT / ZOOM_OUT / ZOOM_IN. BACK leaves the page unless its back function returns 1.
 * Map page: a drawn page that takes the whole screen and that pad Select opens. */
typedef void (*HudPageDraw)(uint32_t *fb, int w, int h, int x0, int y0, int x1, int y1);
void hud_add_page(const char *name, HudPageDraw draw, void (*key)(int key));
void hud_add_map_page(const char *name, HudPageDraw draw, void (*key)(int key), int (*back)(void));
void hud_set_page_back(const char *name, int (*back)(void));
void hud_add_option_page(const char *name, const HudOption *opts, int n);
bool hud_preview(void);   /* inside draw: only shown beside the list (leave out the key hints) */
/* Order of the list by page name ("GAMEPLAY" = hud_set_options); pages not named keep their order
 * after the named ones. */
void hud_set_page_order(const char *const *names, int n);
int  hud_page_index(const char *name);                /* page number for hud_set_open_page, -1 = none */
/* Called each time the menu opens: return the page to highlight (hud_page_index), or -1 to keep the
 * last one (e.g. Phantasy Star opens on MAP). */
void hud_set_open_page(int (*f)(void));

/* SCREEN BORDER: a black frame around the whole window picture, so text on the game's last line does
 * not sit on the screen's edge. The engine's own setting (display.ini beside the game), added to every
 * game's DISPLAY page (a game without one gets the page). */
void hud_border_load(void);                          /* host: before the window is made */
int  hud_border_px(void);                            /* frame width in game pixels, 0 = off */

/* Fast-forward (hold TAB or the pad's right trigger): the speed multiplier while it is
 * held (default 4; e.g. 0.5 = slow motion; the left trigger is always x0.5). A game may offer it as an option. */
void   hud_set_turbo_speed(double mult);
/* Extra buttons for game features beyond the SMS pad (held state, read by the game each frame;
 * not delivered while the menu is open): HUD_EXTRA_1 = pad X / key C, HUD_EXTRA_2 = pad Y / key V.
 * A game that uses them lists them with hud_set_shortcuts (CONTROLS page); pad X / Y then stop
 * doubling as buttons 1 / 2. */
enum { HUD_EXTRA_1 = 1, HUD_EXTRA_2 = 2 };
uint8_t hud_extra_buttons(void);
void    hud_set_extra_buttons(uint8_t mask);          /* host */
typedef struct { const char *pad, *what, *key; } HudShortcut;   /* pad <= 7, what <= 18, key <= 10 chars */
void hud_set_shortcuts(const HudShortcut *rows, int n);
bool hud_has_shortcuts(void);
double hud_turbo_speed(void);
/* Overlay over the game picture while the menu is closed (e.g. a status line "AUTO ATTACK: ON"):
 * the host copies each presented frame and calls `draw` on the copy (it may draw nothing). */
void hud_set_overlay(void (*draw)(uint32_t *fb, int w, int h));
bool hud_has_overlay(void);
void hud_draw_overlay(uint32_t *fb, int w, int h);    /* host */
/* Rectangle helper for pages (blend: 25% of what is below shows through). */
void hud_fill(uint32_t *fb, int w, int h, int x0, int y0, int x1, int y1, uint32_t argb, bool blend);

/* Host side. */
enum { HUD_KEY_UP, HUD_KEY_DOWN, HUD_KEY_LEFT, HUD_KEY_RIGHT,
       HUD_KEY_CLOSE,      /* close the whole menu (also used by pages, e.g. after a teleport) */
       HUD_KEY_TOGGLE,     /* open / close */
       HUD_KEY_SELECT,     /* confirm */
       HUD_KEY_BACK,       /* one level back, closes from the list */
       HUD_KEY_PREV, HUD_KEY_NEXT, HUD_KEY_ZOOM_OUT, HUD_KEY_ZOOM_IN,
       HUD_KEY_MAP };      /* open straight on the map (closes an open menu) */
bool hud_is_open(void);
void hud_key(int key);
void hud_draw(uint32_t *fb, int w, int h);           /* draw over an ARGB frame (window: as a layer) */
void hud_set_view(int x, int y, int w, int h);       /* host: the part of the frame on screen */
bool hud_take_quit_request(void);                    /* host: QUIT GAME was chosen */
void hud_set_start_is_start(bool gg);                /* host: CONTROLS names Start / Pause */
void hud_draw_quit_prompt(uint32_t *fb, int w, int h);   /* "QUIT THE GAME?" box (Esc, host_quit_asking) */
/* Draw `text` (5x7 font, 6 px advance) at (x,y) in `argb`; returns the end x. Usable by games
 * that want to draw their own panels. */
int  hud_text(uint32_t *fb, int w, int h, int x, int y, const char *text, uint32_t argb);
/* Same font scaled by `scale` (2 = 10x14 glyphs, 12 px advance). */
int  hud_text_scaled(uint32_t *fb, int w, int h, int x, int y, const char *text, uint32_t argb, int scale);

/* Side panel (widescreen layout, SDL window): when a game registers a panel and enables it, the
 * window becomes 16:9: the game picture (3x) on the left, an HUD_PANEL_W x HUD_PANEL_H ARGB image
 * drawn by `draw` on the right (redrawn every presented frame, also while the HUD is open). */
#define HUD_PANEL_W 256
#define HUD_PANEL_H 576
typedef void (*HudPanelDraw)(uint32_t *buf, int w, int h);
void hud_set_panel(HudPanelDraw draw);
void hud_set_panel_enabled(bool on);
bool hud_panel_active(void);                          /* registered and enabled */
/* Toggle the panel from a button (pad R1 / F2); `cb` (may be NULL) is told the new state so the
 * game can keep its own setting in step. */
void hud_toggle_panel(void);
void hud_set_on_panel_toggle(void (*cb)(bool on));
bool hud_has_panel(void);
void hud_panel_render(uint32_t *buf, int w, int h);   /* host: fill the panel image */

/* High-resolution layers: images and rectangles the SDL host draws at the window's REAL pixel
 * resolution on top of the scaled game picture (HUD_SPACE_GAME, framebuffer coordinates as passed
 * to hud_draw) or the side panel (HUD_SPACE_PANEL, panel coordinates). Use them for detailed
 * pictures (maps) that would lose detail in the 256-px frame / panel. Register them every frame
 * from a HUD page or panel draw; the host draws them on the next present, then forgets them.
 * Only when hud_hires() is true (SDL window); otherwise draw into the frame / panel as usual.
 *   image: ARGB pixels (iw x ih, must stay valid until the present), the source rectangle
 *          (sx, sy, sw, sh) is shown in the destination rectangle (x, y, w, h); with `wrap` the
 *          source repeats (sx/sy may be anywhere). `gen` must change whenever the pixels change
 *          (the host keeps a texture per image and only re-uploads then). Scaling: integer nearest
 *          + linear when enlarging (sharp pixels), area average when shrinking.
 *   rect:  filled rectangle, argb alpha < 255 blends. Drawn after all images of the same space. */
enum { HUD_SPACE_GAME, HUD_SPACE_PANEL };
bool hud_hires(void);
void hud_set_hires(bool on);                          /* host: hi-res layers are drawn */
void hud_image(int space, float x, float y, float w, float h, const uint32_t *img, int iw, int ih,
               int sx, int sy, int sw, int sh, bool wrap, uint32_t gen);
void hud_rect(int space, float x, float y, float w, float h, uint32_t argb);
/* image with transparency (straight alpha, e.g. a logo), whole image into (x, y, w, h) */
void hud_image_alpha(int space, float x, float y, float w, float h, const uint32_t *img, int iw, int ih, uint32_t gen);
/* marker: a filled square centred on (cx, cy) with a rim around it; r = half the square's size,
 * rim = rim width (both in `space` units). The host snaps the centre and both sizes to whole window
 * pixels (square at least 4 px, rim at least 1 px), so the rim is equally thick on all four sides. */
void hud_marker(int space, float cx, float cy, float r, float rim, uint32_t fill_argb, uint32_t rim_argb);
typedef struct {
    int space; float x, y, w, h;
    const uint32_t *img; int iw, ih, sx, sy, sw, sh; bool wrap; uint32_t gen;   /* img NULL = rect */
    uint32_t argb;
    bool marker; uint32_t rim_argb;                   /* hud_marker: x, y = centre, w = r, h = rim */
    bool alpha;                                       /* img has transparency (hud_image_alpha) */
} HudLayer;
const HudLayer *hud_layers(int *n);                   /* host: the queued layers, in order */
void hud_layers_clear(void);

/* Game logo: the user's "Images/<title> (logo).png" (see art.h), outlined; the HUD header shows
 * it in place of the game name. hud_set_logo takes ownership (malloc'ed ARGB, straight alpha). */
void hud_set_logo(uint32_t *img, int w, int h);
const uint32_t *hud_logo(int *w, int *h);             /* NULL = none */
/* Draw the logo fitted into (x, y, bw, bh) of `space` (never enlarged beyond its own size, vertically
 * centred, horizontally centred with `centre`, else left-aligned): a hi-res layer when available,
 * else blended into fb (the frame or panel buffer, fw x fh). Returns the drawn width (0 = no logo). */
float hud_draw_logo(uint32_t *fb, int fw, int fh, int space, float x, float y, float bw, float bh, bool centre);

#endif
