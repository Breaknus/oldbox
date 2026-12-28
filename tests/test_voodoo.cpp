#include "tests/test.hpp"

#include "machine.hpp"
#include "sdl_frame_loop.hpp"
#include "voodoo.hpp"
#include "voodoo_texture_filter.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <vector>

using namespace oldbox;

namespace {

// Small harness around the card.  All access goes through the documented
// register addresses; the framebuffer is inspected after a SWAPBUFFER.
struct Gpu {
    Bus bus{16u * 1024u * 1024u};
    Voodoo voodoo;

    explicit Gpu(Voodoo::TextureLodLayout lod_layout = Voodoo::TextureLodLayout::Sst1,
                 u32 memory_mb = 4)
        : voodoo(bus, memory_mb, lod_layout) { reset_state(); }

    Gpu(Voodoo::TextureLodLayout lod_layout, u32 memory_mb, unsigned threads)
        : voodoo(bus, memory_mb, lod_layout, threads) { reset_state(); }

    void reset_state() {
        voodoo.reset();
        voodoo.write_reg(0x210, 0);           // VGA passthrough off
        voodoo.write_reg(0x214, 0);           // video controller running
        voodoo.write_reg(0x110, 0x00004200u); // RGB writes, draw to back buffer
        voodoo.write_reg(0x118, (0u << 16) | 640u);
        voodoo.write_reg(0x11c, (0u << 16) | 480u);
    }

    void fbz(u32 value) { voodoo.write_reg(0x110, value); }
    void set_clip(int left, int right, int low, int high) {
        voodoo.write_reg(0x118, (u32(left) << 16) | u32(right));
        voodoo.write_reg(0x11c, (u32(low) << 16) | u32(high));
    }
    void set_color(u32 rgb, u8 alpha = 255) {
        voodoo.write_reg(0x020, fixed12(float((rgb >> 16) & 0xffu)));
        voodoo.write_reg(0x024, fixed12(float((rgb >> 8) & 0xffu)));
        voodoo.write_reg(0x028, fixed12(float(rgb & 0xffu)));
        voodoo.write_reg(0x030, fixed12(float(alpha)));
        for (u32 r : {0x040u, 0x044u, 0x048u, 0x050u, 0x060u, 0x064u, 0x068u, 0x070u})
            voodoo.write_reg(r, 0);
    }
    void set_z(float z) {
        voodoo.write_reg(0x02c, fixed12(z));
        voodoo.write_reg(0x04c, 0);
        voodoo.write_reg(0x06c, 0);
    }
    void set_vertices(float ax, float ay, float bx, float by, float cx, float cy) {
        voodoo.write_reg(0x008, fixed16(ax));
        voodoo.write_reg(0x00c, fixed16(ay));
        voodoo.write_reg(0x010, fixed16(bx));
        voodoo.write_reg(0x014, fixed16(by));
        voodoo.write_reg(0x018, fixed16(cx));
        voodoo.write_reg(0x01c, fixed16(cy));
    }
    void set_st(float s, float t, float w = 1.0f) {
        voodoo.write_reg(0x034, fixed18(s));
        voodoo.write_reg(0x038, fixed18(t));
        voodoo.write_reg(0x03c, fixed30(w));
        for (u32 r : {0x054u, 0x058u, 0x05cu, 0x074u, 0x078u, 0x07cu})
            voodoo.write_reg(r, 0);
    }
    void triangle(float ax, float ay, float bx, float by, float cx, float cy,
                  u32 rgb, u8 alpha = 255, u32 z = 0) {
        set_color(rgb, alpha);
        set_z(float(z));
        set_vertices(ax, ay, bx, by, cx, cy);
        voodoo.write_reg(0x080, 0);
    }
    void clear_depth(u16 depth = 0xffff) {
        set_clip(0, 640, 0, 480);
        voodoo.write_reg(0x130, depth);
        fbz(0x00004400u); // draw back buffer, depth writes only
        voodoo.write_reg(0x124, 0);
    }
    void swap() { voodoo.write_reg(0x128, 0); }
    [[nodiscard]] u32 pixel(int x, int y) const {
        const VideoFrame f = voodoo.frame();
        if (!f.valid() || x < 0 || y < 0 || x >= f.width || y >= f.height) return 0xffffffffu;
        return f.pixels[std::size_t(y) * std::size_t(f.stride) + std::size_t(x)] & 0x00ffffffu;
    }
    static u32 texture_load16(int s, int t, int level = 0) {
        return 0x800000u + (u32(level) << 17) + (u32(t) << 9) + ((u32(s) / 2u) << 2);
    }
    static u32 fixed12(float v) {
        return u32(i32(std::lround(v * 4096.0f))) & 0xffffffu;
    }
    static u32 fixed16(float v) {
        return u32(i32(std::lround(v * 16.0f))) & 0xffffu;
    }
    static u32 fixed18(float v) { return u32(i32(std::lround(v * 262144.0f))); }
    static u32 fixed30(float v) { return u32(i32(std::lround(v * 1073741824.0f))); }
};

void full_screen(Gpu& g, u32 rgb, u8 alpha = 255) {
    g.triangle(-100, -100, 2047, -100, -100, 2047, rgb, alpha);
}

void textured_triangle(Gpu& g) {
    g.set_vertices(0, 0, 20, 0, 0, 20);
    g.voodoo.write_reg(0x080, 0);
}

void setup_texture(Gpu& g, u32 texture_mode) {
    g.voodoo.write_reg(0x300, texture_mode);
    g.voodoo.write_reg(0x304, 32u << 6);         // lodmax = 8.0
    g.voodoo.write_reg(0x30c, 0);                // texBaseAddr = 0
    g.voodoo.write_reg(0x104, (1u << 27) | 1u);  // texture enable, RGB from TREX
}

u32 scanout_rgb565(u16 value) {
    const u32 r = value >> 11, g = (value >> 5) & 63u, b = value & 31u;
    return 0xff000000u | (((r << 3) | (r >> 2)) << 16) |
           (((g << 2) | (g >> 4)) << 8) | ((b << 3) | (b >> 2));
}

} // namespace

TEST(voodoo_raster_thread_options) {
    char program[] = "oldbox";
    char option[] = "--voodoo-threads";
    char* defaults[] = {program};
    CHECK_EQ(VideoConfig{}.voodoo_threads, 4u);
    CHECK_EQ(parse_command_line(1, defaults).config.video.voodoo_threads, 4u);
    for (unsigned threads = 1; threads <= 8; ++threads) {
        std::string value = std::to_string(threads);
        char* argv[] = {program, option, value.data()};
        CHECK_EQ(parse_command_line(3, argv).config.video.voodoo_threads, threads);
    }
}

TEST(voodoo_raster_thread_invalid_options) {
    char program[] = "oldbox";
    char option[] = "--voodoo-threads";
    for (std::string value : {"0", "9", "-1", "8junk", ""}) {
        char* argv[] = {program, option, value.data()};
        try {
            (void)parse_command_line(3, argv);
            CHECK(false);
        } catch (const Error& e) {
            if (value == "0" || value == "9")
                CHECK_EQ(std::string(e.what()), "--voodoo-threads expects 1..8");
        }
    }
    char* missing[] = {program, option};
    try {
        (void)parse_command_line(2, missing);
        CHECK(false);
    } catch (const Error& e) {
        CHECK_EQ(std::string(e.what()), "missing value for --voodoo-threads");
    }
}

TEST(voodoo_pci_identity_and_bar) {
    Gpu g;
    CHECK_EQ(int(g.voodoo.vendor_id()), 0x121a);
    CHECK_EQ(int(g.voodoo.device_id()), 0x0001);
    CHECK_EQ(int(g.voodoo.class_code()), 0x03);
    CHECK_EQ(int(g.voodoo.subclass()), 0x80);
    CHECK_EQ(g.voodoo.bar_size(0), 16u * 1024u * 1024u);
    CHECK_EQ(g.voodoo.config_read32(0) & 0xffffu, 0x121au);

    g.voodoo.config_write32(0x10, 0xffffffffu);
    CHECK_EQ(g.voodoo.config_read32(0x10), 0xff000000u);
    g.voodoo.config_write32(0x10, 0xe0000000u);
    CHECK_EQ(g.voodoo.bar(0), 0xe0000000u);

    g.voodoo.config_write32(0x40, 0x00000001u); // initEnable
    CHECK_EQ(g.voodoo.config_read32(0x40), 1u);
    CHECK_EQ(g.voodoo.config_read32(0x4cu), g.voodoo.status()); // cfgStatus alias

    // Programming the BAR maps the 16 MiB window on the bus.
    g.voodoo.config_write32(0x10, 0xf8000000u);
    g.bus.write32(0xf8000000u + 0x110u, 0x00004202u);
    CHECK_EQ(g.voodoo.read_reg(0x110), 0x00004202u);
}

TEST(voodoo_status_and_register_aliasing) {
    Gpu g;
    const u32 s = g.voodoo.status();
    CHECK_EQ(s & 0x3fu, 0x3fu);
    CHECK(((s >> 6) & 1u) == 1u); // not in retrace
    CHECK_EQ((s >> 12) & 0xffffu, 0xffffu);
    CHECK_EQ((s >> 10) & 3u, 0u); // displayed buffer 0
    CHECK_EQ((s >> 28) & 7u, 0u); // no swap pending

    g.bus.map_mmio(0xf0000000u, 16u * 1024u * 1024u, &g.voodoo, "voodoo");
    g.bus.write32(0xf0000000u + 0x4110u, 0x00004202u); // 16K alias of fbzMode
    CHECK_EQ(g.voodoo.read_reg(0x110), 0x00004202u);
    CHECK_EQ(g.bus.read32(0xf0000000u + 0x110u), 0x00004202u);
    CHECK_EQ(g.bus.read8(0xf0000000u + 0x110u), 0u); // byte accesses are illegal
    g.bus.write32(0xf0000000u + 0x800110u, 0xdeadbeefu); // texture window
    CHECK_EQ(g.voodoo.read_reg(0x110), 0x00004202u);
}

TEST(voodoo_bar_reprogramming_keeps_a_peer_overlay) {
    Bus bus(16u * 1024u * 1024u);
    const std::array<u8, 4> peer_rom{0x78, 0x56, 0x34, 0x12};
    Voodoo v(bus, 2);
    constexpr u32 first = 0xe6000000u;
    constexpr u32 second = 0xe7000000u;
    constexpr u32 peer = first + 0x1000u;
    v.config_write32(0x10, first);
    bus.map_rom(peer, u32(peer_rom.size()), peer_rom.data(), "peer ROM");
    v.config_write32(0x10, second);
    CHECK_EQ(bus.read32(first), 0xffffffffu);
    CHECK_EQ(bus.read32(peer), 0x12345678u);
    CHECK_EQ(bus.read32(second), v.status());
}

TEST(voodoo_ics5342_pll_stream_and_latch) {
    Bus bus(16u * 1024u * 1024u);
    Voodoo v(bus, 2);
    constexpr u32 base = 0xe6000000u;
    constexpr u32 dac_data = base + 0x22cu;
    constexpr u32 fbi_init2 = base + 0x218u;
    v.config_write32(0x10, base);
    const auto dac_read = [&](u32 port) {
        bus.write32(dac_data, 0x800u | (port << 8));
        return bus.read32(fbi_init2) & 0xffu;
    };

    v.config_write32(0x40, 1);
    bus.write32(fbi_init2, 0x80000040u);
    bus.write32(dac_data, 0x70bu);
    CHECK_EQ(dac_read(5), 0x40u); // DAC access does not depend on the remap.
    v.config_write32(0x40, 5);
    CHECK_EQ(bus.read32(fbi_init2) & 0xffu, 0x79u);
    CHECK_EQ(bus.read32(fbi_init2) & 0xffu, 0x79u); // Latch read is passive.
    CHECK_EQ(dac_read(5), 0x2eu);

    bus.write32(dac_data, 0x401u);
    bus.write32(dac_data, 0x51bu);
    bus.write32(dac_data, 0x532u);
    CHECK_EQ(dac_read(7), 2u); // Both address ports use the same cursor.
    bus.write32(dac_data, 0x701u);
    CHECK_EQ(dac_read(5), 0x1bu);
    CHECK_EQ(dac_read(5), 0x32u);
    CHECK_EQ(dac_read(5), 0x2au); // Auto-increment to the next pair.

    bus.write32(dac_data, 0x4feu); // Only the low nibble selects the PLL register.
    bus.write32(dac_data, 0x533u);
    CHECK_EQ(dac_read(4), 0xfu); // PLL control is one byte.
    bus.write32(dac_data, 0x70eu);
    CHECK_EQ(dac_read(5), 0x33u);
    (void)dac_read(5);
    (void)dac_read(5);
    CHECK_EQ(dac_read(5), 0x7du); // 0xf consumes two bytes and wraps to 0.
    bus.write32(dac_data, 0x6a0u);
    CHECK_EQ(dac_read(6), 0xa0u);

    v.config_write32(0x40, 1);
    CHECK_EQ(bus.read32(fbi_init2), 0x80000040u);
    v.reset();
    v.config_write32(0x40, 5);
    CHECK_EQ(bus.read32(fbi_init2) & 0xffu, 0u);
    CHECK_EQ(dac_read(6), 0u);
    bus.write32(dac_data, 0x701u);
    CHECK_EQ(dac_read(5), 0x55u);
    CHECK_EQ(dac_read(5), 0x49u);
}

TEST(voodoo_chip_select_dac_aliases) {
    Bus bus(16u * 1024u * 1024u);
    Voodoo v(bus, 2);
    constexpr u32 base = 0xe6000000u;
    v.config_write32(0x10, base);
    v.config_write32(0x40, 5);

    bus.write32(base + 0x62c, 0x70bu); // FBI-only dacData
    bus.write32(base + 0x62c, 0xd00u);
    CHECK_EQ(bus.read32(base + 0x218), 0x79u);

    bus.write32(base + 0x22c, 0xd00u); // Broadcast advances the same PLL cursor.
    CHECK_EQ(bus.read32(base + 0x218), 0x2eu);
    CHECK_EQ(bus.read32(base + 0x618), 0x2eu);
    CHECK_EQ(bus.read32(base + 0x5218), 0x2eu); // Wrap and absent-chip read alias.

    bus.write32(base + 0xa2c, 0xe00u); // TREX0-only: DAC latch untouched.
    bus.write32(base + 0x122c, 0xe00u); // Absent TREX1.
    CHECK_EQ(bus.read32(base + 0x218), 0x2eu);
}

TEST(voodoo_chip_select_register_targets) {
    Gpu g;
    constexpr u32 base = 0xe6000000u;
    constexpr u32 color1 = 0x148u;
    constexpr u32 texture_mode = 0x300u;
    g.voodoo.config_write32(0x10, base);

    for (u32 chips = 0; chips < 16; ++chips) {
        const u32 alias = base + 0x4000u + (chips << 10);
        const bool fbi_selected = chips == 0 || (chips & 1u);
        const bool trex0_selected = chips == 0 || (chips & 2u);
        g.bus.write32(base + color1, 0xaaaaaa00u);
        g.bus.write32(base + texture_mode, 0x500u);
        g.bus.write32(alias + color1, 0xbbbbbb00u);
        g.bus.write32(alias + texture_mode, 0xa00u);
        CHECK_EQ(g.bus.read32(alias + color1), fbi_selected ? 0xbbbbbb00u : 0xaaaaaa00u);
        CHECK_EQ(g.voodoo.read_reg(texture_mode), trex0_selected ? 0xa00u : 0x500u);
        CHECK_EQ(g.bus.read32(alias), g.voodoo.status());
    }

    g.set_color(0xff0000u);
    g.bus.write32(base + 0x410, Gpu::fixed16(20)); // FBI B.x, shared vertices.
    g.bus.write32(base + 0x41c, Gpu::fixed16(20)); // FBI C.y.
    g.bus.write32(base + 0x880, 0); // A TREX-only command cannot start the FBI renderer.
    CHECK_EQ(g.voodoo.triangles(), 0u);
    g.bus.write32(base + 0x480, 0);
    CHECK_EQ(g.voodoo.triangles(), 1u);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);
}

TEST(voodoo_chip_select_trex_palette) {
    Gpu g;
    constexpr u32 base = 0xe6000000u;
    g.voodoo.config_write32(0x10, base);
    setup_texture(g, (5u << 8) | 1u); // 8-bit palette with perspective correction.
    g.bus.write32(base + 0x800000, 0x0604); // Two palette entries in a DWORD.
    g.set_st(0.875f, 0.625f);

    g.bus.write32(base + 0x334, 0x82ff0000u); // Broadcast sets palette index 4 to red.
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);

    g.bus.write32(base + 0xb34, 0x8200ff00u); // TREX0 sets index 4 to green.
    g.bus.write32(base + 0x734, 0x820000ffu); // FBI-only writes cannot change it.
    g.bus.write32(base + 0x1334, 0x820000ffu); // Neither can writes to absent TREX1.
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x0000ff00u);

    g.bus.write32(base + 0x43c, Gpu::fixed30(0.5f)); // FBI W also feeds TREX0.
    g.bus.write32(base + 0xb34, 0x830000ffu); // Palette index 6 at s = 1.
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x000000ffu);
}

TEST(voodoo_solid_triangle_frame_and_swap) {
    Gpu g;
    CHECK(!g.voodoo.output_active());
    CHECK(g.voodoo.frame().valid()); // a black surface exists even before the swap

    full_screen(g, 0xff0000);
    CHECK_EQ(g.voodoo.triangles(), 1u);
    g.swap();
    CHECK(g.voodoo.output_active());
    CHECK(g.voodoo.frame().valid());
    CHECK_EQ(g.voodoo.frame().width, 640);
    CHECK_EQ(g.voodoo.frame().height, 480);
    CHECK_EQ(g.voodoo.frames(), 1u);
    CHECK_EQ(g.pixel(10, 10), 0x00ff0000u);
    CHECK_EQ(g.pixel(639, 479), 0x00ff0000u);

    // After the swap the displayed buffer is the one that was drawn into.
    CHECK_EQ((g.voodoo.status() >> 10) & 3u, 1u);
}

TEST(voodoo_display_swap_generation_tracks_visible_swaps) {
    Bus bus(16u * 1024u * 1024u);
    Voodoo v(bus, 2);
    const u64 initial_generation = v.display_swap_generation();
    v.write_reg(0x128, 0); // Swap while VGA passthrough is selected.
    CHECK_EQ(v.frames(), 1u);
    CHECK_EQ(v.display_swap_generation(), initial_generation);

    v.write_reg(0x210, 0); // Select Voodoo output for the next swap.
    CHECK(!v.output_active());
    CHECK_EQ(v.display_swap_generation(), initial_generation);
    v.write_reg(0x128, 0);
    CHECK(v.output_active());
    CHECK_EQ(v.display_swap_generation(), initial_generation + 1);

    v.tick(4'000'000);
    CHECK_EQ(v.frames(), 3u);
    CHECK_EQ(v.display_swap_generation(), initial_generation + 1);
    v.write_reg(0x128, 0);
    CHECK_EQ(v.display_swap_generation(), initial_generation + 2);

    v.reset();
    CHECK_EQ(v.frames(), 0u);
    CHECK_EQ(v.display_swap_generation(), initial_generation + 2);
    v.write_reg(0x210, 0);
    v.write_reg(0x128, 0);
    CHECK_EQ(v.display_swap_generation(), initial_generation + 3);
}

