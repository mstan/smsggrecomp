#ifndef SMS_NETPLAY_H
#define SMS_NETPLAY_H
/*
 * sms_netplay.h - two-seat rollback netplay over recomp-net + rbengine.
 *
 * Seats: session slot 0 is the lobby host (recomp-ui HOST_FIRST); slot_port[]
 * maps each slot to a controller port (0 = SMS port A / the Game Gear pad,
 * 1 = SMS port B). The Game Gear has one controller: a second seat's input
 * reaches nothing (hardware truth; the guest watches the host's game).
 *
 * Pad blob, 2 bytes: [0] SMS_PAD_* bits (glue.h), active high, neutral 0
 * (START is the SMS Pause button / the Game Gear START); [1] zero.
 *
 * Rollback only (recomp-net's episode driver, INLINE replay): every tick is
 * snapshotted (sms_state.h snapshot form) into an rbengine ring; replayed
 * ticks run silent, the device audio stream is never rewound.
 *
 * Session setup, before frame 0 and once (NETPLAY.md, host optimisation
 * capabilities): the CPU features, the backends and the qualified simulation
 * profiles of every seat are exchanged through recomp-net's startup profile
 * barrier together with the exact build/content/configuration identity; the
 * common profile is fixed for the match (SMS/GG has one: bit 0, portable
 * native code) and its transcript is folded into the rollback identity. No
 * tick runs before the barrier agrees; a refusal ends the match.
 *
 * The simulation only reads PUBLISHED rows: the local pad reaches the tick
 * through the session like the remote one.
 */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SMS_NETPLAY_MAX_SLOTS 2
#define SMS_NETPLAY_PAD_BYTES 2

typedef enum {
    SMS_NET_TRANSPORT_LAN   = 0,   /* two seats, one UDP port each */
    SMS_NET_TRANSPORT_RELAY = 1,   /* the lobby server's UDP input relay */
    SMS_NET_TRANSPORT_ICE   = 2    /* online peer to peer (lobby signalling) */
} SmsNetTransport;

typedef struct SmsNetplayConfig {
    int      enabled;
    int      local_slot;
    int      slot_count;          /* 2 */
    int      input_delay;
    int      input_prediction;
    uint32_t session_id;
    int      transport;           /* SmsNetTransport */
    int      force_turn;
    uint32_t occupied_mask;
    uint8_t  slot_port[SMS_NETPLAY_MAX_SLOTS];
    char     bind_hostport[64];
    char     peer_hostport[64];
} SmsNetplayConfig;

void sms_netplay_config_defaults(SmsNetplayConfig *cfg);
/* SMSGG_NETPLAY=1, SMSGG_NET_SLOT, SMSGG_NET_BIND, SMSGG_NET_PEER,
 * SMSGG_NET_DELAY, SMSGG_NET_SESSION_ID, SMSGG_NET_TRANSPORT (lan/relay/ice):
 * a direct LAN match without the launcher. */
void sms_netplay_apply_env(SmsNetplayConfig *cfg);

/* The session configuration image every peer must share (platform and the
 * content-mod plan); carried in the rollback mod-set handshake and in the
 * startup identity. Set before start. */
void sms_netplay_set_config_image(const char *image);

int  sms_netplay_start(const SmsNetplayConfig *cfg);
void sms_netplay_shutdown(void);
int  sms_netplay_active(void);
int  sms_netplay_local_slot(void);
uint32_t sms_netplay_sim_tick(void);

/* Per host iteration: stage the local pad, then poll. 1 = a live tick is
 * admitted (any replay already ran inline): apply sms_netplay_pads(), run
 * glue_tick(), then sms_netplay_finish_frame(). 0 = stall (wait_recv). */
void sms_netplay_stage_local(uint8_t pad);
int  sms_netplay_poll_admit(void);
void sms_netplay_wait_recv(int timeout_ms);
void sms_netplay_finish_frame(void);
/* The published pads of the admitted tick, by controller port. */
void sms_netplay_pads(uint8_t *port_a, uint8_t *port_b);

/* The replayed-tick runner (INLINE replay): apply the pads and run one
 * silent glue_tick(). Set by the session loop. */
typedef void (*SmsNetplayRunTick)(uint8_t port_a, uint8_t port_b);
void sms_netplay_set_tick_runner(SmsNetplayRunTick fn);

/* Match end: peer gone, refusal, or Escape. */
int  sms_netplay_return_requested(void);
const char *sms_netplay_end_reason(void);
int  sms_netplay_last_fork(uint32_t *tick, const char **partition, uint32_t *mine, uint32_t *theirs);
void sms_netplay_print_summary(void);

#ifdef __cplusplus
}
#endif
#endif
