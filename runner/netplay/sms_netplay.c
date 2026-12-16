/* sms_netplay.c - see sms_netplay.h. Shape from segagenesisrecomp
 * runner/netplay/genesis_netplay{,_rb}.c (itself from snesrecomp); the why of
 * the driver lives with the driver in recomp-net (docs/rollback.md). */
#include "sms_netplay.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp_net/recomp_net.h"
#include "recomp_net/lobby_client.h"
#include "recomp_net/rb_driver.h"
#include "recomp_net/startup_profiles.h"
#include "retcomm_rbengine/snap_ring.h"
#include "retcomm_rbengine/mono_ms.h"
#include "recomp_mod.h"
#include "../sms_state.h"
#include "../sms_identity.h"
#ifdef SMS_HAVE_SDL
#include <SDL.h>
#endif

#define NP_PAD_MASK 0x7Fu
#define NP_PSX_NEUTRAL 0xFFFFu
/* Qualification namespace of the startup profiles: "SMGG" v1. Profile bit 0
 * = the portable native build (the only one SMS/GG has). */
#define NP_QUALIFICATION 0x534D4701u

static struct {
    RNetSession *session;
    SmsNetplayConfig cfg;
    int active, settled, refused;
    int local_slot, slot_count, input_delay, input_prediction;
    uint8_t staged;
    int needs_advance;
    uint8_t published[SMS_NETPLAY_MAX_SLOTS];
    uint32_t profile, transcript;
    uint32_t test_period, test_hold; uint8_t test_mask;
    char end_reason[160];
} g_np;

static struct {
    RNetRbDriver *drv;
    RbeSnapRing *snaps;
    uint32_t depth;
    uint32_t replayed, replays, replays_changed;
    uint64_t pre_resim;
    uint32_t last_tick;
} g_rb;

static SmsNetplayRunTick g_runner;
static int g_return;
static char g_config_image[512] = "smsgg-config/1\n";

void sms_netplay_set_tick_runner(SmsNetplayRunTick fn){ g_runner = fn; }
void sms_netplay_set_config_image(const char *image){
    snprintf(g_config_image, sizeof g_config_image, "%s", image ? image : "");
}

/* ---- config ------------------------------------------------------------------ */

void sms_netplay_config_defaults(SmsNetplayConfig *cfg){
    memset(cfg, 0, sizeof *cfg);
    cfg->slot_count = 2;
    cfg->input_delay = 2;
    cfg->session_id = 1;
    cfg->transport = SMS_NET_TRANSPORT_LAN;
    cfg->slot_port[0] = 0; cfg->slot_port[1] = 1;
    snprintf(cfg->bind_hostport, sizeof cfg->bind_hostport, "0.0.0.0:7777");
}

void sms_netplay_apply_env(SmsNetplayConfig *cfg){
    const char *v;
    if ((v = getenv("SMSGG_NETPLAY"))) cfg->enabled = atoi(v) != 0;
    if ((v = getenv("SMSGG_NET_SLOT"))) cfg->local_slot = atoi(v);
    if ((v = getenv("SMSGG_NET_DELAY"))) cfg->input_delay = atoi(v);
    if ((v = getenv("SMSGG_NET_PREDICTION"))) cfg->input_prediction = atoi(v);
    if ((v = getenv("SMSGG_NET_SESSION_ID"))) cfg->session_id = (uint32_t)strtoul(v, NULL, 0);
    if ((v = getenv("SMSGG_NET_BIND")) && v[0]) snprintf(cfg->bind_hostport, sizeof cfg->bind_hostport, "%s", v);
    if ((v = getenv("SMSGG_NET_PEER")) && v[0]) snprintf(cfg->peer_hostport, sizeof cfg->peer_hostport, "%s", v);
    if ((v = getenv("SMSGG_NET_TRANSPORT")) && v[0]) {
        if (!strcmp(v, "ice")) cfg->transport = SMS_NET_TRANSPORT_ICE;
        else if (!strcmp(v, "relay")) cfg->transport = SMS_NET_TRANSPORT_RELAY;
        else cfg->transport = SMS_NET_TRANSPORT_LAN;
    }
}

/* ---- session host vtable ---------------------------------------------------- */