TEST(voodoo_completed_frame_delivers_two_swaps_in_one_machine_step) {
    namespace fs = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    struct Files {
        fs::path directory;
        ~Files() { std::error_code ec; fs::remove_all(directory, ec); }
    } files{fs::path("temp") / std::format("voodoo-completed-frame-{}", stamp)};
    fs::create_directories(files.directory);
    const auto bios = (files.directory / "bios.bin").string();
    write_file(bios, std::vector<u8>(0x10000, 0xff));
    SystemConfig cfg;
    cfg.firmware.bios_path = bios;
    cfg.memory.size_mb = 16;
    cfg.video.voodoo_memory_mb = 2;
    cfg.audio.enabled = false;
    cfg.cmos_image_enabled = false;
    auto visible = std::make_unique<Machine>(cfg);
    auto headless = std::make_unique<Machine>(cfg);
    constexpr u32 base = 0xe0000000u;
    {
        Machine* m = visible.get();
        Voodoo& v = *m->voodoo();
        v.config_write32(0x10, base);
        v.write_reg(0x210, 0);
        v.write_reg(0x20c, (32u << 16) | 32u);
        v.write_reg(0x110, 1u << 9); // RGB writes to the front plane.
        v.write_reg(0x148, 0xff0000);
        v.write_reg(0x124, 0);
        v.write_reg(0x110, (1u << 9) | (1u << 14)); // Back plane.
        v.write_reg(0x148, 0x00ff00);
        v.write_reg(0x124, 0);
        // Flat 32-bit guest code issues two MMIO swap commands before HLT.
        auto& cpu = m->cpu().state();
        cpu = CpuState{};
        cpu.mode = CpuMode::protected_mode;
        cpu.cr0 = 0x60000001;
        for (auto& seg : cpu.seg) { seg.limit = 0xffffffffu; seg.flags = 0x40; }
        cpu.seg[1].access = 0x9b;
        cpu.eip = 0x1000;
        const u8 code[]{0x31,0xc0, 0xa3,0x28,0x01,0x00,0xe0,
                       0xa3,0x28,0x01,0x00,0xe0, 0xf4};
        for (u32 i = 0; i < sizeof(code); ++i) m->bus().write8(0x1000 + i, code[i]);
    }
    // Start both runs from identical serialized guest state, independently of
    // platform padding in device state and the initialization of host caches.
    const auto initial_state = (files.directory / "initial.obx").string();
    visible->save_state(initial_state);
    visible->load_state(initial_state);
    headless->load_state(initial_state);

    SdlVoodooPresentation presentation;
    presentation.begin_iteration();
    std::vector<u32> shown;
    const auto render = [&](const VideoFrame& f) {
        CHECK_EQ(f.width, 32);
        CHECK_EQ(f.height, 32);
        CHECK(f.valid());
        if (!f.valid()) return false;
        const u32 pixel = f.pixels[0];
        CHECK(std::all_of(f.pixels, f.pixels + 32 * 32, [&](u32 p) { return p == pixel; }));
        shown.push_back(pixel);
        return true;
    };
    Voodoo& v = *visible->voodoo();
    {
        Voodoo::ScopedDisplayConsumer consumer(&v, [&](const VideoFrame& f, u64 revision) {
            CHECK(visible->active_video() == &v);
            CHECK_EQ(f.serial, v.frames());
            presentation.swap(revision, [&] { return render(f); });
        });
        visible->run_frame();
    }
    presentation.finish(v.scanout_revision(), true, [&] { return render(visible->display_frame()); });
    CHECK((shown == std::vector<u32>{0xff00ff00u, 0xffff0000u}));
    CHECK_EQ(presentation.stats().swaps, 2u);
    CHECK_EQ(presentation.stats().presented, 2u);
    CHECK_EQ(presentation.stats().dropped, 0u);

    headless->run_frame();
    CHECK_EQ(visible->cpu().state().cycles, headless->cpu().state().cycles);
    CHECK_EQ(visible->cpu().instruction_count(), headless->cpu().instruction_count());
    CHECK_EQ(v.display_swap_generation(), headless->voodoo()->display_swap_generation());
    const VideoFrame a = visible->display_frame(), b = headless->display_frame();
    CHECK_EQ(a.serial, b.serial);
    const bool valid_frames = a.valid() && b.valid() && a.width == 32 && a.height == 32 &&
                              b.width == 32 && b.height == 32 && a.stride == 32 && b.stride == 32;
    CHECK(valid_frames);
    if (valid_frames) CHECK(std::equal(a.pixels, a.pixels + 32 * 32, b.pixels));
    const auto visible_state = (files.directory / "visible.obx").string();
    const auto headless_state = (files.directory / "headless.obx").string();
    visible->save_state(visible_state);
    headless->save_state(headless_state);
    CHECK(read_file(visible_state) == read_file(headless_state));

    // Snapshot load and reset invalidate the scanout without emitting a swap.
    const u64 previous_revision = v.scanout_revision();
    visible->load_state(visible_state);
    CHECK(v.scanout_revision() != previous_revision);
    CHECK_EQ(shown.size(), 2u);
    const u64 restored_revision = v.scanout_revision();
    visible->hard_reset();
    CHECK(v.scanout_revision() != restored_revision);
    CHECK(visible->active_video() != &v);
    CHECK_EQ(shown.size(), 2u);
}

TEST(voodoo_completed_frame_scope_and_refresh_revision) {
    Gpu g;
    auto& v = g.voodoo;
    v.write_reg(0x20c, (32u << 16) | 32u);
    int swaps = 0;
    const auto notify = [&](const VideoFrame& f, u64 revision) {
        CHECK(v.output_active());
        CHECK(!v.passthrough());
        CHECK_EQ(f.serial, v.frames());
        CHECK_EQ(revision, v.scanout_revision());
        ++swaps;
    };
    {
        Voodoo::ScopedDisplayConsumer consumer(&v, notify);
        v.tick(4'000'000);
        CHECK_EQ(swaps, 0);
        g.swap();
        CHECK_EQ(swaps, 1);
        const u64 revision = v.scanout_revision();
        v.tick(4'000'000); // Same scanout must not require a second present.
        CHECK_EQ(v.scanout_revision(), revision);
        v.write_reg(0x114, 0);
        v.write16(0x400000u + 2u * (32u * 32u - 1u), 0xf800u); // (1023, 0), outside the mode.
        v.tick(4'000'000);
        CHECK_EQ(v.scanout_revision(), revision);
        CHECK_EQ(g.pixel(31, 31), 0u);
        CHECK_EQ(swaps, 1);
        // Small front-buffer change outside a sample grid, using the PCI LFB stride.
        v.write16(0x400000u + 2u * (31u * 1024u + 31u), 0xf800u);
        v.tick(4'000'000);
        CHECK(v.scanout_revision() != revision);
        CHECK_EQ(g.pixel(31, 31), 0xff0000u);
        CHECK_EQ(swaps, 1);
        const u64 refreshed = v.scanout_revision();
        v.write_reg(0x20c, (32u << 16) | 32u); // Same-size geometry rewrite also clears scanout.
        CHECK(v.scanout_revision() != refreshed);
        v.write_reg(0x210, 1);
        g.swap(); // VGA passthrough, no visible Voodoo notification.
        CHECK_EQ(swaps, 1);
        v.write_reg(0x210, 0);
        g.swap();
        CHECK_EQ(swaps, 2);
        v.reset();
        CHECK_EQ(swaps, 2);
    }
    g.reset_state();
    g.swap(); // No consumer.
    CHECK_EQ(swaps, 2);
    {
        Voodoo::ScopedDisplayConsumer consumer(&v, notify);
        g.swap(); // A later step attaches a fresh scope.
        CHECK_EQ(swaps, 3);
    }
    g.swap();
    CHECK_EQ(swaps, 3);
}

TEST(voodoo_relative_buffers_keep_back_draws_off_scanout_until_swap) {
    Gpu g;
    g.voodoo.write_reg(0x148, 0xff0000);
    g.voodoo.write_reg(0x124, 0);
    g.swap();
    CHECK_EQ((g.voodoo.status() >> 10) & 3u, 1u);
    CHECK_EQ(g.pixel(8, 8), 0x00ff0000u);

    g.voodoo.write_reg(0x148, 0x00ff00);
    g.voodoo.write_reg(0x124, 0); // Fill the new back buffer.
    g.triangle(32, 0, 64, 0, 32, 32, 0xffffff);
    g.fbz(1u << 9); // Write RGB in the displayed buffer.
    g.triangle(64, 0, 96, 0, 64, 32, 0x0000ff);
    g.voodoo.tick(4'000'000);
    CHECK_EQ((g.voodoo.status() >> 10) & 3u, 1u);
    CHECK_EQ(g.pixel(8, 8), 0x00ff0000u);
    CHECK_EQ(g.pixel(40, 8), 0x00ff0000u);
    CHECK_EQ(g.pixel(72, 8), 0x000000ffu);

    g.swap(); // Draw selection is still front.
    CHECK_EQ((g.voodoo.status() >> 10) & 3u, 0u);
    CHECK_EQ(g.pixel(8, 8), 0x0000ff00u);
    CHECK_EQ(g.pixel(40, 8), 0x00ffffffu);
    CHECK_EQ(g.pixel(72, 8), 0x0000ff00u);
}

TEST(voodoo_triangle_orientation_and_degenerate) {
    Gpu g;
    g.triangle(10, 10, 100, 10, 10, 100, 0x00ff00);     // clockwise
    g.triangle(200, 100, 200, 10, 300, 10, 0x0000ff);   // counter-clockwise
    g.triangle(400, 400, 400, 400, 400, 400, 0xffffff); // degenerate point
    g.triangle(0, 0, 50, 50, 100, 100, 0xffffff);       // collinear
    g.swap();
    CHECK_EQ(g.voodoo.triangles(), 4u);
    CHECK_EQ(g.pixel(20, 20), 0x0000ff00u);
    CHECK_EQ(g.pixel(210, 20), 0x000000ffu);
    CHECK_EQ(g.pixel(150, 150), 0x00000000u);
}

TEST(voodoo_gouraud_interpolation) {
    Gpu g;
    g.set_color(0, 255);
    g.set_z(0);
    g.voodoo.write_reg(0x040, Gpu::fixed12(2.55f)); // dRed/dX
    g.voodoo.write_reg(0x044, 0);
    g.voodoo.write_reg(0x048, 0);
    g.set_vertices(0, 0, 100, 0, 0, 100);
    g.voodoo.write_reg(0x080, 0);
    g.swap();
    const u32 px = g.pixel(50, 5);
    const int red = int((px >> 16) & 0xffu);
    CHECK(red >= 118 && red <= 138);
    CHECK_EQ(int((px >> 8) & 0xffu), 0);
}

TEST(voodoo_clip_rectangle) {
    Gpu g;
    g.set_clip(10, 20, 10, 20);
    g.fbz(0x00004201u); // clip enable + RGB writes + back buffer
    full_screen(g, 0xff0000);
    g.swap();
    CHECK_EQ(g.pixel(10, 10), 0x00ff0000u);
    CHECK_EQ(g.pixel(19, 19), 0x00ff0000u);
    CHECK_EQ(g.pixel(20, 20), 0x00000000u);
    CHECK_EQ(g.pixel(9, 10), 0x00000000u);
    CHECK_EQ(g.pixel(10, 20), 0x00000000u);
}

TEST(voodoo_bottom_origin_preserves_triangle_parameters_and_screen_clip) {
    Gpu g;
    constexpr u32 bottom_origin = 1u << 17;
    // The programmed origin differs from the visible height minus one.
    g.voodoo.write_reg(0x21c, 463u << 22);
    g.set_clip(0, 64, 450, 454);
    g.fbz(bottom_origin | 0x000046f1u); // Clip, RGB/Z writes, depth always passes.
    g.set_color(0);
    g.set_z(100);
    g.set_vertices(0, 0, 128, 0, 0, 128);
    g.voodoo.write_reg(0x104, 1u << 26); // Interpolate at the pixel center.
    g.voodoo.write_reg(0x060, Gpu::fixed12(8)); // dR/dY
    g.voodoo.write_reg(0x06c, Gpu::fixed12(8)); // dZ/dY
    g.voodoo.write_reg(0x080, 0);

    setup_texture(g, 10u << 8); // RGB565, point sampled.
    g.voodoo.write32(Gpu::texture_load16(0, 3), 0x07e007e0);
    g.set_st(0.5f, 0.5f);
    g.voodoo.write_reg(0x078, Gpu::fixed18(0.25f)); // dT/dY
    g.set_vertices(32, 0, 128, 0, 32, 128);
    g.voodoo.write_reg(0x080, 0);

    g.swap();
    CHECK_EQ(g.pixel(8, 451), 0x00630000u); // Guest Y = 12.5.
    CHECK_EQ(g.pixel(40, 451), 0x0000ff00u); // Guest Y = 12, texel row 3.
    CHECK_EQ(g.pixel(40, 453), 0u); // Inside the clip, but texel row 2 is black.
    CHECK_EQ(g.pixel(8, 449), 0u);
    CHECK_EQ(g.pixel(8, 454), 0u);
    g.voodoo.write_reg(0x114, 2u << 6);
    CHECK_EQ(g.voodoo.read16(0x400000u + (451u * 1024u + 8u) * 2u), 200u);
}

TEST(voodoo_fastfill_and_depth_buffer) {
    Gpu g;
    g.set_clip(4, 12, 4, 12);
    g.voodoo.write_reg(0x130, 0x1234);
    g.fbz(0x00004400u); // back buffer, depth write only
    g.voodoo.write_reg(0x124, 0);
    g.voodoo.write_reg(0x114, 2u << 6); // LFB reads from depth buffer
    CHECK_EQ(g.voodoo.read16(0x400000u + ((5u * 1024u + 5u) * 2u)), 0x1234u);
    CHECK_EQ(g.voodoo.read16(0x400000u + ((20u * 1024u + 20u) * 2u)), 0x0000u);

    g.voodoo.write_reg(0x148, 0x0000ff00u); // color1 = green
    g.fbz(0x00004200u);                     // back buffer + RGB writes
    g.voodoo.write_reg(0x124, 0);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x0000ff00u);
    CHECK_EQ(g.pixel(3, 3), 0x00000000u);
}

TEST(voodoo_dither_triangle_endpoints) {
    Gpu g;
    g.voodoo.write_reg(0x104, 2u); // RGB from color1.
    g.voodoo.write_reg(0x114, 0u); // Read front buffer, RGB565.
    g.set_vertices(0, 0, 36, 0, 0, 36);
    for (u32 mode : {0u, 1u << 11}) {
        g.fbz(0x300u | mode); // RGB writes and dithering, front buffer.
        g.voodoo.write_reg(0x148, 0xffffffu);
        g.voodoo.write_reg(0x080, 0);
        CHECK_EQ(g.voodoo.read16(0x400000u + 3 * 2048), 0xffffu);
        g.voodoo.write_reg(0x148, 0);
        g.voodoo.write_reg(0x080, 0);
        // The 4x4 matrix's largest rank is at (0,3).
        CHECK_EQ(g.voodoo.read32(0x400000u + 3 * 2048), 0u);
    }
}

TEST(voodoo_dither_quantization_all_levels) {
    constexpr int extent = 8; // Multiple complete periods of both matrices.
    constexpr int bayer4[4][4] = {
        {0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5},
    };
    constexpr int bayer2[2][2] = {{0, 2}, {3, 1}};
    constexpr std::array<int, 3> maxima{31, 63, 31};
    const auto channels = [](u16 rgb) {
        return std::array<int, 3>{rgb >> 11, (rgb >> 5) & 63, rgb & 31};
    };

    // Each path writes the same swatches through the documented registers.
    // Read the packed 16-bit result directly, before scanout expands RGB.
    for (unsigned threads : {1u, 4u}) {
        for (bool triangle : {false, true}) {
            for (u32 mode : {0u, 1u << 11, 1u << 8, (1u << 8) | (1u << 11)}) {
                Gpu g(Voodoo::TextureLodLayout::Sst1, 4, threads);
                const bool dither = (mode & (1u << 8)) != 0;
                const int period = (mode & (1u << 11)) ? 2 : 4;
                const int ranks = period * period;
                g.fbz(0x201u | mode); // Front RGB writes, clipping enabled.
                g.voodoo.write_reg(0x104, 2u); // RGB from color1.
                g.voodoo.write_reg(0x114, 0u);
                const auto draw = [&](int left, int top, u32 rgb) {
                    g.set_clip(left, left + extent, top, top + extent);
                    g.voodoo.write_reg(0x148, rgb);
                    if (triangle) {
                        // Cover the whole clipped swatch with one triangle.
                        g.set_vertices(float(left), float(top), float(left + 2 * extent),
                                       float(top), float(left), float(top + 2 * extent));
                        g.voodoo.write_reg(0x080, 0);
                    } else {
                        g.voodoo.write_reg(0x124, 0);
                    }
                };
                for (int v = 0; v < 256; ++v)
                    draw((v % 16) * extent, (v / 16) * extent, u32(v) * 0x010101u);
                draw(16 * extent, 0, 0x127fcfu); // Distinct RGB channel inputs.

                std::array<std::array<int, 3>, extent * extent> previous{};
                std::array<int, 3> previous_sums{};
                int reference_mismatches = 0;
                int endpoint_mismatches = 0;
                int monotonicity_errors = 0;
                int nonunique_sums = 0;
                int mean_errors = 0;
                const auto verify = [&](int left, int top, const std::array<int, 3>& input, bool gray) {
                    std::array<int, 3> sums{};
                    for (int y = 0; y < extent; ++y) {
                        for (int x = 0; x < extent; ++x) {
                            const auto actual = channels(g.voodoo.read16(
                                0x400000u + 2u * (u32(top + y) * 1024u + u32(left + x))));
                            const int rank = period == 2 ? bayer2[y % 2][x % 2] : bayer4[y % 4][x % 4];
                            for (std::size_t c = 0; c < actual.size(); ++c) {
                                // Floating reference is independent of the integer
                                // implementation. Each rank is a midpoint threshold.
                                const int expected = dither ? int(std::floor(
                                    double(input[c]) * maxima[c] / 255.0 + (rank + 0.5) / ranks))
                                    : input[c] / (maxima[c] == 63 ? 4 : 8);
                                reference_mismatches += actual[c] != expected;
                                if (input[c] == 0 || input[c] == 255)
                                    endpoint_mismatches += actual[c] != (input[c] == 0 ? 0 : maxima[c]);
                                if (gray) {
                                    auto& prior = previous[y * extent + x][c];
                                    monotonicity_errors += actual[c] < prior;
                                    prior = actual[c];
                                }
                                if (x < period && y < period) sums[c] += actual[c];
                            }
                        }
                    }
                    if (dither) {
                        // A full period averages to within half a rank step of
                        // the normalized channel value. Check in integer units.
                        for (std::size_t c = 0; c < sums.size(); ++c) {
                            mean_errors += 2 * std::abs(sums[c] * 255 - input[c] * maxima[c] * ranks) > 255;
                            if (gray && period == 4) {
                                nonunique_sums += input[c] > 0 && sums[c] <= previous_sums[c];
                                previous_sums[c] = sums[c];
                            }
                        }
                    }
                };
                for (int v = 0; v < 256; ++v)
                    verify((v % 16) * extent, (v / 16) * extent, {v, v, v}, true);
                verify(16 * extent, 0, {0x12, 0x7f, 0xcf}, false);
                CHECK_EQ(reference_mismatches, 0);
                CHECK_EQ(endpoint_mismatches, 0);
                CHECK_EQ(monotonicity_errors, 0);
                CHECK_EQ(nonunique_sums, 0);
                CHECK_EQ(mean_errors, 0);
                const auto stats = g.voodoo.raster_stats();
                CHECK_EQ(stats.threads, threads);
                CHECK_EQ(stats.batches > 0, threads > 1);
                if (triangle) CHECK_EQ(stats.worker_pixels > 0, threads > 1);
            }
        }
    }
}

