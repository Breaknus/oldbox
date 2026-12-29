#include "tests/test.hpp"
#include "console.hpp"
#include "machine.hpp"
#include "state.hpp"
#include "voodoo.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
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

std::string unique_state(const char* tag) {
    static int counter = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return (std::filesystem::temp_directory_path() /
            std::format("oldbox_state_{}_{}_{}.obx", tag, stamp, ++counter)).string();
}

SystemConfig base_config(const std::string& bios) {
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.headless = true;
    cfg.no_sdl_audio = true;
    cfg.audio.enabled = false;
    cfg.video.voodoo_enabled = false;
    return cfg;
}

struct VoodooStateFiles {
    const std::filesystem::path directory = std::filesystem::path("temp") /
        std::format("voodoo-state-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string bios = (directory / "bios.bin").string();
    const std::string snapshot = (directory / "state.obx").string();

    VoodooStateFiles() {
        // These tests never execute the firmware. Supply only the ROM image
        // required to construct a machine without external BIOS assets.
        std::filesystem::create_directories(directory);
        write_file(bios, std::vector<u8>(0x10000, 0xff));
    }

    ~VoodooStateFiles() {
        std::error_code ec;
        std::filesystem::remove_all(directory, ec);
    }

    SystemConfig config() const {
        auto cfg = base_config(bios);
        cfg.memory.size_mb = 16;
        cfg.video.voodoo_enabled = true;
        cfg.video.voodoo_memory_mb = 2;
        return cfg;
    }
};

void rewrite_state(const std::string& path, std::vector<u8>& bytes, u32 version) {
    StateHeader header;
    std::memcpy(&header, bytes.data(), sizeof header);
    u32 crc = 0xffffffffu;
    for (const u8 byte : std::span(bytes).subspan(header.header_size)) {
        crc ^= byte;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc & 1u) ? (crc >> 1) ^ 0xedb88320u : crc >> 1;
    }
    header.payload_crc = crc ^ 0xffffffffu;
    header.version = version;
    header.payload_size = bytes.size() - header.header_size;
    std::memcpy(bytes.data(), &header, sizeof header);
    write_file(path, bytes);
}

void save_legacy_voodoo_mode(Machine& machine, const std::string& path, u32 tile_count) {
    auto& v = *machine.voodoo();
    v.write_reg(0x208, 0x00190026u);
    machine.save_state(path);
    auto bytes = read_file(path);
    // Locate the consecutive saved registers by their values. Insert the tile
    // count after saving to reproduce a file whose planes still use literal X.
    const std::array regs{v.read_reg(0x208), v.read_reg(0x20c), v.read_reg(0x210),
                          v.read_reg(0x214), v.read_reg(0x218)};
    const auto* pattern = reinterpret_cast<const u8*>(regs.data());
    const auto position = std::search(bytes.begin(), bytes.end(), pattern, pattern + sizeof regs);
    if (position == bytes.end()) throw Error("missing Voodoo mode in snapshot fixture");
    const u32 init1 = regs[3] | (tile_count << 4);
    std::memcpy(&position[3 * sizeof(u32)], &init1, sizeof init1);

    rewrite_state(path, bytes, state_version);
}

bool same_cpu(const CpuState& a, const CpuState& b) {
    if (a.eip != b.eip || a.eflags != b.eflags || a.cycles != b.cycles) return false;
    for (int i = 0; i < 8; ++i)
        if (a.gpr[i] != b.gpr[i]) return false;
    for (int i = 0; i < 6; ++i) {
        if (a.seg[i].selector != b.seg[i].selector || a.seg[i].base != b.seg[i].base ||
            a.seg[i].limit != b.seg[i].limit || a.seg[i].access != b.seg[i].access)
            return false;
    }
    return a.cr0 == b.cr0 && a.cr3 == b.cr3 && a.mode == b.mode;
}

} // namespace

