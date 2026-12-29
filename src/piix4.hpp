#pragma once
#include "pci.hpp"
#include "pic.hpp"
#include "pit.hpp"
#include "rtc.hpp"
#include "dma.hpp"
#include "keyboard.hpp"
#include "smbus.hpp"
#include "usb.hpp"
#include <array>
#include <functional>

namespace oldbox {

struct AudioConfig;

// Intel 82371AB/EB PIIX4 south bridge: PCI-to-ISA/EIO bridge (function 0)
// with the integrated 8259 PICs, 8254 PIT, MC146818 RTC, 82C37 DMAs, 8042
// interface, power-management block and the SMBus host controller.
//
// The model follows the PIIX4 datasheet (specs/piix.md):
//   * function 0 configuration space (4.1) including the PIRQ route
//     registers, NMI/APM/X-Bus controls and the general configuration
//     register (alternate access mode),
//   * the ISA-compatible I/O registers (4.2) and the DMA/PIC/PIT/RTC
//     functional description (8.4-8.9),
//   * the power-management register file (7.2), SMI/SCI generation (11.5),
//     global standby and device idle/trap monitors (11.3), suspend/resume
//     signalling (11.4) and the shadow registers (11.4.4),
//   * the SMBus host/slave controller (7.3/11.5.4).
class Piix4 : public PciDevice, public IoDevice {
    friend class StateCodec;
public:
    // INIT (soft reset) and CPURST/PCIRST (hard reset) are distinct on the
    // PIIX4 (datasheet 4.2.7.4): port 92h bit 0 and the 8042 RCIN# pulse
    // assert INIT only, while RC bit 2 with SRST=1 starts a hard reset.
    // "hard" is false for INIT.
    using ResetFn = std::function<void(bool hard)>;
    using NmiFn = std::function<void()>;
    using SmiFn = std::function<void()>;
    using SciFn = std::function<void(bool level)>;
    using PowerFn = std::function<void()>;
    // A20 gate output: drives the CPU's A20M# input (asserted = A20 masked).
    using A20mFn = std::function<void(bool asserted)>;

    // Power-management system states (datasheet 11.4.1, table 35).
    enum class PowerState : u8 { on = 0, pos = 1, str = 2, soft_off = 3 };

    Piix4(Bus& bus, u32 cpu_mhz, u32 memory_mb, ResetFn reset = {});
    ~Piix4() override;

    void reset();
    // PCIRST# part that Machine::hard_reset() needs without clearing the
    // battery-backed CMOS: the RC register returns to its 00h default, so the
    // next RCPU 0->1 edge is recognised again.
    void reset_control_state();
    void tick(u64 cpu_cycles);
    // Live scheduler-clock change: rescales the PM-timer remainder and
    // propagates the clock to the PIT and the RTC.
    void set_cpu_mhz(u32 mhz);

    [[nodiscard]] Pic& pic() { return pic_; }
    [[nodiscard]] const Pic& pic() const { return pic_; }
    [[nodiscard]] Pit& pit() { return pit_; }
    [[nodiscard]] const Pit& pit() const { return pit_; }
    [[nodiscard]] Rtc& rtc() { return rtc_; }
    [[nodiscard]] Dma& dma() { return dma_; }
    [[nodiscard]] Keyboard& keyboard() { return keyboard_; }
    [[nodiscard]] Smbus& smbus() { return smbus_; }
    [[nodiscard]] const Smbus& smbus() const { return smbus_; }
    void configure_irqs(const AudioConfig& audio);
    [[nodiscard]] bool a20() const { return a20_; }
    [[nodiscard]] bool a20_gate() const { return a20_gate_; }
    [[nodiscard]] u16 pm_base() const { return pm_base_; }
    void set_pm_base(u16 base);
    [[nodiscard]] IoDevice* pm_io_device() { return &pm_io_; }
    [[nodiscard]] std::string status() const;