TEST(voodoo_bottom_origin_fastfill_uses_programmed_subtraction) {
    Gpu g;
    g.voodoo.write_reg(0x21c, 463u << 22);
    g.fbz((1u << 17) | 0x00004200u);
    g.set_clip(4, 12, 6, 10);
    g.voodoo.write_reg(0x148, 0x00ff00);
    g.voodoo.write_reg(0x124, 0);
    g.swap();
    CHECK_EQ(g.pixel(5, 454), 0x0000ff00u);
    CHECK_EQ(g.pixel(5, 457), 0x0000ff00u);
    CHECK_EQ(g.pixel(5, 453), 0u);
    CHECK_EQ(g.pixel(5, 458), 0u);
}

TEST(voodoo_depth_test_and_counters) {
    Gpu g;
    g.clear_depth(0xffff);

    const u32 depth_mode = 0x00004630u; // depth on, less, depth write, RGB write
    g.fbz(depth_mode);
    g.triangle(0, 0, 100, 0, 0, 100, 0xff0000, 255, 100);
    g.triangle(0, 0, 100, 0, 0, 100, 0x00ff00, 255, 200);
    CHECK(g.voodoo.read_reg(0x154) > 0);
    CHECK(g.voodoo.read_reg(0x15c) > 0);
    g.swap();
    CHECK_EQ(g.pixel(20, 20), 0x00ff0000u);
}

TEST(voodoo_alpha_test) {
    Gpu g;
    g.voodoo.write_reg(0x10c, 1u | (4u << 1) | (128u << 24)); // greater than 128
    g.triangle(10, 10, 100, 10, 10, 100, 0x00ff00, 255);
    g.triangle(200, 10, 300, 10, 200, 100, 0xff0000, 64);
    CHECK(g.voodoo.read_reg(0x158) > 0);
    g.swap();
    CHECK_EQ(g.pixel(20, 20), 0x0000ff00u);
    CHECK_EQ(g.pixel(210, 20), 0x00000000u);
}

TEST(voodoo_alpha_mask_uses_selected_other_before_combine) {
    Gpu g;
    g.fbz(0x00006200u); // Alpha mask, RGB writes, draw to back buffer.
    g.voodoo.write_reg(0x104, 1u << 25); // Select iterated alpha and invert ACU output.
    g.triangle(0, 0, 20, 0, 0, 20, 0xff0000, 1);
    const u32 failures_after_pass = g.voodoo.read_reg(0x158);
    CHECK_EQ(failures_after_pass, 0u);

    const u32 pixels_in = g.voodoo.read_reg(0x14c);
    g.triangle(32, 0, 52, 0, 32, 20, 0xff0000, 0);
    const u32 rejected = g.voodoo.read_reg(0x14c) - pixels_in;
    CHECK(rejected > 0u);
    CHECK_EQ(g.voodoo.read_reg(0x158) - failures_after_pass, rejected);

    g.voodoo.write_reg(0x148, 0x01000000u);
    g.voodoo.write_reg(0x104, 2u << 2); // Select color1 alpha with no inversion.
    g.triangle(64, 0, 84, 0, 64, 20, 0xff0000, 0);
    CHECK_EQ(g.voodoo.read_reg(0x158), rejected);

    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);
    CHECK_EQ(g.pixel(37, 5), 0u);
    CHECK_EQ(g.pixel(69, 5), 0x00ff0000u);
}

TEST(voodoo_combine_alpha_uses_original_other_and_keeps_negative_product) {
    Gpu g;
    setup_texture(g, 12u << 8); // ARGB4444
    g.voodoo.write32(Gpu::texture_load16(0, 0), 0x4f00cf00); // Red, A=204 and A=68.
    g.set_color(0, 128);
    // Select texture RGB/A. Multiply -a_local by the original a_other + 1,
    // then add a_local. The two texels produce alpha 25 and 93.
    g.voodoo.write_reg(0x104, (1u << 27) | 1u | (1u << 2) |
        (1u << 17) | (1u << 18) | (2u << 19) | (1u << 22) | (1u << 23));
    g.voodoo.write_reg(0x10c, 1u | (4u << 1) | (64u << 24)); // Alpha greater than 64.

    g.set_st(0.5f, 0.5f);
    textured_triangle(g);
    const u32 rejected = g.voodoo.read_reg(0x158);
    g.set_st(1.5f, 0.5f);
    g.set_vertices(32, 0, 52, 0, 32, 20);
    g.voodoo.write_reg(0x080, 0);

    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0u);
    CHECK_EQ(g.pixel(37, 5), 0x00ff0000u);
    CHECK(rejected > 0u);
    CHECK_EQ(g.voodoo.read_reg(0x158), rejected);
}

TEST(voodoo_alpha_blending) {
    Gpu g;
    // src factor = source alpha, dst factor = 1 - source alpha
    g.voodoo.write_reg(0x10c, (1u << 4) | (1u << 8) | (5u << 12));
    g.triangle(10, 10, 100, 10, 10, 100, 0xff0000, 128);
    g.swap();
    const u32 px = g.pixel(20, 20);
    const int r = int((px >> 16) & 0xffu);
    CHECK(r >= 118 && r <= 138);
    CHECK_EQ(int((px >> 8) & 0xffu), 0);
    CHECK_EQ(int(px & 0xffu), 0);
}

TEST(voodoo_chroma_key) {
    Gpu g;
    g.fbz(0x00004202u); // chroma key enable + back buffer + RGB writes
    g.voodoo.write_reg(0x134, 0x0000ff00u);
    g.triangle(10, 10, 100, 10, 10, 100, 0x00ff00);
    g.triangle(200, 10, 300, 10, 200, 100, 0xff0000);
    CHECK(g.voodoo.read_reg(0x150) > 0);
    g.swap();
    CHECK_EQ(g.pixel(20, 20), 0x00000000u);
    CHECK_EQ(g.pixel(210, 20), 0x00ff0000u);
}

TEST(voodoo_stipple_pattern) {
    Gpu g;
    g.voodoo.write_reg(0x140, 0x0000000fu);
    g.fbz(0x00005204u); // stipple + pattern mode + RGB writes + back buffer
    g.triangle(-10, -10, 20, -10, -10, 20, 0xff0000);
    g.swap();
    CHECK_EQ(g.pixel(0, 0), 0x00000000u);
    CHECK_EQ(g.pixel(4, 0), 0x00ff0000u);
    CHECK_EQ(g.pixel(5, 0), 0x00ff0000u);
    CHECK_EQ(g.pixel(8, 0), 0x00000000u);
}

TEST(voodoo_fog_table) {
    Gpu g;
    // Load a fog table whose entries all represent fully fogged pixels.
    for (u32 n = 0; n < 32; ++n) g.voodoo.write_reg(0x160u + n * 4u, 0xff00ff00u);
    g.voodoo.write_reg(0x12c, 0x000000ffu); // blue fog
    g.voodoo.write_reg(0x108, 0x00000005u); // enable, drop source colour, add Afog*Cfog
    g.triangle(10, 10, 100, 10, 10, 100, 0xff0000);
    g.swap();
    CHECK_EQ(g.pixel(20, 20), 0x000000ffu);
}

TEST(voodoo_fog_uses_iterated_alpha) {
    Gpu g;
    g.voodoo.write_reg(0x12c, 0x000000ffu); // Blue fog.
    g.voodoo.write_reg(0x108, 9u); // Enable fog and select iterated alpha.
    g.voodoo.write_reg(0x148, 0xff000000u);
    // ACU scales color1 alpha by 256 minus the iterated alpha, then drops 8 bits.
    g.voodoo.write_reg(0x104, (2u << 2) | (1u << 19));
    g.triangle(0, 0, 20, 0, 0, 20, 0xff0000, 0);
    g.triangle(32, 0, 52, 0, 32, 20, 0xff0000, 255);

    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);
    CHECK_EQ(g.pixel(37, 5), 0x000000ffu);
}

TEST(voodoo_fog_constant_controls) {
    Gpu g;
    g.voodoo.write_reg(0x104, 2u << 2); // ACU uses color1 alpha.
    g.voodoo.write_reg(0x148, 0u);
    for (u32 n = 0; n < 32; ++n) g.voodoo.write_reg(0x160u + n * 4u, 0xff00ff00u);

    const auto draw = [&](int x, u32 mode, u32 z = 0) {
        g.voodoo.write_reg(0x108, mode);
        g.triangle(x, 0, x + 20, 0, x, 20, 0xff0000, 255, z);
    };
    g.voodoo.write_reg(0x12c, 0x000000ffu);
    draw(0, 0x29u);         // Constant overrides iterated alpha.
    draw(32, 0x21u);        // Constant overrides table alpha.
    draw(64, 0x39u, 3840);  // Constant overrides Z with both selectors set.
    draw(96, 0x3du);        // fogmult suppresses the source RGB.
    draw(128, 0x3fu);       // fogadd still leaves the constant contribution.
    draw(160, 0x3eu);       // Disabled fog passes the source RGB.
    draw(192, 0x19u);       // In nonconstant mode Z=0 wins over alpha=255.

    g.voodoo.write_reg(0x12c, 0x004000ffu);
    draw(224, 0x3bu);       // With fogadd set, add the constant and saturate red.

    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff00ffu);
    CHECK_EQ(g.pixel(37, 5), 0x00ff00ffu);
    CHECK_EQ(g.pixel(69, 5), 0x00ff00ffu);
    CHECK_EQ(g.pixel(101, 5), 0x000000ffu);
    CHECK_EQ(g.pixel(133, 5), 0x000000ffu);
    CHECK_EQ(g.pixel(165, 5), 0x00ff0000u);
    CHECK_EQ(g.pixel(197, 5), 0x00ff0000u);
    CHECK_EQ(g.pixel(229, 5), 0x00ff00ffu);
}

TEST(voodoo_texture_nearest_and_perspective) {
    Gpu g;
    setup_texture(g, 10u << 8); // RGB565, point sampled, no perspective
    g.voodoo.write32(Gpu::texture_load16(64, 64), 0x07e0f800); // red, green

    g.set_st(64.75f, 64.75f);
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);

    g.set_st(65.75f, 64.75f);
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x0000ff00u);

    // Perspective division: S/W = 0.5 * S and 1/W = 0.5 gives back S.
    g.voodoo.write_reg(0x300, (10u << 8) | 1u);
    g.set_st(64.75f * 0.5f, 64.75f * 0.5f, 0.5f);
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);
}

TEST(voodoo_combine_texture_rgb_at_ordinary_factors) {
    Gpu g;
    setup_texture(g, (12u << 8) | 1u); // ARGB4444 with perspective correction.
    g.voodoo.write32(Gpu::texture_load16(10, 6), 0xfc84fc84); // RGB = (204, 136, 68).
    g.set_st(5.25f, 3.25f, 0.5f);
    constexpr u32 texture_rgb = (1u << 27) | 1u;
    g.set_color(0xff7f3f);
    g.voodoo.write_reg(0x104, texture_rgb | (1u << 10) | (1u << 13));
    textured_triangle(g); // Modulated RGB = (204, 68, 17).

    g.voodoo.write_reg(0x104, texture_rgb | (1u << 4)); // Zero factor mux, complemented.
    g.set_vertices(32, 0, 52, 0, 32, 20);
    g.voodoo.write_reg(0x080, 0);

    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ce4510u);
    CHECK_EQ(g.pixel(37, 5), 0x00ce8a42u);
}

TEST(voodoo_combine_rgb_subtracts_local_and_truncates_signed_product) {
    Gpu g;
    g.voodoo.write_reg(0x144, 0x00a02020);
    g.voodoo.write_reg(0x148, 0x0020a0a0);
    // Compute ((color1 - color0) * 129/256) + color0, then invert.
    g.voodoo.write_reg(0x104, 2u | (1u << 4) | (1u << 9) | (3u << 10) |
        (1u << 13) | (1u << 14) | (1u << 16));
    g.triangle(0, 0, 20, 0, 0, 20, 0, 128);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00a59e9cu); // Inverted RGB = (160, 159, 159).
}

TEST(voodoo_texture_bilinear) {
    Gpu g;
    setup_texture(g, (10u << 8) | (1u << 2)); // RGB565, magnify bilinear
    g.voodoo.write32(Gpu::texture_load16(64, 64), 0x07e0f800);
    g.voodoo.write32(Gpu::texture_load16(64, 65), 0x07e0f800);

    // u = 64.5 and v = 64.5: an even blend of the two texels.
    g.set_st(65.0f, 65.0f);
    textured_triangle(g);
    g.swap();
    const u32 px = g.pixel(5, 5);
    const int r = int((px >> 16) & 0xffu);
    const int gr = int((px >> 8) & 0xffu);
    CHECK(r >= 100 && r <= 155);
    CHECK(gr >= 100 && gr <= 155);
    CHECK(int(px & 0xffu) <= 8);
}

TEST(voodoo_texture_wrap_and_clamp) {
    Gpu g;
    setup_texture(g, 10u << 8);
    g.voodoo.write32(Gpu::texture_load16(62, 0), 0xf8000000);  // red at S=63
    g.voodoo.write32(Gpu::texture_load16(254, 0), 0x07e00000); // green at S=255

    g.set_st(320.0f, 0.5f);
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u); // wrapped to texel 63

    g.voodoo.write_reg(0x300, (10u << 8) | (1u << 6)); // clamp S
    g.set_st(320.0f, 0.5f);
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x0000ff00u); // clamped to texel 255
}

TEST(voodoo_lfb_writes_and_reads) {
    Gpu g;
    g.voodoo.write_reg(0x114, 0x00000050u); // format 0, write/read back buffer
    const u32 offset = (2u * 1024u + 2u) * 2u;
    g.voodoo.write32(0x400000u + offset, 0x07e0f800u); // red, green
    CHECK_EQ(g.voodoo.read32(0x400000u + offset), 0x07e0f800u);
    CHECK_EQ(g.voodoo.read16(0x400000u + offset), 0xf800u);
    g.swap();
    CHECK_EQ(g.pixel(2, 2), 0x00ff0000u);
    CHECK_EQ(g.pixel(3, 2), 0x0000ff00u);

    // 32-bit ARGB format 5.
    g.voodoo.write_reg(0x114, 0x00000015u); // format 5 + write back
    g.voodoo.write32(0x400000u + (10u * 1024u + 10u) * 4u, 0xff00ff00u);
    g.swap();
    CHECK_EQ(g.pixel(10, 10), 0x0000ff00u);
}

TEST(voodoo_lfb_pci_pitch_raster_reads) {
    constexpr u32 lfb = 0x400000u;
    for (u32 width : {640u, 319u}) {
        Gpu g;
        g.voodoo.write_reg(0x20c, (16u << 16) | width);
        g.set_clip(0, width, 0, 16);
        g.triangle(0, 1, 8, 1, 0, 8, 0xff0000);

        // PCI reads always have a 2048-byte pitch, even in a 32-bit write format.
        // The triangle is queued; this read must also synchronize the rasterizer.
        g.voodoo.write_reg(0x114, (1u << 6) | 5u);
        CHECK_EQ(g.voodoo.read32(lfb + 0x800u), 0xf800f800u);
        CHECK_EQ(g.voodoo.read16(lfb + 0x1004u), 0xf800u);
        CHECK_EQ(g.voodoo.read8(lfb + 0x1005u), 0xf8u);
        CHECK_EQ(g.voodoo.read32(lfb), 0u);
        CHECK_EQ(g.voodoo.read16(lfb + width * 2u), 0u);

        g.swap();
        CHECK_EQ(g.pixel(0, 1), 0x00ff0000u);
        CHECK_EQ(g.pixel(2, 2), 0x00ff0000u);
        CHECK_EQ(g.pixel(0, 0), 0u);
    }
}

TEST(voodoo_lfb_pci_pitch_16bit_writes_scanout) {
    Gpu g;
    constexpr u32 width = 319;
    constexpr u32 lfb = 0x400000u;
    g.voodoo.write_reg(0x20c, (16u << 16) | width);
    g.voodoo.write_reg(0x114, 0x50u);
    g.voodoo.write32(lfb + 0x800u, 0x07e0f800u);
    g.voodoo.write16(lfb + 0x804u, 0x001fu);
    g.voodoo.write8(lfb + 0x806u, 0xffu);
    g.voodoo.write8(lfb + 0x807u, 0xffu);

    // At the visible edge of this odd-width mode, the second pixel of the
    // pair is outside the image. It must not spill into the next row.
    g.voodoo.write32(lfb + (width - 1u) * 2u, 0x001fffe0u);
    g.voodoo.write16(lfb + width * 2u, 0x001fu);
    g.voodoo.write8(lfb + width * 2u + 1u, 0xffu);
    g.voodoo.write32(lfb + (width + 1u) * 2u, 0xffffffffu);
    CHECK_EQ(g.voodoo.read32(lfb + (width - 1u) * 2u), 0x0000ffe0u);
    CHECK_EQ(g.voodoo.read32(lfb + 0x800u), 0x07e0f800u);
    CHECK_EQ(g.voodoo.read16(lfb + 0x804u), 0x001fu);
    CHECK_EQ(g.voodoo.read8(lfb + 0x807u), 0xffu);

    g.swap();
    CHECK_EQ(g.pixel(width - 1u, 0), 0x00ffff00u);
    CHECK_EQ(g.pixel(0, 1), 0x00ff0000u);
    CHECK_EQ(g.pixel(1, 1), 0x0000ff00u);
    CHECK_EQ(g.pixel(2, 1), 0x000000ffu);
    CHECK_EQ(g.pixel(3, 1), 0x00ffffffu);
    CHECK_EQ(g.pixel(4, 1), 0u);
    CHECK_EQ(g.pixel(0, 2), 0u);
}

TEST(voodoo_lfb_pci_pitch_32bit_and_depth_writes) {
    Gpu g;
    constexpr u32 width = 640;
    constexpr u32 lfb = 0x400000u;
    g.voodoo.write_reg(0x20c, (16u << 16) | width);
    g.voodoo.write_reg(0x114, 0x54u); // 24-bit RGB, one dword per pixel.
    g.voodoo.write32(lfb + 0x1000u, 0x00ff0000u);
    g.voodoo.write_reg(0x114, 0x55u); // 32-bit ARGB.
    g.voodoo.write32(lfb + 0x1004u, 0xff00ff00u);
    g.voodoo.write32(lfb + width * 4u, 0xff0000ffu); // Outside row 0.

    // Formats 12-14 carry both color and Z in one 32-bit pixel.
    g.voodoo.write_reg(0x114, 0x5cu);
    g.voodoo.write32(lfb + 0x1008u, 0x1234001fu);
    g.voodoo.write_reg(0x114, 0x5du);
    g.voodoo.write32(lfb + 0x100cu, 0x56787c00u);
    g.voodoo.write_reg(0x114, 0x5eu);
    g.voodoo.write32(lfb + 0x1010u, 0x9abcfc00u);
    g.voodoo.write32(lfb + width * 4u, 0xffff801fu); // Outside row 0.
    CHECK_EQ(g.voodoo.read32(lfb + 0x800u), 0x07e0f800u);
    CHECK_EQ(g.voodoo.read16(lfb + 0x804u), 0x001fu);

    g.voodoo.write_reg(0x114, 0x9eu); // Read depth in 16-bit units.
    CHECK_EQ(g.voodoo.read32(lfb + 0x804u), 0x56781234u);
    CHECK_EQ(g.voodoo.read16(lfb + 0x808u), 0x9abcu);
    CHECK_EQ(g.voodoo.read8(lfb + 0x809u), 0x9au);

    g.voodoo.write_reg(0x114, 0x8fu); // Two 16-bit depths per dword.
    g.voodoo.write32(lfb + 0x810u, 0x24681357u);
    g.voodoo.write16(lfb + 0x814u, 0xabcdu);
    g.voodoo.write8(lfb + 0x816u, 0x34u);
    g.voodoo.write8(lfb + 0x817u, 0x12u);
    g.voodoo.write32(lfb + width * 2u, 0xffffffffu);
    CHECK_EQ(g.voodoo.read32(lfb + 0x810u), 0x24681357u);
    CHECK_EQ(g.voodoo.read32(lfb + 0x814u), 0x1234abcdu);
    CHECK_EQ(g.voodoo.read32(lfb + 0x800u), 0u);
    CHECK_EQ(g.voodoo.read32(lfb + width * 2u), 0u);

    g.swap();
    CHECK_EQ(g.pixel(0, 1), 0x00ff0000u);
    CHECK_EQ(g.pixel(1, 1), 0x0000ff00u);
    CHECK_EQ(g.pixel(2, 1), 0x000000ffu);
    CHECK_EQ(g.pixel(3, 1), 0x00ff0000u);
    CHECK_EQ(g.pixel(4, 1), 0x00ff0000u);
    CHECK_EQ(g.pixel(0, 2), 0u);
    CHECK_EQ(g.pixel(width - 1u, 0), 0u);
}

