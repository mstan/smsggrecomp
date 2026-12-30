// Visual Remix end to end through the real content-mod runtime
// (content_mods.cpp over recomp-mod-core) with the public sample core:
// a .smsmod package on disk, installed, left disabled, enabled, disabled.
// Run in a fresh empty directory. No ROM, window or audio.
#undef NDEBUG
extern "C" {
#include "game_spec.h"
#include "sms_remix.h"
#include "video/sms_vdp.h"
}
#include "content_mods.h"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace fs = std::filesystem;

extern "C" const GameSpec g_game_spec = {"Example Game", "example-game-us", 0, 16384, GAME_PLATFORM_SMS,
                                         nullptr, nullptr, nullptr, nullptr};

static int g_failures;
#define CHECK(cond) do { if (!(cond)) { g_failures++; std::printf("FAIL %d: %s\n", __LINE__, #cond); } } while (0)

static const char *kLog = "visual_remix_runtime_stderr.txt";
static std::string read_log(){
    std::fflush(stderr);
    std::ifstream in(kLog, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}
static size_t count_of(const std::string& text, const std::string& what){
    size_t n = 0;
    for (size_t at = text.find(what); at != std::string::npos; at = text.find(what, at + 1)) n++;
    return n;
}

// ---- a minimal stored ZIP writer ----
struct Entry { std::string name, data; };
static uint32_t crc32_of(const std::string& data){
    uint32_t c = 0xffffffffu;
    for (unsigned char byte : data){ c ^= byte; for (int bit = 0; bit < 8; bit++) c = (c >> 1) ^ (0xedb88320u & (0u - (c & 1u))); }
    return ~c;
}
static void le(std::string& out, uint32_t value, int bytes){ for (int i = 0; i < bytes; i++) out += char(value >> (8 * i)); }
static void write_zip(const char *path, const std::vector<Entry>& entries){
    std::string out, central;
    for (const Entry& e : entries){
        uint32_t offset = uint32_t(out.size()), crc = crc32_of(e.data), size = uint32_t(e.data.size());
        le(out, 0x04034b50u, 4); le(out, 20, 2); le(out, 0, 2); le(out, 0, 2); le(out, 0, 2); le(out, 0x21, 2);
        le(out, crc, 4); le(out, size, 4); le(out, size, 4); le(out, uint32_t(e.name.size()), 2); le(out, 0, 2);
        out += e.name; out += e.data;
        le(central, 0x02014b50u, 4); le(central, 20, 2); le(central, 20, 2); le(central, 0, 2); le(central, 0, 2);
        le(central, 0, 2); le(central, 0x21, 2); le(central, crc, 4); le(central, size, 4); le(central, size, 4);
        le(central, uint32_t(e.name.size()), 2); le(central, 0, 2); le(central, 0, 2); le(central, 0, 2); le(central, 0, 2);
        le(central, (!e.name.empty() && e.name.back() == '/') ? 0x10u : 0u, 4); le(central, offset, 4);
        central += e.name;
    }
    uint32_t at = uint32_t(out.size());
    out += central;
    le(out, 0x06054b50u, 4); le(out, 0, 2); le(out, 0, 2); le(out, uint32_t(entries.size()), 2);
    le(out, uint32_t(entries.size()), 2); le(out, uint32_t(central.size()), 4); le(out, at, 4); le(out, 0, 2);
    std::ofstream(path, std::ios::binary | std::ios::trunc).write(out.data(), std::streamsize(out.size()));
}

// ---- a stand-in engine: one trusted simulation hook, like glue_mod_hook ----
static int begins, sim_hooks;
static int engine_begin(void *){ begins++; return 1; }
static int engine_read(void *, const char *, uint64_t, uint8_t *, size_t){ return 0; }
static int engine_write(void *, const char *, uint64_t, const uint8_t *, size_t){ return 0; }
static int engine_hook(void *, const char *id){ if (std::strcmp(id, "fixture.ok")) return 0; sim_hooks++; return 1; }
static void engine_finish(void *, int){}

static std::string target_sha;
// One launch: prepare the selection and apply it on a fresh context.
static int launch(unsigned char identity[32]){
    std::memset(identity, 0x5a, 32);
    if (!sms_content_prepare("target.sms")) return -2;
    rmod_context *mods = rmod_create();
    rmod_engine engine = {nullptr, "example-game-us", target_sha.c_str(), engine_begin, engine_read, engine_write,
                          engine_hook, engine_finish};
    int result = sms_content_apply(mods, &engine, identity);
    rmod_destroy(mods);
    return result;
}
static std::string descriptor(const char *id, const char *hook){
    return std::string("format_version = 1\nid = \"") + id + "\"\nname = \"Example Visual Remix\"\n"
        "description = \"Data-only presentation package.\"\ngame_id = \"example-game-us\"\n"
        "target_sha256 = \"" + target_sha + "\"\n\n[[hook]]\nid = \"" + hook + "\"\n";
}
static size_t installed_dirs(){
    std::error_code ec; size_t n = 0;
    if (fs::exists("smsgg-mods/installed", ec)) for (const auto& entry : fs::directory_iterator("smsgg-mods/installed", ec)){ (void)entry; n++; }
    return n;
}

int main(){
    if (!std::freopen(kLog, "w", stderr)) return 2;
    std::error_code ec;
    CHECK(!fs::exists("smsgg-mods", ec) && !fs::exists("smsgg-content.ini", ec));   // needs a fresh directory

    std::string image(16384, '\0');
    for (size_t i = 0; i < image.size(); i++) image[i] = char(i * 13 + (i >> 7));
    std::ofstream("target.sms", std::ios::binary).write(image.data(), std::streamsize(image.size()));
    unsigned char digest[32];
    CHECK(rmod_sha256_bytes(image.data(), image.size(), digest));
    for (unsigned char byte : digest){ char hex[3]; std::snprintf(hex, sizeof hex, "%02x", byte); target_sha += hex; }

    std::ifstream sample(RRMX_TEST_EXAMPLES_DIR "/sample-remix-pack/remix.json", std::ios::binary);
    const std::string remix_json((std::istreambuf_iterator<char>(sample)), std::istreambuf_iterator<char>());
    CHECK(!remix_json.empty());
    write_zip("example.smsmod", {{"overlay.toml", descriptor("example.visual-remix", SMS_REMIX_PLUGIN_ID)},
                                 {"remix.json", remix_json}, {"assets/", ""}, {"assets/notes.json", "{}"}});
    write_zip("bare.smsmod", {{"overlay.toml", descriptor("example.bare", SMS_REMIX_PLUGIN_ID)}});
    write_zip("retail.smsmod", {{"overlay.toml", descriptor("example.retail", SMS_REMIX_PLUGIN_ID)},
                                {"remix.json", remix_json}, {"assets/tiles.sms", "not allowed"}});
    write_zip("unasked.smsmod", {{"overlay.toml", descriptor("example.unasked", "fixture.ok")}, {"remix.json", remix_json}});
    write_zip("sim.smsmod", {{"overlay.toml", descriptor("example.sim", "fixture.ok")}});

    unsigned char identity[32], plain[32], other[32];
    std::memset(plain, 0x5a, 32);
    sms_content_load();
    CHECK(sms_content_count() == 0);

    // ---- an executable built without the adapter: nothing is registered ----
    // A package with data files is not a descriptor package: refused whole.
    CHECK(!sms_content_install("example.smsmod"));
    CHECK(sms_content_count() == 0 && installed_dirs() == 0);
    // A descriptor that names the remix callback installs, but once enabled the
    // engine does not know the id and the launch is refused, not ignored.
    CHECK(sms_content_install("bare.smsmod") && sms_content_count() == 1);
    CHECK(launch(identity) == 1);
    CHECK(sms_content_enable("example.bare", 1));
    CHECK(launch(identity) != 1);
    CHECK(!sms_remix_active() && begins == 1);
    CHECK(sms_content_enable("example.bare", 0));
    CHECK(read_log().empty());

    // ---- an executable built with the adapter ----
    sms_remix_set_identity(g_game_spec.short_name, g_game_spec.display_name);
    CHECK(sms_content_register_presentation_hook(SMS_REMIX_PLUGIN_ID, sms_remix_package_hook, nullptr, SMS_REMIX_DATA_EXTENSIONS));
    CHECK(sms_content_register_presentation_hook(SMS_REMIX_PLUGIN_ID, sms_remix_package_hook, nullptr, SMS_REMIX_DATA_EXTENSIONS));
    CHECK(!sms_content_register_presentation_hook("Bad Id", sms_remix_package_hook, nullptr, ""));
    // Data files only with the declared extensions, and only for a package
    // that asks for the presentation callback.
    CHECK(!sms_content_install("retail.smsmod"));
    CHECK(!sms_content_install("unasked.smsmod"));
    CHECK(sms_content_count() == 1 && installed_dirs() == 1);
    CHECK(sms_content_install("example.smsmod") && sms_content_count() == 2);
    CHECK(!sms_content_install("example.smsmod"));
    SmsContentInfo info;
    CHECK(sms_content_get(1, &info) && !std::strcmp(info.id, "example.visual-remix") && !info.enabled && !info.has_source);

    // Installed but not enabled (the default): nothing happens at all.
    begins = 0;
    CHECK(launch(identity) == 1);
    CHECK(!sms_remix_active() && begins == 0 && !std::memcmp(identity, plain, 32));
    CHECK(read_log().empty());

    // Enabled: active from the package's own installed directory. It is not a
    // simulation hook: no transaction and no change to the plan identity that
    // save states and netplay are bound to.
    CHECK(sms_content_enable("example.visual-remix", 1));
    CHECK(launch(identity) == 1);
    CHECK(sms_remix_active() && begins == 0 && !std::memcmp(identity, plain, 32));
    {
        static uint32_t fb[SMS_SCREEN_W * SMS_SCREEN_H], copy[SMS_SCREEN_W * SMS_SCREEN_H];
        vdp_reset(false);
        for (int i = 0; i < 0x4000; i++) g_vdp.vram[i] = uint8_t(i * 11);
        for (int i = 0; i < 32; i++) g_vdp.cram[i] = uint8_t(i * 3);
        g_vdp.reg[1] = 0x40; g_vdp.reg[2] = 0xff; g_vdp.reg[5] = 0xff;
        vdp_render_frame(fb);
        std::memcpy(copy, fb, sizeof fb);
        const uint32_t *out = nullptr; int w = 0, h = 0;
        CHECK(sms_remix_frame(fb, 256, 192, 0, 0, 256, 192, &out, &w, &h));
        CHECK(out && w == 512 && h == 384);              // the sample pack asks for hd_scale 2
        CHECK(!std::memcmp(copy, fb, sizeof fb));
    }
    CHECK(read_log().empty());

    // Two enabled packages cannot both claim the callback.
    CHECK(sms_content_enable("example.bare", 1));
    CHECK(launch(identity) == 0);
    CHECK(sms_content_enable("example.bare", 0));

    // Disabled again: the next launch ends it and nothing re-activates.
    CHECK(sms_content_enable("example.visual-remix", 0));
    CHECK(launch(identity) == 1);
    CHECK(!sms_remix_active());
    CHECK(read_log().empty());

    // A simulation package keeps its own identity whether or not the remix is on.
    CHECK(sms_content_install("sim.smsmod") && sms_content_enable("example.sim", 1));
    CHECK(launch(identity) == 1 && begins == 1 && sim_hooks == 1);
    CHECK(std::memcmp(identity, plain, 32) != 0 && !sms_remix_active());
    CHECK(sms_content_enable("example.visual-remix", 1));
    CHECK(launch(other) == 1 && begins == 2 && sim_hooks == 2);
    CHECK(!std::memcmp(identity, other, 32) && sms_remix_active());
    CHECK(sms_content_enable("example.sim", 0));

    // A package whose remix data names another game is refused by the core:
    // one line, the launch itself continues.
    sms_remix_set_identity("another-game", "Another Game");
    CHECK(launch(identity) == 1);
    CHECK(!sms_remix_active());
    CHECK(count_of(read_log(), "[smsgg_remix] package disabled: ") == 1 && count_of(read_log(), "\n") == 1);
    sms_remix_set_identity(g_game_spec.short_name, g_game_spec.display_name);
    CHECK(launch(identity) == 1 && sms_remix_active());
    sms_remix_shutdown();
    CHECK(!sms_remix_active() && count_of(read_log(), "\n") == 1);

    // The original image was only read.
    std::ifstream again("target.sms", std::ios::binary);
    CHECK(std::string((std::istreambuf_iterator<char>(again)), std::istreambuf_iterator<char>()) == image);

    std::fflush(stderr);
    if (g_failures){ std::printf("%d check(s) failed\n", g_failures); return 1; }
    std::puts("visual_remix_runtime: OK");
    return 0;
}
