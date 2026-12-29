// Formatter for new launcher hard-disk images: writes the on-disk state a
// guest FDISK + FORMAT C: pass would leave behind.  The guest still reads
// every structure through emulated ATA with its own BIOS/drivers; nothing
// here intercepts or replaces guest code.  The MBR and volume boot stubs
// are original OldBox 16-bit code (see the byte tables below), not copies
// of any shipped master boot record.
#include "hdd_format.hpp"

#include <cstdio>
#include <ctime>
#include <filesystem>
#include <optional>
#include <vector>

namespace fs = std::filesystem;

namespace oldbox {
namespace {

constexpr std::uint32_t kSector = 512;
constexpr std::uint32_t kHeads = 16;      // same translation as AtaController
constexpr std::uint32_t kSectorsPerTrack = 63;
constexpr std::uint32_t kTrack = kHeads * kSectorsPerTrack; // 1008 sectors
constexpr std::uint32_t kFat32MinClusters = 65525;
constexpr std::uint32_t kFat32MaxClusters = 268435444u;
constexpr std::uint32_t kFat16MinClusters = 4085;
constexpr std::uint32_t kFat16MaxClusters = 65524;

void put16(std::uint8_t* p, std::uint32_t v) {
    p[0] = std::uint8_t(v & 0xFF);
    p[1] = std::uint8_t((v >> 8) & 0xFF);
}

void put32(std::uint8_t* p, std::uint32_t v) {
    p[0] = std::uint8_t(v & 0xFF);
    p[1] = std::uint8_t((v >> 8) & 0xFF);
    p[2] = std::uint8_t((v >> 16) & 0xFF);
    p[3] = std::uint8_t((v >> 24) & 0xFF);
}

// LBA -> CHS in the 16/63 translation; beyond 1023 cylinders the fields
// saturate (the classic BIOS barrier) exactly like a period FDISK would.
struct Chs {
    std::uint32_t cylinder = 0;
    std::uint32_t head = 0;
    std::uint32_t sector = 0; // 1-based
};

Chs lba_to_chs(std::uint64_t lba) {
    Chs chs;
    chs.cylinder = std::uint32_t(lba / kTrack);
    chs.head = std::uint32_t((lba / kSectorsPerTrack) % kHeads);
    chs.sector = std::uint32_t(lba % kSectorsPerTrack) + 1;
    if (chs.cylinder > 1023) {
        chs.cylinder = 1023;
        chs.head = kHeads - 1;
        chs.sector = kSectorsPerTrack;
    }
    return chs;
}

// True when the last sector is beyond what 16/63 CHS fields can express
// (the drive is then only fully addressable through LBA).
bool chs_saturated(std::uint64_t lba) {
    return lba / kTrack > 1023;
}

void put_chs(std::uint8_t* p, const Chs& chs) {
    p[0] = std::uint8_t(chs.head);
    p[1] = std::uint8_t((chs.sector & 0x3F) | ((chs.cylinder >> 8) & 0x03) << 6);
    p[2] = std::uint8_t(chs.cylinder & 0xFF);
}

// Volume id like a period FORMAT: mixed from the current date and time.
std::uint32_t volume_id() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    const std::uint32_t value = (std::uint32_t(tm.tm_mon + 1) << 28) |
                                (std::uint32_t(tm.tm_mday) << 23) |
                                (std::uint32_t(tm.tm_hour) << 18) |
                                (std::uint32_t(tm.tm_min) << 12) |
                                (std::uint32_t(tm.tm_sec) << 6) |
                                (std::uint32_t(tm.tm_year + 1900) & 0x3F);
    return value != 0 ? value : 0x19980801u;
}

// Cluster sizes a period FORMAT would pick, largest first, so the resulting
// volume stays inside the FAT32 cluster range.  4 KiB from 512 MiB matches
// Win98 FORMAT; smaller volumes shrink the cluster to keep >= 65525
// clusters (legal per the FAT32 spec, just not reachable from FDISK).
std::uint32_t preferred_fat32_spc(std::uint64_t bytes) {
    if (bytes >= std::uint64_t(512) << 20) return 8;
    if (bytes >= std::uint64_t(256) << 20) return 4;
    if (bytes >= std::uint64_t(128) << 20) return 2;
    return 1;
}

std::uint32_t ceil_div(std::uint64_t a, std::uint64_t b) {
    return std::uint32_t((a + b - 1) / b);
}

bool try_fat32(HddFormatPlan& plan, std::uint32_t spc) {
    const std::uint64_t reserved = 32; // boot sector, FSInfo, backup copies
    // Upper-bound estimate first, then one refinement so the stored cluster
    // count matches the final (possibly slightly larger) FAT size exactly.
    const std::uint64_t clusters_est = (plan.partition_sectors - reserved) / spc;
    std::uint32_t fat = ceil_div((clusters_est + 2) * 4, kSector);
    fat = fat > ceil_div(((plan.partition_sectors - reserved - 2ull * fat) / spc + 2) * 4, kSector)
              ? fat
              : ceil_div(((plan.partition_sectors - reserved - 2ull * fat) / spc + 2) * 4, kSector);
    const std::uint64_t data = plan.partition_sectors - reserved - 2ull * fat;
    if (data < spc) return false;
    const std::uint64_t clusters = data / spc;
    if (clusters < kFat32MinClusters || clusters > kFat32MaxClusters) return false;
    plan.fat32 = true;
    plan.filesystem = "FAT32";
    plan.sectors_per_cluster = spc;
    plan.reserved_sectors = std::uint32_t(reserved);
    plan.fat_sectors = fat;
    plan.root_entries = 0;
    plan.cluster_count = std::uint32_t(clusters);
    return true;
}

bool try_fat16(HddFormatPlan& plan, std::uint32_t spc) {
    const std::uint64_t reserved = 1;
    const std::uint64_t root_dir_sectors = 32; // 512 entries
    const std::uint64_t clusters_est =
        (plan.partition_sectors - reserved - 2 - root_dir_sectors) / spc;
    std::uint32_t fat = ceil_div((clusters_est + 2) * 2, kSector);
    fat = fat > ceil_div(((plan.partition_sectors - reserved - 2ull * fat - root_dir_sectors) / spc + 2) * 2,
                         kSector)
              ? fat
              : ceil_div(((plan.partition_sectors - reserved - 2ull * fat - root_dir_sectors) / spc + 2) * 2,
                         kSector);
    const std::uint64_t data =
        plan.partition_sectors - reserved - 2ull * fat - root_dir_sectors;
    if (data < spc) return false;
    const std::uint64_t clusters = data / spc;
    if (clusters < kFat16MinClusters || clusters > kFat16MaxClusters) return false;
    plan.fat32 = false;
    plan.filesystem = "FAT16";
    plan.sectors_per_cluster = spc;
    plan.reserved_sectors = std::uint32_t(reserved);
    plan.fat_sectors = fat;
    plan.root_entries = 512;
    plan.cluster_count = std::uint32_t(clusters);
    return true;
}

// Original OldBox master boot stub.  Relocates itself 0x7C00 -> 0x0600,
// finds the active partition, loads its boot sector by CHS from the table
// entry (start CHS 0/1/1 is invariant under BIOS LBA translation), checks
// the 0xAA55 signature and jumps; otherwise prints a message, waits for a
// key and triggers INT 19h.
constexpr std::uint8_t kMbrStub[] = {
    // 0000:7C00: set up segments and stack below the code, then copy
    // ourselves down to 0x0600 so the boot sector can load at 0x7C00.
    0xFA,                                   // cli
    0x33, 0xC0,                             // xor ax, ax
    0x8E, 0xD0,                             // mov ss, ax
    0xBC, 0x00, 0x7C,                       // mov sp, 0x7C00
    0x8E, 0xD8,                             // mov ds, ax
    0x8E, 0xC0,                             // mov es, ax
    0xFB,                                   // sti
    0xB9, 0x00, 0x01,                       // mov cx, 0x0100        (512 bytes)
    0xBE, 0x00, 0x7C,                       // mov si, 0x7C00
    0xBF, 0x00, 0x06,                       // mov di, 0x0600
    0xFC,                                   // cld
    0xF3, 0xA5,                             // rep movsw
    0xEA, 0x1E, 0x06, 0x00, 0x00,           // jmp far 0x0000:0x061E
    // 0000:061E: DL (boot drive) passes through untouched; scan the table.
    0x90, 0x90,                             // nop nop               (layout filler)
    0xBB, 0xBE, 0x07,                       // mov bx, 0x07BE        (0x600+0x1BE: entry 0)
    // scan:
    0xF6, 0x47, 0x00, 0x80,                 // test byte [bx+0x00], 0x80
    0x75, 0x0E,                             // jnz found (0x0637)
    0x83, 0xC3, 0x10,                       // add bx, 0x10
    0x81, 0xFB, 0xFE, 0x07,                 // cmp bx, 0x07FE        (past entry 3)
    0x72, 0xF1,                             // jb scan (0x0623)
    0xBE, 0x71, 0x06,                       // mov si, 0x0671        ("No active partition.")
    0xEB, 0x23,                             // jmp print (0x065A)
    // found (0x0637): CHS start from the table entry -> INT 13h AH=02h.
    // DX = DH:head from the entry, DL:boot drive from the BIOS.
    0x8A, 0x77, 0x01,                       // mov dh, [bx+0x01]     (head)
    0x8B, 0x4F, 0x02,                       // mov cx, [bx+0x02]     (sector | cyl high)
    0xBB, 0x00, 0x7C,                       // mov bx, 0x7C00        (ES:BX buffer)
    0xB4, 0x02,                             // mov ah, 0x02
    0xB0, 0x01,                             // mov al, 0x01
    0x90, 0x90,                             // nop nop               (DL already = drive)
    0xCD, 0x13,                             // int 0x13
    0x72, 0x0D,                             // jc read_error (0x0657)
    0xA1, 0xFE, 0x7D,                       // mov ax, [0x7DFE]
    0x3D, 0x55, 0xAA,                       // cmp ax, 0xAA55
    0x75, 0x05,                             // jnz read_error (0x0657)
    0xEA, 0x00, 0x7C, 0x00, 0x00,           // jmp far 0x0000:0x7C00 (boot it)
    // read_error (0x0657):
    0xBE, 0x86, 0x06,                       // mov si, 0x0686        ("Read error.")
    // print (0x065A): teletype the ASCIZ message.
    0xAC,                                   // lodsb
    0x08, 0xC0,                             // or al, al
    0x74, 0x09,                             // jz wait (0x0668)
    0xB4, 0x0E,                             // mov ah, 0x0E
    0xBB, 0x07, 0x00,                       // mov bx, 0x0007
    0xCD, 0x10,                             // int 0x10
    0xEB, 0xF2,                             // jmp print (0x065A)
    // wait (0x0668): any key, then let the BIOS pick the next boot device.
    0xB4, 0x00,                             // mov ah, 0x00
    0xCD, 0x16,                             // int 0x16
    0xCD, 0x19,                             // int 0x19
    0xF4,                                   // hlt
    0xEB, 0xFD,                             // jmp 0x066E (hlt loop)
    // messages (0x0671 / 0x0686 after relocation):
    'N', 'o', ' ', 'a', 'c', 't', 'i', 'v', 'e', ' ', 'p', 'a', 'r', 't', 'i',
    't', 'i', 'o', 'n', '.', 0x00,
    'R', 'e', 'a', 'd', ' ', 'e', 'r', 'r', 'o', 'r', '.', 0x00,
};
static_assert(sizeof(kMbrStub) == 0x92, "stub layout feeds the jump immediates above");

// Writes the MBR: stub at 0, disk signature area zero (period FDISK look),
// one active primary partition, 0xAA55 signature.
void build_mbr(const HddFormatPlan& plan, std::uint8_t* sector) {
    for (int i = 0; i < 512; ++i) sector[i] = 0;
    for (std::size_t i = 0; i < sizeof(kMbrStub); ++i) sector[i] = kMbrStub[i];

    std::uint8_t* e = sector + 0x1BE;
    const Chs start = lba_to_chs(plan.partition_start);
    const Chs end = lba_to_chs(std::uint64_t(plan.partition_start) + plan.partition_sectors - 1);
    e[0] = 0x80; // bootable: what FDISK leaves after the "make active?" prompt
    put_chs(e + 1, start);
    e[4] = std::uint8_t(plan.partition_type); // 0x0B/0x0C/0x04/0x06/0x0E from the plan
    put_chs(e + 5, end);
    put32(e + 8, plan.partition_start);
    put32(e + 12, plan.partition_sectors);

    sector[0x1FE] = 0x55;
    sector[0x1FF] = 0xAA;
}

// Original OldBox volume boot stub placed after the BPB: prints a message,
// waits for a key and hands control back to the BIOS via INT 19h.  A later
// guest SYS/Setup replaces the whole sector to boot the volume.
void put_volume_stub(std::uint8_t* sector, std::uint32_t code_start) {
    static const char kMessage[] =
        "This disk has no operating system.\r\n"
        "Insert a system diskette and press any key.";
    const std::uint8_t stub[] = {
        0x33, 0xC0,                             // xor ax, ax
        0x8E, 0xD8,                             // mov ds, ax
        0x8E, 0xC0,                             // mov es, ax
        0xBE, 0x00, 0x00,                       // mov si, 0x7C00+code_start+0x20 (patched)
        0xAC,                                   // lodsb
        0x08, 0xC0,                             // or al, al
        0x74, 0x09,                             // jz wait
        0xB4, 0x0E,                             // mov ah, 0x0E
        0xBB, 0x07, 0x00,                       // mov bx, 0x0007
        0xCD, 0x10,                             // int 0x10
        0xEB, 0xF2,                             // jmp print
        0xB4, 0x00,                             // mov ah, 0x00
        0xCD, 0x16,                             // int 0x16 (wait)
        0xCD, 0x19,                             // int 0x19
        0xF4,                                   // hlt
        0xEB, 0xFD,                             // jmp hlt
    };
    const std::uint32_t msg = code_start + 0x20;
    for (int i = 0; i < 512; ++i) sector[i] = 0;
    sector[0x00] = 0xEB;                        // jmp short over the BPB
    sector[0x01] = std::uint8_t(code_start - 2); // rel from the next IP (0x02), as in "EB 3C 90"
    sector[0x02] = 0x90;
    for (std::size_t i = 0; i < sizeof(stub); ++i) sector[code_start + i] = stub[i];
    const std::uint32_t target = 0x7C00 + msg;
    sector[code_start + 7] = std::uint8_t(target & 0xFF);
    sector[code_start + 8] = std::uint8_t((target >> 8) & 0xFF);
    for (std::size_t i = 0; i < sizeof(kMessage); ++i) sector[msg + i] = std::uint8_t(kMessage[i]);
    sector[0x1FE] = 0x55;
    sector[0x1FF] = 0xAA;
}

void build_boot_sector(const HddFormatPlan& plan, std::uint8_t* sector) {
    put_volume_stub(sector, plan.fat32 ? 0x5E : 0x3E);
    const std::uint32_t serial = volume_id();

    // "NO NAME    " reads back as an empty label, like a FORMAT without a
    // volume label prompt answer (disk_inspect clears it the same way).
    for (std::size_t i = 0; i < 8; ++i) sector[0x03 + i] = "MSWIN4.1"[i];
    put16(sector + 0x0B, plan.bytes_per_sector);
    sector[0x0D] = std::uint8_t(plan.sectors_per_cluster);
    put16(sector + 0x0E, plan.reserved_sectors);
    sector[0x10] = std::uint8_t(plan.fat_copies);
    put16(sector + 0x11, plan.root_entries);
    // BPB totals count volume (partition) sectors, not the whole image.
    put16(sector + 0x13, plan.partition_sectors <= 0xFFFF ? plan.partition_sectors : 0);
    sector[0x15] = 0xF8; // fixed disk media descriptor
    if (plan.fat32) {
        put16(sector + 0x16, 0);
        put32(sector + 0x20, plan.partition_sectors);
        put32(sector + 0x24, plan.fat_sectors);
        put16(sector + 0x28, 0);        // mirror both FATs
        put16(sector + 0x2A, 0);        // fs version
        put32(sector + 0x2C, 2);        // root directory cluster
        put16(sector + 0x30, 1);        // FSInfo sector
        put16(sector + 0x32, 6);        // backup boot sector
        sector[0x40] = 0x80;            // BIOS drive number
        sector[0x42] = 0x29;            // extended boot signature
        put32(sector + 0x43, serial);
        for (std::size_t i = 0; i < 8; ++i) sector[0x52 + i] = "FAT32   "[i];
    } else {
        put16(sector + 0x16, plan.fat_sectors);
        put32(sector + 0x20, plan.partition_sectors);
        sector[0x24] = 0x80;            // BIOS drive number
        sector[0x25] = 0x00;
        sector[0x26] = 0x29;            // extended boot signature
        put32(sector + 0x27, serial);
        for (std::size_t i = 0; i < 11; ++i) sector[0x2B + i] = "NO NAME    "[i];
        for (std::size_t i = 0; i < 8; ++i) sector[0x36 + i] = "FAT16   "[i];
    }
    put32(sector + 0x1C, plan.partition_start); // hidden sectors
    put16(sector + 0x18, kSectorsPerTrack);
    put16(sector + 0x1A, kHeads);
}

// FSInfo (reserved sector 1): signatures, free cluster count (everything
// but the root chain) and first-free hint.
void build_fsinfo(const HddFormatPlan& plan, std::uint8_t* sector) {
    for (int i = 0; i < 512; ++i) sector[i] = 0;
    sector[0x00] = 0x52;
    sector[0x01] = 0x52;
    sector[0x02] = 0x61;
    sector[0x03] = 0x41;                    // "RRaA"
    put32(sector + 0x1E4, plan.cluster_count - 1);
    put32(sector + 0x1E8, 3);               // first free cluster
    sector[0x1FC] = 0x72;
    sector[0x1FD] = 0x72;
    sector[0x1FE] = 0x41;
    sector[0x1FF] = 0x61;                   // "rrAa"
}

// Both FAT copies: media descriptor in entry 0, EOC in entry 1 and, for
// FAT32, EOC for the empty root directory chain in entry 2.
void build_fat(const HddFormatPlan& plan, std::uint8_t* fat) {
    for (std::size_t i = 0; i < std::size_t(plan.fat_sectors) * kSector; ++i) fat[i] = 0;
    if (plan.fat32) {
        put32(fat + 0, 0x0FFFFFF8u);
        put32(fat + 4, 0x0FFFFFFFu);
        put32(fat + 8, 0x0FFFFFFFu);
    } else {
        put16(fat + 0, 0xFFF8);
        put16(fat + 2, 0xFFFF);
    }
}

bool write_at(std::FILE* file, std::uint64_t offset, const std::uint8_t* data, std::size_t len) {
#ifdef _WIN32
    if (_fseeki64(file, static_cast<__int64>(offset), SEEK_SET) != 0) return false;
#else
    if (fseeko(file, static_cast<off_t>(offset), SEEK_SET) != 0) return false;
#endif
    return std::fwrite(data, 1, len, file) == len;
}

} // namespace

