// S3 Trio64 tests.
#include "tests/test.hpp"
#include "bus.hpp"
#include "machine.hpp"
#include "pci.hpp"
#include "s3_trio64.hpp"

#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <vector>

using namespace oldbox;

namespace {

constexpr u32 MB = 1024u * 1024u;

struct ScopedPacing {
    static constexpr const char* name = "OLDBOX_S3_CRTC_PACING";
    std::optional<std::string> original;

    explicit ScopedPacing(const char* value) {
        if (const char* current = std::getenv(name)) original = current;
        set(value);
    }
    ~ScopedPacing() { set(original ? original->c_str() : nullptr); }

    static void set(const char* value) {
#ifdef _WIN32
        CHECK_EQ(_putenv_s(name, value ? value : ""), 0);
#else
        CHECK_EQ(value ? setenv(name, value, 1) : unsetenv(name), 0);
#endif
    }
};

struct Fix {
    Bus bus{0x10000};                 // 64 KiB RAM: keeps A0000 free for VGA
    S3Trio64 s3;

    explicit Fix(u32 vram_mb = 4) : s3(bus, vram_mb, 100) {
        bus.map_mmio(0xA0000, 0x20000, &s3.legacy_window(), "S3 legacy VGA");
    }

    void w(u16 p, u8 v) { bus.io_write8(p, v); }
    [[nodiscard]] u8 r(u16 p) { return bus.io_read8(p); }
    void ww(u16 p, u16 v) { bus.io_write16(p, v); }
    [[nodiscard]] u16 rr(u16 p) { return bus.io_read16(p); }
    void crtc(u8 i, u8 v) { w(0x3D4, i); w(0x3D5, v); }
    [[nodiscard]] u8 crtcr(u8 i) { w(0x3D4, i); return r(0x3D5); }
    void seq(u8 i, u8 v) { w(0x3C4, i); w(0x3C5, v); }
    [[nodiscard]] u8 seqr(u8 i) { w(0x3C4, i); return r(0x3C5); }
    void gfx(u8 i, u8 v) { w(0x3CE, i); w(0x3CF, v); }
    void attr(u8 i, u8 v) { w(0x3C0, i); w(0x3C0, v); }
    void dac(u8 i, u8 r6, u8 g6, u8 b6) {
        w(0x3C8, i); w(0x3C9, u8(r6 & 0x3F)); w(0x3C9, u8(g6 & 0x3F)); w(0x3C9, u8(b6 & 0x3F));
    }
    void unlock() { crtc(0x38, 0x48); crtc(0x39, 0xA5); }
    void set_bar_windows() {
        s3.config_write32(0x10, 0xE0000000u);
        s3.config_write32(0x14, 0xF0000000u);
    }

    void mode12h() {
        crtc(0x11, 0x00);             // clear CR0-CR7 write protection first
        seq(0x00, 0x03); seq(0x01, 0x01); seq(0x02, 0x0F); seq(0x03, 0x00); seq(0x04, 0x06);
        gfx(0x00, 0x00); gfx(0x01, 0x00); gfx(0x02, 0x00); gfx(0x03, 0x00);
        gfx(0x04, 0x00); gfx(0x05, 0x00); gfx(0x06, 0x05); gfx(0x07, 0x00); gfx(0x08, 0xFF);
        static constexpr u8 v[25] = {
            0x5F,0x4F,0x50,0x82,0x54,0x80,0x0B,0x3E,0x00,0x40,0x00,0x00,0x00,
            0x00,0x00,0x00,0xEA,0x8C,0xDF,0x28,0x00,0xE7,0x04,0xE3,0xFF,
        };
        for (int i = 0; i < 25; ++i) crtc(u8(i), v[i]);
        w(0x3C2, 0xE3);
        for (int i = 0; i < 16; ++i) attr(u8(i), u8(i));
        attr(0x10, 0x01); attr(0x12, 0x0F); attr(0x13, 0x00); attr(0x14, 0x00);
    }

    void mode_x() {
        // The Lost Vikings' 320x240x256 mode: four-plane (unchained) 8bpp.
        s3.set_mode13h();
        crtc(0x11, 0x00);
        crtc(0x01, 79);                  // 80 character clocks = 320 pixels
        crtc(0x12, 0xDF);                // 480 scan lines...
        crtc(0x07, 0x1E);                // ...vertical display end bit 8 set
        crtc(0x09, 0x01);                // 2-line cells; CR9.6 (LC bit 9) clear
        crtc(0x13, 0x2B);                // 43 * 2 = 86-byte planar pitch
        crtc(0x17, 0xE3);
        crtc(0x0C, 0x00);
        crtc(0x0D, 0x00);
        seq(0x04, 0x06);                 // unchained, odd/even off
        seq(0x02, 0x0F);
        gfx(0x05, 0x40);                 // 256-colour shift mode
        attr(0x10, 0x61);                // graphics on, 256-colour DAC
    }

    void linear_mode(int bpp, int hde = 0x4F, int vde = 479, u8 cr7 = 0x1E) {
        unlock();
        crtc(0x11, 0x00);
        crtc(0x31, 0x09);            // CPU base offset + enhanced mapping
        crtc(0x3A, 0x15);            // 8 bpp enhanced shifters
        crtc(0x43, 0x00);
        crtc(0x53, 0x10);            // MMIO enable
        crtc(0x58, 0x13);            // linear enable, 4 MB window
        crtc(0x40, 0x31);            // enable the enhanced register file
        crtc(0x69, 0x00);
        crtc(0x6A, 0x00);
        crtc(0x01, u8(hde));
        crtc(0x12, u8(vde & 0xFF));
        crtc(0x07, cr7);
        crtc(0x09, 0x00);
        u32 pitch = 640;
        u8 pl = 0, cm = 0;
        switch (bpp) {
        case 8:  pitch = 640;  pl = 0; cm = 0x0; break;
        case 15: pitch = 1280; pl = 0; cm = 0x3; break; // CR67 color mode 0011
        case 16: pitch = 1280; pl = 0; cm = 0x5; break;
        case 24: pitch = 1920; pl = 0; cm = 0xD; break;
        case 32: pitch = 2560; pl = 3; cm = 0xD; break;
        default: break;
        }
        const u32 pw = pitch / 8;
        crtc(0x13, u8(pw & 0xFF));
        crtc(0x51, u8(((pw >> 8) & 3) << 4));
        crtc(0x50, u8(pl << 4));
        crtc(0x67, u8(cm << 4));
        seq(0x01, 0x01); seq(0x02, 0x0F); seq(0x04, 0x0E);
        attr(0x10, 0x01);            // alphanumeric off, graphics on
        w(0x4AE8, 0x31);
    }

    [[nodiscard]] u32 pixel(int x, int y) { return s3.pixel(x, y); }
};

[[nodiscard]] bool is_black(u32 v) { return (v & 0x00FFFFFFu) == 0; }

int count_nonblack(S3Trio64& s3, int x0, int y0, int w, int h) {
    const VideoFrame f = s3.frame();
    int n = 0;
    for (int y = y0; y < y0 + h && y < f.height; ++y)
        for (int x = x0; x < x0 + w && x < f.width; ++x)
            if (!is_black(f.pixels[std::size_t(y) * std::size_t(f.stride) + std::size_t(x)])) ++n;
    return n;
}

} // namespace

// ---------------------------------------------------------------------------
// PCI identity, BARs and expansion ROM
// ---------------------------------------------------------------------------

TEST(s3_pci_identity) {
    Fix f;
    CHECK_EQ(f.s3.vendor_id(), 0x5333);
    CHECK_EQ(f.s3.device_id(), 0x8811);
    CHECK_EQ(f.s3.class_code(), 0x03);
    CHECK_EQ(f.s3.subclass(), 0x00);
    CHECK_EQ(f.s3.config_read32(0x00), 0x88115333u);
    CHECK_EQ(f.s3.config_read32(0x08), 0x03000000u);
    CHECK_EQ(f.s3.bar_size(0), 64u * MB);
    CHECK_EQ(f.s3.bar_size(1), 16u * MB);
    CHECK_EQ(f.s3.config_read32(0x30) & 0xFFFFF800u, 0xFFFF8000u); // 32 KiB size mask
    CHECK_EQ(f.s3.config_read16(0x30), 0x8000);
    f.s3.config_write32(0x30, 0xFFFFFFFFu); // size probe
    CHECK_EQ(f.s3.config_read32(0x30) & 0xFFFFF800u, 0xFFFF8000u);
    CHECK(f.s3.option_rom().empty());
    CHECK_EQ(f.s3.vram_size(), 4u * MB);
}

TEST(s3_option_rom) {
    Fix f;
    std::vector<u8> rom(0x8000, 0x90);
    rom[0] = 0x55;
    rom[1] = 0xAA;
    for (std::size_t i = 0; i < 256; ++i) rom[i] = u8(i);
    f.s3.load_option_rom(rom);
    CHECK_EQ(f.s3.option_rom().size(), 0x8000u);
    CHECK_EQ(f.s3.option_rom()[0], 0x00);
    CHECK_EQ(f.s3.option_rom()[255], 0xFF);
    // Bit 0 is the decode enable: an address alone must not map the ROM.
    f.s3.config_write32(0x30, 0xD0000000u);
    CHECK_EQ(f.bus.read8(0xD0000000), 0xFF);
    f.s3.config_write32(0x30, 0xD0000001u);
    CHECK_EQ(f.s3.config_read32(0x30) & 0xFFFFF800u, 0xD0000000u);
    CHECK_EQ(f.s3.config_read32(0x30) & 1u, 1u);
    CHECK_EQ(f.bus.read8(0xD0000000), 0x00);
    CHECK_EQ(f.bus.read8(0xD00000FF), 0xFF);
}

TEST(s3_option_rom_probe_value_does_not_hide_system_bios) {
    // Award probes the 32 KiB expansion ROM BAR by writing its size mask
    // (FFFF8000h, decode disabled).  That must not place the option ROM over
    // the system BIOS at FFFC0000-FFFFFFFF: doing so removed the reset
    // vector at FFFFFFF0h and the machine could not reboot after Save & Exit.
    Fix f;
    std::vector<u8> bios(0x40000, 0x90);
    bios[0x3FFF0] = 0xEA;
    bios[0x3FFF1] = 0x5B;
    bios[0x3FFF2] = 0xE0;
    f.bus.map_rom(0xFFFC0000, u32(bios.size()), bios.data(), "System BIOS");
    std::vector<u8> rom(0x8000, 0x90);
    f.s3.load_option_rom(rom);
    f.s3.config_write32(0x30, 0xFFFF8000u); // probe mask, bit 0 clear
    CHECK_EQ(f.bus.read8(0xFFFFFFF0), 0xEAu);
    CHECK_EQ(f.bus.read8(0xFFFFFFF1), 0x5Bu);
    f.s3.config_write32(0x30, 0x00000000u); // probe cleanup
    CHECK_EQ(f.bus.read8(0xFFFFFFF0), 0xEAu);
}

TEST(s3_bars_linear_window_and_mmio) {
    Fix f;
    f.set_bar_windows();
    CHECK_EQ(f.s3.config_read32(0x10), 0xE0000000u);
    CHECK_EQ(f.s3.config_read32(0x14), 0xF0000000u);
    CHECK_EQ(f.bus.read8(0xE0000000), 0xFF); // CR58.4 clear: no linear decode yet
    f.unlock();
    f.crtc(0x58, 0x13);                   // linear enable
    f.crtc(0x53, 0x10);                   // MMIO enable
    f.crtc(0x40, 0x31);                   // enable the enhanced register file
    CHECK_EQ(f.bus.read8(0xE0000000), 0x00); // VRAM is mapped by now
    f.bus.write8(0xE0000000, 0x5A);
    CHECK_EQ(f.s3.read_vram8(0), 0x5A);
    CHECK_EQ(f.bus.read8(0xE0000000), 0x5A);
    f.s3.write_vram8(1, 0x77);
    CHECK_EQ(f.bus.read8(0xE0000001), 0x77);
    f.bus.write16(0xE0000002, 0xBEEF);
    CHECK_EQ(f.s3.read_vram8(2), 0xEF);
    CHECK_EQ(f.s3.read_vram8(3), 0xBE);
    f.bus.write32(0xE0000004, 0x12345678);
    CHECK_EQ(f.s3.read_vram8(4), 0x78);
    CHECK_EQ(f.s3.read_vram8(5), 0x56);
    CHECK_EQ(f.s3.read_vram8(6), 0x34);
    CHECK_EQ(f.s3.read_vram8(7), 0x12);
    // Enhanced register file through BAR1.
    CHECK_EQ(f.bus.read16(0xF0009AE8) & 0x0400, 0x0400);
    f.bus.write16(0xF00086E8, 0x0123);
    CHECK_EQ(f.bus.read16(0xF00086E8), 0x0123);
    f.bus.write32(0xF0008100, (77u << 16) | 33u);
    CHECK_EQ(f.bus.read16(0xF00086E8), 77);
    CHECK_EQ(f.bus.read16(0xF00082E8), 33);
}

// ---------------------------------------------------------------------------
// Register access protocol
// ---------------------------------------------------------------------------

TEST(s3_unlock_sequence) {
    Fix f;
    CHECK_EQ(f.crtcr(0x30), 0x00);       // locked
    f.unlock();
    CHECK_EQ(f.crtcr(0x30), 0xE1);
    CHECK_EQ(f.crtcr(0x2D), 0x88);
    CHECK_EQ(f.crtcr(0x2E), 0x11);
    CHECK_EQ(f.crtcr(0x2F), 0x00);
    CHECK_EQ(f.crtcr(0x37), 0x1F);
    CHECK_EQ(f.crtcr(0x40), 0x30);
    CHECK_EQ(f.seqr(0x10), 0x00);
    f.seq(0x08, 0x06);
    f.seq(0x10, 0x12);
    CHECK_EQ(f.seqr(0x10), 0x12);
    f.seq(0x08, 0x00);                   // re-lock
    f.seq(0x11, 0x34);
    CHECK_EQ(f.seqr(0x11), 0x00);
    // CR38/39 locking is also re-lockable.
    f.crtc(0x38, 0x00);
    CHECK_EQ(f.crtcr(0x31), 0x00);
}

TEST(s3_bios_style_16bit_register_writes) {
    Fix f;
    // The real S3 BIOS uses OUT DX,AX to write index/data pairs.
    f.bus.io_write16(0x3D4, 0xAA0E);      // CR0E = 0xAA (AH=data, AL=index)
    CHECK_EQ(f.crtcr(0x0E), 0xAA);
    CHECK_EQ(f.bus.io_read16(0x3D4), 0xAA0E);
    f.bus.io_write16(0x3C4, 0x0302);      // SR2 = 0x03
    CHECK_EQ(f.seqr(0x02), 0x03);
    f.bus.io_write16(0x3CE, 0x0502);      // GR2 = 0x05
    CHECK_EQ(f.bus.io_read16(0x3CE), 0x0502);
    f.bus.io_write16(0x3C0, 0x0712);      // AR12 = 0x07
    CHECK_EQ(f.bus.io_read8(0x3C0), 0x12);
    CHECK_EQ(f.bus.io_read8(0x3C1), 0x07);
}

TEST(s3_crtc_write_protect) {
    Fix f;
    f.mode12h();
    CHECK_EQ(f.crtcr(0x01), 0x4F);
    f.crtc(0x01, 0x00);                  // CR11 bit7 protects CR0-CR7
    CHECK_EQ(f.crtcr(0x01), 0x4F);
    f.crtc(0x11, 0x0C);
    f.crtc(0x01, 0x00);
    CHECK_EQ(f.crtcr(0x01), 0x00);
}

// ---------------------------------------------------------------------------
// Text mode
// ---------------------------------------------------------------------------

TEST(s3_text_mode_builtin_font_and_cursor) {
    Fix f;
    f.s3.set_text_mode();
    CHECK_EQ(f.s3.width(), 720);
    CHECK_EQ(f.s3.height(), 400);
    // Values match the S3 1.4-04 BIOS mode 3 table.
    CHECK_EQ(f.crtcr(0x09), 0x4F);
    CHECK_EQ(f.crtcr(0x0A), 0x0D);
    CHECK_EQ(f.crtcr(0x0B), 0x0E);
    CHECK_EQ(f.crtcr(0x13), 0x28);
    CHECK_EQ(f.r(0x3CC), 0x67);
    f.dac(7, 63, 63, 63);                // white foreground
    f.bus.write8(0xB8000, 'A');
    f.bus.write8(0xB8001, 0x07);
    CHECK_EQ(f.s3.read_vram8(0), u8('A'));
    CHECK_EQ(f.s3.read_vram8(0x10000), 0x07);
    const VideoFrame fr = f.s3.frame();
    CHECK_EQ(fr.width, 720);
    CHECK_EQ(fr.height, 400);
    CHECK_EQ(fr.stride, 720);
    CHECK(fr.pixels != nullptr);
    CHECK(count_nonblack(f.s3, 0, 0, 9, 14) > 10);
    // The BIOS mode 3 cursor covers scan lines 13-14 of cell 0.
    CHECK_EQ(f.s3.pixel(3, 13), 0x00FFFFFFu);
    CHECK_EQ(f.s3.pixel(0, 14), 0x00FFFFFFu);
    CHECK_EQ(f.s3.pixel(3, 15), 0x00000000u);
    // Move the cursor to the second character cell.
    f.bus.write8(0xB8002, 'B');
    f.bus.write8(0xB8003, 0x07);
    f.crtc(0x0E, 0x00);                 // cursor location high
    f.crtc(0x0F, 0x01);                 // cursor location low -> cell 1
    CHECK_EQ(f.s3.pixel(12, 13), 0x00FFFFFFu);
    CHECK_EQ(f.s3.pixel(3, 13), 0x00000000u);
}

TEST(s3_text_mode_plane2_font) {
    Fix f;
    f.s3.set_text_mode();
    f.dac(7, 63, 63, 63);
    // Load a custom 8x16 glyph for 'A' into plane 2, offset 0x41*32.
    f.gfx(0x06, 0x04);                 // enable the A0000 font-access aperture
    f.seq(0x02, 0x04);
    for (int row = 0; row < 16; ++row) {
        const u32 off = u32(0x41 * 32 + row);
        f.bus.write8(0xA0000 + off * 2, u8(row == 0 ? 0x80 : 0x00));
    }
    f.seq(0x02, 0x03);
    f.gfx(0x06, 0x0e);                 // restore B8000 text access
    f.bus.write8(0xB8000, 'A');
    f.bus.write8(0xB8001, 0x07);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FFFFFFu);
    CHECK_EQ(f.s3.pixel(1, 0), 0x00000000u);
    CHECK_EQ(f.s3.pixel(0, 1), 0x00000000u);
}

TEST(s3_dac_six_bit_readback) {
    Fix f;
    f.dac(5, 0x3F, 0x20, 0x00);
    CHECK_EQ(f.r(0x3C6), 0xFF);
    f.w(0x3C8, 0x05);
    CHECK_EQ(f.r(0x3C7), 0x00);          // previous cycle was a write
    CHECK_EQ(f.r(0x3C9), 0x3F);
    CHECK_EQ(f.r(0x3C9), 0x20);
    CHECK_EQ(f.r(0x3C9), 0x00);
    f.w(0x3C6, 0x0F);
    CHECK_EQ(f.r(0x3C6), 0x0F);
    f.s3.set_mode13h();
    f.bus.write8(0xA0000, 5);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FF8200u); // 6-bit 0x3F/0x20 expand
}

