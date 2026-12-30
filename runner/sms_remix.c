/*
 * sms_remix.c - optional Visual Remix presentation adapter. See sms_remix.h.
 *
 * Hard rules kept here:
 *   - No dlopen / LoadLibrary, no search path, no environment variable.
 *   - Activated only by the content-mod runtime for an enabled package.
 *   - Presentation only, read-only inputs. The picture is described from the
 *     VDP's own immutable frame jobs (vdp_frame_jobs) and from a read of
 *     g_vdp; nothing here writes guest memory, advances a device, installs a
 *     VDP observer or is serialized.
 *   - With no remix package enabled: no log line, no allocation, and
 *     sms_remix_frame() is never reached past the caller's null check.
 */
#include "sms_remix.h"

#include "recomp_remix_api.h"
#include "video/sms_vdp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

_Static_assert(RECOMP_REMIX_API_VERSION_MAJOR == 1u && RECOMP_REMIX_API_VERSION_MINOR == 0u,
               "sms_remix.c requires recomp-remix-api v1.0.x");

#define LOG_PREFIX "[smsgg_remix] "
#define PLANE_PIXELS (SMS_SCREEN_W * SMS_SCREEN_H)
#define MAX_SPRITES 64
#define SPRITE_PIXELS (8 * 16)

/* Layer ids. The VDP has one background plane; its tiles carry a priority
 * bit that puts their non-zero pixels in front of sprites. The plane is
 * listed as two exclusive parts so the parts and the sprite plane rebuild
 * the picture exactly. */
enum { LAYER_BACK = 0, LAYER_FRONT = 1, LAYER_SPRITES = 4, LAYER_COUNT = 3 };

struct RrmxContext *g_sms_remix_context;

static char s_game_id[64], s_display_name[128];
/* One block: three planes, the sprite pixels, then the frame copy. */
static uint32_t *s_staging;
static uint32_t *s_frame;
static size_t s_frame_capacity;

/* What the sprites are read from. Games rewrite the sprite table and patterns
 * in vertical blank, before the picture is presented, so a copy is kept from
 * the end of the last visible line. */
typedef struct { uint8_t vram[sizeof g_vdp.vram], reg[sizeof g_vdp.reg]; } RemixTable;
static RemixTable s_picture_end, s_now;
static bool s_have_picture_end;
static const RemixTable *s_from = &s_now;

static void copy_table(RemixTable *t){
    memcpy(t->vram, g_vdp.vram, sizeof t->vram);
    memcpy(t->reg, g_vdp.reg, sizeof t->reg);
}
void sms_remix_end_of_picture(void){
    if (!g_sms_remix_context) return;
    copy_table(&s_picture_end);
    s_have_picture_end = true;
}