static void encode(uint8_t pad, RNetInputSample *out, rnet_u32 tick){
    memset(out, 0, sizeof *out);
    out->tick = tick;
    out->size = SMS_NETPLAY_PAD_BYTES;
    out->bytes[0] = (rnet_u8)(pad & NP_PAD_MASK);
    out->valid = 1;
}
static void host_sample_local(rnet_u32 tick, RNetInputSample *out, void *ctx){
    (void)ctx;
    uint8_t pad = g_np.staged;
    if (g_np.test_period) pad = (tick % g_np.test_period) < g_np.test_hold ? g_np.test_mask : 0;
    encode(pad, out, tick);
}
static void host_publish(rnet_u32 tick, const RNetInputSample *by_slot, int slots, void *ctx){
    (void)tick; (void)by_slot; (void)slots; (void)ctx;   /* rollback publishes through h_publish */
}
#if defined(RNET_ENABLE_ICE)
static void host_on_signal(const RNetSignal *message, void *ctx){
    (void)ctx;
    if (message) (void)rnet_lobby_send_signal((int)message->type, (int)message->flag, message->text);
}
#endif
static void drain_lobby_signals(void){
#if defined(RNET_ENABLE_ICE)
    int type = 0, flag = 0;
    char text[2048];
    if (g_np.cfg.transport != SMS_NET_TRANSPORT_ICE) return;
    while (g_np.session && rnet_lobby_poll_signal(&type, &flag, text, sizeof text)) {
        RNetSignal s;
        memset(&s, 0, sizeof s);
        if (type == (int)RNET_SIGNAL_LOCAL_SDP) type = (int)RNET_SIGNAL_REMOTE_SDP;
        else if (type == (int)RNET_SIGNAL_LOCAL_CANDIDATE) type = (int)RNET_SIGNAL_REMOTE_CANDIDATE;
        s.type = (RNetSignalType)type;
        s.flag = (rnet_u8)(flag & 0xff);
        snprintf(s.text, sizeof s.text, "%s", text);
        rnet_session_push_signal(g_np.session, &s);
    }
#endif
}

/* ---- rollback host ------------------------------------------------------------ */

static int capture(void *ctx, uint32_t tick, uint8_t **data, size_t *capacity, size_t *size){
    (void)ctx; (void)tick;
    size_t need = glue_snap_bound();
    *size = 0;
    if (!need) return 0;
    if (*capacity < need || *capacity - need > 4096u) {
        uint8_t *next = (uint8_t *)realloc(*data, need);
        if (!next) return 0;
        *data = next; *capacity = need;
    }
    *size = glue_snap_save(*data, *capacity);
    return *size != 0;
}
static int restore(void *ctx, uint32_t tick, const uint8_t *data, size_t len){
    (void)ctx; (void)tick;
    return glue_snap_load(data, len);
}
static const RbeSnapVTable k_snap_vt = { NULL, NULL, restore };

static int  h_snap_save(void *c, uint32_t t){ (void)c; return g_rb.snaps && rbe_snap_ring_capture(g_rb.snaps, t, capture, NULL); }
static int  h_snap_load(void *c, uint32_t t){ (void)c; return g_rb.snaps && rbe_snap_ring_load(g_rb.snaps, t, &k_snap_vt); }
static int  h_snap_has(void *c, uint32_t t){ (void)c; return g_rb.snaps ? rbe_snap_ring_has(g_rb.snaps, t) : 0; }
static int  h_snap_oldest(void *c, uint32_t *o){
    (void)c;
    if (!g_rb.snaps || !rbe_snap_ring_count(g_rb.snaps)) return 0;
    *o = rbe_snap_ring_oldest_tick(g_rb.snaps);
    return 1;
}
static void h_snap_drop_after(void *c, uint32_t t){ (void)c; if (g_rb.snaps) (void)rbe_snap_ring_drop_after(g_rb.snaps, t); }

static void h_publish(void *ctx, uint32_t tick, const RNetRbFrame *rows, int slots, int replay){
    (void)ctx; (void)replay;
    g_rb.last_tick = tick;
    memset(g_np.published, 0, sizeof g_np.published);
    for (int i = 0; i < slots && i < SMS_NETPLAY_MAX_SLOTS; i++) {
        if (g_np.cfg.occupied_mask && !(g_np.cfg.occupied_mask & (1u << i))) continue;
        g_np.published[i] = (uint8_t)(rows[i].buttons & NP_PAD_MASK);
    }
}

