#pragma once
#include "common.hpp"
#include "disk_inspect.hpp"
#include "game_library.hpp"

#include <string>
#include <vector>

namespace oldbox {

struct LaunchContext {
    const GameRecord* game = nullptr;
    const DiskAsset* hdd = nullptr;        // may be null
    const DiskAsset* boot_floppy = nullptr; // may be null
    // One entry per game->dumps (nullptr when the dump was not found in the
    // scanned folders).
    std::vector<const FoundDump*> found;
    int primary_dump = -1;   // -1: pick the first found dump
    int secondary_dump = -1; // optional second floppy for drive B:
    std::string executable = "oldbox.exe";
    std::string bios_path;
    std::string vga_bios_path;
    std::string cmos_image_path;
    // Emulator defaults from the launcher's Settings panel.  Empty/zero
    // values leave the corresponding option out (useful for tests and for a
    // legacy launch context).
    std::string cpu;             // "233" or "333"
    u32 sched_mhz = 0;
    u32 memory_mb = 0;
    std::string hud_key;         // canonical, e.g. "Ctrl+F1"
    bool audio_enabled = true;   // false adds --no-audio
    bool voodoo_enabled = true;  // false adds --no-voodoo
    unsigned voodoo_threads = 0; // 0 leaves --voodoo-threads out
    bool perf_enabled = true;    // false adds --no-perf
};

struct LaunchPlan {
    std::vector<std::string> args;
    std::string command_line;
    std::vector<std::string> warnings;
    std::vector<std::string> errors;
    bool playable = false;
};

LaunchPlan make_launch_plan(const LaunchContext& context);
std::string quote_argument(const std::string& argument);
std::string format_command_line(const std::string& executable, const std::vector<std::string>& args);

enum class TargetVerdict { Ok, Warning, Error };
struct Compatibility {
    TargetVerdict verdict = TargetVerdict::Ok;
    std::string summary;
};
Compatibility evaluate_hdd_for_game(const GameRecord& game, const DiskAsset* hdd, bool boot_floppy_selected);

// Slider range of the launcher's "create empty HDD" dialog.  The upper bound
// stays under the classic Award BIOS CHS autodetect barrier (16383 cylinders
// x 16 heads x 63 sectors ~= 8.4 GB), and attach_drive loads the whole image
// into RAM, so anything larger would be pointless.
constexpr int kHddSliderMinMb = 16;
constexpr int kHddSliderMaxMb = 8192;
constexpr int kHddSliderStepMb = 16;
constexpr int kHddSliderSteps = (kHddSliderMaxMb - kHddSliderMinMb) / kHddSliderStepMb;

// Normalised slider position [0, 1] -> size in MB, snapped to kHddSliderStepMb.
int hdd_size_from_slider(float t);
// Size in MB -> normalised slider position [0, 1], clamped to the range.
float hdd_slider_from_size(int size_mb);
// Canonical name for a fresh image: "oldbox-hdd-<size>mb.img", matching the
// tools/make_hdd.py convention.
std::string hdd_default_name(int size_mb);
// Reduces user input to a safe file name: strips directories, keeps
// [A-Za-z0-9._-], trims trailing dots/spaces, forces an .img/.raw extension.
// Returns an empty string when nothing usable is left.
std::string sanitize_hdd_file_name(const std::string& name);
// Returns desired_name, or "stem-2.ext", "stem-3.ext", ... when the file
// already exists in directory.  Empty when no free name is found.
std::string unique_hdd_file_name(const std::string& directory, const std::string& desired_name);

} // namespace oldbox