// ---------------------------------------------------------------------------
// Mode 13h packed chain-4
// ---------------------------------------------------------------------------

TEST(s3_mode13h) {
    Fix f;
    f.s3.set_mode13h();
    CHECK_EQ(f.s3.width(), 320);
    CHECK_EQ(f.s3.height(), 200);
    // Values match the S3 1.4-04 BIOS mode 13h table.
    CHECK_EQ(f.crtcr(0x09), 0x41);
    CHECK_EQ(f.crtcr(0x13), 0x28);
    CHECK_EQ(f.crtcr(0x12), 0x8F);
    CHECK_EQ(f.r(0x3CC), 0x63);
    f.dac(5, 63, 0, 0);
    f.dac(6, 0, 0, 63);
    f.bus.write8(0xA0000 + 20 * 320 + 10, 5);
    CHECK_EQ(f.s3.read_vram8(20 * 320 + 10), 5);
    CHECK_EQ(f.s3.pixel(10, 20), 0x00FF0000u);
    // Chain-4 reads through the aperture return the same byte that was
    // written: CPU address bits A1-A0 select the plane, the rest address
    // the byte inside the plane.
    f.bus.write8(0xA0000 + 20 * 320 + 10, 6);
    CHECK_EQ(f.bus.read8(0xA0000 + 20 * 320 + 10), 6);
    f.bus.write8(0xA0000 + 20 * 320 + 11, 5);
    CHECK_EQ(f.bus.read8(0xA0000 + 20 * 320 + 10), 6);
    CHECK_EQ(f.bus.read8(0xA0000 + 20 * 320 + 11), 5);
    f.bus.write8(0xA0000 + 20 * 320 + 10, 5);
    f.s3.put_pixel(11, 20, 0x0000FF);
    CHECK_EQ(f.s3.pixel(11, 20), 0x0000FFu);
    f.bus.write16(0xA0000 + 30 * 320 + 20, 0x0605);
    CHECK_EQ(f.s3.pixel(20, 30), 0x00FF0000u);
    CHECK_EQ(f.s3.pixel(21, 30), 0x0000FFu);
    const VideoFrame fr = f.s3.frame();
    CHECK_EQ(fr.width, 320);
    CHECK_EQ(fr.height, 200);
    CHECK_EQ(fr.pixels[20 * 320 + 10], 0x00FF0000u);
}

TEST(s3_packed8_scanout_matches_scalar_at_row_wraps) {
    for (u32 vram_mb : {3u, 4u, 8u}) {
        Fix f(vram_mb);
        f.linear_mode(8, 4, 15, 0);
        f.crtc(0x13, 6);       // Pitch 48, width 40.
        f.crtc(0x09, 1);       // Two scan lines per logical row.
        f.crtc(0x18, 4);       // Split after two logical rows.
        f.attr(0x13, 6);       // Three-pixel pan.
        f.attr(0x10, 0x21);    // Reset pan below line compare.
        for (int i = 0; i < 256; ++i) {
            f.dac(u8(i), u8(i), u8(i * 3 + i / 64), u8(i * 5));
        }
        for (u32 base : {0u, MB - 32u, 3u * MB - 32u, 4u * MB - 32u}) {
            for (u32 i = 0; i < 512; ++i) {
                f.s3.write_vram8(base + i, u8(i * 13u + base / MB * 7u));
            }
        }

        // Cross physical VRAM, the logical 4 MiB display counter, and
        // start past that counter. Contiguous and split rows follow each.
        for (u32 start : {3u * MB - 8u, 4u * MB - 8u, 4u * MB + 64u}) {
            const u32 word = start / 8u;
            f.crtc(0x69, u8(word >> 16));
            f.crtc(0x0C, u8(word >> 8));
            f.crtc(0x0D, u8(word));
            for (u8 mask : {u8(0xff), u8(0x35)}) {
                f.w(0x3C6, mask);
                // Change the DAC before each render, so a cached old palette
                // cannot pass. The write also marks the frame dirty.
                f.dac(0x15, 63, u8(mask), 17);
                const VideoFrame frame = f.s3.frame();
                CHECK(frame.valid());
                CHECK_EQ(frame.width, 40);
                CHECK_EQ(frame.height, 8);
                CHECK_EQ(frame.stride, frame.width);
                for (int y = 0; y < frame.height; ++y) {
                    for (int x = 0; x < frame.width; ++x) {
                        CHECK_EQ(frame.pixels[y * frame.stride + x], f.pixel(x, y));
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------------------
// Mode 12h planar
// ---------------------------------------------------------------------------

TEST(s3_mode12h_planar) {
    Fix f;
    f.mode12h();
    (void)f.s3.frame();
    CHECK_EQ(f.s3.width(), 640);
    CHECK_EQ(f.s3.height(), 480);
    CHECK_EQ(f.crtcr(0x09), 0x40);
    CHECK_EQ(f.crtcr(0x13), 0x28);
    CHECK_EQ(f.r(0x3CC), 0xE3);
    f.seq(0x02, 0x01);
    f.bus.write8(0xA0000, 0xFF);         // plane 0: pixels 0..7
    CHECK_EQ(f.s3.read_vram8(0), 0xFF);
    CHECK_EQ(f.s3.pixel(0, 0), 0x000000AAu);
    CHECK_EQ(f.s3.pixel(7, 0), 0x000000AAu);
    CHECK_EQ(f.s3.pixel(8, 0), 0x00000000u);
    f.seq(0x02, 0x02);
    f.bus.write8(0xA0000, 0x01);         // plane 1: pixel 7 gets index 2
    CHECK_EQ(f.s3.read_vram8(0x10000), 0x01);
    CHECK_EQ(f.s3.pixel(7, 0), 0x0000AAAAu); // planes 0+1 -> palette 3 (cyan)
    f.seq(0x02, 0x03);
    f.bus.write8(0xA0000 + 1, 0x03);     // planes 0+1 at pixel 15
    CHECK_EQ(f.s3.pixel(15, 0), 0x0000AAAAu);
    f.s3.put_pixel(20, 10, 0x00AA00);
    CHECK_EQ(f.s3.pixel(20, 10), 0x00AA00u);
    const VideoFrame fr = f.s3.frame();
    CHECK_EQ(fr.width, 640);
    CHECK_EQ(fr.height, 480);
}

TEST(s3_cr9_double_scan_halves_logical_rows) {
    Fix f;
    f.mode12h();
    // A 320x200 planar mode with a 400-line vertical timing: CR9 bit 7
    // doubles every logical row, so the CRTC still counts 400 scan lines but
    // only 200 rows are fetched from video memory.
    f.crtc(0x11, 0x00);
    f.crtc(0x01, 39);                    // 40 character clocks -> 320 pixels
    f.crtc(0x12, 0x8F);                  // 400 scan lines (0x8F + bit 8)
    f.crtc(0x09, 0xC0);                  // DBL SCN, max scan line 0
    f.crtc(0x13, 0x28);                  // 40 words = 80-byte planar pitch
    f.seq(0x04, 0x06);                   // planar, sequential CPU addressing
    f.seq(0x02, 0x01);                   // write plane 0 only
    f.dac(1, 63, 0, 0);
    f.bus.write8(0xA0000, 0xFF);                     // first row
    f.bus.write8(0xA0000 + 199u * 80u, 0xFF);        // last logical row
    f.seq(0x02, 0x0F);

    CHECK_EQ(f.crtcr(0x09), 0xC0);
    CHECK_EQ(f.s3.width(), 320);
    CHECK_EQ(f.s3.height(), 200);
    const VideoFrame fr = f.s3.frame();
    CHECK_EQ(fr.width, 320);
    CHECK_EQ(fr.height, 200);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FF0000u);
    CHECK_EQ(f.s3.pixel(0, 199), 0x00FF0000u);
    CHECK_EQ(f.s3.pixel(0, 200), 0x00000000u);       // outside the 200 rows
}

TEST(s3_cr9_double_scan_text_cursor) {
    Fix f;
    f.s3.set_text_mode();
    f.dac(7, 63, 63, 63);
    f.bus.write8(0xB8001, 0x07);         // cell 0 attribute: white foreground
    f.crtc(0x09, 0xCF);                  // DBL SCN, 16-line character cells
    CHECK_EQ(f.s3.width(), 720);
    CHECK_EQ(f.s3.height(), 400);
    const VideoFrame fr = f.s3.frame();
    CHECK_EQ(fr.height, 400);
    // The BIOS cursor covers character rows 13-14.  With double scanning they
    // occupy scan lines 26-29 (each font row is emitted twice).
    CHECK_EQ(f.s3.pixel(3, 26), 0x00FFFFFFu);
    CHECK_EQ(f.s3.pixel(3, 29), 0x00FFFFFFu);
    CHECK_EQ(f.s3.pixel(3, 30), 0x00000000u);
}

TEST(s3_crtc_start_address_high_low) {
    Fix f;
    f.mode12h();
    (void)f.s3.frame();
    f.crtc(0x11, 0x00);
    f.crtc(0x0C, 0x00);                  // start address high
    f.crtc(0x0D, 0x20);                  // start address low -> 0x20
    f.crtc(0x17, 0x8C);                  // word address mode
    f.seq(0x02, 0x01);                   // plane 0
    f.bus.write8(0xA0000 + 0x40, 0xFF);  // word mode: displayed byte = 0x20*2
    CHECK_EQ(f.s3.read_vram8(0x40), 0xFF);
    CHECK_EQ(f.s3.pixel(0, 0), 0x000000AAu);
}

TEST(s3_crtc_byte_mode_start_address) {
    Fix f;
    f.mode12h();
    (void)f.s3.frame();
    f.seq(0x02, 0x01);                   // plane 0
    f.bus.write8(0xA0000, 0xFF);
    CHECK_EQ(f.s3.read_vram8(0), 0xFF);
    CHECK_EQ(f.s3.pixel(0, 0), 0x000000AAu); // baseline at start 0
    f.crtc(0x0C, 0x00);
    f.crtc(0x0D, 0x20);                  // start counter = 0x20
    f.crtc(0x17, 0xCC);                  // CR17 bit 6: byte address mode
    f.bus.write8(0xA0000 + 0x20, 0xFF);  // first displayed byte at 0x20
    f.seq(0x02, 0x0F);
    CHECK_EQ(f.crtcr(0x17) & 0x40, 0x40);
    CHECK_EQ(f.s3.width(), 640);
    CHECK_EQ(f.s3.read_vram8(0x20), 0xFF);
    CHECK_EQ(f.s3.pixel(0, 0), 0x000000AAu);
}

// VGA Mode X (320x240x256) keeps four separate planes: pixel x lives in
// plane x&3 at address start + y*pitch + x/4.  Sampling that memory linearly
// repeats the first quarter of each scan line four times across the screen
// (The Lost Vikings' Interplay logo appeared as a 4x4 grid).
TEST(s3_mode_x_8bpp_planar) {
    Fix f;
    f.mode_x();
    f.dac(5, 63, 0, 0);                  // index 5 = red
    f.dac(6, 0, 63, 0);                  // index 6 = green
    (void)f.s3.frame();
    CHECK_EQ(f.s3.width(), 320);
    CHECK_EQ(f.s3.height(), 240);

    // Pixels 0 and 4 come from plane 0 at addresses 0 and 1; pixel 1 comes
    // from plane 1 at address 0.
    f.seq(0x02, 0x01); f.bus.write8(0xA0000, 5);
    f.seq(0x02, 0x02); f.bus.write8(0xA0000, 6);
    f.seq(0x02, 0x01); f.bus.write8(0xA0001, 5);
    f.seq(0x02, 0x0F);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FF0000u);
    CHECK_EQ(f.s3.pixel(1, 0), 0x0000FF00u);
    CHECK_EQ(f.s3.pixel(4, 0), 0x00FF0000u);

    // Native writes must land in the same plane-interleaved layout.
    f.s3.put_pixel(2, 0, 0x0000FF);
    CHECK(f.s3.pixel(2, 0) != 0u);
}

// Line compare splits the screen: at the match the memory address counter
// is cleared, so screen B is fetched from address 0.  The Lost Vikings uses
// this for its status panel; ignoring the split repeats the top 32 rows of
// the playfield at the bottom of the screen.
TEST(s3_line_compare_fetches_screen_b_from_zero) {
    Fix f;
    f.mode_x();
    f.dac(5, 63, 0, 0);                  // index 5 = red (screen B)
    f.dac(6, 0, 63, 0);                  // index 6 = green (screen A)
    f.crtc(0x11, 0x00);
    f.crtc(0x18, 100);                   // line compare = 100 scan lines
    f.crtc(0x07, 0x0E);                  // clear line-compare bit 8 (CR7.4)
    (void)f.s3.frame();
    CHECK_EQ(f.s3.height(), 240);

    // Screen A: rows 0..49 come from start (0) + y*86.  Screen B: rows
    // 50..239 restart at address 0, so row 50 is address 0 and row 49 is the
    // last row of screen A.
    f.seq(0x02, 0x01);
    f.bus.write8(0xA0000 + 49u * 86u, 6);
    f.bus.write8(0xA0000, 5);
    f.seq(0x02, 0x0F);
    CHECK_EQ(f.s3.pixel(0, 49), 0x0000FF00u);
    CHECK_EQ(f.s3.pixel(0, 50), 0x00FF0000u); // address 0, not row 50
    CHECK_EQ(f.s3.pixel(0, 40), 0x00000000u);
}

// CR11 bit 7 (LOCK RO-7) protects CR0-CR7, but the Trio64 keeps bit 4 of
// CR7 (LCM8) writable (datasheet 14-28).  Kyrandia enables its split screen
// by clearing LCM8 while the mode set has already locked the registers;
// ignoring that byte write left line compare at 480 scan lines.
TEST(s3_cr11_lock_keeps_only_cr7_line_compare_writable) {
    Fix f;
    f.s3.set_mode13h();                  // CR11 = 8Eh: LOCK RO-7 set
    CHECK_EQ(f.crtcr(0x11), 0x8Eu);
    CHECK_EQ(f.crtcr(0x07), 0x1Fu);
    f.crtc(0x07, 0x00);                  // only LCM8 gets through
    CHECK_EQ(f.crtcr(0x07), 0x0Fu);
    f.crtc(0x07, 0xFF);                  // the other CR7 bits stay locked
    CHECK_EQ(f.crtcr(0x07), 0x1Fu);
    f.crtc(0x09, 0x01);                  // only CR0-CR7 are locked, not CR9
    CHECK_EQ(f.crtcr(0x09), 0x01u);
    f.crtc(0x09, 0x41);
    f.crtc(0x18, 0xE0);                  // line compare low byte is not locked
    CHECK_EQ(f.crtcr(0x18), 0xE0u);
    // CR33 bit 1 additionally unlocks bits 1 and 6 of CR7.
    f.unlock();
    f.crtc(0x33, 0x02);
    f.crtc(0x07, 0xFF);
    CHECK_EQ(f.crtcr(0x07), 0x5Fu);
}

// The Kyrandia title screen keeps its 320x200 page at 0x6540 and puts the
// static lower part (mountain, copyright line) at address 0, then splits at
// scan line 224 (row 112) with CR11 still locked.  Without the LCM8 write the
// split never happened and the bottom third of the frame read unrelated VRAM
// (solid brown bands) - the "torn screen" the 4.x frontends showed.
TEST(s3_locked_cr7_line_compare_splits_screen) {
    Fix f;
    f.s3.set_mode13h();
    f.crtc(0x0C, 0x19);                  // display start 1950h dwords = 6540h
    f.crtc(0x0D, 0x50);
    f.crtc(0x18, 0xE0);                  // line compare 224 scan lines
    f.crtc(0x07, 0x0F);                  // LCM8 = 0 while CR11.7 is set
    f.crtc(0x09, 0x01);                  // LC9 = 0, as the game does
    CHECK_EQ(f.crtcr(0x07), 0x0Fu);
    f.dac(1, 63, 0, 0);                  // screen A = red
    f.dac(2, 0, 63, 0);                  // screen B = green
    f.s3.write_vram8(0x6540, 1);
    f.s3.write_vram8(0x0000, 2);
    (void)f.s3.frame();
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FF0000u);   // start page row 0
    CHECK_EQ(f.s3.pixel(0, 111), 0x00000000u); // last row of screen A
    CHECK_EQ(f.s3.pixel(0, 112), 0x0000FF00u); // screen B restarts at 0
}

TEST(s3_vga_raster_ops) {
    Fix f;
    f.mode12h();
    f.seq(0x02, 0x0F);

    // Write mode 2: each data bit expands to a full plane.
    f.gfx(0x05, 0x02);
    f.bus.write8(0xA0000 + 0x40, 0x0A);
    CHECK_EQ(f.s3.read_vram8(0x40), 0x00);
    CHECK_EQ(f.s3.read_vram8(0x10040), 0xFF);
    CHECK_EQ(f.s3.read_vram8(0x20040), 0x00);
    CHECK_EQ(f.s3.read_vram8(0x30040), 0xFF);

    // Write mode 0 with set/reset on planes 0 and 2.
    f.gfx(0x05, 0x00);
    f.gfx(0x00, 0x05);
    f.gfx(0x01, 0x05);
    f.gfx(0x03, 0x00);
    f.gfx(0x08, 0xFF);
    f.bus.write8(0xA0000 + 0x41, 0x00);
    CHECK_EQ(f.s3.read_vram8(0x41), 0xFF);
    CHECK_EQ(f.s3.read_vram8(0x10041), 0x00);
    CHECK_EQ(f.s3.read_vram8(0x20041), 0xFF);
    CHECK_EQ(f.s3.read_vram8(0x30041), 0x00);
    f.gfx(0x00, 0x00);
    f.gfx(0x01, 0x00);

    // Bit mask combines with the latched destination byte.
    f.seq(0x02, 0x01);
    f.bus.write8(0xA0000 + 0x42, 0x0F); // plane 0 = 0x0F
    CHECK_EQ(f.bus.read8(0xA0000 + 0x42), 0x0F); // load latches
    f.gfx(0x08, 0xF0);
    f.bus.write8(0xA0000 + 0x42, 0xAA);
    CHECK_EQ(f.s3.read_vram8(0x42), 0xAF);

    // Rotate right by one.
    f.gfx(0x08, 0xFF);
    f.gfx(0x05, 0x00);
    f.bus.write8(0xA0000 + 0x43, 0x00);
    (void)f.bus.read8(0xA0000 + 0x43);
    f.gfx(0x03, 0x01);
    f.bus.write8(0xA0000 + 0x43, 0x01);
    CHECK_EQ(f.s3.read_vram8(0x43), 0x80);

    // XOR raster operation.
    f.gfx(0x03, 0x00);
    f.bus.write8(0xA0000 + 0x44, 0xF0);
    (void)f.bus.read8(0xA0000 + 0x44);
    f.gfx(0x03, 0x18);
    f.bus.write8(0xA0000 + 0x44, 0x0F);
    CHECK_EQ(f.s3.read_vram8(0x44), 0xFF);

    // Write mode 1 restores the latched planes.
    f.gfx(0x03, 0x00);
    f.gfx(0x05, 0x00);
    f.seq(0x02, 0x03);
    f.bus.write8(0xA0000 + 0x45, 0x00);
    (void)f.bus.read8(0xA0000 + 0x45);
    f.seq(0x02, 0x02);
    f.bus.write8(0xA0000 + 0x45, 0x5A);
    f.seq(0x02, 0x03);
    (void)f.bus.read8(0xA0000 + 0x45);   // latches: plane0=0, plane1=0x5A
    f.s3.write_vram8(0x10045, 0x00);
    f.seq(0x02, 0x02);
    f.gfx(0x05, 0x01);
    f.bus.write8(0xA0000 + 0x45, 0x00);
    CHECK_EQ(f.s3.read_vram8(0x10045), 0x5A);
    f.gfx(0x05, 0x00);

    // Read mode 1: colour compare.
    f.seq(0x02, 0x03);
    f.bus.write8(0xA0000 + 0x46, 0xAA);
    f.bus.write8(0xA0000 + 0x46, 0xAA); // plane 0 and 1
    f.gfx(0x04, 0x00);
    f.gfx(0x07, 0x02);                  // care about plane 1
    f.gfx(0x02, 0x02);                  // compare against 1
    f.gfx(0x05, 0x08);                  // read mode 1
    CHECK_EQ(f.bus.read8(0xA0000 + 0x46), 0xAA);
    f.gfx(0x02, 0x00);
    CHECK_EQ(f.bus.read8(0xA0000 + 0x46), 0x55);
    f.gfx(0x05, 0x00);
    f.gfx(0x07, 0x00);
    f.gfx(0x02, 0x00);
}

TEST(s3_graphics_aperture_selection_blocks_unmapped_aliases) {
    Fix f;
    f.s3.set_mode13h();
    f.s3.write_vram8(0, 0x5a);
    f.s3.write_vram8(0x10000, 0x6b);
    f.s3.write_vram8(0x18000, 0x7c);

    // A0000-AFFFF only: B0000/B8000 must not alias framebuffer byte zero.
    f.gfx(0x06, 0x05);
    f.bus.write8(0xA0000, 0x11);
    CHECK_EQ(f.s3.read_vram8(0), 0x11);
    f.bus.write8(0xB0000, 0x22);
    f.bus.write8(0xB8000, 0x33);
    CHECK_EQ(f.s3.read_vram8(0), 0x11);
    CHECK_EQ(f.s3.read_vram8(0x10000), 0x6b);
    CHECK_EQ(f.s3.read_vram8(0x18000), 0x7c);
    CHECK_EQ(f.bus.read8(0xB0000), 0xff);

    // B0000-B7FFF only.
    f.gfx(0x06, 0x09);
    f.bus.write8(0xB0000, 0x44);
    CHECK_EQ(f.s3.read_vram8(0), 0x44);
    CHECK_EQ(f.bus.read8(0xA0000), 0xff);
    CHECK_EQ(f.bus.read8(0xB8000), 0xff);

    // B8000-BFFFF only.
    f.gfx(0x06, 0x0d);
    f.bus.write8(0xB8000, 0x55);
    CHECK_EQ(f.s3.read_vram8(0), 0x55);
    CHECK_EQ(f.bus.read8(0xB0000), 0xff);
    CHECK_EQ(f.bus.read8(0xA0000), 0xff);

    // A0000-BFFFF spans all three regions in one contiguous 128 KiB aperture.
    f.gfx(0x06, 0x01);
    f.bus.write8(0xA0000 + 0x10000, 0x66);
    f.bus.write8(0xA0000 + 0x18000, 0x77);
    CHECK_EQ(f.s3.read_vram8(0x10000), 0x66);
    CHECK_EQ(f.s3.read_vram8(0x18000), 0x77);
}

TEST(s3_unmapped_aperture_reads_leave_vga_latches_unchanged) {
    Fix f;
    f.mode12h();
    f.seq(0x02, 0x0f);
    f.bus.write8(0xA0000, 0x12);
    f.bus.write8(0xA0001, 0x34);
    (void)f.bus.read8(0xA0000); // load per-plane latches

    f.gfx(0x06, 0x09); // only B0000-B7FFF is decoded
    CHECK_EQ(f.bus.read8(0xA0001), 0xff);
    f.gfx(0x06, 0x05); // restore A0000 and overwrite from old latch
    f.gfx(0x05, 0x01); // write mode 1 copies the latches
    f.bus.write8(0xA0000, 0x00);
    CHECK_EQ(f.s3.read_vram8(0), 0x12);
    CHECK_EQ(f.s3.read_vram8(0x10000), 0x12);
    f.gfx(0x05, 0x00);
}

TEST(s3_unmapped_access_straddling_aperture_boundary_is_byte_decoded) {
    Fix f;
    f.s3.set_mode13h();
    f.gfx(0x06, 0x05); // A0000-AFFFF
    f.bus.write16(0xAFFFF, 0xbbaa);
    CHECK_EQ(f.s3.read_vram8(0x0ffff), 0xaa);
    CHECK_EQ(f.s3.read_vram8(0), 0x00); // B0000 byte is outside the aperture
    CHECK_EQ(f.bus.read16(0xAFFFF), 0xffaa);
    f.bus.write32(0xAFFFE, 0x44332211);
    CHECK_EQ(f.bus.read32(0xAFFFE), 0xffff2211u);
    CHECK_EQ(f.s3.read_vram8(0), 0x00);
    CHECK_EQ(f.s3.read_vram8(1), 0x00);
}

TEST(s3_enhanced_mapping_overrides_gr6_with_a0000_only) {
    Fix f;
    f.s3.set_mode13h();
    f.unlock();
    f.crtc(0x31, 0x08); // ENH MAP overrides GR6, independently of bank enable
    for (u8 map = 0; map < 4; ++map) {
        f.gfx(0x06, u8((map << 2) | 1));
        f.bus.write8(0xA0000, 0x5a);
        CHECK_EQ(f.bus.read8(0xA0000), 0x5a);
        f.bus.write32(0xB0000, 0x07000700);
        f.bus.write16(0xB8000, 0x0f31);
        CHECK_EQ(f.bus.read32(0xB0000), 0xffffffffu);
        CHECK_EQ(f.bus.read16(0xB8000), 0xffff);
        CHECK_EQ(f.s3.read_vram8(0), 0x5a);
    }
    f.crtc(0x31, 0x00); // GR6=0Dh selects B8000 again
    CHECK_EQ(f.bus.read8(0xA0000), 0xff);
    CHECK_EQ(f.bus.read8(0xB8000), 0x5a);
}

TEST(s3_megafortress_mono_text_clear_preserves_graphics) {
    Fix f;
    f.s3.set_mode13h();
    for (u32 i = 0; i < 64000; ++i) f.bus.write8(0xA0000 + i, u8(i * 13));
    const auto frame = f.s3.frame();
    const std::vector<u32> before(frame.pixels, frame.pixels + frame.width * frame.height);
    // MEGA writes 2000 monochrome text cells after a menu click, then prints
    // numbers there.  GR6=05h means none of those writes belong to this VGA.
    for (u32 cell = 0; cell < 2000; ++cell) f.bus.write16(0xB0000 + cell * 2, 0x0700);
    f.bus.write32(0xB0000, 0x0f370f31);
    f.bus.write32(0xB0004, 0x0f330f35);
    for (u32 i = 0; i < 64000; ++i) CHECK_EQ(f.s3.read_vram8(i), u8(i * 13));
    const auto after = f.s3.frame();
    CHECK(std::equal(before.begin(), before.end(), after.pixels));
}

// ---------------------------------------------------------------------------
// S3 graphics engine
// ---------------------------------------------------------------------------

TEST(s3_engine_solid_fill_and_blit) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    CHECK_EQ(f.s3.width(), 640);
    CHECK_EQ(f.s3.height(), 480);

    // Solid 5x4 fill of colour 0x11 at (10,20).
    f.bus.write32(0xF000A2E8, 0x00000022);      // background colour
    f.bus.write32(0xF000A6E8, 0x00000011);      // foreground colour
    f.bus.write32(0xF0008134, 0x00270007);      // fg mix NEW, bg mix NEW
    f.bus.write32(0xF0008140, 0x0000A000);      // pixel control: fg mix always
    f.bus.write32(0xF000AAE8, 0xFFFFFFFF);      // write mask
    f.bus.write32(0xF0008148, (4u << 16) | 3u); // width-1, height-1
    f.bus.write32(0xF0008100, (10u << 16) | 20u);
    f.bus.write16(0xF0008118, 0x40B1);          // rectangle fill, +x +y, X major
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 5; ++x)
            CHECK_EQ(f.s3.read_vram8(u32((20 + y) * 640 + 10 + x)), 0x11);
    CHECK_EQ(f.s3.read_vram8(20 * 640 + 15), 0x00);
    CHECK_EQ(f.bus.read16(0xF0009AE8) & 0x0400, 0x0400); // engine idle, FIFO empty

    // BitBLT the same rectangle to (100,50).
    f.bus.write16(0xF000BAE8, 0x0067);          // source = display memory, NEW
    f.bus.write32(0xF0008100, (10u << 16) | 20u);
    f.bus.write32(0xF0008108, (100u << 16) | 50u);
    f.bus.write32(0xF0008148, (4u << 16) | 3u);
    f.bus.write16(0xF0008118, 0xC0B1);
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 5; ++x)
            CHECK_EQ(f.s3.read_vram8(u32((50 + y) * 640 + 100 + x)), 0x11);

    // Pattern fill: 8x8 checkerboard tiled into a 16x16 destination.
    const u32 pb = 100u * 640u + 200u;
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x)
            f.s3.write_vram8(pb + u32(y * 640 + x), u8(((x + y) & 1) ? 0x33 : 0x44));
    f.bus.write16(0xF000BAE8, 0x0067);
    f.bus.write32(0xF0008100, (200u << 16) | 100u);  // pattern origin
    f.bus.write32(0xF0008108, (300u << 16) | 200u);  // destination
    f.bus.write32(0xF0008148, (15u << 16) | 15u);
    f.bus.write16(0xF0008118, 0xE0B1);               // PatBLT
    for (int y = 0; y < 16; ++y)
        for (int x = 0; x < 16; ++x) {
            const u8 want = u8((((x & 7) + (y & 7)) & 1) ? 0x33 : 0x44);
            CHECK_EQ(f.s3.read_vram8(u32((200 + y) * 640 + 300 + x)), want);
        }
}