TEST(state_round_trip_restores_cpu_memory_and_devices) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] state round-trip: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    const std::string path = unique_state("roundtrip");
    SystemConfig cfg = base_config(bios);
    Machine a(cfg);
    Machine b(cfg);
    a.run_slice(1.25);
    a.save_state(path);

    const CpuState saved = a.cpu().state();
    const u8 sample0 = a.bus().read8(0x00050000);
    const u8 sample1 = a.bus().read8(0x000b8000);
    const u32 cs_base = a.cpu().state().seg[1].base;
    b.load_state(path);
    CHECK(same_cpu(saved, b.cpu().state()));
    CHECK_EQ(int(b.bus().read8(0x00050000)), int(sample0));
    CHECK_EQ(int(b.bus().read8(0x000b8000)), int(sample1));
    CHECK_EQ(b.cpu().state().seg[1].base, cs_base);

    // CPU execution must continue identically.  Device ticks are intentionally
    // not part of this check: run_instructions() is the instruction-boundary
    // path used by the debugger, and it also proves that the private CPU state
    // (LDT/TR, interrupt line, prefix state) was restored.
    a.run_instructions(10000);
    b.run_instructions(10000);
    CHECK(same_cpu(a.cpu().state(), b.cpu().state()));
    CHECK_EQ(a.cpu().instruction_count(), b.cpu().instruction_count());

    // A loaded state is runnable and keeps advancing emulated time.
    const double before = b.emulated_seconds();
    b.run_slice(0.02);
    CHECK(b.running());
    CHECK(b.emulated_seconds() > before);

    // A state is tied to the machine configuration.  Loading it into a
    // differently sized machine must fail before touching any state.
    SystemConfig other_cfg = cfg;
    other_cfg.memory.size_mb = 32;
    Machine other(other_cfg);
    bool rejected = false;
    try {
        other.load_state(path);
    } catch (const Error&) {
        rejected = true;
    }
    CHECK(rejected);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

// Windows 95 leaves the S3 with its 64 KiB linear window positioned at A0000h
// (CR58 = 10h, CR59/CR5A = 000Ah, CR31 = 09h).  A snapshot taken in that
// state was restored without the A0000h aperture: unmap()ing the window
// before the restore also removed the overlapping SMRAM/VGA region, so every
// aperture access then went to page 0 as plain VRAM and the engine never saw
// a command through the A0000h overlay.
TEST(state_load_keeps_the_vga_aperture_under_the_linear_window) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] state aperture: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    const auto program = [](Machine& m) {
        Bus& bus = m.bus();
        auto out = [&](u16 port, u8 value) { bus.io_write8(port, value); };
        auto crtc = [&](u8 index, u8 value) { out(0x3D4, index); out(0x3D5, value); };
        out(0x3C2, 0xEF);
        crtc(0x38, 0x48); crtc(0x39, 0xA5);
        crtc(0x40, 0x31);
        crtc(0x31, 0x09);                     // CPU base offset + enhanced mapping
        crtc(0x59, 0x00); crtc(0x5A, 0x0A);   // window position A0000h
        crtc(0x6A, 0x00); crtc(0x53, 0x00);   // MMIO off
        crtc(0x58, 0x10);                     // linear addressing on, 64 KiB window
        out(0x3C4, 0x02); out(0x3C5, 0x0F);
        out(0x3C4, 0x04); out(0x3C5, 0x03);
        out(0x3CE, 0x05); out(0x3CF, 0x40);
        out(0x3CE, 0x06); out(0x3CF, 0x0E);
        out(0x3CE, 0x08); out(0x3CF, 0xFF);
    };
    SystemConfig cfg = base_config(bios);
    Machine a(cfg);
    Machine b(cfg);
    program(a);
    a.bus().io_write8(0x3D4, 0x35);
    a.bus().io_write8(0x3D5, 0x03);
    a.bus().write32(0xA0000 + 0x7020u, 0x11223344u);
    CHECK_EQ(a.s3().read_vram8(0x37020u), 0x44);

    const std::string path = unique_state("aperture");
    a.save_state(path);
    b.load_state(path);
    CHECK_EQ(b.s3().read_vram8(0x37020u), 0x44);

    // The aperture still follows the page register...
    b.bus().io_write8(0x3D4, 0x35);
    b.bus().io_write8(0x3D5, 0x05);
    b.bus().write32(0xA0000 + 0x10u, 0xAABBCCDDu);
    CHECK_EQ(b.s3().read_vram8(0x50010u), 0xDD);
    CHECK_EQ(b.s3().read_vram8(0x00010u), 0x00);
    // ...and the engine phase still reaches the registers through A0000h.
    b.bus().io_write8(0x3D4, 0x53);
    b.bus().io_write8(0x3D5, 0x10);
    b.bus().write16(0xA86E8, 0x0123);
    CHECK_EQ(b.bus().io_read16(0x86E8), 0x0123);
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

