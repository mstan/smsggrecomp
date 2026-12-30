/* Visual Remix adapter against a recording core defined here, with the real
 * VDP renderer. Checks what the adapter hands to a core: nothing while
 * inactive, the picture's planes and sprites for the native picture, no stale
 * list for anything else, and the device-loss path. No ROM, window or audio. */
#undef NDEBUG
#include "sms_remix.h"
#include "recomp_remix_api.h"
#include "video/sms_vdp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures;
#define CHECK(cond) do { if (!(cond)) { g_failures++; printf("FAIL %d: %s\n", __LINE__, #cond); } } while (0)

/* ---- recording core ---- */
struct RrmxContext { int live; };
static struct RrmxContext spy_context;
static struct {
    int creates, destroys, frames, layer_calls, sprite_calls;
    RrmxCreateDesc desc;
    char engine[32], platform[32], game_id[64], display_name[64], root[256], entry[64];
    size_t layer_count, sprite_count;
    bool layers_null, sprites_null;
    RrmxLayer2D layers[RECOMP_REMIX_MAX_LAYERS];
    uint32_t layer_pixels[RECOMP_REMIX_MAX_LAYERS][SMS_SCREEN_W * SMS_SCREEN_H];
    RrmxSprite2D sprites[RECOMP_REMIX_MAX_SPRITES];
    uint32_t sprite_pixels[RECOMP_REMIX_MAX_SPRITES][8 * 16];
    int frame_w, frame_h;
    size_t frame_stride;
    uint32_t frame_sum;
    /* behavior */
    bool scribble, scale, lose_device, produce_nothing, fail_create;
    uint32_t scaled[2 * SMS_SCREEN_W * 2 * SMS_SCREEN_H];
    int out_w, out_h;
    const uint32_t *borrowed;
} spy;

uint32_t rrmx_api_version(void){ return RECOMP_REMIX_API_VERSION; }
void rrmx_api_get_build_info(RrmxBuildInfo *out){
    memset(out, 0, sizeof *out);
    out->api_version = RECOMP_REMIX_API_VERSION; out->core_present = true; out->platform_supported = true;
    out->core_version = "spy"; out->version_tag = "spy-core-1"; out->default_backend = "spy";
}
bool rrmx_api_core_present(void){ return true; }
bool rrmx_api_platform_supported(char *b, size_t n){ if (b && n) b[0] = 0; return true; }
RrmxStatus rrmx_api_create(const RrmxCreateDesc *desc, RrmxContext **out, char *err, size_t cap){
    spy.creates++;
    spy.desc = *desc;
    snprintf(spy.engine, sizeof spy.engine, "%s", desc->engine);
    snprintf(spy.platform, sizeof spy.platform, "%s", desc->platform);
    snprintf(spy.game_id, sizeof spy.game_id, "%s", desc->game_id);
    snprintf(spy.display_name, sizeof spy.display_name, "%s", desc->display_name);
    snprintf(spy.root, sizeof spy.root, "%s", desc->package_root);
    snprintf(spy.entry, sizeof spy.entry, "%s", desc->entry_file ? desc->entry_file : "");
    if (spy.fail_create){ *out = NULL; snprintf(err, cap, "spy refused"); return RRMX_STATUS_PACKAGE_INVALID; }
    spy_context.live = 1; *out = &spy_context; return RRMX_STATUS_OK;
}
void rrmx_api_destroy(RrmxContext *ctx){
    spy.destroys++; ctx->live = 0;
    /* The host must still own what it lent when the context goes away. */
    if (spy.borrowed){ volatile uint32_t touch = spy.borrowed[0]; (void)touch; }
    spy.borrowed = NULL;
}
void rrmx_api_submit_layers_2d(RrmxContext *ctx, const RrmxLayer2D *layers, size_t count){
    (void)ctx; spy.layer_calls++; spy.layer_count = count; spy.layers_null = layers == NULL;
    for (size_t i = 0; i < count && i < RECOMP_REMIX_MAX_LAYERS; i++){
        spy.layers[i] = layers[i];
        memset(spy.layer_pixels[i], 0, sizeof spy.layer_pixels[i]);
        for (int y = 0; y < layers[i].height; y++)
            memcpy(&spy.layer_pixels[i][y * SMS_SCREEN_W], layers[i].pixels_argb + (size_t)y * layers[i].stride_pixels,
                   (size_t)layers[i].width * 4);
        spy.borrowed = layers[i].pixels_argb;
    }
}
void rrmx_api_submit_sprites_2d(RrmxContext *ctx, const RrmxSprite2D *sprites, size_t count){
    (void)ctx; spy.sprite_calls++; spy.sprite_count = count; spy.sprites_null = sprites == NULL;
    for (size_t i = 0; i < count && i < RECOMP_REMIX_MAX_SPRITES; i++){
        spy.sprites[i] = sprites[i];
        memcpy(spy.sprite_pixels[i], sprites[i].pixels_argb, (size_t)sprites[i].w * sprites[i].h * 4);
    }
}
void rrmx_api_submit_frame_3d(RrmxContext *ctx, const RrmxFrame3D *frame){ (void)ctx; (void)frame; CHECK(!"3D submitted"); }
bool rrmx_api_on_frame_argb(RrmxContext *ctx, uint32_t *pixels, size_t stride, int w, int h){
    (void)ctx; spy.frames++; spy.frame_w = w; spy.frame_h = h; spy.frame_stride = stride; spy.frame_sum = 0;
    spy.out_w = spy.out_h = 0;
    for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) spy.frame_sum = spy.frame_sum * 31u + pixels[(size_t)y * stride + x];
    if (spy.lose_device || spy.produce_nothing) return false;
    if (spy.scribble) for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) pixels[(size_t)y * stride + x] ^= 0x00ffffffu;
    if (spy.scale){
        spy.out_w = w * 2; spy.out_h = h * 2;
        for (int y = 0; y < spy.out_h; y++) for (int x = 0; x < spy.out_w; x++)
            spy.scaled[(size_t)y * spy.out_w + x] = pixels[(size_t)(y / 2) * stride + x / 2];
    }
    return true;
}
bool rrmx_api_get_output_frame_argb(const RrmxContext *ctx, const uint32_t **p, int *w, int *h, int *scale){
    (void)ctx; if (!spy.out_w) return false;
    *p = spy.scaled; *w = spy.out_w; *h = spy.out_h; if (scale) *scale = 2; return true;
}
bool rrmx_api_has_active_overrides(const RrmxContext *ctx){ return ctx != NULL; }
const char *rrmx_api_active_backend_name(const RrmxContext *ctx){ (void)ctx; return spy.lose_device ? "none" : "spy"; }
const char *rrmx_api_status_message(RrmxStatus status){ (void)status; return "spy status"; }