namespace {

struct Copy8 {
    int stride = 640;
    int sx = 5, sy = 12, dx = 25, dy = 15;
    int width = 17, height = 4;
    u16 cmd = 0xC0B1;
    u32 src_mb = 0, dst_mb = 0;
    bool legacy_bases = false;
    int clip_l = 0, clip_t = 0, clip_r = 4095, clip_b = 4095;
    u32 rd_mask = 0xFFFFFFFFu, wrt_mask = 0xFFFFFFFFu;
    u16 misc = 0;
    u8 key = 0;
};

// Reference SRCCOPY visits pixels in command order. Read from the *updated*
// backing store so overlapping rows/columns can propagate previous writes.
void check_copy8(const char* name, const Copy8& c) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    f.crtc(0x13, u8(c.stride / 8));
    f.crtc(0x51, u8(((c.stride / 8) >> 8) << 4));
    std::vector<u8> expected(f.s3.vram_size());
    for (u32 i = 0; i < expected.size(); ++i) {
        // Vary page, row and column so accidental aliases are visible.
        expected[i] = u8((i >> 20) * 31u + (i >> 8) * 17u + i * 13u);
        f.s3.write_vram8(i, expected[i]);
    }

    const int xstep = (c.cmd & 0x20) ? 1 : -1;
    const int ystep = (c.cmd & 0x80) ? 1 : -1;
    for (int j = 0; j < c.height; ++j) {
        const int sy = c.sy + j * ystep, dy = c.dy + j * ystep;
        for (int i = 0; i < c.width; ++i) {
            const int sx = c.sx + i * xstep, dx = c.dx + i * xstep;
            const bool inside = dx >= c.clip_l && dx <= c.clip_r &&
                                dy >= c.clip_t && dy <= c.clip_b;
            if (inside == bool(c.misc & 0x20)) continue;
            const u32 src = c.src_mb * MB + u32(sy * c.stride + sx);
            const u32 dst = c.dst_mb * MB + u32(dy * c.stride + dx);
            const u8 color = sx >= 0 && sy >= 0 && src < expected.size()
                           ? u8(expected[src] & c.rd_mask) : 0;
            if (dst >= expected.size()) continue;
            if ((c.misc & 0x100) && ((color == c.key) != bool(c.misc & 0x80))) continue;
            expected[dst] = u8((expected[dst] & ~c.wrt_mask) | (color & c.wrt_mask));
        }
    }

    f.bus.write32(0xF0008134, 0x00670007); // display memory, NEW
    f.bus.write32(0xF0008128, c.wrt_mask);
    f.bus.write32(0xF000812C, c.rd_mask);
    f.bus.write32(0xF0008130, c.key);
    f.bus.write32(0xF0008138, (u32(c.clip_l) << 16) | u32(c.clip_t));
    f.bus.write32(0xF000813C, (u32(c.clip_r) << 16) | u32(c.clip_b));
    const u32 base2 = c.legacy_bases ? 0 : (c.src_mb << 4) | c.dst_mb;
    const u32 base1 = c.legacy_bases ? (c.src_mb << 2) | c.dst_mb : 0;
    f.bus.write32(0xF0008140, (base2 << 16) | 0xA000u);
    f.bus.write16(0xF0008144, u16(c.misc | base1));
    const u32 source = (u32(c.sx) << 16) | u32(c.sy);
    const u32 dest = (u32(c.dx) << 16) | u32(c.dy);
    const u32 size = (u32(c.width - 1) << 16) | u32(c.height - 1);
    f.bus.write32(0xF0008100, source);
    f.bus.write32(0xF0008108, dest);
    f.bus.write32(0xF0008148, size);
    f.bus.write16(0xF0008118, c.cmd);
    CHECK_EQ(f.bus.read32(0xF0008100), source);
    CHECK_EQ(f.bus.read32(0xF0008108), dest);
    CHECK_EQ(f.bus.read32(0xF0008148), size);
    CHECK_EQ(f.bus.read16(0xF0009AE8) & 0x0400, 0x0400);
    for (u32 i = 0; i < expected.size(); ++i) {
        const u8 actual = f.s3.read_vram8(i);
        if (actual != expected[i]) {
            test::fail(__FILE__, __LINE__, std::format("{} at {:#x}: {} != {}",
                                                       name, i, actual, expected[i]));
            break;
        }
    }
}

} // namespace

TEST(s3_engine_blit8_rows_and_bases) {
    check_copy8("800x600", {.stride = 800, .sx = 0, .sy = 697, .dx = 0, .dy = 0,
                            .width = 800, .height = 600, .clip_r = 799});
    check_copy8("adjacent unaligned rows", {.sy = 12, .dx = 22, .dy = 12});
    check_copy8("extended bases", {.stride = 1024, .src_mb = 2, .dst_mb = 1});
    check_copy8("legacy bases", {.stride = 768, .src_mb = 1, .dst_mb = 3, .legacy_bases = true});
    check_copy8("low-byte full masks", {.rd_mask = 0xFF, .wrt_mask = 0xFF});
    check_copy8("clip edges inclusive", {.clip_l = 25, .clip_t = 15, .clip_r = 41, .clip_b = 18});
}

TEST(s3_engine_blit8_overlap_order) {
    check_copy8("forward horizontal overlap", {.dx = 8, .dy = 12});
    check_copy8("reverse-safe horizontal overlap", {.sx = 24, .dx = 27, .dy = 12, .cmd = 0xC091});
    check_copy8("reverse horizontal propagation", {.sx = 27, .dx = 24, .dy = 12, .cmd = 0xC091});
    check_copy8("forward row propagation", {.dx = 5, .dy = 13});
    check_copy8("forward rows above", {.dx = 5, .dy = 11});
    check_copy8("reverse rows below", {.dx = 5, .dy = 13, .cmd = 0xC031});
    check_copy8("both axes reverse", {.sx = 26, .dx = 23, .dy = 11, .cmd = 0xC011});
    check_copy8("rows alias across bases", {.stride = 512, .sy = 2047, .dx = 5, .dy = 0, .dst_mb = 1});
    check_copy8("columns alias across bases", {.stride = 512, .sy = 2048, .dx = 8, .dy = 0, .dst_mb = 1});
    check_copy8("identical physical range", {.stride = 512, .sy = 2048, .dx = 5, .dy = 0, .dst_mb = 1});
    check_copy8("stride smaller than copy width", {.stride = 8, .sy = 1, .dx = 5, .dy = 4});
}

TEST(s3_engine_blit8_clip_masks_key_and_bounds) {
    check_copy8("partial clip", {.clip_l = 27, .clip_t = 16, .clip_r = 38, .clip_b = 17});
    check_copy8("inverted clip", {.clip_l = 27, .clip_t = 16, .clip_r = 38, .clip_b = 17, .misc = 0x20});
    check_copy8("read mask", {.rd_mask = 0xF0});
    check_copy8("write mask", {.wrt_mask = 0x0F});
    // The source at (5,12) has colour 0x3F with the pattern above.
    check_copy8("key excludes matches", {.misc = 0x100, .key = 0x3F});
    check_copy8("key includes matches", {.misc = 0x180, .key = 0x3F});
    check_copy8("source outside VRAM", {.stride = 2048, .sx = 2040, .sy = 1535, .src_mb = 1});
    check_copy8("destination outside VRAM", {.stride = 2048, .dx = 2040, .dy = 1535, .dst_mb = 1});
    check_copy8("last source byte", {.stride = 2048, .sx = 2040, .sy = 1535,
                                    .width = 8, .height = 1, .src_mb = 1});
    check_copy8("last destination byte", {.stride = 2048, .dx = 2040, .dy = 1535,
                                         .width = 8, .height = 1, .dst_mb = 1});
    check_copy8("negative coordinates", {.sx = 1, .sy = 1, .dx = 6, .dy = 1, .cmd = 0xC011});
}

TEST(s3_engine_blit8_keeps_pixel_stream) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    f.bus.write32(0xF0008120, 0xAA);            // background colour
    f.bus.write32(0xF0008134, 0x00670007);      // fg from VRAM, bg constant
    for (u32 x = 0; x < 8; ++x) f.s3.write_vram8(x, u8(0x10 + x));
    f.ww(0xE2E8, 0xA53C);                      // 00111100, then 10100101
    f.bus.write16(0xF0008140, 0xA080);          // stream selects foreground/background
    f.bus.write32(0xF0008100, 0);
    f.bus.write32(0xF0008108, 1);
    f.bus.write32(0xF0008148, 2u << 16);        // consume only first three bits
    f.bus.write16(0xF0008118, 0xC0B1);
    CHECK_EQ(f.s3.read_vram8(640), 0xAA);
    CHECK_EQ(f.s3.read_vram8(641), 0xAA);
    CHECK_EQ(f.s3.read_vram8(642), 0x12);

    f.bus.write16(0xF0008140, 0xA000);          // ordinary copy keeps partial byte
    f.bus.write32(0xF0008108, 2);
    f.bus.write32(0xF0008148, 7u << 16);
    f.bus.write16(0xF0008118, 0xC0B1);
    for (u32 x = 0; x < 8; ++x) CHECK_EQ(f.s3.read_vram8(1280 + x), 0x10 + x);

    f.bus.write16(0xF0008140, 0xA080);
    f.bus.write32(0xF0008108, 3);
    f.bus.write16(0xF0008118, 0xC0B1);          // remaining 11100, then 101
    const u8 want[] = {0x10, 0x11, 0x12, 0xAA, 0xAA, 0x15, 0xAA, 0x17};
    for (u32 x = 0; x < 8; ++x) CHECK_EQ(f.s3.read_vram8(1920 + x), want[x]);
}

