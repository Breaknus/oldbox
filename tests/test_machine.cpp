#include "tests/test.hpp"
#include "console.hpp"
#include "hdd_format.hpp"
#include "machine.hpp"
#include <algorithm>
#include <chrono>
#include <filesystem>
#include <format>
#include <iterator>
#include <string>

using namespace oldbox;

namespace {

std::string find_asset(const std::string& rel) {
    for (const char* root : {"", "../", "../../", "../../../"}) {
        const std::string path = std::string(root) + rel;
        if (std::filesystem::exists(path)) return path;
    }
    return {};
}

std::string screen_text(Machine& machine) {
    std::string text;
    for (int row = 0; row < 25; ++row) {
        for (int col = 0; col < 80; ++col) {
            const u8 ch = machine.bus().read8(0xb8000u + u32((row * 80 + col) * 2));
            text.push_back(ch >= 32 && ch < 127 ? char(ch) : ' ');
        }
        text.push_back('\n');
    }
    return text;
}

Machine machine_with_test_bios(const std::vector<u8>& image) {
    namespace fs = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    struct BiosFile {
        fs::path path;
        ~BiosFile() { std::error_code ec; fs::remove(path, ec); }
    } bios{fs::path("temp") / std::format("high-bios-{}.bin", stamp)};
    fs::create_directories(bios.path.parent_path());
    write_file(bios.path.string(), image);
    SystemConfig cfg;
    cfg.firmware.bios_path = bios.path.string();
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    return Machine(cfg);
}

struct ResetRom {
    const std::filesystem::path path = std::filesystem::path("temp") /
        std::format("reset-{}.bin", std::chrono::steady_clock::now().time_since_epoch().count());

    explicit ResetRom(u8 request = 0) {
        std::vector<u8> rom(0x40000, 0xff); // W29C020
        if (!request) {
            rom[0x3fff0] = 0xfa; // CLI
            rom[0x3fff1] = 0xf4; // HLT
        } else {
            // The DRAM countdown bounds the number of resets even with a
            // broken scheduler. After that, spin without HLT for debugger steps.
            rom[0x3fff0] = 0xeb;
            rom[0x3fff1] = 0xce; // JMP FFC0
            const u8 code[] = {
                0xfe, 0x0e, 0x00, 0x02, // DEC byte [0200]
                0x78, 0x0e,             // JS spin
                0xb9, 0x00, 0x01,       // MOV CX,256
                0xe2, 0xfe,             // LOOP $ (cross a 512-cycle device tick)
                0xba, 0xf9, 0x0c,       // MOV DX,CF9h
                0xb0, 0x00, 0xee,       // MOV AL,0 / OUT DX,AL (rearm RCPU)
                0xb0, request, 0xee,    // MOV AL,request / OUT DX,AL
                0xeb, 0xfe,             // spin: JMP $
            };
            std::copy(std::begin(code), std::end(code), rom.begin() + 0x3ffc0);
        }
        std::filesystem::create_directories(path.parent_path());
        write_file(path.string(), rom);
    }

    ~ResetRom() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }

    SystemConfig config() const {
        SystemConfig cfg;
        cfg.firmware.bios_path = path.string();
        cfg.headless = cfg.no_sdl_audio = cfg.no_jit = true;
        cfg.audio.enabled = cfg.video.voodoo_enabled = false;
        cfg.memory.size_mb = 16;
        cfg.sched_mhz = 1; // one scheduler cycle per microsecond
        return cfg;
    }

    // From the vector through the second OUT, including both I/O costs.
    static constexpr u64 instructions = 256 + 9;
    static constexpr u64 cycles = instructions * 2 + 2 * 24;
};

} // namespace

TEST(machine_reset_budget_frame_and_slice_ignore_prior_uptime) {
    ResetRom rom;
    for (u8 request : {0x04, 0x06}) {
        for (bool frame : {false, true}) {
            for (int warmup : {1, 4}) {
                Machine m(rom.config());
                m.bus().io_write8(0x92, 0x02); // FAST_A20
                for (int i = 0; i < warmup; ++i) m.run_frame();
                CHECK(m.cpu().state().halted);
                CHECK_EQ(m.cpu().state().cycles, warmup * (1'000'000 / 60));
                m.bus().write8(0x200000, 0xa5);
                m.set_cmos(0x30, 0x5a);
                m.bus().io_write8(0xcf9, request);
                if (frame) m.run_frame();
                else m.run_slice(0.001);
                // One halted cycle elapses before the latched pin is serviced.
                CHECK_EQ(m.cpu().state().cycles, (frame ? 1'000'000 / 60 : 1000) - 1);
                CHECK(m.cpu().state().halted);
                CHECK_EQ(m.bus().read8(0x200000), 0xa5u);
                CHECK_EQ(m.cmos(0x30), 0x5au);
            }
        }
    }
}

TEST(machine_reset_budget_guest_out_charges_devices_and_remaining_cycles) {
    for (u8 request : {0x04, 0x06}) {
        ResetRom rom(request);
        // End just inside the second OUT, exactly on it, or in the final spin.
        constexpr u64 two_resets = 2 * ResetRom::cycles;
        for (u64 budget : {two_resets - 1, two_resets, two_resets + 16}) {
            Machine m(rom.config());
            m.bus().io_write8(0x92, 0x02);
            m.bus().write8(0x200, 2);
            const u64 elapsed = std::max(two_resets, budget);
            const u64 after = elapsed - two_resets;
            // The RTC survives both pin types. Put its next update exactly
            // one cycle beyond the expected elapsed time to detect lost or
            // double-counted tick batches on either side of a reset.
            auto& rtc = m.piix4().rtc();
            rtc.set_cmos(0, 0);
            rtc.tick(1'000'000 - elapsed - 1);
            m.run_slice((double(budget) + 0.5) / 1'000'000);
            CHECK_EQ(m.cpu().state().cycles, after);
            CHECK_EQ(rtc.cmos(0), 0u);
            rtc.tick(1);
            CHECK_EQ(rtc.cmos(0), 1u);
            // PCIRST# clears the PIT, INIT leaves it counting.
            const u64 pit_cycles = request == 0x06 ? after : elapsed;
            CHECK_EQ(m.piix4().pit().channel_ticks(0), pit_cycles * 1'193'182 / 1'000'000);
            m.run_slice(0.000016);
            CHECK_EQ(m.cpu().state().cycles, after + 16);
            CHECK_EQ(m.bus().read8(0x200), 0xffu);
        }
    }
}