TEST(voodoo_scanout_rgb565_all_values_and_refresh) {
    Gpu g;
    constexpr u32 width = 257, height = 257;
    constexpr u32 count = width * height;
    constexpr u32 lfb = 0x400000u;
    g.voodoo.write_reg(0x20c, (height << 16) | width);
    g.voodoo.write_reg(0x114, 0x50); // Read/write back buffer.
    for (u32 i = 0; i < count; ++i) g.voodoo.write16(lfb + 2u * (1024u * (i / width) + i % width), u16(i));
    g.swap();

    const VideoFrame f = g.voodoo.frame();
    CHECK(f.valid());
    CHECK_EQ(f.width, width);
    CHECK_EQ(f.height, height);
    CHECK_EQ(f.stride, width);
    for (u32 i = 0; i < count; ++i) {
        CHECK_EQ(f.pixels[i], scanout_rgb565(u16(i)));
    }

    g.voodoo.write_reg(0x114, 0); // Front writes are visible on refresh.
    g.voodoo.write16(lfb + 2u * (1024u * (height - 1u) + width - 1u), 0xa32fu);
    g.voodoo.tick(4'000'000);
    const VideoFrame refreshed = g.voodoo.frame();
    CHECK_EQ(refreshed.serial, f.serial + 1);
    CHECK_EQ(refreshed.pixels[count - 1], scanout_rgb565(0xa32fu));
    CHECK_EQ(refreshed.pixels[count - 2], scanout_rgb565(u16(count - 2)));
}

TEST(voodoo_scanout_plane_spacing_and_short_vram) {
    constexpr u32 width = 67, height = 37;
    constexpr u32 count = width * height;
    for (u32 pages : {1u, 511u}) {
        Gpu g(Voodoo::TextureLodLayout::Sst1, 2);
        g.voodoo.write_reg(0x20c, (height << 16) | width);
        g.voodoo.write_reg(0x218, pages << 11);
        g.voodoo.write_reg(0x114, 0x50);
        for (u32 i = 0; i < count; ++i) {
            g.voodoo.write16(0x400000u + 2u * (1024u * (i / width) + i % width), u16(0x8001u | (i * 7u)));
        }
        g.swap();

        const VideoFrame f = g.voodoo.frame();
        CHECK_EQ(f.width, width);
        CHECK_EQ(f.height, height);
        const u32 available = std::min(count, (2u * 1024u * 1024u - pages * 4096u) / 2u);
        for (u32 i = 0; i < count; ++i) {
            const u16 value = i < available ? u16(0x8001u | (i * 7u)) : 0;
            CHECK_EQ(f.pixels[i], scanout_rgb565(value));
        }
    }
}

TEST(voodoo_relative_buffers_route_lfb_reads_and_writes_after_swap) {
    Gpu g;
    constexpr u32 lfb = 0x400000u;
    g.swap(); // Physical buffer 1 is now the front buffer.
    g.voodoo.write_reg(0x114, 0u); // Read/write front.
    g.voodoo.write32(lfb, 0x07e0f800u);
    g.voodoo.write_reg(0x114, 0x50u); // Read/write back.
    g.voodoo.write16(lfb, 0x001fu);
    g.voodoo.write8(lfb + 2, 0xe0u);
    g.voodoo.write8(lfb + 3, 0x07u);
    CHECK_EQ(g.voodoo.read32(lfb), 0x07e0001fu);

    g.voodoo.write_reg(0x114, 0u);
    CHECK_EQ(g.voodoo.read8(lfb + 1), 0xf8u);
    CHECK_EQ(g.voodoo.read16(lfb + 2), 0x07e0u);
    g.voodoo.tick(4'000'000);
    CHECK_EQ(g.pixel(0, 0), 0x00ff0000u);
    CHECK_EQ(g.pixel(1, 0), 0x0000ff00u);
    g.swap();
    CHECK_EQ(g.pixel(0, 0), 0x000000ffu);
}

TEST(voodoo_video_dimensions) {
    Gpu g;
    g.voodoo.write_reg(0x20c, (240u << 16) | 320u);
    g.swap();
    const VideoFrame f = g.voodoo.frame();
    CHECK(f.valid());
    CHECK_EQ(f.width, 320);
    CHECK_EQ(f.height, 240);
    full_screen(g, 0x0000ff);
    g.swap();
    CHECK_EQ(g.pixel(10, 10), 0x000000ffu);
}

TEST(voodoo_programmed_geometry_covers_last_column_and_line) {
    constexpr u32 dimensions = (480u << 16) | 639u;
    constexpr u32 init1 = 10u << 4;
    constexpr u32 init2 = 150u << 11;
    for (const u32 last : {0x20cu, 0x214u, 0x218u}) {
        Gpu g;
        for (const auto [reg, value] : std::array{
                 std::pair{0x20cu, dimensions}, std::pair{0x214u, init1}, std::pair{0x218u, init2}}) {
            if (reg != last) g.voodoo.write_reg(reg, value);
        }
        g.voodoo.write_reg(last, last == 0x20cu ? dimensions : last == 0x214u ? init1 : init2);
        CHECK_EQ(g.voodoo.read_reg(0x20c), dimensions);
        CHECK_EQ(g.voodoo.read_reg(0x214), init1);
        CHECK_EQ(g.voodoo.read_reg(0x218), init2);
        CHECK_EQ(g.voodoo.frame().width, 640);
        CHECK_EQ(g.voodoo.frame().height, 480);
        CHECK_EQ(g.voodoo.frame().stride, 640);

        g.set_clip(639, 640, 479, 480);
        g.voodoo.write_reg(0x148, 0x00ff00u);
        g.voodoo.write_reg(0x124, 0);
        g.swap();
        CHECK_EQ(g.pixel(639, 479), 0x00ff00u);
        CHECK_EQ(g.pixel(638, 479), 0u);
        CHECK_EQ(g.pixel(639, 478), 0u);

        const auto serial = g.voodoo.frame().serial;
        g.voodoo.write_reg(0x214, init1);
        g.voodoo.write_reg(0x218, init2);
        CHECK_EQ(g.voodoo.frame().serial, serial);
        CHECK_EQ(g.pixel(639, 479), 0x00ff00u);
        CHECK_EQ((g.voodoo.status() >> 10) & 3u, 1u);
    }
}

TEST(voodoo_programmed_geometry_keeps_literal_extents_without_both_matches) {
    Gpu g;
    g.voodoo.write_reg(0x20c, (480u << 16) | 639u);
    g.voodoo.write_reg(0x214, 10u << 4);
    // Aligned fallback spacing happens to match the wide plane.
    CHECK_EQ(g.voodoo.frame().width, 639);
    g.set_clip(0, 640, 0, 480);
    g.voodoo.write_reg(0x218, 151u << 11);
    CHECK_EQ(g.voodoo.frame().width, 639);
    g.voodoo.write_reg(0x214, 9u << 4);
    g.voodoo.write_reg(0x218, 150u << 11);
    CHECK_EQ(g.voodoo.frame().width, 639);
    g.voodoo.write_reg(0x214, 10u << 4);
    g.voodoo.write_reg(0x20c, (480u << 16) | 640u);
    CHECK_EQ(g.voodoo.frame().width, 640);
}

TEST(voodoo_programmed_geometry_drains_old_pitch_and_keeps_explicit_clip) {
    Gpu g;
    g.voodoo.write_reg(0x20c, (32u << 16) | 127u);
    g.voodoo.write_reg(0x214, 2u << 4);
    g.set_clip(0, 127, 1, 2); // Right equals the synthesized narrow default.
    g.fbz(1u << 9);          // RGB writes to the front buffer.
    g.voodoo.write_reg(0x148, 0xff0000u);
    g.voodoo.write_reg(0x124, 0);
    CHECK_EQ(g.voodoo.raster_stats().batches, 0u);

    // Two pages are also the old fallback stride. The pitch alone changes.
    g.voodoo.write_reg(0x218, 2u << 11);
    CHECK_EQ(g.voodoo.frame().width, 128);
    CHECK_EQ(g.voodoo.raster_stats().batches, 1u);
    CHECK_EQ(g.voodoo.read_reg(0x118), 127u);
    CHECK_EQ(g.voodoo.read_reg(0x11c), (1u << 16) | 2u);
    // The queued fill began at row 1 with the old physical pitch.
    CHECK_EQ(g.voodoo.read16(0x400000u + 127u * 2), 0xf800u);
    CHECK_EQ(g.voodoo.read16(0x400000u + 126u * 2), 0u);
}

TEST(voodoo_passthrough_and_init_enable) {
    Bus bus(16u * 1024u * 1024u);
    Voodoo v(bus, 2);
    CHECK(v.passthrough());
    CHECK(!v.output_active());
    CHECK_EQ(v.read32(0x21cu), 1u << 11); // VGA_PASS strap at reset.

    // Memory mapped writes to fbiInit0 require initEnable bit 0.
    v.write32(0x210u, 0);
    CHECK(v.passthrough());
    v.config_write32(0x40, 1);
    v.write32(0x21cu, 1u << 12); // Attempt to clear the strap and set an unstrapped bit.
    CHECK_EQ(v.read32(0x61cu), 1u << 11);
    v.write32(0x210u, 0);
    CHECK(!v.passthrough());
    v.write32(0x128u, 0); // swap
    CHECK(v.output_active());
    CHECK_EQ(v.read32(0x21cu), 1u << 11); // Independent of the live output selection.

    v.write32(0x210u, 1);
    CHECK(v.passthrough());
    CHECK(!v.output_active());
}

TEST(voodoo_nop_clears_counters) {
    Gpu g;
    full_screen(g, 0xffffff);
    CHECK(g.voodoo.read_reg(0x14c) > 0);
    CHECK(g.voodoo.read_reg(0x15c) > 0);
    g.voodoo.write_reg(0x120, 1);
    CHECK_EQ(g.voodoo.read_reg(0x14c), 0u);
    CHECK_EQ(g.voodoo.read_reg(0x15c), 0u);
    CHECK_EQ(g.voodoo.read_reg(0x150), 0u);
    CHECK_EQ(g.voodoo.read_reg(0x154), 0u);
    CHECK_EQ(g.voodoo.read_reg(0x158), 0u);
}

TEST(voodoo_texture_memory_reset_and_rom) {
    Gpu g;
    const auto mem = g.voodoo.texture_memory();
    CHECK(!mem.empty());
    CHECK(std::all_of(mem.begin(), mem.end(), [](u8 b) { return b == 0; }));
    g.voodoo.load_texture_rom(std::vector<u8>{1, 2, 3, 4});
    CHECK_EQ(int(g.voodoo.texture_memory()[0]), 1);
    CHECK_EQ(int(g.voodoo.texture_memory()[3]), 4);
    g.voodoo.reset();
    CHECK_EQ(int(g.voodoo.texture_memory()[2]), 3);
}

TEST(voodoo_retrace_tick) {
    Gpu g;
    g.swap();
    CHECK(((g.voodoo.status() >> 6) & 1u) == 1u);
    g.voodoo.tick(3'900'000);
    CHECK(((g.voodoo.status() >> 6) & 1u) == 0u); // retrace active
    g.voodoo.tick(100'000);
    CHECK(((g.voodoo.status() >> 6) & 1u) == 1u);
    CHECK(g.voodoo.read_reg(0x204) != 0u);
}

TEST(voodoo_fvertex_and_fstart_registers) {
    Gpu g;
    const auto f = [](float v) { return std::bit_cast<u32>(v); };
    g.voodoo.write_reg(0x088, f(10.0f));
    g.voodoo.write_reg(0x08c, f(10.0f));
    g.voodoo.write_reg(0x090, f(100.0f));
    g.voodoo.write_reg(0x094, f(10.0f));
    g.voodoo.write_reg(0x098, f(10.0f));
    g.voodoo.write_reg(0x09c, f(100.0f));
    g.voodoo.write_reg(0x0a0, f(0.0f));   // fstartR
    g.voodoo.write_reg(0x0a4, f(255.0f)); // fstartG
    g.voodoo.write_reg(0x0a8, f(0.0f));   // fstartB
    g.voodoo.write_reg(0x0b0, f(255.0f)); // fstartA
    g.voodoo.write_reg(0x100, 0);         // ftriangleCMD
    g.swap();
    CHECK_EQ(g.pixel(20, 20), 0x0000ff00u);
}

TEST(voodoo_triangle_register_remap) {
    Gpu g;
    g.voodoo.write_reg(0x21c, 1); // fbiInit3: triangle register remapping
    g.bus.map_mmio(0xf0000000u, 16u * 1024u * 1024u, &g.voodoo, "voodoo");

    const u32 alias_drdx = 0x200000u + 0x024u;
    g.bus.write32(0xf0000000u + alias_drdx, Gpu::fixed12(255.0f));
    CHECK_EQ(g.voodoo.read_reg(0x040), Gpu::fixed12(255.0f)); // dRdX
    CHECK_EQ(g.voodoo.read_reg(0x024), 0u);                   // startG untouched

    // Without ad[21] the normal mapping still applies.
    g.bus.write32(0xf0000000u + 0x024u, Gpu::fixed12(128.0f));
    CHECK_EQ(g.voodoo.read_reg(0x024), Gpu::fixed12(128.0f)); // startG
}

TEST(voodoo_mmio_aliased_float_texture_and_depth_starts) {
    Gpu g;
    constexpr u32 base = 0xe6000000u;
    constexpr u32 aliased = base + 0x200000u;
    const auto f = [](float v) { return std::bit_cast<u32>(v); };
    g.voodoo.reset();
    g.voodoo.config_write32(0x10, base);
    g.voodoo.config_write32(0x40, 1);
    g.bus.write32(base + 0x210, 0); // Select SST-1.
    g.bus.write32(base + 0x214, 0);
    g.bus.write32(base + 0x21c, 1);
    g.bus.write32(base + 0x110, 0x4200); // Back buffer, RGB writes.
    g.bus.write32(base + 0x104, (1u << 27) | 1u);
    g.bus.write32(base + 0xb00, (10u << 8) | 1u); // TREX0, RGB565, perspective.
    g.bus.write32(base + 0xb04, 32u << 6); // Select LOD from gradients.
    g.bus.write32(base + 0xb0c, 0x100);
    g.bus.write32(base + 0x8a0200, 0x07e0f800); // LOD 5, T=1, S=0 and 1.
    g.bus.write32(base + 0xaa0200, 0x001f001f); // Absent TREX1.

    g.bus.write32(aliased + 0x088, f(786432.0f + 370.0f));
    g.bus.write32(aliased + 0x08c, f(10.0f));
    g.bus.write32(aliased + 0x090, f(786432.0f + 390.0f));
    g.bus.write32(aliased + 0x094, f(10.0f));
    g.bus.write32(aliased + 0x098, f(786432.0f + 370.0f));
    g.bus.write32(aliased + 0x09c, f(30.0f));
    g.bus.write32(aliased + 0x0c4, f(32767.5f)); // fstartZ.
    CHECK_EQ(g.bus.read32(base + 0x0ac), f(32767.5f));
    CHECK_EQ(g.bus.read32(base + 0x0c4), 0u); // Normal fdGdX untouched.
    g.bus.write32(aliased + 0x0dc, f(48.0f)); // S = 1.5 texels at LOD 5.
    g.bus.write32(aliased + 0x0e0, f(32.0f)); // 32 LOD-0 texels per pixel selects LOD 5.
    g.bus.write32(aliased + 0x0e8, f(48.0f)); // T = 1.5 texels at LOD 5.
    g.bus.write32(aliased + 0x0f4, f(1.0f));
    g.bus.write32(aliased + 0x100, 0);
    g.bus.write32(base + 0x128, 0);
    CHECK(g.voodoo.output_active());
    CHECK_EQ(g.pixel(370, 14), 0x0000ff00u);
}

TEST(voodoo_float_vertex_quantization_and_invalid_vertices) {
    Gpu g;
    const auto f = [](float v) { return std::bit_cast<u32>(v); };
    g.set_color(0xff0000u);
    g.voodoo.write_reg(0x088, f(5.53f)); // Truncates to 5.5.
    g.voodoo.write_reg(0x08c, f(-1.53f)); // Truncates toward zero to -1.5.
    g.voodoo.write_reg(0x090, f(20.0f));
    g.voodoo.write_reg(0x094, f(0.0f));
    g.voodoo.write_reg(0x098, f(5.53f));
    g.voodoo.write_reg(0x09c, f(20.0f));
    g.voodoo.write_reg(0x100, 0);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);
    CHECK_EQ(g.pixel(4, 5), 0u);

    g.fbz(1u << 9); // Target the displayed red triangle.
    g.set_color(0x00ff00u);
    for (float invalid : {std::numeric_limits<float>::infinity(),
                          std::numeric_limits<float>::quiet_NaN()}) {
        g.voodoo.write_reg(0x088, f(invalid));
        g.voodoo.write_reg(0x100, 0);
    }
    g.voodoo.tick(4'000'000);
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);

    // Largest finite magnitudes are multiples of 4096 and wrap to zero.
    g.fbz(0x00004200u);
    constexpr float max = std::numeric_limits<float>::max();
    g.voodoo.write_reg(0x088, f(max));
    g.voodoo.write_reg(0x098, f(-max));
    g.voodoo.write_reg(0x100, 0);
    g.swap();
    CHECK_EQ(g.pixel(0, 5), 0x0000ff00u);
}

TEST(voodoo_texture_mip_level) {
    Gpu g;
    setup_texture(g, 10u << 8);
    g.voodoo.write_reg(0x304, 8u | (8u << 6)); // lodmin = lodmax = 2.0
    g.voodoo.write32(Gpu::texture_load16(32, 32, 2), 0xf800);
    g.set_st(32.75f * 4.0f, 32.75f * 4.0f);
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);
}