/* ---- the renderer's own decode rules (video/sms_vdp.c) ---- */
static unsigned row_pixel(uint32_t word, unsigned x){
    unsigned b = 7 - x;
    return ((word >> b) & 1) | (((word >> (b + 8)) & 1) << 1) |
           (((word >> (b + 16)) & 1) << 2) | (((word >> (b + 24)) & 1) << 3);
}
static uint32_t row_word(int tile, int py){
    const uint8_t *p = &s_from->vram[(tile * 32 + py * 4) & 0x3fff];
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static uint32_t sprite_color(const VdpLineJob *line, unsigned c){
    return line->word[100 + c / 4][c % 4];
}

/* Split the picture's frame jobs into its three planes. 0 is transparent;
 * every drawn pixel is opaque (0xFFRRGGBB). */
static void decode_planes(const VdpFrameJob *jobs, uint32_t *back, uint32_t *front, uint32_t *sprites){
    memset(back, 0, sizeof(uint32_t) * PLANE_PIXELS * LAYER_COUNT);
    for (int y = 0; y < SMS_SCREEN_H; y++){
        const VdpLineJob *j = &jobs->line[y];
        if (!j->word[104][1]) continue;          /* display off: backdrop only */
        size_t at = (size_t)y * SMS_SCREEN_W;
        for (int x = 0; x < SMS_SCREEN_W; x++, at++){
            const uint32_t *b = j->word[x / 8];
            unsigned u = (unsigned)(x & 7) + (b[2] >> 16), side = u >> 3;
            unsigned flags = b[2 + side], px = (u & 7) ^ ((flags & 0x200) ? 7 : 0);
            unsigned c = row_pixel(b[side], px), pal = (flags & 0x800) ? 16 : 0;
            uint32_t color = j->word[96 + (pal + c) / 4][(pal + c) % 4];
            if (j->word[104][3] && x < 8) color = j->word[104][0];   /* masked column */
            if ((flags & 0x1000) && c) front[at] = color; else back[at] = color;
            for (int s = (int)j->word[104][2] - 1; s >= 0; s--){
                const uint32_t *sp = j->word[32 + s];
                int dx = x - (int32_t)sp[1];
                if (dx < 0 || dx >= 8) continue;
                c = row_pixel(sp[0], (unsigned)dx);
                if (c){ sprites[at] = sprite_color(j, c); break; }
            }
        }
    }
}

/* The copy may belong to another picture, or a game may have written the
 * table while the picture was drawn. Rebuild each line's sprite job from the table and
 * require it to equal the job the picture was drawn from. */
static bool sprites_match_picture(const VdpFrameJob *jobs){
    unsigned r0 = s_from->reg[0], r1 = s_from->reg[1];
    int sat = (s_from->reg[5] & 0x7e) << 7;
    int sh = (r1 & 2) ? 16 : 8, base = (s_from->reg[6] & 4) ? 256 : 0;
    for (int y = 0; y < SMS_SCREEN_H; y++){
        const VdpLineJob *j = &jobs->line[y];
        if (!j->word[104][1]) continue;
        unsigned n = 0;
        for (int i = 0; i < 64; i++){
            int raw = s_from->vram[(sat + i) & 0x3fff];
            if (raw == 0xd0) break;
            int sy = (raw + 1) & 255, ry = y - sy;
            if (ry < 0 || ry >= sh) continue;
            int sx = s_from->vram[(sat + 128 + i * 2) & 0x3fff] - ((r0 & 8) ? 8 : 0);
            if (sx >= 256 || sx + 8 <= 0) continue;
            int tile = s_from->vram[(sat + 129 + i * 2) & 0x3fff];
            if (r1 & 2) tile &= ~1;
            if (n >= j->word[104][2] ||
                j->word[32 + n][0] != row_word(base + tile + (ry >> 3), ry & 7) ||
                j->word[32 + n][1] != (uint32_t)sx) return false;
            n++;
        }
        if (n != j->word[104][2]) return false;
    }
    return true;
}

/* List the sprites of the picture's window, in table order. */
static size_t list_sprites(const VdpFrameJob *jobs, RrmxSprite2D *out, uint32_t *pixels,
                           int crop_x, int crop_y, int crop_w, int crop_h){
    unsigned r0 = s_from->reg[0], r1 = s_from->reg[1];
    int sat = (s_from->reg[5] & 0x7e) << 7;
    int sh = (r1 & 2) ? 16 : 8, base = (s_from->reg[6] & 4) ? 256 : 0;
    size_t count = 0;
    for (int i = 0; i < 64 && count < MAX_SPRITES; i++){
        int raw = s_from->vram[(sat + i) & 0x3fff];
        if (raw == 0xd0) break;
        int sy = (raw + 1) & 255;
        int sx = s_from->vram[(sat + 128 + i * 2) & 0x3fff] - ((r0 & 8) ? 8 : 0);
        if (sx >= 256 || sx + 8 <= 0) continue;
        if (sx >= crop_x + crop_w || sx + 8 <= crop_x || sy >= crop_y + crop_h || sy + sh <= crop_y) continue;
        int tile = s_from->vram[(sat + 129 + i * 2) & 0x3fff];
        if (r1 & 2) tile &= ~1;
        tile += base;
        /* Colors come from the first line that drew the sprite. */
        const VdpLineJob *line = NULL;
        for (int ry = 0; ry < sh && !line; ry++)
            if (sy + ry < SMS_SCREEN_H && jobs->line[sy + ry].word[104][1]) line = &jobs->line[sy + ry];
        if (!line) continue;
        uint32_t *dst = pixels + count * SPRITE_PIXELS;
        /* Pixel-only FNV-1a over the unflipped art, per recomp_remix_api.h.
         * The VDP has no sprite flips, so the art is already unflipped. */
        uint64_t hash = 14695981039346656037ull;
        hash = (hash ^ 8u) * 1099511628211ull;
        hash = (hash ^ (uint64_t)sh) * 1099511628211ull;
        bool any = false;
        for (int ry = 0; ry < sh; ry++){
            uint32_t word = row_word(tile + (ry >> 3), ry & 7);
            for (int rx = 0; rx < 8; rx++){
                unsigned c = row_pixel(word, (unsigned)rx);
                hash = (hash ^ (uint64_t)(c + 1u)) * 1099511628211ull;
                dst[ry * 8 + rx] = c ? sprite_color(line, c) : 0;
                if (c) any = true;
            }
        }
        if (!any) continue;
        RrmxSprite2D *s = &out[count++];
        memset(s, 0, sizeof *s);
        s->tile_id = (uint16_t)tile;
        s->palette_id = 1;                 /* sprites always use the second palette */
        s->priority = 0;                   /* the VDP has no per-sprite priority */
        s->x = (int16_t)(sx - crop_x);
        s->y = (int16_t)(sy - crop_y);
        s->w = 8;
        s->h = (uint8_t)sh;
        s->is_hud = false;                 /* never guessed here */
        s->hash64 = hash;
        s->pixels_argb = dst;
    }
    return count;
}

/* Describe the native picture, or submit nothing so no stale list survives. */
static void submit_scene(bool native, int crop_x, int crop_y, int crop_w, int crop_h){
    struct RrmxContext *ctx = g_sms_remix_context;
    if (!native || !s_staging){
        rrmx_api_submit_sprites_2d(ctx, NULL, 0);
        rrmx_api_submit_layers_2d(ctx, NULL, 0);
        return;
    }
    const VdpFrameJob *jobs = vdp_frame_jobs();
    uint32_t *planes = s_staging, *pixels = s_staging + (size_t)PLANE_PIXELS * LAYER_COUNT;
    RrmxSprite2D sprites[MAX_SPRITES];
    s_from = &s_picture_end;
    bool match = s_have_picture_end && sprites_match_picture(jobs);
    if (!match){                           /* no copy of this picture: as it is now */
        copy_table(&s_now);
        s_from = &s_now;
        match = sprites_match_picture(jobs);
    }
    size_t count = match ? list_sprites(jobs, sprites, pixels, crop_x, crop_y, crop_w, crop_h) : 0;
    rrmx_api_submit_sprites_2d(ctx, count ? sprites : NULL, count);

    decode_planes(jobs, planes, planes + PLANE_PIXELS, planes + 2 * PLANE_PIXELS);
    static const uint8_t ids[LAYER_COUNT] = { LAYER_BACK, LAYER_FRONT, LAYER_SPRITES };
    /* Depth from hardware priority only: plain tiles far, priority tiles
     * near, sprites on the sprite plane. */
    static const uint8_t depth[LAYER_COUNT] = { 0, 2, 3 };
    RrmxLayer2D layers[LAYER_COUNT];
    memset(layers, 0, sizeof layers);
    for (int i = 0; i < LAYER_COUNT; i++){
        layers[i].layer_id = ids[i];
        layers[i].z_plane = depth[i];
        if (ids[i] != LAYER_SPRITES){
            /* End-of-picture scroll registers, as source = screen + scroll. */
            layers[i].scroll_x = (int16_t)((256 - s_from->reg[8]) & 255);
            layers[i].scroll_y = (int16_t)s_from->reg[9];
        }
        layers[i].width = crop_w;
        layers[i].height = crop_h;
        layers[i].stride_pixels = SMS_SCREEN_W;
        layers[i].pixels_argb = planes + (size_t)i * PLANE_PIXELS + (size_t)crop_y * SMS_SCREEN_W + crop_x;
    }
    rrmx_api_submit_layers_2d(ctx, layers, LAYER_COUNT);
}

static void release_buffers(void){
    free(s_staging); s_staging = NULL;
    free(s_frame); s_frame = NULL; s_frame_capacity = 0;
    s_have_picture_end = false;
}

static void end_remix(const char *why){
    if (!g_sms_remix_context) return;
    sms_remix_shutdown();
    fprintf(stderr, LOG_PREFIX "%s Running normally.\n", why);
}

void sms_remix_set_identity(const char *game_id, const char *display_name){
    snprintf(s_game_id, sizeof s_game_id, "%s", game_id ? game_id : "");
    snprintf(s_display_name, sizeof s_display_name, "%s", display_name ? display_name : "");
}

int sms_remix_activate_package(const char *package_root, char *error, size_t error_cap){
    sms_remix_shutdown();
    if (error && error_cap) error[0] = 0;
    if (!package_root || !*package_root){
        if (error && error_cap) snprintf(error, error_cap, "missing remix package root");
        return RRMX_STATUS_INVALID_ARGUMENT;
    }
    RrmxCreateDesc desc;
    memset(&desc, 0, sizeof desc);
    desc.api_version = RECOMP_REMIX_API_VERSION;
    desc.mode = RECOMP_REMIX_MODE_2D;
    desc.preferred_backend = RRMX_BACKEND_AUTO;
    desc.engine = "smsggrecomp";
    desc.platform = "smsgg";
    desc.game_id = s_game_id;
    desc.display_name = s_display_name;
    desc.package_root = package_root;
    desc.entry_file = "remix.json";

    char local[256] = {0};
    RrmxContext *ctx = NULL;
    RrmxStatus status = rrmx_api_create(&desc, &ctx, local, sizeof local);
    if (status != RRMX_STATUS_OK || !ctx){
        if (ctx){ rrmx_api_destroy(ctx); status = RRMX_STATUS_INVALID_ARGUMENT; }
        if (status == RRMX_STATUS_OK) status = RRMX_STATUS_INVALID_ARGUMENT;
        const char *message = local[0] ? local : rrmx_api_status_message(status);
        if (error && error_cap) snprintf(error, error_cap, "%s", message);
        /* Reached only with a remix package enabled. */
        if (status == RRMX_STATUS_PLATFORM_UNSUPPORTED || status == RRMX_STATUS_CORE_ABSENT)
            fprintf(stderr, LOG_PREFIX "%s Running normally.\n", message);
        else
            fprintf(stderr, LOG_PREFIX "package disabled: %s\n", message);
        return (int)status;
    }
    s_staging = (uint32_t *)malloc(sizeof(uint32_t) *
        ((size_t)PLANE_PIXELS * LAYER_COUNT + (size_t)MAX_SPRITES * SPRITE_PIXELS));
    if (!s_staging){
        rrmx_api_destroy(ctx);
        if (error && error_cap) snprintf(error, error_cap, "%s", rrmx_api_status_message(RRMX_STATUS_OUT_OF_MEMORY));
        fprintf(stderr, LOG_PREFIX "package disabled: %s\n", rrmx_api_status_message(RRMX_STATUS_OUT_OF_MEMORY));
        return RRMX_STATUS_OUT_OF_MEMORY;
    }
    g_sms_remix_context = ctx;
    return RRMX_STATUS_OK;
}

int sms_remix_package_hook(void *unused, const char *package_root){
    (void)unused;
    if (package_root) (void)sms_remix_activate_package(package_root, NULL, 0);
    else sms_remix_shutdown();
    return 1;
}

bool sms_remix_frame(const uint32_t *fb, int fb_w, int fb_h,
                     int crop_x, int crop_y, int crop_w, int crop_h,
                     const uint32_t **out, int *out_w, int *out_h){
    struct RrmxContext *ctx = g_sms_remix_context;
    if (!ctx) return false;
    if (!fb || !out || !out_w || !out_h || fb_w <= 0 || fb_h <= 0 || crop_w <= 0 || crop_h <= 0 ||
        crop_x < 0 || crop_y < 0 || crop_x > fb_w - crop_w || crop_y > fb_h - crop_h ||
        fb_w > RECOMP_REMIX_MAX_OUTPUT_DIM || fb_h > RECOMP_REMIX_MAX_OUTPUT_DIM) return false;
    size_t count = (size_t)crop_w * (size_t)crop_h;
    if (count > s_frame_capacity){
        uint32_t *grown = (uint32_t *)realloc(s_frame, count * sizeof(uint32_t));
        if (!grown) return false;
        s_frame = grown; s_frame_capacity = count;
    }
    for (int y = 0; y < crop_h; y++)
        memcpy(s_frame + (size_t)y * crop_w, fb + (size_t)(crop_y + y) * fb_w + crop_x,
               (size_t)crop_w * sizeof(uint32_t));
    /* Only the native picture is described: the whole Master System screen or
     * the Game Gear window. Anything else is a plain frame. */
    bool native = fb_w == SMS_SCREEN_W && fb_h == SMS_SCREEN_H &&
        ((crop_x == 0 && crop_y == 0 && crop_w == SMS_SCREEN_W && crop_h == SMS_SCREEN_H) ||
         (g_vdp.is_gg && crop_x == (SMS_SCREEN_W - GG_SCREEN_W) / 2 && crop_y == (SMS_SCREEN_H - GG_SCREEN_H) / 2 &&
          crop_w == GG_SCREEN_W && crop_h == GG_SCREEN_H));
    submit_scene(native, crop_x, crop_y, crop_w, crop_h);
    if (!rrmx_api_on_frame_argb(ctx, s_frame, (size_t)crop_w, crop_w, crop_h)){
        if (strcmp(rrmx_api_active_backend_name(ctx), "none") == 0)
            end_remix("Visual Remix disabled after GPU device loss.");
        return false;
    }
    const uint32_t *pixels = NULL;
    int w = 0, h = 0;
    if (!rrmx_api_get_output_frame_argb(ctx, &pixels, &w, &h, NULL) || !pixels ||
        w <= 0 || h <= 0 || w > RECOMP_REMIX_MAX_OUTPUT_DIM || h > RECOMP_REMIX_MAX_OUTPUT_DIM){
        pixels = s_frame;                 /* the core changed the copy in place */
        w = crop_w; h = crop_h;
    }
    *out = pixels; *out_w = w; *out_h = h;
    return true;
}

void sms_remix_enter_network_match(void){
    end_remix("Visual Remix is off during network matches.");
}

void sms_remix_picture_unavailable(void){
    end_remix("Visual Remix needs the native picture and is off with --internal-scale.");
}

const char *sms_remix_version_text(const char *base, char *out, size_t cap){
    RrmxBuildInfo info;
    memset(&info, 0, sizeof info);
    rrmx_api_get_build_info(&info);
    if (!info.core_present || !info.version_tag || !info.version_tag[0] || !out || !cap) return base;
    snprintf(out, cap, "%s+%s", (base && *base) ? base : "dev", info.version_tag);
    return out;
}

void sms_remix_shutdown(void){
    /* Destroy the context BEFORE any host buffer it may still borrow. */
    struct RrmxContext *ctx = g_sms_remix_context;
    g_sms_remix_context = NULL;
    if (ctx) rrmx_api_destroy(ctx);
    release_buffers();
}