TEST(state_console_save_load_and_bad_file) {
    const std::string bios = find_asset("assets/bios/EP-ZXA.bin");
    if (bios.empty()) {
        std::printf("[ SKIP ] state console: assets/bios/EP-ZXA.bin missing\n");
        return;
    }
    const std::string path = unique_state("console");
    Machine machine(base_config(bios));
    CommandConsole console(machine, false);
    machine.run_slice(0.2);
    CHECK(console.execute("save " + path));
    CHECK(std::filesystem::exists(path));
    CHECK(console.log().back().find("saved") != std::string::npos);
    CHECK(console.execute("load " + path));
    CHECK(console.log().back().find("loaded") != std::string::npos);

    // A non-state file is rejected with an error, not a crash.
    const std::string bad = unique_state("bad");
    write_file(bad, std::vector<u8>{'n', 'o', 't', 'a', 's', 't', 'a', 't', 'e'});
    CHECK(console.execute("load " + bad));
    CHECK(console.log().back().find("error:") != std::string::npos);

    std::error_code ec;
    std::filesystem::remove(path, ec);
    std::filesystem::remove(bad, ec);
}

TEST(state_cli_options_parse) {
    char a0[] = "oldbox";
    char a1[] = "--load-state";
    char a2[] = "in.obx";
    char a3[] = "--save-state";
    char a4[] = "out.obx";
    char* argv[] = {a0, a1, a2, a3, a4};
    const CommandLine cli = parse_command_line(5, argv);
    CHECK_EQ(cli.config.load_state_path, std::string("in.obx"));
    CHECK_EQ(cli.config.save_state_path, std::string("out.obx"));
}

TEST(state_voodoo_restores_bar_ownership_and_probe) {
    const VoodooStateFiles files;
    const auto cfg = files.config();
    const std::array<u8, 4> peer_rom{0x78, 0x56, 0x34, 0x12};
    Machine source(cfg);
    Machine target(cfg);
    constexpr u32 base = 0xe6000000u;
    const u32 old_base = target.voodoo()->bar(0);
    const u32 peer = old_base + 0x1000u;
    target.bus().map_rom(peer, u32(peer_rom.size()), peer_rom.data(), "peer ROM");
    source.voodoo()->config_write32(0x10, base);
    source.voodoo()->config_write32(0x10, 0xffffffffu);
    source.save_state(files.snapshot);

    for (int i = 0; i < 2; ++i) {
        target.load_state(files.snapshot);
        CHECK_EQ(target.voodoo()->config_read32(0x10), 0xff000000u);
        CHECK_EQ(target.voodoo()->bar(0), base);
        CHECK_EQ(target.bus().read32(base), source.voodoo()->status());
        CHECK_EQ(target.bus().read32(old_base), 0xffffffffu);
        CHECK_EQ(target.bus().read32(peer), 0x12345678u);
        CHECK_EQ(std::ranges::count_if(target.bus().regions(), [&](const auto& region) {
            return region.device == target.voodoo();
        }), 1);
    }

    source.voodoo()->config_write32(0x10, 0);
    source.save_state(files.snapshot);
    target.load_state(files.snapshot);
    CHECK_EQ(target.voodoo()->config_read32(0x10), 0u);
    CHECK_EQ(target.bus().read32(base), 0xffffffffu);
    CHECK_EQ(target.bus().read32(old_base), 0xffffffffu);
    CHECK_EQ(target.bus().read32(peer), 0x12345678u);
}

