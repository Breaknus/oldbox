#include "bench_frame.hpp"
#include "keymap.hpp"
#include "machine.hpp"
#include "perf.hpp"
#include "state.hpp"
#include "json.hpp"

#include <bit>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <set>

namespace {
using namespace oldbox;
using oldbox::bench::ImageFingerprint;
using json = nlohmann::ordered_json;
using Clock = std::chrono::steady_clock;

struct Event {
    u32 step;
    int scancode;
    bool down;
};

struct Options {
    u32 steps = 0;
    std::vector<Event> events;
    SystemConfig config;
};

void usage() {
    std::puts(
        "Usage: oldbox_bench --steps N --load-state FILE [--event STEP:SCANCODE:down|up]...\n"
        "  STEP is the number of completed 1/60 guest steps (0..N); step N allows\n"
        "  only releases. Supply events in order, with matching presses/releases.\n"
        "  SCANCODE is the decimal SDL physical key number (79=Right, 80=Left).\n"
        "  Machine options: --bios --vga-bios --hdd --cdrom --floppy --floppy-b\n"
        "    --flash --cpu --ram/--memory --sched --s3-memory --voodoo-memory\n"
        "    --voodoo-threads --no-voodoo --no-audio --sb-irq --no-jit --no-perf --log\n"
        "  Runs without SDL, console or persistent CMOS. Use disposable writable\n"
        "  media at the snapshot's original configured path(s). See docs/benchmark.md.");
}

u32 decimal(std::string_view value, std::string_view field) {
    u32 number = 0;
    const auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), number);
    if (value.empty() || ec != std::errc{} || end != value.data() + value.size())
        throw Error("invalid " + std::string(field) + ": " + std::string(value));
    return number;
}

Event parse_event(std::string_view value) {
    const auto first = value.find(':');
    const auto second = first == value.npos ? value.npos : value.find(':', first + 1);
    if (second == value.npos) throw Error("--event expects STEP:SCANCODE:down|up");
    const u32 step = decimal(value.substr(0, first), "event step");
    const u32 code = decimal(value.substr(first + 1, second - first - 1), "event scancode");
    if (code > u32(std::numeric_limits<int>::max()) || !sdl_scancode_to_set1(int(code)).code)
        throw Error("unsupported event scancode: " + std::to_string(code));
    const auto action = value.substr(second + 1);
    if (action != "down" && action != "up") throw Error("event action must be down or up");
    return {step, int(code), action == "down"};
}

Options options(int argc, char** argv) {
    Options out;
    // Accept the normal hardware options through the shared parser. Other
    // OldBox CLI actions (implicit input, breakpoints, output files, etc.) do
    // not have a meaning in this deliberately finite benchmark loop.
    const std::set<std::string_view> valued = {
        "--load-state", "--bios", "--vga-bios", "--flash", "--hdd", "--cdrom", "--floppy", "--floppy-b",
        "--cpu", "--memory", "--ram", "--sched", "--s3-memory", "--voodoo-memory", "--voodoo-threads",
        "--sb-irq", "--log"
    };
    const std::set<std::string_view> flags = {
        "--headless", "--no-sdl-audio", "--no-console", "--no-cmos-image", "--no-voodoo", "--no-audio",
        "--no-jit", "--perf", "--no-perf"
    };
    std::vector<char*> machine_args{argv[0]};
    for (int i = 1; i < argc; ++i) {
        const std::string_view arg = argv[i];
        if (arg == "--steps" || arg == "--event" || valued.contains(arg)) {
            if (i + 1 >= argc || !argv[i + 1][0] || std::string_view(argv[i + 1]).starts_with("--"))
                throw Error("missing value for " + std::string(arg));
            char* value = argv[++i];
            if (arg == "--steps") {
                if (out.steps) throw Error("--steps must be specified once");
                out.steps = decimal(value, "step count");
                if (!out.steps) throw Error("--steps must be positive");
            } else if (arg == "--event") {
                out.events.push_back(parse_event(value));
            } else {
                machine_args.push_back(argv[i - 1]);
                machine_args.push_back(value);
            }
        } else if (flags.contains(arg)) {
            machine_args.push_back(argv[i]);
        } else {
            throw Error("unsupported benchmark option: " + std::string(arg));
        }
    }
    if (!out.steps) throw Error("--steps N is required");
    u32 previous = 0;
    std::set<int> held;
    for (const Event& event : out.events) {
        if (event.step < previous || event.step > out.steps || (event.step == out.steps && event.down))
            throw Error("event steps must be ordered, in range, and releases only at step N");
        previous = event.step;
        if (event.down ? !held.insert(event.scancode).second : held.erase(event.scancode) != 1)
            throw Error("unmatched or repeated key event at step " + std::to_string(event.step));
    }
    if (!held.empty()) throw Error("every key press needs a matching release");
    out.config = parse_command_line(int(machine_args.size()), machine_args.data()).config;
    auto& cfg = out.config;
    if (cfg.load_state_path.empty()) throw Error("--load-state FILE is required");
    for (const auto* path : {&cfg.load_state_path, &cfg.firmware.bios_path, &cfg.firmware.vga_bios_path,
                             &cfg.firmware.flash_path, &cfg.storage.hdd_path, &cfg.storage.cdrom_path,
                             &cfg.storage.floppy_path, &cfg.storage.floppy_b_path}) {
        if (!path->empty() && !std::filesystem::is_regular_file(*path))
            throw Error("input file does not exist or is not a regular file: " + *path);
    }
    cfg.headless = true;
    cfg.no_console = true;
    cfg.no_sdl_audio = true;
    cfg.cmos_image_enabled = false;
    return out;
}

