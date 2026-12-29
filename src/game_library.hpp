#pragma once
#include "disk_inspect.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace oldbox {

// One physical file that belongs to a dump.  "role" is informational:
// iso, cue, bin, wav, floppy.  The fingerprint is computed over the payload
// (everything except the cue sheet), so a reformatted cue still matches.
struct DumpFile {
    std::string role;
    std::string name;
    std::uint64_t size = 0;
    std::string sample_sha256;
};

struct DumpRecord {
    std::string id;
    std::string label;
    std::string media;  // "cd" or "floppy"
    std::string format; // "iso", "cue" or "floppy"
    std::string fingerprint; // "v1:<sha256>"
    bool bootable = false;
    std::vector<DumpFile> files;
};

// Scan of one physical disc of a (possibly multi-disc) game.  `path` is
// relative to the assets root, like the other artwork fields.
struct DiscArtwork {
    std::string label;
    std::string path;
};

struct GameRecord {
    std::string id;
    std::string title;
    int year = 0;
    std::string publisher;
    std::string developer;
    std::string genre;
    std::string platform;
    std::string description;
    std::string description_source;
    std::string description_url;
    std::vector<std::string> os; // "dos", "win95"
    int install_mb = 0;
    bool requires_hdd = false;
    bool media_bootable = false;
    int sb_irq = 0;
    std::vector<std::string> extra_args;
    std::vector<DumpRecord> dumps;
    // Asset paths relative to the assets root (the directory that contains
    // launcher/library.json).
    std::string cover;
    std::string back;
    std::string disc; // first disc scan, kept for compatibility
    std::vector<DiscArtwork> discs;
    std::vector<std::string> gallery;
    std::string created;
    std::string modified;
};

struct Library {
    int schema = 1;
    std::string fingerprint_version = "v1";
    std::string updated;
    std::vector<GameRecord> games;
};

// One entry of the game-card scan viewer (cover, current disc scan, back
// cover).  `caption` is shown next to the page counter in the viewer.
struct ScanViewItem {
    std::string path;
    std::string caption;
};

// The main artwork of a game in viewing order: cover, the currently selected
// disc scan (pass the resolved path; for multi-disc games this is
// discs[disc_scan_index].path, otherwise game.disc), back cover.  Empty and
// duplicate paths are skipped, so the viewer only ever shows real images.
std::vector<ScanViewItem> main_scan_items(const GameRecord& game, const std::string& disc_path);

bool load_library(const std::string& path, Library& out, std::string& error);
bool save_library(const std::string& path, const Library& library, std::string& error);
std::string now_iso8601();
std::string slugify_id(const std::string& title);
std::string make_unique_game_id(const Library& library, const std::string& title);

struct LauncherSettings {
    // Extra folders searched for dumps.  The launcher always adds the
    // repository's assets/floppy (and assets/cdrom when it exists) itself.
    std::vector<std::string> dump_dirs;
    std::string last_game;
    std::string last_hdd;
    std::string last_floppy;
    std::string theme = "blue-steel";
    bool cd_only = false;
    float tile_zoom = 1.0f;
    bool scan_on_start = true;
    // Emulator defaults edited by the "Настройки" overlay of the launcher.
    std::string cpu = "233";            // "233" or "333"
    std::uint32_t sched_mhz = 48;       // --sched (4..1024)
    std::uint32_t memory_mb = 64;       // --memory (8..512, power of two)
    std::string hud_key = "Ctrl+F1";    // canonical HUD hotkey, e.g. "Ctrl+F1"
    bool audio_enabled = true;          // false -> --no-audio
    bool voodoo_enabled = true;         // false -> --no-voodoo
    unsigned voodoo_threads = 4;        // --voodoo-threads (1..8)
    bool perf_counters = true;          // false -> --no-perf
};
bool load_settings(const std::string& path, LauncherSettings& out);
bool save_settings(const std::string& path, const LauncherSettings& settings);

// ---- dump fingerprints -------------------------------------------------
struct FileFingerprint {
    std::uint64_t size = 0;
    std::string sample_sha256;
};
bool fingerprint_file(const std::string& path, FileFingerprint& out, std::string& error);
std::string dump_fingerprint(const std::vector<FileFingerprint>& files);

struct DumpFileSet {
    DumpRecord record;
    std::string launch_path; // cue sheet for cue dumps, the image otherwise
    std::vector<std::string> payload_paths;
};
// Builds one dump from one physical disc: an ISO, a cue sheet (referenced
// files are resolved and added automatically) or one floppy image.
bool build_dump_from_paths(const std::vector<std::string>& paths, DumpFileSet& out, std::string& error);
// Groups a user's selection (cue+bin, ISOs, floppy images) into dumps.
std::vector<DumpFileSet> build_dumps_from_paths(const std::vector<std::string>& paths, std::string& error);

struct FoundDump {
    std::string fingerprint;
    std::string media;
    std::string format;
    std::string launch_path;
    std::vector<std::string> payload_paths;
    std::uint64_t bytes = 0;
};
struct DumpScanResult {
    std::vector<FoundDump> dumps;
    std::vector<std::string> problems;
    int candidates = 0;
    int files_seen = 0;
};
bool scan_dump_folder(const std::string& folder, DumpScanResult& out, std::string& error,
                      const std::function<void(const std::string&)>& progress = {});

// ---- optional internet metadata ---------------------------------------
std::string url_encode(const std::string& text);
// Looks up the first Wikipedia hit for the title and returns its summary
// extract (language "ru" or "en").  Uses curl when available; this is an
// optional convenience, never a hard dependency of the library.
bool fetch_wikipedia_summary(const std::string& title, const std::string& language,
                             std::string& out_extract, std::string& out_page_title,
                             std::string& out_url, std::string& error);

} // namespace oldbox