TEST(s3_engine_blit8_other_mixes) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    f.s3.write_vram8(0, 0xFF);
    f.s3.write_vram8(1, 0x03);
    f.s3.write_vram8(640, 0x12);
    f.s3.write_vram8(641, 0x34);
    f.bus.write32(0xF0008120, 0x55);
    f.bus.write32(0xF0008124, 0xAA);
    f.bus.write32(0xF0008100, 0);
    f.bus.write32(0xF0008108, 1);
    f.bus.write32(0xF0008148, 1u << 16);
    f.bus.write32(0xF0008134, 0x00650007);      // display memory XOR dst
    f.bus.write16(0xF0008118, 0xC0B1);
    CHECK_EQ(f.s3.read_vram8(640), 0xED);
    CHECK_EQ(f.s3.read_vram8(641), 0x37);
    f.bus.write32(0xF0008134, 0x00270007);      // constant colour, NEW
    f.bus.write16(0xF0008118, 0xC0B1);
    CHECK_EQ(f.s3.read_vram8(640), 0xAA);
    CHECK_EQ(f.s3.read_vram8(641), 0xAA);
    f.bus.write32(0xF0008134, 0x00670007);      // display memory, NEW
    f.bus.write16(0xF0008140, 0xA0C0);          // source selects foreground/background
    f.bus.write16(0xF0008118, 0xC0B1);
    CHECK_EQ(f.s3.read_vram8(640), 0xFF);
    CHECK_EQ(f.s3.read_vram8(641), 0x55);
}

TEST(s3_engine_blit16_direct_copy) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(16);
    const u8 pixels[] = {0x12, 0x34, 0x56, 0x78};
    for (u32 i = 0; i < 4; ++i) f.s3.write_vram8(2 + i, pixels[i]);
    f.bus.write32(0xF0008134, 0x00670007);
    f.bus.write32(0xF0008100, 1u << 16);
    f.bus.write32(0xF0008108, (3u << 16) | 1);
    f.bus.write32(0xF0008148, 1u << 16);
    f.bus.write16(0xF0008118, 0xC0B1);
    for (u32 i = 0; i < 4; ++i) CHECK_EQ(f.s3.read_vram8(1286 + i), pixels[i]);
}

TEST(s3_engine_blit8_updates_frame) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    f.dac(1, 63, 0, 0);
    f.dac(2, 0, 63, 0);
    f.s3.write_vram8(MB + 5, 1);
    f.s3.write_vram8(MB + 6, 2);
    f.bus.write32(0xF0008134, 0x00670007);
    f.bus.write32(0xF0008140, 0x0010A000);      // source base 1 MiB
    f.bus.write32(0xF0008100, 5u << 16);
    f.bus.write32(0xF0008108, (7u << 16) | 1);
    f.bus.write32(0xF0008148, 1u << 16);
    const VideoFrame before = f.s3.frame();      // clear dirty flag before blit
    CHECK_EQ(before.pixels[before.stride + 7], 0u);
    f.bus.write16(0xF0008118, 0xC0B1);
    const VideoFrame after = f.s3.frame();       // no tick needed to see new pixels
    CHECK_EQ(after.pixels[after.stride + 7], 0x00FF0000u);
    CHECK_EQ(after.pixels[after.stride + 8], 0x0000FF00u);
}

TEST(s3_engine_lines_and_short_stroke) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.bus.write32(0xF000A6E8, 0x00000055);
    f.bus.write16(0xF000BAE8, 0x0027);          // foreground colour, NEW
    f.bus.write32(0xF0008140, 0x0000A000);

    // Horizontal Bresenham line: MIN=0, MAX=9.
    f.bus.write32(0xF0008100, (10u << 16) | 60u);
    f.ww(0x8AE8, 0);                            // axial = 2*MIN = 0
    f.ww(0x8EE8, u16(-18 & 0x3FFF));            // diagonal = 2*(MIN-MAX)
    f.ww(0x92E8, u16(-9 & 0x3FFF));             // error = 2*MIN - MAX
    f.ww(0x96E8, 9);                            // major count - 1
    f.ww(0x9AE8, 0x2031);
    for (int x = 10; x < 20; ++x) CHECK_EQ(f.s3.read_vram8(u32(60 * 640 + x)), 0x55);
    CHECK_EQ(f.s3.read_vram8(60 * 640 + 20), 0x00);

    // 45 degree line: MIN=MAX=9, axial=18, diagonal=0, error=9.
    f.bus.write32(0xF0008100, (10u << 16) | 80u);
    f.ww(0x8AE8, 18);
    f.ww(0x8EE8, 0);
    f.ww(0x92E8, 9);
    f.ww(0x96E8, 9);
    f.ww(0x9AE8, 0x20B1);
    for (int i = 0; i < 10; ++i)
        CHECK_EQ(f.s3.read_vram8(u32((80 + i) * 640 + 10 + i)), 0x55);

    // Shallow slope: dx=4, dy=2, so MIN=2, MAX=4, axial=4, diagonal=-4,
    // initial error = 0 (positive X).  The diagonal step is taken only when
    // the error term becomes positive.
    f.bus.write32(0xF0008100, (10u << 16) | 120u);
    f.ww(0x8AE8, 4);
    f.ww(0x8EE8, u16(-4 & 0x3FFF));
    f.ww(0x92E8, 0);
    f.ww(0x96E8, 4);
    f.ww(0x9AE8, 0x20B1);
    CHECK_EQ(f.s3.read_vram8(u32(120 * 640 + 10)), 0x55);
    CHECK_EQ(f.s3.read_vram8(u32(120 * 640 + 11)), 0x55);
    CHECK_EQ(f.s3.read_vram8(u32(121 * 640 + 12)), 0x55);
    CHECK_EQ(f.s3.read_vram8(u32(121 * 640 + 13)), 0x55);
    CHECK_EQ(f.s3.read_vram8(u32(122 * 640 + 14)), 0x55);

    // Short stroke vector: direction 0 (right), draw, length 6.  A NOP
    // command with BYTE SWP set selects the low register byte first (18-15).
    f.bus.write32(0xF0008100, (10u << 16) | 100u);
    f.ww(0x9AE8, 0x1011);               // NOP, byte swap, draw enabled
    f.ww(0x9EE8, 0x0015);
    for (int x = 10; x < 16; ++x) CHECK_EQ(f.s3.read_vram8(u32(100 * 640 + x)), 0x55);
}

TEST(s3_engine_image_transfer_from_cpu) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.bus.write16(0xF000BAE8, 0x0047);          // CPU data source, NEW
    f.bus.write32(0xF0008140, 0x0000A000);
    f.bus.write32(0xF0008100, (50u << 16) | 40u);
    f.bus.write32(0xF0008148, (3u << 16) | 2u); // 4x3 image
    f.bus.write16(0xF0008118, 0x4171);          // rectangle + wait for CPU data
    // The A0000-A7FFF MMIO region is the image data port.
    f.bus.write32(0xF0000000, 0x44332211);
    f.bus.write32(0xF0000004, 0x88776655);
    f.bus.write32(0xF0000008, 0xCCBBAA99);
    f.bus.write8(0xF000000C, 0xDD);
    const u8 expect[12] = { 0x11,0x22,0x33,0x44,0x55,0x66,0x77,0x88,0x99,0xAA,0xBB,0xCC };
    for (int i = 0; i < 12; ++i) {
        const int x = i % 4, y = i / 4;
        CHECK_EQ(f.s3.read_vram8(u32((40 + y) * 640 + 50 + x)), expect[i]);
    }
}

TEST(s3_tick_and_frame_serial) {
    ScopedPacing pacing(nullptr);
    Fix f;
    f.s3.set_mode13h();
    const u64 f0 = f.s3.frames();
    const u64 per = (100ull * 1000000ull) / 60ull;
    f.s3.tick(per);
    CHECK_EQ(f.s3.frames(), f0 + 1);
    const VideoFrame a = f.s3.frame();
    CHECK_EQ(a.serial, f0 + 1);
    f.s3.tick(per * 3);
    CHECK_EQ(f.s3.frames(), f0 + 4);
}

TEST(s3_pacing_period_and_irq) {
    const char* values[] = {nullptr, "1", "0",
#ifndef _WIN32
        "", // The Windows CRT removes the variable for an empty value.
#endif
    };
    for (const char* value : values) {
        ScopedPacing pacing(value);
        const auto period = [value](double hz) { return u64(100.0e6 / (value ? hz : 60.0)); };
        bool irq = false;
        Fix f;
        const u64 text_period = period(28322000.0 / (100 * 9 * 449));
        CHECK_EQ(f.s3.frame_cycles(), text_period);
        f.s3.set_mode13h();
        CHECK_EQ(f.s3.frame_cycles(), period(25175000.0 / (100 * 8 * 449)));
        f.crtc(0x11, 0x00);
        f.crtc(0x00, 0x6B); // 112 characters per line
        CHECK_EQ(f.s3.frame_cycles(), period(25175000.0 / (112 * 8 * 449)));
        f.s3.set_irq([&](int, bool level) { irq = level; });
        f.s3.set_interrupt_line(11);
        f.unlock();
        f.crtc(0x32, 0x10);
        f.crtc(0x11, 0x10);
        f.seq(0x08, 0x06);
        f.seq(0x12, 0x22);
        f.seq(0x13, 34);
        f.w(0x3C2, 0x2F);
        const u64 pll_period = period((36.0 * 14318180.0 / 8) / (112 * 8 * 449));
        f.s3.tick(pll_period - 1);
        CHECK_EQ(f.s3.frames(), 0u);
        CHECK(!irq);
        f.s3.tick(1);
        CHECK_EQ(f.s3.frames(), 1u);
        CHECK(irq);
        CHECK_EQ(f.s3.frame_cycles(), pll_period);
        f.s3.reset();
        CHECK_EQ(f.s3.frame_cycles(), text_period);
    }
}

TEST(s3_pacing_is_selected_per_card_at_construction) {
    ScopedPacing pacing(nullptr);
    Fix fixed;
    ScopedPacing::set("0");
    Fix crtc;
    const u64 fixed_cycles = 100000000 / 60;
    const u64 crtc_cycles = u64(100.0e6 / (28322000.0 / (100 * 9 * 449)));
    fixed.s3.tick(fixed_cycles - 1);
    CHECK_EQ(fixed.s3.frames(), 0u);
    fixed.s3.reset();
    CHECK_EQ(fixed.s3.frame_cycles(), fixed_cycles);
    ScopedPacing::set(nullptr);
    crtc.s3.tick(crtc_cycles);
    CHECK_EQ(crtc.s3.frames(), 1u);
    crtc.s3.reset();
    CHECK_EQ(crtc.s3.frame_cycles(), crtc_cycles);
}

TEST(s3_pacing_snapshot_keeps_destination_clock_and_saved_phase) {
    struct Files {
        std::filesystem::path dir = std::filesystem::path("temp") /
            std::format("s3-pacing-{}", std::chrono::steady_clock::now().time_since_epoch().count());
        Files() {
            if (!std::filesystem::create_directories(dir)) throw Error("S3 test directory exists");
        }
        ~Files() {
            std::error_code ec;
            std::filesystem::remove_all(dir, ec);
        }
    } files;
    SystemConfig cfg;
    cfg.firmware.bios_path = (files.dir / "bios.bin").string();
    // No instructions execute in this fixture.
    write_file(cfg.firmware.bios_path, std::vector<u8>(0x10000, 0xff));
    cfg.memory.size_mb = 16;
    cfg.video.voodoo_enabled = cfg.audio.enabled = false;
    cfg.sched_mhz = 100;
    const auto path = (files.dir / "state.obx").string();
    constexpr u64 phase = 12345;
    for (bool use_crtc : {false, true}) {
        ScopedPacing pacing(use_crtc ? "1" : nullptr);
        Machine source(cfg);
        source.s3().set_mode13h();
        source.s3().tick(phase);
        source.save_state(path);
        const auto check_load = [&](Machine& m, bool crtc) {
            m.load_state(path);
            const u64 cycles = u64(100.0e6 / (crtc ? 25175000.0 / (100 * 8 * 449) : 60.0));
            m.s3().tick(cycles - phase - 1);
            CHECK_EQ(m.s3().frames(), 0u);
            m.s3().tick(1);
            CHECK_EQ(m.s3().frames(), 1u);
            CHECK_EQ(m.s3().frame_cycles(), cycles);
        };
        source.s3().reset();
        check_load(source, use_crtc);
        ScopedPacing::set(use_crtc ? nullptr : "1");
        Machine target(cfg);
        ScopedPacing::set(use_crtc ? "1" : nullptr);
        check_load(target, !use_crtc);
    }
}

// ---------------------------------------------------------------------------
// Linear S3 modes at 640x480
// ---------------------------------------------------------------------------

TEST(s3_linear_modes_8_15_16_24_32) {
    Fix f;
    f.set_bar_windows();
    f.dac(5, 63, 0, 0);

    f.linear_mode(8);
    (void)f.s3.frame();
    CHECK_EQ(f.s3.width(), 640);
    CHECK_EQ(f.s3.height(), 480);
    f.s3.put_pixel(10, 20, 0x00FF0000);
    CHECK_EQ(f.s3.pixel(10, 20), 0x00FF0000u);
    CHECK_EQ(f.s3.read_vram8(u32(20 * 640 + 10)), 5);

    f.linear_mode(15);
    (void)f.s3.frame();
    CHECK_EQ(f.s3.width(), 640);
    f.s3.put_pixel(10, 20, 0x00FF0000);
    CHECK_EQ(f.s3.pixel(10, 20), 0x00FF0000u);
    CHECK_EQ(f.s3.read_vram8(u32(20 * 1280 + 10 * 2)), 0x00);
    CHECK_EQ(f.s3.read_vram8(u32(20 * 1280 + 10 * 2 + 1)), 0x7C);

    f.linear_mode(16);
    (void)f.s3.frame();
    f.s3.put_pixel(10, 20, 0x00FF0000);
    CHECK_EQ(f.s3.pixel(10, 20), 0x00FF0000u);
    CHECK_EQ(f.s3.read_vram8(u32(20 * 1280 + 10 * 2)), 0x00);
    CHECK_EQ(f.s3.read_vram8(u32(20 * 1280 + 10 * 2 + 1)), 0xF8);

    f.linear_mode(24);
    (void)f.s3.frame();
    f.s3.put_pixel(10, 20, 0x00FF0000);
    CHECK_EQ(f.s3.pixel(10, 20), 0x00FF0000u);
    const u32 a24 = u32(20 * 1920 + 10 * 3);
    CHECK_EQ(f.s3.read_vram8(a24), 0x00);
    CHECK_EQ(f.s3.read_vram8(a24 + 1), 0x00);
    CHECK_EQ(f.s3.read_vram8(a24 + 2), 0xFF);

    f.linear_mode(32);
    (void)f.s3.frame();
    f.s3.put_pixel(10, 20, 0x00123456);
    CHECK_EQ(f.s3.pixel(10, 20), 0x00123456u);
    const u32 a32 = u32(20 * 2560 + 10 * 4);
    CHECK_EQ(f.s3.read_vram8(a32), 0x56);
    CHECK_EQ(f.s3.read_vram8(a32 + 1), 0x34);
    CHECK_EQ(f.s3.read_vram8(a32 + 2), 0x12);
}

TEST(s3_high_color_vbe_scanout_and_timing) {
    // The Trio64 option ROM programs these horizontal timings and pitches
    // for VBE modes 110h/111h and 113h/114h respectively. The vertical totals
    // and PLL frequencies are representative of the observed refresh rates.
    struct Timing {
        int width, height, htotal, vtotal;
        u8 cr0, cr1, cr6, cr7, cr13, cr17, cr50, cr5d, sr12, sr13;
    };
    constexpr Timing timings[] = {
        {640, 480, 199, 525, 0xC2, 0x9F, 0x0B, 0x3E, 0xA0, 0xAB, 0x50, 0x00, 0x20, 5},
        {800, 600, 264, 628, 0x03, 0xC7, 0x72, 0x70, 0xC8, 0xA3, 0x92, 0x01, 0x0E, 43},
    };
    for (const auto& t : timings) {
        for (int bpp : {15, 16}) {
            Fix f;
            f.linear_mode(bpp, t.cr1, t.height - 1, t.cr7);
            f.crtc(0x00, t.cr0);
            f.crtc(0x06, t.cr6);
            f.crtc(0x09, 0x40);
            f.crtc(0x13, t.cr13);
            f.crtc(0x17, t.cr17);
            f.crtc(0x18, 0xFF);
            f.crtc(0x50, t.cr50);
            f.crtc(0x5D, t.cr5d);
            f.seq(0x08, 0x06);
            f.seq(0x12, t.sr12);
            f.seq(0x13, t.sr13);
            f.w(0x3C2, 0x0F); // DCLK PLL

            const double expected_hz = f.s3.dclk_hz() / (double(t.htotal) * 4.0 * t.vtotal);
            CHECK(expected_hz > 59.0 && expected_hz < 61.0);
            CHECK(std::abs(f.s3.refresh_hz() - expected_hz) < 0.001);
            const double pacing_hz = std::getenv("OLDBOX_S3_CRTC_PACING") ? expected_hz : 60.0;
            const u64 expected_cycles = u64(100.0e6 / pacing_hz);
            CHECK_EQ(f.s3.frame_cycles(), expected_cycles);

            // Each scanline uses CR13*8 bytes; the renderer must stop at its
            // active display end instead of exposing the next row alongside it.
            const int rows[] = {0, 1, t.height - 1, t.height};
            const u16 native[] = {0x001F, u16(bpp == 15 ? 0x7C00 : 0xF800),
                                  u16(bpp == 15 ? 0x03E0 : 0x07E0), 0x001F};
            const u32 rgb[] = {0x0000FF, 0xFF0000, 0x00FF00};
            const u32 pitch = u32(t.cr13) * 8;
            for (int i = 0; i < 4; ++i) {
                for (int x = 0; x < t.width; ++x) {
                    const u32 addr = u32(rows[i]) * pitch + u32(x) * 2;
                    f.s3.write_vram8(addr, u8(native[i]));
                    f.s3.write_vram8(addr + 1, u8(native[i] >> 8));
                }
            }
            const VideoFrame frame = f.s3.frame();
            CHECK_EQ(f.s3.width(), t.width);
            CHECK_EQ(frame.width, t.width);
            CHECK_EQ(frame.height, t.height);
            CHECK_EQ(frame.stride, t.width);
            for (int i = 0; i < 3; ++i) {
                if (rows[i] >= frame.height) continue;
                const u32* row = frame.pixels + std::size_t(rows[i]) * frame.stride;
                CHECK(std::all_of(row, row + frame.width, [&](u32 pixel) { return pixel == rgb[i]; }));
            }

            // Verify tick uses the same period as frame_cycles(), including
            // when this test runs with register-derived CRTC pacing enabled.
            const u64 before = f.s3.frames();
            f.s3.tick(expected_cycles - 1);
            CHECK_EQ(f.s3.frames(), before);
            f.s3.tick(1);
            CHECK_EQ(f.s3.frames(), before + 1);
            CHECK_EQ(f.s3.frame().serial, before + 1);
            f.s3.tick(2 * expected_cycles);
            CHECK_EQ(f.s3.frames(), before + 3);
        }
    }
}