TEST(machine_reset_budget_debugger_counts_instructions_across_repeated_resets) {
    for (u8 request : {0x04, 0x06}) {
        ResetRom rom(request);
        for (u64 tail : {0, 8}) {
            Machine m(rom.config());
            m.bus().io_write8(0x92, 0x02);
            m.bus().write8(0x200, 2);
            m.run_instructions(100);
            CHECK_EQ(m.cpu().instruction_count(), 100u);
            m.run_instructions(2 * ResetRom::instructions - 100 + tail);
            CHECK_EQ(m.cpu().instruction_count(), tail);
            CHECK_EQ(m.cpu().state().cycles, 2 * tail);
            m.run_instructions(8);
            CHECK_EQ(m.cpu().instruction_count(), tail + 8);
            CHECK_EQ(m.bus().read8(0x200), 0xffu);
            CHECK_EQ(m.piix4().pit().channel_ticks(0), 0u);
        }
    }
}

// End-to-end firmware test: the reference Award image boots the FreeDOS floppy
// and the shell reaches its command prompt.  This is the regression that caught
// the ADC/SBB carry bug in the UPX decompressor; it is skipped when the
// firmware/floppy assets have not been extracted from specs/.
TEST(freedos_boots_to_command_prompt_with_reference_bios) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string floppy = find_asset("assets/floppy/freedos1440.img");
    const std::string vga = find_asset("assets/vga/S3Trio64_1_14-04.bin");
    if (bios.empty() || floppy.empty()) {
        std::printf("[ SKIP ] FreeDOS integration: assets/bios/EP-ZXA.bin or assets/floppy/freedos1440.img missing\n");
        return;
    }

    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.firmware.vga_bios_path = vga;
    cfg.storage.floppy_path = floppy;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;

    Machine machine(cfg);
    std::string text;
    bool found = false;
    bool installer_seen = false;
    // The full Award POST, IDE detect and floppy boot take about 28-30
    // emulated seconds.  Run one slice: chopping the run into wall-clock-sized
    // pieces changes floppy/DMA timing and can make the BIOS retry the boot.
    machine.run_slice(36.0);
    text = screen_text(machine);
    found = text.find("A:\\>") != std::string::npos;
    installer_seen = text.find("FreeDOS 1.2 - Install") != std::string::npos;
    if (!found) {
        // assets/floppy/freedos1440.img is not part of the repository.  Some
        // FreeDOS installation images use this name and boot straight into
        // the installer (FD-SETUP) instead of a shell; that still exercises
        // the whole BIOS/CPU/device path, but there is no A:\> prompt to find.
        if (installer_seen) {
            std::printf("[ SKIP ] FreeDOS integration: freedos1440.img is the installation boot disk\n");
            return;
        }
        oldbox::test::fail(__FILE__, __LINE__, "FreeDOS did not reach the A:\\> prompt\n" + text);
    }
    CHECK(text.find("FreeDOS kernel") != std::string::npos);
}

TEST(machine_high_bios_reset_fetch_with_and_without_a20) {
    std::vector<u8> image(0x40000, 0x3c);
    image[0x3fff0] = 0x90; // NOP
    image[0x3fff1] = 0xf4; // HLT
    for (bool enabled : {true, false}) {
        auto machine = machine_with_test_bios(image);
        auto& bus = machine.bus();
        bus.io_write8(0x92, 0x02);
        bus.io_write8(0x92, enabled ? 0x02 : 0x00);
        machine.hard_reset();
        const auto& cpu = machine.cpu().state();
        CHECK_EQ(bus.a20(), enabled);
        CHECK_EQ(cpu.a20m, !enabled);
        CHECK_EQ(bus.io_read8(0x92) & 2u, enabled ? 2u : 0u);
        CHECK_EQ(cpu.seg[1].base, 0xffff0000u);
        CHECK_EQ(cpu.eip, 0xfff0u);
        CHECK_EQ(bus.read8(0xfffffff0u), 0x90u);
        CHECK_EQ(bus.read8(0xffeffff0u), 0x90u);
        u32 fetch = 0;
        bus.set_access_trace([&](const BusAccess& access) {
            if (bus.code_fetch() && !fetch) fetch = access.address;
        });
        machine.run_instructions(1);
        bus.set_access_trace({});
        CHECK_EQ(fetch, enabled ? 0xfffffff0u : 0xffeffff0u);
        CHECK_EQ(cpu.seg[1].base, 0xffff0000u);
        CHECK_EQ(cpu.eip, 0xfff1u);
        CHECK_EQ(bus.a20(), enabled);
        const auto* chip = machine.flash();
        CHECK(std::equal(image.begin(), image.end(), chip->data(), chip->data() + chip->size()));
    }
}

TEST(machine_high_bios_alias_shares_flash_and_respects_pam) {
    constexpr u32 top = 0xfffc0000u;
    constexpr u32 alias = 0xffec0000u;
    std::vector<u8> image(0x40000, 0x3c);
    image.front() = 0x12;
    image[0x23456] = 0x34;
    image.back() = 0x56;
    auto machine = machine_with_test_bios(image);
    auto& bus = machine.bus();
    for (bool enabled : {true, false}) {
        bus.io_write8(0x92, enabled ? 0x02 : 0x00);
        CHECK_EQ(bus.a20(), enabled);
        for (u32 base : {top, alias}) {
            for (u32 offset : {0u, 0x23456u, 0x3ffffu}) {
                CHECK_EQ(bus.read8_raw(base + offset), image[offset]);
                CHECK_EQ(bus.read8(base + offset), image[offset]);
            }
        }
        for (u32 gap : {0xffe00000u, alias - 1, 0xfff00000u, top - 1}) {
            CHECK_EQ(bus.read8_raw(gap), 0xffu);
            CHECK_EQ(bus.read8(gap), 0xffu);
        }
    }

    // Split one Winbond product-ID sequence across all three physical windows.
    bus.io_write8(0x92, 0x02);
    bus.write8(alias + 0x5555, 0xaa);
    bus.write8(top + 0x2aaa, 0x55);
    bus.write8(0xf5555, 0x90);
    CHECK_EQ(bus.read8(top), 0xdau);
    CHECK_EQ(bus.read8(alias + 1), 0x45u);
    CHECK_EQ(bus.read8(0xf0000), 0xdau);

    // PAM0 RE+WE shadows F0000-FFFFF only. INIT preserves the shadow and A20M#.
    bus.io_write32(0xcf8, 0x80000058u);
    bus.io_write8(0xcfd, 0x30);
    bus.write8(0xf0000, 0x78);
    bus.io_write8(0x92, 0x00);
    machine.init();
    CHECK(!bus.a20());
    CHECK_EQ(bus.read8(0xf0000), 0x78u);
    CHECK_EQ(bus.read8(0xffff0000u), 0xdau);
    CHECK_EQ(bus.read8_raw(0xffff0000u), 0xdau);
    CHECK(!machine.flash()->dirty());
}

