#include "tests/test.hpp"

#include "disk_inspect.hpp"
#include "game_library.hpp"
#include "launch_plan.hpp"
#include "scan_process.hpp"
#include "sha256.hpp"
#include "ui_scroll.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {
using namespace oldbox;
namespace fs = std::filesystem;

struct TempDir {
    fs::path path;
    explicit TempDir(const std::string& name) {
        path = fs::path("temp") / ("test_" + name);
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }
    ~TempDir() {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

void write_file(const fs::path& path, const std::string& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
}

void write_blob(const fs::path& path, const std::vector<std::uint8_t>& data) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char*>(data.data()), static_cast<std::streamsize>(data.size()));
}

Image make_canvas(int w, int h, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    Image image;
    image.width = w;
    image.height = h;
    image.rgba.resize(std::size_t(w) * std::size_t(h) * 4);
    for (std::size_t i = 0; i < std::size_t(w) * std::size_t(h); ++i) {
        image.rgba[i * 4 + 0] = r;
        image.rgba[i * 4 + 1] = g;
        image.rgba[i * 4 + 2] = b;
        image.rgba[i * 4 + 3] = 255;
    }
    return image;
}

void put_pixel(Image& image, int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    if (x < 0 || y < 0 || x >= image.width || y >= image.height) return;
    const std::size_t i = (std::size_t(y) * image.width + x) * 4;
    image.rgba[i] = r;
    image.rgba[i + 1] = g;
    image.rgba[i + 2] = b;
    image.rgba[i + 3] = 255;
}

// Draws a horizontal/vertical line pattern, then rotates it by `angle_deg`
// using the same image-space convention as the production code (positive =
// clockwise in image coordinates).
Image rotated_lines(int w, int h, float angle_deg) {
    Image upright = make_canvas(w, h, 246, 246, 242);
    for (int y = 30; y < h - 30; y += 26)
        for (int x = 20; x < w - 20; ++x)
            for (int t = 0; t < 4; ++t) put_pixel(upright, x, y + t, 30, 30, 34);
    for (int y = 25; y < h - 25; ++y)
        for (int x = 30; x < w - 30; x += 52)
            for (int t = 0; t < 4; ++t) put_pixel(upright, x + t, y, 40, 40, 44);
    const float rad = angle_deg * 3.14159265358979f / 180.0f;
    const float cs = std::cos(rad), sn = std::sin(rad);
    Image rotated = make_canvas(w, h, 246, 246, 242);
    const float cx = w * 0.5f, cy = h * 0.5f;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float vx = x + 0.5f - cx, vy = y + 0.5f - cy;
            const float sx = cx + cs * vx + sn * vy;
            const float sy = cy - sn * vx + cs * vy;
            if (sx < 0.0f || sy < 0.0f || sx > w - 1.0f || sy > h - 1.0f) continue;
            const int ix = int(sx), iy = int(sy);
            const int ix1 = std::min(ix + 1, w - 1), iy1 = std::min(iy + 1, h - 1);
            const float fx = sx - ix, fy = sy - iy;
            const std::size_t dst = (std::size_t(y) * w + x) * 4;
            for (int c = 0; c < 3; ++c) {
                const std::size_t p00 = (std::size_t(iy) * w + ix) * 4 + c;
                const std::size_t p10 = (std::size_t(iy) * w + ix1) * 4 + c;
                const std::size_t p01 = (std::size_t(iy1) * w + ix) * 4 + c;
                const std::size_t p11 = (std::size_t(iy1) * w + ix1) * 4 + c;
                const float top = upright.rgba[p00] * (1.0f - fx) + upright.rgba[p10] * fx;
                const float bottom = upright.rgba[p01] * (1.0f - fx) + upright.rgba[p11] * fx;
                rotated.rgba[dst + c] = std::uint8_t(std::clamp(top * (1.0f - fy) + bottom * fy + 0.5f, 0.0f, 255.0f));
            }
            rotated.rgba[dst + 3] = 255;
        }
    return rotated;
}

Image synthetic_disc(float angle_deg) {
    const int w = 480, h = 480;
    Image image = make_canvas(w, h, 236, 236, 232);
    const float cx = 320.0f, cy = 240.0f, radius = 180.0f;
    const float rad = angle_deg * 3.14159265358979f / 180.0f;
    const float cs = std::cos(rad), sn = std::sin(rad);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const float dx = x + 0.5f - cx, dy = y + 0.5f - cy;
            const float dist = std::sqrt(dx * dx + dy * dy);
            if (dist > radius) continue;
            if (dist > radius - 12.0f) {
                put_pixel(image, x, y, 205, 205, 205);
            } else {
                put_pixel(image, x, y, 118, 114, 100);
                // Dark horizontal bands (rotated with the label).
                const float lx = cs * dx + sn * dy;
                const float ly = -sn * dx + cs * dy;
                if (dist > 45.0f && dist < radius - 30.0f && std::fabs(std::fmod(ly + 1000.0f, 22.0f) - 11.0f) < 2.0f)
                    put_pixel(image, x, y, 28, 28, 32);
                if (dist > 45.0f && dist < radius - 30.0f && std::fabs(std::fmod(lx + 1000.0f, 58.0f) - 29.0f) < 1.5f)
                    put_pixel(image, x, y, 34, 34, 38);
            }
        }
    return image;
}

