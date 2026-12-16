#ifndef SMSGG_SERVICES_H
#define SMSGG_SERVICES_H
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "recomp_input.h"
void sms_settings_load(void);
void sms_settings_player(ri_player *);
int sms_settings_volume(void);
const char *sms_settings_audio_device(void);
bool sms_settings_audio_enabled(void);
int sms_settings_window_scale(void);
int sms_settings_fullscreen(void);
bool sms_recording_enabled(void);
bool sms_recording_set(bool);
/* soft_return: reopen on the netplay room of the match that just ended. */
int sms_launcher(const char *,char *,size_t,int soft_return);
void sms_settings_rewind(int *enabled,int *depth,int *interval);
/* SHA-256 hex of the active content-mod plan (the loaded image's identity). */
const char *sms_services_plan_sha(void);
#if SMSGG_NETPLAY
#include "netplay/sms_netplay.h"
/* After sms_launcher returned Play: 1 and the match when it was a netplay room. */
int sms_launcher_take_netplay(SmsNetplayConfig *out);
#endif
int sms_services_init(const char *,unsigned,uint64_t,bool,bool,const char *);
int sms_services_frame(void);
bool sms_services_close(void);
void sms_services_pad(uint8_t);
bool sms_services_input_override(void);
bool sms_services_fast_prepare(void);
/* Called after normal launcher Play, before the original ROM/route is loaded. */
bool sms_standard_review_launch(const char **route,uint64_t *pause_frame);
bool sms_scripted_input_active(void);
void sms_release_scripted_input(void);
#endif