const char* host_arch() {
#if defined(_M_ARM64EC)
    return "arm64ec";
#elif defined(__arm64e__)
    return "arm64e";
#elif defined(_M_ARM64) || defined(__aarch64__)
    return "arm64";
#elif defined(_M_X64) || defined(__x86_64__)
    return "x86_64";
#elif defined(_M_IX86) || defined(__i386__)
    return "x86";
#else
    return "other";
#endif
}

void emit(const json& record) {
    std::cout << record.dump(-1, ' ', false, json::error_handler_t::replace) << '\n';
    if (!std::cout) throw Error("failed to write benchmark output");
}

void emit_config(const Options& opt, Machine& machine) {
    const auto& c = opt.config;
    json events = json::array();
    for (const auto& e : opt.events)
        events.push_back({{"step", e.step}, {"scancode", e.scancode}, {"down", e.down}});
    emit({{"type", "config"}, {"schema", 1}, {"oldbox_version", OLDBOX_VERSION},
          {"state_version", state_version}, {"host_system", OLDBOX_BENCH_SYSTEM},
          {"host_arch", host_arch()}, {"compiler", OLDBOX_BENCH_COMPILER},
          {"build_type", OLDBOX_BENCH_BUILD_TYPE}, {"pointer_bytes", sizeof(void*)},
          {"byte_order", std::endian::native == std::endian::little ? "little" : "other"},
          {"long_double_bytes", sizeof(long double)}, {"long_double_digits", std::numeric_limits<long double>::digits},
          {"cpu_state_bytes", sizeof(CpuState)}, {"fpu_reg_bytes", sizeof(FpuReg)},
          {"launch", "headless"}, {"steps", opt.steps}, {"step_hz", 60}, {"events", events},
          {"snapshot", c.load_state_path}, {"bios", c.firmware.bios_path}, {"vga_bios", c.firmware.vga_bios_path},
          {"flash", c.firmware.flash_path}, {"hdd", c.storage.hdd_path}, {"cdrom", c.storage.cdrom_path},
          {"floppy", c.storage.floppy_path}, {"floppy_b", c.storage.floppy_b_path},
          {"cpu_mhz", machine.cpu_mhz()}, {"sched_mhz", machine.sched_mhz()}, {"configured_sched_mhz", c.sched_mhz},
          {"ram_mb", c.memory.size_mb}, {"s3_memory_mb", c.video.s3_memory_mb},
          {"voodoo_enabled", c.video.voodoo_enabled}, {"voodoo_memory_mb", c.video.voodoo_memory_mb},
          {"voodoo_threads", c.video.voodoo_threads}, {"voodoo_scalar", bool(OLDBOX_BENCH_SCALAR)},
          {"jit_requested", !c.no_jit}, {"perf_enabled", !c.no_perf},
          {"audio_device", c.audio.enabled}, {"audio_irq", c.audio.irq}, {"host_audio", false},
          {"s3_crtc_pacing", std::getenv("OLDBOX_S3_CRTC_PACING") != nullptr}});
}