void write_fat12_floppy(const fs::path& path, bool dos_files, bool windows) {
    const int total_sectors = 2880;
    std::vector<std::uint8_t> image(std::size_t(total_sectors) * 512, 0);
    std::uint8_t* boot = image.data();
    boot[0] = 0xEB;
    boot[1] = 0x3C;
    boot[2] = 0x90;
    std::memcpy(boot + 3, "MSDOS5.0", 8);
    boot[11] = 0x00; boot[12] = 0x02; // 512 bytes/sector
    boot[13] = 1;                     // sectors per cluster
    boot[14] = 1; boot[15] = 0;       // reserved
    boot[16] = 1;                     // FATs
    boot[17] = 224; boot[18] = 0;     // root entries
    boot[19] = 0x40; boot[20] = 0x0B; // 2880 sectors
    boot[21] = 0xF0;                  // media
    boot[22] = 9; boot[23] = 0;       // sectors per FAT
    boot[24] = 18; boot[25] = 0;
    boot[26] = 2; boot[27] = 0;
    std::memcpy(boot + 43, "TESTVOL    ", 11);
    boot[510] = 0x55; boot[511] = 0xAA;
    // FAT12: reserved entries + cluster 2 used.
    image[512] = 0xF0; image[513] = 0xFF; image[514] = 0xFF; image[515] = 0xFF;
    const std::size_t root = 5120;
    int slot = 0;
    auto add_entry = [&](const char* name, const char* ext, std::uint8_t attr, std::uint32_t cluster) {
        const std::size_t off = root + std::size_t(slot++) * 32;
        std::memcpy(image.data() + off, name, std::min<std::size_t>(8, std::strlen(name)));
        std::memcpy(image.data() + off + 8, ext, std::min<std::size_t>(3, std::strlen(ext)));
        image[off + 11] = attr;
        image[off + 26] = std::uint8_t(cluster);
        image[off + 27] = std::uint8_t(cluster >> 8);
    };
    add_entry("TESTVOL", "", 0x08, 0);
    if (windows) {
        add_entry("WINDOWS", "", 0x10, 2);
        add_entry("IO", "SYS", 0x20, 0);
        add_entry("COMMAND", "COM", 0x20, 0);
        // Cluster 2: directory with SYSTEM.INI.
        const std::size_t dir = std::size_t(24) * 512;
        std::memcpy(image.data() + dir, "SYSTEM  INI", 11);
        image[dir + 11] = 0x20;
        std::memcpy(image.data() + dir + 32, "WIN     COM", 11);
        image[dir + 32 + 11] = 0x20;
    } else if (dos_files) {
        add_entry("IO", "SYS", 0x20, 0);
        add_entry("MSDOS", "SYS", 0x20, 0);
        add_entry("COMMAND", "COM", 0x20, 0);
    } else {
        add_entry("GAME", "EXE", 0x20, 0);
    }
    write_blob(path, image);
}

} // namespace

TEST(sha256_known_vectors) {
    CHECK_EQ(Sha256::of("abc"), std::string("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"));
    CHECK_EQ(Sha256::of(""), std::string("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"));
    CHECK_EQ(Sha256::of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq"),
             std::string("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"));
}

TEST(file_fingerprint_stable_and_size_sensitive) {
    TempDir temp("fingerprint");
    const fs::path a = temp.path / "one.bin";
    const fs::path b = temp.path / "copy.bin";
    const fs::path c = temp.path / "other.bin";
    write_file(a, "hello");
    write_file(b, "hello");
    write_file(c, "hello!");
    FileFingerprint fa, fb, fc;
    std::string error;
    CHECK(fingerprint_file(a.string(), fa, error));
    CHECK(fingerprint_file(b.string(), fb, error));
    CHECK(fingerprint_file(c.string(), fc, error));
    CHECK_EQ(fa.size, 5u);
    CHECK_EQ(fa.sample_sha256, std::string("0f6534fcc8dd320091c6f5f20b8ef461efe877070f6e2495e271692d8479b362"));
    CHECK_EQ(fa.sample_sha256, fb.sample_sha256);
    CHECK(fa.sample_sha256 != fc.sample_sha256);
    CHECK_EQ(dump_fingerprint({fa}), std::string("v1:26a1764147d5705e9732fae025bcd52f0b49b9bbe66d46b1c30d1d459bd57bff"));
    // Order of files inside one dump must not matter.
    CHECK_EQ(dump_fingerprint({fa, fc}), dump_fingerprint({fc, fa}));
}

