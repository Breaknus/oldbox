// Tests for the launcher HDD formatter: the created image must match the
// on-disk state a guest FDISK + FORMAT C: pass leaves behind (MBR with one
// active primary partition from LBA 63 + empty FAT volume) and must parse
// back through disk_inspect - the same reader the launcher cards use.
#include "disk_inspect.hpp"
#include "hdd_format.hpp"
#include "tests/test.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

using namespace oldbox;

int g_counter = 0;

std::string unique_path(const char* tag) {
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    return (fs::temp_directory_path() /
            std::format("oldbox_hddfmt_{}_{}_{}.img", tag, stamp, ++g_counter))
        .string();
}

std::vector<std::uint8_t> read_at(const std::string& path, std::uint64_t offset, std::size_t len) {
    std::ifstream file(path, std::ios::binary);
    file.seekg(std::uint64_t(offset));
    std::vector<std::uint8_t> data(len);
    file.read(reinterpret_cast<char*>(data.data()), std::streamsize(len));
    CHECK_EQ(std::size_t(file.gcount()), len);
    return data;
}

std::uint32_t le16(const std::vector<std::uint8_t>& d, std::size_t off) {
    return std::uint32_t(d[off] | (d[off + 1] << 8));
}

std::uint32_t le32(const std::vector<std::uint8_t>& d, std::size_t off) {
    return std::uint32_t(d[off] | (d[off + 1] << 8) | (d[off + 2] << 16) | (std::uint32_t(d[off + 3]) << 24));
}

constexpr std::uint64_t operator""_mb(unsigned long long mb) { return mb * 1024 * 1024; }

void drop(const std::string& path) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
}

} // namespace

TEST(hdd_format_plan_size_classes) {
    // FAT16 fallback for the two smallest slider steps...
    const HddFormatPlan p16 = plan_hdd_format(16_mb);
    CHECK(p16.valid);
    CHECK(!p16.fat32);
    CHECK_EQ(p16.filesystem, "FAT16");
    CHECK_EQ(p16.sectors_per_cluster, 4u); // MS-DOS style 2 KiB clusters
    CHECK_EQ(p16.partition_type, 0x04);
    CHECK_EQ(p16.partition_start, 63u);
    CHECK_EQ(p16.partition_sectors, std::uint32_t(16_mb / 512 - 63));
    CHECK(p16.cluster_count >= 4085 && p16.cluster_count <= 65524);
    CHECK(p16.root_entries == 512);

    const HddFormatPlan p32 = plan_hdd_format(32_mb);
    CHECK(p32.valid && !p32.fat32);
    CHECK_EQ(p32.partition_type, 0x04);

    // ...FAT32 from 48 MiB up, with FORMAT-like cluster sizes.
    const HddFormatPlan p48 = plan_hdd_format(48_mb);
    CHECK(p48.valid && p48.fat32);
    CHECK_EQ(p48.filesystem, "FAT32");
    CHECK_EQ(p48.sectors_per_cluster, 1u);
    CHECK_EQ(p48.partition_type, 0x0B);
    CHECK(p48.cluster_count >= 65525);
    CHECK_EQ(p48.root_entries, 0u);
    CHECK_EQ(p48.reserved_sectors, 32u);

    const HddFormatPlan p64 = plan_hdd_format(64_mb);
    CHECK_EQ(p64.sectors_per_cluster, 1u);
    CHECK_EQ(p64.partition_type, 0x0B);
    const HddFormatPlan p128 = plan_hdd_format(128_mb);
    CHECK_EQ(p128.sectors_per_cluster, 2u);
    CHECK_EQ(p128.partition_type, 0x0B);
    const HddFormatPlan p256 = plan_hdd_format(256_mb);
    CHECK_EQ(p256.sectors_per_cluster, 4u);

    const HddFormatPlan p512 = plan_hdd_format(512_mb);
    CHECK_EQ(p512.sectors_per_cluster, 8u); // Win98 FORMAT sizing
    CHECK_EQ(p512.partition_type, 0x0C);    // CHS saturates above ~504 MiB
    const HddFormatPlan p2g = plan_hdd_format(2048_mb);
    CHECK_EQ(p2g.partition_type, 0x0C);
    const HddFormatPlan p8g = plan_hdd_format(8192_mb);
    CHECK_EQ(p8g.partition_type, 0x0C);
    CHECK(p8g.cluster_count >= 65525 && p8g.cluster_count <= 268435444u);

    // Every slider step from 48 MiB up must plan a valid FAT32 volume.
    for (std::uint64_t mb = 48; mb <= 8192; mb += 16) {
        const HddFormatPlan p = plan_hdd_format(mb * 1024 * 1024);
        if (!p.valid || !p.fat32 || p.cluster_count < 65525) {
            oldbox::test::fail(__FILE__, __LINE__, std::format("FAT32 not planned for {} MiB", mb));
        }
    }

    // Reject sector misalignment and sizes too small for any FAT volume.
    HddFormatPlan bad = plan_hdd_format(0);
    CHECK(!bad.valid);
    bad = plan_hdd_format(511);
    CHECK(!bad.valid);
    bad = plan_hdd_format(1000);
    CHECK(!bad.valid);
    bad = plan_hdd_format(1024 * 1024);
    CHECK(!bad.valid);
}