void sms_netplay_pads(uint8_t *port_a, uint8_t *port_b){
    uint8_t ports[2] = {0, 0};
    for (int s = 0; s < g_np.slot_count && s < SMS_NETPLAY_MAX_SLOTS; s++) {
        int p = g_np.cfg.slot_port[s];
        if (p >= 0 && p < 2) ports[p] |= g_np.published[s];
    }
    *port_a = ports[0];
    *port_b = (uint8_t)(ports[1] & ~0x40u);   /* port B has no START line */
}

/* TIMELINE t=<tick> d=<master>: every n-th tick's digest once confirmed
 * (SMSGG_NET_TIMELINE_EVERY=n). Two peers' lines must agree. */
#define TL_N 512
static struct { uint32_t tick, d; uint8_t used; } s_tl[TL_N];
static uint32_t s_tl_every, s_tl_printed;
static void timeline_record(uint32_t tick){
    if (!s_tl_every || tick % s_tl_every) return;
    SmsStateDigest d; glue_state_digest(&d);
    unsigned i = (tick / s_tl_every) % TL_N;
    s_tl[i].tick = tick; s_tl[i].d = sms_state_fold32(d.master); s_tl[i].used = 1;
}
static void timeline_flush(void){
    if (!s_tl_every || !g_rb.drv) return;
    uint32_t conf = rnet_rb_driver_confirmed_through(g_rb.drv);
    for (uint32_t t = s_tl_printed + s_tl_every; t <= conf; t += s_tl_every) {
        unsigned i = (t / s_tl_every) % TL_N;
        if (s_tl[i].used && s_tl[i].tick == t) fprintf(stderr, "TIMELINE t=%u d=%08x\n", (unsigned)t, (unsigned)s_tl[i].d);
        s_tl_printed = t;
    }
}

static int h_run_tick(void *ctx, uint32_t tick){
    (void)ctx;
    uint8_t a, b;
    if (!g_runner) return 0;
    sms_netplay_pads(&a, &b);
    g_runner(a, b);
    g_rb.replayed++;
    timeline_record(tick + 1u);
    return 1;
}
static void h_resim_begin(void *ctx){ SmsStateDigest d; (void)ctx; glue_state_digest(&d); g_rb.pre_resim = d.master; }
static void h_resim_end(void *ctx){
    SmsStateDigest d; (void)ctx; glue_state_digest(&d);
    g_rb.replays++;
    if (d.master != g_rb.pre_resim) g_rb.replays_changed++;
}
static uint32_t h_digest_master(void *ctx){ SmsStateDigest d; (void)ctx; glue_state_digest(&d); return sms_state_fold32(d.master); }
/* Wire partitions: work RAM, the sound chip, the VDP. CPU and scheduler are
 * in the master only. */
static void h_digest_parts(void *ctx, RNetRbDigestParts *out){
    SmsStateDigest d; (void)ctx; glue_state_digest(&d);
    out->master = sms_state_fold32(d.master);
    out->part[0] = sms_state_fold32(d.part[SMS_STATE_PART_RAM]);
    out->part[1] = sms_state_fold32(d.part[SMS_STATE_PART_PSG]);
    out->part[2] = sms_state_fold32(d.part[SMS_STATE_PART_VDP]);
}
static void h_decode(void *ctx, int slot, const RNetInputSample *in, RNetRbFrame *out){
    (void)ctx; (void)slot;
    out->buttons = (uint16_t)(in->bytes[0] & NP_PAD_MASK);
    out->stick_x = 0; out->stick_y = 0; out->analog = 0;
}
static void h_sanitize(void *ctx, int slot, RNetRbFrame *f){
    (void)ctx; (void)slot;
    if (f->buttons == NP_PSX_NEUTRAL) f->buttons = 0;
    f->buttons &= NP_PAD_MASK;
    f->stick_x = 0; f->stick_y = 0; f->analog = 0;
}
static void h_neutral(void *ctx, int slot, RNetRbFrame *out){ (void)ctx; (void)slot; out->buttons = 0; }
static void h_boot_noted(void *ctx){
    SmsStateDigest d; (void)ctx; glue_state_digest(&d);
    fprintf(stderr, "smsgg_netplay: RB boot master=%08x", sms_state_fold32(d.master));
    for (int p = 0; p < SMS_STATE_PART_COUNT; p++)
        fprintf(stderr, " %s=%08x", glue_state_part_name(p), sms_state_fold32(d.part[p]));
    fprintf(stderr, "\n");
}
static void h_return(void *ctx){ (void)ctx; g_return = 1; }
static uint32_t h_now_ms(void *ctx){ (void)ctx; return rbe_mono_ms(); }