TEST(dump_build_and_scan_folder) {
    TempDir temp("dumps");
    const fs::path folder = temp.path / "images";
    fs::create_directories(folder);
    const fs::path iso = folder / "game.iso";
    const fs::path floppy = folder / "disk.img";
    const fs::path cue = folder / "cd.cue";
    const fs::path bin = folder / "cd.bin";
    write_file(iso, std::string(4096, 'I'));
    write_file(floppy, std::string(32768, 'F'));
    write_file(bin, std::string(8192, 'B'));
    write_file(cue, "FILE \"cd.bin\" BINARY\n  TRACK 01 MODE1/2352\n    INDEX 01 00:00:00\n");

    DumpFileSet iso_dump, floppy_dump, cue_dump;
    std::string error;
    CHECK(build_dump_from_paths({iso.string()}, iso_dump, error));
    CHECK_EQ(iso_dump.record.media, std::string("cd"));
    CHECK_EQ(iso_dump.record.format, std::string("iso"));
    CHECK_EQ(iso_dump.record.fingerprint.rfind("v1:", 0), 0u);
    CHECK(build_dump_from_paths({floppy.string()}, floppy_dump, error));
    CHECK_EQ(floppy_dump.record.media, std::string("floppy"));
    CHECK(build_dump_from_paths({cue.string()}, cue_dump, error));
    CHECK_EQ(cue_dump.record.media, std::string("cd"));
    CHECK_EQ(cue_dump.record.format, std::string("cue"));
    {
        std::error_code ec;
        CHECK_EQ(cue_dump.launch_path, fs::weakly_canonical(cue, ec).string());
    }
    CHECK_EQ(cue_dump.record.files.size(), 2u);
    // Reformatting the cue text must not change the payload fingerprint.
    const std::string saved_fingerprint = cue_dump.record.fingerprint;
    write_file(cue, "FILE cd.bin BINARY\r\nTRACK 01 MODE1/2352\r\nINDEX 01 00:00:00\r\n");
    CHECK(build_dump_from_paths({cue.string()}, cue_dump, error));
    CHECK_EQ(cue_dump.record.fingerprint, saved_fingerprint);

    DumpScanResult result;
    CHECK(scan_dump_folder(folder.string(), result, error));
    CHECK_EQ(result.problems.size(), 0u);
    CHECK_EQ(result.dumps.size(), 3u);
    bool got_iso = false, got_floppy = false, got_cue = false;
    for (const FoundDump& found : result.dumps) {
        if (found.fingerprint == iso_dump.record.fingerprint) got_iso = true;
        if (found.fingerprint == floppy_dump.record.fingerprint) got_floppy = true;
        if (found.fingerprint == saved_fingerprint) got_cue = true;
    }
    CHECK(got_iso);
    CHECK(got_floppy);
    CHECK(got_cue);
}

TEST(file_browser_scrollbar_geometry) {
    using ui::scroll_rows_for_track_y;
    using ui::scroll_thumb;
    // The C:\Isos case: 16 rows, 13 visible, 422 px track.  The thumb must be
    // inside the track at every scroll position and cover the track bottom
    // exactly at the last page.
    const float track_y = 182.0f;
    const float track_h = 422.0f;
    const ui::ScrollThumb top = scroll_thumb(track_y, track_h, 16, 13, 0);
    CHECK(top.h > 0.0f);
    CHECK(top.h < track_h);
    CHECK(top.y + top.h < track_y + track_h);
    const ui::ScrollThumb bottom = scroll_thumb(track_y, track_h, 16, 13, 3);
    CHECK(std::abs((bottom.y + bottom.h) - (track_y + track_h)) < 0.5f);
    // Thumb travels down as the list scrolls.
    CHECK(top.y < bottom.y);
    // Press mapping: ends clamp, middle maps proportionally, and a press on a
    // thumb-centre round-trips to the same scroll position.
    CHECK_EQ(scroll_rows_for_track_y(track_y, track_h, 16, 13, track_y), 0);
    CHECK_EQ(scroll_rows_for_track_y(track_y, track_h, 16, 13, track_y + track_h), 3);
    CHECK_EQ(scroll_rows_for_track_y(track_y, track_h, 16, 13, track_y + track_h * 0.5f), 2);
    for (int scroll = 0; scroll <= 3; ++scroll) {
        const ui::ScrollThumb t = scroll_thumb(track_y, track_h, 16, 13, scroll);
        CHECK_EQ(scroll_rows_for_track_y(track_y, track_h, 16, 13, t.y + t.h * 0.5f), scroll);
    }
    // Everything visible: no scrollbar, no scrolling.
    CHECK_EQ(scroll_thumb(0.0f, 100.0f, 10, 10, 4).h, 0.0f);
    CHECK_EQ(scroll_rows_for_track_y(0.0f, 100.0f, 10, 10, 50.0f), 0);
    // A thumb never shrinks below min_thumb even in a huge list.
    const ui::ScrollThumb long_list = scroll_thumb(0.0f, 300.0f, 10000, 20, 0);
    CHECK_EQ(long_list.h, 24.0f);
    // Dragging past the ends stays clamped instead of scrolling out of range.
    CHECK_EQ(scroll_rows_for_track_y(0.0f, 300.0f, 10000, 20, -500.0f), 0);
    CHECK_EQ(scroll_rows_for_track_y(0.0f, 300.0f, 10000, 20, 2000.0f), 9980);
}

TEST(fat_inspection_os_and_bootable) {
    TempDir temp("fat");
    const fs::path dos = temp.path / "dos.img";
    const fs::path data = temp.path / "data.img";
    const fs::path win = temp.path / "windows.img";
    write_fat12_floppy(dos, true, false);
    write_fat12_floppy(data, false, false);
    write_fat12_floppy(win, false, true);
    const DiskAsset a = inspect_disk_image(dos.string(), DiskAsset::Kind::Floppy);
    CHECK(a.recognized);
    CHECK_EQ(a.filesystem, std::string("FAT12"));
    CHECK_EQ(a.volume_label, std::string("TESTVOL"));
    CHECK_EQ(a.os, std::string("MS-DOS"));
    CHECK(a.has_dos);
    CHECK(a.bootable);
    const DiskAsset b = inspect_disk_image(data.string(), DiskAsset::Kind::Floppy);
    CHECK(b.recognized);
    CHECK_EQ(b.os, std::string("Data disk"));
    CHECK(!b.has_dos);
    CHECK(!b.bootable);
    const DiskAsset w = inspect_disk_image(win.string(), DiskAsset::Kind::Floppy);
    CHECK(w.recognized);
    CHECK(w.has_windows);
    CHECK_EQ(w.os, std::string("Windows 9x"));
    CHECK(w.bootable);
}