TEST(state_voodoo_resumes_a_live_dac_transfer) {
    const VoodooStateFiles files;
    const auto cfg = files.config();
    Machine source(cfg);
    const u32 base = source.voodoo()->bar(0);
    const u32 dac_data = base + 0x22cu;
    const u32 fbi_init2 = base + 0x218u;
    source.voodoo()->config_write32(0x40, 5);
    source.bus().write32(dac_data, 0x6a0u);
    source.bus().write32(dac_data, 0x401u);
    source.bus().write32(dac_data, 0x51bu);
    source.bus().write32(dac_data, 0x532u);
    source.bus().write32(dac_data, 0x701u);
    source.bus().write32(dac_data, 0xd00u); // Latch M. Next read should fetch N.
    source.save_state(files.snapshot);

    Machine target(cfg);
    target.load_state(files.snapshot);
    CHECK_EQ(target.bus().read32(fbi_init2) & 0xffu, 0x1bu);
    target.bus().write32(dac_data, 0xd00u);
    CHECK_EQ(target.bus().read32(fbi_init2) & 0xffu, 0x32u);
    target.bus().write32(dac_data, 0xd00u);
    CHECK_EQ(target.bus().read32(fbi_init2) & 0xffu, 0x2au);
    target.bus().write32(dac_data, 0xe00u);
    CHECK_EQ(target.bus().read32(fbi_init2) & 0xffu, 0xa0u);
}

TEST(state_voodoo_repacks_legacy_color_depth_and_latched_scanout) {
    const VoodooStateFiles files;
    Machine machine(files.config());
    auto& v = *machine.voodoo();
    constexpr u32 dimensions = (32u << 16) | 127u;
    constexpr u32 init2 = 2u << 11;
    const u32 init1 = v.read_reg(0x214) | (2u << 4);
    v.write_reg(0x210, 0);
    v.write_reg(0x20c, dimensions);
    v.write_reg(0x218, init2);
    v.write_reg(0x118, (3u << 16) | 119u);
    v.write_reg(0x11c, (5u << 16) | 29u);

    constexpr std::array samples{std::pair{126u, 0u}, std::pair{0u, 1u}, std::pair{126u, 31u}};
    const auto lfb = [](u32 x, u32 y) { return 0x400000u + 2u * (1024u * y + x); };
    v.write_reg(0x114, 1u << 4); // Write the back buffer, then latch blue output.
    for (const auto [x, y] : samples) v.write16(lfb(x, y), 0x001fu);
    v.write_reg(0x128, 0);
    for (const auto [x, y] : samples) {
        v.write_reg(0x114, 0); // The displayed plane has changed since the swap.
        v.write16(lfb(x, y), 0x07e0u);
        v.write_reg(0x114, 1u << 4);
        v.write16(lfb(x, y), 0xf800u);
        v.write_reg(0x114, 15u); // Depth-only LFB write format.
        v.write16(lfb(x, y), u16(0x1234u + y));
    }
    save_legacy_voodoo_mode(machine, files.snapshot, 2);

    for (int load = 0; load < 2; ++load) {
        machine.load_state(files.snapshot);
        const auto frame = v.frame();
        CHECK_EQ(frame.width, 128);
        CHECK_EQ(frame.height, 32);
        CHECK_EQ(frame.stride, 128);
        CHECK_EQ(frame.serial, 1u);
        CHECK_EQ(v.display_swap_generation(), 1u);
        CHECK_EQ((v.status() >> 10) & 3u, 1u);
        CHECK_EQ(v.read_reg(0x20c), dimensions);
        CHECK_EQ(v.read_reg(0x214), init1);
        CHECK_EQ(v.read_reg(0x218), init2);
        CHECK_EQ(v.read_reg(0x118), (3u << 16) | 119u);
        CHECK_EQ(v.read_reg(0x11c), (5u << 16) | 29u);
        if (frame.width != 128 || !frame.valid()) return;
        for (const auto [x, y] : samples) {
            CHECK_EQ(frame.pixels[y * 128u + x], 0xff0000ffu);
            CHECK_EQ(frame.pixels[y * 128u + 127u], 0xff000000u);
            const std::array expected{0x07e0u, 0xf800u, 0x1234u + y};
            for (u32 plane = 0; plane < expected.size(); ++plane) {
                v.write_reg(0x114, plane << 6);
                CHECK_EQ(v.read16(lfb(x, y)), expected[plane]);
                CHECK_EQ(v.read16(lfb(127, y)), 0u);
            }
        }
        machine.save_state(files.snapshot); // A widened snapshot must load unchanged.
    }
}