/* ---- helpers ---- */
static const char *kLog = "visual_remix_capture_stderr.txt";
static char log_text[8192];
static const char *read_log(void){
    fflush(stderr);
    FILE *f = fopen(kLog, "rb"); size_t n = f ? fread(log_text, 1, sizeof log_text - 1, f) : 0;
    if (f) fclose(f);
    log_text[n] = 0; return log_text;
}
static int count_of(const char *text, const char *what){
    int n = 0; for (const char *p = strstr(text, what); p; p = strstr(p + 1, what)) n++; return n;
}

static uint32_t fb[SMS_SCREEN_W * SMS_SCREEN_H], fb_copy[SMS_SCREEN_W * SMS_SCREEN_H];
static unsigned rng_state = 12345;
static unsigned rng(void){ rng_state = rng_state * 1103515245u + 12345u; return (rng_state >> 16) & 0x7fff; }

enum { SAT = 0x3f00, NAMES = 0x3800 };
static void put_sprite(int i, int y, int x, int tile){
    g_vdp.vram[SAT + i] = (uint8_t)(y - 1);
    g_vdp.vram[SAT + 128 + i * 2] = (uint8_t)x;
    g_vdp.vram[SAT + 129 + i * 2] = (uint8_t)tile;
}
static void end_sprites(int i){ g_vdp.vram[SAT + i] = 0xd0; }

