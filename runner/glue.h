/*
 * glue.h - runner core entry points used by main.c.
 */
#ifndef GLUE_H
#define GLUE_H

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

/* Load a .sms/.gg image into the runner's ROM space. Returns false on error. */
bool     glue_load_rom(const char *path);

/* Initialise bus/VDP/CPU for a fresh run. frame_limit==0 means run forever. */
void     glue_init(bool is_gg, uint64_t frame_limit);

/* Enter the game at the reset vector and run to the frame limit / a stop
 * request from a host callback, then print the run statistics. */
void     glue_run(void);

/* Tick API (the game runs on an rbengine exec fiber where one exists):
 *   glue_start()       prepare the game context at the reset vector
 *   glue_tick()        run one video frame of guest time, from one frame
 *                      boundary to the next; 0, or -1 once the game ended
 *   glue_host_frame()  the host's work for the frame just run (scripted
 *                      input, boundary services, audio sink, present, frame
 *                      limit); nonzero = stop
 *   glue_finish()      end of run: statistics
 * Replayed and rewound ticks call glue_tick() alone, with
 * glue_set_tick_silent(true) so their sound never reaches the host. Without
 * a fiber backend (glue_fibers_available() false) only glue_run() works. */
bool     glue_fibers_available(void);
bool     glue_start(void);
int      glue_tick(void);
int      glue_host_frame(void);
void     glue_finish(void);
void     glue_set_tick_silent(bool silent);
/* The PSG output of the last tick (interleaved stereo frames). */
const int16_t *glue_tick_audio(size_t *frames);
/* The picture of the tick just run, as glue_host_frame would hand it to the
 * frame callback (NULL when the host consumes VDP jobs instead of pixels). */
const uint32_t *glue_render_current(void);

/* Oracle reference run: execute the WHOLE game under the vendored superzazu
 * Z80 interpreter (instead of the recompiled code) over the SAME bus / VDP /
 * IO / timing. Used dev-only to diff against the recompiled run: because both
 * share the clean-room renderer, a renderer bug shows in both while a recomp
 * bug shows only in glue_run(). Frame dump / live callback / frame limit all
 * work identically. */
void     glue_run_interp(void);

/* Dump frame `frame` to `path` (PNG) when it completes. */
void     glue_set_dump(uint64_t frame, const char *path);

/* Enable a per-frame VDP-state trace (CSV: frame, FNV hashes of VRAM/CRAM/regs,
 * plus r8/r9/r0/r1). Always-on from frame 0; identical in glue_run() and
 * glue_run_interp(). Diffing a recomp trace against an --interp trace finds the
 * first frame whose VDP STATE diverges -> renderer-vs-recomp discriminator.
 * Pass NULL to disable. */
void     glue_set_vdp_trace(const char *path);
void     glue_set_psg_log(const char *path);   /* chip_ring: (cyc,val) PSG-write log */
void     glue_psg_log_close(void);

#ifdef SMS_CYC_WATCH
/* Cycle-watch oracle: record (hit_index, g_z80.cyc) each time `addr` is reached
 * (sampled in the SMS_PC hook). The offset-independent per-anchor cycle DELTA
 * is diffed against Mesen's exec-callback cycleCount (tools/oracle). */
void     glue_set_cyc_watch(uint16_t addr, const char *path);
void     glue_cyc_watch_close(void);
#endif

/* Register a live per-frame callback (e.g. the SDL host). When set, every
 * completed frame is rendered to the framebuffer and passed to `cb` as a
 * 256x192 ARGB8888 image. `cb` returns nonzero to request shutdown (the run
 * loop then unwinds cleanly, as on the frame limit). Keeps glue.c host-agnostic. */
void     glue_set_frame_callback(int (*cb)(const uint32_t *fb, int w, int h));
/* Job consumers may decline pixel materialization. Their callback receives
 * NULL pixels and consumes vdp_frame_jobs() synchronously instead. */
void     glue_set_native_output(bool needed);

/* Controller buttons (1 = pressed). The D-pad + two face buttons map to the
 * SMS controller ports $DC/$DD; START is the Game Gear's port-$00 bit-7 button
 * (the SMS Pause button is a separate NMI, not a controller bit). */
enum {
    SMS_PAD_UP    = 0x01, SMS_PAD_DOWN  = 0x02,
    SMS_PAD_LEFT  = 0x04, SMS_PAD_RIGHT = 0x08,
    SMS_PAD_B1    = 0x10, SMS_PAD_B2    = 0x20,
    SMS_PAD_START = 0x40
};

/* Request the controller state for player 1 / 2 (an SMS_PAD_* bitmask) for
 * the next tick; it is sealed at that tick's start (the SMS Pause edge
 * latches its NMI there). The SDL host refreshes these from the keyboard
 * each frame; headless runs leave them 0, so the ports read idle.
 * glue_get_pad1() returns the pending request. */
void     glue_set_pad1(uint8_t pressed);
uint8_t  glue_get_pad1(void);
uint64_t glue_nmi_count(void);
void     glue_set_pad2(uint8_t pressed);

/* Headless scripted input: when set, the runner calls this once per completed
 * frame to fetch player-1's mask for the upcoming frame — deterministic input
 * for automated tests, no window required. The SDL host uses glue_set_pad1()
 * instead. Pass NULL to disable. */
void     glue_set_input_cb(uint8_t (*cb)(uint64_t frame));

/* Register an audio sink. The PSG is always synthesised in lockstep with the
 * VDP (on every run path; it is simulation state for snapshots and netplay);
 * when a sink is set, each live frame's output is handed to it on the host
 * side as interleaved-stereo S16 frames (L,R per frame) at
 * glue_audio_sample_rate() Hz. Replayed and rewound ticks hand nothing. */
void     glue_set_audio_sink(void (*sink)(const int16_t *stereo_frames, size_t frame_count));
uint32_t glue_audio_sample_rate(void);

/* The emulated frame rate in Hz (NTSC: Z80 clock / cycles-per-frame ≈ 59.92).
 * The SDL host uses it to pace the window to realtime independent of the
 * monitor's refresh. */
double   glue_frame_rate(void);

uint64_t glue_frame_count(void);
int      glue_dispatch_miss_count(void);
size_t   glue_rom_size(void);
uint32_t glue_rom_crc32(void);

/* Deterministic boundary observer, after frame completion and scripted input,
 * before the next guest instruction. Nonzero requests a clean run stop. */
void glue_set_boundary_callback(int (*cb)(uint64_t frame));
bool glue_write_report(const char *path);
void glue_print_execution_share(void);
/* Native viewport PNG plus WRAM/VRAM/CRAM/register planes and execution JSON. */
bool glue_capture(const char *prefix);

bool glue_mod_read(const char *,uint64_t,uint8_t *,size_t);
bool glue_mod_write(const char *,uint64_t,const uint8_t *,size_t);
const uint8_t *glue_original_image(size_t *);
const uint8_t *glue_normalized_image(size_t *);
/* Statically trusted native callbacks only. Registration is before execution;
 * apply/finish run inside the owner-thread mod transaction. finish(false)
 * restores every private effect, including a failed apply. */
typedef int (*SmsModHookApply)(void *);
typedef void (*SmsModHookFinish)(void *,int committed);
bool glue_register_mod_hook(const char *,SmsModHookApply,SmsModHookFinish,void *);
int glue_mod_begin(void);
int glue_mod_hook(const char *);
void glue_mod_finish(int committed);
#endif /* GLUE_H */