    // --- external signal inputs -------------------------------------------
    // ISA IRQ line (from the FDC, IDE, audio, keyboard, ...).  PIRQ-routed
    // interrupts mask the corresponding ISA input (datasheet 4.1.10).
    void set_irq(int irq, bool level);
    // PIRQ[A:D]# (0 = A).  `asserted` is the logical request after the active
    // low inversion on the board.
    void set_pirq(int index, bool asserted);
    void set_iochk(bool asserted);
    void set_serr(bool asserted);
    void set_ferr(bool asserted);
    void set_ring(bool asserted);
    void set_lid(bool asserted);
    void set_power_button(bool asserted);
    void set_thermal(bool asserted);
    void set_extsmi(bool asserted);
    void set_smbalert(bool asserted);
    // GPI0..GPI21 pin levels (true = logic high; GPI1 is asserted low).
    void set_gpi(int index, bool level);
    [[nodiscard]] bool gpi(int index) const;
    [[nodiscard]] bool gpo(int index) const;
    // The last four bytes read from the 8042 data port (debug/status).
    [[nodiscard]] std::array<u8, 4> last_scancodes() const { return last_reads_; }
    // Called by Bus for every I/O access (device idle timers and I/O traps).
    void notify_io(u16 port, bool write, u8 value);

    void set_nmi_callback(NmiFn fn) { nmi_ = std::move(fn); }
    void set_smi_callback(SmiFn fn) { smi_ = std::move(fn); }
    void set_a20m_callback(A20mFn fn) { a20m_ = std::move(fn); }
    void set_sci_callback(SciFn fn) { sci_ = std::move(fn); update_sci(); }
    // SMBus interrupt routing selected by SMBHSTCFG[SMB_INTRSEL]: false = SMI#,
    // true = IRQ9 (datasheet 7.1.28).
    void set_smbus_irq9(bool irq9);
    // PCI function-3 configuration registers 44h-7Fh (CNTA/CNTB, GPICTL,
    // DEVRESx, DEVACTx, PMREGMISC are split as documented below).  They live
    // in the SMBus/power-management PCI function but drive the Piix4 PM state,
    // so the function-3 config decode delegates the shared block here.
    u8 pm_config_read8(u8 off);
    void pm_config_write8(u8 off, u8 value);
    // Legacy USB SMI and resume event hooks used by the function-2 UHCI.
    void usb_legacy_smi();
    void usb_resume_event();
    void set_suspend_callback(PowerFn fn) { suspend_ = std::move(fn); }
    void set_resume_callback(PowerFn fn) { resume_ = std::move(fn); }

    // --- observable power-management state --------------------------------
    [[nodiscard]] PowerState power_state() const { return power_state_; }
    [[nodiscard]] int suspend_type() const { return suspend_type_; }
    [[nodiscard]] bool smi_asserted() const { return smi_asserted_; }
    [[nodiscard]] bool sci_asserted() const { return sci_asserted_; }
    [[nodiscard]] bool sus_stat1() const { return !sus_stat1_; }
    [[nodiscard]] bool sus_stat2() const { return !sus_stat2_; }
    [[nodiscard]] bool susa() const { return !susa_; }
    [[nodiscard]] bool susb() const { return !susb_; }
    [[nodiscard]] bool susc() const { return !susc_; }
    [[nodiscard]] bool clock_control_active() const { return clock_control_; }
    [[nodiscard]] bool ignne() const { return ignne_; }
    [[nodiscard]] bool nmi_pending() const { return nmi_status_ && !nmi_disabled_; }
    [[nodiscard]] u16 pm_status() const { return pm_sts_; }
    [[nodiscard]] u16 gp_status() const { return gp_sts_; }
    [[nodiscard]] u32 dev_status() const { return dev_sts_; }
    [[nodiscard]] u16 glb_status() const { return glb_sts_; }
    [[nodiscard]] u32 gpo_register() const { return gpio_out_; }
    [[nodiscard]] u32 gpi_register() const { return gpio_in_; }