TEST(s3_high_color_timing_controls) {
    Fix f;
    f.linear_mode(16, 0x9F, 479, 0x3E);
    f.crtc(0x00, 0xC2);
    f.crtc(0x06, 0x0B);
    f.crtc(0x50, 0x50);
    const double high_color_hz = f.s3.dclk_hz() / (199.0 * 4 * 525);
    CHECK_EQ(f.s3.width(), 640);
    CHECK(std::abs(f.s3.refresh_hz() - high_color_hz) < 0.001);

    // HCTR X2 independently doubles the horizontal timing and active width.
    f.crtc(0x43, 0x80);
    CHECK_EQ(f.s3.width(), 1280);
    CHECK(std::abs(f.s3.refresh_hz() - high_color_hz / 2) < 0.001);
    f.crtc(0x43, 0x00);

    // An actual wide high-color mode can also use the ninth CRTC count bit.
    f.crtc(0x00, 0x8B);
    f.crtc(0x01, 0x3F);
    f.crtc(0x5D, 0x03);
    f.crtc(0x50, 0xD0); // graphics-engine width 1280, 2 bytes per pixel
    f.crtc(0x13, 0x40);
    f.crtc(0x51, 0x10); // pitch = 2560 bytes
    CHECK_EQ(f.s3.width(), 1280);
    CHECK(std::abs(f.s3.refresh_hz() - f.s3.dclk_hz() / (400.0 * 4 * 525)) < 0.001);
    f.s3.write_vram8(2559, 0xF8);
    f.s3.write_vram8(2560, 0x1F);
    CHECK_EQ(f.s3.pixel(1279, 0), 0x00FF0000u);
    CHECK_EQ(f.s3.pixel(0, 1), 0x000000FFu);

    // Deliberately allow overlapping rows: pitch does not limit active width.
    f.crtc(0x13, 0xA0);
    f.crtc(0x51, 0x00);
    f.s3.write_vram8(1280, 0x1F);
    CHECK_EQ(f.s3.width(), 1280);
    CHECK_EQ(f.s3.pixel(640, 0), 0x000000FFu);
    CHECK_EQ(f.s3.pixel(0, 1), 0x000000FFu);

    // CR67 alone is insufficient. Preserve the pre-existing interpretation
    // of a synthetic 16-bit DAC mode whose CR50 specifies one-byte pixels.
    f.crtc(0x00, 0xC2);
    f.crtc(0x01, 0x9F);
    f.crtc(0x5D, 0x00);
    f.crtc(0x50, 0x40);
    CHECK_EQ(f.s3.width(), 1280);
    CHECK(std::abs(f.s3.refresh_hz() - high_color_hz / 2) < 0.001);

    // Ordinary 8- and 32-bit enhanced modes retain eight dots per character.
    f.crtc(0x00, 0x5F);
    f.crtc(0x01, 0x4F);
    const double normal_hz = f.s3.dclk_hz() / (100.0 * 8 * 525);
    f.crtc(0x67, 0x00);
    CHECK_EQ(f.s3.width(), 640);
    CHECK(std::abs(f.s3.refresh_hz() - normal_hz) < 0.001);
    f.crtc(0x50, 0x70);
    f.crtc(0x67, 0xD0);
    CHECK_EQ(f.s3.width(), 640);
    CHECK(std::abs(f.s3.refresh_hz() - normal_hz) < 0.001);
}

TEST(s3_crtc_timing_derivation) {
    Fix f;
    f.unlock();
    f.crtc(0x11, 0x00);
    f.crtc(0x31, 0x09);
    f.crtc(0x3A, 0x15);
    f.crtc(0x50, 0x00);
    f.crtc(0x67, 0x00);
    f.crtc(0x09, 0x00);
    f.w(0x4AE8, 0x31);
    f.seq(0x01, 0x01);
    f.seq(0x04, 0x0E);
    f.attr(0x10, 0x01);
    f.dac(5, 63, 0, 0);

    // 800x600
    f.crtc(0x01, 99);
    f.crtc(0x13, 100);                 // pitch = 100*8 = 800
    f.crtc(0x12, 0x57);
    f.crtc(0x07, 0x40);                // VDE bit 9
    (void)f.s3.frame();
    CHECK_EQ(f.s3.width(), 800);
    CHECK_EQ(f.s3.height(), 600);
    f.s3.put_pixel(100, 200, 0x00FF0000);
    CHECK_EQ(f.s3.pixel(100, 200), 0x00FF0000u);

    // 1024x768
    f.crtc(0x01, 127);
    f.crtc(0x13, 128);                 // pitch = 128*8 = 1024
    f.crtc(0x12, 0xFF);
    f.crtc(0x07, 0x40);
    (void)f.s3.frame();
    CHECK_EQ(f.s3.width(), 1024);
    CHECK_EQ(f.s3.height(), 768);
    f.s3.put_pixel(500, 400, 0x00FF0000);
    CHECK_EQ(f.s3.pixel(500, 400), 0x00FF0000u);

    // 640x480
    f.crtc(0x01, 79);
    f.crtc(0x13, 80);
    f.crtc(0x12, 0xDF);
    f.crtc(0x07, 0x1E);
    (void)f.s3.frame();
    CHECK_EQ(f.s3.width(), 640);
    CHECK_EQ(f.s3.height(), 480);
}

TEST(s3_attribute_palette_table_is_committed_atomically) {
    Fix f;
    f.s3.set_text_mode();
    f.bus.write8(0xB8000, 0xDB);   // full block, so pixel (0,0) is foreground
    f.bus.write8(0xB8001, 0x05);
    const VideoFrame before = f.s3.frame();
    const u32 old_color = before.pixels[0];
    CHECK_EQ(old_color, 0x00AA00AAu); // default EGA attribute 5 -> DAC 5

    // The BIOS writes AR00..AR0F one register at a time.  Half a table must
    // not be rendered: a frame between AR07 and AR08 keeps the old palette.
    for (u8 i = 0; i < 8; ++i) f.attr(i, u8(i == 5 ? 6 : i));
    const VideoFrame partial = f.s3.frame();
    CHECK_EQ(partial.pixels[0], old_color);

    for (u8 i = 8; i < 16; ++i) f.attr(i, u8(i == 5 ? 6 : i));
    const VideoFrame after = f.s3.frame();
    CHECK_EQ(after.pixels[0], 0x00AA5500u); // complete table: color 5 -> DAC 6 (brown)

    // A lone register write is not a table burst; it becomes visible on the
    // next render after the burst is idle.
    f.attr(5, 12);
    (void)f.s3.frame();                  // burst idle -> flush
    const VideoFrame lone = f.s3.frame();
    CHECK_EQ(lone.pixels[0], 0x00FF5555u);
}

TEST(s3_reset_restores_power_on_mode_and_palette) {
    Fix f;
    f.s3.set_mode13h();
    f.dac(5, 63, 0, 0);
    f.s3.reset();
    // Reset must not leave the previous mode/frame or a half-written palette.
    CHECK_EQ(f.s3.width(), 720);
    CHECK_EQ(f.s3.height(), 400);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00000000u);
    f.w(0x3C8, 5);
    CHECK_EQ(f.r(0x3C9), 42); // EGA DAC entry 5 is back at R=42
    CHECK_EQ(f.r(0x3C9), 0);
    CHECK_EQ(f.r(0x3C9), 42);
    f.w(0x3C0, 0x05);
    CHECK_EQ(f.r(0x3C1), 0x05u); // power-on attribute palette is identity
}

// Dangerous Dave 2 keeps its two 320x200 pages in the same 64K VGA window and
// vertical scrolling walks the display start past 0xFFFF.  The CRTC address
// counter is only 16 bits wide (CR69 has no extension bits here), so the rows
// after the boundary wrap to the start of the *same* plane.  The renderer used
// to keep counting into the next plane, which mixed two different pages into
// one frame and looked like a flickering palette during vertical scrolling.
TEST(s3_planar_display_address_wraps_at_64k) {
    Fix f;
    f.mode12h();
    f.crtc(0x11, 0x00);
    f.crtc(0x0C, 0xF0);                  // display start 0xF000
    f.crtc(0x0D, 0x00);
    f.crtc(0x17, 0xCC);                  // byte address mode
    f.dac(1, 63, 0, 0);                  // index 1 = red
    f.dac(2, 0, 63, 0);                  // index 2 = green
    // Row 52 starts at 0xF000 + 52*80 = 0x10040, i.e. wrapped byte 0x0040.
    // Plane 0 is clear there, plane 1 is set: the correct pixel is index 2.
    f.seq(0x02, 0x01);
    f.bus.write8(0xA0000 + 0x0040, 0x00);
    f.seq(0x02, 0x02);
    f.bus.write8(0xA0000 + 0x0040, 0xFF);
    f.seq(0x02, 0x0F);
    CHECK_EQ(f.s3.pixel(0, 52), 0x0000FF00u);
    // Row 51 is still below the boundary and must stay empty.
    CHECK_EQ(f.s3.pixel(0, 51), 0x00000000u);
}

// AR13 (horizontal pixel panning) shifts the fetched display data left.  DD2
// scrolls with CRTC start = pixel/8 and AR13 = pixel%8; the renderer must
// apply the sub-byte shift or the picture moves in 8-pixel jerks and the
// pre-compensated AMMO panel jumps by one pixel on every pan change.
TEST(s3_attribute_pixel_pan_shifts_planar_output) {
    Fix f;
    f.mode12h();
    f.crtc(0x11, 0x00);
    f.crtc(0x0C, 0x00);
    f.crtc(0x0D, 0x00);
    f.crtc(0x17, 0xCC);                  // byte address mode
    f.seq(0x02, 0x01);                   // plane 0
    f.bus.write8(0xA0000, 0xFF);         // memory pixels 0..7
    f.bus.write8(0xA0001, 0x80);         // memory pixel 8
    f.seq(0x02, 0x0F);
    CHECK_EQ(f.s3.pixel(7, 0), 0x000000AAu);   // pan 0: pixel 7 is set
    f.attr(0x13, 0x01);                         // shift left by one pixel
    CHECK_EQ(f.s3.pixel(0, 0), 0x000000AAu);   // screen 0 = memory 1
    CHECK_EQ(f.s3.pixel(6, 0), 0x000000AAu);   // screen 6 = memory 7
    CHECK_EQ(f.s3.pixel(7, 0), 0x000000AAu);   // screen 7 = memory 8 (next byte)
    f.bus.write8(0xA0001, 0x00);
    CHECK_EQ(f.s3.pixel(7, 0), 0x00000000u);   // and it really is the next byte
    f.attr(0x13, 0x00);
}

// In 9-dot text the H_PX_PAN encoding is rotated: AR13=0 shifts by one dot,
// AR13=8 shifts by zero, AR13=7 by eight.  The VGA BIOS writes AR13=8 for
// mode 3; treating it as an 8-pixel shift dropped the first character of
// every line (the FreeDOS prompt showed "ARRANTY" / "reeCom").
TEST(s3_nine_dot_text_pan_maps_eight_to_zero_shift) {
    Fix f;
    f.s3.set_text_mode();
    f.crtc(0x0A, 0x20);                  // cursor off
    // Cell 0 is blank, cell 1 is a solid block.  With zero pan the first
    // visible dot of cell 1 is at x=9; with a one-dot pan it is at x=8.
    f.bus.write8(0xB8000, 0x20); f.bus.write8(0xB8001, 0x0F);
    f.bus.write8(0xB8002, 0xDB); f.bus.write8(0xB8003, 0x0F);
    CHECK_EQ(f.s3.pixel(8, 0), 0x00000000u);
    CHECK_EQ(f.s3.pixel(9, 0), 0x00FFFFFFu);
    f.attr(0x13, 0x00);                  // 9-dot AR13=0 -> shift by one dot
    CHECK_EQ(f.s3.pixel(8, 0), 0x00FFFFFFu);
    f.attr(0x13, 0x08);                  // back to no shift
    CHECK_EQ(f.s3.pixel(8, 0), 0x00000000u);
}

TEST(s3_vesa_bank_window_selects_64k_page) {
    // VBE mode 0x103 (800x600x8) reports a 64 KiB granularity and a 64 KiB
    // window at A0000.  The S3 VBE BIOS programs the bank number into CR6A;
    // it selects the 64 KiB page of display memory exposed at A0000.
    Fix f;
    f.linear_mode(8);              // 8bpp, chain-4, CR31 CPU base enable
    f.crtc(0x01, 0x63);            // 100 character clocks -> 800 pixels
    f.crtc(0x12, 0x57);            // VDE 600 (bits 9-8 in CR7)
    f.crtc(0x07, 0x5C);
    f.crtc(0x13, 0x64);            // pitch 100 * 8 = 800 bytes
    f.crtc(0x09, 0x00);
    CHECK_EQ(f.s3.width(), 800);
    CHECK_EQ(f.s3.height(), 600);

    f.crtc(0x6A, 0x02);            // page 2 starts at VRAM 0x20000
    f.bus.write8(0xA0000 + 1234, 0x5A);
    CHECK_EQ(f.s3.read_vram8(0x20000 + 1234), 0x5A);
    CHECK_EQ(f.s3.read_vram8(1234), 0x00);

    f.crtc(0x6A, 0x03);            // page 3 starts at VRAM 0x30000
    CHECK_EQ(f.bus.read8(0xA0000 + 1234), 0x00);
    f.bus.write8(0xA0000 + 1234, 0xA5);
    CHECK_EQ(f.s3.read_vram8(0x30000 + 1234), 0xA5);
    CHECK_EQ(f.s3.read_vram8(0x20000 + 1234), 0x5A);
}

TEST(s3_planar_cpu_base_uses_16k_units) {
    // In planar modes the S3 VBE BIOS writes bank * 4 to CR6A, so the
    // register keeps its documented 16 KiB units.  The chain-4 conversion
    // above must not be applied here.
    Fix f;
    f.mode12h();
    f.unlock();
    f.crtc(0x31, 0x01);             // CPU base offset enabled, planar mapping
    f.crtc(0x6A, 0x02);             // 2 * 16 KiB = 0x8000
    f.seq(0x02, 0x01);              // plane 0
    f.bus.write8(0xA0000, 0xFF);
    CHECK_EQ(f.s3.read_vram8(0x8000), 0xFF);
    CHECK_EQ(f.s3.read_vram8(0x20000), 0x00);
}

// ---------------------------------------------------------------------------
// S3 register-set completeness (data book Sections 14-19)
// ---------------------------------------------------------------------------

TEST(s3_device_id_and_readonly_registers) {
    Fix f;
    // CR2D-CR3F are protected by CR38; CR2D/CR2E/CR2F are read-only.
    CHECK_EQ(f.crtcr(0x2D), 0x00);
    CHECK_EQ(f.crtcr(0x2E), 0x00);
    f.unlock();
    CHECK_EQ(f.crtcr(0x2D), 0x88);      // device ID high byte
    CHECK_EQ(f.crtcr(0x2E), 0x11);      // Trio64
    CHECK_EQ(f.crtcr(0x30), 0xE1);      // chip ID E, revision 1
    f.crtc(0x2D, 0x55);
    f.crtc(0x30, 0x55);
    CHECK_EQ(f.crtcr(0x2D), 0x88);
    CHECK_EQ(f.crtcr(0x30), 0xE1);
}

TEST(s3_cr22_latch_and_cr24_attribute_status) {
    Fix f;
    f.mode12h();
    f.crtc(0x11, 0x00);
    f.seq(0x04, 0x06);                 // sequential, odd/even off
    f.gfx(0x04, 0x02);                 // read plane 2
    f.seq(0x02, 0x04);                 // enable plane 2 writes
    f.bus.write8(0xA0000, 0xC3);
    f.seq(0x02, 0x0F);
    (void)f.bus.read8(0xA0000);        // load the latches
    CHECK_EQ(f.crtcr(0x22), 0xC3);     // GR4 selects the latch

    // CR24/CR26 return the attribute index, ENB PLT and inverted AFF.
    f.attr(0x12, 0x07);                // index write without bit 5
    const u8 st = f.crtcr(0x24);
    CHECK_EQ(int(st & 0x1F), 0x12);
    CHECK_EQ(int((st >> 5) & 1), 0);   // display access disabled
    CHECK_EQ(int((st >> 7) & 1), 1);   // AFF idle after index+data
}

TEST(s3_clock_synthesis_pll_and_refresh) {
    ScopedPacing pacing(nullptr);
    Fix f;
    f.seq(0x08, 0x06);                 // unlock SR9-SR18
    // DCLK PLL: M=34, N=2, R=1 -> 36*14.31818MHz / (4*2) = 64.43 MHz.
    f.seq(0x12, u8((1 << 5) | 2));
    f.seq(0x13, 34);
    f.w(0x3C2, 0x2F);                  // bits 3-2 = 11: use the DCLK PLL
    CHECK(f.s3.dclk_hz() > 64.0e6 && f.s3.dclk_hz() < 65.0e6);
    // MCLK PLL: M=8, N=0, R=0 -> 10*14.31818/2 = 71.59 MHz.
    f.seq(0x10, 0x00);
    f.seq(0x11, 8);
    CHECK(f.s3.mclk_hz() > 71.0e6 && f.s3.mclk_hz() < 72.0e6);

    // The reset mode (mode 3, 28.322 MHz, 100x449 char/line timing) has the
    // classic ~70 Hz VGA text refresh.
    f.s3.reset();
    CHECK(f.s3.refresh_hz() > 69.0 && f.s3.refresh_hz() < 71.0);
    // Host pacing stays at 60 Hz unless OLDBOX_S3_CRTC_PACING is set.
    CHECK_EQ(f.s3.frame_cycles(), (100ull * 1000000ull) / 60ull);
}