TEST(voodoo_texture_bilinear_tracks_layout_texels_and_palette_between_triangles) {
    Gpu g(Voodoo::TextureLodLayout::Extended28);
    constexpr u32 bilinear = 1u << 2;
    constexpr u32 lod4 = 16u | (16u << 6) | (1u << 24);
    setup_texture(g, (10u << 8) | bilinear);
    g.voodoo.write_reg(0x304, lod4);
    g.voodoo.write_reg(0x318, 0x100); // LODs 3–8 start at 0x800.
    g.set_st(16.0f, 16.0f); // Blend the first 2x2 texels of LOD 4.

    const auto memory = g.voodoo.texture_memory();
    const auto fill16 = [&](std::size_t base, std::size_t row_bytes, u16 color) {
        for (const std::size_t row : {base, base + row_bytes}) {
            for (std::size_t s = 0; s < 4; s += 2) {
                memory[row + s] = u8(color);
                memory[row + s + 1] = u8(color >> 8);
            }
        }
    };
    const auto draw = [&] {
        textured_triangle(g);
        g.swap();
        return g.pixel(5, 5);
    };

    fill16(0x800 + 32 * 32 * 2, 16 * 2, 0xf800);
    CHECK_EQ(draw(), 0x00ff0000u);
    g.voodoo.write32(Gpu::texture_load16(0, 0, 4), 0x001f001f);
    g.voodoo.write32(Gpu::texture_load16(0, 1, 4), 0x001f001f);
    CHECK_EQ(draw(), 0x000000ffu);

    g.voodoo.write_reg(0x318, 0x200);
    fill16(0x1000 + 32 * 32 * 2, 16 * 2, 0x07e0);
    CHECK_EQ(draw(), 0x0000ff00u);

    g.voodoo.write_reg(0x304, lod4 | (1u << 21)); // T is twice as wide as S.
    fill16(0x1000 + 16 * 32 * 2, 8 * 2, 0xffff);
    CHECK_EQ(draw(), 0x00ffffffu);

    g.voodoo.write_reg(0x300, (5u << 8) | bilinear); // One byte per palette index.
    constexpr std::size_t indexed = 0x1000 + 16 * 32;
    for (const std::size_t row : {indexed, indexed + 8})
        memory[row] = memory[row + 1] = 4;
    g.voodoo.write_reg(0x334, 0x82ff0000u); // Palette index 4.
    CHECK_EQ(draw(), 0x00ff0000u);
    g.voodoo.write_reg(0x334, 0x8200ff00u);
    CHECK_EQ(draw(), 0x0000ff00u);
}

TEST(voodoo_texture_bilinear_palette_blends_four_taps_and_reads_palette_updates) {
    for (const u32 memory_mb : {3u, 4u}) {
        Gpu g(Voodoo::TextureLodLayout::Sst1, memory_mb);
        setup_texture(g, (5u << 8) | (1u << 2));
        // The second row wraps across the end of texture RAM.
        g.voodoo.write_reg(0x30c, u32((g.voodoo.texture_memory().size() - 8) / 8));
        g.voodoo.write_reg(0x104, (1u << 27) | 5u); // Texture RGB and alpha.
        g.voodoo.write_reg(0x10c, 0xff000005u); // Palette texels remain opaque.
        g.voodoo.write32(0x800000, 0x0504);
        g.voodoo.write32(0x800200, 0x0706);
        g.voodoo.write_reg(0x334, 0x82ff0000u); // Index 4: red.
        g.voodoo.write_reg(0x338, 0x8200ff00u); // Index 5: green.
        g.voodoo.write_reg(0x334, 0x830000ffu); // Index 6: blue.
        g.voodoo.write_reg(0x338, 0x83ffffffu); // Index 7: white.
        g.set_st(0.75f, 1.25f); // Tap weights 3/16, 1/16, 9/16, and 3/16.
        textured_triangle(g);
        g.swap();
        CHECK_EQ(g.pixel(5, 5), 0x006341bdu); // (96, 64, 191) before RGB565 writeback.

        g.voodoo.write_reg(0x338, 0x83000000u); // Change the fourth tap to black.
        textured_triangle(g);
        g.swap();
        CHECK_EQ(g.pixel(5, 5), 0x0031108cu);
    }
}

TEST(voodoo_texture_bilinear_wraps_coordinates_and_texture_memory) {
    constexpr u32 bilinear_565 = (10u << 8) | (1u << 2);
    for (const u32 memory_mb : {3u, 4u}) {
        Gpu g(Voodoo::TextureLodLayout::Sst1, memory_mb);
        setup_texture(g, bilinear_565);
        g.voodoo.write_reg(0x104, (1u << 27) | 5u); // Texture RGB and alpha.
        g.voodoo.write_reg(0x10c, 0xff000005u); // RGB565 texels remain opaque.
        const auto memory = g.voodoo.texture_memory();
        const std::size_t base = memory.size() - 8;
        g.voodoo.write_reg(0x30c, u32(base / 8));

        // The left taps wrap to S=255. The right taps are at S=0, on
        // opposite sides of the TREX memory limit.
        memory[503] = 0xf8; // Red, S=255, row 0.
        memory[base] = 0xe0; // Green, S=0, row 0.
        memory[base + 1] = 0x07;
        memory[1014] = 0x1f; // Blue, S=255, row 1.
        memory[504] = memory[505] = 0xff; // White, S=0, row 1.
        g.set_st(0.25f, 1.25f); // Tap weights 1/16, 3/16, 3/16, and 9/16.
        textured_triangle(g);
        g.swap();
        CHECK_EQ(g.pixel(5, 5), 0x009cbebdu);

        g.voodoo.write_reg(0x300, bilinear_565 | (1u << 6)); // Clamp S.
        textured_triangle(g);
        g.swap();
        CHECK_EQ(g.pixel(5, 5), 0x00bdffbdu);
    }
}

TEST(voodoo_texture_argb1555_bilinear_straddles_last_word_and_blends_alpha) {
    constexpr u32 argb1555 = 11u << 8;
    for (const u32 memory_mb : {3u, 4u}) {
        Gpu g(Voodoo::TextureLodLayout::Sst1, memory_mb, 1);
        setup_texture(g, argb1555);
        g.voodoo.write_reg(0x104, (1u << 27) | 5u); // Texture RGB and alpha.
        g.voodoo.write_reg(0x114, 1u << 6); // Read back buffer.
        const auto memory = g.voodoo.texture_memory();
        g.voodoo.write_reg(0x30c, u32((memory.size() - 8) / 8));
        const auto put = [&](std::size_t addr, u16 value) {
            memory[addr] = u8(value);
            memory[addr + 1] = u8(value >> 8);
        };
        put(memory.size() - 2, 0xfc00u); // S=3, opaque red.
        put(0, 0x03e0u);                // S=4, transparent green.
        put(510, 0x001fu);              // Next row, transparent blue.
        put(512, 0xffffu);              // Opaque white.
        g.set_st(3.75f, 1.125f);
        textured_triangle(g);
        CHECK_EQ(g.voodoo.read16(0x400000u), 0xf800u); // Nearest.

        // Weights 9, 3, 15, 5 over 32 yield RGBA (112, 64, 159, 112).
        g.voodoo.write_reg(0x300, argb1555 | (1u << 2));
        g.voodoo.write_reg(0x10c, (111u << 24) | 5u); // Reject alpha != 111.
        textured_triangle(g);
        CHECK(g.voodoo.read_reg(0x158) > 0u);
        CHECK_EQ(g.voodoo.read16(0x400000u), 0xf800u);
        g.voodoo.write_reg(0x10c, (112u << 24) | 5u);
        textured_triangle(g);
        CHECK_EQ(g.voodoo.read16(0x400000u), 0x7213u);
        g.voodoo.write_reg(0x10c, (1u << 4) | (1u << 8)); // Scale RGB by source alpha.
        textured_triangle(g);
        CHECK_EQ(g.voodoo.read16(0x400000u), 0x30e8u); // RGB (49, 28, 70).
    }
}

#if defined(OLDBOX_VOODOO_NEON) || defined(OLDBOX_VOODOO_SSE2)
TEST(voodoo_texture_simd_matches_scalar_channels) {
    using namespace voodoo_texture_filter;
    const auto reference = [](const std::array<u32, 4>& taps, float fu, float fv) {
        u32 bgra = 0;
        for (unsigned shift : {0u, 8u, 16u, 24u}) {
            bgra |= u32(bilinear_scalar_channel(u8(taps[0] >> shift), u8(taps[1] >> shift),
                                                u8(taps[2] >> shift), u8(taps[3] >> shift),
                                                fu, fv)) << shift;
        }
        return bgra;
    };
    const auto rgb565 = [](u16 v) {
        const u32 r = v >> 11, g = (v >> 5) & 63u, b = v & 31u;
        return (((r << 3) | (r >> 2)) << 16) | (((g << 2) | (g >> 4)) << 8) |
               ((b << 3) | (b >> 2)); // The sampler supplies opaque alpha.
    };
    const auto argb1555 = [](u16 v) {
        const auto channel = [](u32 bits) {
            const u32 c = bits & 31u;
            return (c << 3) | (c >> 2);
        };
        return (v & 0x8000u ? 0xff000000u : 0u) | (channel(v >> 10) << 16) |
               (channel(v >> 5) << 8) | channel(v);
    };
    const auto argb4444 = [](u16 v) {
        const u32 a = v >> 12, r = (v >> 8) & 15u, g = (v >> 4) & 15u, b = v & 15u;
        return (a * 17u << 24) | (r * 17u << 16) | (g * 17u << 8) | (b * 17u);
    };
    const auto check_packed = [&](const std::array<u16, 4>& packed, float fu, float fv) {
        std::array<u32, 4> rgb{}, argb1{}, argb4{};
        std::transform(packed.begin(), packed.end(), rgb.begin(), rgb565);
        std::transform(packed.begin(), packed.end(), argb1.begin(), argb1555);
        std::transform(packed.begin(), packed.end(), argb4.begin(), argb4444);
        CHECK_EQ(bilinear_bgra(expand_rgb565_taps(packed), fu, fv), reference(rgb, fu, fv));
        CHECK_EQ(bilinear_bgra(expand_argb1555_taps(packed), fu, fv), reference(argb1, fu, fv));
        CHECK_EQ(bilinear_bgra(expand_argb4444_taps(packed), fu, fv), reference(argb4, fu, fv));
    };

    // Every packed texel, and every tap position. The corner phases select
    // each decoded tap directly, so errors cannot be hidden by interpolation.
    for (unsigned v = 0; v < 65536; ++v) {
        const std::array<u16, 4> packed{u16(v), u16(v ^ 0xa53c), u16(v ^ 0x1d6e), u16(v ^ 0xffff)};
        check_packed(packed, 0.0f, 0.0f);
        check_packed(packed, 1.0f, 0.0f);
        check_packed(packed, 0.0f, 1.0f);
        check_packed(packed, 1.0f, 1.0f);
    }

    // In particular, adding 0.5f before truncation gives an incorrect
    // result at the float immediately below 0.5f.
    const std::array<u32, 4> half_taps{0, 0x01010101u, 0, 0x01010101u};
    for (float fu : {std::nextafter(0.5f, 0.0f), 0.5f, std::nextafter(0.5f, 1.0f)}) {
        CHECK_EQ(bilinear_bgra(load_bgra_taps(half_taps), fu, 0.5f), reference(half_taps, fu, 0.5f));
        check_packed({0, 0xffff, 0, 0xffff}, fu, 0.25f);
        check_packed({0, 0, 0xffff, 0xffff}, 0.75f, fu);
    }

    // Repeatable fractional phases and independent BGRA channels, including
    // palette entries, with enough combinations to exercise roundoff ties.
    u32 state = 0xc12b79e5u;
    const auto next = [&]() {
        state ^= state << 13;
        state ^= state >> 17;
        state ^= state << 5;
        return state;
    };
    for (unsigned n = 0; n < 65536; ++n) {
        const std::array<u32, 4> palette{next(), next(), next(), next()};
        const std::array<u16, 4> packed{u16(next()), u16(next()), u16(next()), u16(next())};
        const float fu = float(next() & 0x3ffffu) / 262144.0f;
        const float fv = float(next() & 0x3ffffu) / 262144.0f;
        CHECK_EQ(bilinear_bgra(load_bgra_taps(palette), fu, fv), reference(palette, fu, fv));
        check_packed(packed, fu, fv);
    }
}
#endif

TEST(voodoo_texture_bilinear_matches_reference_at_subtexel_rounding_boundaries) {
    const auto sample_red = [](u32 memory_mb, unsigned format) {
        Gpu g(Voodoo::TextureLodLayout::Sst1, memory_mb, 1);
        setup_texture(g, (format << 8) | (1u << 2));
        if (format == 5) {
            g.voodoo.write32(0x800000, 0x0504);
            g.voodoo.write32(0x800200, 0x0706);
            g.voodoo.write_reg(0x334, 0x82260000u);
            g.voodoo.write_reg(0x338, 0x82070000u);
            g.voodoo.write_reg(0x334, 0x83a80000u);
            g.voodoo.write_reg(0x338, 0x83110000u);
            g.set_st(0.5f + 130164.0f / 262144.0f, 0.5f + 62888.0f / 262144.0f);
        } else {
            g.voodoo.write32(Gpu::texture_load16(0, 0), (3u << 27) | (7u << 11));
            g.voodoo.write32(Gpu::texture_load16(0, 1), (5u << 27) | (30u << 11));
            g.set_st(0.5f + 110723.0f / 262144.0f, 0.5f + 135497.0f / 262144.0f);
        }
        textured_triangle(g);
        g.swap();
        return g.pixel(5, 5);
    };

    // These fixed18 phases distinguish fused from split interpolation even
    // after RGB565 writeback. The 3 MiB sampler uses the generic scalar path.
    const u32 p8_reference = sample_red(3, 5);
    CHECK(p8_reference == 0x00210000u || p8_reference == 0x00290000u);
    CHECK_EQ(sample_red(4, 5), p8_reference);
    const u32 rgb565_reference = sample_red(3, 10);
    CHECK(rgb565_reference == 0x00630000u || rgb565_reference == 0x006b0000u);
    CHECK_EQ(sample_red(4, 10), rgb565_reference);
}

TEST(voodoo_texture_bilinear_matches_exact_argb_channels_at_wrapped_borders) {
    constexpr u32 bilinear_argb4444 = (12u << 8) | (1u << 2);
    for (const u32 memory_mb : {3u, 4u}) {
        Gpu g(Voodoo::TextureLodLayout::Sst1, memory_mb, 1);
        setup_texture(g, bilinear_argb4444);
        const auto memory = g.voodoo.texture_memory();
        const std::size_t base = memory.size() - 8;
        g.voodoo.write_reg(0x30c, u32(base / 8));
        const auto put = [&](int s, int t, u16 argb) {
            const std::size_t addr = (base + 2 * std::size_t(t * 256 + s)) % memory.size();
            memory[addr] = u8(argb);
            memory[addr + 1] = u8(argb >> 8);
        };
        put(255, 255, 0x172cu);
        put(0, 255, 0x45b7u);
        put(255, 0, 0x986du);
        put(0, 0, 0xe126u);
        g.set_st(0.0f, 0.0f); // Four equal weights, including exact half ties.

        const auto check_argb = [&](u32 mode, u32 argb) {
            g.voodoo.write_reg(0x300, mode);
            g.voodoo.write_reg(0x104, (1u << 27) | 5u); // Texture RGB and alpha.
            g.voodoo.write_reg(0x10c, (argb & 0xff000000u) | 5u); // Alpha equals reference.
            const u32 pixels_out = g.voodoo.read_reg(0x15c);
            textured_triangle(g);
            CHECK(g.voodoo.read_reg(0x15c) > pixels_out);

            g.fbz(0x00004202u); // Match RGB before RGB565 writeback.
            g.voodoo.write_reg(0x134, argb & 0x00ffffffu);
            const u32 rejected = g.voodoo.read_reg(0x150);
            textured_triangle(g);
            CHECK(g.voodoo.read_reg(0x150) > rejected);
            g.fbz(0x00004200u);
        };
        check_argb(bilinear_argb4444, 0x775959a2u); // Wrap both axes.
        check_argb(bilinear_argb4444 | (1u << 6), 0x99336f6fu); // Clamp S.
        check_argb(bilinear_argb4444 | (1u << 7), 0xc44d44a2u); // Clamp T.
        check_argb(bilinear_argb4444 | (3u << 6), 0xee112266u); // Clamp both.

        constexpr u32 bilinear_argb1555 = (11u << 8) | (1u << 2);
        put(255, 255, 0xfc00u);
        put(0, 255, 0x03e0u);
        put(255, 0, 0x001fu);
        put(0, 0, 0xffffu);
        check_argb(bilinear_argb1555, 0x80808080u);
        check_argb(bilinear_argb1555 | (1u << 6), 0x8080ff80u);
        check_argb(bilinear_argb1555 | (1u << 7), 0x808080ffu);
        check_argb(bilinear_argb1555 | (3u << 6), 0xffffffffu);
    }
}

TEST(voodoo_texture_fixed_fractional_lod_preserves_filtering_and_quantization) {
    Gpu g;
    // Only magnification enables bilinear. Trilinear uses both mip levels
    // when magnification selects bilinear and the quantized LOD is fractional.
    setup_texture(g, (12u << 8) | 1u | (1u << 2) | (1u << 30));
    g.voodoo.write_reg(0x104, (1u << 27) | 5u); // RGB and alpha from TREX.
    constexpr u32 fixed_half_lod = 2u | (2u << 6) | (12u << 12); // LOD 0.5, bias +3.
    g.voodoo.write_reg(0x304, fixed_half_lod);
    g.voodoo.write32(Gpu::texture_load16(0, 1, 0), 0x1f000000u);
    g.voodoo.write32(Gpu::texture_load16(2, 1, 0), 0x000040f0u);
    g.voodoo.write32(Gpu::texture_load16(0, 2, 0), 0x800f0000u);
    g.voodoo.write32(Gpu::texture_load16(2, 2, 0), 0x0000ffffu);
    g.voodoo.write32(Gpu::texture_load16(0, 0, 1), 0x40f01f00u);
    g.voodoo.write32(Gpu::texture_load16(0, 1, 1), 0xffff800fu);

    // W varies across the triangle. At (5,5), W=0.5 and projection
    // gives S=1.75 and T=2.25. The fixed range overrides the biased LOD.
    g.set_st(0.875f, 1.125f, 0.1875f);
    g.voodoo.write_reg(0x05c, Gpu::fixed30(0.0625f));

    g.voodoo.write_reg(0x10c, (129u << 24) | 5u); // Pass only at alpha 129.
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x006b51adu); // Blend of LOD 0 and 1.

    g.voodoo.write_reg(0x304, fixed_half_lod | (1u << 23));
    g.voodoo.write_reg(0x10c, (132u << 24) | 5u); // Pass only at alpha 132.
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x006341bdu); // Quantized to LOD 0.
}

TEST(voodoo_texture_trilinear_samples_both_mip_levels) {
    Gpu g;
    setup_texture(g, (10u << 8) | (1u << 30) | (1u << 2));
    g.voodoo.write_reg(0x304, 30u | (30u << 6)); // LOD 7.5.
    g.voodoo.write32(Gpu::texture_load16(0, 0, 7), 0xf800f800);
    g.voodoo.write32(Gpu::texture_load16(0, 1, 7), 0xf800f800);
    g.voodoo.write32(Gpu::texture_load16(0, 0, 8), 0x001f);
    g.set_st(128.0f, 128.0f);
    textured_triangle(g);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00840084u);
}

TEST(voodoo_texture_sst1_ignores_upper_tlod_bits_on_upload_and_draw) {
    Gpu g;
    constexpr u32 base = 0xe6000000u;
    g.voodoo.config_write32(0x10, base);
    const auto write = [&](u32 address, u32 value) { g.bus.write32(base + address, value); };

    constexpr u32 range = 32u << 6;
    constexpr u32 upper_bits = 0xff000000u;
    write(0xb00, (10u << 8) | 1u); // TREX0 RGB565, perspective correction.
    write(0xb0c, 0x100);
    write(0xb10, 0x200); // Distinct supplemental base to catch an accidental multibase lookup.
    write(0xb04, upper_bits | range);
    write(Gpu::texture_load16(0, 1), 0x07e0f800u); // LOD 0: red, green.
    write(Gpu::texture_load16(0, 0, 1), 0xf800001fu); // LOD 1: blue, red.

    write(0x104, (1u << 27) | 1u);
    g.set_st(1.5f, 1.5f);
    g.set_vertices(0, 0, 20, 0, 0, 20);
    write(0xb04, range); // An ordinary draw checks the preceding upload.
    write(0x080, 0);

    g.set_vertices(32, 0, 52, 0, 32, 20);
    write(0x054, Gpu::fixed18(2.0f)); // Select LOD 1 from the gradient.
    write(0xb04, upper_bits | range);
    write(0x080, 0);
    write(0x128, 0);

    CHECK_EQ(g.pixel(5, 5), 0x0000ff00u);
    CHECK_EQ(g.pixel(32, 5), 0x000000ffu);
}