TEST(slug_and_url_encode) {
    CHECK_EQ(slugify_id("Меч и Магия IX"), std::string("mech-i-magiya-ix"));
    CHECK_EQ(slugify_id("  !!! "), std::string("game"));
    Library library;
    GameRecord g;
    g.id = "quake-2";
    library.games.push_back(g);
    CHECK_EQ(make_unique_game_id(library, "Quake 2"), std::string("quake-2-2"));
    CHECK_EQ(url_encode("Quake II"), std::string("Quake%20II"));
    CHECK_EQ(url_encode("a/b?c"), std::string("a%2Fb%3Fc"));
}

TEST(library_roundtrip) {
    TempDir temp("library");
    const fs::path path = temp.path / "library.json";
    Library library;
    library.updated = "2026-01-02T03:04:05Z";
    GameRecord game;
    game.id = "my-game";
    game.title = "Игра";
    game.year = 1998;
    game.publisher = "Издатель";
    game.description = "Описание игры.";
    game.description_source = "manual";
    game.os = {"dos"};
    game.install_mb = 12;
    game.requires_hdd = true;
    game.cover = "launcher/scans/my-game/cover.jpg";
    game.discs.push_back({"Диск 1", "launcher/scans/my-game/disc.png"});
    game.discs.push_back({"Диск 2", "launcher/scans/my-game/disc-2.png"});
    DumpRecord dump;
    dump.id = "my-game-d1";
    dump.label = "Диск 1";
    dump.media = "floppy";
    dump.format = "floppy";
    dump.fingerprint = "v1:deadbeef";
    dump.files.push_back({"floppy", "disk.img", 1474560, "abc"});
    game.dumps.push_back(dump);
    library.games.push_back(game);
    std::string error;
    CHECK(save_library(path.string(), library, error));
    Library loaded;
    CHECK(load_library(path.string(), loaded, error));
    CHECK_EQ(loaded.games.size(), 1u);
    CHECK_EQ(loaded.games[0].title, std::string("Игра"));
    CHECK_EQ(loaded.games[0].description, std::string("Описание игры."));
    CHECK_EQ(loaded.games[0].os.size(), 1u);
    CHECK_EQ(loaded.games[0].os[0], std::string("dos"));
    CHECK_EQ(loaded.games[0].dumps.size(), 1u);
    CHECK_EQ(loaded.games[0].dumps[0].fingerprint, std::string("v1:deadbeef"));
    CHECK_EQ(loaded.games[0].dumps[0].files.size(), 1u);
    CHECK_EQ(loaded.games[0].dumps[0].files[0].name, std::string("disk.img"));
    CHECK_EQ(loaded.games[0].discs.size(), 2u);
    CHECK_EQ(loaded.games[0].discs[1].label, std::string("Диск 2"));
    CHECK_EQ(loaded.games[0].discs[1].path, std::string("launcher/scans/my-game/disc-2.png"));
    CHECK_EQ(loaded.games[0].disc, std::string("launcher/scans/my-game/disc.png"));
}

TEST(seeded_library_is_complete) {
    Library library;
    std::string error;
    CHECK(load_library("assets/launcher/library.json", library, error));
    CHECK(!library.games.empty());
    bool saw_fingerprint = false;
    bool saw_tekken_hybrid = false;
    bool saw_encarta_booklet = false;
    for (const GameRecord& game : library.games) {
        CHECK(!game.id.empty());
        CHECK(!game.title.empty());
        CHECK(!game.description.empty());
        CHECK(std::string(game.description_source).size() > 0);
        auto check_art = [&](const std::string& rel) {
            if (rel.empty()) return;
            CHECK(fs::exists(fs::path("assets") / rel));
        };
        check_art(game.cover);
        check_art(game.back);
        check_art(game.disc);
        for (const DiscArtwork& disc : game.discs) check_art(disc.path);
        for (const std::string& rel : game.gallery) check_art(rel);
        if (game.id == "might-and-magic-ix") CHECK(game.discs.size() >= 2);
        if (game.id == "tekken-3") {
            saw_tekken_hybrid = true;
            CHECK(game.platform.find("Bleem") != std::string::npos);
            CHECK(game.platform.find("PlayStation") != std::string::npos);
            CHECK(!game.discs.empty());
        }
        if (game.id == "microsoft-encarta-97") {
            saw_encarta_booklet = game.gallery.size() >= 16;
        }
        for (const DumpRecord& dump : game.dumps) {
            CHECK_EQ(dump.fingerprint.rfind("v1:", 0), 0u);
            saw_fingerprint = true;
        }
    }
    CHECK(saw_fingerprint);
    CHECK(saw_tekken_hybrid);
    CHECK(saw_encarta_booklet);
}

