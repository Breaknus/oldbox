#pragma once
#include "config.hpp"
#include "bus.hpp"
#include "pci.hpp"
#include "cpu.hpp"
using CpuBackend = oldbox::Cpu;
#include "chipset.hpp"
#include "w83877tf.hpp"
#include "cpu_apic.hpp"
#include "s3_trio64.hpp"
#include "voodoo.hpp"
#include "audio.hpp"
#include "speaker.hpp"
#include "storage.hpp"
#include "lm78.hpp"
#include <memory>
#include <deque>
#include "flash.hpp"

namespace oldbox {

class SdlFrontend;

// A breakpoint matches the full 32-bit EIP: flat ring-0 code (Windows 95's
// VMM at CS=0028) runs at addresses above 0xffff, so masking EIP to 16 bits
// made CS:EIP breakpoints on protected-mode code unreachable.  For 16-bit
// modes the CPU itself keeps EIP below 0x10000, so a full-width comparison
// covers real/V86 breakpoints unchanged.
[[nodiscard]] inline bool breakpoint_matches(const DebugBreakpoint& bp, u16 cs, u32 eip,
                                             double emulated_seconds) {
    return bp.cs == cs && (!bp.has_ip || bp.ip == eip) && emulated_seconds >= bp.after;
}

class Machine {
    friend class StateCodec;
public:
    explicit Machine(SystemConfig cfg);
    ~Machine();

    Machine(const Machine&) = delete;
    Machine& operator=(const Machine&) = delete;

    void reset();
    // Hard reset (PIIX4 CF9h with SRST=1, PCI reset): the CPU restarts and
    // the chipset returns to its power-on mapping, but the DRAM contents and
    // the battery-backed CMOS are preserved.  Award's Save & Exit uses this
    // path and jumps back into the decompressed POST code that is still in
    // RAM, so clearing DRAM here would send it into erased memory.
    void hard_reset();
    // Re-applies the Award primary-master CMOS block from the attached HDD
    // when a loaded NVRAM image has an empty geometry (old image or a
    // pre-fix "None" saved by Setup).  Non-empty user geometry is kept.
    void ensure_primary_master_cmos();
    // INIT: the CPU restarts at F000:FFF0 while RAM, CMOS and the chipset
    // (PAM, PCI, memory controller) keep their state.  This is what the 8042
    // reset pulse (RCIN#) and port 92h FAST_INIT request; Award's Save &
    // Exit path ends in an 8042 FEh command and waits for exactly this.
    void init();
    void run_slice(double seconds);
    void run_instructions(u64 count);
    void run_frame();
    // Live scheduler clock change (MHz, 1..1024).  The CPU starts executing
    // more or fewer instructions per host frame while the device timers keep
    // the same emulated-time pace; emulated_seconds() stays continuous.
    void set_sched_mhz(u32 mhz);

    // Core machine snapshot (CPU, RAM, chipset, storage controller, video).
    // The audio device is re-initialised on load; see docs/state.md.
    void save_state(const std::string& path) const;
    void load_state(const std::string& path);

    [[nodiscard]] SystemConfig& config() { return cfg_; }
    [[nodiscard]] CpuBackend& cpu() { return cpu_; }
    [[nodiscard]] Bus& bus() { return bus_; }
    [[nodiscard]] PciBus& pci() { return pci_; }
    [[nodiscard]] S3Trio64& s3() { return s3_; }
    [[nodiscard]] Voodoo* voodoo() { return voodoo_.get(); }
    [[nodiscard]] Awe64* audio() { return audio_.get(); }
    // Renders the sound card and the PC speaker into one interleaved stereo
    // buffer.  The beeper is mixed on top of the card's stream, never in
    // place of it.
    void render_audio(std::span<i16> out, u32 host_rate);
    [[nodiscard]] AtaController& ata() { return ata_; }
    [[nodiscard]] FloppyController& floppy() { return floppy_; }
    [[nodiscard]] Flash* flash() { return flash_.get(); }
    [[nodiscard]] Piix4& piix4() { return piix4_; }
    [[nodiscard]] Lm78& lm78() { return lm78_; }
    [[nodiscard]] const Lm78& lm78() const { return lm78_; }