    u8 config_read8(u8 off) override;
    u16 config_read16(u8 off) override;
    u32 config_read32(u8 off) override;
    void config_write8(u8 off, u8 value) override;
    void config_write16(u8 off, u16 value) override;
    void config_write32(u8 off, u32 value) override;
    void pci_reset() override { reset(); }

    u8 io_read8(u16 port) override;
    void io_write8(u16 port, u8 value) override;

private:
    // --- configuration-space helpers --------------------------------------
    [[nodiscard]] u8 cfg8(u8 off) const { return cfg_[off]; }
    [[nodiscard]] u16 cfg16(u8 off) const { return u16(cfg_[off]) | (u16(cfg_[off + 1]) << 8); }
    [[nodiscard]] u32 cfg32(u8 off) const {
        return u32(cfg_[off]) | (u32(cfg_[off + 1]) << 8) |
               (u32(cfg_[off + 2]) << 16) | (u32(cfg_[off + 3]) << 24);
    }
    void set_cfg16(u8 off, u16 v) { cfg_[off] = u8(v); cfg_[off + 1] = u8(v >> 8); }
    void set_cfg32(u8 off, u32 v) {
        for (int i = 0; i < 4; ++i) cfg_[off + i] = u8(v >> (8 * i));
    }
    void set_cfg_field(u8 off, u32 mask, u32 value);
    [[nodiscard]] bool alt_access() const { return (cfg32(0xb0) & 0x20u) != 0; }

    // --- PIRQ routing ------------------------------------------------------
    void update_pirq_routing();
    void drive_irq(int irq);
    [[nodiscard]] bool irq_is_pirq_routed(int irq) const;

    // --- NMI ---------------------------------------------------------------
    void update_nmi();

    // --- A20 ---------------------------------------------------------------
    void set_a20gate(bool enabled);
    void update_a20();
    void a20(bool enabled);

    // --- power management --------------------------------------------------
    void pm_tick(u64 cpu_cycles);
    void monitor_tick(u64 ns);
    void update_sci();
    void update_internal_irq9();
    void raise_smi_event();
    void refresh_smi();
    [[nodiscard]] bool smi_status_pending() const;
    [[nodiscard]] bool any_smi_event() const;
    void enter_suspend();
    void leave_suspend();
    void trigger_resume();
    void update_power_signals();
    void set_power_state(PowerState s);

    void reload_global_standby();
    void global_standby_tick(u64 ns);
    void burst_event(int device);
    void idle_timer_expired(int device);
    void device_trap(int device);
    void device_activity(int device);
    [[nodiscard]] u64 idle_period_ns(int device) const;
    void start_idle_timer(int device);
    void service_gpi_events(u64 ns);

    void pm_read_trace(const char* what, u32 off, u32 value) const;

    u8 pm_read(u16 port);
    void pm_write(u16 port, u8 value);
    u8 smbus_config_read(u8 off);
    void smbus_config_write(u8 off, u8 value);
    void map_pm_block();

    // --- register access in I/O space -------------------------------------
    u8 read_port61();
    void write_port61(u8 value);
    u8 read_rtc_port(u16 port);
    void write_rtc_port(u16 port, u8 value);
    u8 read_keyboard_port(u16 port);
    void write_keyboard_port(u16 port, u8 value);

    Bus& bus_;
    u32 cpu_mhz_;
    u32 memory_mb_;
    Pic pic_;
    Pit pit_;
    Rtc rtc_;
    Dma dma_;
    Keyboard keyboard_;
    Smbus smbus_;
    ResetFn reset_;
    NmiFn nmi_;
    A20mFn a20m_;
    SmiFn smi_;
    SciFn sci_;
    PowerFn suspend_;
    PowerFn resume_;