HddFormatPlan plan_hdd_format(std::uint64_t bytes) {
    HddFormatPlan plan;
    if (bytes < kSector) {
        plan.error = "image must be at least one sector";
        return plan;
    }
    if (bytes % kSector != 0) {
        plan.error = "image size must be a multiple of 512 bytes";
        return plan;
    }
    plan.total_sectors = bytes / kSector;
    plan.partition_start = 63;
    plan.partition_sectors = std::uint32_t(plan.total_sectors - plan.partition_start);
    if (plan.partition_sectors == 0) {
        plan.error = "image is too small to hold a partition";
        return plan;
    }

    std::optional<HddFormatPlan> fat32;
    for (std::uint32_t spc = preferred_fat32_spc(bytes); spc >= 1; spc /= 2) {
        HddFormatPlan candidate = plan;
        if (try_fat32(candidate, spc)) {
            fat32 = candidate;
            break;
        }
    }
    if (fat32) {
        plan = *fat32;
    } else {
        // Below the FAT32 cluster minimum: MS-DOS style 2 KiB clusters,
        // halving until the volume fits the FAT16 range.
        bool ok = false;
        for (std::uint32_t spc = 4; spc >= 1; spc /= 2) {
            HddFormatPlan candidate = plan;
            if (try_fat16(candidate, spc)) {
                plan = candidate;
                ok = true;
                break;
            }
        }
        if (!ok) {
            plan.error = "image is too small to hold a FAT volume";
            return plan;
        }
    }

    const std::uint64_t end_lba = std::uint64_t(plan.partition_start) + plan.partition_sectors - 1;
    if (plan.fat32) {
        plan.partition_type = chs_saturated(end_lba) ? 0x0C : 0x0B;
    } else {
        plan.partition_type = chs_saturated(end_lba) ? 0x0E : (plan.partition_sectors < 65536 ? 0x04 : 0x06);
    }
    plan.valid = true;
    return plan;
}