TEST(state_voodoo_keeps_legacy_pitch_when_depth_plane_is_partial) {
    const VoodooStateFiles files;
    Machine machine(files.config());
    auto& v = *machine.voodoo();
    v.write_reg(0x20c, (512u << 16) | 767u);
    v.write_reg(0x218, 192u << 11);
    // The final depth pixel in the partial physical plane has coordinates
    // in the legacy 767-pixel layout; the PCI LFB still has 1024 pixels/row.
    constexpr u32 last_pixel = (512u << 9) - 1u;
    constexpr u32 last_depth = 0x400000u + 2u * (1024u * (last_pixel / 767u) + last_pixel % 767u);
    v.write_reg(0x114, 15u);
    v.write16(last_depth, 0x4321u);
    v.write_reg(0x114, 2u << 6);
    save_legacy_voodoo_mode(machine, files.snapshot, 12);

    machine.load_state(files.snapshot);
    CHECK_EQ(v.frame().width, 767);
    CHECK_EQ(v.read16(last_depth), 0x4321u);
    v.write_reg(0x214, v.read_reg(0x214));
    v.write_reg(0x218, (192u << 11) | 2u); // Unrelated bits may change.
    CHECK_EQ(v.frame().width, 767);
    CHECK_EQ(v.read16(last_depth), 0x4321u);
}

namespace {
struct SyntheticStateFiles {
    const std::filesystem::path dir = std::filesystem::path("temp") /
        std::format("synthetic-state-{}", std::chrono::steady_clock::now().time_since_epoch().count());
    const std::string bios = (dir / "bios.bin").string();
    const std::string snapshot = (dir / "state.obx").string();

    SyntheticStateFiles() {
        std::filesystem::create_directories(dir);
        write_file(bios, std::vector<u8>(0x10000, 0xff));
    }
    ~SyntheticStateFiles() { std::error_code ec; std::filesystem::remove_all(dir, ec); }
    SystemConfig config() const {
        auto cfg = base_config(bios);
        cfg.memory.size_mb = 16;
        return cfg;
    }
};

void load_i64_on_machine(Machine& machine, u64 value) {
    auto& cpu = machine.cpu();
    auto& s = cpu.state();
    s.seg[unsigned(SegReg::cs)].base = 0;
    s.seg[unsigned(SegReg::cs)].selector = 0;
    s.eip = 0x1000;
    machine.bus().write64(0x3000, value);
    constexpr u8 code[] = {0xdf, 0x2e, 0x00, 0x30, 0xdf, 0x3e, 0x10, 0x30}; // FILD; FISTP
    for (u32 i = 0; i < sizeof code; ++i) machine.bus().write8(0x1000 + i, code[i]);
    cpu.step();
    CHECK_EQ(cpu.state().eip, 0x1004u);
}

void enter_smm_and_negate(Machine& machine) {
    auto& cpu = machine.cpu();
    constexpr u8 code[] = {0xd9, 0xe0, 0x0f, 0xaa}; // FCHS; RSM
    for (u32 i = 0; i < sizeof code; ++i) machine.bus().write8(0x38000 + i, code[i]);
    cpu.enter_smm();
    cpu.step();
    CHECK(cpu.in_smm());
    CHECK_EQ(cpu.state().eip, 0x8002u);
}

// The old snapshots wrote the two CPU records as native structs. Generate a
// same-ABI fixture with the historical FpuReg (value, empty) layout. Fill its
// padding with nonzero bytes to exercise the migration's metadata reset.
std::vector<u8> legacy_x87_cpu_records(std::span<const u8> records) {
    struct LegacyFpuReg { long double value; bool empty; };
    StateWriter writer;
    for (unsigned i = 0; i < 2; ++i) {
        const auto cpu = records.subspan(i * sizeof(CpuState), sizeof(CpuState));
        writer.bytes(cpu.data(), offsetof(CpuState, fpu));
        for (unsigned j = 0; j < 8; ++j) {
            std::array<u8, sizeof(LegacyFpuReg)> old_reg;
            old_reg.fill(0xa5);
            const auto reg = cpu.subspan(offsetof(CpuState, fpu) + j * sizeof(FpuReg), sizeof(FpuReg));
            std::memcpy(old_reg.data() + offsetof(LegacyFpuReg, value), reg.data() + offsetof(FpuReg, value), sizeof(long double));
            std::memcpy(old_reg.data() + offsetof(LegacyFpuReg, empty), reg.data() + offsetof(FpuReg, empty), sizeof(bool));
            writer.bytes(old_reg.data(), old_reg.size());
        }
        writer.bytes(cpu.data() + offsetof(CpuState, mmx), sizeof(CpuState) - offsetof(CpuState, mmx));
    }
    return std::move(writer.data());
}
} // namespace

