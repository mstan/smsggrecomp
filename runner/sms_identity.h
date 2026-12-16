/*
 * sms_identity.h - who this build is, for save states and netplay.
 *
 *   build   SHA-256 of the running executable's bytes: two builds of "the
 *           same version" from different trees are different builds. Disk
 *           states and netplay sessions require an exact match.
 *   content SHA-256 of the original (unpatched) cartridge image.
 */
#ifndef SMS_IDENTITY_H
#define SMS_IDENTITY_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
/* The build hash alone (before a ROM is loaded). 1 on success. */
int sms_identity_init_build(void);
/* Both (call after the ROM is loaded). 1 on success. */
int sms_identity_init(void);
const char *sms_identity_build_hex(void);     /* 64 hex chars */
const uint8_t *sms_identity_build_sha(void);  /* 32 bytes */
uint32_t sms_identity_build_fp32(void);       /* fold of the build hash */
const char *sms_identity_rom_hex(void);
const uint8_t *sms_identity_rom_sha(void);
#ifdef __cplusplus
}
#endif
#endif