/* A busy scene: random tiles, flips, both palettes, priority tiles, scroll. */
static void build_scene(bool is_gg, unsigned seed){
    vdp_reset(is_gg);
    rng_state = seed;
    for (int i = 32; i < NAMES; i++) g_vdp.vram[i] = (uint8_t)rng();      /* tile 0 stays blank */
    for (int i = 0; i < 32 * 28; i++){
        unsigned entry = rng() & 0x1fff;
        if ((entry & 0x1ff) >= 448) entry &= ~0x100u;
        if (i % 7 == 0) entry &= ~0x1ffu;                                   /* some blank tiles */
        g_vdp.vram[NAMES + i * 2] = (uint8_t)entry; g_vdp.vram[NAMES + i * 2 + 1] = (uint8_t)(entry >> 8);
    }
    for (int i = 0; i < 64; i++) g_vdp.cram[i] = (uint8_t)(is_gg ? rng() : (rng() & 0x3f));
    if (!is_gg) for (int i = 32; i < 64; i++) g_vdp.cram[i] = 0;
    g_vdp.reg[0] = 0; g_vdp.reg[1] = 0x40; g_vdp.reg[2] = 0xff; g_vdp.reg[5] = 0xff; g_vdp.reg[6] = 0xfb;
    g_vdp.reg[7] = 3; g_vdp.reg[8] = 37; g_vdp.reg[9] = 13;
    put_sprite(0, 40, 60, 20);
    put_sprite(1, 44, 64, 21);      /* overlaps sprite 0 */
    put_sprite(2, 100, 252, 22);    /* runs off the right edge */
    put_sprite(3, 188, 120, 23);    /* runs off the bottom */
    put_sprite(4, 80, 90, 0);       /* blank art: not listed */
    put_sprite(5, 230, 30, 24);     /* below the screen */
    put_sprite(6, 30, 52, 25);      /* Game Gear window edge */
    put_sprite(7, 10, 10, 26);      /* outside the Game Gear window */
    put_sprite(8, 90, 100, 20);     /* same art as sprite 0 */
    end_sprites(9);
    put_sprite(10, 60, 60, 27);     /* after the terminator: never drawn */
}

/* Independent of the adapter and of the frame jobs: straight from VRAM. */
static unsigned vram_pixel(int tile, int px, int py){
    const uint8_t *p = &g_vdp.vram[(tile * 32 + py * 4) & 0x3fff]; int bit = 7 - px;
    return ((p[0] >> bit) & 1u) | (((p[1] >> bit) & 1u) << 1) | (((p[2] >> bit) & 1u) << 2) | (((p[3] >> bit) & 1u) << 3);
}
static uint32_t palette_argb(int idx){
    if (g_vdp.is_gg){
        unsigned lo = g_vdp.cram[idx * 2], hi = g_vdp.cram[idx * 2 + 1];
        unsigned r = lo & 15, g = lo >> 4, b = hi & 15;
        return 0xff000000u | (r * 17) << 16 | (g * 17) << 8 | (b * 17);
    }
    unsigned c = g_vdp.cram[idx & 31];
    return 0xff000000u | ((c & 3) * 85) << 16 | (((c >> 2) & 3) * 85) << 8 | (((c >> 4) & 3) * 85);
}

typedef struct { int x, y, w, h, tile; uint64_t hash; uint32_t pixels[8 * 16]; } Expected;
static int expect_sprites(Expected *out, int cx, int cy, int cw, int ch){
    int n = 0, sh = (g_vdp.reg[1] & 2) ? 16 : 8, shift = (g_vdp.reg[0] & 8) ? 8 : 0, base = (g_vdp.reg[6] & 4) ? 256 : 0;
    for (int i = 0; i < 64; i++){
        int raw = g_vdp.vram[SAT + i]; if (raw == 0xd0) break;
        int sy = (raw + 1) & 255, sx = g_vdp.vram[SAT + 128 + i * 2] - shift, tile = g_vdp.vram[SAT + 129 + i * 2];
        if (sh == 16) tile &= 0xfe;
        tile += base;
        if (sx + 8 <= cx || sx >= cx + cw || sy + sh <= cy || sy >= cy + ch || sx + 8 <= 0) continue;
        Expected e; memset(&e, 0, sizeof e);
        e.x = sx - cx; e.y = sy - cy; e.w = 8; e.h = sh; e.tile = tile;
        uint64_t hash = 14695981039346656037ull;
        hash ^= 8u; hash *= 1099511628211ull; hash ^= (uint64_t)sh; hash *= 1099511628211ull;
        bool any = false;
        for (int ry = 0; ry < sh; ry++) for (int rx = 0; rx < 8; rx++){
            unsigned c = vram_pixel(tile + (ry >> 3), rx, ry & 7);
            hash ^= (uint64_t)(c + 1u); hash *= 1099511628211ull;
            e.pixels[ry * 8 + rx] = c ? palette_argb(16 + (int)c) : 0;
            if (c) any = true;
        }
        e.hash = hash;
        if (any) out[n++] = e;
    }
    return n;
}

