#pragma once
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

} // namespace oldbox