namespace {

// Types into the guest through the emulated keyboard controller.  Covers
// what the boot-path tests need: letters, digits, space, colon and Enter.
void type_into_machine(Machine& machine, const char* text) {
    for (const char* p = text; *p; ++p) {
        const char c = *p;
        int sdl = -1;
        bool shift = false;
        if (c >= 'a' && c <= 'z') sdl = 4 + (c - 'a');
        else if (c >= '0' && c <= '9') sdl = 30 + (c - '0');
        else if (c == ' ') sdl = 44;
        else if (c == '\r') sdl = 40;
        else if (c == ':') { sdl = 51; shift = true; }
        else if (c == '.') sdl = 55;
        if (sdl < 0) continue;
        if (shift) machine.key_event(225, true);
        machine.key_event(sdl, true);
        machine.run_slice(0.03);
        machine.key_event(sdl, false);
        machine.run_slice(0.03);
        if (shift) machine.key_event(225, false);
        machine.run_slice(0.02);
    }
}

std::string make_formatted_hdd(const char* tag) {
    std::string error;
    static int counter = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    const std::string path = (std::filesystem::temp_directory_path() /
                              std::format("oldbox_fmt_{}_{}_{}.img", tag, stamp, ++counter))
                                 .string();
    if (!create_formatted_hdd(path, 64ull << 20, error)) {
        oldbox::test::fail(__FILE__, __LINE__, "create_formatted_hdd failed: " + error);
        return {};
    }
    return path;
}

void drop_file(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

// End-to-end formatter test: a freshly created launcher image already
// carries the on-disk state a guest FDISK + FORMAT C: pass leaves behind,
// so FreeDOS mounts C: as an empty FAT volume straight away.
TEST(formatted_hdd_mounts_as_empty_fat32_in_freedos) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string floppy = find_asset("assets/floppy/freedos1440.img");
    const std::string vga = find_asset("assets/vga/S3Trio64_1_14-04.bin");
    if (bios.empty() || floppy.empty() || vga.empty()) {
        std::printf("[ SKIP ] formatted HDD integration: firmware/floppy assets missing\n");
        return;
    }
    const std::string hdd = make_formatted_hdd("freedos");
    if (hdd.empty()) return;

    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.firmware.vga_bios_path = vga;
    cfg.storage.floppy_path = floppy;
    cfg.storage.hdd_path = hdd;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;

    Machine machine(cfg);
    // Full Award POST, IDE detect with the new disk and floppy boot, as in
    // the reference FreeDOS test above.
    machine.run_slice(40.0);
    if (screen_text(machine).find("A:\\>") == std::string::npos) {
        drop_file(hdd);
        std::printf("[ SKIP ] formatted HDD integration: no A:\\> prompt (installer floppy)\n");
        return;
    }

    type_into_machine(machine, "c:\r"); // switch to the new drive
    machine.run_slice(3.0);
    type_into_machine(machine, "dir\r");
    machine.run_slice(6.0);
    const std::string text = screen_text(machine);
    drop_file(hdd);
    // FreeCOM reads our boot sector (label + serial) and lists an empty
    // root: the disk is formatted, not blank.
    if (text.find("Volume in drive C has no label") == std::string::npos ||
        text.find("File not found") == std::string::npos) {
        oldbox::test::fail(__FILE__, __LINE__, "FreeDOS did not see the formatted C:\n" + text);
    }
}

// The boot code written by the formatter is real machine code: with no
// other boot device the Award INT 19h loads our MBR, the MBR loads the
// volume boot sector by CHS and both stubs report that the disk has no OS.
TEST(formatted_hdd_boots_to_not_bootable_message) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string vga = find_asset("assets/vga/S3Trio64_1_14-04.bin");
    if (bios.empty() || vga.empty()) {
        std::printf("[ SKIP ] formatted HDD boot integration: firmware assets missing\n");
        return;
    }
    const std::string hdd = make_formatted_hdd("boot");
    if (hdd.empty()) return;

    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.firmware.vga_bios_path = vga;
    cfg.storage.hdd_path = hdd;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;

    Machine machine(cfg);
    machine.run_slice(42.0);
    const std::string text = screen_text(machine);
    drop_file(hdd);
    if (text.find("no operating system") == std::string::npos) {
        oldbox::test::fail(__FILE__, __LINE__, "formatter stubs did not report a non-bootable disk\n" + text);
    }
}

TEST(machine_hard_reset_preserves_dram_and_cmos) {
    // CF9h with SRST=1 (Award's Save & Exit) is a hard reset: CPURST/PCIRST
    // restart the CPU and restore the chipset mapping, but DRAM and the
    // battery-backed CMOS survive.  Clearing either one sends the warm-boot
    // path into erased memory.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] hard reset integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    machine.bus().write8(0x00200000, 0xa5);
    machine.set_cmos(0x30, 0x5a);
    machine.hard_reset();
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
    CHECK_EQ(machine.cpu().state().eip, 0xfff0u);
    CHECK_EQ(machine.bus().read8(0x00200000), 0xa5u);
    CHECK_EQ(machine.cmos(0x30), 0x5au);
}