bool create_formatted_hdd(const std::string& path, std::uint64_t bytes, std::string& error) {
    const HddFormatPlan plan = plan_hdd_format(bytes);
    if (!plan.valid) {
        error = plan.error;
        return false;
    }

    const fs::path file_path(path);
    if (file_path.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(file_path.parent_path(), ec); // ok when it already exists
    }
    std::FILE* file = std::fopen(path.c_str(), "wb");
    if (!file) {
        error = "cannot open '" + path + "' for writing";
        return false;
    }

    // Everything past the two FAT copies stays implicit zeros (sparse on
    // NTFS/ext4) - only sectors 0..(start + reserved + 2*fats) carry data.
    bool ok = true;
    std::vector<std::uint8_t> mbr(kSector);
    build_mbr(plan, mbr.data());
    ok = ok && write_at(file, 0, mbr.data(), mbr.size());

    if (ok) {
        std::vector<std::uint8_t> reserved(std::size_t(plan.reserved_sectors) * kSector);
        build_boot_sector(plan, reserved.data());
        if (plan.fat32) {
            std::vector<std::uint8_t> fsinfo(kSector);
            build_fsinfo(plan, fsinfo.data());
            // FSInfo at reserved sector 1; copies at 6/7 are what a real
            // FORMAT keeps for recovery.
            for (std::size_t i = 0; i < kSector; ++i) {
                reserved[1 * kSector + i] = fsinfo[i];
                reserved[6 * kSector + i] = reserved[i];
                reserved[7 * kSector + i] = fsinfo[i];
            }
        }
        const std::uint64_t volume = std::uint64_t(plan.partition_start) * kSector;
        ok = ok && write_at(file, volume, reserved.data(), reserved.size());

        if (ok) {
            std::vector<std::uint8_t> fat(std::size_t(plan.fat_sectors) * kSector);
            build_fat(plan, fat.data());
            const std::uint64_t fat_offset = volume + reserved.size();
            ok = ok && write_at(file, fat_offset, fat.data(), fat.size());
            ok = ok && write_at(file, fat_offset + fat.size(), fat.data(), fat.size());
        }
    }

    if (ok) {
        // Pin the exact total size (the same truncate tools/make_hdd.py and
        // create_blank_hdd perform).
#ifdef _WIN32
        ok = _fseeki64(file, static_cast<__int64>(bytes - 1), SEEK_SET) == 0;
#else
        ok = fseeko(file, static_cast<off_t>(bytes - 1), SEEK_SET) == 0;
#endif
        if (ok && std::fputc(0, file) == EOF) ok = false;
    }
    if (std::fclose(file) != 0) ok = false;
    if (!ok) {
        error = "cannot write '" + path + "'";
        std::remove(path.c_str());
        return false;
    }
    std::error_code ec;
    const std::uintmax_t written = fs::file_size(file_path, ec);
    if (ec || written != bytes) {
        error = "short write on '" + path + "'";
        std::remove(path.c_str());
        return false;
    }
    return true;
}

} // namespace oldbox
