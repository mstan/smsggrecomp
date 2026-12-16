#ifndef SMS_HOST_LOBBY_H
#define SMS_HOST_LOBBY_H
/*
 * sms_host_lobby.h - SMS/GG adapter over recomp-ui's recomp_netplay_host
 * (docs/HOST_NETPLAY.md): the launcher's Netplay page (online lobby, LAN and
 * Direct IP rooms) drives recomp-net's lobby client; Play in a room fills a
 * RecompLauncherCNetplayLaunch that becomes an SmsNetplayConfig here.
 * Shape from segagenesisrecomp runner/netplay/genesis_host_lobby.c.
 */
#include "recomp_launcher.h"
#include "sms_netplay.h"

#ifdef __cplusplus
extern "C" {
#endif

int sms_host_lobby_init(const char *game_name, const char *game_version,
                        const char *rom_sha256_hex, const char *platform);
const RecompLauncherCNetplayCallbacks *sms_host_lobby_callbacks(void);
/* 0 and cfg filled when the launch starts a match. */
int  sms_host_lobby_config_from_launch(const RecompLauncherCNetplayLaunch *l, SmsNetplayConfig *cfg);
/* Reopen the launcher on the room of the match that just ended. */
void sms_host_lobby_begin_soft_return(RecompLauncherCGameInfo *gi);
void sms_host_lobby_prepare_rematch(void);
void sms_host_lobby_set_runtime_error(const char *code);

#ifdef __cplusplus
}
#endif
#endif