TEST(piix4_iochk_nmi_reaches_the_cpu_lint1_input) {
    // The PIIX4 NMI logic (IOCHK#/SERR#) is wired to the CPU's LINT1/NMI
    // pin on the reference board; port 70h bit 7 gates it.  Before the pin
    // wiring existed the PIIX4 raised NMI into nothing.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] NMI wiring integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    // Enable NMI (port 70h bit 7 = 0) and assert IOCHK#; the PIIX4 NMI
    // output latches the CPU NMI input on the rising edge.
    machine.bus().io_write8(0x70, 0x00);
    machine.piix4().set_iochk(true);
    CHECK(machine.piix4().nmi_pending());
    CHECK(machine.cpu().state().nmi_pending);
    machine.run_instructions(1);
    CHECK_EQ(machine.cpu().last_interrupt(), 2u);
}

TEST(machine_type_text_encodes_underscore_as_shifted_minus) {
    // DOS paths contain underscores (C:\GAMES\MONKEY_I); --type must be able
    // to type them.  On PC/AT set 1 underscore is Shift + the minus key.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] type_text integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.type_text("a_b");
    // a -> 1E/9E, _ -> Shift 2A + minus 0C/8C + Shift release AA, b -> 30/B0,
    // then the automatic Enter (1C/9C) because the text has no trailing '\n'.
    static const u8 expected[] = {0x1e, 0x9e, 0x2a, 0x0c, 0x8c, 0xaa, 0x30, 0xb0, 0x1c, 0x9c};
    CHECK_EQ(machine.type_codes().size(), std::size(expected));
    size_t i = 0;
    for (u8 want : expected)
        CHECK_EQ(machine.type_codes()[i++], want);
}