TEST(voodoo_texture_split_samples_resident_mip_levels) {
    Gpu g;
    constexpr u32 rgb565 = 10u << 8;
    constexpr u32 trilinear_minification = (1u << 30) | (1u << 1);
    constexpr u32 odd_split = (1u << 19) | (1u << 18);
    constexpr u32 range_1_to_3 = 4u | (12u << 6);
    setup_texture(g, rgb565);
    g.voodoo.write_reg(0x304, odd_split | range_1_to_3);

    // Fill the two adjacent rows used by sampling each resident LOD at T=160.
    for (int s = 0; s < 128; s += 2) {
        g.voodoo.write32(Gpu::texture_load16(s, 79, 1), 0xf800f800);
        g.voodoo.write32(Gpu::texture_load16(s, 80, 1), 0xf800f800);
    }
    for (int s = 0; s < 32; s += 2) {
        g.voodoo.write32(Gpu::texture_load16(s, 19, 3), 0x07e007e0);
        g.voodoo.write32(Gpu::texture_load16(s, 20, 3), 0x07e007e0);
    }

    const auto draw = [&](u32 filter, float gradient, u32 lod_range) {
        g.voodoo.write_reg(0x300, rgb565 | filter);
        g.voodoo.write_reg(0x304, odd_split | lod_range);
        g.set_st(0.0f, 160.0f);
        g.voodoo.write_reg(0x054, Gpu::fixed18(gradient));
        textured_triangle(g);
        g.swap();
        return g.pixel(5, 5);
    };

    // LOD 2 is absent. At T=160 its 64-wide map would extend past the
    // packed 32-wide LOD 3. The model picks the coarser mip on this tie.
    CHECK_EQ(draw(0, 4.0f, range_1_to_3), 0x0000ff00u);
    // Lowering lodmax to 2 leaves only the red LOD 1 in range.
    CHECK_EQ(draw(0, 4.0f, 4u | (8u << 6)), 0x00ff0000u);
    // The trilinear route uses a single resident map on this split TREX.
    CHECK_EQ(draw(trilinear_minification, 4.0f, range_1_to_3), 0x0000ff00u);
    CHECK_EQ(draw(trilinear_minification, 3.0f, range_1_to_3), 0x00ff0000u);
}

TEST(voodoo_texture_packed_split_download_and_address_guards) {
    Gpu g;
    constexpr u32 base = 0xe6000000u;
    g.voodoo.config_write32(0x10, base);
    const auto memory = g.voodoo.texture_memory();
    const auto write = [&](u32 address, u32 value) { g.bus.write32(base + address, value); };

    // Section 8, example 3: 8:1, only even levels. Here T is wider,
    // so level 6 is a 1x4 map. The end of level 6 meets the start of level 8.
    write(0x300, (1u << 31) | (3u << 8)); // Sequential 8-bit intensity.
    write(0x304, (3u << 21) | (1u << 19));
    write(0x30c, 0xfbc0);
    write(0x900000, 0x000000a8); // LOD 8 at 0x80024, one byte only.
    write(0x8c0600, 0xdeadbeef); // LOD 6, T=3, S=0, one byte only.
    CHECK_EQ(memory[0x80023], 0xefu);
    CHECK_EQ(memory[0x80024], 0xa8u);
    CHECK_EQ(memory[0x80025], 0u);

    write(0x8c0604, 0xffffffff); // S=4 outside the map.
    write(0x8c0800, 0xffffffff); // T=4 outside the map.
    write(0x8e0000, 0xffffffff); // LOD 7 absent on the even chain.
    write(0x920000, 0xffffffff); // Invalid LOD.
    write(0x8c0601, 0xffffffff); // Unaligned DWORD.
    g.bus.write16(base + 0x8c0600, 0xffff);
    g.bus.write8(base + 0x8c0600, 0xff);
    CHECK_EQ(memory[0x80023], 0xefu);
    CHECK_EQ(memory[0x80024], 0xa8u);
    CHECK_EQ(memory[0x80025], 0u);
}

TEST(voodoo_texture_download_modes_and_multibase_mip_offsets) {
    Gpu g(Voodoo::TextureLodLayout::Extended28);
    constexpr u32 base = 0xe6000000u;
    g.voodoo.config_write32(0x10, base);
    const auto memory = g.voodoo.texture_memory();
    const auto write = [&](u32 address, u32 value) { g.bus.write32(base + address, value); };

    // For an 8-bit map, legacy downloads use even DWORD addresses.
    write(0x300, 3u << 8);
    write(0x304, 1u << 24); // Multi-base.
    write(0x318, 0x100);    // LODs 3–8 start at 0x800.
    write(0x880208, 0x44332211); // LOD 4, T=1, S=4 in legacy mode.
    constexpr u32 texels = 0x800 + 32 * 32 + 16 + 4;
    CHECK_EQ(memory[texels], 0x11u);
    CHECK_EQ(memory[texels + 3], 0x44u);

    write(0x300, (1u << 31) | (3u << 8));
    write(0x880204, 0x88776655); // Sequential mode places the data at the same S=4.
    CHECK_EQ(memory[texels], 0x55u);
    CHECK_EQ(memory[texels + 3], 0x88u);

    // Direct mode ignores texBaseAddr; sequential and direct cannot be combined.
    write(0x304, (1u << 27) | (1u << 26) | (1u << 25));
    write(0x800040, 0x44332211);
    CHECK_EQ(memory[0x40], 0u);
    write(0x300, 3u << 8);
    write(0x800040, 0x44332211);
    CHECK_EQ(memory[0x40], 0x22u);
    CHECK_EQ(memory[0x41], 0x11u);
    CHECK_EQ(memory[0x42], 0x44u);
    CHECK_EQ(memory[0x43], 0x33u);
    write(0xa00040, 0x44332211); // Swizzling also applies above 2 MiB.
    CHECK_EQ(memory[0x200040], 0x22u);
    CHECK_EQ(memory[0x200041], 0x11u);
    CHECK_EQ(memory[0x200042], 0x44u);
    CHECK_EQ(memory[0x200043], 0x33u);
    CHECK_EQ(memory[0x40], 0x22u);
}

TEST(voodoo_texture_direct_write_respects_memory_capacity) {
    Gpu g(Voodoo::TextureLodLayout::Extended28);
    constexpr u32 base = 0xe6000000u;
    g.voodoo.config_write32(0x10, base);
    const auto memory = g.voodoo.texture_memory();
    const auto write = [&](u32 address, u32 value) { g.bus.write32(base + address, value); };

    write(0x300, 10u << 8); // RGB565 with seq_8_downld disabled.
    write(0x304, 1u << 27);
    write(0x800040, 0x88776655);
    write(0xa00040, 0x44332211);
    write(0xbffffc, 0xccbbaa99); // Last DWORD of the installed 4 MiB.
    write(0xc00040, 0xffffffff); // Out of range, must not alias 0x40.
    CHECK_EQ(memory[0x40], 0x55u);
    CHECK_EQ(memory[0x200040], 0x11u);
    CHECK_EQ(memory[0x200043], 0x44u);
    CHECK_EQ(memory[0x3ffffc], 0x99u);
    CHECK_EQ(memory[0x3fffff], 0xccu);

    write(0x304, 0); // Ordinary download, same PCI bits now select absent TREX1.
    write(0xa00040, 0xffffffff);
    CHECK_EQ(memory[0x40], 0x55u);
    CHECK_EQ(memory[0x200040], 0x11u);
}

TEST(voodoo_texture_alpha_test) {
    Gpu g;
    setup_texture(g, 12u << 8); // ARGB4444
    g.voodoo.write_reg(0x104, (1u << 27) | 1u | (1u << 2)); // RGB + A from TREX
    g.voodoo.write_reg(0x10c, 1u | (4u << 1));               // alpha greater than 0
    g.voodoo.write32(Gpu::texture_load16(10, 10), 0x0f00ff00); // opaque, transparent red

    g.set_st(10.75f, 10.75f);
    g.set_vertices(0, 0, 20, 0, 0, 20);
    g.voodoo.write_reg(0x080, 0);
    g.set_st(11.75f, 10.75f);
    g.set_vertices(100, 0, 120, 0, 100, 20);
    g.voodoo.write_reg(0x080, 0);
    CHECK(g.voodoo.read_reg(0x158) > 0);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);
    CHECK_EQ(g.pixel(105, 5), 0x00000000u);
}

TEST(voodoo_lfb_depth_color_format) {
    Gpu g;
    g.voodoo.write_reg(0x114, 0x0000001cu); // format 12, back buffer
    const u32 offset = (4u * 1024u + 4u) * 4u;
    g.voodoo.write32(0x400000u + offset, 0x4321f800u); // Z high, RGB565 low
    g.swap();
    CHECK_EQ(g.pixel(4, 4), 0x00ff0000u);

    g.voodoo.write_reg(0x114, 0x0000009cu); // format 12, read depth buffer
    CHECK_EQ(g.voodoo.read16(0x400000u + (4u * 1024u + 4u) * 2u), 0x4321u);
}

TEST(voodoo_register_writes_through_bus) {
    Gpu g;
    g.bus.map_mmio(0xf0000000u, 16u * 1024u * 1024u, &g.voodoo, "voodoo");
    const u32 base = 0xf0000000u;
    g.bus.write32(base + 0x118u, (0u << 16) | 640u);
    g.bus.write32(base + 0x11cu, (0u << 16) | 480u);
    g.bus.write32(base + 0x110u, 0x00004200u);
    g.bus.write32(base + 0x020u, Gpu::fixed12(255.0f));
    g.bus.write32(base + 0x024u, 0);
    g.bus.write32(base + 0x028u, 0);
    g.bus.write32(base + 0x02cu, 0);
    g.bus.write32(base + 0x030u, Gpu::fixed12(255.0f));
    for (u32 r : {0x040u, 0x044u, 0x048u, 0x050u, 0x060u, 0x064u, 0x068u, 0x070u,
                  0x04cu, 0x06cu, 0x054u, 0x058u, 0x05cu, 0x074u, 0x078u, 0x07cu})
        g.bus.write32(base + r, 0);
    g.bus.write32(base + 0x008u, 0);
    g.bus.write32(base + 0x00cu, 0);
    g.bus.write32(base + 0x010u, 320u); // (20, 0)
    g.bus.write32(base + 0x014u, 0);
    g.bus.write32(base + 0x018u, 0);    // (0, 20)
    g.bus.write32(base + 0x01cu, 320u);
    g.bus.write32(base + 0x080u, 0);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), 0x00ff0000u);
}

namespace {

void check_same_frame(const Voodoo& reference, const Voodoo& parallel) {
    const auto a = reference.frame(), b = parallel.frame();
    CHECK_EQ(a.width, b.width);
    CHECK_EQ(a.height, b.height);
    CHECK_EQ(a.stride, b.stride);
    CHECK_EQ(a.serial, b.serial);
    if (a.width == b.width && a.height == b.height && a.stride == b.stride)
        CHECK(std::equal(a.pixels, a.pixels + a.stride * a.height, b.pixels));
}

void check_same_counters(const Voodoo& reference, const Voodoo& parallel) {
    CHECK_EQ(reference.triangles(), parallel.triangles());
    for (u32 reg = 0x14c; reg <= 0x15c; reg += 4)
        CHECK_EQ(reference.read_reg(reg), parallel.read_reg(reg));
}

// TREX supplies both other inputs. Each local multiplier selects its own
// iterated channel, with the plus-one direction in both CCU and ACU.
constexpr u32 texture_times_iterated = (1u << 27) | 1u | (1u << 2) |
    (1u << 10) | (1u << 13) | (1u << 19) | (1u << 22);

} // namespace

TEST(voodoo_texture_times_iterated_channel_products) {
    Gpu g(Voodoo::TextureLodLayout::Sst1, 4, 1);
    setup_texture(g, 13u << 8); // AI88 gives full eight-bit texture inputs.
    g.set_st(0.5f, 0.5f);
    g.voodoo.write_reg(0x104, texture_times_iterated);
    g.voodoo.write_reg(0x114, 1u << 6); // Read back RGB565.
    constexpr u32 levels[] = {0, 1, 17, 68, 127, 128, 254, 255};
    u32 accepted = 0;
    for (u32 tex : levels) {
        g.voodoo.write32(Gpu::texture_load16(0, 0), tex * 0x01010101u);
        const auto product = [tex](u32 local) { return tex * (local + 1) / 256; };
        for (u32 local : levels) {
            const u32 r = local, green = 255 - local, b = local ^ 0x80u;
            // Test alpha for exact equality before the colour loses low bits.
            g.voodoo.write_reg(0x10c, 1u | (2u << 1) | (product(local) << 24));
            g.triangle(0, 0, 1, 0, 0, 1, (r << 16) | (green << 8) | b, u8(local));
            ++accepted;
            CHECK_EQ(g.voodoo.read_reg(0x15c), accepted);
            const u32 expected = ((product(r) >> 3) << 11) |
                                 ((product(green) >> 2) << 5) | (product(b) >> 3);
            CHECK_EQ(g.voodoo.read16(0x400000u), expected);
        }
    }
    CHECK_EQ(g.voodoo.read_reg(0x158), 0u);
}

TEST(voodoo_texture_times_iterated_selector_changes) {
    Gpu g(Voodoo::TextureLodLayout::Sst1, 4, 1);
    setup_texture(g, 12u << 8);
    g.voodoo.write32(Gpu::texture_load16(0, 0), 0xbb6fbb6fu);
    g.set_st(0.5f, 0.5f);
    g.set_color(0xabc54e, 159);
    g.set_z(768);
    g.voodoo.write_reg(0x148, 0xdfc71584u);
    g.voodoo.write_reg(0x10c, (1u << 4) | (1u << 8)); // Scale RGB by source alpha.
    g.voodoo.write_reg(0x114, 1u << 6);
    const auto draw = [&](u32 cp) {
        g.voodoo.write_reg(0x104, cp);
        textured_triangle(g);
        return g.voodoo.read16(0x400000u);
    };
    // Flip every source and control bit separately. Force a second,
    // equivalent draw through the general path using the other combiner.
    for (unsigned bit = 0; bit < 26; ++bit) {
        const u32 cp = texture_times_iterated ^ (1u << bit);
        // For ACU changes, supply the same RGB from color0. Otherwise use
        // the equivalent ACU local-alpha selector while keeping color0 distinct.
        g.voodoo.write_reg(0x144, bit >= 17 ? 0x19abc54eu : 0x19169367u);
        const u32 reference = cp | (bit >= 17 ? 1u << 4 : 2u << 19);
        const u16 expected = draw(reference);
        CHECK_EQ(draw(cp), expected);
    }
    const u16 untextured = draw(texture_times_iterated & ~(1u << 27));
    g.voodoo.write_reg(0x21c, 1u << 6); // fbiInit3 disables TREX.
    CHECK_EQ(draw(texture_times_iterated), untextured);
}

TEST(voodoo_texture_times_iterated_rejection_and_depth) {
    Gpu g;
    g.clear_depth(50);
    setup_texture(g, 12u << 8); // ARGB4444, same RGB, texture alpha 68 and 17.
    g.voodoo.write32(Gpu::texture_load16(0, 0), 0x1c8d4c8du);
    g.voodoo.write_reg(0x104, texture_times_iterated);
    g.voodoo.write_reg(0x134, 0xcc88ddu);
    constexpr u32 depth_less = 0x4630u;
    constexpr u32 mask = 1u << 13;
    constexpr u32 positive = 1u | (4u << 1);
    const auto draw = [&](u32 fbz, u32 am, int z, u32 counter, u16 depth, u16 color) {
        g.voodoo.write_reg(0x120, 1u);
        g.voodoo.write_reg(0x10c, am);
        g.fbz(fbz);
        g.set_z(float(z));
        textured_triangle(g);
        const u32 in = g.voodoo.read_reg(0x14c);
        CHECK(in > 0);
        for (u32 reg = 0x150; reg <= 0x15c; reg += 4)
            CHECK_EQ(g.voodoo.read_reg(reg), reg == counter ? in : 0u);
        g.voodoo.write_reg(0x114, 2u << 6);
        CHECK_EQ(g.voodoo.read16(0x400000u), depth);
        g.voodoo.write_reg(0x114, 1u << 6);
        CHECK_EQ(g.voodoo.read16(0x400000u), color);
    };
    g.set_st(0.5f, 0.5f);
    g.set_color(0x807f40, 3); // Even raw alpha, combined alpha 1.
    draw(depth_less | mask | (1u << 1), positive, 60, 0x150, 50, 0); // Chroma first.
    draw(depth_less | mask, positive, 60, 0x158, 50, 0); // Mask before Z.
    draw(depth_less | mask, positive, 10, 0x158, 50, 0); // No early Z write.
    draw(depth_less, positive, 60, 0x154, 50, 0); // Only depth rejects.
    draw(depth_less & ~(1u << 9), positive, 40, 0x15c, 40, 0); // Depth only.

    g.set_st(1.5f, 0.5f);
    g.set_color(0x807f40, 8); // Odd raw alpha passes the mask, combined alpha 0.
    draw(depth_less | mask, positive, 60, 0x158, 40, 0);
    draw(depth_less | mask, positive, 10, 0x158, 40, 0);
    draw(depth_less | mask, 0, 10, 0x15c, 10, 0x6227); // RGB = (102, 68, 56).
}