static int modset_check(const char *want, char *reason, uint32_t cap){
    if (want && !strcmp(want, g_config_image)) return 0;
    snprintf(reason, cap, "session configuration (platform or content mods) differs from the host's");
    return 1;
}

static int rb_start(void){
    RNetRbDriverConfig cfg;
    RNetRbHost host;
    if (!g_rb.drv) g_rb.drv = rnet_rb_driver_create();
    if (!g_rb.drv) return 0;
    {   const char *e = getenv("SMSGG_RB_SNAP_DEPTH");
        int d = e && e[0] ? atoi(e) : (int)RBE_SNAP_RING_DEFAULT_DEPTH;
        g_rb.depth = (uint32_t)(d < 16 ? 16 : d > 240 ? 240 : d); }
    g_rb.snaps = rbe_snap_ring_create(g_rb.depth);
    if (!g_rb.snaps) return 0;
    /* Identity: the build, and the content folded with the session
     * configuration and the settled startup-profile transcript. */
    {   uint32_t h = 2166136261u;
        const uint8_t *rom = sms_identity_rom_sha();
        for (int i = 0; i < 32; i++) { h ^= rom[i]; h *= 16777619u; }
        for (const char *p = g_config_image; *p; p++) { h ^= (uint8_t)*p; h *= 16777619u; }
        for (int i = 0; i < 4; i++) { h ^= (uint8_t)(g_np.transcript >> (8 * i)); h *= 16777619u; }
        rnet_rb_driver_set_identity(g_rb.drv, sms_identity_build_fp32(), h ? h : 1u);
        fprintf(stderr, "smsgg_netplay: identity build=%08x content=%08x profile=%u transcript=%08x\n",
                (unsigned)sms_identity_build_fp32(), (unsigned)h, (unsigned)g_np.profile, (unsigned)g_np.transcript); }
    rnet_rb_driver_set_modset(g_rb.drv, g_config_image, modset_check, NULL);

    memset(&cfg, 0, sizeof cfg);
    cfg.session = &g_np.session;
    cfg.local_slot = &g_np.local_slot;
    cfg.slot_count = &g_np.slot_count;
    cfg.input_delay = &g_np.input_delay;
    cfg.input_prediction = &g_np.input_prediction;
    cfg.occupied_mask = g_np.cfg.occupied_mask;
    cfg.replay_mode = RNET_RB_REPLAY_INLINE;
    cfg.part_names[0] = "ram";
    cfg.part_names[1] = "sound";
    cfg.part_names[2] = "vdp";
    cfg.snap_depth = g_rb.depth;
    cfg.log_prefix = "smsgg_netplay";
    cfg.env_alias = "SMSGG_RB";
    cfg.inject_flip_bits = 0x0050u;   /* START (Pause / GG START) and button 1 */

    memset(&host, 0, sizeof host);
    host.snap_save = h_snap_save; host.snap_load = h_snap_load; host.snap_has = h_snap_has;
    host.snap_oldest = h_snap_oldest; host.snap_drop_after = h_snap_drop_after;
    host.publish = h_publish; host.run_tick = h_run_tick;
    host.resim_begin = h_resim_begin; host.resim_end = h_resim_end;
    host.digest_master = h_digest_master; host.digest_parts = h_digest_parts;
    host.decode_sample = h_decode; host.sanitize_row = h_sanitize; host.neutral_row = h_neutral;
    host.boot_digest_noted = h_boot_noted; host.request_return_to_lobby = h_return;
    host.now_ms = h_now_ms;
    if (!rnet_rb_driver_start(g_rb.drv, &cfg, &host)) {
        rbe_snap_ring_destroy(g_rb.snaps); g_rb.snaps = NULL;
        return 0;
    }
    {   const char *e = getenv("SMSGG_NET_TIMELINE_EVERY");
        s_tl_every = e && e[0] ? (uint32_t)atoi(e) : 0; }
    memset(s_tl, 0, sizeof s_tl); s_tl_printed = 0;
    return 1;
}