    bool a20_ = true;
    bool a20_gate_ = true;
    u16 pm_base_ = 0;
    u8 port92_ = 0x00; // datasheet reset value
    u8 prev_cf9_ = 0;
    u8 rtc_index_ = 0;
    bool nmi_disabled_ = true; // port 70h bit 7 reset value (1 = disabled)
    u8 pcists_hi_ = 0x02;     // PCISTS[15:8]: DEVT=01, W1C error statuses
    u16 mstat_ = 0;           // MSTAT[15:8] error status / host retry enable

    // NMI status/control (port 61h) and sources.
    u8 nmisc_ = 0;            // bits 3:0 of NMISC (R/W)
    bool serr_sts_ = false;   // bit 7
    bool iochk_sts_ = false;  // bit 6
    bool serr_in_ = false;
    bool iochk_in_ = false;
    bool nmi_status_ = false;
    bool nmi_line_ = false;
    bool ferr_ = false;
    bool ignne_ = false;

    // APM (B2h/B3h).
    u8 apmc_ = 0;
    u8 apms_ = 0;

    // PIRQ routing state.
    std::array<bool, 4> pirq_asserted_{};
    std::array<u8, 4> pirq_target_{};
    u16 pirq_routed_mask_ = 0;
    u16 pirq_irq_levels_ = 0;
    u16 isa_irq_levels_ = 0;
    u16 isa_pin_levels_ = 0;
    u16 internal_irq_levels_ = 0; // SCI / SMBus IRQ9 outputs
    u16 latched_irq_ = 0; // bit0 = IRQ1 latch, bit1 = IRQ12/M latch

    // Power-management register file.
    u16 pm_sts_ = 0;
    u16 pm_en_ = 0;
    u16 pm_cnt_ = 0;
    u32 dev_sts_ = 0;
    u32 pm_tmr_ = 0;
    u64 pm_tmr_rem_ = 0;
    u64 ns_acc_ = 0;
    u64 ns_rem_ = 0;
    u64 ns_total_ = 0;
    u16 gp_sts_ = 0;
    u16 gp_en_ = 0;
    // Function-3 PM configuration bytes 44h-7Fh (index off-40h).
    std::array<u8, 0x40> pm_cfg_{};
    [[nodiscard]] u8 pm_cfg8(u8 off) const { return pm_cfg_[std::size_t(off - 0x40)]; }
    [[nodiscard]] u16 pm_cfg16(u8 off) const {
        return u16(pm_cfg8(off)) | (u16(pm_cfg8(u8(off + 1))) << 8);
    }
    [[nodiscard]] u32 pm_cfg32(u8 off) const {
        return u32(pm_cfg8(off)) | (u32(pm_cfg8(u8(off + 1))) << 8) |
               (u32(pm_cfg8(u8(off + 2))) << 16) | (u32(pm_cfg8(u8(off + 3))) << 24);
    }
    u32 p_cntrl_ = 0;
    u16 glb_sts_ = 0;
    u16 glb_en_ = 0;
    u32 glb_ctl_ = 0;
    u32 dev_ctl_ = 0;
    u64 gstby_ns_ = 0;
    bool smbus_irq9_ = false;
    bool smbus_irq_level_ = false;
    bool smbus_smi_pending_ = false;
    bool sci_level_ = false;
    std::array<u8, 4> last_reads_{};
    u32 gpio_out_ = 0x7fffbfffu; // GPOREG reset value (7.2.16)
    u32 gpio_in_ = 0x003fffffu;  // all GPI pins high (deasserted)

    // Device monitors / clock control.
    std::array<u64, 12> idle_ns_{};
    std::array<bool, 12> idle_running_{};
    std::array<u64, 2> burst_ns_{};
    std::array<bool, 2> burst_running_{};
    bool clock_control_ = false;
    u8 clock_level_ = 0;
    u8 ide_drv_[2] = {0, 0};