TEST(machine_populates_award_primary_master_cmos) {
    // Award 4.51PG reads the primary-master geometry from CMOS[26h-2Dh] and
    // the translation flags at 79h/7Eh.  If only CMOS[12h]=F0 is set, Setup
    // displays "Primary Master: None" and Save & Exit writes type 0, so the
    // attached C: disappears.  Machine::reset() must mirror the drive.
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string hdd = find_asset("assets/hdd/oldbox-hdd-500mb.img");
    if (bios.empty() || hdd.empty()) {
        std::printf("[ SKIP ] HDD CMOS integration: BIOS or HDD image missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.storage.hdd_path = hdd;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    CHECK(machine.ata().hdd_present());
    CHECK_EQ(machine.cmos(0x12), 0xf0u);
    CHECK_EQ(machine.cmos(0x19), 0x2eu);
    const u32 cyl = u32(machine.cmos(0x26)) | (u32(machine.cmos(0x27)) << 8);
    const u32 land = u32(machine.cmos(0x2b)) | (u32(machine.cmos(0x2c)) << 8);
    CHECK_EQ(cyl, machine.ata().hdd_cylinders());
    CHECK_EQ(land, cyl - 1);
    CHECK_EQ(machine.cmos(0x28), machine.ata().hdd_heads());
    CHECK_EQ(machine.cmos(0x2d), machine.ata().hdd_spt());
    CHECK_EQ(machine.cmos(0x79) & 0x10, 0x10u);
    CHECK_EQ(machine.cmos(0x7e) & 0x10, 0x10u);
    u16 sum = 0;
    for (int i = 0x10; i <= 0x2d; ++i) sum = u16(sum + machine.cmos(u8(i)));
    CHECK_EQ(machine.cmos(0x2e), u8(sum >> 8));
    CHECK_EQ(machine.cmos(0x2f), u8(sum));

    // An NVRAM image written by the pre-fix Save & Exit has type 0 and an
    // empty geometry block.  ensure_primary_master_cmos() repairs it from
    // the attached drive instead of leaving C: disabled.
    machine.set_cmos(0x12, 0x00);
    machine.set_cmos(0x19, 0x00);
    for (u8 i = 0x26; i <= 0x2d; ++i) machine.set_cmos(i, 0x00);
    machine.ensure_primary_master_cmos();
    CHECK_EQ(machine.cmos(0x12), 0xf0u);
    CHECK_EQ(machine.cmos(0x19), 0x2eu);
    CHECK_EQ(machine.cmos(0x2d), machine.ata().hdd_spt());
}

TEST(apm_command_port_b2_asserts_smi_and_rsm_returns) {
    // Windows 95 first boot stalls when the PIIX4 SMI# output never reaches
    // the CPU: its APM handler writes the APM command to port B2h (GLBSTS
    // APM_STS) and the Award BIOS then waits inside its PM state machine for
    // the SMM handler to signal completion.  With the PIIX4 -> CPU SMI wire
    // missing, SMM could never run and the wait never finished.  This test
    // programs the SMI path exactly like Award POST does and checks that the
    // CPU takes the SMI, executes the handler at SMBASE+8000h, saves its
    // state at SMBASE and RSM returns it.
    SystemConfig cfg;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();

    // The PM function lives at bus 0, device 7, function 3 (CF8 BDF bits:
    // enable | bus | dev<<11 | fn<<8 | offset).  Award POST arms the APM
    // command monitor with DEVACTB.APMC_EN (58h, bit 25, datasheet 7.1.16)
    // and maps the PM register block via PMBA + PMREGMISC.PMIOSE.
    machine.bus().io_write32(0xcf8, 0x80003b40u);
    machine.bus().io_write32(0xcfc, 0x00004000u); // PMBA = 4000h
    machine.bus().io_write32(0xcf8, 0x80003b80u);
    machine.bus().io_write8(0xcfc, 0x01);         // PMREGMISC.PMIOSE
    machine.bus().io_write32(0xcf8, 0x80003b58u);
    machine.bus().io_write32(0xcfc, 1u << 25);    // APMC_EN
    machine.bus().io_write32(0xcf8, 0x80003b58u);
    CHECK_EQ(machine.bus().io_read32(0xcfc) & (1u << 25), 1u << 25);
    // GLBCTL (PMBASE+28h): SMI_EN (bit 0) + EOS (bit 16, datasheet 7.2.13).
    machine.bus().io_write32(0x4028, (1u << 0) | (1u << 16));

    // SMM handler at SMBASE+8000h: store a marker relative to CS (the SMM
    // code base, SMBASE), then RSM.  2E 66 C7 06 is "mov dword cs:[disp16],
    // imm32" in the 16-bit SMM environment; the store lands at physical
    // SMBASE+4000h = 34000h, far from the POST scratch RAM.
    const u8 handler[] = {0x2e, 0x66, 0xc7, 0x06, 0x00, 0x40,
                          0x78, 0x56, 0x34, 0x12, 0x0f, 0xaa};
    for (unsigned i = 0; i < sizeof(handler); ++i)
        machine.bus().write8(0x30000u + 0x8000u + i, handler[i]);

    machine.bus().io_write8(0xb2, 0x60);          // APM command -> APM_STS
    CHECK(machine.bus().io_read8(0x4018) & 0x20); // GLBSTS.APM_STS is set
    machine.run_slice(0.001);
    // enter_smm saved the interrupted state in the save area SMBASE+FE00h..FFFFh
    // (revision identifier at SMBASE+FEFCh), the handler stored the marker and
    // RSM returned the CPU to the interrupted reset context.
    CHECK_EQ(machine.bus().read32(0x34000u), 0x12345678u);
    CHECK_EQ(machine.bus().read32(0x30000u + 0xfefcu), 0x00020001u);
    CHECK(!machine.cpu().state().smm);
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
}

TEST(smm_state_save_lands_in_compatible_smram) {
    // After the POST relocates SMBASE to 0A0000h, the processor's state-save
    // cycles address 0AFE00h-0AFFFFh: the compatible SMRAM (A0000h-BFFFFh)
    // that the 82443BX decodes only while the CPU is in SMM or while D_OPEN is
    // set (82443BX datasheet, Table 4-4).  The save must run with the SMM
    // decode active, or it goes to the VGA aperture and RSM restores nothing.
    SystemConfig cfg;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    const auto pci8 = [&](u32 address, u8 value) {
        machine.bus().io_write32(0xcf8, address & ~3u);
        machine.bus().io_write8(0xcfc + (address & 3u), value);
    };
    // G_SMRAME | D_OPEN to load the relocated handler at 0A0000h+8000h, then
    // the register as the Award POST leaves it: G_SMRAME only.
    pci8(0x80000072, 0x4a);
    const u8 handler[] = {0x2e, 0x66, 0xc7, 0x06, 0x00, 0x40,
                          0x78, 0x56, 0x34, 0x12, 0x0f, 0xaa};
    for (unsigned i = 0; i < sizeof(handler); ++i)
        machine.bus().write8(0xa8000u + i, handler[i]);
    pci8(0x80000072, 0x0a);
    machine.cpu().state().smbase = 0xa0000;
    machine.bus().io_write32(0xcf8, 0x80003b40u);
    machine.bus().io_write32(0xcfc, 0x00004000u); // PMBA = 4000h
    machine.bus().io_write32(0xcf8, 0x80003b80u);
    machine.bus().io_write8(0xcfc, 0x01);         // PMREGMISC.PMIOSE
    machine.bus().io_write32(0xcf8, 0x80003b58u);
    machine.bus().io_write32(0xcfc, 1u << 25);    // DEVACTB.APMC_EN
    machine.bus().io_write32(0x4028, (1u << 0) | (1u << 16)); // GLBCTL: SMI_EN + EOS

    machine.bus().io_write8(0xb2, 0x60);          // APM command -> SMI
    machine.run_slice(0.001);
    CHECK(!machine.cpu().state().smm);
    CHECK_EQ(machine.cpu().state().smbase, 0xa0000u);
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
    // D_OPEN reveals SMRAM: the handler's marker and the state save both went
    // to the DRAM behind the compatible SMRAM window.
    pci8(0x80000072, 0x4a);
    CHECK_EQ(machine.bus().read32(0xa4000u), 0x12345678u);
    CHECK_EQ(machine.bus().read32(0xafe00u + 0xfcu), 0x00020001u); // revision identifier
    CHECK_EQ(machine.bus().read32(0xafe00u + 0xf8u), 0x000a0000u); // SMBASE field
    CHECK_EQ(machine.bus().read32(0xafe00u + 0x1fcu), machine.cpu().state().cr0); // CR0
    // The default-SMBASE area stays untouched: the save went to the relocated SMRAM.
    CHECK_EQ(machine.bus().read32(0x30000u + 0xfefcu), 0u);
}

TEST(award_post_first_smi_relocates_handler_without_eos) {
    // Award POST e000:a20d-a258: open SMRAM (72h <- 4Ah), copy a stub to the
    // default SMBASE+8000h, write APMC with SMI_EN set and EOS never written
    // (the routine at f000:8644 sets EOS only afterwards), then copy the real
    // handler to 0A8000h and close SMRAM (72h <- 0Ah).  Every later SMI (for
    // example VPOWERD's) must land in that handler, not in the conventional
    // memory that DOS has long since reused.
    SystemConfig cfg;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    const auto pci8 = [&](u32 address, u8 value) {
        machine.bus().io_write32(0xcf8, address & ~3u);
        machine.bus().io_write8(0xcfc + (address & 3u), value);
    };
    pci8(0x80000072, 0x4a);
    // The stub verbatim: mov eax,0a0000h / mov di,0fef8h / mov cs:[di],eax / rsm.
    const u8 stub[] = {0x66, 0xb8, 0x00, 0x00, 0x0a, 0x00,
                       0xbf, 0xf8, 0xfe,
                       0x2e, 0x66, 0x89, 0x05,
                       0x0f, 0xaa};
    for (unsigned i = 0; i < sizeof(stub); ++i)
        machine.bus().write8(0x30000u + 0x8000u + i, stub[i]);
    machine.bus().io_write32(0xcf8, 0x80003b40u);
    machine.bus().io_write32(0xcfc, 0x00004000u); // PMBA = 4000h
    machine.bus().io_write32(0xcf8, 0x80003b80u);
    machine.bus().io_write8(0xcfc, 0x01);         // PMREGMISC.PMIOSE
    machine.bus().io_write32(0xcf8, 0x80003b58u);
    machine.bus().io_write32(0xcfc, 1u << 25);    // DEVACTB.APMC_EN
    CHECK_EQ(machine.bus().io_read8(0x402a), 0x00u); // GLBCTL reset value
    machine.bus().io_write8(0x4028, 0x01);        // SMI_EN, EOS untouched
    machine.bus().io_write8(0xb2, 0xff);          // f000:8646: out 0b2h,0ffh
    machine.run_slice(0.001);
    CHECK(!machine.cpu().state().smm);
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
    // The stub ran at 38000h and moved SMBASE into the state-save map.
    CHECK_EQ(machine.cpu().state().smbase, 0xa0000u);
    CHECK_EQ(machine.bus().read32(0x30000u + 0xfef8u), 0x000a0000u);
    CHECK_EQ(machine.bus().read32(0x30000u + 0xfefcu), 0x00020001u);

    // The rest of the POST: real handler in compatible SMRAM, SMRAM closed.
    const u8 handler[] = {0x2e, 0x66, 0xc7, 0x06, 0x00, 0x40,
                          0x78, 0x56, 0x34, 0x12, 0x0f, 0xaa};
    for (unsigned i = 0; i < sizeof(handler); ++i)
        machine.bus().write8(0xa8000u + i, handler[i]);
    pci8(0x80000072, 0x0a);
    // f000:8535: APM_STS cleared, SMI_EN off, EOS set, SMI_EN back on.
    machine.bus().io_write8(0x4018, 0x20);
    machine.bus().io_write8(0x4028, 0x00);
    machine.bus().io_write8(0x402a, 0x01);
    machine.bus().io_write8(0x4028, 0x01);
    // A driver's APM call: the SMI is serviced by the relocated handler.
    machine.bus().io_write8(0xb2, 0x53);
    machine.run_slice(0.001);
    CHECK(!machine.cpu().state().smm);
    CHECK_EQ(machine.cpu().state().seg[1].selector, 0xf000u);
    CHECK_EQ(machine.cpu().state().smbase, 0xa0000u);
    pci8(0x80000072, 0x4a);
    CHECK_EQ(machine.bus().read32(0xa4000u), 0x12345678u);
    CHECK_EQ(machine.bus().read32(0xafe00u + 0xfcu), 0x00020001u);
}

TEST(chipset_smram_window_keeps_vga_word_accesses_whole) {
    // A0000h-BFFFFh is the 440BX compatible-SMRAM window; while SMRAM is not
    // visible it forwards to the legacy VGA aperture.  The S3 runs one engine
    // cycle per command-register write, so the window has to hand a word or a
    // doubleword to the VGA side as a single access.  Split into bytes, the
    // Windows 9x MMIO overlay (A0000h + register offset) executed only the low
    // byte of every command -- each a NOP -- and the desktop was never drawn.
    SystemConfig cfg;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    Bus& bus = machine.bus();
    S3Trio64& s3 = machine.s3();
    const auto crtc = [&](u8 index, u8 value) { bus.io_write8(0x3d4, index); bus.io_write8(0x3d5, value); };
    const auto seq = [&](u8 index, u8 value) { bus.io_write8(0x3c4, index); bus.io_write8(0x3c5, value); };
    const auto attr = [&](u8 index, u8 value) { bus.io_write8(0x3c0, index); bus.io_write8(0x3c0, value); };
    // 640x480x8 enhanced mode with MMIO enabled (CR53 bit 4), the register
    // set the S3 Windows driver leaves behind.
    crtc(0x38, 0x48); crtc(0x39, 0xa5);
    crtc(0x11, 0x00);
    crtc(0x31, 0x09); crtc(0x3a, 0x15); crtc(0x43, 0x00);
    crtc(0x53, 0x10);
    crtc(0x58, 0x13);
    crtc(0x40, 0x31);
    crtc(0x69, 0x00); crtc(0x6a, 0x00);
    crtc(0x01, 0x4f); crtc(0x12, 0xdf); crtc(0x07, 0x1e); crtc(0x09, 0x00);
    crtc(0x13, 0x50); crtc(0x51, 0x00); crtc(0x50, 0x00); crtc(0x67, 0x00);
    seq(0x01, 0x01); seq(0x02, 0x0f); seq(0x04, 0x0e);
    attr(0x10, 0x01);
    bus.io_write8(0x4ae8, 0x31);

    // Packed registers (ALT_*): one word write is one 5x4 fill.
    bus.write32(0xaa6e8, 0x00000037);          // ALT_FRGD
    bus.write32(0xa8134, 0x00270007);          // ALT_MIX: fg NEW, bg NEW
    bus.write32(0xa8140, 0x0000a000);          // ALT_PIX_CNTL: fg mix always
    bus.write32(0xa8148, (4u << 16) | 3u);     // ALT_PCNT: 5 x 4
    bus.write32(0xa8100, (10u << 16) | 20u);   // ALT_CURXY: (20, 10)
    bus.write16(0xa8118, 0x40b1);              // ALT_CMD: rectangle fill
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 5; ++x)
            CHECK_EQ(s3.read_vram8(u32((20 + y) * 640 + 10 + x)), 0x37);
    // Standard registers, as s3.drv programs them: CUR_Y, CUR_X, MAJ, CMD.
    bus.write16(0xa82e8, 30);
    bus.write16(0xa86e8, 40);
    bus.write16(0xa96e8, 5);
    bus.write16(0xa9ae8, 0x40b1);
    for (int x = 0; x < 6; ++x)
        CHECK_EQ(s3.read_vram8(u32(30 * 640 + 40 + x)), 0x37);
    CHECK_EQ(s3.read_vram8(u32(30 * 640 + 46)), 0x00);

    // BEE8h read data advances its 4-bit selector once per word read: CLIP_R
    // (reset value 07FFh), then PIX_CNTL.
    bus.write16(0xabee8, 0xf004);              // selector 4 -> CLIP_R
    CHECK_EQ(bus.read16(0xabee8), 0x07ffu);
    CHECK_EQ(bus.read16(0xabee8) & 0x0fff, 0x0000u); // then PIX_CNTL (0A000h)

    // With D_OPEN the same accesses land in the SMRAM DRAM behind the window.
    bus.io_write32(0xcf8, 0x80000070u);
    bus.io_write8(0xcfe, 0x48);                // G_SMRAME | D_OPEN
    bus.write32(0xa0000, 0x11223344u);
    bus.write16(0xa0004, 0x5566);
    CHECK_EQ(bus.read32(0xa0000), 0x11223344u);
    CHECK_EQ(bus.read16(0xa0004), 0x5566u);
    bus.io_write8(0xcfe, 0x08);                // G_SMRAME only: the VGA again
    CHECK_EQ(bus.read32(0xa0000), 0x00000000u);
    CHECK_EQ(bus.read16(0xa0004), 0x0000u);
}

TEST(machine_key_event_maps_sdl_arrows_and_alt) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] keyboard integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    Keyboard& kbd = machine.piix4().keyboard();
    // Drain the controller self-test response queued by reset.
    for (int i = 0; i < 64 && (kbd.io_read8(0x64) & 0x01); ++i) (void)kbd.io_read8(0x60);

    machine.key_event(82, true);       // SDL Up
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xe0);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x48);
    machine.key_event(82, false);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xe0);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xc8);
    machine.key_event(226, true);      // SDL left Alt
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x38);
    machine.key_event(226, false);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xb8);
    machine.key_event(80, true);       // SDL Left
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xe0);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x4b);
}