/* ---- startup profiles (once, before the transport starts) --------------------- */

static void profile_caps(RNetProfileCaps *caps){
    memset(caps, 0, sizeof *caps);
    caps->backends = 1u;                 /* recompiled native code */
    caps->profiles = 1u;                 /* bit 0: the portable profile */
#ifdef SMS_HAVE_SDL
    caps->cpu_features = (SDL_HasSSE2() ? 1u : 0) | (SDL_HasSSE41() ? 2u : 0) |
                         (SDL_HasAVX2() ? 4u : 0) | (SDL_HasNEON() ? 8u : 0);
#endif
#if defined(__x86_64__) || defined(_M_X64)
    caps->architecture = 1;
#elif defined(__aarch64__) || defined(_M_ARM64)
    caps->architecture = 2;
#endif
}
static void startup_identity(uint8_t out[32]){
    uint8_t buf[64 + sizeof g_config_image];
    size_t n = strlen(g_config_image);
    memcpy(buf, sms_identity_build_sha(), 32);
    memcpy(buf + 32, sms_identity_rom_sha(), 32);
    memcpy(buf + 64, g_config_image, n);
    rmod_sha256_bytes(buf, 64 + n, out);
}

/* ---- lifecycle ------------------------------------------------------------------- */

static const char *transport_name(int t){
    return t == SMS_NET_TRANSPORT_ICE ? "ice" : t == SMS_NET_TRANSPORT_RELAY ? "relay" : "lan";
}