TEST(voodoo_texture_times_iterated_matches_general_pipeline) {
    Gpu reference(Voodoo::TextureLodLayout::Sst1, 4, 1);
    Gpu serial(Voodoo::TextureLodLayout::Sst1, 4, 1);
    Gpu parallel(Voodoo::TextureLodLayout::Sst1, 4, 4);
    for (Gpu* g : {&reference, &serial, &parallel}) {
        g->clear_depth();
        g->set_clip(0, 96, 0, 24);
        g->fbz(0x4200u);
        g->voodoo.write_reg(0x148, 0x658bd5u);
        g->voodoo.write_reg(0x124, 0);
        setup_texture(*g, (12u << 8) | 1u);
        g->voodoo.write32(Gpu::texture_load16(0, 0), 0xbd63bd63u);
        g->set_st(0.25f, 0.25f, 0.5f);
        g->voodoo.write_reg(0x12c, 0x368fc2u);
        g->voodoo.write_reg(0x120, 1u); // Exclude the background fill.
        // ACU factor 3 selects local alpha explicitly, equivalent to factor
        // 1 on the alpha channel but handled by the general combiner.
        const u32 cp = texture_times_iterated | (g == &reference ? 2u << 19 : 0u);
        for (unsigned tile = 0; tile < 4; ++tile) {
            const float x = float(tile * 24);
            g->set_vertices(x, 0, x + 24, 0, x, 24);
            g->set_color(0x20d2ff, 64);
            g->voodoo.write_reg(0x040, Gpu::fixed12(13.5f));
            g->voodoo.write_reg(0x064, Gpu::fixed12(-12.5f));
            g->voodoo.write_reg(0x048, Gpu::fixed12(-9.0f));
            g->voodoo.write_reg(0x050, Gpu::fixed12(16.5f));
            g->voodoo.write_reg(0x070, Gpu::fixed12(-12.0f));
            g->voodoo.write_reg(0x104, cp | ((tile & 1) << 26));
            g->voodoo.write_reg(0x108, tile ? 9u : 0u); // Fog from iterated alpha.
            // Source alpha with either inverse alpha or pre-fog colour.
            const u32 dst = tile < 2 ? 5u : 15u;
            g->voodoo.write_reg(0x10c, (50u << 24) | (dst << 12) | (1u << 8) |
                                      (1u << 4) | (4u << 1) | 1u);
            g->fbz(0x4730u | ((tile & 1) << 11)); // Both dither matrices.
            for (int z : {100, 200}) {
                g->set_z(float(z));
                g->voodoo.write_reg(0x080, 0);
            }
        }
        CHECK(g->voodoo.read_reg(0x154) > 0);
        CHECK(g->voodoo.read_reg(0x158) > 0);
        CHECK(g->voodoo.read_reg(0x15c) > 0);
        const u32 prior_in = g->voodoo.read_reg(0x14c);
        g->voodoo.write_reg(0x0a0, std::bit_cast<u32>(std::numeric_limits<float>::quiet_NaN()));
        g->voodoo.write_reg(0x100, 0);
        CHECK_EQ(g->voodoo.read_reg(0x14c), prior_in);
        g->voodoo.write_reg(0x114, 2u << 6);
        g->swap();
    }
    for (Gpu* g : {&serial, &parallel}) {
        check_same_frame(reference.voodoo, g->voodoo);
        check_same_counters(reference.voodoo, g->voodoo);
        for (u32 y = 0; y < 24; ++y) {
            for (u32 x = 0; x < 96; ++x) {
                const u32 address = 0x400000u + 2u * (640u * y + x);
                CHECK_EQ(reference.voodoo.read16(address), g->voodoo.read16(address));
            }
        }
    }
    CHECK(parallel.voodoo.raster_stats().worker_pixels > 0);
}

TEST(voodoo_direct_texture_matches_generic_pipeline) {
    Gpu reference(Voodoo::TextureLodLayout::Sst1, 4, 1);
    Gpu direct(Voodoo::TextureLodLayout::Sst1, 4, 1);
    Gpu parallel(Voodoo::TextureLodLayout::Sst1, 4, 4);
    constexpr u32 depth_rgb = (1u << 14) | (1u << 10) | (1u << 9) | (1u << 4);
    constexpr u32 less = 1u << 5;
    constexpr u32 lfb = 0x400000u;
    for (Gpu* g : {&reference, &direct, &parallel}) {
        g->clear_depth();
        g->set_clip(0, 100, 0, 100);
        g->fbz(0x4200u);
        g->voodoo.write_reg(0x148, 0x00658bd5u);
        g->voodoo.write_reg(0x124, 0);
        setup_texture(*g, (12u << 8) | (1u << 2) | 1u);
        g->voodoo.write32(Gpu::texture_load16(0, 0), 0x492eu);
        g->set_st(0.25f, 0.25f, 0.5f);
        // CCU passes texture RGB through. ACU has independent, nontrivial
        // control bits and selects texture alpha.
        g->voodoo.write_reg(0x104, (1u << 27) | (1u << 26) | (1u << 25) | (1u << 7) | 5u);
        // Constant fog with zero fogColor is an identity operation that
        // still executes the general pipeline, including alpha computation.
        g->voodoo.write_reg(0x12c, 0);
        g->voodoo.write_reg(0x108, g == &reference ? 0x21u : 0u);

        const auto draw = [&](int x, int y, u32 z) {
            g->triangle(float(x), float(y), float(x + 12), float(y),
                        float(x), float(y + 12), 0x7139c5, 79, z);
        };
        // Every RGB blend selector independent of alpha, plus the disabled
        // blender. Texture and destination channels are unequal and nonzero.
        constexpr unsigned factors[] = {0, 2, 4, 6};
        unsigned tile = 0;
        for (unsigned sf : factors) {
            for (unsigned df : factors) {
                const int x = int(tile % 4) * 16;
                const int y = int(tile / 4) * 16;
                g->voodoo.write_reg(0x10c, (1u << 4) | (sf << 8) | (df << 12));
                g->fbz(depth_rgb | less | ((tile & 1) ? (1u << 8) : (1u << 11) | (1u << 8)));
                draw(x, y, 100); // Pass depth; blend over the fill color.
                draw(x, y, 200); // Same pixels fail depth.
                ++tile;
            }
        }
        g->voodoo.write_reg(0x10c, 0);
        g->fbz(depth_rgb | less);
        draw(64, 0, 77);

        // Z and W comparisons, biased stored Z, and a constant comparison
        // operand distinct from the value stored in the depth buffer.
        g->voodoo.write_reg(0x130, 13u);
        g->fbz(depth_rgb | less | (1u << 3) | (1u << 16));
        draw(64, 16, 10);
        draw(64, 16, 20); // Same W: must fail less-than after bias.
        g->voodoo.write_reg(0x130, 41u);
        g->fbz(depth_rgb | less | (1u << 16) | (1u << 20));
        draw(64, 32, 99);
        g->voodoo.write_reg(0x130, 141u);
        draw(64, 32, 11); // Constant compare fails against saved 140.

        // RGB mask and both stipple modes remain part of the pixel pipeline.
        g->fbz((depth_rgb & ~(1u << 9)) | less | (1u << 2) | (1u << 12));
        g->voodoo.write_reg(0x140, 0xa55a3cc3u);
        draw(64, 48, 91);
        g->fbz(depth_rgb | less | (1u << 2));
        g->voodoo.write_reg(0x140, 0xa7c39015u);
        draw(80, 0, 58);

        // All interpolants still participate in the finite check, including
        // RGBA when RGB passes directly through from TREX.
        const u32 prior_in = g->voodoo.read_reg(0x14c);
        const u32 prior_stipple = g->voodoo.read_reg(0x140);
        for (u32 reg = 0x0a0u; reg <= 0x0bcu; reg += 4) {
            g->set_vertices(80, 16, 92, 16, 80, 28);
            g->set_color(0x7139c5, 79);
            g->set_st(0.25f, 0.25f, 0.5f);
            g->set_z(1);
            g->voodoo.write_reg(reg, std::bit_cast<u32>(std::numeric_limits<float>::quiet_NaN()));
            g->voodoo.write_reg(0x100, 0);
        }
        CHECK_EQ(g->voodoo.read_reg(0x14c), prior_in);
        CHECK_EQ(g->voodoo.read_reg(0x140), prior_stipple);
        g->set_st(0.25f, 0.25f, 0.5f);
        g->fbz(depth_rgb | less);
        // A finite input gradient can also overflow during interpolation.
        g->set_vertices(80, 32, 92, 32, 80, 44);
        g->set_color(0x7139c5, 79);
        g->set_z(15);
        g->voodoo.write_reg(0x0c0, std::bit_cast<u32>(std::numeric_limits<float>::max()));
        g->voodoo.write_reg(0x100, 0);

        CHECK(g->voodoo.read_reg(0x154) > 0);
        CHECK(g->voodoo.read_reg(0x15c) > 0);
        CHECK_EQ(g->voodoo.read_reg(0x150), 0u);
        CHECK_EQ(g->voodoo.read_reg(0x158), 0u);
        g->voodoo.write_reg(0x114, 2u << 6); // LFB depth read.
        const auto depth = [&](int x, int y) { return g->voodoo.read16(lfb + 2u * (1024u * y + x)); };
        CHECK_EQ(depth(65, 1), 77u);
        CHECK_EQ(depth(65, 17), 32781u);
        CHECK_EQ(depth(65, 33), 140u);
        CHECK_EQ(depth(85, 20), 65535u);
        CHECK_EQ(depth(85, 35), 65535u); // Overflowed interpolant.
        g->swap();
    }
    for (Gpu* g : {&direct, &parallel}) {
        check_same_frame(reference.voodoo, g->voodoo);
        check_same_counters(reference.voodoo, g->voodoo);
        CHECK_EQ(reference.voodoo.read_reg(0x140), g->voodoo.read_reg(0x140));
        for (unsigned y = 0; y < 64; ++y) {
            for (unsigned x = 0; x < 96; ++x) {
                const u32 address = lfb + 2u * (1024u * y + x);
                CHECK_EQ(reference.voodoo.read16(address), g->voodoo.read16(address));
            }
        }
    }
    CHECK(parallel.voodoo.raster_stats().worker_pixels > 0);

    // Small programmed stride aliases the physical planes across rows.
    // Modulation must observe the same color and depth writes in guest order.
    for (Gpu* g : {&reference, &direct, &parallel}) {
        g->voodoo.write_reg(0x218, 1u << 11);
        g->voodoo.write_reg(0x10c, (1u << 4) | (2u << 12));
        g->fbz(depth_rgb | (7u << 5));
        g->triangle(0, 0, 50, 0, 0, 50, 0x111111, 0, 0x6a5);
        g->swap();
    }
    for (Gpu* g : {&direct, &parallel}) {
        check_same_frame(reference.voodoo, g->voodoo);
        check_same_counters(reference.voodoo, g->voodoo);
        for (unsigned y = 0; y < 55; ++y) {
            for (unsigned x = 0; x < 55; ++x) {
                const u32 address = lfb + 2u * (1024u * y + x);
                CHECK_EQ(reference.voodoo.read16(address), g->voodoo.read16(address));
            }
        }
    }
    CHECK(parallel.voodoo.raster_stats().serial_fallbacks > 0);
}

TEST(voodoo_direct_texture_keeps_rejection_priority_and_alpha_consumers) {
    Gpu g(Voodoo::TextureLodLayout::Sst1, 4, 1);
    g.clear_depth(5);
    setup_texture(g, 12u << 8);
    constexpr u32 tex_path = (1u << 27) | 5u;
    g.voodoo.write_reg(0x104, tex_path);
    g.voodoo.write32(0x800000u, 0x0f000f00u); // Red, alpha zero.
    g.set_st(0.5f, 0.5f);
    g.set_z(100);
    g.voodoo.write_reg(0x134, 0xff0000u);
    g.voodoo.write_reg(0x10c, 1u | (4u << 1)); // Alpha greater than zero.
    constexpr u32 depth_less = 0x4630u;
    const auto reject = [&](u32 fbz, u32 counter) {
        g.voodoo.write_reg(0x120, 1u); // Reset the hardware pixel counters.
        g.fbz(fbz);
        textured_triangle(g);
        const u32 in = g.voodoo.read_reg(0x14c);
        CHECK(in > 0);
        for (u32 reg = 0x150; reg <= 0x15c; reg += 4)
            CHECK_EQ(g.voodoo.read_reg(reg), reg == counter ? in : 0u);
    };
    reject(depth_less | (1u << 1) | (1u << 13), 0x150); // Chroma before alpha and Z.
    reject(depth_less | (1u << 13), 0x158); // Alpha mask before Z.
    reject(depth_less, 0x158); // Alpha test before Z.
    g.voodoo.write_reg(0x10c, 0);
    reject(depth_less | (1u << 13), 0x158); // Mask independently of the alpha test.
    reject(depth_less, 0x154); // Both disabled: depth fails instead.

    g.fbz(0x4200u);
    g.voodoo.write_reg(0x148, 0x000000ffu);
    g.voodoo.write_reg(0x124, 0); // Blue back buffer.
    g.voodoo.write32(0x800000u, 0x4f004f00u); // Red, alpha 68.
    g.voodoo.write_reg(0x10c, (1u << 4) | (1u << 8) | (5u << 12));
    textured_triangle(g); // Source alpha and one minus source alpha.
    g.voodoo.write_reg(0x10c, 0);
    g.voodoo.write_reg(0x104, tex_path | (1u << 8)); // CCU zero_other.
    g.set_vertices(20, 0, 40, 0, 20, 20);
    g.voodoo.write_reg(0x080, 0);
    g.voodoo.write_reg(0x104, tex_path);
    g.voodoo.write_reg(0x108, 0x21u);
    g.voodoo.write_reg(0x12c, 0x0000ff00u); // Add green in constant fog mode.
    g.set_vertices(40, 0, 60, 0, 40, 20);
    g.voodoo.write_reg(0x080, 0);
    g.voodoo.write_reg(0x108, 0);
    g.voodoo.write_reg(0x104, tex_path & ~(1u << 27)); // Texture lookup disabled.
    g.set_vertices(60, 0, 80, 0, 60, 20);
    g.voodoo.write_reg(0x080, 0);
    g.swap();
    CHECK_EQ(g.pixel(5, 5), scanout_rgb565(0x4017u) & 0xffffffu);
    CHECK_EQ(g.pixel(25, 5), 0u);
    CHECK_EQ(g.pixel(45, 5), 0xffff00u);
    CHECK_EQ(g.pixel(65, 5), 0xffffffu);
}

TEST(voodoo_parallel_preserves_draw_upload_and_lfb_order) {
    Gpu reference(Voodoo::TextureLodLayout::Sst1, 2, 1);
    Gpu parallel(Voodoo::TextureLodLayout::Sst1, 2);
    constexpr u32 texture = 0x800000u;
    constexpr u32 lfb = 0x400000u;
    for (Gpu* g : {&reference, &parallel}) {
        g->clear_depth();
        g->fbz(0x4630u); // RGB/Z writes, back buffer, depth less.
        g->voodoo.write_reg(0x114, 1u << 6); // Read the back buffer.
        setup_texture(*g, 10u << 8);
        g->set_st(0.5f, 0.5f);
        g->voodoo.write32(texture, 0xf800f800u);
        g->triangle(0, 0, 100, 0, 0, 100, 0xffffff, 255, 200);
        g->voodoo.write32(texture, 0x001f001fu); // Reuse the exact same texels.
        g->triangle(0, 0, 40, 0, 0, 40, 0xffffff, 255, 100);
        CHECK_EQ(g->voodoo.read32(texture), 0x001f001fu);
        CHECK_EQ(g->voodoo.read32(lfb + 2 * (5 * 1024 + 5)), 0x001f001fu);
        CHECK_EQ(g->voodoo.read16(lfb + 2 * (5 * 1024 + 60)), 0xf800u);
        g->voodoo.write_reg(0x114, (1u << 6) | (1u << 4)); // LFB writes to back.
        g->voodoo.write16(lfb + 2 * (5 * 1024 + 5), 0x07e0u);

        setup_texture(*g, 5u << 8);
        g->voodoo.write32(texture, 0);
        g->voodoo.write_reg(0x334, 0x80ffffffu); // Palette entry 0.
        g->triangle(128, 0, 200, 0, 128, 64, 0xffffff, 255, 160);
        g->voodoo.write_reg(0x334, 0x80ff00ffu);
        g->triangle(128, 0, 160, 0, 128, 64, 0xffffff, 255, 150);
        g->swap();
        CHECK_EQ(g->pixel(5, 5), 0x00ff00u);
        CHECK_EQ(g->pixel(130, 8), 0xff00ffu);
        CHECK_EQ(g->pixel(180, 8), 0xffffffu);
    }

    check_same_frame(reference.voodoo, parallel.voodoo);
    check_same_counters(reference.voodoo, parallel.voodoo);
    CHECK_EQ(reference.voodoo.raster_stats().batches, 0u);
    CHECK_EQ(parallel.voodoo.raster_stats().threads, 4u); // Direct constructor default.
    CHECK(parallel.voodoo.raster_stats().worker_pixels > 0);
}

static void check_bounded_batches_and_fallbacks(unsigned threads) {
    Gpu reference(Voodoo::TextureLodLayout::Sst1, 2, 1);
    Gpu parallel(Voodoo::TextureLodLayout::Sst1, 2, threads);
    for (Gpu* g : {&reference, &parallel}) {
        // Overlapping triangles and uploads exceed a single command batch.
        setup_texture(*g, 10u << 8);
        g->set_st(0.5f, 0.5f);
        for (unsigned n = 0; n < 1100; ++n) {
            g->voodoo.write32(0x800000u, n * 0x10001u);
            const int x = int(n % 67);
            g->triangle(float(x), 0, float(x + 7), 0, float(x), 12, 0);
        }
        g->swap();
    }
    check_same_frame(reference.voodoo, parallel.voodoo);
    check_same_counters(reference.voodoo, parallel.voodoo);
    const auto stats = parallel.voodoo.raster_stats();
    CHECK_EQ(stats.threads, threads);
    CHECK(stats.batches > 1);
    CHECK(stats.batches < 20); // No per-triangle or per-upload wakes.
    CHECK(stats.worker_pixels > 0);

    for (Gpu* g : {&reference, &parallel}) {
        g->voodoo.write_reg(0x120, 1u);
        g->voodoo.write_reg(0x104, 0);
        g->triangle(0, 0, 70, 0, 0, 70, 0x884400);
        g->voodoo.write_reg(0x218, 1u << 11); // Physical planes intersect.
        g->fbz(0x47f4u); // Also enable rotating stipple and depth writes.
        g->voodoo.write_reg(0x140, 0x2afed6dbu);
        g->triangle(0, 0, 29, 0, 0, 31, 0x66ff99, 255, 128);
        CHECK(g->voodoo.read_reg(0x140) != 0x2afed6dbu);
        g->fbz(0x47f0u); // Aliasing alone still needs serial raster order.
        g->triangle(0, 0, 60, 0, 0, 64, 0x991122, 255, 32);
        g->voodoo.write_reg(0x218, 0);
        g->fbz(0x4200u);
        g->triangle(18, 14, 65, 20, 14, 53, 0x442266);
        g->voodoo.tick(4'000'000);
        g->swap();
    }
    check_same_frame(reference.voodoo, parallel.voodoo);
    check_same_counters(reference.voodoo, parallel.voodoo);
    CHECK_EQ(reference.voodoo.read_reg(0x140), parallel.voodoo.read_reg(0x140));
    CHECK_EQ(parallel.voodoo.raster_stats().serial_fallbacks, 2u);
    CHECK(parallel.voodoo.raster_stats().worker_pixels > stats.worker_pixels);

    for (Gpu* g : {&reference, &parallel}) {
        g->triangle(0, 0, 60, 0, 0, 64, 0xff00ff);
        g->reset_state();
        g->swap();
        CHECK_EQ(g->pixel(6, 8), 0u);
        CHECK_EQ(g->voodoo.raster_stats().worker_pixels, 0u);
    }
    check_same_frame(reference.voodoo, parallel.voodoo);
    check_same_counters(reference.voodoo, parallel.voodoo);
}

TEST(voodoo_parallel_bounded_batches_and_order_sensitive_fallbacks) {
    for (unsigned threads = 4; threads <= 8; ++threads)
        check_bounded_batches_and_fallbacks(threads);
}