TEST(s3_input_status_registers) {
    Fix f;
    f.s3.set_monitor_sense(true);
    CHECK_EQ(int(f.r(0x3C2) & 0x10), 0x10);
    f.s3.set_monitor_sense(false);
    CHECK_EQ(int(f.r(0x3C2) & 0x10), 0);

    // Mode 3: phase 0 is active display, no VSYNC.
    f.s3.set_text_mode();
    const u8 s0 = f.r(0x3DA);
    CHECK_EQ(int(s0 & 0x04), 0x04);
    CHECK_EQ(int(s0 & 0x01), 0);
    CHECK_EQ(int(s0 & 0x08), 0);
    // 92% through the frame: vertical retrace active, display inactive.
    f.s3.tick(f.s3.frame_cycles() * 92 / 100);
    const u8 s1 = f.r(0x3DA);
    CHECK_EQ(int(s1 & 0x08), 0x08);
    CHECK_EQ(int(s1 & 0x01), 0x01);
    // A write to 3C0h loads only the index (AFF busy); reading 3?Ah resets
    // the attribute address flip-flop, which CR24 reports inverted.
    f.w(0x3C0, 0x12);
    CHECK_EQ(int(f.crtcr(0x24) & 0x80), 0x00);
    (void)f.r(0x3DA);
    CHECK_EQ(int(f.crtcr(0x24) & 0x80), 0x80);
}

TEST(s3_general_input_port_and_general_output_port) {
    Fix f;
    f.unlock();
    f.s3.set_general_input(0xA5);
    f.crtc(0x55, 0x04);                // ENB GIR
    CHECK_EQ(f.r(0x3C8), 0xA5);
    f.crtc(0x55, 0x00);
    f.w(0x3C8, 0x11);
    CHECK_EQ(f.r(0x3C8), 0x11);
    f.crtc(0x5C, 0x5A);                // General Output Port
    CHECK_EQ(f.crtcr(0x5C), 0x5A);
    CHECK_EQ(int(f.s3.general_output()), 0x5A);
}

TEST(s3_ramdac_and_palette_write_locks) {
    Fix f;
    f.dac(5, 63, 0, 0);
    f.unlock();
    f.crtc(0x33, 0x10);                // LOCK DACW
    f.dac(5, 0, 63, 0);
    f.w(0x3C8, 5);
    CHECK_EQ(f.r(0x3C9), 63);
    CHECK_EQ(f.r(0x3C9), 0);
    f.crtc(0x33, 0x00);

    f.attr(5, 6);
    f.crtc(0x33, 0x40);                // LOCK PLTW
    f.attr(5, 0);
    f.w(0x3C0, 0x05);
    CHECK_EQ(f.r(0x3C1), 0x06);
    f.crtc(0x33, 0x00);
}

TEST(s3_crt35_timing_register_locks) {
    Fix f;
    f.mode12h();
    f.unlock();
    f.crtc(0x11, 0x00);
    f.crtc(0x35, 0x30);                // lock horizontal + vertical timing
    f.crtc(0x01, 0x00);
    f.crtc(0x06, 0x00);
    f.crtc(0x10, 0x00);
    CHECK_EQ(f.crtcr(0x01), 0x4F);
    CHECK_EQ(f.crtcr(0x06), 0x0B);
    CHECK_EQ(f.crtcr(0x10), 0xEA);
    // CR7 bit 4 (LCM8) remains writable under the vertical lock.
    f.crtc(0x07, 0x0F);
    CHECK_EQ(int(f.crtcr(0x07) & 0x10), 0x00);
    f.crtc(0x35, 0x00);
    f.crtc(0x06, 0x90);
    CHECK_EQ(f.crtcr(0x06), 0x90);
}

TEST(s3_ar14_pixel_padding_and_ar12_plane_mask) {
    Fix f;
    f.mode12h();
    f.crtc(0x11, 0x00);
    f.crtc(0x0C, 0x00);
    f.crtc(0x0D, 0x00);
    f.crtc(0x17, 0xCC);                // byte mode
    f.seq(0x02, 0x01);
    f.bus.write8(0xA0000, 0x00);
    f.seq(0x02, 0x0F);
    // AR02 maps colour 2 to DAC 5, AR14 bits 7-6 add 0xC0 -> DAC 0xC5.
    f.attr(0x14, 0x0C);
    f.attr(0x02, 0x05);
    f.dac(0xC5, 63, 63, 0);
    f.seq(0x02, 0x02);                 // plane 1: pixel 1 becomes colour 2
    f.bus.write8(0xA0000, 0x40);
    f.seq(0x02, 0x0F);
    CHECK_EQ(f.s3.pixel(1, 0), 0x00FFFF00u);
    // AR12 disables plane 1, forcing the index back to 0.
    f.attr(0x12, 0x0D);
    CHECK_EQ(f.s3.pixel(1, 0), 0x00000000u);
}

TEST(s3_linear_window_law_size_and_64k_page) {
    Fix f;
    f.set_bar_windows();
    f.unlock();
    f.crtc(0x58, 0x10);                // enable linear addressing, 64 KiB
    f.crtc(0x31, 0x01);                // CPU base offset enabled
    f.crtc(0x6A, 0x02);                // page 2 -> VRAM 0x20000
    f.bus.write8(0xE0000000, 0x5A);
    CHECK_EQ(f.s3.read_vram8(0x20000), 0x5A);
    CHECK_EQ(f.s3.read_vram8(0x00000), 0x00);
    f.crtc(0x6A, 0x03);
    CHECK_EQ(f.bus.read8(0xE0000000), 0x00);
    f.bus.write8(0xE0000000, 0xA5);
    CHECK_EQ(f.s3.read_vram8(0x30000), 0xA5);

    // CR59/CR5A and PCI BAR0 share address bits 31-23.
    f.crtc(0x59, 0xD0);
    f.crtc(0x5A, 0x00);
    CHECK_EQ(f.s3.config_read32(0x10) & 0xFF800000u, 0xD0000000u);
    f.s3.config_write32(0x10, 0xE0000000u);
    f.unlock();
    CHECK_EQ(f.crtcr(0x59), 0xE0);
}

TEST(s3_pci_interrupt_generation_vga_and_enhanced) {
    Fix f;
    int irq_line = -1;
    bool irq_level = false;
    f.s3.set_irq([&](int line, bool level) { irq_line = line; irq_level = level; });
    f.s3.set_interrupt_line(11);
    f.unlock();
    f.crtc(0x32, 0x10);                // CR32.4 interrupt enable
    f.crtc(0x11, 0x10);                // CR11.4 arms the retrace interrupt
    f.s3.tick(f.s3.frame_cycles());    // end of frame -> VSYNC
    CHECK(irq_level);
    CHECK_EQ(irq_line, 11);
    CHECK_EQ(int(f.r(0x3C2) & 0x80), 0x80); // CRT interrupt pending
    f.crtc(0x11, 0x00);                // clear the flip-flop
    CHECK(!irq_level);
    CHECK_EQ(int(f.r(0x3C2) & 0x80), 0);

    // Enhanced mode: 42E8 bits 8-11 enable the four sources; a write to
    // bits 0-3 clears the corresponding status.
    f.ww(0x4AE8, 0x0001);              // enhanced functions
    f.ww(0x42E8, 0x0100);              // VSY ENB
    f.s3.tick(f.s3.frame_cycles());
    CHECK(irq_level);
    CHECK_EQ(int(f.r(0x42E8) & 0x0F), 0x01);
    f.ww(0x42E8, 0x0001);              // clear VSY status
    CHECK(!irq_level);
    f.ww(0x42E8, 0x0000);
    f.ww(0x4AE8, 0x0000);
}

TEST(s3_dpms_off_blanks_output) {
    Fix f;
    f.s3.set_mode13h();
    f.dac(5, 63, 0, 0);
    f.bus.write8(0xA0000, 5);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FF0000u);
    f.seq(0x08, 0x06);                 // unlock extended sequencer
    f.seq(0x0D, 0x50);                 // HSYNC=0, VSYNC=0, feature connector off
    CHECK(f.s3.dpms_off());
    const VideoFrame frm = f.s3.frame();
    CHECK_EQ(frm.pixels[0], 0u);
    f.seq(0x0D, 0x00);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FF0000u);
}

TEST(s3_engine_register_access_requires_cr40) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    // Clear EN ENH: the enhanced register file must read back as absent.
    f.crtc(0x40, 0x30);
    CHECK_EQ(f.bus.read16(0xF00086E8), 0xFFFF);
    f.bus.write16(0xF00086E8, 0x0123);
    f.crtc(0x40, 0x31);
    CHECK_EQ(f.bus.read16(0xF00086E8), 0x0000);
    f.bus.write16(0xF00086E8, 0x0123);
    CHECK_EQ(f.bus.read16(0xF00086E8), 0x0123);
}

// ---------------------------------------------------------------------------
// Enhanced engine: all documented drawing commands (Section 18)
// ---------------------------------------------------------------------------

TEST(s3_engine_polygon_fill_solid) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.bus.write32(0xF000A6E8, 0x00000033);
    f.bus.write16(0xF000BAE8, 0x0027);          // foreground colour, NEW
    f.bus.write32(0xF0008140, 0x0000A000);      // foreground mix always

    f.bus.write32(0xF0008100, (10u << 16) | 10u); // edge 1 start
    f.bus.write32(0xF0008108, (20u << 16) | 30u); // edge 1 end
    f.bus.write32(0xF0008104, (30u << 16) | 10u); // edge 2 start
    f.bus.write32(0xF000810C, (40u << 16) | 30u); // edge 2 end
    f.bus.write32(0xF0008148, 20u);               // height 21
    f.bus.write16(0xF0008118, 0x6011);            // polygon fill solid

    CHECK_EQ(f.s3.read_vram8(u32(10 * 640 + 10)), 0x33);
    CHECK_EQ(f.s3.read_vram8(u32(10 * 640 + 30)), 0x33);
    CHECK_EQ(f.s3.read_vram8(u32(20 * 640 + 15)), 0x33);
    CHECK_EQ(f.s3.read_vram8(u32(20 * 640 + 35)), 0x33);
    CHECK_EQ(f.s3.read_vram8(u32(20 * 640 + 14)), 0x00);
    CHECK_EQ(f.s3.read_vram8(u32(20 * 640 + 36)), 0x00);
    CHECK_EQ(f.s3.read_vram8(u32(9 * 640 + 20)), 0x00);
    CHECK_EQ(f.s3.read_vram8(u32(31 * 640 + 20)), 0x00);
    // Current position advances to the stop line for the next segment.
    CHECK_EQ(f.bus.read16(0xF00082E8), 30);
}

TEST(s3_engine_trapezoid_4point_solid) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.bus.write32(0xF000A6E8, 0x00000044);
    f.bus.write16(0xF000BAE8, 0x0027);
    f.bus.write32(0xF0008140, 0x0000A000);
    f.bus.write32(0xF0008100, (10u << 16) | 10u);
    f.bus.write32(0xF0008108, (15u << 16) | 20u);
    f.bus.write32(0xF0008104, (30u << 16) | 10u);
    f.bus.write32(0xF000810C, (25u << 16) | 20u);
    f.bus.write16(0xF0008118, 0x8011);            // 4-point trapezoid solid
    CHECK_EQ(f.s3.read_vram8(u32(10 * 640 + 15)), 0x44);
    CHECK_EQ(f.s3.read_vram8(u32(15 * 640 + 13)), 0x44);
    CHECK_EQ(f.s3.read_vram8(u32(15 * 640 + 28)), 0x44);
    CHECK_EQ(f.s3.read_vram8(u32(15 * 640 + 12)), 0x00);
    CHECK_EQ(f.s3.read_vram8(u32(15 * 640 + 29)), 0x00);
    CHECK_EQ(f.s3.read_vram8(u32(21 * 640 + 20)), 0x00);
}

TEST(s3_engine_brezenham_trapezoid_solid) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.bus.write32(0xF000A6E8, 0x00000055);
    f.bus.write16(0xF000BAE8, 0x0027);
    f.bus.write32(0xF0008140, 0x0000A000);
    // Two vertical edges from y=10 to y=30.
    f.bus.write32(0xF0008100, (10u << 16) | 10u);
    f.bus.write32(0xF0008104, (30u << 16) | 10u);
    f.bus.write32(0xF0008108, 0);                 // axial = 0
    f.bus.write32(0xF000810C, 0);
    f.bus.write32(0xF0008110, 0);                 // error = 0
    f.bus.write32(0xF0008148, 20u << 16);        // major 21 for edge 1
    f.bus.write32(0xF000814C, 20u);              // major 21 for edge 2
    f.bus.write16(0xF0009AEA, 6u << 5);           // edge 2: +Y, Y major, -X
    f.bus.write16(0xF0008118, 0xA0D1);            // Bresenham trapezoid solid
    CHECK_EQ(f.s3.read_vram8(u32(10 * 640 + 10)), 0x55);
    CHECK_EQ(f.s3.read_vram8(u32(15 * 640 + 10)), 0x55);
    CHECK_EQ(f.s3.read_vram8(u32(15 * 640 + 30)), 0x55);
    CHECK_EQ(f.s3.read_vram8(u32(15 * 640 + 29)), 0x55);
    CHECK_EQ(f.s3.read_vram8(u32(15 * 640 + 31)), 0x00);
    CHECK_EQ(f.s3.read_vram8(u32(9 * 640 + 20)), 0x00);
}

TEST(s3_engine_polygon_fill_pattern) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    const u32 pb = 100u * 640u + 400u;
    for (int y = 0; y < 8; ++y)
        for (int x = 0; x < 8; ++x)
            f.s3.write_vram8(pb + u32(y * 640 + x), u8(((x + y) & 1) ? 0x66 : 0x77));
    f.bus.write16(0xF000BAE8, 0x0067);            // source = display memory
    f.bus.write32(0xF0008140, 0x0000A000);
    // PAT_X=400, PAT_Y=100 (ALT_PAT packs Y in the low word, X in the high).
    f.bus.write32(0xF0008168, (400u << 16) | 100u);
    f.bus.write32(0xF0008100, (10u << 16) | 10u);
    f.bus.write32(0xF0008108, (10u << 16) | 30u);
    f.bus.write32(0xF0008104, (30u << 16) | 10u);
    f.bus.write32(0xF000810C, (30u << 16) | 30u);
    f.bus.write32(0xF0008148, 20u);
    f.bus.write16(0xF0008118, 0x6811);            // polygon fill pattern
    for (int y = 10; y <= 30; ++y)
        for (int x = 10; x <= 30; ++x) {
            const u8 want = u8((((x & 7) + (y & 7)) & 1) ? 0x66 : 0x77);
            CHECK_EQ(f.s3.read_vram8(u32(y * 640 + x)), want);
        }
}

TEST(s3_engine_image_transfer_bus_padding) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.bus.write16(0xF000BAE8, 0x0047);            // CPU colour source, NEW
    f.bus.write32(0xF0008140, 0x0000A000);
    f.bus.write32(0xF0008100, (50u << 16) | 40u);
    f.bus.write32(0xF0008148, (2u << 16) | 1u);   // 3x2 image
    // Rectangle + wait, 16-bit transfers, byte swap (Intel order), +X/+Y.
    f.bus.write16(0xF0008118, 0x53B1);
    // 3 pixels per line do not fill a 16-bit word: each line is padded to
    // 4 bytes, so the pad byte must not leak into the next line.
    f.ww(0xE2E8, 0x2211);
    f.ww(0xE2E8, 0x0033);
    f.ww(0xE2E8, 0x5544);
    f.ww(0xE2E8, 0x0066);
    const u8 row0[3] = { 0x11, 0x22, 0x33 };
    const u8 row1[3] = { 0x44, 0x55, 0x66 };
    for (int x = 0; x < 3; ++x) {
        CHECK_EQ(f.s3.read_vram8(u32(40 * 640 + 50 + x)), row0[x]);
        CHECK_EQ(f.s3.read_vram8(u32(41 * 640 + 50 + x)), row1[x]);
    }
    // BUS SIZE 10 leaves the position below the lower-left corner.
    CHECK_EQ(f.bus.read16(0xF00082E8), 42);
    CHECK_EQ(f.bus.read16(0xF00086E8), 50);
}

// Monochrome (across the plane) setup used by the three tests below: a set
// bit writes colour 5A through FRGD_MIX, a clear bit colour 00 through BKGD_MIX.
static void mono_image_setup(Fix& f, u32 x, u32 y, u32 pcnt, u16 cmd) {
    f.bus.write32(0xF000A2E8, 0x00000000);      // BKGD_COLOR 00
    f.bus.write32(0xF000A6E8, 0x0000005A);      // FRGD_COLOR 5A
    f.bus.write16(0xF000B6E8, 0x0007);          // background colour, NEW
    f.bus.write16(0xF000BAE8, 0x0027);          // foreground colour, NEW
    f.bus.write32(0xF0008140, 0x0000A080);      // CPU data selects the mix
    f.bus.write32(0xF0008100, (x << 16) | y);        // ALT_CURXY: X in the high word
    f.bus.write32(0xF0008148, pcnt);
    f.bus.write16(0xF0008118, cmd);
}

// Pixel px of a 16-bit monochrome word written with BYTE SWP = 1 (low byte
// first, MSB first inside each byte): fg for a set bit, bg for a clear one.
static void check_mono_pixel(Fix& f, u32 x, u32 y, u16 bits, u32 px, u32 fg, u32 bg) {
    const u8 byte = px < 8 ? u8(bits) : u8(bits >> 8);
    const bool set = ((byte >> u32(7 - (px & 7u))) & 1u) != 0;
    CHECK_EQ(f.s3.read_vram8(u32(y * 640 + x + px)), set ? fg : bg);
}

TEST(s3_engine_image_transfer_line_ends_with_its_last_pixel) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    // Windows 95 s3.drv (02ef:1d27) draws a 16x16 monochrome image with BUS
    // SIZE = 32 and one 16-bit word per line: the two bytes hold all sixteen
    // pixels of the line, so nothing has to be padded (Section 18-16: all
    // doubleword bits beyond the image rectangle width are discarded).
    static constexpr u16 mask[16] = {
        0xFFFF, 0x03FC, 0x01F8, 0x01F0, 0x01F0, 0x01F0, 0x01F0, 0x01F0,
        0x00F0, 0x00F0, 0x00E0, 0x00E0, 0x01C0, 0x0380, 0x0780, 0xFFFF,
    };
    mono_image_setup(f, 40, 50, (15u << 16) | 15u, 0x55B3);
    for (int row = 0; row < 16; ++row) {
        f.bus.write16(0xF0000000, mask[row]);    // one word, not a doubleword
        // Every line but the last leaves the graphics engine busy.
        CHECK_EQ(f.rr(0x9AE8) & 0x0200u, row == 15 ? 0u : 0x0200u);
    }
    for (int row = 0; row < 16; ++row)
        for (int px = 0; px < 16; ++px) check_mono_pixel(f, 40, u32(50 + row), mask[row], u32(px), 0x5A, 0x00);
    // BUS SIZE 10 leaves the position one pixel below the lower-left corner.
    CHECK_EQ(f.bus.read16(0xF00086E8), 40);
    CHECK_EQ(f.bus.read16(0xF00082E8), 66);
}