int sms_netplay_start(const SmsNetplayConfig *cfg){
    RNetConfig rcfg;
    RNetHostVTable host;
    RNetProfileCaps caps;
    uint8_t identity[32];
    int rc;
    if (!cfg || !cfg->enabled) return -1;
    sms_netplay_shutdown();
    g_return = 0;
    g_np.cfg = *cfg;
    if (cfg->slot_count > SMS_NETPLAY_MAX_SLOTS) {
        fprintf(stderr, "smsgg_netplay: %d seats requested; SMS/GG carries two -- refusing\n", cfg->slot_count);
        return -1;
    }
#if !defined(RNET_ENABLE_ICE)
    if (cfg->transport == SMS_NET_TRANSPORT_ICE) {
        fprintf(stderr, "smsgg_netplay: ICE requested but this build has no ICE -- refusing\n");
        return -4;
    }
#endif
    rnet_config_init_defaults(&rcfg);
    rcfg.slot_count = 2;
    rcfg.local_slot = (rnet_u8)(cfg->local_slot < 0 ? 0 : cfg->local_slot > 1 ? 1 : cfg->local_slot);
    rcfg.input_delay = (rnet_u8)(cfg->input_delay < 0 ? 0 : cfg->input_delay > 20 ? 20 : cfg->input_delay);
    rcfg.session_id = cfg->session_id ? cfg->session_id : 1u;
    rcfg.occupied_mask = cfg->occupied_mask;
    memset(&host, 0, sizeof host);
    host.sample_local = host_sample_local;
    host.publish = host_publish;
#if defined(RNET_ENABLE_ICE)
    if (cfg->transport == SMS_NET_TRANSPORT_ICE) host.on_signal = host_on_signal;
#endif
    g_np.session = rnet_session_create(&rcfg, &host);
    if (!g_np.session) return -2;
    profile_caps(&caps);
    startup_identity(identity);
    if (rnet_session_profiles_begin_full(g_np.session, NP_QUALIFICATION, &caps, identity) != 0) {
        fprintf(stderr, "smsgg_netplay: startup profile barrier refused setup\n");
        rnet_session_destroy(g_np.session); g_np.session = NULL;
        return -2;
    }
    if (cfg->transport == SMS_NET_TRANSPORT_ICE) {
#if defined(RNET_ENABLE_ICE)
        RNetIceConfig ice;
        rnet_ice_config_init_defaults(&ice);
        ice.controlling = rcfg.local_slot == 0 ? 1u : 0u;
        if (cfg->force_turn) ice.force_relay = 1;
        rc = rnet_session_start_ice(g_np.session, &ice);
#else
        rc = -1;
#endif
    } else {
        rc = rnet_session_start_lan(g_np.session, cfg->bind_hostport, cfg->peer_hostport);
    }
    if (rc != 0) {
        fprintf(stderr, "smsgg_netplay: transport %s failed to start (bind=%s peer=%s)\n",
                transport_name(cfg->transport), cfg->bind_hostport, cfg->peer_hostport);
        rnet_session_destroy(g_np.session);
        memset(&g_np, 0, sizeof g_np);
        return -3;
    }
    g_np.active = 1;
    g_np.local_slot = (int)rcfg.local_slot;
    g_np.slot_count = 2;
    g_np.input_delay = (int)rcfg.input_delay;
    g_np.input_prediction = cfg->input_prediction;
    if (g_np.input_prediction && g_np.input_prediction < 2) g_np.input_prediction = 2;
    if (g_np.input_prediction > 32) g_np.input_prediction = 32;
    {   const char *tp = getenv("SMSGG_NET_TEST_PAD");   /* validation only */
        if (tp && tp[0]) {
            unsigned a = 0, b = 0, m = 0;
            int n = sscanf(tp, "%u:%u:%x", &a, &b, &m);
            g_np.test_period = a;
            g_np.test_hold = n >= 2 ? b : (a > 1 ? a / 2 : 1);
            g_np.test_mask = (uint8_t)(n >= 3 ? m : 0x08u);
            fprintf(stderr, "smsgg_netplay: TEST PAD period=%u hold=%u mask=%02x (validation only)\n",
                    g_np.test_period, g_np.test_hold, g_np.test_mask);
        } }
    fprintf(stderr, "smsgg_netplay: started transport=%s slot=%d session=%u delay=%u bind=%s peer=%s; "
                    "settling the startup profile\n", transport_name(cfg->transport), g_np.local_slot,
            (unsigned)rcfg.session_id, (unsigned)rcfg.input_delay, cfg->bind_hostport, cfg->peer_hostport);
    return 0;
}

void sms_netplay_shutdown(void){
    if (g_rb.drv) rnet_rb_driver_shutdown(g_rb.drv);
    if (g_rb.snaps) { rbe_snap_ring_destroy(g_rb.snaps); g_rb.snaps = NULL; }
    if (g_np.session) {
        (void)rnet_session_send_bye(g_np.session);
        rnet_session_destroy(g_np.session);
    }
    {   RNetRbDriver *keep = g_rb.drv;
        memset(&g_rb, 0, sizeof g_rb);
        g_rb.drv = keep; }
    memset(&g_np, 0, sizeof g_np);
}

int sms_netplay_active(void){ return g_np.active && g_np.session; }
int sms_netplay_local_slot(void){ return sms_netplay_active() ? g_np.local_slot : -1; }
uint32_t sms_netplay_sim_tick(void){ return g_rb.drv && g_np.settled ? rnet_rb_driver_sim_tick(g_rb.drv) : 0; }
int sms_netplay_return_requested(void){ return g_return; }
const char *sms_netplay_end_reason(void){
    if (g_np.end_reason[0]) return g_np.end_reason;
    return g_rb.drv && g_np.settled ? rnet_rb_driver_refusal(g_rb.drv) : NULL;
}

void sms_netplay_stage_local(uint8_t pad){ g_np.staged = (uint8_t)(pad & NP_PAD_MASK); }