static bool run_frame(int cx, int cy, int cw, int ch, const uint32_t **out, int *w, int *h){
    vdp_render_frame(fb);
    memcpy(fb_copy, fb, sizeof fb);
    bool ok = sms_remix_frame(fb, SMS_SCREEN_W, SMS_SCREEN_H, cx, cy, cw, ch, out, w, h);
    CHECK(!memcmp(fb, fb_copy, sizeof fb));        /* the input picture is read-only */
    return ok;
}

/* The three planes rebuild the real picture exactly, and the sprite list is
 * the picture's sprites. */
static void check_scene(int cx, int cy, int cw, int ch){
    const uint32_t *out = NULL; int w = 0, h = 0;
    int layer_calls = spy.layer_calls, sprite_calls = spy.sprite_calls;
    CHECK(run_frame(cx, cy, cw, ch, &out, &w, &h));
    CHECK(spy.layer_calls == layer_calls + 1 && spy.sprite_calls == sprite_calls + 1);
    CHECK(spy.frame_w == cw && spy.frame_h == ch && spy.frame_stride == (size_t)cw);
    CHECK(w == cw && h == ch && out != NULL);
    CHECK(spy.layer_count == 3);
    if (spy.layer_count != 3) return;
    CHECK(spy.layers[0].layer_id == 0 && spy.layers[1].layer_id == 1 && spy.layers[2].layer_id == 4);
    CHECK(spy.layers[0].z_plane == 0 && spy.layers[1].z_plane == 2 && spy.layers[2].z_plane == 3);
    CHECK(spy.layers[0].scroll_x == ((256 - g_vdp.reg[8]) & 255) && spy.layers[0].scroll_y == g_vdp.reg[9]);
    CHECK(spy.layers[2].scroll_x == 0 && spy.layers[2].scroll_y == 0);
    bool display = (g_vdp.reg[1] & 0x40) != 0;
    int wrong = 0, both = 0, holes = 0, fronts = 0, objs = 0, hidden = 0;
    for (int i = 0; i < 3; i++){
        CHECK(spy.layers[i].width == cw && spy.layers[i].height == ch && spy.layers[i].tile_grid == NULL);
        CHECK(spy.layers[i].stride_pixels >= (size_t)cw);
    }
    for (int y = 0; y < ch; y++) for (int x = 0; x < cw; x++){
        uint32_t back = spy.layer_pixels[0][y * SMS_SCREEN_W + x], front = spy.layer_pixels[1][y * SMS_SCREEN_W + x];
        uint32_t obj = spy.layer_pixels[2][y * SMS_SCREEN_W + x];
        uint32_t shown = fb[(cy + y) * SMS_SCREEN_W + cx + x];
        if (back && front) both++;
        if (display && !back && !front) holes++;
        if (front) fronts++;
        if (obj) objs++;
        if (obj && front) hidden++;
        uint32_t want = front ? front : obj ? obj : back;
        if (display ? want != shown : (back || front || obj)) wrong++;
    }
    CHECK(wrong == 0 && both == 0 && holes == 0);
    if (display){ CHECK(fronts > 0 && objs > 0 && hidden > 0); }   /* the scene exercises every case */

    static Expected expected[64];
    int n = display ? expect_sprites(expected, cx, cy, cw, ch) : 0;
    CHECK(spy.sprite_count == (size_t)n);
    CHECK(spy.sprites_null == (n == 0));
    for (int i = 0; i < n && (size_t)i < spy.sprite_count; i++){
        const RrmxSprite2D *s = &spy.sprites[i];
        CHECK(s->x == expected[i].x && s->y == expected[i].y && s->w == 8 && s->h == expected[i].h);
        CHECK(s->tile_id == expected[i].tile && s->palette_id == 1 && s->priority == 0);
        CHECK(!s->hflip && !s->vflip && !s->is_hud);
        CHECK(s->hash64 == expected[i].hash);
        CHECK(!memcmp(spy.sprite_pixels[i], expected[i].pixels, (size_t)8 * expected[i].h * 4));
        /* Where nothing covers it, the listed art is what the picture shows. */
        for (int ry = 0; ry < s->h; ry++) for (int rx = 0; rx < 8; rx++){
            int x = s->x + rx, y = s->y + ry;
            if (x < 0 || y < 0 || x >= cw || y >= ch) continue;
            uint32_t art = spy.sprite_pixels[i][ry * 8 + rx];
            if (art && spy.layer_pixels[2][y * SMS_SCREEN_W + x] == art && !spy.layer_pixels[1][y * SMS_SCREEN_W + x])
                CHECK(fb[(cy + y) * SMS_SCREEN_W + cx + x] == art);
        }
    }
}