static void check_async_batches_and_row_order(unsigned threads) {
    Gpu reference(Voodoo::TextureLodLayout::Sst1, 2, 1);
    Gpu parallel(Voodoo::TextureLodLayout::Sst1, 2, threads);
    constexpr u32 texture = 0x800000u;
    constexpr u32 lfb = 0x400000u;
    for (Gpu* g : {&reference, &parallel}) {
        setup_texture(*g, 10u << 8);
        g->set_st(0.5f, 0.5f);
        g->voodoo.write_reg(0x114, 1u << 6); // Read back buffer.
        g->voodoo.write32(texture, 0xf800f800u);
        for (unsigned n = 0; n < 128; ++n)
            g->triangle(0, 0, 32, 0, 0, 32, 0xffffff);

        // The pending vector is empty after handoff, but the workers still
        // own their texture copies. The upload must follow the red batch.
        g->voodoo.write32(texture, 0x001f001fu);
        CHECK_EQ(g->voodoo.read32(texture), 0x001f001fu);
        for (unsigned n = 0; n < 127; ++n)
            g->triangle(64, 0, 96, 0, 64, 32, 0xffffff);
    }
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 1u);
    // Both complete batches must be counted, including lane zero's pixels.
    check_same_counters(reference.voodoo, parallel.voodoo);
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 2u);
    CHECK_EQ(parallel.voodoo.raster_stats().worker_pixels, u64(reference.voodoo.read_reg(0x14c)));
    for (Gpu* g : {&reference, &parallel}) {
        CHECK_EQ(g->voodoo.read16(lfb + 2 * (4 * 1024 + 4)), 0xf800u);
        CHECK_EQ(g->voodoo.read16(lfb + 2 * (4 * 1024 + 68)), 0x001fu);

        g->voodoo.write32(texture, 0x07e007e0u);
        for (unsigned n = 0; n < 128; ++n)
            g->triangle(128, 0, 160, 0, 128, 32, 0xffffff);
        // The LFB read is itself the first barrier for this active batch.
        CHECK_EQ(g->voodoo.read16(lfb + 2 * (4 * 1024 + 132)), 0x07e0u);
        g->voodoo.write_reg(0x114, (1u << 6) | (1u << 4)); // Read/write back.
        g->voodoo.write16(lfb + 2 * (4 * 1024 + 132), 0xf800u);
        g->swap();
        CHECK_EQ(g->pixel(132, 4), 0xff0000u);
    }
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 3u);
    CHECK_EQ(parallel.voodoo.raster_stats().threads, threads);
    check_same_counters(reference.voodoo, parallel.voodoo);
    check_same_frame(reference.voodoo, parallel.voodoo);

    // Reuse the same physical rows in opposite directions within one batch.
    for (Gpu* g : {&reference, &parallel}) {
        g->voodoo.write_reg(0x21c, 39u << 22);
        g->triangle(0, 0, 64, 0, 0, 64, 0xffffff);
        g->fbz((1u << 17) | 0x4200u);
        g->set_clip(0, 48, 3, 37);
        g->voodoo.write_reg(0x148, 0xff0000u);
        g->voodoo.write_reg(0x124, 0);
        g->voodoo.write32(texture, 0x001f001fu);
        g->triangle(0, 0, 32, 0, 0, 32, 0xffffff);
        g->swap();
        CHECK_EQ(g->pixel(4, 4), 0xff0000u);
        CHECK_EQ(g->pixel(4, 30), 0x0000ffu);
        CHECK_EQ(g->pixel(4, 1), 0x00ff00u);
    }
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 4u);
    CHECK_EQ(parallel.voodoo.raster_stats().serial_fallbacks, 0u);
    check_same_frame(reference.voodoo, parallel.voodoo);
    check_same_counters(reference.voodoo, parallel.voodoo);
}

TEST(voodoo_async_batches_order_uploads_and_drain_active_work) {
    for (unsigned threads = 2; threads <= 8; ++threads)
        check_async_batches_and_row_order(threads);
}

TEST(voodoo_refresh_keeps_independent_batches_until_counter_read_or_swap) {
    Gpu reference(Voodoo::TextureLodLayout::Sst1, 2, 1);
    Gpu parallel(Voodoo::TextureLodLayout::Sst1, 2);
    for (Gpu* g : {&reference, &parallel}) {
        auto& v = g->voodoo;
        g->swap(); // Physical buffer 1 is displayed.
        const auto revision = v.scanout_revision();
        g->triangle(0, 0, 16, 0, 0, 16, 0xff0000);
        g->fbz(0x0200u); // Change selection after the back draw.
        v.tick(4'000'000); // Pending only.
        CHECK_EQ(v.raster_stats().batches, 0u);

        g->fbz(0x4200u);
        for (unsigned n = 1; n < 128; ++n) v.write_reg(0x080, 0);
        v.tick(4'000'000); // Active only.
        CHECK_EQ(v.raster_stats().batches, 0u);

        g->fbz(0x04f0u); // Front selected, depth writes only.
        g->triangle(0, 0, 16, 0, 0, 16, 0xffffff, 255, 42);
        v.write32(0x800000u, 0x001f001fu);
        g->fbz(0x0200u);
        v.tick(8'000'000); // Both queues, including a texture upload.
        CHECK_EQ(v.raster_stats().batches, 0u);
        CHECK_EQ(v.scanout_revision(), revision);
        CHECK_EQ(v.frames(), 5u);
    }
    check_same_frame(reference.voodoo, parallel.voodoo);
    check_same_counters(reference.voodoo, parallel.voodoo); // First barrier.
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 2u);
    CHECK_EQ(parallel.voodoo.raster_stats().worker_pixels, reference.voodoo.read_reg(0x14c));
    for (Gpu* g : {&reference, &parallel}) {
        auto& v = g->voodoo;
        v.write_reg(0x114, 2u << 6);
        CHECK_EQ(v.read16(0x400000u), 42u);
        g->fbz(0x4200u);
        g->set_clip(16, 32, 0, 16);
        v.write_reg(0x148, 0x00ff00u);
        v.write_reg(0x124, 0);
        v.tick(4'000'000);
        CHECK_EQ(g->pixel(16, 0), 0u);
        g->swap();
        CHECK_EQ(g->pixel(0, 0), 0xff0000u);
        CHECK_EQ(g->pixel(16, 0), 0x00ff00u);
    }
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 3u);
    check_same_frame(reference.voodoo, parallel.voodoo);
    CHECK_EQ(reference.voodoo.scanout_revision(), parallel.voodoo.scanout_revision());
    check_same_counters(reference.voodoo, parallel.voodoo);
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 3u);
}

TEST(voodoo_refresh_waits_for_front_writes_in_either_batch) {
    for (bool front_in_active : {false, true}) {
        Gpu reference(Voodoo::TextureLodLayout::Sst1, 2, 1);
        Gpu parallel(Voodoo::TextureLodLayout::Sst1, 2);
        for (Gpu* g : {&reference, &parallel}) {
            auto& v = g->voodoo;
            g->swap();
            if (front_in_active) g->swap(); // Exercise both physical front buffers.
            const auto revision = v.scanout_revision();
            g->set_clip(0, 8, 0, 8);
            v.write_reg(0x148, 0xff0000u);
            for (unsigned n = 0; n < 128; ++n) {
                g->fbz(front_in_active && n == 64 ? 0x0200u : 0x4200u);
                v.write_reg(0x124, 0);
            }
            g->fbz(front_in_active ? 0x4200u : 0x0200u);
            g->triangle(0, 0, 8, 0, 0, 8, 0x00ff00u);
            g->fbz(0x4000u); // Back selected, RGB now disabled.
            v.tick(4'000'000);
            CHECK_EQ(v.scanout_revision(), revision + 1);
            CHECK_EQ(g->pixel(1, 1), front_in_active ? 0xff0000u : 0x00ff00u);
        }
        CHECK_EQ(parallel.voodoo.raster_stats().batches, 2u);
        check_same_frame(reference.voodoo, parallel.voodoo);
        check_same_counters(reference.voodoo, parallel.voodoo);
        for (Gpu* g : {&reference, &parallel}) {
            g->fbz(0x0200u);
            g->voodoo.write_reg(0x124, 0); // Only the old front is touched.
            g->swap(); // Still a barrier even when the new front is independent.
        }
        CHECK_EQ(parallel.voodoo.raster_stats().batches, 3u);
        check_same_frame(reference.voodoo, parallel.voodoo);
        check_same_counters(reference.voodoo, parallel.voodoo);
    }
}

TEST(voodoo_refresh_short_front_and_aliased_color_and_depth) {
    Gpu reference(Voodoo::TextureLodLayout::Sst1, 2, 1);
    Gpu parallel(Voodoo::TextureLodLayout::Sst1, 2);
    for (Gpu* g : {&reference, &parallel}) {
        auto& v = g->voodoo;
        v.write_reg(0x20c, (64u << 16) | 64u);
        v.write_reg(0x218, 511u << 11); // Only 32 rows of plane 1 fit.
        g->swap();
        const auto initial_revision = v.scanout_revision();
        v.write32(0x400000u + 4092, 0xf800f800u); // (1022, 1) and (1023, 1), outside the mode.
        g->triangle(0, 0, 16, 0, 0, 16, 0xff0000);
        v.tick(4'000'000);
        CHECK_EQ(v.raster_stats().batches, 0u);
        CHECK_EQ(v.scanout_revision(), initial_revision);
        CHECK_EQ(g->pixel(62, 31), 0u);
        CHECK_EQ(g->pixel(63, 31), 0u);
        // The last backed pair in the PCI LFB. This write also drains the draw.
        v.write32(0x400000u + 2u * (31u * 1024u + 62u), 0xf80007e0u);
        if (g == &parallel) CHECK_EQ(v.raster_stats().batches, 1u);
        g->triangle(0, 0, 16, 0, 0, 16, 0x00ff00);
        const auto revision = v.scanout_revision();
        v.tick(4'000'000);
        CHECK_EQ(v.scanout_revision(), revision + 1);
        CHECK_EQ(g->pixel(62, 31), 0x00ff00u);
        CHECK_EQ(g->pixel(63, 31), 0xff0000u);
        CHECK_EQ(g->pixel(0, 32), 0u);
    }
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 1u);
    check_same_frame(reference.voodoo, parallel.voodoo);
    for (Gpu* g : {&reference, &parallel}) {
        auto& v = g->voodoo;
        v.write_reg(0x218, 1u << 11); // Drain before changing plane spacing.
        if (g == &parallel) CHECK_EQ(v.raster_stats().batches, 2u);
        g->set_clip(0, 1, 32, 33);
        v.write_reg(0x148, 0x0000ffu);
        v.write_reg(0x124, 0); // Back row 32 aliases front row 0.
        g->fbz(0x0400u);
        g->set_clip(0, 1, 0, 1);
        v.write_reg(0x130, 0x07e0u);
        v.write_reg(0x124, 0); // Depth row 0 aliases front row 32.
        v.tick(4'000'000);
        CHECK_EQ(g->pixel(0, 0), 0x0000ffu);
        CHECK_EQ(g->pixel(0, 32), 0x00ff00u);
    }
    CHECK_EQ(parallel.voodoo.raster_stats().serial_fallbacks, 2u);
    check_same_frame(reference.voodoo, parallel.voodoo);
    CHECK_EQ(reference.voodoo.scanout_revision(), parallel.voodoo.scanout_revision());
    check_same_counters(reference.voodoo, parallel.voodoo);
}

TEST(voodoo_async_batches_drain_on_physical_init2_writes) {
    Gpu reference(Voodoo::TextureLodLayout::Sst1, 4, 1);
    Gpu parallel(Voodoo::TextureLodLayout::Sst1, 4, 4);
    for (Gpu* g : {&reference, &parallel}) {
        for (unsigned n = 0; n < 128; ++n)
            g->triangle(0, 0, 40, 0, 0, 40, 0xff0000);
        // A write to a non-stride bit still touches the register read by
        // in-flight workers. It must commit the preceding batch.
        g->voodoo.write_reg(0x218, 1u);
    }
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 1u);
    for (Gpu* g : {&reference, &parallel}) {
        for (unsigned n = 0; n < 129; ++n)
            g->triangle(0, 0, 40, 0, 0, 40, 0x00ff00);
        // Forced writes can reach the same physical register by alias.
        // Draws on both sides of this write use different plane offsets.
        g->voodoo.write_reg(0x618, 151u << 11);
        CHECK_EQ(g->voodoo.read_reg(0x218), 151u << 11);
        g->triangle(0, 0, 16, 0, 0, 16, 0x0000ff);
        g->swap();
    }
    CHECK_EQ(parallel.voodoo.raster_stats().batches, 4u);
    check_same_counters(reference.voodoo, parallel.voodoo);
    check_same_frame(reference.voodoo, parallel.voodoo);
}

TEST(voodoo_async_batches_reset_and_shutdown_with_work_in_flight) {
    for (unsigned threads = 2; threads <= Voodoo::max_raster_threads; ++threads) {
        Gpu g(Voodoo::TextureLodLayout::Sst1, 2, threads);
        const auto queue_draws = [&] {
            setup_texture(g, 10u << 8);
            g.set_st(0.5f, 0.5f);
            g.voodoo.write32(0x800000u, 0xf800f800u);
            for (unsigned n = 0; n < 129; ++n)
                g.triangle(0, 0, 64, 0, 0, 64, 0xffffff);
        };
        queue_draws(); // Active batch and a pending draw.
        g.reset_state();
        CHECK_EQ(g.voodoo.raster_stats().batches, 0u);
        CHECK_EQ(g.voodoo.raster_stats().worker_pixels, 0u);
        CHECK_EQ(g.voodoo.read_reg(0x14c), 0u);
        g.swap();
        CHECK_EQ(g.pixel(4, 4), 0u);
        CHECK_EQ(g.voodoo.read32(0x800000u), 0u);

        setup_texture(g, 10u << 8);
        g.set_st(0.5f, 0.5f);
        g.triangle(0, 0, 16, 0, 0, 16, 0xffffff);
        g.swap();
        CHECK_EQ(g.pixel(4, 4), 0u); // Refreshed lanes cannot retain red TMU bytes.
        queue_draws(); // Destroy the device before draining again.
    }
}

static void check_rotating_stipple_on_disjoint_buffers(unsigned threads) {
    Gpu reference(Voodoo::TextureLodLayout::Sst1, 4, 1);
    Gpu parallel(Voodoo::TextureLodLayout::Sst1, 4, threads);
    for (Gpu* g : {&reference, &parallel}) {
        // Keep the default, non-overlapping color and depth planes. Only the
        // middle triangle depends on the previous pixel's stipple position.
        g->triangle(0, 0, 70, 0, 0, 70, 0x884400);
        g->fbz(0x4204u);
        g->voodoo.write_reg(0x140, 0x2afed6dbu);
        g->triangle(0, 0, 29, 0, 0, 31, 0x66ff99);
        CHECK(g->voodoo.read_reg(0x140) != 0x2afed6dbu);
        g->fbz(0x4200u);
        g->triangle(18, 14, 65, 20, 14, 53, 0x442266);
        g->swap();
    }
    check_same_frame(reference.voodoo, parallel.voodoo);
    check_same_counters(reference.voodoo, parallel.voodoo);
    CHECK_EQ(reference.voodoo.read_reg(0x140), parallel.voodoo.read_reg(0x140));
    CHECK_EQ(parallel.voodoo.raster_stats().serial_fallbacks, 1u);
    CHECK(parallel.voodoo.raster_stats().worker_pixels > 0);
}

TEST(voodoo_parallel_rotating_stipple_on_disjoint_buffers) {
    for (unsigned threads = 4; threads <= 8; ++threads)
        check_rotating_stipple_on_disjoint_buffers(threads);
}

static void check_save_and_load_pending_commands(SystemConfig cfg) {
    namespace fs = std::filesystem;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    struct Files {
        fs::path directory;
        ~Files() { std::error_code ec; fs::remove_all(directory, ec); }
    } files{fs::path("temp") / std::format("voodoo-parallel-state-{}", stamp)};
    fs::create_directories(files.directory);
    const auto bios = (files.directory / "bios.bin").string();
    const auto snapshot = (files.directory / "state.obx").string();
    write_file(bios, std::vector<u8>(0x10000, 0xff));
    cfg.firmware.bios_path = bios;
    cfg.memory.size_mb = 16;
    cfg.video.voodoo_memory_mb = 2;
    cfg.audio.enabled = false;
    cfg.cmos_image_enabled = false;
    Machine source(cfg);

    auto& v = *source.voodoo();
    v.write_reg(0x210, 0);
    v.write_reg(0x110, 1u << 9);
    v.write_reg(0x300, 10u << 8);
    v.write_reg(0x104, (1u << 27) | 1u);
    v.write_reg(0x010, Gpu::fixed16(64));
    v.write_reg(0x01c, Gpu::fixed16(64));
    v.write_reg(0x034, Gpu::fixed18(0.5f));
    v.write_reg(0x038, Gpu::fixed18(0.5f));
    v.write32(0x800000, 0x07e007e0u);
    for (unsigned n = 0; n < 129; ++n) v.write_reg(0x080, 0);
    v.write32(0x800000, 0xf800f800u);

    // Save without a read, swap, or tick to make the preceding draws visible.
    source.save_state(snapshot);
    CHECK_EQ(v.raster_stats().threads, cfg.video.voodoo_threads);
    CHECK(v.raster_stats().worker_pixels > 0);
    v.write_reg(0x128, 0);
    const u64 live_swap_generation = v.display_swap_generation();
    CHECK_EQ(v.frames(), 1u);
    // Worker copies now differ from the saved red TMU and green framebuffer.
    // Queue another draw to exercise the load barrier as well.
    v.write32(0x800000, 0x001f001fu);
    for (unsigned n = 0; n < 129; ++n) v.write_reg(0x080, 0);
    CHECK_EQ(v.read32(0x800000), 0x001f001fu);
    source.load_state(snapshot);
    CHECK_EQ(v.frames(), 0u);
    CHECK_EQ(v.display_swap_generation(), live_swap_generation);
    CHECK_EQ(v.read32(0x800000), 0xf800f800u);
    CHECK_EQ(v.read32(0x400000u + 2 * (10 * 1024 + 10)), 0x07e007e0u);
    CHECK_EQ(v.triangles(), 129u);
    CHECK(v.read_reg(0x15c) > 0);
    CHECK_EQ(v.raster_stats().worker_pixels, 0u);
    v.write_reg(0x080, 0); // The restored texture must reach the workers.
    CHECK_EQ(v.read32(0x400000u + 2 * (10 * 1024 + 10)), 0xf800f800u);
    CHECK(v.raster_stats().worker_pixels > 0);

    // After restore, a deferred back draw must precede the next texture
    // upload, even when a refresh separates them and a save drains both.
    v.write_reg(0x128, 0);
    v.write_reg(0x110, 0x4200u);
    v.write32(0x800000, 0x001f001fu);
    const auto batches = v.raster_stats().batches;
    for (unsigned n = 0; n < 129; ++n) v.write_reg(0x080, 0);
    v.tick(4'000'000);
    CHECK_EQ(v.raster_stats().batches, batches);
    v.write32(0x800000, 0x07e007e0u);
    source.save_state(snapshot);
    CHECK_EQ(v.raster_stats().batches, batches + 2);
    source.load_state(snapshot);
    CHECK_EQ(v.raster_stats().threads, cfg.video.voodoo_threads);

    // Resume the same snapshot on a serial machine. Worker count is host-only.
    cfg.video.voodoo_threads = 1;
    Machine serial(cfg);
    serial.load_state(snapshot);
    auto& reference = *serial.voodoo();
    for (auto* gpu : {&reference, &v}) gpu->write_reg(0x128, 0);
    CHECK_EQ(v.frame().pixels[10 * 640 + 10], 0xff0000ffu);
    check_same_frame(reference, v);
    for (auto* gpu : {&reference, &v}) {
        gpu->write_reg(0x110, 0x0200u);
        gpu->write_reg(0x080, 0);
        gpu->tick(4'000'000);
    }
    CHECK_EQ(v.frame().pixels[10 * 640 + 10], 0xff00ff00u);
    check_same_frame(reference, v);
    check_same_counters(reference, v);
    CHECK_EQ(reference.raster_stats().threads, 1u);
    CHECK(v.raster_stats().worker_pixels > 0);
}

TEST(voodoo_parallel_save_and_load_pending_commands) {
    SystemConfig cfg;
    CHECK_EQ(cfg.video.voodoo_threads, 4u);
    check_save_and_load_pending_commands(cfg);
    for (unsigned threads = 5; threads <= 8; ++threads) {
        cfg.video.voodoo_threads = threads;
        check_save_and_load_pending_commands(cfg);
    }
}
