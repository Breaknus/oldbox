#pragma once
#include <cstdint>
#include <string>

namespace oldbox {

// On-disk plan for a new hard-disk image: one active primary partition from
// LBA 63 carrying an empty FAT volume, i.e. the state a guest FDISK +
// FORMAT C: pass leaves behind.  FAT32 is used whenever the volume can hold
// the FAT32 spec minimum of 65525 clusters; smaller volumes fall back to
// FAT16 with MS-DOS style 2 KiB clusters (the 16/32 MiB slider steps).
struct HddFormatPlan {
    bool valid = false;
    bool fat32 = true;
    std::string filesystem; // "FAT32" or "FAT16" (same naming as disk_inspect)
    std::uint32_t partition_type = 0;   // MBR entry type: 0x0B/0x0C or 0x04/0x06/0x0E
    std::uint64_t total_sectors = 0;
    std::uint32_t partition_start = 63; // LBA of the volume boot sector
    std::uint32_t partition_sectors = 0;
    std::uint32_t bytes_per_sector = 512;
    std::uint32_t sectors_per_cluster = 0;
    std::uint32_t reserved_sectors = 0; // 32 for FAT32, 1 for FAT16
    std::uint32_t fat_copies = 2;
    std::uint32_t fat_sectors = 0;      // per FAT copy
    std::uint32_t root_entries = 0;     // 0 for FAT32, 512 for FAT16
    std::uint32_t cluster_count = 0;
    std::string error;
};

// Computes the layout `create_formatted_hdd` would write for an image of
// `bytes` bytes; `plan.valid` is false when the size cannot carry a FAT
// volume at all (too small) or is not sector-aligned.
[[nodiscard]] HddFormatPlan plan_hdd_format(std::uint64_t bytes);

// Creates a complete HDD image: MBR with our boot stub and one active
// primary partition from LBA 63, plus an empty FAT volume (FAT32, or FAT16
// below the FAT32 minimum).  Boot code areas carry original OldBox stubs
// that report a non-bootable disk, so the guest later runs SYS/Setup to
// make the volume bootable exactly like on real hardware.
bool create_formatted_hdd(const std::string& path, std::uint64_t bytes, std::string& error);

} // namespace oldbox