void validate_media(Machine& machine, const StorageConfig& s) {
    if (machine.ata().hdd_present() != !s.hdd_path.empty())
        throw Error("HDD differs from the configured path; snapshot and launch media must match");
    if (!s.hdd_path.empty() && (!machine.ata().hdd_total_sectors() ||
        machine.ata().hdd_total_sectors() != std::filesystem::file_size(s.hdd_path) / 512))
        throw Error("HDD image size differs from the saved geometry");
    if (machine.ata().cdrom_media_present() != !s.cdrom_path.empty() ||
        (!s.cdrom_path.empty() && machine.ata().cdrom_path() != s.cdrom_path))
        throw Error("CD media differs from the configured path; snapshot and launch media must match");
    if (machine.floppy().present() != !s.floppy_path.empty() ||
        (!s.floppy_path.empty() && machine.floppy().path() != s.floppy_path))
        throw Error("floppy A differs from the configured path; snapshot and launch media must match");
    if (machine.floppy().present_b() != !s.floppy_b_path.empty() ||
        (!s.floppy_b_path.empty() && machine.floppy().path_b() != s.floppy_b_path))
        throw Error("floppy B differs from the configured path; snapshot and launch media must match");
}

struct Counters {
    u64 guest_cycles;
    u64 instructions;
    CpuJitStats jit;
    u64 s3_frames;
    u64 voodoo_frames;
    u64 voodoo_swaps;
    u64 triangles;
    Voodoo::RasterStats raster;
};

Counters counters(Machine& machine) {
    auto* v = machine.voodoo();
    auto& cpu = machine.cpu();
    return {cpu.state().cycles, cpu.instruction_count(), cpu.jit_stats(), machine.s3().frames(),
            v ? v->frames() : 0, v ? v->display_swap_generation() : 0, v ? v->triangles() : 0,
            v ? v->raster_stats() : Voodoo::RasterStats{}};
}

u64 delta(u64 end, u64 start) {
    if (end < start) throw Error("machine counter regressed during the benchmark");
    return end - start;
}

json differences(const Counters& now, const Counters& start) {
    return {{"guest_cycles", delta(now.guest_cycles, start.guest_cycles)},
            {"instructions", delta(now.instructions, start.instructions)},
            {"jit_blocks", delta(now.jit.blocks, start.jit.blocks)},
            {"jit_instructions", delta(now.jit.instructions, start.jit.instructions)},
            {"jit_x87", delta(now.jit.x87, start.jit.x87)},
            {"s3_frames", delta(now.s3_frames, start.s3_frames)},
            {"voodoo_frames", delta(now.voodoo_frames, start.voodoo_frames)},
            {"voodoo_swaps", delta(now.voodoo_swaps, start.voodoo_swaps)},
            {"triangles", delta(now.triangles, start.triangles)},
            {"raster_batches", delta(now.raster.batches, start.raster.batches)},
            {"raster_worker_pixels", delta(now.raster.worker_pixels, start.raster.worker_pixels)},
            {"raster_serial_fallbacks", delta(now.raster.serial_fallbacks, start.raster.serial_fallbacks)}};
}

void check_running(Machine& m, u64 step) {
    if (!m.running() || m.cpu().state().shutdown)
        throw Error("machine stopped or CPU entered shutdown at step " + std::to_string(step));
}

ImageFingerprint image_at(VideoFrame frame, u64 step) {
    if (!frame.valid() || frame.stride < frame.width)
        throw Error("no valid display frame at step " + std::to_string(step));
    return oldbox::bench::fingerprint(frame);
}

void emit_frame(Machine& m, u64 step, const ImageFingerprint& image, bool changed,
                const Counters& now, const Counters& start) {
    json record = {{"type", "frame"}, {"step", step}, {"width", image.width}, {"height", image.height},
                   {"hash", std::format("{:016x}", image.hash)}, {"changed", changed},
                   {"video", m.active_video() == m.voodoo() ? "voodoo" : "s3"}};
    record.update(differences(now, start));
    emit(record);
}

double seconds(Clock::time_point start, Clock::time_point end) {
    return std::chrono::duration<double>(end - start).count();
}