TEST(library_json_round_trip_keeps_key_order) {
    // The seeded database is written in canonical key order (id, title, year,
    // ...).  Re-saving an unchanged library must reproduce the same bytes, so
    // a version-control diff of library.json shows only real edits instead of
    // the serializer shuffling every object.
    Library library;
    std::string error;
    CHECK(load_library("assets/launcher/library.json", library, error));
    TempDir temp("liborder");
    const fs::path saved = temp.path / "library.json";
    CHECK(save_library(saved.string(), library, error));
    std::ifstream original("assets/launcher/library.json", std::ios::binary);
    std::ifstream resaved(saved, std::ios::binary);
    std::string a((std::istreambuf_iterator<char>(original)), std::istreambuf_iterator<char>());
    std::string b((std::istreambuf_iterator<char>(resaved)), std::istreambuf_iterator<char>());
    // A git checkout with core.autocrlf=true hands out CRLF while the launcher
    // writes LF; the invariant under test is the key order, so compare with
    // line endings normalised.
    auto normalize = [](std::string text) {
        text.erase(std::remove(text.begin(), text.end(), '\r'), text.end());
        return text;
    };
    CHECK_EQ(normalize(std::move(a)), normalize(std::move(b)));
}

TEST(settings_json_output_keeps_canonical_key_order) {
    // settings.json is user-local (gitignored), so pin the alphabetical key
    // order literally: it matches the file the launcher has been writing all
    // along and must not churn when the library switches to an order
    // preserving serializer.
    LauncherSettings settings;
    settings.dump_dirs = {"C:/Isos"};
    settings.last_game = "starcraft-brood-war";
    settings.theme = "neon-punk-blade-runner";
    settings.cd_only = true;
    settings.tile_zoom = 0.65f;
    settings.scan_on_start = true;
    TempDir temp("setorder");
    const fs::path path = temp.path / "settings.json";
    CHECK(save_settings(path.string(), settings));
    std::ifstream in(path, std::ios::binary);
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    const std::string expected =
        "{\n"
        "  \"audio_enabled\": true,\n"
        "  \"cd_only\": true,\n"
        "  \"cpu\": \"233\",\n"
        "  \"dump_dirs\": [\n"
        "    \"C:/Isos\"\n"
        "  ],\n"
        "  \"hud_key\": \"Ctrl+F1\",\n"
        "  \"last_floppy\": \"\",\n"
        "  \"last_game\": \"starcraft-brood-war\",\n"
        "  \"last_hdd\": \"\",\n"
        "  \"memory_mb\": 64,\n"
        "  \"perf_counters\": true,\n"
        "  \"scan_on_start\": true,\n"
        "  \"sched_mhz\": 48,\n"
        "  \"theme\": \"neon-punk-blade-runner\",\n"
        "  \"tile_zoom\": 0.6499999761581421,\n"
        "  \"voodoo_enabled\": true,\n"
        "  \"voodoo_threads\": 4\n"
        "}\n";
    CHECK_EQ(text, expected);
}

TEST(settings_theme_roundtrip) {
    TempDir temp("settings");
    const fs::path path = temp.path / "settings.json";
    LauncherSettings settings;
    settings.theme = "neon-punk-blade-runner";
    settings.cd_only = true;
    settings.tile_zoom = 0.85f;
    settings.dump_dirs = {"C:/Isos"};
    CHECK(save_settings(path.string(), settings));
    LauncherSettings loaded;
    CHECK(load_settings(path.string(), loaded));
    CHECK_EQ(loaded.theme, std::string("neon-punk-blade-runner"));
    CHECK(loaded.cd_only);
    CHECK(std::fabs(loaded.tile_zoom - 0.85f) < 0.0001f);
    CHECK_EQ(loaded.dump_dirs.size(), 1u);

    write_file(path, "{\"scan_on_start\": false}");
    LauncherSettings legacy;
    CHECK(load_settings(path.string(), legacy));
    CHECK_EQ(legacy.theme, std::string("blue-steel"));
    CHECK(!legacy.cd_only);
    CHECK(std::fabs(legacy.tile_zoom - 1.0f) < 0.0001f);
    CHECK(!legacy.scan_on_start);
    CHECK_EQ(legacy.cpu, std::string("233"));
    CHECK_EQ(legacy.sched_mhz, 48u);
    CHECK_EQ(legacy.memory_mb, 64u);
    CHECK_EQ(legacy.hud_key, std::string("Ctrl+F1"));
    CHECK(legacy.audio_enabled);
    CHECK(legacy.voodoo_enabled);
    CHECK_EQ(legacy.voodoo_threads, 4u);
    CHECK(legacy.perf_counters);
}

TEST(launcher_settings_emulator_defaults_roundtrip) {
    TempDir temp("settings_emu");
    const fs::path path = temp.path / "settings.json";
    LauncherSettings settings;
    settings.cpu = "333";
    settings.sched_mhz = 96;
    settings.memory_mb = 128;
    settings.hud_key = "Ctrl+Alt+F1";
    settings.audio_enabled = false;
    settings.voodoo_enabled = false;
    settings.voodoo_threads = 6;
    settings.perf_counters = false;
    CHECK(save_settings(path.string(), settings));
    LauncherSettings loaded;
    CHECK(load_settings(path.string(), loaded));
    CHECK_EQ(loaded.cpu, std::string("333"));
    CHECK_EQ(loaded.sched_mhz, 96u);
    CHECK_EQ(loaded.memory_mb, 128u);
    CHECK_EQ(loaded.hud_key, std::string("Ctrl+Alt+F1"));
    CHECK(!loaded.audio_enabled);
    CHECK(!loaded.voodoo_enabled);
    CHECK_EQ(loaded.voodoo_threads, 6u);
    CHECK(!loaded.perf_counters);

    // Invalid values in a hand-edited file fall back to safe defaults; the
    // hotkey is re-canonicalised.
    write_file(path, "{\"cpu\":\"999\",\"sched_mhz\":100000,\"memory_mb\":100,\"hud_key\":\"ctrl+alt+del\","
                     "\"voodoo_threads\":99,\"audio_enabled\":\"yes\"}");
    LauncherSettings fixed;
    CHECK(load_settings(path.string(), fixed));
    CHECK_EQ(fixed.cpu, std::string("233"));
    CHECK_EQ(fixed.sched_mhz, 48u);
    CHECK_EQ(fixed.memory_mb, 64u);
    CHECK_EQ(fixed.hud_key, std::string("Ctrl+Alt+Delete"));
    CHECK_EQ(fixed.voodoo_threads, 4u);
    CHECK(fixed.audio_enabled);

    write_file(path, "{\"hud_key\":\"f1\"}");
    LauncherSettings bad_key;
    CHECK(load_settings(path.string(), bad_key));
    CHECK_EQ(bad_key.hud_key, std::string("Ctrl+F1"));
}

