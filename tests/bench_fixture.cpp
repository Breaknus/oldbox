#include "machine.hpp"
#include "tools/bench_frame.hpp"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <iterator>

using namespace oldbox;

int main(int argc, char**) try {
    if (argc != 1) throw Error("no arguments are accepted");

    // Test the same fingerprint routine the CLI calls. The third pixel on
    // each row is padding, and must not affect the result.
    constexpr u32 pixels[] = {0xff112233, 0xff445566, 0xdeadbeef,
                              0xff778899, 0xffaabbcc, 0xdeadbeef};
    const auto image = bench::fingerprint({pixels, 2, 2, 3, 0});
    if (image.width != 2 || image.height != 2 || image.hash != 0x40f004e9854d60f9ull)
        throw Error("incorrect image fingerprint");
    for (const auto frame : {VideoFrame{}, VideoFrame{pixels, 2, 2, 1, 0}}) {
        bool rejected = false;
        try { (void)bench::fingerprint(frame); }
        catch (const Error&) { rejected = true; }
        if (!rejected) throw Error("missing or malformed frame was accepted");
    }

    // Atomically reserve a fresh subdirectory before writing any fixture files.
    // A previous output directory, file or symlink must never be reused.
    namespace fs = std::filesystem;
    constexpr auto output = "bench-fixture";
    std::error_code ec;
    if (!fs::create_directory(output, ec)) {
        throw Error("cannot create fresh output directory '" + std::string(output) +
                    "': " + (ec ? ec.message() : "already exists"));
    }
    fs::current_path(output, ec);
    if (ec) throw Error("cannot enter fixture output directory: " + ec.message());

    // A tiny synthetic firmware program. It runs from the reset vector,
    // polls the real emulated 8042 and writes received bytes to VGA text
    // memory. No commercial BIOS or floppy is required for this fixture.
    std::vector<u8> rom(0x40000, 0x90);
    const u8 reset[] = {0xea, 0x00, 0x00, 0x00, 0xf0}; // JMP F000:0000
    const u8 body[] = {
        0xb8, 0x00, 0xb8, // mov ax, B800h
        0x8e, 0xc0,       // mov es, ax
        0x31, 0xff,       // xor di, di
        0xb4, 0x70,       // mov ah, 70h (visible background even without a font ROM)
        0xe4, 0x64,       // poll: in al, 64h
        0xa8, 0x01,       // test al, 1
        0x74, 0xfa,       // jz poll
        0xe4, 0x60,       // in al, 60h
        0xab,             // stosw
        0xeb, 0xf5,       // jmp poll
    };
    std::copy(std::begin(reset), std::end(reset), rom.begin() + 0x3fff0);
    std::copy(std::begin(body), std::end(body), rom.begin() + 0x30000);
    write_file("bios.bin", rom);

    SystemConfig cfg;
    cfg.firmware.bios_path = "bios.bin";
    cfg.memory.size_mb = 8;
    cfg.sched_mhz = 4;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.cmos_image_enabled = false;
    auto machine = std::make_unique<Machine>(cfg);
    machine->reset();
    machine->save_state("good.obx");
    machine->cpu().state().shutdown = true;
    machine->save_state("shutdown.obx");
    return 0;
} catch (const Error& e) {
    std::fprintf(stderr, "bench fixture: %s\n", e.what());
    return 1;
}
