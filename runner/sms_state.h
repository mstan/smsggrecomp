/*
 * sms_state.h - SMS/GG machine state for save states, rewind and rollback.
 *
 * Two forms of one section table (glue.c, "machine state"):
 *
 *   snapshot  everything, including the suspended game fiber (rbengine
 *             exec_fiber). Restoring one resumes exactly where it was taken.
 *             It holds host stack addresses, so it lives only in the process
 *             that took it: rollback, rewind and the cold-reset snapshot.
 *   guest     the machine only (architectural Z80 at the frame boundary, RAM,
 *             mapper, VDP, PSG, scheduler and interrupt/input latches). This
 *             is the disk save state; loading it restarts the game in the
 *             resume trampoline at the next tick.
 *
 * Both are same-build bytes. The disk envelope (sms_slots.cpp) stamps the
 * executable hash and refuses a state from any other build; there is no
 * migration. All calls are made between ticks (the game fiber suspended).
 */
#ifndef SMS_STATE_H
#define SMS_STATE_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif

size_t glue_snap_bound(void);                         /* exact size of a snapshot now */
size_t glue_snap_save(void *dst, size_t cap);         /* bytes written, 0 on failure */
int    glue_snap_load(const void *src, size_t len);   /* 1, or 0 with the machine untouched */

size_t glue_state_save_guest(void *dst, size_t cap);  /* dst NULL: exact size */
int    glue_state_load_guest(const void *src, size_t len);

enum {
    SMS_STATE_PART_CPU = 0, SMS_STATE_PART_SCHED, SMS_STATE_PART_RAM,
    SMS_STATE_PART_VDP, SMS_STATE_PART_PSG, SMS_STATE_PART_COUNT
};
typedef struct SmsStateDigest {
    uint64_t master;
    uint64_t part[SMS_STATE_PART_COUNT];
} SmsStateDigest;
void glue_state_digest(SmsStateDigest *d);
const char *glue_state_part_name(int part);
static inline uint32_t sms_state_fold32(uint64_t v){ return (uint32_t)(v ^ (v >> 32)); }

#ifdef __cplusplus
}
#endif
#endif