TEST(launch_plan_applies_emulator_defaults) {
    GameRecord game;
    game.id = "empty";
    game.title = "Empty";
    LaunchContext context;
    context.game = &game;
    context.executable = "oldbox.exe";
    context.cpu = "333";
    context.sched_mhz = 96;
    context.memory_mb = 128;
    context.hud_key = "Ctrl+Alt+H";
    context.audio_enabled = false;
    context.voodoo_enabled = false;
    context.voodoo_threads = 6;
    context.perf_enabled = false;
    const LaunchPlan plan = make_launch_plan(context);
    auto has_arg = [&](const std::string& flag) {
        return std::find(plan.args.begin(), plan.args.end(), flag) != plan.args.end();
    };
    auto has_pair = [&](const std::string& flag, const std::string& value) {
        for (std::size_t i = 0; i + 1 < plan.args.size(); ++i)
            if (plan.args[i] == flag && plan.args[i + 1] == value) return true;
        return false;
    };
    CHECK(has_pair("--cpu", "333"));
    CHECK(has_pair("--sched", "96"));
    CHECK(has_pair("--memory", "128"));
    CHECK(has_pair("--hud-key", "Ctrl+Alt+H"));
    CHECK(has_arg("--no-audio"));
    CHECK(has_arg("--no-voodoo"));
    CHECK(!has_pair("--voodoo-threads", "6")); // disabled Voodoo: threads are irrelevant
    CHECK(has_arg("--no-perf"));

    // With defaults and no explicit values the legacy plan is unchanged.
    LaunchContext plain;
    plain.game = &game;
    plain.executable = "oldbox.exe";
    const LaunchPlan plain_plan = make_launch_plan(plain);
    for (const char* flag : {"--cpu", "--sched", "--memory", "--hud-key", "--no-audio", "--no-voodoo",
                             "--no-perf", "--voodoo-threads"}) {
        CHECK(std::find(plain_plan.args.begin(), plain_plan.args.end(), flag) == plain_plan.args.end());
    }

    context.voodoo_enabled = true;
    const LaunchPlan voodoo_plan = make_launch_plan(context);
    bool threads = false;
    for (std::size_t i = 0; i + 1 < voodoo_plan.args.size(); ++i)
        if (voodoo_plan.args[i] == "--voodoo-threads" && voodoo_plan.args[i + 1] == "6") threads = true;
    CHECK(threads);
}

TEST(scan_cover_deskew_and_crop) {
    const float angle = 6.0f;
    const Image rotated = rotated_lines(480, 360, angle);
    const float estimate = estimate_skew_angle(rotated, 0.0f, 0.0f, 0.0f, false);
    CHECK(std::fabs(estimate - (-angle)) < 1.8f);
    const CoverScanResult result = process_cover_scan(rotated);
    CHECK(!result.image.empty());
    CHECK(std::fabs(result.angle_deg - (-angle)) < 1.8f);
    const float aspect_in = 480.0f / 360.0f;
    const float aspect_out = float(result.image.width) / float(result.image.height);
    CHECK(std::fabs(aspect_out - aspect_in) < 0.03f);
    CHECK(result.image.width < 480);
    CHECK(result.image.height < 360);
    // The deskewed result must look straight again.
    CHECK(std::fabs(estimate_skew_angle(result.image, 0.0f, 0.0f, 0.0f, false)) < 1.8f);
    // Explicit 0 disables the rotation.
    const CoverScanResult plain = process_cover_scan(rotated, 0.0f);
    CHECK_EQ(plain.angle_deg, 0.0f);
    CHECK_EQ(plain.image.width, 480);
    CHECK_EQ(plain.image.height, 360);
}

TEST(scan_disc_rotation_mask_and_restore) {
    const float angle = 8.0f;
    const Image source = synthetic_disc(angle);
    const DiscScanResult result = process_disc_scan(source);
    CHECK(result.circle_found);
    CHECK(!result.image.empty());
    CHECK(std::fabs(result.center_x - 320.0f) < 8.0f);
    CHECK(std::fabs(result.center_y - 240.0f) < 8.0f);
    CHECK(std::fabs(result.radius - 180.0f) < 8.0f);
    CHECK(std::fabs(result.angle_deg - (-angle)) < 2.5f);
    CHECK(result.clipped);
    CHECK(result.restored);
    // Corners are outside the disc and therefore transparent.
    auto alpha_at = [&](int x, int y) {
        return result.image.rgba[(std::size_t(y) * result.image.width + x) * 4 + 3];
    };
    const int size = result.image.width;
    CHECK_EQ(alpha_at(0, 0), 0);
    CHECK_EQ(alpha_at(size - 1, 0), 0);
    CHECK_EQ(alpha_at(0, size - 1), 0);
    CHECK_EQ(alpha_at(size - 1, size - 1), 0);
    CHECK(alpha_at(size / 2, size / 2) > 200);
    // The restored disc is complete: a ring inside the rim has alpha
    // everywhere, including the side that was cut off by the scan border.
    const float radius = result.radius;
    const float cx = size * 0.5f, cy = size * 0.5f;
    for (int k = 0; k < 12; ++k) {
        const float a = float(k) * 3.14159265f / 6.0f;
        const int x = int(cx + std::cos(a) * radius * 0.92f);
        const int y = int(cy + std::sin(a) * radius * 0.92f);
        CHECK(alpha_at(x, y) > 128);
    }
}