static int observed;
static void my_observer(int kind, uint16_t addr, uint8_t value){ (void)kind; (void)addr; (void)value; observed++; }

int main(void){
    if (!freopen(kLog, "w", stderr)) return 2;
    const uint32_t *out = (const uint32_t *)1; int w = 7, h = 7;

    /* Nothing enabled: one null check, no core call, no log line. */
    build_scene(false, 1);
    vdp_set_write_observer(my_observer);
    CHECK(!sms_remix_active());
    CHECK(!run_frame(0, 0, 256, 192, &out, &w, &h));
    CHECK(w == 7 && h == 7 && out == (const uint32_t *)1);
    CHECK(sms_remix_package_hook(NULL, NULL) == 1);     /* "no enabled package" */
    sms_remix_enter_network_match(); sms_remix_picture_unavailable(); sms_remix_shutdown();
    CHECK(spy.creates == 0 && spy.frames == 0 && spy.layer_calls == 0 && spy.sprite_calls == 0);
    CHECK(read_log()[0] == 0);

    /* A refused package: one line, inactive. */
    sms_remix_set_identity("example-game-us", "Example Game");
    spy.fail_create = true;
    CHECK(sms_remix_package_hook(NULL, "some/root") == 1);
    CHECK(!sms_remix_active() && spy.creates == 1);
    CHECK(count_of(read_log(), "[smsgg_remix] package disabled: spy refused\n") == 1 && count_of(read_log(), "\n") == 1);
    spy.fail_create = false;

    /* Enabled. */
    CHECK(sms_remix_package_hook(NULL, "some/root") == 1);
    CHECK(sms_remix_active() && spy.creates == 2);
    CHECK(spy.desc.api_version == RECOMP_REMIX_API_VERSION && spy.desc.mode == RECOMP_REMIX_MODE_2D);
    CHECK(spy.desc.preferred_backend == RRMX_BACKEND_AUTO);
    CHECK(!strcmp(spy.engine, "smsggrecomp") && !strcmp(spy.platform, "smsgg"));
    CHECK(!strcmp(spy.game_id, "example-game-us") && !strcmp(spy.display_name, "Example Game"));
    CHECK(!strcmp(spy.root, "some/root") && !strcmp(spy.entry, "remix.json"));

    /* Master System picture, several register setups. */
    check_scene(0, 0, 256, 192);
    g_vdp.reg[0] = 0x20;                      /* masked left column */
    check_scene(0, 0, 256, 192);
    g_vdp.reg[0] = 0x08 | 0x40 | 0x80;        /* early sprite clock, scroll locks */
    check_scene(0, 0, 256, 192);
    g_vdp.reg[1] = 0x42;                      /* 8x16 sprites */
    check_scene(0, 0, 256, 192);
    g_vdp.reg[6] = 0xff;                      /* second sprite pattern bank */
    put_sprite(0, 40, 60, 0x40); put_sprite(1, 44, 64, 0x42);
    check_scene(0, 0, 256, 192);
    build_scene(false, 77);
    check_scene(0, 0, 256, 192);

    /* The same art in two table slots hashes alike; different art does not. */
    CHECK(spy.sprite_count >= 4);
    CHECK(spy.sprites[0].hash64 == spy.sprites[spy.sprite_count - 1].hash64);
    CHECK(spy.sprites[0].hash64 != spy.sprites[1].hash64);

    /* Game Gear: the 160x144 window, positions relative to it. */
    build_scene(true, 5);
    check_scene(48, 24, 160, 144);
    CHECK(spy.sprite_count > 0 && spy.sprite_count < 6);
    /* The full 256x192 picture of a Game Gear machine is native too. */
    check_scene(0, 0, 256, 192);
    /* The Game Gear window on a Master System machine is not. */
    build_scene(false, 5);
    CHECK(run_frame(48, 24, 160, 144, &out, &w, &h));
    CHECK(spy.layer_count == 0 && spy.layers_null && spy.sprite_count == 0 && spy.sprites_null);

    /* Any other picture is a plain frame: the lists are cleared, not stale. */
    check_scene(0, 0, 256, 192);
    CHECK(spy.layer_count == 3 && spy.sprite_count > 0);
    CHECK(run_frame(8, 8, 240, 176, &out, &w, &h));
    CHECK(spy.layer_count == 0 && spy.layers_null && spy.sprite_count == 0 && spy.sprites_null);
    CHECK(spy.frame_w == 240 && spy.frame_h == 176 && w == 240 && h == 176);
    {
        static uint32_t wide[320 * 200];
        for (int i = 0; i < 320 * 200; i++) wide[i] = 0xff000000u | (unsigned)i;
        check_scene(0, 0, 256, 192);
        CHECK(sms_remix_frame(wide, 320, 200, 0, 0, 320, 200, &out, &w, &h));
        CHECK(spy.layer_count == 0 && spy.sprite_count == 0 && w == 320 && h == 200);
        CHECK(out[319 + 199 * 320] == wide[319 + 199 * 320]);
        /* Refused input never reaches the core. */
        int frames = spy.frames;
        CHECK(!sms_remix_frame(NULL, 256, 192, 0, 0, 256, 192, &out, &w, &h));
        CHECK(!sms_remix_frame(wide, 320, 200, 100, 0, 256, 192, &out, &w, &h));
        CHECK(!sms_remix_frame(wide, 320, 200, 0, 0, 0, 192, &out, &w, &h));
        CHECK(!sms_remix_frame(wide, 320, 200, 0, 0, 320, 200, NULL, &w, &h));
        CHECK(spy.frames == frames);
    }

    /* A sprite table rewritten after the picture was drawn (the game already
     * prepared the next frame): no sprite list, the planes still stand. */
    build_scene(false, 9);
    vdp_render_frame(fb);
    {
        VdpFrameJob *frozen = (VdpFrameJob *)malloc(sizeof *frozen);
        memcpy(frozen, vdp_frame_jobs(), sizeof *frozen);
        put_sprite(0, 41, 60, 20);
        vdp_enable_raster(true);                    /* the jobs now stay as drawn */
        CHECK(!memcmp(frozen, vdp_frame_jobs(), sizeof *frozen));
        CHECK(sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
        CHECK(spy.sprite_count == 0 && spy.sprites_null && spy.layer_count == 3);
        put_sprite(0, 40, 60, 20); g_vdp.vram[SAT + 128] ^= 1;      /* x moved instead */
        CHECK(sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
        CHECK(spy.sprite_count == 0 && spy.layer_count == 3);
        g_vdp.vram[SAT + 128] ^= 1;
        g_vdp.vram[20 * 32 + 3] ^= 0x10;                            /* art changed */
        CHECK(sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
        CHECK(spy.sprite_count == 0 && spy.layer_count == 3);
        g_vdp.vram[20 * 32 + 3] ^= 0x10;
        CHECK(sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
        CHECK(spy.sprite_count > 0);

        /* The same, with the copy the runner takes after the last visible
         * line: the list is the presented picture's, whatever came after. */
        size_t count = spy.sprite_count; int x0 = spy.sprites[0].x, y0 = spy.sprites[0].y;
        uint64_t hash0 = spy.sprites[0].hash64; int scroll = spy.layers[0].scroll_x;
        sms_remix_end_of_picture();
        put_sprite(0, 141, 60, 20); end_sprites(1);
        g_vdp.vram[20 * 32 + 3] ^= 0x10;
        g_vdp.reg[8] ^= 0x15;
        for (int again = 0; again < 2; again++){    /* presented twice, as when paused */
            CHECK(sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
            CHECK(spy.sprite_count == count && spy.layer_count == 3 && spy.layers[0].scroll_x == scroll);
            CHECK(spy.sprites[0].x == x0 && spy.sprites[0].y == y0 && spy.sprites[0].hash64 == hash0);
        }
        vdp_enable_raster(false);
        /* A copy of another picture is never used. */
        build_scene(false, 9);
        put_sprite(0, 44, 64, 20);
        CHECK(run_frame(0, 0, 256, 192, &out, &w, &h));
        CHECK(spy.sprite_count == count && spy.sprites[0].x == x0 + 4 && spy.sprites[0].y == y0 + 4);
        free(frozen);
    }

    /* Display off: backdrop only, every plane empty, no sprites. */
    build_scene(false, 3);
    g_vdp.reg[1] = 0;
    check_scene(0, 0, 256, 192);

    /* The core may change its copy in place; the engine's picture is not it. */
    build_scene(false, 4);
    spy.scribble = true;
    CHECK(run_frame(0, 0, 256, 192, &out, &w, &h));
    CHECK(out != fb && w == 256 && h == 192 && out[1000] == (fb[1000] ^ 0x00ffffffu));
    spy.scribble = false;
    /* Same input, same frame handed over. */
    { uint32_t sum = spy.frame_sum; CHECK(run_frame(0, 0, 256, 192, &out, &w, &h)); CHECK(spy.frame_sum == sum && out[1000] == fb[1000]); }
    /* A larger picture from the core is passed on. */
    spy.scale = true;
    CHECK(run_frame(0, 0, 256, 192, &out, &w, &h));
    CHECK(w == 512 && h == 384 && out == spy.scaled && out[511 + 383 * 512] == fb[255 + 191 * 256]);
    spy.scale = false;
    /* A core that produced nothing this frame: ordinary presentation, still active. */
    spy.produce_nothing = true;
    CHECK(!run_frame(0, 0, 256, 192, &out, &w, &h));
    CHECK(sms_remix_active());
    spy.produce_nothing = false;

    /* The VDP's own write observer was never displaced. */
    observed = 0;
    vdp_control_write(0x12); vdp_control_write(0x87);
    CHECK(observed == 1);

    /* Version text gains the core tag only because this core reports one. */
    { char text[64] = ""; CHECK(!strcmp(sms_remix_version_text("1.2.3", text, sizeof text), "1.2.3+spy-core-1")); }

    /* Device loss: one line, the context is destroyed, play continues. */
    CHECK(count_of(read_log(), "\n") == 1);
    int destroys = spy.destroys, frames = spy.frames;
    spy.lose_device = true;
    CHECK(!run_frame(0, 0, 256, 192, &out, &w, &h));
    CHECK(!sms_remix_active() && spy.destroys == destroys + 1 && spy.frames == frames + 1);
    CHECK(!run_frame(0, 0, 256, 192, &out, &w, &h));
    CHECK(!run_frame(0, 0, 256, 192, &out, &w, &h));
    CHECK(spy.frames == frames + 1 && spy.destroys == destroys + 1);
    CHECK(count_of(read_log(), "[smsgg_remix] Visual Remix disabled after GPU device loss. Running normally.\n") == 1);
    CHECK(count_of(read_log(), "\n") == 2);
    spy.lose_device = false;

    /* A network match and a GPU-drawn picture each end an active remix. */
    CHECK(sms_remix_package_hook(NULL, "some/root") == 1 && sms_remix_active());
    destroys = spy.destroys;
    sms_remix_enter_network_match();
    CHECK(!sms_remix_active() && spy.destroys == destroys + 1);
    CHECK(!run_frame(0, 0, 256, 192, &out, &w, &h));
    CHECK(count_of(read_log(), "[smsgg_remix] Visual Remix is off during network matches. Running normally.\n") == 1);
    CHECK(sms_remix_package_hook(NULL, "some/root") == 1 && sms_remix_active());
    sms_remix_picture_unavailable();
    CHECK(!sms_remix_active() && count_of(read_log(), "\n") == 4);

    /* Disabling the package ends it quietly; activating twice replaces. */
    CHECK(sms_remix_package_hook(NULL, "some/root") == 1);
    CHECK(run_frame(0, 0, 256, 192, &out, &w, &h));
    destroys = spy.destroys;
    CHECK(sms_remix_package_hook(NULL, "other/root") == 1 && spy.destroys == destroys + 1 && sms_remix_active());
    CHECK(sms_remix_package_hook(NULL, NULL) == 1);
    CHECK(!sms_remix_active() && spy.destroys == destroys + 2);
    sms_remix_shutdown();
    CHECK(spy.destroys == destroys + 2 && spy.creates == spy.destroys + 1);   /* one create was refused */
    CHECK(count_of(read_log(), "\n") == 4);

    fflush(stderr);
    if (g_failures){ printf("%d check(s) failed\n", g_failures); return 1; }
    puts("visual_remix_capture: OK");
    return 0;
}
