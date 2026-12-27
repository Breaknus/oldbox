#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace oldbox {

// One cue-sheet track; relative file names are resolved against the cue's
// directory by the caller.
struct CueTrack {
    int number = 0;
    std::string type; // AUDIO, MODE1/2048, MODE1/2352, ...
    std::string file;
};
struct CueSheet {
    std::vector<CueTrack> tracks;
    std::vector<std::string> files; // every FILE entry, in order (unresolved)
    [[nodiscard]] bool has_audio() const;
};
bool parse_cue_sheet(const std::string& cue_path, CueSheet& out, std::string& error);
std::string resolve_cue_file(const std::string& cue_path, const std::string& name);

// Inspected emulator media asset (hard disk image, floppy image or CD image).
struct DiskAsset {
    enum class Kind { Hdd, Floppy, Cd };
    Kind kind = Kind::Hdd;
    std::string path;
    std::string name; // display name (file name)
    std::uint64_t size_bytes = 0;

    bool recognized = false; // a filesystem/ISO was found
    std::string filesystem;  // FAT12, FAT16, FAT32, ISO9660
    std::string volume_label;
    std::uint64_t total_mb = 0;
    std::uint64_t free_mb = 0;

    std::string os;        // "Windows 9x", "MS-DOS", "FreeDOS", "Data disk", "Empty"
    std::string os_detail; // e.g. "Windows directory, SYSTEM.INI"
    bool bootable = false;
    std::vector<std::string> root_entries;
    bool has_windows = false;
    bool has_dos = false;
    bool has_freedos = false;

    // CD-specific
    int tracks = 0;
    bool has_cdda = false;
    bool el_torito = false;
    std::string error;
};

// Inspects a raw HDD/floppy image.  The FAT12/16/32 reader only needs the
// BPB, FAT and directories; it reads 512-byte sectors on demand.
DiskAsset inspect_disk_image(const std::string& path, DiskAsset::Kind kind);
DiskAsset inspect_cd_image(const std::string& path);

// Creates a zero-filled raw HDD image of exactly `bytes` bytes (a multiple of
// 512, at least one sector).  The image is deliberately unpartitioned: the
// guest OS is expected to run FDISK/FORMAT on it, exactly like the images
// made by tools/make_hdd.py.
bool create_blank_hdd(const std::string& path, std::uint64_t bytes, std::string& error);

std::vector<DiskAsset> discover_hdd_assets(const std::string& assets_dir);
std::vector<DiskAsset> discover_floppy_assets(const std::string& assets_dir);

} // namespace oldbox