TEST(launch_plan_hdd_and_media) {
    DiskAsset hdd;
    hdd.kind = DiskAsset::Kind::Hdd;
    hdd.path = "assets/hdd/win95-hdd.img";
    hdd.name = "win95-hdd.img";
    hdd.recognized = true;
    hdd.os = "Windows 9x";
    hdd.filesystem = "FAT16";
    hdd.has_windows = true;
    hdd.has_dos = true;
    hdd.free_mb = 300;

    DiskAsset data;
    data.kind = DiskAsset::Kind::Hdd;
    data.path = "assets/hdd/oldbox-hdd-500mb.img";
    data.name = "oldbox-hdd-500mb.img";
    data.recognized = true;
    data.os = "Data disk";
    data.filesystem = "FAT16";
    data.free_mb = 200;

    GameRecord game;
    game.id = "doom";
    game.title = "DOOM";
    game.os = {"dos"};
    game.requires_hdd = true;
    game.install_mb = 4;
    DumpRecord d1;
    d1.label = "Диск 1";
    d1.media = "floppy";
    d1.format = "floppy";
    d1.fingerprint = "v1:1";
    DumpRecord d2 = d1;
    d2.label = "Диск 2";
    d2.fingerprint = "v1:2";
    game.dumps = {d1, d2};
    FoundDump f1{"v1:1", "floppy", "floppy", "C:/games/doom1.img", {"C:/games/doom1.img"}, 1474560};
    FoundDump f2{"v1:2", "floppy", "floppy", "C:/games/doom2.img", {"C:/games/doom2.img"}, 1474560};
    LaunchContext context;
    context.game = &game;
    context.hdd = &hdd;
    context.found = {&f1, &f2};
    context.primary_dump = 0;
    context.secondary_dump = 1;
    context.executable = "oldbox.exe";
    LaunchPlan plan = make_launch_plan(context);
    CHECK(plan.playable);
    auto has_pair = [&](const std::string& flag, const std::string& value) {
        for (std::size_t i = 0; i + 1 < plan.args.size(); ++i)
            if (plan.args[i] == flag && plan.args[i + 1] == value) return true;
        return false;
    };
    CHECK(has_pair("--hdd", hdd.path));
    CHECK(has_pair("--floppy", f1.launch_path));
    CHECK(has_pair("--floppy-b", f2.launch_path));
    CHECK(plan.command_line.find("--floppy-b") != std::string::npos);

    // A CD game with a boot floppy.
    GameRecord cd_game;
    cd_game.id = "cd";
    cd_game.title = "CD";
    cd_game.os = {"dos"};
    DumpRecord cd;
    cd.label = "CD";
    cd.media = "cd";
    cd.format = "cue";
    cd.fingerprint = "v1:cd";
    cd_game.dumps = {cd};
    FoundDump found_cd{"v1:cd", "cd", "cue", "C:/isos/game.cue", {"C:/isos/game.cue", "C:/isos/game.bin"}, 700000000};
    DiskAsset boot;
    boot.kind = DiskAsset::Kind::Floppy;
    boot.path = "assets/floppy/freedos-win95.img";
    boot.recognized = true;
    boot.has_freedos = true;
    boot.has_dos = true;
    LaunchContext cd_context;
    cd_context.game = &cd_game;
    cd_context.found = {&found_cd};
    cd_context.boot_floppy = &boot;
    cd_context.executable = "oldbox.exe";
    LaunchPlan cd_plan = make_launch_plan(cd_context);
    CHECK(cd_plan.playable);
    auto has_pair_cd = [&](const std::string& flag, const std::string& value) {
        for (std::size_t i = 0; i + 1 < cd_plan.args.size(); ++i)
            if (cd_plan.args[i] == flag && cd_plan.args[i + 1] == value) return true;
        return false;
    };
    CHECK(has_pair_cd("--cdrom", found_cd.launch_path));
    CHECK(has_pair_cd("--floppy", boot.path));

    // Missing dumps make the game unplayable.
    LaunchContext missing;
    missing.game = &game;
    missing.found = {nullptr, nullptr};
    missing.executable = "oldbox.exe";
    LaunchPlan missing_plan = make_launch_plan(missing);
    CHECK(!missing_plan.playable);
    CHECK(!missing_plan.errors.empty());

    // Compatibility checks.
    const GameRecord dos_game = game;
    CHECK(evaluate_hdd_for_game(dos_game, &hdd, false).verdict == TargetVerdict::Ok);
    CHECK(evaluate_hdd_for_game(dos_game, &data, false).verdict == TargetVerdict::Warning);
    CHECK(evaluate_hdd_for_game(dos_game, &data, true).verdict == TargetVerdict::Ok);
    GameRecord windows_game = game;
    windows_game.os = {"win95"};
    CHECK(evaluate_hdd_for_game(windows_game, &data, false).verdict == TargetVerdict::Error);
    CHECK(evaluate_hdd_for_game(windows_game, &hdd, false).verdict == TargetVerdict::Ok);
    GameRecord big_game = game;
    big_game.install_mb = 1000;
    CHECK(evaluate_hdd_for_game(big_game, &hdd, false).verdict == TargetVerdict::Error);
}

