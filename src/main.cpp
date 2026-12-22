#include "cmos_image.hpp"
#include "config.hpp"
#include "console.hpp"
#include "machine.hpp"
#include "perf.hpp"
#ifdef OLDBOX_WITH_SDL
#include "sdl_frontend.hpp"
#include "launcher.hpp"
#endif
#include <cstdio>
#include <cstring>
#include <fstream>
#include <cmath>
#include <optional>

#if defined(__APPLE__) && defined(OLDBOX_WITH_SDL)
#include <CoreFoundation/CoreFoundation.h>
#include <SDL3/SDL.h>
#include <cstdlib>
#include <filesystem>
#include <unistd.h>
#endif

using namespace oldbox;

namespace {
#if defined(__APPLE__) && defined(OLDBOX_WITH_SDL)
bool is_macos_app_bundle() {
    const auto bundle = CFBundleGetMainBundle();
    const auto identifier = bundle ? CFBundleGetIdentifier(bundle) : nullptr;
    return identifier && CFEqual(identifier, CFSTR("org.ogamespec.oldbox.local"));
}

void configure_macos_app(SystemConfig& defaults, bool gui_launch) {
    namespace fs = std::filesystem;
    const char* home = std::getenv("HOME");
    if (!home || !fs::path(home).is_absolute())
        throw Error("Cannot locate your home folder to save OldBox settings.");
    const fs::path data = fs::path(home) / "Library" / "Application Support" / "OldBox";
    fs::create_directories(data);
    defaults.cmos_image_path = (data / "cmos.bin").string();
    if (gui_launch) {
        fs::current_path(data);
        const auto log = data / "oldbox.log";
        auto* file = std::fopen(log.c_str(), "a");
        if (!file) throw Error("Cannot open the OldBox log at " + log.string());
        const bool redirected = dup2(fileno(file), STDERR_FILENO) >= 0;
        std::fclose(file);
        if (!redirected) throw Error("Cannot redirect output to " + log.string());
        defaults.no_console = true;
    }

    const char* base_path = SDL_GetBasePath();
    if (!base_path) throw Error("Cannot locate the OldBox app resources.");
    const fs::path resources(base_path);
    defaults.firmware.bios_path = (resources / "EP-ZXA.bin").string();
    const auto vga = resources / "S3Trio64_1_14-04.bin";
    if (!fs::is_regular_file(vga)) throw Error("The OldBox app is missing its S3 option ROM.");
    defaults.firmware.vga_bios_path = vga.string();

    if (gui_launch) {
        const auto floppy = resources / "boot.img";
        if (fs::is_regular_file(floppy)) defaults.storage.floppy_path = floppy.string();
    }
    const auto wavetable = resources / "1mgm.sf2";
    if (fs::is_regular_file(wavetable)) defaults.audio.wavetable = wavetable.string();
}
#endif

// Saves the battery-backed PIIX4 NVRAM when the emulator exits.  The image
// is loaded only after the initial reset, so Machine::reset() cannot wipe
// settings that came from the previous session.
struct CmosImageSession {
    CmosImageSession(Machine& m, std::string p) : machine(m), path(std::move(p)) {}
    CmosImageSession(const CmosImageSession&) = delete;
    CmosImageSession& operator=(const CmosImageSession&) = delete;
    Machine& machine;
    std::string path;
    ~CmosImageSession() { save_cmos_image(path, machine.piix4().rtc()); }
};
} // namespace