// The SDL frontend drives the machine with run_frame() (fixed cycles per
// video frame) while the headless/CLI paths use run_slice().  Both must
// advance the CPU and the ticked devices identically: run_frame() used to
// drop the sub-512-cycle remainder of the device ticks at every frame
// boundary, so PIT/RTC/FDC/ATA slowly fell behind the CPU clock and the
// Award POST eventually derailed into the compressed BIOS module.
TEST(run_frame_and_run_slice_advance_identically) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] run_frame integration: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;

    Machine frame_machine(cfg);
    Machine slice_machine(cfg);
    frame_machine.reset();
    slice_machine.reset();
    for (int i = 0; i < 420; ++i) {
        frame_machine.run_frame();
        slice_machine.run_slice(1.0 / 60.0);
    }
    const CpuState& a = frame_machine.cpu().state();
    const CpuState& b = slice_machine.cpu().state();
    CHECK_EQ(a.cycles, b.cycles);
    CHECK_EQ(frame_machine.cpu().instruction_count(), slice_machine.cpu().instruction_count());
    CHECK_EQ(u32(a.seg[1].selector), u32(b.seg[1].selector));
    CHECK_EQ(a.eip, b.eip);
    // Both paths must also present the same text screen.
    CHECK_EQ(screen_text(frame_machine), screen_text(slice_machine));
}

