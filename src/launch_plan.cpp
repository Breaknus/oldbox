#include "launch_plan.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <string>

namespace oldbox {
namespace {
std::string lower_ascii(std::string text) {
    for (char& c : text) c = char(std::tolower(static_cast<unsigned char>(c)));
    return text;
}
bool wants_windows(const GameRecord& game) {
    for (const std::string& os : game.os) {
        const std::string o = lower_ascii(os);
        if (o == "win95" || o == "windows" || o == "win98" || o == "win") return true;
    }
    return false;
}
bool wants_dos(const GameRecord& game) {
    for (const std::string& os : game.os)
        if (lower_ascii(os) == "dos") return true;
    return false;
}
void add_arg(LaunchPlan& plan, const std::string& a) { plan.args.push_back(a); }
void add_pair(LaunchPlan& plan, const std::string& flag, const std::string& value) {
    plan.args.push_back(flag);
    plan.args.push_back(value);
}
bool exists_file(const std::string& path) {
    if (path.empty()) return false;
    std::error_code ec;
    return std::filesystem::exists(path, ec);
}
} // namespace

std::string quote_argument(const std::string& argument) {
    if (!argument.empty()) {
        bool needs_quotes = false;
        for (char c : argument)
            if (c == ' ' || c == '\t' || c == '"' || c == '&' || c == '(' || c == ')') needs_quotes = true;
        if (!needs_quotes) return argument;
    }
    std::string out = "\"";
    for (char c : argument) {
        if (c == '"') out += "\\\"";
        else out.push_back(c);
    }
    out.push_back('"');
    return out;
}

std::string format_command_line(const std::string& executable, const std::vector<std::string>& args) {
    std::string out = quote_argument(executable);
    for (const std::string& a : args) {
        out.push_back(' ');
        out += quote_argument(a);
    }
    return out;
}

Compatibility evaluate_hdd_for_game(const GameRecord& game, const DiskAsset* hdd, bool boot_floppy_selected) {
    Compatibility result;
    if (!hdd) {
        if (game.requires_hdd) {
            result.verdict = TargetVerdict::Error;
            result.summary = "Нужен HDD";
        } else if (wants_windows(game)) {
            result.verdict = TargetVerdict::Warning;
            result.summary = "Нет Windows";
        } else {
            result.verdict = TargetVerdict::Ok;
            result.summary = "Не требуется";
        }
        return result;
    }
    if (!hdd->recognized) {
        result.verdict = TargetVerdict::Warning;
        result.summary = "ФС не распознана";
        return result;
    }
    const bool has_windows = hdd->has_windows;
    const bool has_dos = hdd->has_dos || hdd->has_freedos || hdd->has_windows;
    if (game.install_mb > 0 && hdd->free_mb < static_cast<std::uint64_t>(game.install_mb)) {
        result.verdict = TargetVerdict::Error;
        result.summary = "Мало места: нужно " + std::to_string(game.install_mb) + " МБ, свободно " +
                         std::to_string(hdd->free_mb) + " МБ";
        return result;
    }
    if (wants_windows(game) && !has_windows) {
        result.verdict = TargetVerdict::Error;
        result.summary = "Нет Windows (на диске: " + (hdd->os.empty() ? std::string("?") : hdd->os) + ")";
        return result;
    }
    if (wants_dos(game) && !has_dos) {
        if (boot_floppy_selected) {
            result.verdict = TargetVerdict::Ok;
            result.summary = "DOS с загрузочной дискеты";
        } else {
            result.verdict = TargetVerdict::Warning;
            result.summary = "Нет DOS (на диске: " + (hdd->os.empty() ? std::string("?") : hdd->os) + ")";
        }
        return result;
    }
    if (game.install_mb > 0) {
        result.verdict = TargetVerdict::Ok;
        result.summary = "Готов к установке (" + std::to_string(hdd->free_mb) + " МБ свободно)";
        return result;
    }
    result.verdict = TargetVerdict::Ok;
    result.summary = hdd->os.empty() ? "Готов" : hdd->os;
    return result;
}

LaunchPlan make_launch_plan(const LaunchContext& context) {
    LaunchPlan plan;
    if (!context.game) {
        plan.errors.push_back("Игра не выбрана");
        plan.command_line = format_command_line(context.executable, plan.args);
        return plan;
    }
    const GameRecord& game = *context.game;
    if (!context.bios_path.empty() && exists_file(context.bios_path)) add_pair(plan, "--bios", context.bios_path);
    if (!context.vga_bios_path.empty() && exists_file(context.vga_bios_path))
        add_pair(plan, "--vga-bios", context.vga_bios_path);
    if (!context.cmos_image_path.empty() && exists_file(context.cmos_image_path))
        add_pair(plan, "--cmos-image", context.cmos_image_path);
    if (!context.cpu.empty()) add_pair(plan, "--cpu", context.cpu);
    if (context.sched_mhz) add_pair(plan, "--sched", std::to_string(context.sched_mhz));
    if (context.memory_mb) add_pair(plan, "--memory", std::to_string(context.memory_mb));
    if (!context.hud_key.empty()) add_pair(plan, "--hud-key", context.hud_key);
    if (!context.audio_enabled) add_arg(plan, "--no-audio");
    if (!context.voodoo_enabled) add_arg(plan, "--no-voodoo");
    if (context.voodoo_enabled && context.voodoo_threads)
        add_pair(plan, "--voodoo-threads", std::to_string(context.voodoo_threads));
    if (!context.perf_enabled) add_arg(plan, "--no-perf");
    if (context.hdd) add_pair(plan, "--hdd", context.hdd->path);

    int primary = context.primary_dump;
    if (primary < 0 || primary >= static_cast<int>(game.dumps.size()) || primary >= static_cast<int>(context.found.size()) ||
        !context.found[std::size_t(primary)]) {
        primary = -1;
        for (int i = 0; i < static_cast<int>(game.dumps.size()) && i < static_cast<int>(context.found.size()); ++i) {
            if (context.found[std::size_t(i)]) { primary = i; break; }
        }
    }
    const FoundDump* primary_found = primary >= 0 ? context.found[std::size_t(primary)] : nullptr;
    const DumpRecord* primary_record = primary >= 0 ? &game.dumps[std::size_t(primary)] : nullptr;
    bool attached_media = false;
    bool boot_floppy_used = false;

    if (primary_found && primary_record) {
        const bool is_cd = primary_record->media == "cd";
        if (is_cd) {
            add_pair(plan, "--cdrom", primary_found->launch_path);
            if (context.boot_floppy) {
                add_pair(plan, "--floppy", context.boot_floppy->path);
                boot_floppy_used = true;
            }
            attached_media = true;
        } else {
            int secondary = context.secondary_dump;
            const FoundDump* secondary_found = nullptr;
            if (secondary >= 0 && secondary < static_cast<int>(game.dumps.size()) &&
                secondary < static_cast<int>(context.found.size()) && secondary != primary &&
                game.dumps[std::size_t(secondary)].media == "floppy")
                secondary_found = context.found[std::size_t(secondary)];
            if (context.boot_floppy) {
                add_pair(plan, "--floppy", context.boot_floppy->path);
                add_pair(plan, "--floppy-b", primary_found->launch_path);
                boot_floppy_used = true;
            } else {
                add_pair(plan, "--floppy", primary_found->launch_path);
                if (secondary_found) add_pair(plan, "--floppy-b", secondary_found->launch_path);
            }
            attached_media = true;
        }
    } else {
        plan.errors.push_back("Дамп игры не найден: укажите папку с образами или импортируйте игру с дампом");
        // A boot floppy / HDD can still be useful for the user, so keep them.
        if (context.boot_floppy) {
            add_pair(plan, "--floppy", context.boot_floppy->path);
            boot_floppy_used = true;
        }
    }

    if (game.sb_irq != 0) add_pair(plan, "--sb-irq", std::to_string(game.sb_irq));
    for (const std::string& extra : game.extra_args) add_arg(plan, extra);

    // Compatibility hints, mirroring the badges shown in the game page.
    const bool hdd_has_windows = context.hdd && context.hdd->has_windows;
    const bool hdd_has_dos = context.hdd && (context.hdd->has_dos || context.hdd->has_freedos || context.hdd->has_windows);
    if (game.requires_hdd && !context.hdd)
        plan.errors.push_back("Игре нужен жёсткий диск: выберите HDD для установки/запуска");
    if (context.hdd) {
        if (game.install_mb > 0 && context.hdd->free_mb < static_cast<std::uint64_t>(game.install_mb))
            plan.warnings.push_back("На выбранном HDD недостаточно места: нужно " +
                                    std::to_string(game.install_mb) + " МБ, свободно " +
                                    std::to_string(context.hdd->free_mb) + " МБ");
        if (wants_windows(game) && !hdd_has_windows)
            plan.warnings.push_back("Игре нужна Windows, а на выбранном HDD её нет (" +
                                    (context.hdd->os.empty() ? std::string("ФС не распознана") : context.hdd->os) + ")");
        if (wants_dos(game) && !hdd_has_dos && boot_floppy_used)
            plan.warnings.push_back("На HDD нет DOS; загрузка пойдёт с дискеты, установка — на HDD");
        if (!context.hdd->recognized) plan.warnings.push_back("Файловая система HDD не распознана");
    } else if (wants_windows(game)) {
        plan.warnings.push_back("Нужна Windows: выберите HDD с установленной Windows");
    }
    const bool primary_bootable = primary_record && primary_record->bootable;
    if (wants_dos(game) && !hdd_has_dos && !boot_floppy_used && !primary_bootable)
        plan.warnings.push_back("Нет DOS: выберите HDD с DOS/Windows или загрузочную дискету");

    // Multi-disc sets: tell the user that other discs can be inserted with the
    // emulator console (HUD -> Console tab: cdrom insert / floppy insert).
    if (primary_record) {
        int other_cds = 0;
        for (int i = 0; i < static_cast<int>(game.dumps.size()) && i < static_cast<int>(context.found.size()); ++i) {
            if (i != primary && context.found[std::size_t(i)] && game.dumps[std::size_t(i)].media == "cd") ++other_cds;
        }
        if (other_cds > 0) plan.warnings.push_back("В наборе есть другие CD: сменить диск можно в консоли HUD (cdrom insert)");
        int other_floppies = 0;
        for (int i = 0; i < static_cast<int>(game.dumps.size()) && i < static_cast<int>(context.found.size()); ++i) {
            if (i != primary && i != context.secondary_dump && context.found[std::size_t(i)] &&
                game.dumps[std::size_t(i)].media == "floppy")
                ++other_floppies;
        }
        if (other_floppies > 0 && !boot_floppy_used)
            plan.warnings.push_back("В наборе есть другие дискеты: сменить диск можно в консоли HUD (floppy insert)");
    }

    plan.playable = attached_media && plan.errors.empty();
    plan.command_line = format_command_line(context.executable, plan.args);
    return plan;
}

int hdd_size_from_slider(float t) {
    if (t < 0.0f) t = 0.0f;
    if (t > 1.0f) t = 1.0f;
    const long step = std::lround(static_cast<double>(t) * kHddSliderSteps);
    return kHddSliderMinMb + static_cast<int>(step) * kHddSliderStepMb;
}

float hdd_slider_from_size(int size_mb) {
    if (size_mb < kHddSliderMinMb) size_mb = kHddSliderMinMb;
    if (size_mb > kHddSliderMaxMb) size_mb = kHddSliderMaxMb;
    return static_cast<float>(size_mb - kHddSliderMinMb) /
           static_cast<float>(kHddSliderMaxMb - kHddSliderMinMb);
}

std::string hdd_default_name(int size_mb) {
    return "oldbox-hdd-" + std::to_string(size_mb) + "mb.img";
}

std::string sanitize_hdd_file_name(const std::string& name) {
    // Keep only the final path component; do this by hand for both separator
    // kinds so the result does not depend on the host path syntax.
    std::string base = name;
    const std::size_t slash = base.find_last_of("/\\");
    if (slash != std::string::npos) base = base.substr(slash + 1);
    std::string clean;
    for (const char c : base) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (std::isalnum(u) || c == '.' || c == '_' || c == '-') clean.push_back(c);
    }
    // Trailing dots are not allowed in Windows file names; cut them like
    // Explorer does when a name is typed without an extension.
    std::size_t end = clean.size();
    while (end > 0 && clean[end - 1] == '.') --end;
    clean.resize(end);
    if (clean.empty()) return {};
    const std::size_t dot = clean.rfind('.');
    std::string ext = dot == std::string::npos ? std::string() : clean.substr(dot);
    for (char& c : ext) c = char(std::tolower(static_cast<unsigned char>(c)));
    if (ext == ".img" || ext == ".raw") {
        if (dot != std::string::npos && ext != clean.substr(dot)) clean = clean.substr(0, dot) + ext;
    } else {
        // A wrong extension is replaced rather than suffixed, like Explorer
        // renames a file when the user retypes the extension.
        if (dot != std::string::npos) clean = clean.substr(0, dot);
        clean += ".img";
    }
    return clean;
}

std::string unique_hdd_file_name(const std::string& directory, const std::string& desired_name) {
    const std::filesystem::path dir(directory);
    if (!std::filesystem::exists(dir / desired_name)) return desired_name;
    std::string stem = desired_name;
    std::string ext;
    const std::size_t dot = desired_name.rfind('.');
    if (dot != std::string::npos) {
        stem = desired_name.substr(0, dot);
        ext = desired_name.substr(dot);
    }
    for (int n = 2; n < 1000; ++n) {
        const std::string candidate = stem + "-" + std::to_string(n) + ext;
        if (!std::filesystem::exists(dir / candidate)) return candidate;
    }
    return {};
}

} // namespace oldbox