TEST(s3_engine_image_transfer_narrow_writes_in_32bit_bus) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    // The driver's line loops write cx/4 doublewords and the remainder as
    // one byte (cx % 4 == 1) or one word (cx % 4 == 2) -- 8x2 image, one
    // byte per line.
    mono_image_setup(f, 40, 50, (7u << 16) | 1u, 0x55B3);
    f.bus.write8(0xF0000000, 0xF0);
    CHECK((f.rr(0x9AE8) & 0x0200u) != 0u);
    f.bus.write8(0xF0000000, 0x0F);
    CHECK_EQ(f.rr(0x9AE8) & 0x0200u, 0u);
    for (int px = 0; px < 8; ++px) {
        check_mono_pixel(f, 40, 50, u16(0x00F0), u32(px), 0x5A, 0x00);   // F0: 4 set, 4 clear
        check_mono_pixel(f, 40, 51, u16(0x000F), u32(px), 0x5A, 0x00);   // 0F: 4 clear, 4 set
    }
    // 40x2 image: a doubleword followed by a byte per line.
    mono_image_setup(f, 40, 60, (39u << 16) | 1u, 0x55B3);
    f.bus.write32(0xF0000000, 0xFFFFFFFF);
    CHECK((f.rr(0x9AE8) & 0x0200u) != 0u);
    f.bus.write8(0xF0000000, 0xF0);
    f.bus.write32(0xF0000000, 0x00000000);
    f.bus.write8(0xF0000000, 0x0F);
    CHECK_EQ(f.rr(0x9AE8) & 0x0200u, 0u);
    for (int px = 0; px < 40; ++px) {
        const u32 word0 = px < 32 ? 0xFFFFFFFFu : (0xF0u << 24);
        const u32 word1 = px < 32 ? 0x00000000u : (0x0Fu << 24);
        const u32 shift = px < 32 ? u32(31 - px) : u32(31 - (px - 32));
        CHECK_EQ(f.s3.read_vram8(u32(60 * 640 + 40 + px)), ((word0 >> shift) & 1u) ? 0x5A : 0x00);
        CHECK_EQ(f.s3.read_vram8(u32(61 * 640 + 40 + px)), ((word1 >> shift) & 1u) ? 0x5A : 0x00);
    }
    CHECK_EQ(f.bus.read16(0xF00082E8), 62);
}

TEST(s3_engine_image_transfer_padding_is_discarded_per_line) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    // 24x3 image fed as one doubleword per line: the fourth byte of each
    // doubleword is padding and must not leak into the next line.
    mono_image_setup(f, 40, 50, (23u << 16) | 2u, 0x55B3);
    f.bus.write32(0xF0000000, 0x00FFFFFF);      // FF FF FF, pad 00
    f.bus.write32(0xF0000000, 0xFF000000);      // 00 00 00, pad FF
    CHECK((f.rr(0x9AE8) & 0x0200u) != 0u);
    f.bus.write32(0xF0000000, 0xFF0000F0);      // F0 00 00, pad FF
    CHECK_EQ(f.rr(0x9AE8) & 0x0200u, 0u);
    for (int px = 0; px < 24; ++px) {
        CHECK_EQ(f.s3.read_vram8(u32(50 * 640 + 40 + px)), 0x5A);
        CHECK_EQ(f.s3.read_vram8(u32(51 * 640 + 40 + px)), 0x00);
        CHECK_EQ(f.s3.read_vram8(u32(52 * 640 + 40 + px)), px < 4 ? 0x5A : 0x00);
    }
    // A 16-bit bus pads to words: one byte of image plus one pad byte.
    mono_image_setup(f, 40, 60, (7u << 16) | 0u, 0x53B3);
    f.ww(0xE2E8, 0x00F0);                       // F0, pad 00
    CHECK_EQ(f.rr(0x9AE8) & 0x0200u, 0u);
    for (int px = 0; px < 8; ++px)
        CHECK_EQ(f.s3.read_vram8(u32(60 * 640 + 40 + px)), px < 4 ? 0x5A : 0x00);
}

TEST(s3_engine_textured_line_ends_with_its_last_pixel) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.bus.write32(0xF000A2E8, 0x00000000);
    f.bus.write32(0xF000A6E8, 0x0000005A);
    f.bus.write16(0xF000B6E8, 0x0007);
    f.bus.write16(0xF000BAE8, 0x0027);
    f.bus.write32(0xF0008140, 0x0000A080);      // CPU supplies the mask bits
    f.bus.write32(0xF0008100, (40u << 16) | 50u);
    f.bus.write32(0xF00096E8, 15);              // 16 pixels
    f.bus.write32(0xF0008AE8, 0);               // axial = 0
    f.bus.write32(0xF0008EE8, 0);               // diagonal = 0
    f.bus.write32(0xF00092E8, 0);               // error = 0
    // Draw line, wait for data, 32-bit bus, +Y / X major / +X, draw, multi-pixel.
    f.bus.write16(0xF0008118, 0x25B3);
    f.bus.write16(0xF0000000, 0xFF00);          // the line fits in one word
    CHECK_EQ(f.rr(0x9AE8) & 0x0200u, 0u);
    for (int px = 0; px < 16; ++px)
        CHECK_EQ(f.s3.read_vram8(u32(50 * 640 + 40 + px)), px < 8 ? 0x5A : 0x00);
    CHECK_EQ(f.s3.read_vram8(u32(50 * 640 + 56)), 0x00);
}

TEST(s3_engine_rsf_word_access_to_32bit_colors) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(32);
    (void)f.s3.frame();
    CHECK_EQ(f.s3.width(), 640);
    // RSF starts at 0: first word updates the low half, second the high half.
    f.ww(0xA6E8, 0x1234);
    f.ww(0xA6E8, 0x5678);
    f.bus.write32(0xF0008100, 0);
    f.bus.write32(0xF0008148, 0);
    f.bus.write32(0xF0008140, 0x0000A000);
    f.bus.write16(0xF000BAE8, 0x0027);
    f.bus.write16(0xF0008118, 0x40B1);            // 1x1 rectangle fill
    CHECK_EQ(f.s3.read_vram8(0), 0x34);
    CHECK_EQ(f.s3.read_vram8(1), 0x12);
    CHECK_EQ(f.s3.read_vram8(2), 0x78);
    CHECK_EQ(f.s3.read_vram8(3), 0x56);
}

// ---------------------------------------------------------------------------
// Remaining display/RAMDAC/engine capabilities
// ---------------------------------------------------------------------------

TEST(s3_hardware_cursor_windows_and_x11_modes) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.unlock();
    f.crtc(0x45, 0x01);                // enable hardware cursor
    f.crtc(0x4C, 0x00);                // cursor storage at 4 KiB
    f.crtc(0x4D, 0x04);
    f.crtc(0x46, 0x00); f.crtc(0x47, 10); // X = 10
    f.crtc(0x48, 0x00); f.crtc(0x49, 10); // Y = 10
    f.crtc(0x4E, 0x00); f.crtc(0x4F, 0x00);
    f.crtc(0x4A, 0x56); f.crtc(0x4A, 0x34); f.crtc(0x4A, 0x12); // fg RGB
    f.crtc(0x4B, 0x21); f.crtc(0x4B, 0x43); f.crtc(0x4B, 0x65); // bg RGB
    // Row 0, first 16 pixels: AND word transparent, XOR word all ones.
    for (int i = 0; i < 2; ++i) f.s3.write_vram8(0x1000 + u32(i), 0x00);
    for (int i = 0; i < 2; ++i) f.s3.write_vram8(0x1002 + u32(i), 0xFF);
    const VideoFrame fr = f.s3.frame();
    const std::size_t di = std::size_t(10) * std::size_t(fr.stride) + 10;
    CHECK_EQ(fr.pixels[di], 0x00123456u);   // AND=0 XOR=1 -> foreground

    // X11 decode: AND=1 XOR=0 -> background instead of the screen pixel.
    f.crtc(0x55, 0x10);
    for (int i = 0; i < 2; ++i) f.s3.write_vram8(0x1000 + u32(i), 0xFF);
    for (int i = 0; i < 2; ++i) f.s3.write_vram8(0x1002 + u32(i), 0x00);
    const VideoFrame x11 = f.s3.frame();
    CHECK_EQ(x11.pixels[di], 0x00654321u);
}

TEST(s3_graphics_blink_inverts_v3) {
    Fix f;
    f.mode12h();
    f.crtc(0x11, 0x00);
    f.crtc(0x0C, 0x00);
    f.crtc(0x0D, 0x00);
    f.dac(1, 63, 0, 0);
    f.dac(9, 0, 63, 0);
    f.seq(0x02, 0x01);
    f.bus.write8(0xA0000, 0x00);
    f.seq(0x02, 0x0F);
    f.attr(0x10, 0x09);                // graphics, enable blink
    f.dac(1, 63, 0, 0);
    f.dac(9, 0, 63, 0);
    f.seq(0x02, 0x01);
    f.bus.write8(0xA0000, 0x40);       // pixel 1 = colour 1
    f.seq(0x02, 0x0F);
    CHECK_EQ(f.s3.pixel(1, 0), 0x00FF0000u);
    for (int i = 0; i < 16; ++i) f.s3.tick(f.s3.frame_cycles());
    CHECK_EQ(f.s3.pixel(1, 0), 0x0000FF00u); // V3 inverted -> DAC 9
}

TEST(s3_text_preset_row_scan_scrolls_vertically) {
    Fix f;
    f.s3.set_text_mode();
    f.crtc(0x0A, 0x20);                // cursor off
    // Custom font: glyph 0x41 row 0 set, row 8 clear.
    f.gfx(0x06, 0x04);
    f.seq(0x02, 0x04);
    for (int row = 0; row < 16; ++row)
        f.bus.write8(0xA0000 + u32(0x41 * 32 + row) * 2, u8(row == 0 ? 0x80 : 0x00));
    f.seq(0x02, 0x03);
    f.gfx(0x06, 0x0E);
    f.bus.write8(0xB8000, 'A');
    f.bus.write8(0xB8001, 0x07);
    f.dac(7, 63, 63, 63);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FFFFFFu);
    f.crtc(0x08, 8);                   // start the row at scan line 8
    CHECK_EQ(f.s3.pixel(0, 0), 0x00000000u);
    f.crtc(0x08, 0);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FFFFFFu);
}

TEST(s3_ramdac_mode8_clock_doubling) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.crtc(0x13, 160);                 // 1280 bytes per scan line
    f.seq(0x08, 0x06);                 // unlock SR9-SR18
    f.seq(0x15, 0x10);                 // SR15.4: DCLK/2
    f.seq(0x18, 0x80);                 // SR18.7: clock-doubled RAMDAC
    f.crtc(0x67, 0x10);                // CR67 mode 8: two pixels per VCLK
    CHECK_EQ(f.s3.width(), 1280);
    CHECK_EQ(f.s3.height(), 480);
    f.dac(5, 63, 0, 0);
    f.s3.write_vram8(1279, 5);
    CHECK_EQ(f.s3.pixel(1279, 0), 0x00FF0000u);
}

TEST(s3_ramdac_mode12_packed_24bpp) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.seq(0x08, 0x06);                 // unlock SR9-SR18
    f.seq(0x0B, 0x08);                 // SRB.3: packed 24bpp (Mode 12)
    f.crtc(0x3A, 0x05);                // 4-bit shifters off; enhanced off
    f.crtc(0x50, 0x00);
    f.crtc(0x67, 0x00);
    f.crtc(0x01, 239);                 // 240 character clocks -> 640 pixels
    f.crtc(0x13, 240);                 // 1920 bytes per line
    f.crtc(0x12, 0xDF);                // 479 & 0xff; bit 8 lives in CR07
    f.crtc(0x07, 0x1E);
    CHECK_EQ(f.s3.width(), 640);
    CHECK_EQ(f.s3.height(), 480);
    f.s3.write_vram8(300, 0x40);       // pixel 100: B
    f.s3.write_vram8(301, 0x20);       // G
    f.s3.write_vram8(302, 0x10);       // R
    CHECK_EQ(f.s3.pixel(100, 0), 0x00102040u);
}

TEST(s3_engine_read_register_select_and_gp_stat) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    CHECK_EQ(f.bus.read16(0xF0009AE8), 0x0400u); // idle, FIFO empty
    f.bus.write16(0xF000BEE8, 0x0000);            // index 0: MIN
    f.bus.write16(0xF000BEE8, 0x0123);            // MIN = 0x123
    f.bus.write16(0xF000BEE8, 0xF000);            // read selector = 0
    CHECK_EQ(f.bus.read16(0xF000BEE8), 0x0123u);
    CHECK_EQ(f.bus.read16(0xF000BEE8), 0x0000u);  // next: top scissors
    CHECK_EQ(f.bus.read16(0xF000BEE8), 0x0000u);  // left scissors
    f.bus.write16(0xF000BEE8, 0xF005);            // selector 5 -> PIX_CNTL
    CHECK_EQ(f.bus.read16(0xF000BEE8) & 0x0FFF, 0x0000u);
}

TEST(s3_mmio_overlay_engine_gp_stat_in_a0000_window) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);                 // CR53 = 0x10: MMIO enabled
    (void)f.s3.frame();
    // Splash-like garbage in display memory right under the GP_STAT offset.
    f.s3.write_vram8(0x9AE8, 0x04);
    f.s3.write_vram8(0x9AE9, 0x06);
    // Table 13-1: with MMIO enabled each enhanced register is visible in the
    // A0000h window at A0000 + its I/O offset, so GP_STAT (9AE8h) answers at
    // A9AE8h.  A Windows 9x driver polls it here and must not see VRAM.
    CHECK_EQ(f.bus.read16(0xA9AE8), 0x0400u);   // idle, FIFO empty
    CHECK_EQ(f.bus.read8(0xA9AE8), 0x00u);
    CHECK_EQ(f.bus.read8(0xA9AE9), 0x04u);
    // Both MMIO enables cleared (CR53 bit 4 and 4AE8 bit 5): the overlay
    // disappears and the window shows display memory again.
    f.unlock();
    f.crtc(0x53, 0x00);
    f.w(0x4AE8, 0x11);
    CHECK_EQ(f.bus.read16(0xA9AE8), 0x0604u);
}

TEST(s3_mmio_overlay_engine_command_via_a0000_window_draws) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    // Same register sequence as s3_engine_solid_fill_and_blit, but every
    // cycle goes through the A0000h MMIO overlay (A0000 + I/O offset); the
    // colour register therefore sits at AA6E8h.
    f.bus.write32(0xAA6E8, 0x00000011);         // foreground colour
    f.bus.write32(0xA8134, 0x00270007);         // ALT_MIX: fg NEW, bg NEW
    f.bus.write32(0xA8140, 0x0000A000);         // ALT_PIX_CNTL: fg mix always
    f.bus.write32(0xA8148, (4u << 16) | 3u);    // ALT_PCNT: width-1, height-1
    f.bus.write32(0xA8100, (10u << 16) | 20u);  // ALT_CURXY
    f.bus.write16(0xA8118, 0x40B1);             // ALT_CMD: rectangle fill, +x +y
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 5; ++x)
            CHECK_EQ(f.s3.read_vram8(u32((20 + y) * 640 + 10 + x)), 0x11);
    CHECK_EQ(f.s3.read_vram8(20 * 640 + 15), 0x00);
    CHECK_EQ(f.bus.read16(0xA9AE8) & 0x0400, 0x0400); // engine idle afterwards
}

TEST(s3_mmio_overlay_pix_trans_via_a0000_window_feeds_engine) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.bus.write16(0xF000BAE8, 0x0047);            // CPU colour source, NEW
    f.bus.write32(0xF0008140, 0x0000A000);
    f.bus.write32(0xF0008100, (50u << 16) | 40u);
    f.bus.write32(0xF0008148, (2u << 16) | 1u);   // 3x2 image
    // Rectangle + wait, 16-bit transfers, byte swap (Intel order), +X/+Y.
    f.bus.write16(0xF0008118, 0x53B1);
    CHECK_EQ(f.bus.read16(0xA9AE8) & 0x0200u, 0x0200u); // engine waits for data
    // Section 13.3.1: while the transfer waits for CPU data, A0000h-A7FFFh
    // feeds the pixel stream instead of display memory.
    f.bus.write16(0xA0000, 0x2211);
    f.bus.write16(0xA0002, 0x0033);
    f.bus.write16(0xA0004, 0x5544);
    f.bus.write16(0xA0006, 0x0066);
    const u8 row0[3] = { 0x11, 0x22, 0x33 };
    const u8 row1[3] = { 0x44, 0x55, 0x66 };
    for (int x = 0; x < 3; ++x) {
        CHECK_EQ(f.s3.read_vram8(u32(40 * 640 + 50 + x)), row0[x]);
        CHECK_EQ(f.s3.read_vram8(u32(41 * 640 + 50 + x)), row1[x]);
    }
    // Display memory at offset 0 must not have been touched.
    CHECK_EQ(f.s3.read_vram8(0), 0x00);
    CHECK_EQ(f.bus.read16(0xA9AE8) & 0x0400u, 0x0400u); // transfer completed
    // With no transfer pending, A0000h is plain display memory again.
    f.bus.write8(0xA0000, 0x77);
    CHECK_EQ(f.s3.read_vram8(0), 0x77);
}

TEST(s3_cr53_nibble_swap_on_linear_access) {
    Fix f;
    f.set_bar_windows();
    f.unlock();
    f.crtc(0x58, 0x13);
    f.crtc(0x53, 0x50);                // MMIO + nibble swap
    f.bus.write8(0xE0000000, 0x12);
    CHECK_EQ(f.s3.read_vram8(0), 0x21);
    CHECK_EQ(f.bus.read8(0xE0000000), 0x12);
    f.crtc(0x53, 0x10);
    CHECK_EQ(f.bus.read8(0xE0000000), 0x21);
}

TEST(s3_display_start_address_up_to_4mb) {
    Fix f;
    f.set_bar_windows();
    f.linear_mode(8);
    (void)f.s3.frame();
    f.dac(5, 63, 0, 0);
    f.s3.write_vram8(0x180000, 5);
    f.crtc(0x69, 0x03);                // start = 0x30000 * 8 = 0x180000
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FF0000u);
    f.crtc(0x69, 0x00);
    f.s3.write_vram8(0, 5);
    CHECK_EQ(f.s3.pixel(0, 0), 0x00FF0000u);
}

TEST(s3_pci_interrupt_pin_reports_inta) {
    Fix f;
    // The S3 Trio64 drives INTA#; PCI configuration space must expose that
    // through the read-only Interrupt Pin register (3Dh), not just keep it in
    // a host-side field.  Windows PnP uses it to route the display IRQ.
    CHECK_EQ(f.s3.config_read8(0x3d), 0x01u);
}