int main(int argc, char** argv) {
#if defined(__APPLE__) && defined(OLDBOX_WITH_SDL)
    const bool macos_app = is_macos_app_bundle();
    const bool gui_launch = macos_app && argc == 1;
#endif
    try {
#ifdef OLDBOX_WITH_SDL
        // Bare CLI starts the library. Finder starts the bundled boot media.
        bool open_library = argc == 1;
#if defined(__APPLE__)
        open_library = open_library && !gui_launch;
#endif
        if (open_library) return run_launcher(argc, argv);
        if (argc == 2 && std::strcmp(argv[1], "--launcher") == 0) return run_launcher(argc, argv);
#endif
        SystemConfig defaults;
#if defined(__APPLE__) && defined(OLDBOX_WITH_SDL)
        if (macos_app) configure_macos_app(defaults, gui_launch);
#endif
        CommandLine cli = parse_command_line(argc, argv, std::move(defaults));
        log_set_level(cli.config.trace ? LogLevel::debug : LogLevel::info);
        if (cli.config.no_perf) perf().set_enabled(false);
        Machine machine(cli.config);
        if (cli.list_devices) {
            std::printf("%s\n", machine.device_list().c_str());
            return 0;
        }
        if (cli.selftest) {
            std::string report;
            const bool ok = machine.self_test(report);
            std::printf("%s\n", report.c_str());
            return ok ? 0 : 1;
        }
        machine.reset();
        if (machine.audio() && !cli.config.dump_opl_regs.empty())
            machine.audio()->opl3().enable_trace();
        if (!cli.config.cmos_path.empty()) {
            std::ifstream in(cli.config.cmos_path, std::ios::binary);
            if (!in) throw Error("cannot open CMOS file: " + cli.config.cmos_path);
            for (int i = 0; i < 128; ++i) {
                char b = 0;
                in.read(&b, 1);
                if (!in) break;
                machine.set_cmos(u8(i), u8(b));
            }
        } else if (cli.config.cmos_image_enabled && !cli.config.cmos_image_path.empty()) {
            load_cmos_image(cli.config.cmos_image_path, machine.piix4().rtc());
        }
        [[maybe_unused]] std::optional<CmosImageSession> cmos_session;
        if (cli.config.cmos_image_enabled && !cli.config.cmos_image_path.empty())
            cmos_session.emplace(machine, cli.config.cmos_image_path);
        if (!cli.config.load_state_path.empty()) {
            machine.load_state(cli.config.load_state_path);
            std::fprintf(stderr, "oldbox: loaded state %s at %.3f s\n",
                         cli.config.load_state_path.c_str(), machine.emulated_seconds());
        }
        // An old NVRAM image (or a pre-fix Save & Exit) may contain an empty
        // primary-master entry: repair it from the attached drive so C:
        // does not disappear just because the image predates the fix.
        machine.ensure_primary_master_cmos();
        if (cli.config.demo == "voodoo") {
            auto* v = machine.voodoo();
            if (!v) { std::fprintf(stderr, "oldbox: Voodoo is disabled\n"); return 1; }
            auto f12 = [](float x) { return u32(i32(std::lround(x * 4096.0f))) & 0xffffffu; };
            auto f16 = [](float x) { return u32(i32(std::lround(x * 16.0f))) & 0xffffu; };
            v->write_reg(0x210, 0); // VGA passthrough off
            v->write_reg(0x214, 0); // video controller running
            v->write_reg(0x118, (0u << 16) | 640u);
            v->write_reg(0x11c, (0u << 16) | 480u);
            v->write_reg(0x110, 0x00004200u);
            auto triangle = [&](float ax, float ay, float bx, float by, float cx, float cy, u32 rgb) {
                v->write_reg(0x020, f12(float((rgb >> 16) & 0xff)));
                v->write_reg(0x024, f12(float((rgb >> 8) & 0xff)));
                v->write_reg(0x028, f12(float(rgb & 0xff)));
                v->write_reg(0x030, f12(255.0f));
                for (u32 r : {0x040u,0x044u,0x048u,0x050u,0x060u,0x064u,0x068u,0x070u}) v->write_reg(r, 0);
                v->write_reg(0x02c, 0); v->write_reg(0x04c, 0); v->write_reg(0x06c, 0);
                v->write_reg(0x008, f16(ax)); v->write_reg(0x00c, f16(ay));
                v->write_reg(0x010, f16(bx)); v->write_reg(0x014, f16(by));
                v->write_reg(0x018, f16(cx)); v->write_reg(0x01c, f16(cy));
                v->write_reg(0x080, 0);
            };
            triangle(-10, -10, 650, -10, -10, 490, 0x102040);
            triangle(320, 50, 590, 430, 50, 430, 0xcc2222);
            triangle(80, 100, 260, 100, 170, 300, 0x22cc44);
            v->write_reg(0x128, 0); // swap
            const VideoFrame f = v->frame();
            if (!f.valid()) { std::fprintf(stderr, "oldbox: Voodoo produced no frame\n"); return 1; }
            const std::string path = cli.config.screenshot_path.empty() ? "voodoo-demo.ppm" : cli.config.screenshot_path;
            std::ofstream out(path, std::ios::binary);
            out << "P6\n" << f.width << " " << f.height << "\n255\n";
            for (int y = 0; y < f.height; ++y)
                for (int x = 0; x < f.width; ++x) {
                    const u32 p = f.pixels[y * f.stride + x];
                    const char rgb[3] = {char((p >> 16) & 0xff), char((p >> 8) & 0xff), char(p & 0xff)};
                    out.write(rgb, 3);
                }
            std::printf("Voodoo demo written to %s (%dx%d)\n", path.c_str(), f.width, f.height);
            return 0;
        }
#ifdef OLDBOX_WITH_SDL
        if (!cli.config.headless) {
            const int result = run_sdl_frontend(machine);
#if defined(__APPLE__) && defined(OLDBOX_WITH_SDL)
            if (gui_launch && result != 0)
                SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "OldBox could not open a window",
                    "See oldbox.log in Library/Application Support/OldBox in your home folder.", nullptr);
#endif
            return result;
        }
#endif
        if (cli.config.run_seconds <= 0) cli.config.run_seconds = 5.0;
        // One profiler frame per headless emulation slice: --perf then reports
        // the guest/host ratio as well as the per-node times.
        auto run_slice = [&](double seconds) {
            if (!cli.config.perf) {
                machine.run_slice(seconds);
                return;
            }
            const u64 cycles = machine.cpu().state().cycles;
            const u64 instr = machine.cpu().instruction_count();
            perf().begin_frame();
            machine.run_slice(seconds);
            const u64 cycles_after = machine.cpu().state().cycles;
            const u64 instr_after = machine.cpu().instruction_count();
            perf().end_frame(cycles_after >= cycles ? cycles_after - cycles : 0,
                             instr_after >= instr ? instr_after - instr : 0);
        };
        // Timeline-driven input injection so the options compose: the Award
        // checksum prompt needs F1 at ~23 s, a DOS prompt needs typing later.
        struct InputEvent { double at; int kind; std::string combo; };
        std::vector<InputEvent> events;
        if (cli.config.press_f1) events.push_back({23.0, 0});
        if (cli.config.type_text.size()) events.push_back({cli.config.type_delay, 3});
        for (const auto& [at, combo] : cli.config.scripted_keys)
            events.push_back({at, 4, combo});
        if (cli.config.press_del) {
            for (int i = 0; i < 10; ++i) events.push_back({3.0 + double(i), 1});
        }
        if (cli.config.press_enter) {
            for (int i = 0; i < cli.config.enter_presses; ++i)
                events.push_back({2.0 * double(i + 1), 2});
        }
        if (cli.config.enter_every > 0.0) {
            double at = cli.config.enter_start > 0.0 ? cli.config.enter_start
                                                     : cli.config.type_delay + 8.0;
            while (at < cli.config.run_seconds) {
                events.push_back({at, 2});
                at += cli.config.enter_every;
            }
        }
        std::sort(events.begin(), events.end(),
                  [](const InputEvent& a, const InputEvent& b) { return a.at < b.at; });
        double now = 0.0;
        for (const auto& ev : events) {
            if (!machine.running()) break;
            if (ev.at >= cli.config.run_seconds) break;
            if (ev.at > now) { run_slice(ev.at - now); now = ev.at; }
            if (!machine.running()) break;
            switch (ev.kind) {
            case 0: // F1 (checksum / boot error prompt)
                machine.key_event(58, true); run_slice(0.1); machine.key_event(58, false);
                now += 0.1;
                break;
            case 1: // Del (Award Setup hotkey)
                machine.key_event(76, true); run_slice(0.1); machine.key_event(76, false);
                now += 0.1;
                break;
            case 2: // Enter
                machine.key_event(40, true); run_slice(0.1); machine.key_event(40, false);
                now += 0.1;
                break;
            case 3: // type text at the DOS prompt
                machine.type_text(cli.config.type_text);
                break;
            case 4: // press a key combo (console `key` syntax)
                press_key_combo(machine, ev.combo, cli.config.key_hold);
                // The press itself advanced emulated time by the hold.
                run_slice(0.1);
                now += 0.1 + cli.config.key_hold;
                break;
            default: break;
            }
        }
        if (machine.running() && cli.config.run_seconds > now) run_slice(cli.config.run_seconds - now);
        if (!cli.config.save_state_path.empty()) {
            machine.floppy().flush();
            machine.ata().flush_all();
            // --save-when-idle: wait for the guest to reach a halt-idle with
            // IF set before snapshotting.  A checkpoint taken at an arbitrary
            // instruction boundary can land inside a BIOS call or a CLI
            // critical section - a state an out-of-order core cannot resume
            // from (see docs/cpu-z86.md, checkpoint handoff).
            if (cli.config.save_when_idle) {
                const double idle_budget = 10.0;
                for (double waited = 0.0; waited < idle_budget && machine.running(); waited += 0.05) {
                    machine.run_slice(0.05);
                    const auto& st = machine.cpu().state();
                    if (st.halted && !st.shutdown && (st.eflags & 0x200u)) break;
                }
            }
            machine.save_state(cli.config.save_state_path);
            std::fprintf(stderr, "oldbox: saved state %s at %.3f s\n",
                         cli.config.save_state_path.c_str(), machine.emulated_seconds());
        }
        if (!cli.config.trace_file.empty() && !machine.trace_history().empty()) {
            std::ofstream out(cli.config.trace_file, std::ios::binary);
            for (const auto& line : machine.trace_history()) out << line << "\n";
            std::fprintf(stderr, "oldbox: wrote %s (%zu trace lines)\n",
                         cli.config.trace_file.c_str(), machine.trace_history().size());
        }
        if (cli.config.dump_phys && !cli.config.dump_phys_path.empty()) {
            const u32 lo = cli.config.dump_phys->first, hi = cli.config.dump_phys->second;
            if (hi >= lo) {
                std::vector<u8> buf(std::size_t(hi - lo) + 1);
                for (u32 a = lo; a <= hi; ++a) buf[a - lo] = machine.bus().read8(a);
                write_file(cli.config.dump_phys_path, buf);
                std::fprintf(stderr, "oldbox: dumped physical %08x..%08x to %s\n", lo, hi,
                             cli.config.dump_phys_path.c_str());
            }
        }
        if (cli.config.dump_control) {
            const auto& h = machine.int_history();
            const std::size_t n = std::min<std::size_t>(h.size(), 120);
            std::fprintf(stderr, "last %zu INTs:\n", n);
            for (std::size_t i = h.size() - n; i < h.size(); ++i)
                std::fprintf(stderr, "  %s\n", h[i].c_str());
        }
        if (cli.config.dump_cmos) {
            std::printf("--- CMOS ---\n");
            for (int i = 0; i < 128; i += 16) {
                std::printf("%02x:", i);
                for (int j = 0; j < 16; ++j) std::printf(" %02x", machine.cmos(u8(i + j)));
                std::printf("\n");
            }
            u32 sum16 = 0, sum8 = 0;
            for (int i = 0x10; i <= 0x2d; ++i) { sum16 += machine.cmos(u8(i)); sum8 = (sum8 + machine.cmos(u8(i))) & 0xff; }
            std::printf("sum 0x10-0x2d: 16-bit=%04x 8-bit=%02x\n", sum16, sum8);
            std::printf("stored 0x2e/0x2f: %02x %02x\n", machine.cmos(0x2e), machine.cmos(0x2f));
        }
        if (cli.config.dump_pcs) {
            const auto ring = machine.cpu().recent_pcs();
            const u32 pos = machine.cpu().recent_pc_pos();
            std::fprintf(stderr, "--- recent PCs ---\n");
            for (u32 i = 0; i < 64; ++i) {
                const u32 v = ring[(pos + i) & 63u];
                if (v) std::fprintf(stderr, "%04x:%04x\n", v >> 16, v & 0xffff);
            }
        }
        if (cli.config.trace) {
            const auto& h = machine.trace_history();
            const std::size_t n = h.size() < 100 ? h.size() : 100;
            std::fprintf(stderr, "--- trace tail (%zu) ---\n", n);
            for (std::size_t i = h.size() - n; i < h.size(); ++i) std::fprintf(stderr, "%s\n", h[i].c_str());
            const auto& c = machine.control_history();
            std::fprintf(stderr, "--- control history (%zu) ---\n", c.size());
            for (const auto& line : c) std::fprintf(stderr, "%s\n", line.c_str());
        }
        if (cli.config.dump_control) {
            const auto& c = machine.control_history();
            std::fprintf(stderr, "--- control history (%zu) ---\n", c.size());
            for (const auto& line : c) std::fprintf(stderr, "%s\n", line.c_str());
        }
        if (!cli.config.instr_log_path.empty()) {
            std::ofstream out(cli.config.instr_log_path, std::ios::binary);
            for (const auto& line : machine.instr_history()) out << line << "\n";
            std::fprintf(stderr, "oldbox: wrote %s (%zu instructions)\n",
                         cli.config.instr_log_path.c_str(), machine.instr_history().size());
        }
        if (!cli.config.screenshot_path.empty()) {
            const VideoFrame f = machine.display_frame();
            if (f.valid()) {
                std::ofstream out(cli.config.screenshot_path, std::ios::binary);
                out << "P6\n" << f.width << " " << f.height << "\n255\n";
                for (int y = 0; y < f.height; ++y)
                    for (int x = 0; x < f.width; ++x) {
                        const u32 p = f.pixels[y * f.stride + x];
                        const char rgb[3] = {char((p >> 16) & 0xff), char((p >> 8) & 0xff), char(p & 0xff)};
                        out.write(rgb, 3);
                    }
                std::fprintf(stderr, "oldbox: wrote %s (%dx%d)\n", cli.config.screenshot_path.c_str(), f.width, f.height);
            }
        }
        if (!cli.config.dump_ram_path.empty()) {
            write_file(cli.config.dump_ram_path, std::span<const u8>(machine.bus().ram_data(), 1024 * 1024));
            std::fprintf(stderr, "oldbox: wrote %s\n", cli.config.dump_ram_path.c_str());
        }
        if (cli.config.dump_text) {
            std::printf("\n--- VGA text buffer ---\n");
            for (int row = 0; row < 25; ++row) {
                std::string line;
                for (int col = 0; col < 80; ++col) {
                    const u8 ch = machine.bus().read8(0xb8000 + u32((row * 80 + col) * 2));
                    line.push_back(ch >= 32 && ch < 127 ? char(ch) : ' ');
                }
                while (!line.empty() && line.back() == ' ') line.pop_back();
                std::printf("%s\n", line.c_str());
            }
        }
        if (!cli.config.dump_opl_regs.empty() && machine.audio()) {
            std::ofstream out(cli.config.dump_opl_regs, std::ios::binary);
            const auto& t = machine.audio()->opl3().trace();
            out << "# oldbox OPL3 register trace\n";
            out << "# total_samples " << machine.audio()->opl3().sample_position() << "\n";
            for (const auto& e : t)
                out << std::dec << e.sample << " 0x" << std::hex << e.reg << " 0x"
                    << unsigned(e.value) << std::dec << '\n';
            std::fprintf(stderr, "oldbox: wrote OPL register trace %s (%zu writes, %llu samples)\n",
                         cli.config.dump_opl_regs.c_str(), t.size(),
                         (unsigned long long)machine.audio()->opl3().sample_position());
        }
        machine.access_trace().flush();
        if (machine.access_trace().records() || machine.access_trace().dropped()) {
            std::fprintf(stderr, "oldbox: access trace: %llu records, %llu dropped\n",
                         (unsigned long long)machine.access_trace().records(),
                         (unsigned long long)machine.access_trace().dropped());
            if (!machine.access_trace().config().path.empty())
                std::fprintf(stderr, "oldbox: access trace written to %s\n",
                             machine.access_trace().config().path.c_str());
        }
        std::printf("%s\n", machine.status_text().c_str());
        if (cli.config.perf) std::printf("\n%s", perf().report().c_str());
        return 0;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "oldbox: %s\n", e.what());
#if defined(__APPLE__) && defined(OLDBOX_WITH_SDL)
        if (gui_launch)
            SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "OldBox could not start", e.what(), nullptr);
#endif
        return 1;
    }
}