TEST(create_formatted_hdd_fat16_volume) {
    constexpr std::uint64_t kBytes = 16_mb;
    const HddFormatPlan plan = plan_hdd_format(kBytes);
    CHECK(plan.valid && !plan.fat32);

    std::string error;
    const std::string path = unique_path("hddfmt16");
    CHECK(create_formatted_hdd(path, kBytes, error));
    std::error_code ec;
    CHECK_EQ(fs::file_size(path, ec), kBytes);

    // The launcher card reads it back as an empty formatted volume with
    // (almost) all space free.
    const DiskAsset asset = inspect_disk_image(path, DiskAsset::Kind::Hdd);
    CHECK(asset.recognized);
    CHECK_EQ(asset.filesystem, "FAT16");
    CHECK_EQ(asset.total_mb, 15u);
    CHECK_EQ(asset.free_mb, 15u);

    const auto mbr = read_at(path, 0, 512);
    CHECK_EQ(mbr[0x1FE], 0x55);
    CHECK_EQ(mbr[0x1FF], 0xAA);
    CHECK_EQ(mbr[0x1BE], 0x80); // active: FDISK "make active?" answered yes
    CHECK_EQ(mbr[0x1BF], 0x01); // start CHS 0/1/1
    CHECK_EQ(mbr[0x1C0], 0x01);
    CHECK_EQ(mbr[0x1C1], 0x00);
    CHECK_EQ(mbr[0x1C2], 0x04);
    CHECK_EQ(mbr[0x1C3], 0x08); // end CHS cyl 32 / head 8 / sector 8
    CHECK_EQ(mbr[0x1C4], 0x08);
    CHECK_EQ(mbr[0x1C5], 0x20);
    CHECK_EQ(le32(mbr, 0x1C6), 63u);
    CHECK_EQ(le32(mbr, 0x1CA), std::uint32_t(kBytes / 512 - 63));
    for (int i = 1; i < 4; ++i) CHECK_EQ(mbr[std::size_t(0x1BE + i * 16)], 0x00);

    const auto boot = read_at(path, 63ull * 512, 512);
    CHECK_EQ(boot[0], 0xEB);
    CHECK_EQ(boot[1], 0x3C); // jump over the BPB, code starts at 0x3E
    CHECK_EQ(boot[2], 0x90);
    CHECK_EQ(le16(boot, 11), 512u);
    CHECK_EQ(boot[13], plan.sectors_per_cluster);
    CHECK_EQ(le16(boot, 14), 1u); // reserved
    CHECK_EQ(boot[16], 2u);
    CHECK_EQ(le16(boot, 17), 512u); // root entries
    CHECK_EQ(le16(boot, 19), std::uint32_t(kBytes / 512 - 63));
    CHECK_EQ(boot[21], 0xF8u);
    CHECK_EQ(le16(boot, 22), plan.fat_sectors);
    CHECK_EQ(le16(boot, 24), 63u);
    CHECK_EQ(le16(boot, 26), 16u);
    CHECK_EQ(le32(boot, 28), 63u); // hidden sectors
    CHECK_EQ(le32(boot, 32), std::uint32_t(kBytes / 512 - 63));
    CHECK_EQ(boot[36], 0x80u);
    CHECK_EQ(boot[38], 0x29u); // extended boot signature
    CHECK(le32(boot, 39) != 0);
    CHECK_EQ(le16(boot, 22), 32u); // 8152 clusters -> 32 FAT sectors
    CHECK_EQ(boot[43], 'N');       // "NO NAME    " reads back as no label
    CHECK_EQ(boot[54], 'F');
    CHECK_EQ(boot[55], 'A');
    CHECK_EQ(boot[61], ' ');
    CHECK_EQ(boot[510], 0x55);
    CHECK_EQ(boot[511], 0xAA);

    const auto fat = read_at(path, 64ull * 512, 8);
    CHECK_EQ(fat[0], 0xF8u); // media descriptor in entry 0 ...
    CHECK_EQ(fat[1], 0xFFu);
    CHECK_EQ(fat[2], 0xFFu); // ... and EOC in entry 1; the rest is free
    CHECK_EQ(fat[3], 0xFFu);
    CHECK_EQ(fat[4], 0x00u);
    CHECK_EQ(fat[5], 0x00u);
    CHECK_EQ(fat[6], 0x00u);
    CHECK_EQ(fat[7], 0x00u);

    drop(path);
}