// Star Control II never writes the DAC Write Index (3C8h): each frame it
// latches 0xFF through the Read Index port (3C7h) and then streams 768 data
// bytes through the DAC Data register (3C9h).  Section 14.7 marks the
// interrupting access "undefined", but the arm write also PREFETCHES the
// indexed entry (read-sequence step 2), so the internal address counter
// lands on 0xFF+1 = 000h: the burst starts at entry 000h (black background,
// white 0FFh) and must not pick up the stale write pointer a BIOS sequence
// happened to leave behind.  Verified against the game on real hardware
// (black starfield, entry 0 cleared screen) and its own palette order.
TEST(s3_dac_3c9_burst_follows_3c7_address_latch) {
    Fix f;
    f.dac(0x10, 0x15, 0x15, 0x15);       // a BIOS-style write leaves the pointer on 0x11
    CHECK_EQ(f.r(0x3C8), 0x11u);
    f.w(0x3C7, 0xFF);                    // SC2's address load
    auto stream = [](u32 n) {
        return std::array<u8, 3>{u8(n & 0x3F), u8((n ^ 0x15) & 0x3F), u8((n * 3) & 0x3F)};
    };
    for (u32 n = 0; n < 256; ++n) {
        const auto rgb = stream(n);      // entry n of the burst = palette entry n
        f.w(0x3C9, rgb[0]);
        f.w(0x3C9, rgb[1]);
        f.w(0x3C9, rgb[2]);
    }
    auto pal = [&f](u8 i) {
        f.w(0x3C7, i);
        return std::array<u8, 3>{f.r(0x3C9), f.r(0x3C9), f.r(0x3C9)};
    };
    CHECK_EQ(f.r(0x3C7), 0x00u);         // the burst executed as a write cycle
    CHECK_EQ(f.r(0x3C8), 0x00u);         // 256 entries later the counter wrapped to 000h
    CHECK((pal(0x00) == stream(0)));     // burst entry 0 -> palette entry 0 (black bg)
    CHECK((pal(0x01) == stream(1)));
    CHECK((pal(0x02) == stream(2)));
    CHECK((pal(0x30) == stream(0x30)));
    CHECK((pal(0xFF) == stream(255)));   // last triple of the burst
    CHECK((pal(0x10) == stream(0x10)));  // the burst covered every entry
}

// Arming an address in the middle of the range moves the write counter to
// latch+1 as well, and a write sequence left half-finished must not swallow
// the first bytes of the next burst.
TEST(s3_dac_3c7_latch_resets_data_phase) {
    Fix f;
    f.w(0x3C8, 0x20);
    f.w(0x3C9, 0x2A);                    // red of entry 0x20, green/blue never written
    f.w(0x3C7, 0x30);                    // latch a new address mid-sequence
    f.w(0x3C9, 0x01);
    f.w(0x3C9, 0x02);
    f.w(0x3C9, 0x03);
    auto pal = [&f](u8 i) {
        f.w(0x3C7, i);
        return std::array<u8, 3>{f.r(0x3C9), f.r(0x3C9), f.r(0x3C9)};
    };
    CHECK((pal(0x31) == std::array<u8, 3>{0x01, 0x02, 0x03})); // counter = 30h+1
    CHECK((pal(0x30) == std::array<u8, 3>{0x30, 0x30, 0x30})); // untouched grey ramp
    CHECK((pal(0x20) == std::array<u8, 3>{0x2A, 0x20, 0x20})); // power-on grey ramp
}

// The prefetch moves the counter past the armed entry, but reads still start
// AT the armed entry: the indexed colour was transferred into the data
// register by the arm itself (Section 14.7 read-sequence step 2).
TEST(s3_dac_read_after_3c7_starts_at_armed_entry) {
    Fix f;
    f.dac(0x0A, 0x12, 0x24, 0x36);
    f.dac(0x0B, 0x11, 0x22, 0x33);
    f.w(0x3C7, 0x0A);
    CHECK_EQ(f.r(0x3C9), 0x12u);         // red of entry 0Ah, not 0Bh
    CHECK_EQ(f.r(0x3C9), 0x24u);
    CHECK_EQ(f.r(0x3C9), 0x36u);
    CHECK_EQ(f.r(0x3C9), 0x11u);         // auto-increment: next is entry 0Bh
    CHECK_EQ(f.r(0x3C9), 0x22u);
    CHECK_EQ(f.r(0x3C9), 0x33u);
}

// Section 14.7: "Reads from the RAMDAC Write Index at address 3C8H or the DAC
// status register at address 3C7H do not interfere with read or write cycles
// and may take place at any time."
TEST(s3_dac_status_read_does_not_disturb_cycle) {
    Fix f;
    f.dac(5, 0x10, 0x20, 0x30);
    CHECK_EQ(f.r(0x3C7), 0x00u);         // last cycle was a write...
    CHECK_EQ(f.r(0x3C7), 0x00u);         // ...and polling must not flip the state
    CHECK_EQ(f.r(0x3C8), 0x06u);         // write pointer survives status reads
    f.w(0x3C7, 5);
    CHECK_EQ(f.r(0x3C7), 0x03u);         // a read cycle is in progress
    CHECK_EQ(f.r(0x3C9), 0x10u);         // red
    CHECK_EQ(f.r(0x3C7), 0x03u);         // status poll mid-burst
    CHECK_EQ(f.r(0x3C9), 0x20u);         // green follows red, no restart
    CHECK_EQ(f.r(0x3C9), 0x30u);         // blue
}

// ---------------------------------------------------------------------------
// Hardware graphics cursor
// ---------------------------------------------------------------------------

// The 64x64 hardware-cursor area stores each 16-pixel AND/XOR word with the
// leftmost pixel in the MSB of the FIRST byte (natural bitmap byte order):
// byte(word) holds pixels 0-7, byte(word+1) pixels 8-15.  Windows 95's S3
// miniport uploads the standard arrow exactly that way (trace of the
// 0x78000-segment upload: row 0 = 7f ff 00 00 - pixel 0 drawn, pixels 1-15
// transparent).  Reading the words little-endian byte-swaps every word and
// splits the pointer into two fragments eight pixels apart: the arrow tip
// landed eight pixels right of the hotspot while the right half of each
// group wrapped to its left.
TEST(s3_hw_cursor_words_are_msb_first) {
    Fix f;
    f.linear_mode(8);
    f.seq(0x04, 0x0E);                   // chain-4: A0000 writes reach VRAM bytes
    f.w(0x4AE8, 0x31);                   // enhanced mode (HW cursor requirement)
    f.dac(1, 63, 0, 0);                  // palette index 1 = red
    f.bus.write8(0xA0000 + 50 * 640 + 100, 1);   // screen pixels under the
    f.bus.write8(0xA0000 + 50 * 640 + 107, 1);   // cursor: palette index 1
    f.bus.write8(0xA0000 + 51 * 640 + 100, 1);   // (red)

    // Cursor storage = 1 KiB segment 0.  Row 0 draws pixel 0 with the
    // background colour; row 1 inverts pixel 0.  Everything else stays
    // transparent (AND=1, XOR=0).
    f.bus.write8(0xA0000 + 0, 0x7F);     // row 0 AND word 0: pixel 0 visible
    f.bus.write8(0xA0000 + 1, 0xFF);     //            pixels 1-15 transparent
    f.bus.write8(0xA0000 + 2, 0x00);     // row 0 XOR word 0: background colour
    f.bus.write8(0xA0000 + 3, 0x00);
    f.bus.write8(0xA0000 + 16, 0xFF);    // row 1 AND word 0: pixel 0 visible
    f.bus.write8(0xA0000 + 17, 0xFF);
    f.bus.write8(0xA0000 + 18, 0xFF);    // row 1 XOR word 0: invert
    f.bus.write8(0xA0000 + 19, 0xFF);

    f.unlock();
    (void)f.crtcr(0x45);                 // reading CR45 resets the colour stacks
    f.crtc(0x45, 0x01);                  // enable the hardware cursor
    f.crtc(0x4C, 0x00);                  // storage = segment 0
    f.crtc(0x4D, 0x00);
    f.crtc(0x46, 0x00);                  // X = 100
    f.crtc(0x47, 100);
    f.crtc(0x48, 0x00);                  // Y = 50
    f.crtc(0x49, 50);
    f.crtc(0x4E, 0x00);                  // hotspot offset 0,0
    f.crtc(0x4F, 0x00);
    f.crtc(0x4A, 0x11);                  // foreground stack -> 0x332211
    f.crtc(0x4A, 0x22);
    f.crtc(0x4A, 0x33);
    f.crtc(0x4B, 0x44);                  // background stack -> 0x665544
    f.crtc(0x4B, 0x55);
    f.crtc(0x4B, 0x66);

    const VideoFrame fr = f.s3.frame();
    CHECK_EQ(fr.pixels[50 * fr.stride + 100], 0x00665544u); // pixel 0: bg colour
    CHECK_EQ(fr.pixels[50 * fr.stride + 107], 0x00FF0000u); // pixel 7: transparent
    CHECK_EQ(fr.pixels[51 * fr.stride + 100], 0x0000FFFFu); // row 1 pixel 0: inverted
}

// ---------------------------------------------------------------------------
// Windows 95 aperture banking (S3 display driver + VDD)
// ---------------------------------------------------------------------------

// A byte store standing in for a chipset window that shares its range with a
// device mapping (the PAM shadow under the option ROM, the SMRAM/VGA window).
struct ByteStore : MemoryDevice {
    std::vector<u8> bytes;
    explicit ByteStore(u32 size) : bytes(size, 0xA5) {}
    u8 read8(u32 off) override { return off < bytes.size() ? bytes[off] : 0xFF; }
    void write8(u32 off, u8 value) override { if (off < bytes.size()) bytes[off] = value; }
};

int regions_at(const Bus& bus, u32 base) {
    int n = 0;
    for (const auto& r : bus.regions()) n += int(r.base == base);
    return n;
}

// Windows 95's S3 driver runs 8 bpp enhanced mode with the sequencer left
// unchained (SR4 = 03h) and reaches the screen only through the 64 KiB window
// at A0000h.  While GDI stores pixel bytes there the driver has CR58 = 10h
// (linear addressing enabled, 64 KiB window) with CR59/CR5A = 000Ah and MMIO
// off (CR53 = 00h); the VDD page-fault handler selects the 64 KiB page with
// CR35/CR51.  The engine phase swaps to CR58 = 00h / CR53 = 10h.
void windows95_aperture_mode(Fix& f) {
    f.set_bar_windows();
    f.unlock();
    f.w(0x3C2, 0xEF);                       // RAM enable
    f.crtc(0x40, 0x31);
    f.crtc(0x31, 0x09);                     // CPU base offset + enhanced mapping
    f.crtc(0x59, 0x00);
    f.crtc(0x5A, 0x0A);                     // window position A0000h
    f.crtc(0x53, 0x00);                     // MMIO off
    f.crtc(0x6A, 0x00);                     // CR6A clear: CR35/CR51 select the page
    f.crtc(0x58, 0x10);                     // linear addressing on, 64 KiB window
    f.seq(0x02, 0x0F);
    f.seq(0x04, 0x03);                      // unchained; odd/even mode selected
    f.gfx(0x00, 0x00); f.gfx(0x01, 0x00); f.gfx(0x03, 0x00);
    f.gfx(0x05, 0x40); f.gfx(0x06, 0x0E); f.gfx(0x08, 0xFF);
}

// CR31.3 (ENH MAP) forces doubleword addressing (Table 11-3): CPU byte N of
// the A0000h window is byte N of the selected 64 KiB page.  The VGA odd/even
// data path selected by SR4 = 03h does not apply to it.  A dword store that
// went through that path landed halved in two planes of the page and twice
// more in the planes above: the Start menu and every window Windows 95 drew
// through the aperture came out as squeezed strips in the wrong rows.
TEST(s3_windows95_banked_aperture_is_byte_linear) {
    Fix f;
    windows95_aperture_mode(f);
    u32 tag = 0x40302010u;
    for (u32 bank = 0; bank < 8; ++bank) {
        f.crtc(0x35, u8(bank));             // what the VDD page-fault handler writes
        f.crtc(0x51, 0x00);
        f.bus.write32(0xA0000 + 0x7020u, tag);
        f.bus.write16(0xA0000 + 0x0420u, u16(tag >> 16));
        const u32 page = bank << 16;
        CHECK_EQ(f.s3.read_vram8(page + 0x7020u), u8(tag));
        CHECK_EQ(f.s3.read_vram8(page + 0x7021u), u8(tag >> 8));
        CHECK_EQ(f.s3.read_vram8(page + 0x7022u), u8(tag >> 16));
        CHECK_EQ(f.s3.read_vram8(page + 0x7023u), u8(tag >> 24));
        CHECK_EQ(f.s3.read_vram8(page + 0x0420u), u8(tag >> 16));
        CHECK_EQ(f.s3.read_vram8(page + 0x0421u), u8(tag >> 24));
        CHECK_EQ(f.bus.read32(0xA0000 + 0x7020u), tag);
        tag += 0x03030303u;
    }
    // Bits 19-18 of the page number come from CR51 bits 3-2.
    f.crtc(0x35, 0x04);
    f.crtc(0x51, 0x04);                     // page 20
    f.bus.write8(0xA0000 + 0x10u, 0x77);
    CHECK_EQ(f.s3.read_vram8((20u << 16) | 0x10u), 0x77);

    // Every byte of the window is one byte of one page: nothing is duplicated
    // into the other planes or pages.
    u32 written = 0;
    for (u32 i = 0; i < 4u * MB; ++i) written += u32(f.s3.read_vram8(i) != 0);
    CHECK_EQ(written, 8u * 6u + 1u);
}

// CR58.4 ENB LA: "0 = Disable linear addressing (Default)".  A programmed
// window position alone does not decode; the window must also not stay mapped
// once the driver clears the bit.
TEST(s3_linear_window_decodes_only_while_enabled) {
    Fix f;
    f.set_bar_windows();
    f.unlock();
    f.crtc(0x40, 0x31);
    f.crtc(0x58, 0x01);                     // LAW size 1 MiB, enable bit clear
    CHECK_EQ(f.bus.read8(0xE0000000), 0xFF);
    f.bus.write8(0xE0000000, 0x5A);
    CHECK_EQ(f.s3.read_vram8(0), 0x00);

    f.crtc(0x58, 0x01 + 0x10);              // ENB LA
    f.bus.write8(0xE0000000, 0x5A);
    CHECK_EQ(f.s3.read_vram8(0), 0x5A);
    CHECK_EQ(f.bus.read8(0xE0000000), 0x5A);

    f.crtc(0x58, 0x01);                     // disabled again
    CHECK_EQ(f.bus.read8(0xE0000000), 0xFF);

    // 4AE8h bit 4 is ORed with CR58 bit 4.
    f.w(0x4AE8, 0x10);
    CHECK_EQ(f.bus.read8(0xE0000000), 0x5A);
    f.w(0x4AE8, 0x00);
    CHECK_EQ(f.bus.read8(0xE0000000), 0xFF);
}

// CR58: "Enabling linear addressing disables access to the A000H-AFFFH region
// unless banking is enabled via bit 0 of CR31, the window size is set to 64K
// via bits 1-0 of this register and A000H is specified as the base in
// CR59-5A."  That is the configuration Windows 95 works in, so A0000h-AFFFFh
// is one decode - the aperture with its page register and its MMIO overlay -
// and the linear window must not be laid over it as a second region.  Two
// regions at one base are resolved by sort order: after a snapshot load the
// window won, and every aperture access went to page 0 as plain VRAM while
// the engine never saw a command.
TEST(s3_64k_window_at_a0000_keeps_the_aperture_decode) {
    Fix f;
    const int aperture_regions = regions_at(f.bus, 0xA0000);
    f.linear_mode(8);                        // 640x480x8, BAR windows
    (void)f.s3.frame();
    f.w(0x4AE8, 0x01);                       // enhanced functions only: LA follows CR58
    f.crtc(0x59, 0x00);
    f.crtc(0x5A, 0x0A);                      // the position Windows 95 programs
    f.crtc(0x6A, 0x00);
    f.crtc(0x53, 0x10);                      // MMIO on: engine phase
    f.crtc(0x58, 0x10);                      // linear addressing on: 64 KiB window
    CHECK_EQ(regions_at(f.bus, 0xA0000), aperture_regions);
    CHECK_EQ(regions_at(f.bus, 0xE0000000), 0);

    // Engine phase: the enhanced registers through the A0000h overlay
    // (A0000h + register offset, Table 13-1).
    f.crtc(0x58, 0x00);
    CHECK_EQ(regions_at(f.bus, 0xA0000), aperture_regions);
    f.bus.write16(0xA86E8, 0x0123);
    CHECK_EQ(f.rr(0x86E8), 0x0123);
    f.bus.write32(0xAA2E8, 0x00000022);
    f.bus.write32(0xAA6E8, 0x00000011);
    f.bus.write32(0xA8134, 0x00270007);      // fg mix NEW, bg mix NEW
    f.bus.write32(0xA8140, 0x0000A000);      // pixel control: fg mix always
    f.bus.write32(0xAAAE8, 0xFFFFFFFF);      // write mask
    f.bus.write32(0xA8148, (3u << 16) | 3u); // width-1, height-1
    f.bus.write32(0xA8100, (10u << 16) | 20u);
    f.bus.write16(0xA8118, 0x40B1);          // rectangle fill
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x)
            CHECK_EQ(f.s3.read_vram8(u32((20 + y) * 640 + 10 + x)), 0x11);

    // Banked phase: the same range is the window into the selected page.
    f.crtc(0x58, 0x10);
    f.crtc(0x53, 0x00);
    f.seq(0x04, 0x03);
    f.crtc(0x35, 0x06);
    f.bus.write32(0xA0000 + 0x7020u, 0x11223344u);
    CHECK_EQ(f.s3.read_vram8(0x67020u), 0x44);
    CHECK_EQ(f.s3.read_vram8(0x67023u), 0x11);
    CHECK_EQ(f.s3.read_vram8(0x07020u), 0x00);

    // A non-zero CR6A overrides the old CPU base bits (CR6A description).
    f.crtc(0x6A, 0x02);
    f.bus.write8(0xA0000 + 0x1234u, 0x99);
    CHECK_EQ(f.s3.read_vram8(0x21234u), 0x99);
    f.crtc(0x6A, 0x00);
}

// Bus::unmap() removes every region overlapping its range.  The S3 maps its
// option ROM under the PAM shadow window at C0000h and moves its BAR windows
// over ranges other decodes may own, so it may only take its own mapping away.
TEST(s3_unmapping_windows_spares_overlapping_regions) {
    Fix f;
    ByteStore shadow(0x40000);
    f.bus.map_mmio(0xC0000, 0x40000, &shadow, "PAM BIOS shadow");
    std::vector<u8> rom(0x8000, 0x90);
    rom[0] = 0x55;
    rom[1] = 0xAA;
    f.s3.load_option_rom(rom);
    f.s3.config_write32(0x30, 0x000C0001u);
    CHECK_EQ(f.bus.read8(0xC0000), 0x55);   // option ROM decode
    CHECK_EQ(f.bus.read8(0xC8000), 0xA5);   // system part of the shadow window
    f.s3.config_write32(0x30, 0x00000000u); // decode disabled
    CHECK_EQ(f.bus.read8(0xC0000), 0xA5);
    CHECK_EQ(f.bus.read8(0xC7FFF), 0xA5);

    ByteStore bus_master(0x200000);
    f.bus.map_mmio(0xDFF00000, 0x200000, &bus_master, "bus master window");
    f.set_bar_windows();
    f.bus.write8(0xE0000000, 0x33);         // not decoded by the S3
    f.unlock();
    f.crtc(0x40, 0x31);
    f.crtc(0x58, 0x13);                     // 4 MiB window at BAR0
    f.bus.write8(0xE0000000, 0x5A);
    CHECK_EQ(f.s3.read_vram8(0), 0x5A);
    f.s3.config_write32(0x10, 0xE4000000u); // BAR0 moved (64 MiB aligned)
    CHECK_EQ(f.bus.read8(0xE0000000), 0x33); // the other decode is still there
    CHECK_EQ(f.s3.read_vram8(0), 0x5A);
    CHECK_EQ(f.bus.read8(0xE4000000), 0x5A);
}