TEST(state_flash_resumes_legacy_unlock_after_program) {
    const SyntheticStateFiles files;
    const auto cfg = files.config();
    Machine source(cfg);
    Machine target(cfg);
    auto& flash = *source.flash();
    auto& restored = *target.flash();
    flash.write8(0x5555, 0xaa);
    flash.write8(0x2aaa, 0x55);
    flash.write8(0x5555, 0xa0);
    source.save_state(files.snapshot);

    // Without a fresh AA these writes are still program data.
    target.load_state(files.snapshot);
    restored.write8(0x2aaa, 0x55);
    restored.write8(0x5555, 0x90);
    CHECK(restored.dirty());
    CHECK_EQ(restored.read8(0x2aaa), 0x55);
    CHECK_EQ(restored.read8(0x5555), 0x90);
    CHECK_EQ(restored.read8(0), 0xff);

    for (bool dirty : {false, true}) {
        if (dirty) {
            // Preserve even command bytes already programmed by an old build.
            flash.write8(0x2aaa, 0x55);
            flash.write8(0x5555, 0xa0);
            source.save_state(files.snapshot);
        }
        // Old builds saved AA after A0 as unlock=1 with program mode still set.
        auto bytes = read_file(files.snapshot);
        StateWriter record;
        record.pod<u64>(flash.size());
        record.bytes(flash.data(), flash.size());
        record.pod(dirty);
        record.pod(false); // ID mode
        record.pod(true);  // Program mode
        const auto unlock_offset = record.size();
        record.pod(0); // Unlock
        record.pod(0); // Erase unlock
        const auto match = std::ranges::search(bytes, record.data());
        if (match.empty()) throw Error("missing flash record in snapshot fixture");
        const int pending = 1;
        std::memcpy(&match.begin()[unlock_offset], &pending, sizeof pending);
        rewrite_state(files.snapshot, bytes, state_version);

        target.load_state(files.snapshot);
        restored.write8(0x2aaa, 0x55);
        restored.write8(0x5555, 0x90);
        CHECK_EQ(restored.read8(0), 0xda);
        CHECK_EQ(restored.read8(1), 0x45);
        CHECK_EQ(restored.dirty(), dirty);
        CHECK(std::equal(flash.data(), flash.data() + flash.size(), restored.data()));
    }
}

TEST(state_exact_i64_x87_roundtrip) {
    const SyntheticStateFiles files;
    constexpr u64 value = 0x6b926b926b926b92ull;
    const auto cfg = files.config();
    for (bool smm : {false, true}) {
        Machine source(cfg);
        load_i64_on_machine(source, value);
        if (smm) enter_smm_and_negate(source);
        source.save_state(files.snapshot);
        Machine target(cfg);
        target.load_state(files.snapshot);
        CHECK_EQ(target.cpu().in_smm(), smm);
        if (smm) {
            target.cpu().step(); // RSM preserves the active x87 registers
            CHECK(!target.cpu().in_smm());
        }
        target.cpu().step();
        CHECK_EQ(target.bus().read64(0x3010), smm ? 0ull - value : value);
        CHECK_EQ(target.cpu().state().fpu_tag, 0xffffu);
    }
}

