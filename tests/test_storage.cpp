// Storage tests: ATA PIO/IDENTIFY/sector round-trip, ATAPI ISO reads and the
// 82077AA floppy controller with ISA DMA channel 2.
#include "storage.hpp"
#include "disk_inspect.hpp"
#include "dma.hpp"
#include "machine.hpp"
#include "state.hpp"
#include "tests/test.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <vector>

namespace fs = std::filesystem;

namespace {

using namespace oldbox;

std::string unique_path(const char* tag) {
    static int counter = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return (std::filesystem::temp_directory_path() /
            std::format("oldbox_{}_{}_{}.img", tag, stamp, ++counter)).string();
}

std::string make_image(const char* tag, size_t bytes, u8 fill = 0) {
    const std::string path = unique_path(tag);
    write_file(path, std::vector<u8>(bytes, fill));
    return path;
}

void drop(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

std::string identify_string(const u16* id, int first_word, int words) {
    std::string s;
    // ATA-4 6.2.1: ASCII is big-endian inside each word (first character in
    // the high byte), unlike the little-endian numeric fields.
    for (int i = 0; i < words; ++i) {
        s.push_back(char(id[first_word + i] >> 8));
        s.push_back(char(id[first_word + i] & 0xFF));
    }
    while (!s.empty() && s.back() == ' ') s.pop_back();
    return s;
}

struct IrqLog {
    int last_line = -1;
    int assertions = 0;
    bool level = false;
    AtaController::IrqFn ata() {
        return [this](int line, bool high) {
            last_line = line;
            if (high) ++assertions;
            level = high;
        };
    }
    FloppyController::IrqFn fdc() {
        return [this](int line, bool high) {
            last_line = line;
            if (high) ++assertions;
            level = high;
        };
    }
};

void program_dma2(Dma& dma, u32 address, u16 byte_count) {
    dma.io_write8(0x0A, 0x06); // mask channel 2
    dma.io_write8(0x0C, 0x00); // clear flip-flop
    dma.io_write8(0x04, u8(address));
    dma.io_write8(0x04, u8(address >> 8));
    dma.io_write8(0x81, u8(address >> 16));
    dma.io_write8(0x05, u8(byte_count));
    dma.io_write8(0x05, u8(byte_count >> 8));
    dma.io_write8(0x0B, 0x46); // single, increment, memory write
    dma.io_write8(0x0A, 0x02); // unmask channel 2
}

void fdc_command(Bus& bus, std::initializer_list<u8> bytes) {
    for (u8 b : bytes) bus.io_write8(0x3F5, b);
}

std::vector<u8> fdc_result(Bus& bus, int count) {
    std::vector<u8> out;
    for (int i = 0; i < count; ++i) out.push_back(bus.io_read8(0x3F5));
    return out;
}

void ata_select(Bus& bus, u16 base, u8 drive) {
    bus.io_write8(u16(base + 6), drive);
}
void ata_set_lba(Bus& bus, u16 base, u32 lba, u8 count) {
    bus.io_write8(u16(base + 2), count);
    bus.io_write8(u16(base + 3), u8(lba));
    bus.io_write8(u16(base + 4), u8(lba >> 8));
    bus.io_write8(u16(base + 5), u8(lba >> 16));
    bus.io_write8(u16(base + 6), u8(0xE0 | ((lba >> 24) & 0x0F)));
}

std::vector<u16> read_identify(Bus& bus, u16 base) {
    bus.io_write8(u16(base + 7), 0xEC);
    (void)bus.io_read8(u16(base + 7));
    std::vector<u16> id(256);
    for (int i = 0; i < 256; ++i) id[size_t(i)] = bus.io_read16(base);
    return id;
}

// A base name with spaces, so the CUE parser's quoted FILE handling and its
// resolve-relative-to-the-sheet rule are both exercised.
std::string unique_stem(const char* tag) {
    static int counter = 0;
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return (std::filesystem::temp_directory_path() /
            std::format("oldbox {} {} {}", tag, stamp, ++counter)).string();
}

void atapi_packet(Bus& bus, u16 base, const std::array<u8, 12>& cdb) {
    bus.io_write8(u16(base + 7), 0xA0); // PACKET
    for (u8 b : cdb) bus.io_write8(base, b);
}

std::vector<u8> atapi_read(Bus& bus, u16 base, size_t bytes) {
    std::vector<u8> out(bytes);
    for (size_t i = 0; i < bytes; ++i) out[i] = bus.io_read8(base);
    (void)bus.io_read8(u16(base + 7)); // acknowledge command completion
    return out;
}

// Build one MODE1/2352 sector: 12-byte sync, 4-byte header, 2048-byte user
// data, then zero EDC/reserved/ECC (the emulator never validates them).
void append_mode1_sector(std::vector<u8>& image, u32 lba, const std::vector<u8>& user) {
    const size_t off = image.size();
    image.resize(off + 2352, 0);
    image[off + 1] = 0xFF;
    for (int i = 2; i <= 10; ++i) image[off + size_t(i)] = 0xFF;
    const u32 frames = lba + 150;
    image[off + 12] = u8(frames / (60 * 75));
    image[off + 13] = u8((frames / 75) % 60);
    image[off + 14] = u8(frames % 75);
    image[off + 15] = 0x01;
    std::memcpy(image.data() + off + 16, user.data(), std::min<size_t>(2048, user.size()));
}

void append_audio_sector(std::vector<u8>& image, const i16* frames, u32 count) {
    const size_t off = image.size();
    image.resize(off + 2352, 0);
    for (u32 i = 0; i < count && i < 588; ++i) {
        const u16 l = u16(frames[i * 2]);
        const u16 r = u16(frames[i * 2 + 1]);
        image[off + size_t(i) * 4 + 0] = u8(l);
        image[off + size_t(i) * 4 + 1] = u8(l >> 8);
        image[off + size_t(i) * 4 + 2] = u8(r);
        image[off + size_t(i) * 4 + 3] = u8(r >> 8);
    }
}

struct CddaDisc {
    const std::string stem = unique_stem("cdda transport");
    const std::string cue = stem + ".cue";
    const std::string bin = stem + ".bin";
    const std::string bios = stem + ".bios";
    const std::string snapshot = stem + ".obx";
    std::vector<i16> pcm;

    explicit CddaDisc(u32 audio_sectors = 2) : pcm(size_t(audio_sectors) * 588 * 2) {
        std::vector<u8> image;
        append_mode1_sector(image, 0, std::vector<u8>(2048, 0));
        append_mode1_sector(image, 1, std::vector<u8>(2048, 0));
        for (size_t i = 0; i < pcm.size(); ++i) pcm[i] = i16(1 + i % 30000);
        for (u32 i = 0; i < audio_sectors; ++i)
            append_audio_sector(image, pcm.data() + size_t(i) * 588 * 2, 588);
        write_file(bin, image);
        const auto sheet = std::format(
            "FILE \"{}\" BINARY\n"
            "  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
            "  TRACK 02 AUDIO\n    INDEX 01 00:00:02\n", fs::path(bin).filename().string());
        write_file(cue, std::vector<u8>(sheet.begin(), sheet.end()));
        // The integration fixture halts the CPU without executing firmware.
        write_file(bios, std::vector<u8>(0x10000, 0xFF));
    }

    ~CddaDisc() {
        for (const auto& path : {cue, bin, bios, snapshot}) drop(path);
    }

    SystemConfig config(u32 mhz, bool output = false) const {
        SystemConfig cfg;
        cfg.firmware.bios_path = bios;
        cfg.storage.cdrom_path = cue;
        cfg.memory.size_mb = 16;
        cfg.video.voodoo_enabled = false;
        cfg.sched_mhz = mhz;
        cfg.headless = true;
        cfg.no_sdl_audio = !output;
        cfg.audio.enabled = output;
        return cfg;
    }
};

void play_audio(Bus& bus, u8 start = 2, u8 sectors = 2) {
    ata_select(bus, 0x170, 0xA0);
    atapi_packet(bus, 0x170, {0x45, 0, 0, 0, 0, start, 0, 0, sectors, 0, 0, 0});
}

void pause_audio(Bus& bus, bool pause) {
    atapi_packet(bus, 0x170, {0x4B, 0, 0, 0, 0, 0, 0, 0, u8(!pause), 0, 0, 0});
}

void check_audio_position(Bus& bus, u8 status, u32 lba) {
    atapi_packet(bus, 0x170, {0x42, 0, 0, 1, 0, 0, 0, 0, 16, 0, 0, 0});
    const auto sub = atapi_read(bus, 0x170, 16);
    CHECK_EQ(sub[1], status);
    CHECK_EQ((u32(sub[8]) << 24) | (u32(sub[9]) << 16) | (u32(sub[10]) << 8) | sub[11], lba);
}

void advance_cdda_machine(Machine& machine, u64 cycles) {
    machine.cpu().state().halted = true;
    const auto before = machine.cpu().state().cycles;
    machine.run_slice((double(cycles) + 0.125) / (machine.sched_mhz() * 1'000'000.0));
    CHECK_EQ(machine.cpu().state().cycles - before, cycles);
}

} // namespace

TEST(ata_identify) {
    const std::string path = make_image("ata_identify", 2u * 1024 * 1024);
    Bus bus(4u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.attach_primary_master(path));

    // IDENTIFY DEVICE on the primary master.
    ata_select(bus, 0x1F0, 0xA0);
    bus.io_write8(0x1F7, 0xEC);
    ata.tick(100'000); // command execution latency before INTRQ
    CHECK_EQ(irq.last_line, 14);
    const u8 status = bus.io_read8(0x1F7);
    CHECK((status & 0x40) != 0); // DRDY
    CHECK((status & 0x08) != 0); // DRQ
    CHECK((status & 0x01) == 0); // no ERR

    u16 id[256]{};
    for (int i = 0; i < 256; ++i) id[i] = bus.io_read16(0x1F0);
    CHECK_EQ(int(id[0]), 0x0040);
    CHECK_EQ(identify_string(id, 27, 20), std::string("OLDBOX VIRTUAL HDD"));
    CHECK_EQ(u32(id[60]) | (u32(id[61]) << 16), 4096u);
    CHECK((id[49] & 0x0200) != 0); // LBA supported
    CHECK((id[49] & 0x0100) == 0); // DMA deliberately not advertised
    CHECK_EQ(int(id[64]), 0x0003); // PIO modes 3 and 4
    CHECK_EQ(int(id[88]), 0x0000); // no UDMA
    CHECK_EQ(int(id[63]), 0x0000); // no multiword DMA

    u32 sum = 0;
    for (int i = 0; i < 256; ++i) sum += id[i];
    CHECK_EQ(sum & 0xFFFFu, 0u);

    // After the transfer the device returns to idle.
    const u8 idle = bus.io_read8(0x1F7);
    CHECK((idle & 0x08) == 0);
    CHECK((idle & 0x40) != 0);
    CHECK(!irq.level); // status read acknowledged the interrupt

    // Alternate status is available at the legacy control block.
    CHECK((bus.io_read8(0x3F6) & 0x40) != 0);
    drop(path);
}

TEST(ata_sector_roundtrip) {
    const std::string path = make_image("ata_roundtrip", 1024u * 1024);
    Bus bus(4u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.attach_primary_master(path));

    // Write one sector at LBA 7.
    ata_set_lba(bus, 0x1F0, 7, 1);
    bus.io_write8(0x1F7, 0x30);
    CHECK_EQ(int(bus.io_read8(0x1F7)) & 0x08, 0x08);
    for (int i = 0; i < 256; ++i) {
        const u16 word = u16(0xA500 ^ u16(i * 37));
        bus.io_write16(0x1F0, word);
    }
    const u8 write_done = bus.io_read8(0x1F7);
    CHECK((write_done & 0x08) == 0);
    CHECK((write_done & 0x01) == 0);

    // The completed block is committed to the host image immediately; a
    // later FLUSH CACHE or a clean exit must not be the only thing keeping
    // the data.  The file must also keep its full size (no truncate/rewrite).
    {
        const auto committed = read_file(path);
        CHECK_EQ(committed.size(), 1024u * 1024u);
        CHECK_EQ(int(committed[7 * 512]), int(0x00));
        CHECK_EQ(int(committed[7 * 512 + 1]), int(0xA5));
    }

    // Read it back.
    ata_set_lba(bus, 0x1F0, 7, 1);
    bus.io_write8(0x1F7, 0x20);
    CHECK_EQ(int(bus.io_read8(0x1F7)) & 0x08, 0x08);
    for (int i = 0; i < 256; ++i) {
        const u16 expect = u16(0xA500 ^ u16(i * 37));
        CHECK_EQ(int(bus.io_read16(0x1F0)), int(expect));
    }

    // The same sector through LBA48 READ SECTORS EXT with zero high registers.
    ata_select(bus, 0x1F0, 0x40);
    bus.io_write8(0x1F2, 0);
    bus.io_write8(0x1F2, 1);
    bus.io_write8(0x1F3, 0);
    bus.io_write8(0x1F3, 7);
    bus.io_write8(0x1F4, 0);
    bus.io_write8(0x1F4, 0);
    bus.io_write8(0x1F5, 0);
    bus.io_write8(0x1F5, 0);
    bus.io_write8(0x1F7, 0x24);
    CHECK_EQ(int(bus.io_read8(0x1F7)) & 0x08, 0x08);
    for (int i = 0; i < 256; ++i) {
        const u16 expect = u16(0xA500 ^ u16(i * 37));
        CHECK_EQ(int(bus.io_read16(0x1F0)), int(expect));
    }

    // FLUSH CACHE persists the raw image.
    ata_select(bus, 0x1F0, 0xA0);
    bus.io_write8(0x1F7, 0xE7);
    (void)bus.io_read8(0x1F7);

    const auto on_disk = read_file(path);
    CHECK_EQ(int(on_disk[7 * 512]), int(0x00));
    CHECK_EQ(int(on_disk[7 * 512 + 1]), int(0xA5));
    drop(path);
}

TEST(ata_missing_drive) {
    Bus bus(1u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());

    ata_select(bus, 0x1F0, 0xA0);
    bus.io_write8(0x1F7, 0xEC);
    CHECK_EQ(int(bus.io_read8(0x1F7)), 0xFF); // floating bus on an empty channel
    CHECK_EQ(int(bus.io_read16(0x1F0)), 0xFFFF);
    CHECK_EQ(irq.assertions, 0);

    // Selecting the absent slave does not change the result.
    ata_select(bus, 0x1F0, 0xB0);
    CHECK_EQ(int(bus.io_read8(0x1F7)), 0xFF);
}

TEST(ata_reset_leaves_diagnostic_code_in_error_register) {
    // ATA spec (X3.221, diagnostics): after a power-on or SRST reset the
    // Error register holds the diagnostic code 01h ("no error detected")
    // while the Status ERR bit stays clear (50h = RDY|DSC on a ready
    // drive).  The Award BIOS asserts SRST through the Device Control
    // register (3F6h bit 2) and polls the Error register for exactly 01h;
    // without it INT 13h AH=00h fails with AH=05h ("reset failed") and
    // INT 19h skips the hard disk with "DISK BOOT FAILURE".
    const std::string path = make_image("ata_reset", 1024u * 1024);
    Bus bus(4u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.attach_primary_master(path));

    // The constructor reset already latched the diagnostic code.
    CHECK_EQ(int(bus.io_read8(0x1F1)), 0x01);
    CHECK_EQ(int(bus.io_read8(0x1F7)), 0x50);

    // A second reset through the Device Control register repeats it.
    bus.io_write8(0x3F6, 0x04); // SRST asserted
    CHECK_EQ(int(bus.io_read8(0x1F1)), 0x01);
    CHECK_EQ(int(bus.io_read8(0x1F7)), 0x50);
    bus.io_write8(0x3F6, 0x00); // SRST released
    CHECK_EQ(int(bus.io_read8(0x1F1)), 0x01);
    CHECK_EQ(int(bus.io_read8(0x1F7)), 0x50);

    // A real command failure still latches its code and raises ERR.
    bus.io_write8(0x1F2, 1);
    bus.io_write8(0x1F3, 0xFF); // LBA beyond the image
    bus.io_write8(0x1F4, 0xFF);
    bus.io_write8(0x1F5, 0xFF);
    bus.io_write8(0x1F7, 0x20); // READ SECTORS
    CHECK_EQ(int(bus.io_read8(0x1F1)), 0x10); // IDNF
    CHECK((bus.io_read8(0x1F7) & 0x01) != 0); // ERR set
    drop(path);
}

TEST(floppy_read_known_sector) {
    const std::string path = make_image("fdc_read", 1474560);
    {
        // Put a recognizable pattern in C=0/H=0/R=2 (the second sector).
        auto disk = read_file(path);
        for (int i = 0; i < 512; ++i) disk[512 + size_t(i)] = u8(i ^ 0x5A);
        write_file(path, disk);
    }

    Bus bus(4u * 1024 * 1024);
    Dma dma(bus);
    IrqLog irq;
    FloppyController fdc(bus, dma, irq.fdc());
    CHECK(fdc.attach(path));

    constexpr u32 buf = 0x10000;
    program_dma2(dma, buf, 512 - 1);

    bus.io_write8(0x3F2, 0x1C); // motor A on, DMA enable, nRESET, drive 0
    bus.io_write8(0x3F4, 0x00); // 500 kbit/s
    fdc_command(bus, {0x03, 0xDF, 0x02}); // SPECIFY
    fdc_command(bus, {0x07, 0x00});       // RECALIBRATE
    CHECK_EQ(irq.last_line, 6);
    fdc_command(bus, {0x08});             // SENSE INTERRUPT STATUS
    const auto sense = fdc_result(bus, 2);
    CHECK_EQ(int(sense[0]) & 0x20, 0x20);
    CHECK_EQ(int(sense[1]), 0);

    fdc_command(bus, {0x06, 0x00, 0x00, 0x00, 0x02, 0x02, 0x02, 0x1B, 0xFF});
    fdc.tick(1'000'000); // let the READ DATA execution phase finish
    CHECK_EQ(int(bus.io_read8(0x3F4)) & 0x40, 0x40); // result phase
    const auto result = fdc_result(bus, 7);
    CHECK_EQ(int(result[0]) & 0xC0, 0x00); // normal termination
    CHECK_EQ(int(result[1]), 0);
    CHECK_EQ(int(result[2]), 0);
    CHECK_EQ(int(result[4]), 0);          // head
    CHECK_EQ(int(result[5]), 2);          // sector

    for (int i = 0; i < 512; ++i) {
        CHECK_EQ(int(bus.read8(buf + u32(i))), int(u8(i ^ 0x5A)));
    }
    CHECK(dma.terminal_count(2));
    drop(path);
}

TEST(floppy_write_roundtrip) {
    const std::string path = make_image("fdc_write", 1474560);
    {
        Bus bus(4u * 1024 * 1024);
        Dma dma(bus);
        IrqLog irq;
        FloppyController fdc(bus, dma, irq.fdc());
        CHECK(fdc.attach(path));

        constexpr u32 buf = 0x20000;
        for (int i = 0; i < 512; ++i) bus.write8(buf + u32(i), u8(i * 3 + 1));
        program_dma2(dma, buf, 512 - 1);

        bus.io_write8(0x3F2, 0x1C);
        fdc_command(bus, {0x03, 0xDF, 0x02});
        fdc_command(bus, {0x05, 0x00, 0x00, 0x00, 0x03, 0x02, 0x03, 0x1B, 0xFF});
        fdc.tick(1'000'000); // WRITE DATA execution phase
        const auto result = fdc_result(bus, 7);
        CHECK_EQ(int(result[0]) & 0xC0, 0x00);
        CHECK_EQ(int(result[5]), 3);
        CHECK(dma.terminal_count(2));

        for (int i = 0; i < 512; ++i) bus.write8(buf + u32(i), 0);
        program_dma2(dma, buf, 512 - 1);
        fdc_command(bus, {0x06, 0x00, 0x00, 0x00, 0x03, 0x02, 0x03, 0x1B, 0xFF});
        fdc.tick(1'000'000); // READ DATA execution phase
        const auto read_result = fdc_result(bus, 7);
        CHECK_EQ(int(read_result[0]) & 0xC0, 0x00);
        for (int i = 0; i < 512; ++i) {
            CHECK_EQ(int(bus.read8(buf + u32(i))), int(u8(i * 3 + 1)));
        }
    }
    drop(path);
}

TEST(floppy_missing_media) {
    Bus bus(1u * 1024 * 1024);
    Dma dma(bus);
    IrqLog irq;
    FloppyController fdc(bus, dma, irq.fdc());

    bus.io_write8(0x3F2, 0x1C); // motor on, but no media attached
    fdc_command(bus, {0x04, 0x00}); // SENSE DRIVE STATUS
    const auto st3 = fdc_result(bus, 1);
    CHECK_EQ(int(st3[0]) & 0xC0, 0x00); // no fault, no write protect

    fdc_command(bus, {0x06, 0x00, 0x00, 0x00, 0x01, 0x02, 0x12, 0x1B, 0xFF});
    CHECK_EQ(irq.last_line, 6);
    const auto result = fdc_result(bus, 7);
    CHECK_EQ(int(result[0]) & 0x40, 0x40); // abnormal termination
    CHECK_EQ(int(result[0]) & 0x08, 0x08); // not ready
    CHECK_EQ(int(result[1]) & 0x04, 0x04); // no data
    // With no media the change line stays active.
    CHECK_EQ(int(bus.io_read8(0x3F7)) & 0x80, 0x80);
}

TEST(floppy_disk_change_line_and_seek) {
    Bus bus(1u * 1024 * 1024);
    Dma dma(bus);
    IrqLog irq;
    FloppyController fdc(bus, dma, irq.fdc());
    const std::string path = make_image("fdc_change", 1474560);
    CHECK(fdc.attach(path));

    // A freshly inserted disk latches the change line (DIR bit 7 = 1).
    CHECK_EQ(int(bus.io_read8(0x3F7)) & 0x80, 0x80);
    // A head step clears it (82077AA section 2.1.8a).
    bus.io_write8(0x3F2, 0x1C);
    fdc_command(bus, {0x07, 0x00}); // RECALIBRATE
    fdc_command(bus, {0x08});       // SENSE INTERRUPT STATUS
    const auto sense = fdc_result(bus, 2);
    CHECK_EQ(int(sense[0]) & 0xC0, 0x00); // seek end, no error
    CHECK_EQ(int(bus.io_read8(0x3F7)) & 0x80, 0x00);
    drop(path);
}

TEST(atapi_inquiry_and_iso_read) {
    constexpr u32 iso_sectors = 20;
    std::vector<u8> iso(size_t(iso_sectors) * 2048, 0);
    // ISO9660 primary volume descriptor in logical sector 16.
    u8* pvd = iso.data() + 16 * 2048;
    pvd[0] = 0x01;
    std::memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 0x01;
    put_le32(pvd + 80, iso_sectors); // volume space size
    put_le32(pvd + 84, iso_sectors);
    // Payload sector used by READ(10).
    std::memcpy(iso.data() + 18 * 2048, "HELLO OLDBOX CD!", 16);

    const std::string path = unique_path("atapi");
    write_file(path, iso);

    Bus bus(2u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.mount_cdrom(path));

    // Secondary master, PACKET command.
    ata_select(bus, 0x170, 0xA0);
    bus.io_write8(0x177, 0xA0);
    ata.tick(100'000); // command execution latency before INTRQ
    CHECK_EQ(irq.last_line, 15);
    CHECK_EQ(int(bus.io_read8(0x177)) & 0x08, 0x08); // command packet requested
    CHECK_EQ(int(bus.io_read8(0x172)), 0x01);       // interrupt reason: CoD=1
    CHECK_EQ(int(bus.io_read8(0x174)), 0x0C);       // byte count low: 12-byte CDB
    CHECK_EQ(int(bus.io_read8(0x175)), 0x00);       // byte count high

    const u8 inquiry[12] = {0x12, 0, 0, 0, 36, 0, 0, 0, 0, 0, 0, 0};
    for (u8 b : inquiry) bus.io_write8(0x170, b);
    CHECK_EQ(int(bus.io_read8(0x177)) & 0x08, 0x08); // data-in
    std::vector<u8> inq(36);
    for (int i = 0; i < 36; ++i) inq[size_t(i)] = bus.io_read8(0x170);
    CHECK_EQ(int(inq[0]), 0x05);
    CHECK_EQ(std::string(reinterpret_cast<char*>(inq.data() + 8), 8), std::string("OLDBOX  "));
    CHECK_EQ(std::string(reinterpret_cast<char*>(inq.data() + 16), 16),
             std::string("VIRTUAL CD-ROM  "));
    (void)bus.io_read8(0x177);

    // READ(10) LBA 18, one 2048-byte sector. Each SCSI command needs a new
    // PACKET command phase.
    bus.io_write8(0x177, 0xA0);
    const u8 read10[12] = {0x28, 0, 0, 0, 0, 18, 0, 0, 1, 0, 0, 0};
    for (u8 b : read10) bus.io_write8(0x170, b);
    CHECK_EQ(int(bus.io_read8(0x177)) & 0x08, 0x08);
    std::vector<u8> payload(2048);
    for (int i = 0; i < 2048; ++i) payload[size_t(i)] = bus.io_read8(0x170);
    CHECK_EQ(std::string(reinterpret_cast<char*>(payload.data()), 16),
             std::string("HELLO OLDBOX CD!"));
    (void)bus.io_read8(0x177);

    // READ TOC format 0: track 1 and lead-out.
    bus.io_write8(0x177, 0xA0);
    const u8 read_toc[12] = {0x43, 0, 0, 0, 0, 0, 1, 0, 20, 0, 0, 0};
    for (u8 b : read_toc) bus.io_write8(0x170, b);
    std::vector<u8> toc(20);
    for (int i = 0; i < 20; ++i) toc[size_t(i)] = bus.io_read8(0x170);
    CHECK_EQ(int(toc[0]), 0x00);
    CHECK_EQ(int(toc[1]), 0x12); // 2 + two 8-byte descriptors
    CHECK_EQ(int(toc[2]), 1);
    CHECK_EQ(int(toc[3]), 1);
    CHECK_EQ(int(toc[5]), 0x14); // ADR/control: data track
    CHECK_EQ(int(toc[6]), 1);
    CHECK_EQ(int(toc[14]), 0xAA); // lead-out
    CHECK_EQ(int(toc[19]), 20);   // volume size in LBA

    drop(path);
}

TEST(atapi_data_in_reports_byte_count_and_interrupt_reason) {
    // The byte count registers are the ATAPI data transfer contract with the
    // host driver: after the command packet the device must report the size
    // of the DRQ data block (capped by the limit the host wrote before
    // PACKET), and the Sector Count register must hold the interrupt reason
    // (CoD/IO bits).  QCDROM sizes its rep insw loop from these registers; a
    // stale phase marker in the byte count low register makes it read
    // 0x0802 instead of 0x0800 and run a drain loop past the sector buffer.
    constexpr u32 iso_sectors = 20;
    std::vector<u8> iso(size_t(iso_sectors) * 2048, 0);
    u8* pvd = iso.data() + 16 * 2048;
    pvd[0] = 0x01;
    std::memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 0x01;
    put_le32(pvd + 80, iso_sectors);
    put_le32(pvd + 84, iso_sectors);
    std::memcpy(iso.data() + 18 * 2048, "HELLO OLDBOX CD!", 16);
    const std::string path = unique_path("atapi");
    write_file(path, iso);

    Bus bus(2u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.mount_cdrom(path));
    ata_select(bus, 0x170, 0xA0);

    // Host byte count limit 0x0800 (2048), exactly what QCDROM writes.
    bus.io_write8(0x174, 0x00);
    bus.io_write8(0x175, 0x08);
    bus.io_write8(0x177, 0xA0); // PACKET
    ata.tick(100'000);
    // Command packet phase: interrupt reason CoD=1/IO=0, byte count = 12.
    CHECK_EQ(int(bus.io_read8(0x172)), 0x01);
    CHECK_EQ(int(bus.io_read8(0x174)), 0x0C);
    CHECK_EQ(int(bus.io_read8(0x175)), 0x00);
    const u8 read10[12] = {0x28, 0, 0, 0, 0, 18, 0, 0, 1, 0, 0, 0};
    for (u8 b : read10) bus.io_write8(0x170, b);

    // Data-in phase: interrupt reason IO=1/CoD=0, byte count = the DRQ block
    // (one 2048-byte sector: the rest of the transfer, capped by the limit).
    CHECK_EQ(int(bus.io_read8(0x172)), 0x02);
    CHECK_EQ(int(bus.io_read8(0x174)), 0x00);
    CHECK_EQ(int(bus.io_read8(0x175)), 0x08);

    // While the sector drains the byte count follows the rest of the block.
    for (int i = 0; i < 512; ++i) (void)bus.io_read16(0x170);
    CHECK_EQ(int(bus.io_read8(0x174)), 0x00);
    CHECK_EQ(int(bus.io_read8(0x175)), 0x04);
    for (int i = 0; i < 512; ++i) (void)bus.io_read16(0x170);

    // Completion: DRQ clear, interrupt reason IO=1/CoD=1, byte count 0.
    CHECK_EQ(int(bus.io_read8(0x177)) & 0x08, 0x00);
    CHECK_EQ(int(bus.io_read8(0x172)), 0x03);
    CHECK_EQ(int(bus.io_read8(0x174)), 0x00);
    CHECK_EQ(int(bus.io_read8(0x175)), 0x00);
    drop(path);
}

TEST(atapi_byte_count_limit_splits_large_read_into_blocks) {
    // A real device never transfers more per DRQ block than the byte count
    // limit the host wrote before PACKET.  With a 2048-byte limit a
    // two-sector READ(10) reports 2048 in the byte count registers, keeps
    // DRQ asserted between the blocks and completes only after both.
    constexpr u32 iso_sectors = 20;
    std::vector<u8> iso(size_t(iso_sectors) * 2048, 0);
    u8* pvd = iso.data() + 16 * 2048;
    pvd[0] = 0x01;
    std::memcpy(pvd + 1, "CD001", 5);
    pvd[6] = 0x01;
    put_le32(pvd + 80, iso_sectors);
    put_le32(pvd + 84, iso_sectors);
    std::memcpy(iso.data() + 18 * 2048, "HELLO OLDBOX CD!", 16);
    const std::string path = unique_path("atapi");
    write_file(path, iso);

    Bus bus(2u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.mount_cdrom(path));
    ata_select(bus, 0x170, 0xA0);

    bus.io_write8(0x174, 0x00);
    bus.io_write8(0x175, 0x08);
    bus.io_write8(0x177, 0xA0);
    ata.tick(100'000);
    const u8 read10[12] = {0x28, 0, 0, 0, 0, 18, 0, 0, 2, 0, 0, 0};
    for (u8 b : read10) bus.io_write8(0x170, b);

    // First DRQ block is capped at 2048 even though the command carries 4096.
    CHECK_EQ(int(bus.io_read8(0x174)), 0x00);
    CHECK_EQ(int(bus.io_read8(0x175)), 0x08);
    for (int i = 0; i < 2048; ++i) (void)bus.io_read8(0x170);

    // DRQ stays asserted for the second block; the byte count reports it.
    CHECK_EQ(int(bus.io_read8(0x177)) & 0x08, 0x08);
    CHECK_EQ(int(bus.io_read8(0x174)), 0x00);
    CHECK_EQ(int(bus.io_read8(0x175)), 0x08);
    for (int i = 0; i < 2048; ++i) (void)bus.io_read8(0x170);

    CHECK_EQ(int(bus.io_read8(0x177)) & 0x08, 0x00);
    CHECK_EQ(int(bus.io_read8(0x172)), 0x03);
    drop(path);
}

TEST(ata_pci_config_compat_channels) {
    const std::string path = make_image("ata_pci", 1024u * 1024);
    Bus bus(2u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.attach_primary_master(path));

    CHECK_EQ(int(ata.vendor_id()), 0x8086);
    CHECK_EQ(int(ata.device_id()), 0x7111);
    CHECK_EQ(int(ata.class_code()), 0x01);
    CHECK_EQ(int(ata.subclass()), 0x01);
    CHECK_EQ(int(ata.config_read8(0x09)), 0x80); // bus-master capable, ISA compat

    // Per the 82371AB datasheet (section 5.1) the IDE function has no
    // channel BARs: offsets 10h-1Fh read as hardwired zero and ignore
    // writes.  A movable BAR there makes the PCI arbiter treat the AT
    // control block (e.g. 3F4h-3F7h) as a relocatable PCI window, which
    // collides with the 82077AA floppy ports; Windows 95 then fails the
    // resource assignment for the whole function and esdi_506.pdr aborts
    // init on both channels, leaving no protected-mode IDE and no CDFS
    // CD-ROM drive letter.
    for (u8 off = 0x10; off <= 0x1c; off += 4) CHECK_EQ(ata.config_read32(off), 0u);
    ata.config_write32(0x10, 0xFFFFFFFFu);
    ata.config_write32(0x14, 0x000003F4u);
    ata.config_write32(0x1C, 0x00000374u);
    for (u8 off = 0x10; off <= 0x1c; off += 4) CHECK_EQ(ata.config_read32(off), 0u);

    // BMIA (20h-23h) is the only base address register: 16 I/O bytes.
    CHECK_EQ(int(ata.bar_size(4)), 16);
    ata.config_write32(0x20, 0xFFFFFFFFu);
    CHECK_EQ(ata.config_read32(0x20), 0xFFFFFFF1u); // 16-byte BAR probe
    ata.config_write32(0x20, 0x00002200u);
    ata.config_write32(0x04, 0x00000005u); // IOSE + BME

    // The command/control blocks stay at the compatibility addresses
    // regardless of the BAR probe above; BMIA decodes while IOSE is set.
    const auto id = read_identify(bus, 0x1F0);
    CHECK_EQ(identify_string(id.data(), 27, 20), std::string("OLDBOX VIRTUAL HDD"));
    CHECK_EQ(u32(id[60]) | (u32(id[61]) << 16), 2048u);
    CHECK((bus.io_read8(0x3F6) & 0x40) != 0); // alternate status

    // Bus-master register block is decoded, even though PIO is used.
    bus.io_write32(0x2204, 0x12345678u);
    CHECK_EQ(bus.io_read32(0x2204), 0x12345678u);
    bus.io_write8(0x2202, 0x40); // drive 1 DMA capable bit
    CHECK_EQ(int(bus.io_read8(0x2202)), 0x40);

    // Disabling I/O removes the BMIA decode but compatibility-mode ports
    // keep answering: the legacy ranges are not gated by PCICMD.IOSE.
    ata.config_write32(0x04, 0x00000000u);
    CHECK_EQ(int(bus.io_read8(0x2204)), 0xFF);
    CHECK((bus.io_read8(0x1F7) & 0x40) != 0);
    drop(path);
}

TEST(ata_command_set) {
    std::vector<u8> image(1024u * 1024);
    for (u32 sec = 0; sec < 8; ++sec) {
        for (u32 i = 0; i < 512; ++i) image[size_t(sec) * 512 + i] = u8(sec * 17 + i);
    }
    const std::string path = unique_path("ata_cmds");
    write_file(path, image);

    Bus bus(2u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.attach_primary_master(path));

    // SET FEATURES: PIO mode 3.
    ata_select(bus, 0x1F0, 0xA0);
    bus.io_write8(0x1F1, 0x03);
    bus.io_write8(0x1F2, 0x0B);
    bus.io_write8(0x1F7, 0xEF);
    CHECK_EQ(int(bus.io_read8(0x1F7)) & 0x01, 0x00);
    auto id = read_identify(bus, 0x1F0);
    CHECK_EQ(int(id[51]), 0x0300);

    // SET MULTIPLE MODE: 4 sectors.
    bus.io_write8(0x1F2, 4);
    bus.io_write8(0x1F7, 0xC6);
    CHECK_EQ(int(bus.io_read8(0x1F7)) & 0x01, 0x00);

    // READ MULTIPLE: 8 sectors in two 4-sector DRQ blocks.
    ata_select(bus, 0x1F0, 0xE0);
    bus.io_write8(0x1F2, 8);
    bus.io_write8(0x1F3, 0);
    bus.io_write8(0x1F4, 0);
    bus.io_write8(0x1F5, 0);
    bus.io_write8(0x1F7, 0xC4);
    for (u32 block = 0; block < 2; ++block) {
        CHECK_EQ(int(bus.io_read8(0x1F7)) & 0x08, 0x08);
        for (u32 sec = block * 4; sec < block * 4 + 4; ++sec) {
            for (u32 i = 0; i < 256; ++i) {
                const u16 word = u16(image[size_t(sec) * 512 + i * 2]) |
                                 (u16(image[size_t(sec) * 512 + i * 2 + 1]) << 8);
                CHECK_EQ(int(bus.io_read16(0x1F0)), int(word));
            }
        }
    }
    CHECK_EQ(int(bus.io_read8(0x1F7)) & 0x08, 0x00);

    // INITIALIZE DEVICE PARAMETERS: 16 heads, 63 sectors/track.
    ata_select(bus, 0x1F0, 0xAF);
    bus.io_write8(0x1F2, 63);
    bus.io_write8(0x1F7, 0x91);
    CHECK_EQ(int(bus.io_read8(0x1F7)) & 0x01, 0x00);
    id = read_identify(bus, 0x1F0);
    CHECK_EQ(int(id[3]), 16);
    CHECK_EQ(int(id[6]), 63);

    // Power management.
    ata_select(bus, 0x1F0, 0xA0);
    bus.io_write8(0x1F7, 0xE5); // CHECK POWER MODE
    CHECK_EQ(int(bus.io_read8(0x1F2)), 0x00);
    bus.io_write8(0x1F7, 0xE0); // STANDBY IMMEDIATE
    bus.io_write8(0x1F7, 0xE5);
    CHECK_EQ(int(bus.io_read8(0x1F2)), 0xFF);
    bus.io_write8(0x1F7, 0xE1); // IDLE IMMEDIATE
    bus.io_write8(0x1F7, 0xE5);
    CHECK_EQ(int(bus.io_read8(0x1F2)), 0x00);

    // READ NATIVE MAX ADDRESS returns capacity - 1.
    bus.io_write8(0x1F7, 0xF8);
    CHECK_EQ(int(bus.io_read8(0x1F3)), 0xFF);
    CHECK_EQ(int(bus.io_read8(0x1F4)), 0x07);

    // DEVICE RESET leaves the drive ready.
    bus.io_write8(0x1F7, 0x08);
    CHECK_EQ(int(bus.io_read8(0x1F7)) & 0x40, 0x40);
    drop(path);
}
TEST(floppy_write_protected) {
    const std::string path = make_image("fdc_ro", 1474560);
    fs::permissions(path, fs::perms::owner_read | fs::perms::group_read |
                             fs::perms::others_read, fs::perm_options::replace);
    {
        Bus bus(1u * 1024 * 1024);
        Dma dma(bus);
        IrqLog irq;
        FloppyController fdc(bus, dma, irq.fdc());
        CHECK(fdc.attach(path));
        CHECK(fdc.status().find("write-protected") != std::string::npos);

        bus.io_write8(0x3F2, 0x1C);
        fdc_command(bus, {0x04, 0x00}); // SENSE DRIVE STATUS
        const auto st3 = fdc_result(bus, 1);
        CHECK_EQ(int(st3[0]) & 0x40, 0x40); // ST3 write-protect bit

        fdc_command(bus, {0x05, 0x00, 0x00, 0x00, 0x01, 0x02, 0x01, 0x1B, 0xFF});
        const auto result = fdc_result(bus, 7);
        CHECK_EQ(int(result[0]) & 0x40, 0x40); // abnormal termination
        CHECK_EQ(int(result[1]) & 0x02, 0x02); // not writable
    }
    fs::permissions(path, fs::perms::owner_read | fs::perms::owner_write,
                    fs::perm_options::replace);
    drop(path);
}

TEST(floppy_read_chs_reads_sector) {
    Bus bus(1 * megabyte);
    Dma dma(bus);
    FloppyController fdc(bus, dma, [](int, bool) {});
    CHECK(fdc.attach("assets/floppy/blank1440.img"));
    u8 sector[512];
    CHECK(fdc.read_chs(0, 0, 1, sector));
    CHECK_EQ(sector[0], 0u);
    CHECK(!fdc.read_chs(80, 0, 1, sector));
}

TEST(floppy_drive_b_media_commands) {
    Bus bus(4u * 1024 * 1024);
    Dma dma(bus);
    IrqLog irq;
    FloppyController fdc(bus, dma, irq.fdc());
    // Build a tiny 720K B: image with a pattern in its first sector.
    const std::string path = make_image("fdc_b", 737280);
    {
        auto disk = read_file(path);
        for (int i = 0; i < 512; ++i) disk[size_t(i)] = u8(i ^ 0x33);
        write_file(path, disk);
    }
    CHECK(fdc.attach_b(path));

    constexpr u32 buf = 0x10000;
    program_dma2(dma, buf, 512 - 1);
    bus.io_write8(0x3F2, 0x1D); // motor A on, DMA enable, nRESET, drive 1
    fdc_command(bus, {0x03, 0xDF, 0x02}); // SPECIFY
    fdc_command(bus, {0x07, 0x01});       // RECALIBRATE drive 1
    CHECK_EQ(irq.last_line, 6);
    fdc_command(bus, {0x08});             // SENSE INTERRUPT STATUS
    const auto sense = fdc_result(bus, 2);
    CHECK_EQ(int(sense[0]) & 0x21, 0x21); // SE + DS1
    // READ DATA on drive 1 transfers B:'s media through DMA.
    fdc_command(bus, {0x06, 0x01, 0x00, 0x00, 0x01, 0x02, 0x01, 0x1B, 0xFF});
    fdc.tick(1'000'000);
    const auto result = fdc_result(bus, 7);
    CHECK_EQ(int(result[0]) & 0xC0, 0x00); // normal termination
    CHECK_EQ(int(result[0]) & 0x01, 0x01); // DS1
    for (int i = 0; i < 512; ++i) {
        CHECK_EQ(int(bus.read8(buf + u32(i))), int(u8(i ^ 0x33)));
    }
    CHECK(dma.terminal_count(2));
    drop(path);
}

TEST(cue_bin_mode1_and_cdda_playback) {
    const std::string stem = unique_stem("cue audio");
    const std::string cue_path = stem + ".cue";
    const std::string bin_path = stem + ".bin";

    std::vector<u8> bin;
    std::vector<u8> pvd(2048, 0);
    pvd[0] = 0x01;
    std::memcpy(pvd.data() + 1, "CD001", 5);
    pvd[6] = 0x01;
    put_le32(pvd.data() + 80, 2); // ISO volume space size (data track only)
    append_mode1_sector(bin, 0, pvd);
    std::vector<u8> payload(2048, 0);
    std::memcpy(payload.data(), "HELLO CUE AUDIO!", 16);
    append_mode1_sector(bin, 1, payload);

    // Two complete CD-DA sectors = 1176 stereo frames at 44100 Hz.
    std::vector<i16> pcm(1176 * 2);
    for (u32 i = 0; i < 1176; ++i) {
        pcm[size_t(i) * 2] = i16(i32(i % 1000) - 500);
        pcm[size_t(i) * 2 + 1] = i16(-i32(i % 700));
    }
    append_audio_sector(bin, pcm.data(), 588);
    append_audio_sector(bin, pcm.data() + 588 * 2, 588);
    write_file(bin_path, bin);

    const std::string bin_name = std::filesystem::path(bin_path).filename().string();
    const std::string cue_text = std::format(
        "FILE \"{}\" BINARY\r\n"
        "  TRACK 01 MODE1/2352\r\n"
        "    INDEX 01 00:00:00\r\n"
        "  TRACK 02 AUDIO\r\n"
        "    INDEX 01 00:00:02\r\n", bin_name);
    write_file(cue_path, std::vector<u8>(cue_text.begin(), cue_text.end()));

    Bus bus(2u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.mount_cdrom(cue_path));
    CHECK_EQ(ata.cdrom_path(), cue_path);
    CHECK_EQ(ata.cdrom_track_count(), 2u);
    CHECK(!ata.cdrom_track_audio(0));
    CHECK(ata.cdrom_track_audio(1));
    CHECK_EQ(ata.cdrom_track_number(1), 2u);
    CHECK_EQ(ata.cdrom_track_start(1), 2u);
    CHECK_EQ(ata.cdrom_track_length(1), 2u);
    CHECK_EQ(ata.cdrom_sectors(), 4u);
    CHECK_EQ(ata.cdrom_bytes(), u64(bin.size()));

    ata_select(bus, 0x170, 0xA0);

    // READ(10) extracts the 2048-byte user field from the 2352-byte sector.
    atapi_packet(bus, 0x170, {0x28, 0, 0, 0, 0, 1, 0, 0, 1, 0, 0, 0});
    const auto read_payload = atapi_read(bus, 0x170, 2048);
    CHECK_EQ(std::string(reinterpret_cast<const char*>(read_payload.data()), 16),
             std::string("HELLO CUE AUDIO!"));

    // QCDROM's raw mode uses READ CD with all fields (CDB[9] = 0xF8): the
    // mode-1 sector must be reconstructed byte-for-byte as 12+4+2048+288.
    atapi_packet(bus, 0x170, {0xBE, 0x08, 0, 0, 0, 1, 0, 0, 1, 0xF8, 0, 0});
    const auto raw_sector = atapi_read(bus, 0x170, 2352);
    CHECK_EQ(std::memcmp(raw_sector.data(), bin.data() + 2352, 2352), 0);

    // User-data-only READ CD for a mode-1 track returns 2048 bytes.
    atapi_packet(bus, 0x170, {0xBE, 0x08, 0, 0, 0, 1, 0, 0, 1, 0x10, 0, 0});
    const auto cooked = atapi_read(bus, 0x170, 2048);
    CHECK_EQ(std::memcmp(cooked.data(), payload.data(), 2048), 0);

    // TOC format 0 with LBA addresses: data control 0x14, audio control 0x10.
    atapi_packet(bus, 0x170, {0x43, 0x00, 0x00, 0, 0, 0, 0, 0, 28, 0, 0, 0});
    const auto toc = atapi_read(bus, 0x170, 28);
    CHECK_EQ(int(toc[0]), 0x00);
    CHECK_EQ(int(toc[1]), 26); // 2 + three 8-byte descriptors
    CHECK_EQ(int(toc[2]), 1);
    CHECK_EQ(int(toc[3]), 2);
    CHECK_EQ(int(toc[4]), 0x00);
    CHECK_EQ(int(toc[5]), 0x14); // data track
    CHECK_EQ(int(toc[6]), 1);
    CHECK_EQ(int(toc[13]), 0x10); // audio track
    CHECK_EQ(int(toc[14]), 2);
    CHECK_EQ(int(toc[16]), 0);
    CHECK_EQ(int(toc[17]), 0);
    CHECK_EQ(int(toc[18]), 0);
    CHECK_EQ(int(toc[19]), 2); // track 2 starts at LBA 2
    CHECK_EQ(int(toc[22]), 0xAA); // lead-out
    CHECK_EQ(int(toc[27]), 4);    // lead-out LBA

    // Format 1 is multi-session info: one session and the first track of
    // that session.  QCDROM uses its byte 3/6 to select the data track.
    atapi_packet(bus, 0x170, {0x43, 0x00, 0x01, 0, 0, 0, 0, 0, 12, 0, 0, 0});
    const auto toc_multi = atapi_read(bus, 0x170, 12);
    CHECK_EQ(int(toc_multi[1]), 10); // 2 + one 8-byte descriptor
    CHECK_EQ(int(toc_multi[2]), 1);  // first complete session
    CHECK_EQ(int(toc_multi[3]), 1);  // last complete session (single session)
    CHECK_EQ(int(toc_multi[5]), 0x14);
    CHECK_EQ(int(toc_multi[6]), 1);  // first track of the session
    CHECK_EQ(int(toc_multi[8]), 0);
    CHECK_EQ(int(toc_multi[9]), 0);
    CHECK_EQ(int(toc_multi[10]), 0);
    CHECK_EQ(int(toc_multi[11]), 0); // session starts at LBA 0

    // The MSF bit (CDB[1] bit 1) is independent of the TOC format code.
    atapi_packet(bus, 0x170, {0x43, 0x02, 0x00, 0, 0, 0, 0, 0, 28, 0, 0, 0});
    const auto toc_msf = atapi_read(bus, 0x170, 28);
    CHECK_EQ(int(toc_msf[5]), 0x14);
    CHECK_EQ(int(toc_msf[17]), 0);
    CHECK_EQ(int(toc_msf[18]), 2); // track 2 at 00:02:02 (LBA 2 + 150)
    CHECK_EQ(int(toc_msf[19]), 2);
    CHECK_EQ(int(toc_msf[27]), 4); // lead-out at 00:02:04

    // MODE SENSE(10) page 2Ah advertises CD-DA/audio-play support; QCDROM
    // checks the 0x71 capability byte before enabling the MSCDEX audio calls.
    atapi_packet(bus, 0x170, {0x5A, 0, 0x2A, 0, 0, 0, 0, 0, 24, 0, 0, 0});
    const auto mode_2a = atapi_read(bus, 0x170, 24);
    CHECK_EQ(int(mode_2a[8]), 0x2A);
    CHECK_EQ(int(mode_2a[9]), 0x0E);
    CHECK_EQ(int(mode_2a[10]), 0x07);
    CHECK_EQ(int(mode_2a[12]), 0x71); // audio play + composite + digital port
    CHECK_EQ(int(mode_2a[13]), 0xFF); // CDDA supported and accurate

    // READ CD returns the raw 2352-byte CD-DA sectors.
    atapi_packet(bus, 0x170, {0xBE, 0x04, 0, 0, 0, 2, 0, 0, 2, 0x10, 0, 0});
    const auto audio_raw = atapi_read(bus, 0x170, 2 * 2352);
    CHECK_EQ(std::memcmp(audio_raw.data(), bin.data() + 2 * 2352, 2 * 2352), 0);

    // PLAY AUDIO(10): two blocks from track 2.  The drive emits the analog
    // stream that the card mixes through its CD input.
    atapi_packet(bus, 0x170, {0x45, 0, 0, 0, 0, 2, 0, 0, 2, 0, 0, 0});
    CHECK(ata.cdrom_audio_playing());
    CHECK_EQ(ata.cdrom_audio_lba(), 2u);
    std::vector<i16> rendered(1176 * 2);
    ata.tick(2 * 640'000); // two exact sectors at the controller's default 48 MHz
    CHECK(!ata.cdrom_audio_playing()); // completion precedes consumption
    ata.render_cd_audio(rendered, 44100);
    CHECK_EQ(std::memcmp(rendered.data(), pcm.data(), pcm.size() * sizeof(i16)), 0);
    ata.render_cd_audio(rendered, 44100);
    CHECK(std::all_of(rendered.begin(), rendered.end(), [](i16 v) { return v == 0; }));

    // PAUSE/RESUME freezes and restarts the transport position.
    atapi_packet(bus, 0x170, {0x45, 0, 0, 0, 0, 2, 0, 0, 2, 0, 0, 0});
    std::vector<i16> part(100 * 2);
    ata.tick((100ull * 48'000'000 + 44099) / 44100);
    ata.render_cd_audio(part, 44100);
    CHECK(std::equal(part.begin(), part.end(), pcm.begin()));
    const u32 before_pause = ata.cdrom_audio_lba();
    atapi_packet(bus, 0x170, {0x4B, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    CHECK(ata.cdrom_audio_paused());
    ata.tick(2 * 640'000);
    ata.render_cd_audio(part, 44100);
    CHECK(std::all_of(part.begin(), part.end(), [](i16 v) { return v == 0; }));
    CHECK_EQ(ata.cdrom_audio_lba(), before_pause);

    // READ SUB-CHANNEL reports "play in progress" and the current track.
    atapi_packet(bus, 0x170, {0x4B, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0}); // resume
    CHECK(ata.cdrom_audio_playing());
    atapi_packet(bus, 0x170, {0x42, 0, 0, 0, 0, 0, 0, 0, 16, 0, 0, 0});
    const auto sub = atapi_read(bus, 0x170, 16);
    CHECK_EQ(int(sub[1]), 0x11); // audio play in progress
    CHECK_EQ(int(sub[3]), 12);   // Q sub-channel length
    CHECK_EQ(int(sub[4]), 0x01); // current-position format
    CHECK_EQ(int(sub[6]), 2);    // track 2
    CHECK_EQ(int(sub[7]), 1);    // index 1
    CHECK_EQ(int(sub[11]), 2);   // LBA address format: current LBA 2

    // The TIME bit selects the MSF address layout instead.
    atapi_packet(bus, 0x170, {0x42, 0x02, 0, 0, 0, 0, 0, 0, 16, 0, 0, 0});
    const auto sub_msf = atapi_read(bus, 0x170, 16);
    CHECK_EQ(int(sub_msf[9]), 0);  // zero field before M/S/F
    CHECK_EQ(int(sub_msf[10]), 2); // 00:02:02 (LBA 2 + 150)
    CHECK_EQ(int(sub_msf[11]), 2);

    // MMC: a PLAY AUDIO length of zero is a no-op and must not stop the
    // transport that is already running.
    atapi_packet(bus, 0x170, {0x45, 0, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0});
    CHECK(ata.cdrom_audio_playing());

    atapi_packet(bus, 0x170, {0x4E, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    CHECK(!ata.cdrom_audio_playing());
    CHECK(ata.eject_cdrom());
    CHECK_EQ(ata.cdrom_track_count(), 0u);
    CHECK(!ata.cdrom_media_present());
    drop(cue_path);
    drop(bin_path);
}


TEST(cdda_guest_time_machine_transport) {
    CddaDisc disc;
    // Sound card absent, sound card present without host pulls, and live mixer.
    for (unsigned mode = 0; mode < 3; ++mode) {
        const bool output = mode == 2;
        auto cfg = disc.config(6, output);
        cfg.audio.enabled = mode != 0;
        Machine machine(cfg);
        auto& bus = machine.bus();
        auto& ata = machine.ata();
        constexpr u64 sector_cycles = 80'000; // 6 MHz / 75 sectors per second
        play_audio(bus);
        check_audio_position(bus, 0x11, 2);
        std::vector<i16> block(588 * 2);
        if (output) {
            machine.render_audio(block, 44100);
            CHECK(std::all_of(block.begin(), block.end(), [](i16 v) { return v == 0; }));
            check_audio_position(bus, 0x11, 2);
        }

        advance_cdda_machine(machine, sector_cycles - 1);
        CHECK_EQ(ata.cdrom_audio_lba(), 2u);
        advance_cdda_machine(machine, 1);
        CHECK_EQ(ata.cdrom_audio_lba(), 3u);
        check_audio_position(bus, 0x11, 3);
        if (output) {
            machine.render_audio(block, 44100);
            CHECK(std::equal(block.begin(), block.end(), disc.pcm.begin()));
            machine.render_audio(block, 44100);
            CHECK(std::all_of(block.begin(), block.end(), [](i16 v) { return v == 0; }));
            check_audio_position(bus, 0x11, 3);
        }

        pause_audio(bus, true);
        advance_cdda_machine(machine, 2 * sector_cycles);
        CHECK(ata.cdrom_audio_paused());
        check_audio_position(bus, 0x12, 3);
        pause_audio(bus, false);
        advance_cdda_machine(machine, sector_cycles - 1);
        CHECK(ata.cdrom_audio_playing());
        CHECK_EQ(ata.cdrom_audio_lba(), 3u);
        advance_cdda_machine(machine, 1);
        CHECK(!ata.cdrom_audio_playing());
        check_audio_position(bus, 0x13, 4);
        if (output) {
            // The last sector must still reach the mixer after transport completion.
            machine.render_audio(block, 44100);
            CHECK(std::equal(block.begin(), block.end(), disc.pcm.begin() + block.size()));
            machine.render_audio(block, 44100);
            CHECK(std::all_of(block.begin(), block.end(), [](i16 v) { return v == 0; }));
            check_audio_position(bus, 0x13, 4);
        }
        // A short play may start and finish entirely before a host pull.
        play_audio(bus, 2, 1);
        advance_cdda_machine(machine, sector_cycles);
        check_audio_position(bus, 0x13, 3);
        if (output) {
            machine.render_audio(block, 44100);
            CHECK(std::equal(block.begin(), block.end(), disc.pcm.begin()));
        }
    }
}

TEST(cdda_fractional_clock_and_resampling) {
    CddaDisc disc;
    for (const u32 mhz : {4u, 7u, 48u, 184u, 1024u}) {
        Bus bus(2u * 1024 * 1024);
        IrqLog irq;
        AtaController ata(bus, irq.ata(), mhz);
        CHECK(ata.mount_cdrom(disc.cue));
        play_audio(bus);
        const u64 hz = u64(mhz) * 1'000'000;
        const u64 sector_cycles = (hz + 74) / 75;
        ata.tick(137);
        ata.tick(sector_cycles - 138);
        check_audio_position(bus, 0x11, 2);
        std::vector<i16> prefix(587 * 2);
        ata.render_cd_audio(std::span(prefix).first(137 * 2), 44100);
        ata.render_cd_audio(std::span(prefix).subspan(137 * 2), 44100);
        CHECK(std::equal(prefix.begin(), prefix.end(), disc.pcm.begin()));
        pause_audio(bus, true);
        ata.tick(hz);
        check_audio_position(bus, 0x12, 2);
        pause_audio(bus, false);
        ata.tick(1); // one remaining cycle completes an exact audio sector
        check_audio_position(bus, 0x11, 3);
        std::array<i16, 2> last{};
        ata.render_cd_audio(last, 44100);
        CHECK_EQ(last[0], disc.pcm[prefix.size()]);
        CHECK_EQ(last[1], disc.pcm[prefix.size() + 1]);

        const u64 end_cycles = (2 * hz + 74) / 75;
        ata.tick(end_cycles - sector_cycles);
        check_audio_position(bus, 0x13, 4);
        std::vector<i16> resampled(640 * 2);
        // 588 source frames become exactly 640 host frames at 48 kHz.
        ata.render_cd_audio(std::span(resampled).first(317 * 2), 48000);
        ata.render_cd_audio(std::span(resampled).subspan(317 * 2), 48000);
        for (size_t i = 0; i < 640; ++i) {
            const auto source = (588 + i * 44100 / 48000) * 2;
            CHECK_EQ(resampled[i * 2], disc.pcm[source]);
            CHECK_EQ(resampled[i * 2 + 1], disc.pcm[source + 1]);
        }
        ata.render_cd_audio(resampled, 48000);
        CHECK(std::all_of(resampled.begin(), resampled.end(), [](i16 v) { return v == 0; }));
    }
}


TEST(cdda_packet_edges_and_play_ranges) {
    CddaDisc disc(4);
    // Two adjacent audio tracks and a data track immediately after them.
    const auto cue = std::format(
        "FILE \"{}\" BINARY\n"
        "  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n"
        "  TRACK 02 AUDIO\n    INDEX 01 00:00:02\n"
        "  TRACK 03 AUDIO\n    INDEX 01 00:00:03\n"
        "  TRACK 04 MODE1/2352\n    INDEX 01 00:00:04\n", fs::path(disc.bin).filename().string());
    write_file(disc.cue, std::vector<u8>(cue.begin(), cue.end()));
    Bus bus(2u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    u64 cpu_cycle = 0;
    ata.set_cd_cycle_source([&] { return cpu_cycle; });
    CHECK(ata.mount_cdrom(disc.cue));
    ata_select(bus, 0x170, 0xA0);
    constexpr u64 sector_cycles = 640'000;
    cpu_cycle += 183; // PLAY arrives between scheduler ticks
    // PLAY AUDIO(12) includes the following data track in its range.
    atapi_packet(bus, 0x170, {0xA5, 0, 0, 0, 0, 2, 0, 0, 0, 4, 0, 0});
    cpu_cycle += sector_cycles - 1;
    check_audio_position(bus, 0x11, 2); // packet synchronizes even before tick
    ++cpu_cycle;
    check_audio_position(bus, 0x11, 3);
    ata.tick(sector_cycles + 183);
    check_audio_position(bus, 0x11, 3); // the tick cannot count the same cycles twice
    cpu_cycle += sector_cycles;
    ata.tick(sector_cycles);
    check_audio_position(bus, 0x13, 4); // stop at the first non-audio sector
    std::vector<i16> block(1176 * 2);
    ata.render_cd_audio(block, 44100);
    CHECK(std::equal(block.begin(), block.end(), disc.pcm.begin()));

    // PLAY AUDIO MSF from 00:02:03 to 00:02:04 (lead-in offset 150).
    atapi_packet(bus, 0x170, {0x47, 0, 0, 0, 2, 3, 0, 2, 4, 0, 0, 0});
    cpu_cycle += sector_cycles;
    ata.tick(sector_cycles);
    check_audio_position(bus, 0x13, 4);
    std::vector<i16> sector(588 * 2);
    ata.render_cd_audio(sector, 44100);
    CHECK(std::equal(sector.begin(), sector.end(), disc.pcm.begin() + sector.size()));
}

TEST(cdda_output_queue_is_bounded_and_cleared) {
    CddaDisc disc(32);
    Bus bus(2u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.mount_cdrom(disc.cue));
    constexpr u64 sector_cycles = 640'000;
    play_audio(bus, 2, 32);
    // No host consumer for 20 sectors; retain only the latest 4096 frames.
    ata.tick(20 * sector_cycles);
    check_audio_position(bus, 0x11, 22);
    std::vector<i16> output(8192 * 2, -1);
    ata.render_cd_audio(output, 44100);
    const auto latest = disc.pcm.begin() + (20 * 588 - 4096) * 2;
    CHECK(std::equal(output.begin(), output.begin() + 4096 * 2, latest));
    CHECK(std::all_of(output.begin() + 4096 * 2, output.end(), [](i16 v) { return v == 0; }));
    ata.render_cd_audio(output, 44100);
    CHECK(std::all_of(output.begin(), output.end(), [](i16 v) { return v == 0; }));
    check_audio_position(bus, 0x11, 22);
    ata.tick(sector_cycles);
    std::vector<i16> sector(588 * 2);
    ata.render_cd_audio(sector, 44100);
    CHECK(std::equal(sector.begin(), sector.end(), disc.pcm.begin() + 20 * 588 * 2));

    ata.tick(sector_cycles); // deliberately leave this sector queued
    play_audio(bus, 3, 1);
    ata.render_cd_audio(sector, 44100);
    CHECK(std::all_of(sector.begin(), sector.end(), [](i16 v) { return v == 0; }));
    ata.tick(sector_cycles);
    ata.render_cd_audio(sector, 44100);
    CHECK(std::equal(sector.begin(), sector.end(), disc.pcm.begin() + 588 * 2));
    check_audio_position(bus, 0x13, 4);

    play_audio(bus);
    ata.tick(sector_cycles);
    atapi_packet(bus, 0x170, {0x4E, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    ata.tick(sector_cycles);
    check_audio_position(bus, 0x15, 3);
    ata.render_cd_audio(sector, 44100);
    CHECK(std::all_of(sector.begin(), sector.end(), [](i16 v) { return v == 0; }));

    play_audio(bus);
    ata.tick(sector_cycles);
    pause_audio(bus, true);
    ata.render_cd_audio(sector, 44100);
    CHECK(std::all_of(sector.begin(), sector.end(), [](i16 v) { return v == 0; }));
    pause_audio(bus, false);
    ata.tick(sector_cycles);
    ata.render_cd_audio(sector, 44100);
    CHECK(std::equal(sector.begin(), sector.end(), disc.pcm.begin() + 588 * 2));

    play_audio(bus);
    ata.tick(sector_cycles);
    CHECK(ata.eject_cdrom());
    CHECK(!ata.cdrom_audio_pending());
    CHECK(!ata.cdrom_audio_playing());
    CHECK(ata.mount_cdrom(disc.cue));
    play_audio(bus);
    ata.tick(sector_cycles);
    CHECK(ata.mount_cdrom(disc.cue));
    CHECK(!ata.cdrom_audio_pending());
    CHECK(!ata.cdrom_audio_playing());
    play_audio(bus);
    ata.tick(sector_cycles);
    bus.io_write8(0x376, 0x04); // SRST
    bus.io_write8(0x376, 0x00);
    CHECK(!ata.cdrom_audio_pending());
    check_audio_position(bus, 0x15, 0);
}

TEST(cdda_snapshot_restores_partial_sector_and_legacy_position) {
    CddaDisc disc;
    const auto cfg = disc.config(7);
    Machine machine(cfg);
    auto& ata = machine.ata();
    play_audio(machine.bus());
    advance_cdda_machine(machine, 16'000); // exactly 100.8 source frames into LBA 2
    machine.save_state(disc.snapshot);
    const auto native = read_file(disc.snapshot);

    // Recreate the v2 transport record: same layout size, but doubles for
    // positions and a cached LBA without the cached sector bytes.
    auto legacy = native;
    StateWriter current_record;
    current_record.pod(true); current_record.pod(false); current_record.pod(false);
    current_record.pod<u64>(2 * 588 + 100); current_record.pod<u64>(4 * 588);
    current_record.pod<u32>(2); current_record.pod<u32>(4);
    current_record.pod<u64>(5'600'000);
    const auto pos = std::search(legacy.begin(), legacy.end(),
                                 current_record.data().begin(), current_record.data().end());
    CHECK(pos != legacy.end());
    if (pos == legacy.end()) return;
    StateWriter old_record;
    old_record.pod(true); old_record.pod(false); old_record.pod(false);
    old_record.pod<double>(2 * 588 + 100.8); old_record.pod<double>(4 * 588);
    old_record.pod<u32>(2); old_record.pod<u32>(4); old_record.pod<u64>(2);
    CHECK_EQ(current_record.size(), old_record.size());
    std::copy(old_record.data().begin(), old_record.data().end(), pos);
    StateHeader header{};
    std::memcpy(&header, legacy.data(), sizeof header);
    const u32 section_version = 2;
    std::memcpy(legacy.data() + header.header_size, &section_version, sizeof section_version);
    u32 crc = 0xffffffffu;
    for (const u8 byte : std::span(legacy).subspan(header.header_size)) {
        crc ^= byte;
        for (unsigned bit = 0; bit < 8; ++bit)
            crc = (crc & 1u) ? (crc >> 1) ^ 0xedb88320u : crc >> 1;
    }
    header.payload_crc = crc ^ 0xffffffffu;
    std::memcpy(legacy.data(), &header, sizeof header);

    for (const auto* bytes : {&native, static_cast<const std::vector<u8>*>(&legacy)}) {
        // Reload into a machine whose output queue and cache both contain
        // stale samples, rather than relying on a freshly zeroed controller.
        advance_cdda_machine(machine, 10'000);
        write_file(disc.snapshot, *bytes);
        machine.load_state(disc.snapshot);
        CHECK(!ata.cdrom_audio_pending());
        check_audio_position(machine.bus(), 0x11, 2);
        std::array<i16, 2> sample{};
        advance_cdda_machine(machine, 31);
        ata.render_cd_audio(sample, 44100);
        CHECK_EQ(sample[0], 0);
        CHECK_EQ(sample[1], 0);
        advance_cdda_machine(machine, 1);
        ata.render_cd_audio(sample, 44100);
        CHECK_EQ(sample[0], disc.pcm[100 * 2]);
        CHECK_EQ(sample[1], disc.pcm[100 * 2 + 1]);
        check_audio_position(machine.bus(), 0x11, 2);
        advance_cdda_machine(machine, (2 * 7'000'000ull + 74) / 75 - 16'032);
        check_audio_position(machine.bus(), 0x13, 4);
    }
}

TEST(cue_multiple_files_are_contiguous) {
    const std::string stem = unique_stem("cue multi");
    const std::string cue_path = stem + ".cue";
    const std::string data_path = stem + " data.bin";
    const std::string audio_path = stem + " audio.bin";

    std::vector<u8> data;
    std::vector<u8> pvd(2048, 0);
    pvd[0] = 0x01;
    std::memcpy(pvd.data() + 1, "CD001", 5);
    put_le32(pvd.data() + 80, 2);
    append_mode1_sector(data, 0, pvd);
    append_mode1_sector(data, 1, std::vector<u8>(2048, 0x5A));
    write_file(data_path, data);
    write_file(audio_path, std::vector<u8>(2352, 0x33));

    const std::string cue_text = std::format(
        "FILE \"{}\" BINARY\n"
        "  TRACK 01 MODE1/2352\n"
        "    INDEX 01 00:00:00\n"
        "FILE \"{}\" BINARY\n"
        "  TRACK 02 AUDIO\n"
        "    INDEX 01 00:00:00\n",
        std::filesystem::path(data_path).filename().string(),
        std::filesystem::path(audio_path).filename().string());
    write_file(cue_path, std::vector<u8>(cue_text.begin(), cue_text.end()));

    Bus bus(2u * 1024 * 1024);
    IrqLog irq;
    AtaController ata(bus, irq.ata());
    CHECK(ata.mount_cdrom(cue_path));
    CHECK_EQ(ata.cdrom_track_count(), 2u);
    CHECK_EQ(ata.cdrom_track_start(0), 0u);
    CHECK_EQ(ata.cdrom_track_length(0), 2u);
    CHECK_EQ(ata.cdrom_track_start(1), 2u); // contiguous disc address space
    CHECK_EQ(ata.cdrom_track_length(1), 1u);
    CHECK_EQ(ata.cdrom_sectors(), 3u);
    CHECK(ata.eject_cdrom());
    drop(cue_path);
    drop(data_path);
    drop(audio_path);
}

TEST(create_blank_hdd) {
    std::string error;
    const std::string path = unique_path("blank_hdd");

    // A fresh image is exactly the requested number of bytes and is a valid
    // empty disk for the ATA layer (sectors = size / 512, 16x63 CHS): it is
    // deliberately unpartitioned, the guest is expected to run FDISK/FORMAT.
    constexpr std::uint64_t kBytes = 8u * 1024 * 1024;
    CHECK(create_blank_hdd(path, kBytes, error));
    std::error_code ec;
    const std::uintmax_t written = std::filesystem::file_size(path, ec);
    CHECK(!ec);
    CHECK_EQ(written, kBytes);
    const DiskAsset asset = inspect_disk_image(path, DiskAsset::Kind::Hdd);
    CHECK(!asset.recognized);
    CHECK(asset.os.empty());
    CHECK_EQ(asset.size_bytes, kBytes);

    // The size must cover at least one sector and stay sector-aligned; a
    // failed or rejected request must not leave a partial file behind.
    CHECK(!create_blank_hdd(path, 0, error));
    CHECK(!create_blank_hdd(path, 1000, error));
    CHECK(!std::filesystem::exists(path, ec) || std::filesystem::file_size(path, ec) == kBytes);
    drop(path);
}