TEST(hdd_create_dialog_helpers) {
    // Slider mapping: clamped, snapped to 16 MB steps, endpoints exact.
    CHECK_EQ(hdd_size_from_slider(-0.5f), kHddSliderMinMb);
    CHECK_EQ(hdd_size_from_slider(0.0f), kHddSliderMinMb);
    CHECK_EQ(hdd_size_from_slider(1.0f), kHddSliderMaxMb);
    CHECK_EQ(hdd_size_from_slider(1.5f), kHddSliderMaxMb);
    CHECK_EQ(hdd_size_from_slider(0.0f), 16);
    CHECK_EQ(hdd_size_from_slider(0.5f), 16 + 256 * kHddSliderStepMb); // lround(511/2) = 256 steps
    CHECK_EQ(kHddSliderMinMb + kHddSliderSteps * kHddSliderStepMb, kHddSliderMaxMb);
    float previous = -1.0f;
    for (int i = 0; i <= 100; ++i) {
        const float t = float(i) / 100.0f;
        const int mb = hdd_size_from_slider(t);
        CHECK(mb >= previous);          // monotonic
        CHECK(mb % kHddSliderStepMb == 0); // snapped
        CHECK(mb >= kHddSliderMinMb && mb <= kHddSliderMaxMb);
        // Roundtrip: the knob derived from the snapped size stays within half
        // a step of the requested position.
        const float back = hdd_slider_from_size(mb);
        CHECK(std::fabs(back - t) <= 0.5f / float(kHddSliderSteps) + 1e-6f);
        previous = float(mb);
    }
    CHECK_EQ(hdd_slider_from_size(0), 0.0f);
    CHECK_EQ(hdd_slider_from_size(999999), 1.0f);
    CHECK_EQ(hdd_slider_from_size(512), 496.0f / float(kHddSliderMaxMb - kHddSliderMinMb));

    // Default naming follows the tools/make_hdd.py convention.
    CHECK_EQ(hdd_default_name(512), std::string("oldbox-hdd-512mb.img"));

    // Sanitizing: directories are dropped (both separator kinds), junk
    // characters are filtered, an .img/.raw extension is ensured, and a
    // wrong extension is replaced rather than suffixed.
    CHECK_EQ(sanitize_hdd_file_name(R"(C:\games\my disk)"), std::string("mydisk.img"));
    CHECK_EQ(sanitize_hdd_file_name("../x/win95.raw"), std::string("win95.raw"));
    CHECK_EQ(sanitize_hdd_file_name("DISK.BMP"), std::string("DISK.img"));
    CHECK_EQ(sanitize_hdd_file_name("old image.IMG"), std::string("oldimage.img"));
    CHECK_EQ(sanitize_hdd_file_name("data_"), std::string("data_.img"));
    CHECK(sanitize_hdd_file_name("..").empty());
    CHECK(sanitize_hdd_file_name("///").empty());

    // Collision handling: free names pass through, taken names get -2, -3...
    const TempDir dir("hdd_names");
    write_file(dir.path / "a.img", "x");
    CHECK_EQ(unique_hdd_file_name(dir.path.string(), "b.img"), "b.img");
    CHECK_EQ(unique_hdd_file_name(dir.path.string(), "a.img"), "a-2.img");
    write_file(dir.path / "a-2.img", "x");
    CHECK_EQ(unique_hdd_file_name(dir.path.string(), "a.img"), "a-3.img");
}

TEST(main_scan_items) {
    GameRecord game;
    game.cover = "launcher/scans/g/cover.png";
    game.back = "launcher/scans/g/back.png";
    game.disc = "launcher/scans/g/disc.png";
    game.discs = {{"Диск 1", "launcher/scans/g/disc-1.png"}, {"Диск 2", "launcher/scans/g/disc-2.png"}};

    // Multi-disc: the resolved path is labelled with its DiscArtwork.
    const auto second = main_scan_items(game, "launcher/scans/g/disc-2.png");
    CHECK_EQ(second.size(), std::size_t(3));
    CHECK_EQ(second[0].path, game.cover);
    CHECK_EQ(second[0].caption, std::string("Обложка"));
    CHECK_EQ(second[1].path, std::string("launcher/scans/g/disc-2.png"));
    CHECK_EQ(second[1].caption, std::string("Диск · Диск 2"));
    CHECK_EQ(second[2].path, game.back);
    CHECK_EQ(second[2].caption, std::string("Задняя обложка"));

    // game.disc does not match any labelled discs[] entry: plain caption.
    const auto single = main_scan_items(game, game.disc);
    CHECK_EQ(single[1].caption, std::string("Диск"));

    // Empty and duplicate paths collapse.
    GameRecord minimal;
    minimal.cover = "c.png";
    minimal.back = "c.png";
    const auto dedup = main_scan_items(minimal, "");
    CHECK_EQ(dedup.size(), std::size_t(1));
    CHECK_EQ(dedup[0].caption, std::string("Обложка"));

    GameRecord empty;
    CHECK(main_scan_items(empty, "").empty());
}