    // Suspend/resume state and latched input events.
    PowerState power_state_ = PowerState::on;
    u8 suspend_type_ = 0;
    bool smi_asserted_ = false;
    bool sci_asserted_ = false;
    // SMI generation state machine (datasheet 11.5.1, Figure 31): the logic
    // comes out of reset Armed, any enabled SMI event disarms it (SMI# low,
    // GLBCTL.EOS clears itself) and a software EOS=1 write arms it again.
    bool smi_armed_ = true;
    bool sus_stat1_ = true, sus_stat2_ = true;
    bool susa_ = true, susb_ = true, susc_ = true;
    bool lid_in_ = false, ri_in_ = false, pwrbtn_in_ = false, thrm_in_ = false;
    bool extsmi_in_ = false, smbalert_in_ = false;
    u64 lid_assert_ns_ = 0, pwrbtn_assert_ns_ = 0, thrm_assert_ns_ = 0;
    bool lid_debounce_ = false, pwrbtn_debounce_ = false;
    bool pwrbtn_override_ = false;
    u64 power_off_ns_ = 0;

    class PmIo : public IoDevice {
    public:
        explicit PmIo(Piix4& p) : p_(p) {}
        u8 io_read8(u16 port) override { return p_.pm_read(port); }
        void io_write8(u16 port, u8 value) override { p_.pm_write(port, value); }
    private:
        Piix4& p_;
    } pm_io_{*this};
};

// PIIX4 SMBus host controller PCI function (device 7, function 3).  This
// function also owns the power management base address (PMBA, 40-43h) and the
// PM register enable (PMREGMISC bit 0) per the datasheet function-3 map.
class SmbusPci : public PciDevice {
    friend class StateCodec;
public:
    SmbusPci(Bus& bus, Smbus& smbus, Piix4* piix4 = nullptr);
    ~SmbusPci() override;
    u8 config_read8(u8 off) override;
    u32 config_read32(u8 off) override;
    void config_write8(u8 off, u8 value) override;
    void config_write32(u8 off, u32 value) override;
    void pci_reset() override;
    void remap();
    void remap_pm();
    [[nodiscard]] u16 pm_base() const { return u16((cfg_[0x41] << 8) | (cfg_[0x40] & 0xc0)); }
private:
    Bus& bus_;
    Smbus& smbus_;
    IoDevice* pm_io_;
    Piix4* piix4_;
    bool enabled_ = false;
    bool iose_ = false;
    bool pm_mapped_ = false;
    u16 pm_base_ = 0;
    void update_enabled();
};

// PIIX4 USB UHCI controller (device 7, function 2).  The UHCI host controller
// itself (frame list, transfer descriptors, root hub) lives in usb.cpp; this
// PCI function exposes its configuration space and the I/O BAR.
class UsbController : public PciDevice {
    friend class StateCodec;
public:
    explicit UsbController(Bus& bus, Piix4* piix4 = nullptr);
    ~UsbController() override;
    u32 config_read32(u8 off) override;
    void config_write32(u8 off, u32 value) override;
    u8 config_read8(u8 off) override;
    void config_write8(u8 off, u8 value) override;
    void on_bar_written(u8 index, u32 value, u32 size) override;
    void pci_reset() override;
    void remap();
    void tick(u64 cpu_cycles) { uhci_.tick(cpu_cycles); }
    void set_cpu_mhz(u32 mhz) { uhci_.set_cpu_mhz(mhz); }
    void attach(int port, UsbDevice* device) { uhci_.attach(port, device); }
    [[nodiscard]] Uhci& uhci() { return uhci_; }
    [[nodiscard]] const Uhci& uhci() const { return uhci_; }
    [[nodiscard]] u16 io_base() const { return u16(bars_[4] & ~0x1fu); }
private:
    Bus& bus_;
    Piix4* piix4_;
    Uhci uhci_;
    bool iose_ = false;
    bool mapped_ = false;
    u16 base_ = 0;
    void apply_legacy();
};

} // namespace oldbox