    [[nodiscard]] VideoFrame display_frame() const;
    [[nodiscard]] VideoSource* active_video();
    [[nodiscard]] std::string status_text() const;
    [[nodiscard]] std::string device_list() const;
    [[nodiscard]] bool running() const { return running_; }
    void stop() { running_ = false; }
    void key_event(int sdl_scancode, bool down);
    // Injects a raw PC/AT set-1 scancode (used by the command console, which
    // names keys independently of the SDL frontend).
    void set1_key_event(u8 code, bool down, bool extended = false);
    void type_text(const std::string& text);
    // Scancodes queued by type_text()/--type, in delivery order.  Debug aid.
    [[nodiscard]] const std::deque<u8>& type_codes() const { return type_codes_; }
    [[nodiscard]] u8 cmos(u8 index);
    void set_cmos(u8 index, u8 value);
    void type_next_char();
    // Mouse deltas in the frontend convention (X right, Y down, as SDL
    // reports them).  The PS/2 packet builder converts Y to its positive-up
    // convention internally.
    void mouse_motion(int dx, int dy);
    void mouse_button(int button, bool down);
    [[nodiscard]] bool self_test(std::string& report);
    [[nodiscard]] const std::deque<std::string>& trace_history() const { return trace_history_; }
    [[nodiscard]] const std::deque<std::string>& control_history() const { return control_history_; }
    [[nodiscard]] const std::vector<std::string>& instr_history() const { return instr_history_; }
    // I/O-port, MMIO, DMA and IRQ trace.  The configuration is live: the
    // console changes it while the machine runs, and set_access_trace_config()
    // reattaches the Bus/Dma/Pic observers immediately.
    [[nodiscard]] const AccessTracer& access_trace() const { return access_trace_; }
    void set_access_trace_config(AccessTraceConfig config);
    void reset_access_trace_counters() { access_trace_.reset_counters(); }

    [[nodiscard]] u64 frames() const { return frames_; }
    [[nodiscard]] double emulated_seconds() const;
    [[nodiscard]] u32 cpu_mhz() const { return cpu_mhz_; }
    [[nodiscard]] u32 sched_mhz() const { return sched_mhz_; }
    [[nodiscard]] u64 irq_count() const { return irq_count_; }

private:
    SystemConfig cfg_;
    u32 cpu_mhz_;
    u32 sched_mhz_;
    double time_offset_seconds_ = 0.0;
    u32 ram_mb_;
    std::vector<u8> bios_;
    std::vector<u8> vga_bios_;
    std::unique_ptr<Flash> flash_;

    Bus bus_;
    AccessTracer access_trace_;
    PciBus pci_;
    CpuBackend cpu_;
    I440BX northbridge_;
    // One AGP bridge per machine: a function-local static here used to bind
    // every Machine in the process to the first machine's bus, which broke
    // multi-machine tests and save-state round trips.
    AgpBridge agp_;
    Piix4 piix4_;
    S3Trio64 s3_;
    std::unique_ptr<Voodoo> voodoo_;
    std::unique_ptr<S3Trio64::Window> legacy_vga_;
    std::unique_ptr<SmramWindow> smram_window_;
    std::unique_ptr<PamWindow> pam_window_;
    std::unique_ptr<LocalApic> apic_;
    std::unique_ptr<Awe64> audio_;
    PcSpeaker speaker_;
    // The CD-DA line is generated by the drive and fed into the sound card's
    // CD mixer input, matching the 4-pin analog cable of a real CD-ROM.
    std::vector<i16> cd_audio_buffer_;
    AtaController ata_;
    FloppyController floppy_;
    W83877TF superio_;
    UsbController usb_;
    Lm78 lm78_;
    std::unique_ptr<SmbusPci> smbus_pci_;

    bool running_ = true;
    void configure_primary_master_cmos(bool force);
    // Queued text for type_text(): delivered one character at a time from
    // run_slice() so the guest sees individual make/break pairs.
    std::deque<u8> type_codes_;
    u64 next_type_cycle_ = 0;
    u64 frames_ = 0;
    u64 irq_count_ = 0;
    u64 last_frame_cycles_ = 0;
    u64 start_cycles_ = 0;
    u64 total_instructions_ = 0;
    u32 port80_last_ = 0;
    bool post_log_ = false;
    std::string post_text_;
    std::deque<std::string> trace_history_;
    std::deque<std::string> control_history_;
    std::deque<std::string> int_history_;
public:
    [[nodiscard]] const std::deque<std::string>& int_history() const { return int_history_; }
private:
    std::vector<std::string> instr_history_;

    void load_firmware();
    void attach_storage();
    void map_bios();
    void map_devices();
    void setup_pci();
    void run_bios_post();
    // Runs the CPU until the scheduler cycle counter reaches `target`, ticking
    // the devices every 512 cycles.  Shared by run_frame()/run_slice() so the
    // performance counters see identical code on both paths.
    void run_to(u64 target_cycles);
    void apply_sched_mhz(u32 mhz);
    // One device tick batch: PIIX4 sub-blocks, video, storage, APIC and audio,
    // each wrapped in its own profiler scope.
    void tick_devices(u64 cycles);
    void update_irqs();
    // Installs/removes the per-instruction CPU trace hook (used by --trace,
    // breakpoints and OLDBOX_WATCH) and (re)attaches the Bus access observer.
    void refresh_cpu_trace_hook();
    void install_cpu_trace_hook();
    void apply_access_trace_config();
    bool cpu_trace_hook_installed_ = false;
    void debug_report(const char* reason, const CpuState& s);
    void debug_dump_phys();
    [[nodiscard]] std::string debug_stack_dword(u32 linear);
    bool instr_armed_ = false;   // --instr-at: the log trigger has fired
    [[nodiscard]] u64 cycles_per_frame() const;
    [[nodiscard]] u64 cycles_per_second() const;
};

} // namespace oldbox