void run(const Options& opt) {
    const auto setup_begin = Clock::now();
    const auto& cfg = opt.config;
    std::fprintf(stderr, "oldbox_bench: mounted HDD, floppy and flash media can be written; use disposable copies.\n");
    perf().set_enabled(!cfg.no_perf);
    auto machine = std::make_unique<Machine>(cfg);
    auto& m = *machine;
    validate_media(m, cfg.storage);
    m.reset();
    m.load_state(cfg.load_state_path);
    validate_media(m, cfg.storage);
    m.ensure_primary_master_cmos();
    check_running(m, 0);

    emit_config(opt, m);
    auto previous_image = image_at(m.display_frame(), 0);
    const Counters start = counters(m);
    Counters previous = start;
    emit_frame(m, 0, previous_image, false, start, start);
    perf().reset();
    const auto begin = Clock::now();
    std::size_t event_index = 0;
    u64 changed_images = 0;
    double execution_seconds = 0, run_frame_seconds = 0, display_seconds = 0, verification_seconds = 0;
    std::array<double, perf_node_count> node_ms{};
    const auto inject = [&](u64 boundary) {
        while (event_index < opt.events.size() && opt.events[event_index].step == boundary) {
            const auto& event = opt.events[event_index++];
            m.key_event(event.scancode, event.down);
        }
    };
    for (u64 step = 1; step <= opt.steps; ++step) {
        const auto active_begin = Clock::now();
        perf().begin_frame();
        inject(step - 1);
        const auto run_begin = Clock::now();
        m.run_frame();
        const auto display_begin = Clock::now();
        const VideoFrame frame = m.display_frame();
        const auto display_end = Clock::now();
        check_running(m, step);
        const Counters now = counters(m);
        const u64 guest_cycles = delta(now.guest_cycles, previous.guest_cycles);
        if (guest_cycles < u64(m.sched_mhz()) * 1'000'000ull / 60)
            throw Error("guest did not complete scheduled cycles at step " + std::to_string(step));
        perf().end_frame(guest_cycles, delta(now.instructions, previous.instructions));
        for (std::size_t i = 0; i < node_ms.size(); ++i)
            node_ms[i] += perf().last_frame().node_ms[i];
        const auto active_end = Clock::now();
        execution_seconds += seconds(active_begin, active_end);
        run_frame_seconds += seconds(run_begin, display_begin);
        display_seconds += seconds(display_begin, display_end);

        const auto image = image_at(frame, step);
        const bool changed = image != previous_image;
        if (changed) ++changed_images;
        emit_frame(m, step, image, changed, now, start);
        previous_image = image;
        previous = now;
        verification_seconds += seconds(active_end, Clock::now());
    }
    // Boundary N is after the final sample. Deliver terminal releases but do
    // not advance guest time or include their dispatch in measured execution.
    inject(opt.steps);
    std::cout.flush();
    if (!std::cout) throw Error("failed to flush benchmark output");
    const auto end = Clock::now();
    const double guest_seconds = double(delta(previous.guest_cycles, start.guest_cycles)) /
                                 (double(m.sched_mhz()) * 1e6);
    json summary = {{"type", "summary"}, {"steps", opt.steps}, {"samples", u64(opt.steps) + 1},
                    {"events_scheduled", opt.events.size()}, {"events_dispatched", event_index},
                    {"changed_images", changed_images}, {"setup_seconds", seconds(setup_begin, begin)},
                    {"execution_seconds", execution_seconds}, {"run_frame_seconds", run_frame_seconds},
                    {"display_seconds", display_seconds}, {"verification_seconds", verification_seconds},
                    {"loop_wall_seconds", seconds(begin, end)}, {"guest_seconds", guest_seconds},
                    {"realtime_ratio", execution_seconds > 0 ? guest_seconds / execution_seconds : 0},
                    {"cpu_ms", cfg.no_perf ? json(nullptr) : json(node_ms[std::size_t(PerfNode::Cpu)])},
                    {"s3_ms", cfg.no_perf ? json(nullptr) : json(node_ms[std::size_t(PerfNode::S3)])},
                    {"voodoo_ms", cfg.no_perf ? json(nullptr) : json(node_ms[std::size_t(PerfNode::Voodoo)])}};
    summary.update(differences(previous, start));
    emit(summary);
    std::cout.flush();
    if (!std::cout) throw Error("failed to flush benchmark summary");
}
} // namespace

int main(int argc, char** argv) try {
    if (argc == 2 && (std::string_view(argv[1]) == "--help" || std::string_view(argv[1]) == "-h")) {
        usage();
        return 0;
    }
    const Options opt = options(argc, argv);
    run(opt);
    return 0;
} catch (const std::exception& e) {
    std::fprintf(stderr, "oldbox_bench: %s\n", e.what());
    return 1;
}
