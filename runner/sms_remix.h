/*
 * sms_remix.h - optional Visual Remix presentation adapter.
 *
 * Compile-time adapter for recomp-remix-api (recomp_remix_api.h). Built only
 * when SMSGG_ENABLE_VISUAL_REMIX is set; a build without it contains none of
 * this code and does not need the recomp-remix-api submodule.
 *
 * Presentation only, read-only inputs. The adapter is activated strictly by
 * an enabled data-only .smsmod package whose overlay.toml names the trusted
 * callback "smsggrecomp.visual_remix" in a [[hook]] entry, through the
 * content-mod runtime (content_mods.h). There is no runtime library loading,
 * no environment variable, no settings key and no command-line switch. With
 * no such package enabled nothing is logged, nothing is allocated and the
 * present-time hook is one null check.
 *
 * All calls are made on the runner thread, which is also the present thread.
 */
#ifndef SMS_REMIX_H
#define SMS_REMIX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SMS_REMIX_PLUGIN_ID "smsggrecomp.visual_remix"
/* Data files a remix package may carry beside overlay.toml. */
#define SMS_REMIX_DATA_EXTENSIONS "json,vox,rmdn"

struct RrmxContext;
/* Read only outside sms_remix.c. NULL unless a package is active. */
extern struct RrmxContext *g_sms_remix_context;
static inline bool sms_remix_active(void){ return g_sms_remix_context != NULL; }

/* The running game's verified identity (GameSpec short and display names). */
void sms_remix_set_identity(const char *game_id, const char *display_name);

/* Presentation callback for sms_content_register_presentation_hook().
 * package_root is the enabled package's installed directory, or NULL when no
 * enabled package names the callback (any active remix is ended). A package
 * the core refuses is logged once and the game runs normally, so this always
 * returns 1. */
int sms_remix_package_hook(void *unused, const char *package_root);

/* Activate directly from a package root (used by the hook and by tests).
 * Fails closed. Returns the RrmxStatus value; 0 is success. */
int sms_remix_activate_package(const char *package_root, char *error, size_t error_cap);

/* The last visible line of a picture was just drawn: keep a copy of the video
 * RAM and registers its sprites came from. Only reads the VDP, and does
 * nothing when no package is active. */
void sms_remix_end_of_picture(void);

/* Process one finished picture: the crop_w x crop_h window at (crop_x, crop_y)
 * of an fb_w x fb_h ARGB8888 framebuffer. The input is never modified.
 * Returns false when inactive or when the core produced nothing, so ordinary
 * presentation continues. On true, *out is a tightly packed *out_w x *out_h
 * ARGB8888 picture, valid until the next call. */
bool sms_remix_frame(const uint32_t *fb, int fb_w, int fb_h,
                     int crop_x, int crop_y, int crop_w, int crop_h,
                     const uint32_t **out, int *out_w, int *out_h);

/* A network match is starting: end any active remix. One log line when one
 * was active. */
void sms_remix_enter_network_match(void);
/* The host draws the picture on the GPU and has no finished CPU picture to
 * hand over: end any active remix. One log line when one was active. */
void sms_remix_picture_unavailable(void);

/* Build version text. With no core linked this returns `base` itself (the
 * same pointer, NULL included) and leaves `out` untouched. */
const char *sms_remix_version_text(const char *base, char *out, size_t cap);

/* Destroy the remix context first, then release every host buffer. */
void sms_remix_shutdown(void);

#ifdef __cplusplus
}
#endif
#endif /* SMS_REMIX_H */
