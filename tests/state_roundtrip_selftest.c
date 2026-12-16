/* state_roundtrip_selftest.c - sms_state.h snapshot and disk-state contract.
 *
 * A small Z80 program (frame-IRQ counter, a RAM counter written to the PSG
 * every frame, HALT between frames) runs from reset on the exec fiber. The
 * dispatcher here has no recompiled entries, so the game runs on the
 * interpreter path from the reset vector -- the same glue, scheduler, VDP and
 * PSG as a title. The test proves:
 *   1. a snapshot taken at a frame boundary and restored replays the exact
 *      per-tick digest sequence of the uninterrupted run;
 *   2. a guest (disk) state loaded into the running machine restarts it in the
 *      resume trampoline and replays the same sequence;
 *   3. truncated, wrong-kind and corrupted blobs are refused with the machine
 *      untouched.
 * Exit 0 = pass. Deterministic, ROM-independent. */
#include "glue.h"
#include "sms_state.h"
#include "include/sms_runtime.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void call_by_address(uint16_t a){ sms_dispatch_miss(a); }
int call_by_address_native(uint16_t a){ (void)a; return 0; }

static int failures;
#define CHECK(c, ...) do { if (!(c)) { failures++; fprintf(stderr, "FAIL: " __VA_ARGS__); fputc('\n', stderr); } } while (0)

static uint64_t digest(void){ SmsStateDigest d; glue_state_digest(&d); return d.master; }

#define RUN 24
static void run(uint64_t *out){
    for (int i = 0; i < RUN; i++) {
        glue_set_pad1((uint8_t)((i * 7) & 0x3F));
        if (glue_tick() != 0) { failures++; fprintf(stderr, "FAIL: game ended\n"); return; }
        out[i] = digest();
    }
}

int main(int argc, char **argv){
    static const uint8_t prog[] = {
        0xF3, 0x31,0xF0,0xDF, 0xED,0x56, 0x3E,0x20, 0xD3,0xBF, 0x3E,0x81, 0xD3,0xBF, 0xFB,
        0x21,0x00,0xC0, 0x34, 0x7E, 0xD3,0x7F, 0xDB,0xDC, 0x32,0x02,0xC0, 0x76, 0x18,0xF1 };
    static const uint8_t isr[] = { 0xF5, 0xE5, 0xDB,0xBF, 0x21,0x01,0xC0, 0x34, 0xE1, 0xF1, 0xFB, 0xED,0x4D };
    static const uint8_t nmi[] = { 0xED, 0x45 };
    static uint8_t rom[32768];
    const char *path = argc > 1 ? argv[1] : "state_roundtrip.sms";
    memset(rom, 0, sizeof rom);
    memcpy(rom, prog, sizeof prog);
    memcpy(rom + 0x38, isr, sizeof isr);
    memcpy(rom + 0x66, nmi, sizeof nmi);
    memcpy(rom + 0x7FF0, "TMR SEGA", 8);
    FILE *f = fopen(path, "wb");
    if (!f || fwrite(rom, 1, sizeof rom, f) != sizeof rom) return 2;
    fclose(f);
    if (!glue_load_rom(path)) return 2;
    remove(path);
    if (!glue_fibers_available()) { puts("state_roundtrip_selftest: no exec-fiber backend; skipped"); return 0; }
    glue_init(false, 0);
    if (!glue_start()) return 2;

    uint64_t warm[RUN], ref[RUN], again[RUN], guest[RUN];
    run(warm);
    CHECK(sms_read8(0xC001) > 0, "frame interrupt never ran (C001=%u)", sms_read8(0xC001));
    CHECK(sms_read8(0xC000) > 0, "main loop never ran");

    size_t n = glue_snap_bound();
    uint8_t *snap = (uint8_t *)malloc(n), *bad = (uint8_t *)malloc(n);
    CHECK(n && glue_snap_save(snap, n) == n, "snapshot save");
    size_t gn = glue_state_save_guest(NULL, 0);
    uint8_t *g = (uint8_t *)malloc(gn);
    CHECK(gn && glue_state_save_guest(g, gn) == gn, "guest save");
    uint64_t at = digest();

    run(ref);
    /* 1. in-process snapshot */
    CHECK(glue_snap_load(snap, n) == 1, "snapshot load");
    CHECK(digest() == at, "digest after snapshot load");
    run(again);
    for (int i = 0; i < RUN; i++) CHECK(again[i] == ref[i], "snapshot replay diverged at tick %d", i);

    /* 3. refusals leave the machine untouched */
    uint64_t before = digest();
    CHECK(glue_snap_load(snap, n - 1) == 0, "truncated snapshot accepted");
    CHECK(glue_snap_load(g, gn) == 0, "guest state accepted as a snapshot");
    CHECK(glue_state_load_guest(snap, n) == 0, "snapshot accepted as a guest state");
    memcpy(bad, snap, n); bad[0] ^= 0xFF;
    CHECK(glue_snap_load(bad, n) == 0, "bad magic accepted");
    CHECK(digest() == before, "refused loads changed the machine");

    /* 2. disk (guest) state through the resume trampoline */
    CHECK(glue_state_load_guest(g, gn) == 1, "guest load");
    CHECK(digest() == at, "digest after guest load");
    run(guest);
    for (int i = 0; i < RUN; i++) CHECK(guest[i] == ref[i], "guest-state replay diverged at tick %d", i);

    free(snap); free(bad); free(g);
    if (failures) { fprintf(stderr, "state_roundtrip_selftest: %d failure(s)\n", failures); return 1; }
    printf("state_roundtrip_selftest: OK (snapshot %zu bytes, guest state %zu bytes, %d ticks replayed twice)\n",
           n, gn, RUN);
    return 0;
}
