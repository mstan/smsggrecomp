/* sms_host_lobby.c - see sms_host_lobby.h. */
#include "sms_host_lobby.h"

#include <stdio.h>
#include <string.h>

#include "recomp_netplay_host.h"
#include "recomp_net/lobby_client.h"

static char s_version[96];
static char s_sha[65];

static int last_fork(void *ctx, uint32_t *tick, const char **partition, uint32_t *mine, uint32_t *theirs){
    (void)ctx;
    return sms_netplay_last_fork(tick, partition, mine, theirs);
}

int sms_host_lobby_init(const char *game_name, const char *game_version,
                        const char *rom_sha256_hex, const char *platform){
    RecompNetplayHostHooks h;
    if (!game_name || !game_name[0]) return -1;
    snprintf(s_version, sizeof s_version, "%s", game_version ? game_version : "0");
    snprintf(s_sha, sizeof s_sha, "%s", rom_sha256_hex ? rom_sha256_hex : "");
    memset(&h, 0, sizeof h);
    h.game_name = game_name;
    h.game_version = s_version;
    h.content_fingerprint = s_sha[0] ? s_sha : NULL;
    h.lan_registry_path = "smsgg-netplay-room.txt";
    h.platform = platform;
    h.legacy_env_prefix = "SMSGG_NET_";
    h.max_players = 2;
    /* Two seats online although the launcher draws one local controller
     * card (SMS port B / the Game Gear guest has no card of its own). */
    h.netplay_max_players = 2;
    h.slot_policy = RECOMP_NETPLAY_SLOTS_HOST_FIRST;
    h.input_player = 0;
    h.last_fork = last_fork;
    h.auto_ready_guests = 1;
    h.rematch_set_ready = 1;
    fprintf(stderr, "smsgg_netplay: lobby identity game=\"%s\" version=%s content=%s\n",
            game_name, s_version, s_sha[0] ? s_sha : "(unknown)");
    if (recomp_netplay_host_init(&h) != 0) return -1;
    rnet_lobby_set_relay_via_ice(0);
    return 0;
}

const RecompLauncherCNetplayCallbacks *sms_host_lobby_callbacks(void){
    return recomp_netplay_host_callbacks();
}

int sms_host_lobby_config_from_launch(const RecompLauncherCNetplayLaunch *l, SmsNetplayConfig *cfg){
    if (!l || !cfg || !l->enabled) return -1;
    if (l->is_spectator) {
        fprintf(stderr, "smsgg_netplay: spectating is not offered for SMS/GG (two seats) -- refusing\n");
        return -1;
    }
    sms_netplay_config_defaults(cfg);
    cfg->enabled = 1;
    cfg->local_slot = l->local_slot;
    cfg->slot_count = 2;
    cfg->input_delay = l->input_delay > 0 ? l->input_delay : 2;
    cfg->input_prediction = l->input_prediction;
    cfg->session_id = l->session_id;
    cfg->force_turn = l->force_turn;
    cfg->occupied_mask = l->occupied_mask;
    snprintf(cfg->bind_hostport, sizeof cfg->bind_hostport, "%s", l->bind_hostport);
    snprintf(cfg->peer_hostport, sizeof cfg->peer_hostport, "%s", l->peer_hostport);
    if (recomp_netplay_host_in_lan()) cfg->transport = SMS_NET_TRANSPORT_LAN;
#if defined(RECOMP_LAUNCHER_HAS_HOST_RELAY)
    else if (l->transport_host) cfg->transport = SMS_NET_TRANSPORT_LAN;
#endif
    else if (l->force_input_relay) cfg->transport = SMS_NET_TRANSPORT_RELAY;
    else cfg->transport = SMS_NET_TRANSPORT_ICE;
    if (l->slot_port_valid)
        for (int i = 0; i < SMS_NETPLAY_MAX_SLOTS; i++) {
            int p = l->slot_port[i];
            cfg->slot_port[i] = (uint8_t)(p >= 0 && p < 2 ? p : i);
        }
    fprintf(stderr, "smsgg_netplay: launch slot=%d players=%d occupied=%x lan=%d relay=%d delay=%d bind=%s peer=%s session=%u\n",
            l->local_slot, l->player_count, (unsigned)l->occupied_mask, recomp_netplay_host_in_lan(),
            l->force_input_relay, l->input_delay, l->bind_hostport, l->peer_hostport, (unsigned)l->session_id);
    return 0;
}

void sms_host_lobby_begin_soft_return(RecompLauncherCGameInfo *gi){ recomp_netplay_host_begin_soft_return(gi, 1); }
void sms_host_lobby_prepare_rematch(void){ recomp_netplay_host_prepare_rematch(); }
void sms_host_lobby_set_runtime_error(const char *code){ recomp_netplay_host_set_runtime_error(code); }
