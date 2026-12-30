/* Visual Remix adapter against a real recomp-remix-api implementation.
 *   RRMX_TEST_CORE=0  public stub (what a default opted-in build links)
 *   RRMX_TEST_CORE=1  public sample core
 *   RRMX_TEST_CORE=2  a core supplied through RECOMP_REMIX_CORE_DIR */
#undef NDEBUG
#include "sms_remix.h"
#include "recomp_remix_api.h"
#include "video/sms_vdp.h"

#include <stdio.h>
#include <string.h>

static int g_failures;
#define CHECK(cond) do { if (!(cond)) { g_failures++; printf("FAIL %d: %s\n", __LINE__, #cond); } } while (0)

static const char *kLog = "visual_remix_adapter_stderr_" RRMX_TEST_CORE_NAME ".txt";
static char log_text[16384];
static const char *read_log(void){
    fflush(stderr);
    FILE *f = fopen(kLog, "rb"); size_t n = f ? fread(log_text, 1, sizeof log_text - 1, f) : 0;
    if (f) fclose(f);
    log_text[n] = 0; return log_text;
}
static int count_of(const char *text, const char *what){
    int n = 0; for (const char *p = strstr(text, what); p; p = strstr(p + 1, what)) n++; return n;
}

#define EXAMPLES RRMX_TEST_EXAMPLES_DIR
#define SAMPLE_PACK EXAMPLES "/sample-remix-pack"
static uint32_t fb[SMS_SCREEN_W * SMS_SCREEN_H], original[SMS_SCREEN_W * SMS_SCREEN_H];