int sms_netplay_poll_admit(void){
    if (!sms_netplay_active()) return 0;
    if (g_np.cfg.transport != SMS_NET_TRANSPORT_LAN || rnet_lobby_connected()) rnet_lobby_pump();
    drain_lobby_signals();
    rnet_session_pump(g_np.session);
    if (!g_np.settled) {
        uint32_t profile = 0, transcript = 0;
        int st = rnet_session_profiles_status(g_np.session, &profile, &transcript);
        if (st < 0) {
            snprintf(g_np.end_reason, sizeof g_np.end_reason,
                     "the other player runs a different build, cartridge or content plan");
            fprintf(stderr, "smsgg_netplay: startup profile REFUSED -- %s\n", g_np.end_reason);
            g_return = 1;
            return 0;
        }
        if (st == 0) return 0;
        g_np.profile = profile; g_np.transcript = transcript; g_np.settled = 1;
        fprintf(stderr, "smsgg_netplay: startup profile settled: profile=%u transcript=%08x (fixed for the match)\n",
                (unsigned)profile, (unsigned)transcript);
        if (!rb_start()) {
            snprintf(g_np.end_reason, sizeof g_np.end_reason, "rollback host failed to start");
            fprintf(stderr, "smsgg_netplay: %s -- refusing the match\n", g_np.end_reason);
            g_return = 1;
            return 0;
        }
    }
    if (g_np.needs_advance) return 1;
    int live = rnet_rb_driver_poll_admit(g_rb.drv) == RNET_RB_ADMIT_LIVE;
    if (rnet_rb_driver_refusal(g_rb.drv)) g_return = 1;
    static uint32_t since, said;
    if (live) { g_np.needs_advance = 1; since = 0; }
    else {
        uint32_t now = rbe_mono_ms();
        if (!since) since = now;
        if (now - since >= 2000u && now - said >= 2000u) {
            const char *tag = rnet_rb_driver_stall_tag(g_rb.drv);
            said = now;
            fprintf(stderr, "smsgg_netplay: stalled %u ms at sim=%u (%s)\n", (unsigned)(now - since),
                    (unsigned)rnet_rb_driver_sim_tick(g_rb.drv), tag ? tag : "?");
        }
    }
    return live;
}

void sms_netplay_wait_recv(int timeout_ms){ if (sms_netplay_active()) (void)rnet_session_wait_recv(g_np.session, timeout_ms); }

void sms_netplay_finish_frame(void){
    if (!sms_netplay_active() || !g_np.needs_advance) return;
    timeline_record(g_rb.last_tick + 1u);
    rnet_rb_driver_finish_frame(g_rb.drv);
    timeline_flush();
    g_np.needs_advance = 0;
    if (rnet_session_disconnected_peers(g_np.session, 5000)) {
        snprintf(g_np.end_reason, sizeof g_np.end_reason, "the other player disconnected");
        g_return = 1;
    }
}

int sms_netplay_last_fork(uint32_t *tick, const char **partition, uint32_t *mine, uint32_t *theirs){
    if (!g_rb.drv || !g_np.settled || !rnet_rb_driver_last_fork(g_rb.drv, tick, partition)) return 0;
    rnet_rb_driver_fork_digests(g_rb.drv, mine, theirs);
    return 1;
}

void sms_netplay_print_summary(void){
    if (!g_rb.drv || !g_np.settled) return;
    fprintf(stderr, "NETPLAY_DRIVER sim=%u episodes=%u invents=%u promotes=%u resim_ticks=%llu replayed=%u "
                    "replays=%u replays_changed=%u desyncs=%u rtt_ms=%u confirmed=%u refusal=%s\n",
            (unsigned)rnet_rb_driver_sim_tick(g_rb.drv), (unsigned)rnet_rb_driver_episode_count(g_rb.drv),
            (unsigned)rnet_rb_driver_invent_count(g_rb.drv), (unsigned)rnet_rb_driver_promote_count(g_rb.drv),
            (unsigned long long)rnet_rb_driver_resim_ticks(g_rb.drv), (unsigned)g_rb.replayed,
            (unsigned)g_rb.replays, (unsigned)g_rb.replays_changed,
            (unsigned)rnet_rb_driver_desync_count(g_rb.drv), (unsigned)rnet_rb_driver_rtt_estimate_ms(g_rb.drv),
            (unsigned)rnet_rb_driver_confirmed_through(g_rb.drv),
            rnet_rb_driver_refusal(g_rb.drv) ? rnet_rb_driver_refusal(g_rb.drv) : "none");
}