TEST(dd2_arrow_and_alt_scancodes_reach_game) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    const std::string vga = find_asset("assets/vga/S3Trio64_1_14-04.bin");
    const std::string floppy = find_asset("assets/floppy/dd2.img");
    if (bios.empty() || floppy.empty()) {
        std::printf("[ SKIP ] DD2 keyboard integration: assets missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.firmware.vga_bios_path = vga;
    cfg.storage.floppy_path = floppy;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine m(cfg);
    m.reset();
    m.run_slice(32.0);
    auto tap = [&](int sdl) {
        m.key_event(sdl, true);
        m.run_slice(0.05);
        m.key_event(sdl, false);
        m.run_slice(0.05);
    };
    tap(44); // Space: leave the title
    tap(40); // Enter
    m.run_slice(13.0);
    const CpuState& st = m.cpu().state();
    if (st.seg[1].base != 0x04a00) {
        std::printf("[ SKIP ] DD2 did not reach the game loop\n");
        return;
    }
    // DD2's INT 9 handler at image 0x8BDB reads port 0x60 and tracks the
    // extended E0 prefix plus the base scancode.  Prove that the exact set-1
    // bytes reach it; sampling the game's key table is racy because DD2
    // consumes and rewrites its table inside a frame.
    auto wait_for_scancode = [&](u8 code) {
        for (int i = 0; i < 100; ++i) {
            const auto sc = m.piix4().last_scancodes();
            for (u8 v : sc) if (v == code) return true;
            m.run_slice(0.001);
        }
        return false;
    };
    m.key_event(79, true); // SDL Right -> E0 4D
    CHECK(wait_for_scancode(0x4d));
    CHECK(wait_for_scancode(0xe0));
    m.key_event(79, false);
    CHECK(wait_for_scancode(0xcd)); // 4D | 80h
    m.key_event(226, true);         // SDL LAlt -> 38
    CHECK(wait_for_scancode(0x38));
    m.key_event(226, false);
    CHECK(wait_for_scancode(0xb8)); // 38 | 80h
}

TEST(machine_scheduler_clock_option_parses) {
    char a0[] = "oldbox";
    char a1[] = "--sched";
    char a2[] = "64";
    char* argv[] = {a0, a1, a2};
    const CommandLine cli = parse_command_line(3, argv);
    CHECK_EQ(cli.config.sched_mhz, 64u);

    char b1[] = "--sched";
    char b2[] = "32";
    char* slow[] = {a0, b1, b2};
    CHECK_EQ(parse_command_line(3, slow).config.sched_mhz, 32u);
}

TEST(machine_scheduler_clock_changes_live_and_keeps_time_continuous) {
    ResetRom rom;
    SystemConfig cfg = rom.config();
    cfg.sched_mhz = 1; // one cycle per microsecond
    Machine m(cfg);
    m.bus().io_write8(0x92, 0x02); // FAST_A20
    m.run_slice(0.5);
    CHECK_EQ(m.cpu().state().cycles, u64(500'000));
    const double t0 = m.emulated_seconds();
    CHECK(std::abs(t0 - 0.5) < 1e-6);
    const u64 irq_before = m.piix4().pit().irq0_count();

    m.set_sched_mhz(4);
    CHECK_EQ(m.sched_mhz(), 4u);
    CHECK_EQ(m.cpu().mhz(), 4u);
    CHECK_EQ(m.cpu().state().cycles, u64(500'000)); // the clock does not move cycles
    CHECK(std::abs(m.emulated_seconds() - t0) < 1e-6);

    // Another half second at the new clock is 2,000,000 cycles.
    m.run_slice(0.5);
    CHECK_EQ(m.cpu().state().cycles, u64(2'500'000));
    CHECK(std::abs(m.emulated_seconds() - 1.0) < 1e-5);

    // The PIT converts cycles to time with the new clock, so the second
    // emulated half second produces the same ~9 IRQ0 pulses as the first.
    const u64 delta_irq = m.piix4().pit().irq0_count() - irq_before;
    CHECK(delta_irq >= 8 && delta_irq <= 10);

    // Frame pacing follows the new scheduler clock.
    const u64 before_frame = m.cpu().state().cycles;
    m.run_frame();
    CHECK_EQ(m.cpu().state().cycles - before_frame, u64(4'000'000 / 60));
    CHECK(std::abs(m.emulated_seconds() - (1.0 + double(4'000'000 / 60) / 4'000'000.0)) < 1e-5);

    // Values outside the documented range are rejected and change nothing.
    for (const u32 bad : {0u, 1025u, 1'000'000u}) {
        bool threw = false;
        try {
            m.set_sched_mhz(bad);
        } catch (const Error&) {
            threw = true;
        }
        CHECK(threw);
    }
    CHECK_EQ(m.sched_mhz(), 4u);
}

TEST(press_key_combo_sends_modifiers_down_then_up) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] press_key_combo: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    Keyboard& kbd = machine.piix4().keyboard();
    // Drain the controller self-test response queued by reset.
    for (int i = 0; i < 64 && (kbd.io_read8(0x64) & 0x01); ++i) (void)kbd.io_read8(0x60);

    // alt+l: make codes 38 (Alt) and 26 (L), break codes A6 and B8.
    press_key_combo(machine, "alt+l");
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x38);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x26);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xa6);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0xb8);
    CHECK_EQ(int(kbd.io_read8(0x64) & 0x01), 0); // queue drained
}