TEST(state_exact_i64_x87_loads_v8_and_rejects_invalid_metadata) {
    const SyntheticStateFiles files;
    const auto cfg = files.config();
    Machine source(cfg);
    constexpr u64 value = 12345; // Exactly representable in the v8 host value.
    load_i64_on_machine(source, value);
    source.cpu().state().gpr[0] = 0x12345678;
    enter_smm_and_negate(source);
    source.cpu().state().gpr[0] = 0xfedcba98;
    source.type_text("snapshot");
    source.stop();
    source.save_state(files.snapshot);
    const auto current = read_file(files.snapshot);
    const auto* cpu_bytes = reinterpret_cast<const u8*>(&source.cpu().state());
    auto position = std::search(current.begin(), current.end(), cpu_bytes, cpu_bytes + sizeof(CpuState));
    CHECK(position != current.end());
    if (position == current.end()) return;
    const auto cpu_offset = std::size_t(position - current.begin());
    constexpr auto records_size = 2 * sizeof(CpuState);
    const auto check_rejected = [&](std::size_t offset, const auto bad_value, const char* message) {
        Machine target(cfg);
        load_i64_on_machine(target, 17);
        target.cpu().state().gpr[0] = 0x2468ace0;
        target.type_text("live guest");
        target.save_state(files.snapshot);
        const auto before = read_file(files.snapshot);

        auto invalid = current;
        std::memcpy(invalid.data() + offset, &bad_value, sizeof bad_value);
        rewrite_state(files.snapshot, invalid, state_version);
        std::string rejection;
        try { target.load_state(files.snapshot); }
        catch (const Error& e) { rejection = e.what(); }
        CHECK_EQ(rejection, message);
        CHECK(target.running());
        CHECK(!target.cpu().in_smm());
        CHECK_EQ(target.cpu().state().gpr[0], 0x2468ace0u);
        target.save_state(files.snapshot);
        CHECK(read_file(files.snapshot) == before); // Includes the prefix and both CPU records.

        write_file(files.snapshot, current);
        target.load_state(files.snapshot);
        CHECK(target.running());
        CHECK(target.cpu().in_smm());
        CHECK_EQ(target.cpu().state().gpr[0], 0xfedcba98u);
        CHECK(target.type_codes() == source.type_codes());
        target.cpu().step(); // RSM
        CHECK(!target.cpu().in_smm());
        CHECK_EQ(target.cpu().state().gpr[0], 0x12345678u);
        target.cpu().step(); // FISTP
        CHECK_EQ(target.bus().read64(0x3010), 0ull - value);
    };
    for (unsigned record : {0u, 1u}) {
        const auto base = cpu_offset + record * sizeof(CpuState);
        check_rejected(base + offsetof(CpuState, fpu_top), 8, "invalid save-state x87 stack pointer");
        check_rejected(base + offsetof(CpuState, fpu) + offsetof(FpuReg, ext80_valid), u8{2},
                       "invalid save-state x87 payload marker");
    }
    auto legacy = current;
    const auto old_regs = legacy_x87_cpu_records(std::span(current).subspan(cpu_offset, records_size));
    legacy.erase(legacy.begin() + cpu_offset, legacy.begin() + cpu_offset + records_size);
    legacy.insert(legacy.begin() + cpu_offset, old_regs.begin(), old_regs.end());
    rewrite_state(files.snapshot, legacy, state_legacy_cpu_version);
    Machine target(cfg);
    target.load_state(files.snapshot);
    CHECK(target.cpu().in_smm());
    CHECK_EQ(target.cpu().state().gpr[0], 0xfedcba98u);
    for (const auto& reg : target.cpu().state().fpu) CHECK_EQ(reg.ext80_valid, 0u);
    target.cpu().step(); // RSM restores saved integer state, preserves FPU.
    CHECK(!target.cpu().in_smm());
    CHECK_EQ(target.cpu().state().gpr[0], 0x12345678u);
    target.cpu().step();
    CHECK_EQ(target.bus().read64(0x3010), 0ull - value);
    CHECK_EQ(target.cpu().state().fpu_tag, 0xffffu);
}