TEST(create_formatted_hdd_fat32_volume) {
    constexpr std::uint64_t kBytes = 64_mb;
    const HddFormatPlan plan = plan_hdd_format(kBytes);
    CHECK(plan.valid && plan.fat32);

    std::string error;
    const std::string path = unique_path("hddfmt64");
    CHECK(create_formatted_hdd(path, kBytes, error));
    std::error_code ec;
    CHECK_EQ(fs::file_size(path, ec), kBytes);

    const DiskAsset asset = inspect_disk_image(path, DiskAsset::Kind::Hdd);
    CHECK(asset.recognized);
    CHECK_EQ(asset.filesystem, "FAT32");
    CHECK_EQ(asset.total_mb, 63u);
    CHECK(asset.free_mb > 60 && asset.free_mb <= 63u);
    CHECK(!asset.has_dos && !asset.has_windows && !asset.has_freedos);

    const auto mbr = read_at(path, 0, 512);
    CHECK_EQ(mbr[0x1BE], 0x80);
    CHECK_EQ(mbr[0x1BF], 0x01);
    CHECK_EQ(mbr[0x1C0], 0x01);
    CHECK_EQ(mbr[0x1C1], 0x00);
    CHECK_EQ(mbr[0x1C2], 0x0B);
    CHECK_EQ(mbr[0x1C3], 0x00); // end CHS: cyl 130, head 0, sector 32
    CHECK_EQ(mbr[0x1C4], 0x20);
    CHECK_EQ(mbr[0x1C5], 130);
    CHECK_EQ(le32(mbr, 0x1C6), 63u);
    CHECK_EQ(le32(mbr, 0x1CA), std::uint32_t(kBytes / 512 - 63));
    // Our own stub, not a copy of any shipped master boot record.
    const std::uint8_t kStubPrefix[] = {0xFA, 0x33, 0xC0, 0x8E, 0xD0, 0xBC, 0x00, 0x7C};
    for (std::size_t i = 0; i < sizeof(kStubPrefix); ++i) CHECK_EQ(mbr[i], kStubPrefix[i]);

    const std::uint64_t volume = 63ull * 512;
    const auto boot = read_at(path, volume, 512);
    CHECK_EQ(boot[0], 0xEB);
    CHECK_EQ(boot[1], 0x5C); // code starts at 0x5E for FAT32
    CHECK_EQ(boot[2], 0x90);
    CHECK_EQ(le16(boot, 11), 512u);
    CHECK_EQ(boot[13], plan.sectors_per_cluster);
    CHECK_EQ(le16(boot, 14), 32u);
    CHECK_EQ(boot[16], 2u);
    CHECK_EQ(le16(boot, 17), 0u);  // FAT32: no fixed root directory
    CHECK_EQ(le16(boot, 19), 0u);  // FAT32: total sectors live at +32
    CHECK_EQ(boot[21], 0xF8u);
    CHECK_EQ(le16(boot, 22), 0u);
    CHECK_EQ(le32(boot, 32), std::uint32_t(kBytes / 512 - 63));
    CHECK_EQ(le32(boot, 36), plan.fat_sectors);
    CHECK_EQ(le32(boot, 44), 2u);  // root directory cluster
    CHECK_EQ(le16(boot, 48), 1u);  // FSInfo sector
    CHECK_EQ(le16(boot, 50), 6u);  // backup boot sector
    CHECK_EQ(boot[66], 0x29u);
    CHECK(le32(boot, 67) != 0);    // volume serial from date/time
    CHECK_EQ(boot[82], 'F');       // "FAT32   "
    CHECK_EQ(boot[83], 'A');
    CHECK_EQ(boot[89], ' ');
    CHECK_EQ(boot[510], 0x55);
    CHECK_EQ(boot[511], 0xAA);

    // FSInfo: signatures plus honest free counts for the empty volume.
    const auto fsinfo = read_at(path, volume + 512, 512);
    CHECK_EQ(fsinfo[0], 0x52u);
    CHECK_EQ(fsinfo[1], 0x52u);
    CHECK_EQ(fsinfo[2], 0x61u);
    CHECK_EQ(fsinfo[3], 0x41u); // "RRaA"
    CHECK_EQ(le32(fsinfo, 0x1E4), plan.cluster_count - 1);
    CHECK_EQ(le32(fsinfo, 0x1E8), 3u);
    CHECK_EQ(fsinfo[0x1FC], 0x72u);
    CHECK_EQ(fsinfo[0x1FD], 0x72u);
    CHECK_EQ(fsinfo[0x1FE], 0x41u);
    CHECK_EQ(fsinfo[0x1FF], 0x61u); // "rrAa"

    // Recovery copies of the boot sector and FSInfo at 6/7, like FORMAT keeps.
    const auto backup = read_at(path, volume + 6ull * 512, 512);
    CHECK(backup == boot);
    const auto fsbackup = read_at(path, volume + 7ull * 512, 512);
    CHECK(fsbackup == fsinfo);

    // FAT: media descriptor, two EOCs and the empty root chain.
    const auto fat = read_at(path, volume + std::uint64_t(plan.reserved_sectors) * 512, 12);
    CHECK_EQ(le32(fat, 0), 0x0FFFFFF8u);
    CHECK_EQ(le32(fat, 4), 0x0FFFFFFFu);
    CHECK_EQ(le32(fat, 8), 0x0FFFFFFFu);

    drop(path);
}

