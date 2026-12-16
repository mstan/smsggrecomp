/*
 * sms_slots.h - disk save-state slots over recomp-persistence-core.
 *
 * SlotStore writes each slot as a state envelope (state_envelope.hpp) whose
 * identity is this build: core "smsggrecomp", the SHA-256 of the running
 * executable, the original ROM's SHA-256, and the platform and content-mod
 * plan as simulation options. A state from any other build, ROM or plan is
 * refused before a byte of it is applied; there is no migration. The payload
 * is the guest form of sms_state.h. Writes run on the store's worker; one at
 * a time. All calls on the runner thread, between ticks.
 */
#ifndef SMS_SLOTS_H
#define SMS_SLOTS_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define SMS_SLOT_COUNT 10
/* Returns 1 when slots are available. */
int  sms_slots_init(const char *dir, const char *exe_sha256_hex, const char *rom_sha256_hex,
                    const char *plan_sha256_hex, int is_gg);
int  sms_slots_available(void);
/* Capture now and write in the background: 1 = accepted. */
int  sms_slots_save(unsigned slot, uint64_t frame, char *msg, size_t cap);
/* 1 when a background write finished since the last call (msg says how). */
int  sms_slots_poll(char *msg, size_t cap);
/* Load (waits for a pending write first): 1 = the machine now runs the slot. */
int  sms_slots_load(unsigned slot, char *msg, size_t cap);
void sms_slots_shutdown(void);
#ifdef __cplusplus
}
#endif
#endif