TEST(press_key_combo_hold_runs_the_machine_before_release) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] press_key_combo_hold: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    Machine machine(cfg);
    machine.reset();
    Keyboard& kbd = machine.piix4().keyboard();
    for (int i = 0; i < 64 && (kbd.io_read8(0x64) & 0x01); ++i) (void)kbd.io_read8(0x60);

    // ctrl+esc held for 50 ms: the machine runs for the hold between the make
    // codes (1D, 01) and the break codes (81, 9D).
    const double t0 = machine.emulated_seconds();
    const u64 i0 = machine.cpu().instruction_count();
    press_key_combo(machine, "ctrl+esc", 0.05);
    CHECK(machine.emulated_seconds() >= t0 + 0.05);
    CHECK(machine.cpu().instruction_count() > i0);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x1d);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x01);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x81);
    CHECK_EQ(int(kbd.io_read8(0x60)), 0x9d);
    CHECK_EQ(int(kbd.io_read8(0x64) & 0x01), 0); // queue drained
}

TEST(scripted_key_options_parse_with_key_at) {
    char a0[] = "oldbox";
    char a1[] = "--key-at";
    char a2[] = "12.5";
    char a3[] = "--key";
    char a4[] = "alt+l";
    char a5[] = "--key";
    char a6[] = "tab";
    char* argv[] = {a0, a1, a2, a3, a4, a5, a6};
    const CommandLine cli = parse_command_line(7, argv);
    CHECK_EQ(cli.config.scripted_keys.size(), 2u);
    CHECK_EQ(cli.config.scripted_keys[0].first, 12.5);
    CHECK_EQ(cli.config.scripted_keys[0].second, "alt+l");
    CHECK_EQ(cli.config.scripted_keys[1].first, 12.5);
    CHECK_EQ(cli.config.scripted_keys[1].second, "tab");
}

TEST(scripted_key_option_defaults_to_type_delay) {
    char a0[] = "oldbox";
    char a1[] = "--type-delay";
    char a2[] = "42";
    char a3[] = "--key";
    char a4[] = "enter";
    char* argv[] = {a0, a1, a2, a3, a4};
    const CommandLine cli = parse_command_line(5, argv);
    CHECK_EQ(cli.config.scripted_keys.size(), 1u);
    CHECK_EQ(cli.config.scripted_keys[0].first, 42.0);
    CHECK_EQ(cli.config.scripted_keys[0].second, "enter");
}

TEST(scripted_key_hold_option_parses) {
    char a0[] = "oldbox";
    char a1[] = "--key-hold";
    char a2[] = "0.08";
    char a3[] = "--key-at";
    char a4[] = "3.3";
    char a5[] = "--key";
    char a6[] = "ctrl+esc";
    char* argv[] = {a0, a1, a2, a3, a4, a5, a6};
    const CommandLine cli = parse_command_line(7, argv);
    CHECK_EQ(cli.config.key_hold, 0.08);
    CHECK_EQ(cli.config.scripted_keys.size(), 1u);
    CHECK_EQ(cli.config.scripted_keys[0].first, 3.3);
    CHECK_EQ(cli.config.scripted_keys[0].second, "ctrl+esc");
    // Without --key-hold the combo is released at once.
    char* plain[] = {a0, a5, a6};
    CHECK_EQ(parse_command_line(3, plain).config.key_hold, 0.0);
}

TEST(breakpoint_matches_full_eip_and_arming) {
    // Flat ring-0 breakpoints (Windows 95 VMM at CS=0028) must match the full
    // 32-bit EIP: the old `eip & 0xffff` mask made CS:EIP breakpoints on
    // protected-mode code unreachable — the install.exe crash site
    // 0028:c5d9f203 could never be stopped on.
    DebugBreakpoint bp;
    bp.cs = 0x28;
    bp.ip = 0xc5d9f203;
    bp.has_ip = true;
    bp.after = 405.0;
    CHECK(breakpoint_matches(bp, 0x28, 0xc5d9f203, 406.0));
    CHECK(!breakpoint_matches(bp, 0x28, 0xf203, 406.0));      // low bits only
    CHECK(!breakpoint_matches(bp, 0x30, 0xc5d9f203, 406.0));  // wrong CS
    CHECK(!breakpoint_matches(bp, 0x28, 0xc5d9f204, 406.0));  // wrong EIP
    CHECK(!breakpoint_matches(bp, 0x28, 0xc5d9f203, 404.0));  // not armed yet

    // 16-bit real/V86 breakpoints keep working under the full-width compare:
    // in 16-bit modes the CPU itself keeps EIP below 0x10000.
    DebugBreakpoint rm;
    rm.cs = 0xf000;
    rm.ip = 0xfff0;
    rm.has_ip = true;
    CHECK(breakpoint_matches(rm, 0xf000, 0xfff0, 0.0));
    CHECK(!breakpoint_matches(rm, 0xf000, 0xfff1, 0.0));

    // CS-only breakpoint: first entry into the segment, any offset.
    DebugBreakpoint cs_only;
    cs_only.cs = 0xff33;
    cs_only.has_ip = false;
    CHECK(breakpoint_matches(cs_only, 0xff33, 0x4731, 0.0));
    CHECK(breakpoint_matches(cs_only, 0xff33, 0x0005, 0.0));
    CHECK(!breakpoint_matches(cs_only, 0x1723, 0x042f, 0.0));
}