int main(void){
    if (!freopen(kLog, "w", stderr)) return 2;
    vdp_reset(false);
    for (int i = 0; i < 0x4000; i++) g_vdp.vram[i] = (uint8_t)(i * 7 + (i >> 5));
    for (int i = 0; i < 32; i++) g_vdp.cram[i] = (uint8_t)(i * 5);
    g_vdp.reg[1] = 0x40; g_vdp.reg[2] = 0xff; g_vdp.reg[5] = 0xff; g_vdp.reg[6] = 0xfb;
    vdp_render_frame(fb);
    memcpy(original, fb, sizeof fb);
    const uint32_t *out = NULL; int w = 9, h = 9;

    /* Nothing enabled: no output, no log line. */
    CHECK(!sms_remix_active());
    CHECK(!sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
    CHECK(w == 9 && h == 9);
    sms_remix_shutdown();
    CHECK(read_log()[0] == 0);

    sms_remix_set_identity("example-game-us", "Example Game");
    char version[64] = "untouched", error[256] = "";

#if RRMX_TEST_CORE == 0
    /* No core: the caller's version string comes back as the same pointer. */
    const char *base = "1.2.3";
    CHECK(sms_remix_version_text(base, version, sizeof version) == base);
    CHECK(sms_remix_version_text(NULL, version, sizeof version) == NULL);
    CHECK(!strcmp(version, "untouched"));

    /* A player enabled a remix package on a build without a core: one plain
     * notice, then the game runs normally. */
    CHECK(sms_remix_activate_package(SAMPLE_PACK, error, sizeof error) == RRMX_STATUS_CORE_ABSENT);
    CHECK(error[0] != 0 && !sms_remix_active());
    CHECK(!sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
    CHECK(count_of(read_log(), "[smsgg_remix] ") == 1 && count_of(read_log(), "\n") == 1);
    CHECK(count_of(read_log(), "Running normally.\n") == 1);
    /* The mod runtime's callback takes the same path and never fails the launch. */
    CHECK(sms_remix_package_hook(NULL, SAMPLE_PACK) == 1 && !sms_remix_active());
    CHECK(count_of(read_log(), "\n") == 2);
#else
    RrmxBuildInfo info; memset(&info, 0, sizeof info);
    rrmx_api_get_build_info(&info);
    CHECK(info.core_present && info.version_tag && info.version_tag[0]);
    char want[96]; snprintf(want, sizeof want, "1.2.3+%s", info.version_tag);
    CHECK(!strcmp(sms_remix_version_text("1.2.3", version, sizeof version), want));

    /* Packages that must fail closed, each with exactly one log line. */
    static const struct { const char *game, *root; } bad[] = {
        { "example-game-us", EXAMPLES "/malformed-remix-pack/bad_json" },
        { "example-game-us", EXAMPLES "/malformed-remix-pack/bad_path" },
        { "example-game-us", EXAMPLES "/malformed-remix-pack/bad_version" },
        { "example-game-us", EXAMPLES "/no-such-pack" },
        { "another-game", SAMPLE_PACK },
    };
    int lines = 0;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++){
        error[0] = 0;
        sms_remix_set_identity(bad[i].game, "Example Game");
        CHECK(sms_remix_activate_package(bad[i].root, error, sizeof error) != RRMX_STATUS_OK);
        CHECK(error[0] != 0 && !sms_remix_active());
        CHECK(!sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
        lines++;
        CHECK(count_of(read_log(), "\n") == lines);
    }
    sms_remix_set_identity("example-game-us", "Example Game");
    CHECK(sms_remix_activate_package(NULL, error, sizeof error) == RRMX_STATUS_INVALID_ARGUMENT);
    CHECK(count_of(read_log(), "[smsgg_remix] package disabled: ") == lines && count_of(read_log(), "\n") == lines);

    int status = sms_remix_activate_package(SAMPLE_PACK, error, sizeof error);
#if RRMX_TEST_CORE == 2
    /* A GPU core may find no usable device on a headless machine. That is a
     * plain notice, never a failure to run. */
    if (status == RRMX_STATUS_PLATFORM_UNSUPPORTED){
        CHECK(!sms_remix_active() && count_of(read_log(), "Running normally.\n") == 1);
        puts("visual_remix_core: platform unsupported here, notice path checked");
        fflush(stderr);
        return g_failures ? 1 : 0;
    }
#endif
    CHECK(status == RRMX_STATUS_OK && sms_remix_active());
    if (sms_remix_active()){
        CHECK(sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
        CHECK(out && w >= 256 && h >= 192 && w % 256 == 0 && h % 192 == 0 && w / 256 == h / 192);
        CHECK(!memcmp(fb, original, sizeof fb));        /* the input picture is read-only */
        /* Same input, same output: presentation is repeatable. */
        uint32_t first = 0; for (int i = 0; i < w * h; i++) first = first * 31u + out[i];
        int w2 = 0, h2 = 0;
        CHECK(sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w2, &h2) && w2 == w && h2 == h);
        uint32_t second = 0; for (int i = 0; i < w2 * h2; i++) second = second * 31u + out[i];
        CHECK(first == second);
        /* The Game Gear window and other picture sizes pass through too. */
        CHECK(sms_remix_frame(fb, 256, 192, 48, 24, 160, 144, &out, &w2, &h2) && w2 >= 160 && h2 >= 144);
        CHECK(sms_remix_frame(fb, 256, 192, 0, 0, 200, 100, &out, &w2, &h2) && w2 >= 200 && h2 >= 100);
        CHECK(!memcmp(fb, original, sizeof fb));
    }
    /* Activating again replaces the previous context; shutdown is repeatable. */
    CHECK(sms_remix_activate_package(SAMPLE_PACK, NULL, 0) == RRMX_STATUS_OK);
    sms_remix_shutdown(); sms_remix_shutdown();
    CHECK(!sms_remix_active());
    CHECK(!sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
    CHECK(count_of(read_log(), "\n") == lines);
#endif

    fflush(stderr);
    if (g_failures){ printf("%d check(s) failed\n", g_failures); return 1; }
    puts("visual_remix_adapter (" RRMX_TEST_CORE_NAME "): OK");
    return 0;
}