TEST(create_formatted_hdd_rejects_bad_sizes) {
    std::string error;
    const std::string path = unique_path("hddfmtbad");
    error.clear();
    CHECK(!create_formatted_hdd(path, 511, error));
    CHECK(!error.empty());
    error.clear();
    CHECK(!create_formatted_hdd(path, 1000, error));
    CHECK(!error.empty());
    error.clear();
    CHECK(!create_formatted_hdd(path, 1024 * 1024, error)); // below the FAT minimum
    CHECK(!error.empty());
    std::error_code ec;
    CHECK(!fs::exists(path, ec));
}

TEST(create_formatted_hdd_8gb_fat32) {
    constexpr std::uint64_t kBytes = 8192_mb;
    const HddFormatPlan plan = plan_hdd_format(kBytes);
    CHECK(plan.valid && plan.fat32);
    CHECK_EQ(plan.sectors_per_cluster, 8u);
    CHECK_EQ(plan.partition_type, 0x0C);
    CHECK(plan.cluster_count >= 65525 && plan.cluster_count <= 268435444u);

    std::string error;
    const std::string path = unique_path("hddfmt8g");
    CHECK(create_formatted_hdd(path, kBytes, error));
    std::error_code ec;
    CHECK_EQ(fs::file_size(path, ec), kBytes); // sparse, exact size

    const auto mbr = read_at(path, 0, 512);
    CHECK_EQ(mbr[0x1C2], 0x0Cu);
    CHECK_EQ(mbr[0x1C3], 0x0Fu); // CHS end saturated at 1023/15/63
    CHECK_EQ(mbr[0x1C4], 0xFFu);
    CHECK_EQ(mbr[0x1C5], 0xFFu);
    CHECK_EQ(le32(mbr, 0x1C6), 63u);
    CHECK_EQ(le32(mbr, 0x1CA), std::uint32_t(16777216 - 63));

    const DiskAsset asset = inspect_disk_image(path, DiskAsset::Kind::Hdd);
    CHECK(asset.recognized);
    CHECK_EQ(asset.filesystem, "FAT32");
    CHECK(asset.free_mb > 7900);
    drop(path);
}
