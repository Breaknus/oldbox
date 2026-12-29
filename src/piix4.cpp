#include "piix4.hpp"
#include "perf.hpp"
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <sstream>

namespace oldbox {
namespace {

// PMSTS / PMEN / GPSTS / GPEN / GLBSTS / GLBEN bit masks (datasheet 7.2).
constexpr u16 kPmRsmSts = 0x8000;
constexpr u16 kPmPwrBtnOrSts = 0x0800;
constexpr u16 kPmRtcSts = 0x0400;
constexpr u16 kPmPwrBtnSts = 0x0100;
constexpr u16 kPmGblSts = 0x0020;
constexpr u16 kPmBmSts = 0x0010;
constexpr u16 kPmTmrOfSts = 0x0001;
constexpr u16 kPmStsW1c = 0x8d31; // bits 15,11,10,8,5,4,0

constexpr u16 kPmRtcEn = 0x0400;
constexpr u16 kPmPwrBtnEn = 0x0100;
constexpr u16 kPmGblEn = 0x0020;
constexpr u16 kPmTmrOfEn = 0x0001;
constexpr u16 kPmEnMask = 0x0521; // bits 10,8,5,0

constexpr u16 kGpLidSts = 0x0800;
constexpr u16 kGpRiSts = 0x0400;
constexpr u16 kGpGpiSts = 0x0200;
constexpr u16 kGpUsbSts = 0x0100;
constexpr u16 kGpThrmOrSts = 0x0080;
constexpr u16 kGpThrmSts = 0x0001;
constexpr u16 kGpStsW1c = 0x0f81; // bits 11..8,7,0
constexpr u16 kGpLidEn = 0x0800;
constexpr u16 kGpRiEn = 0x0400;
constexpr u16 kGpGpiEn = 0x0200;
constexpr u16 kGpUsbEn = 0x0100;
constexpr u16 kGpThrmEn = 0x0001;
constexpr u16 kGpEnMask = 0x0f01;

constexpr u16 kGlbIrqRsmSts = 0x0800;
constexpr u16 kGlbExtSmiSts = 0x0400;
constexpr u16 kGlbGstbySts = 0x0100;
constexpr u16 kGlbApmSts = 0x0020;
constexpr u16 kGlbP4maSts = 0x0004;
constexpr u16 kGlbLegacyUsbSts = 0x0002;
constexpr u16 kGlbBiosSts = 0x0001;
constexpr u16 kGlbStsW1c = 0x0d27; // bits 11,10,8,5,2,1,0

constexpr u16 kGlbBatLowEn = 0x8000;
constexpr u16 kGlbIrqRsmEn = 0x0800;
constexpr u16 kGlbExtSmiEn = 0x0400;
constexpr u16 kGlbGstbyEn = 0x0100;
constexpr u16 kGlbP4maEn = 0x0010;
constexpr u16 kGlbBmTrpEn = 0x0008;
constexpr u16 kGlbBiosEn = 0x0002;
constexpr u16 kGlbLegacyUsbEn = 0x0001;
constexpr u16 kGlbEnMask = 0x8d1b; // bits 15,11,10,8,4,3,1,0

constexpr u32 kDevCtlIdlBit(int dev) { return 1u << (2 * dev); }
constexpr u32 kDevCtlTrpBit(int dev) { return 1u << (2 * dev + 1); }
constexpr u16 kDevActGrldBit(int dev) { return u16(1u << dev); }
constexpr u32 kDevActBrldBit(int dev) { return 1u << (14 + dev); }

constexpr u32 kDevActApmcEn = 1u << 25;
constexpr u32 kDevActGrldIrq = 1u << 6;
constexpr u32 kDevActBrldIrq8 = 1u << 5;
constexpr u32 kDevActBrldPme = 1u << 4;
constexpr u32 kDevActGrldKbcMs = 1u << 2;
constexpr u32 kDevActBrldIrq = 1u << 1;
constexpr u32 kDevActBrldIrq0 = 1u << 0;

constexpr u32 kPCntrlCcSts = 1u << 17;
constexpr u32 kPCntrlClkRunEn = 1u << 13;
constexpr u32 kPCntrlStpClkEn = 1u << 12;
constexpr u32 kPCntrlSleepEn = 1u << 11;
constexpr u32 kPCntrlBstEn = 1u << 10;
constexpr u32 kPCntrlCcEn = 1u << 9;
constexpr u32 kPCntrlThtEn = 1u << 4;
constexpr u32 kPCntrlThtDty = 0x0000000eu;

constexpr u32 kGlbCtlSelB = 1u << 26;
constexpr u32 kGlbCtlLidPol = 1u << 25;
constexpr u32 kGlbCtlSmFreeze = 1u << 24;
constexpr u32 kGlbCtlEos = 1u << 16;
constexpr u32 kGlbCtlGstbyCnt = 0x0000fe00u; // bits 15:9
constexpr u32 kGlbCtlSelA = 1u << 8;
constexpr u32 kGlbCtlThrmPol = 1u << 2;
constexpr u32 kGlbCtlBiosRls = 1u << 1;
constexpr u32 kGlbCtlSmiEn = 1u << 0;
constexpr u32 kGlbCtlMask = kGlbCtlSelB | kGlbCtlLidPol | kGlbCtlSmFreeze |
                            kGlbCtlEos | kGlbCtlGstbyCnt | kGlbCtlSelA |
                            kGlbCtlThrmPol | kGlbCtlSmiEn;

constexpr u32 kDevCtlMask = 0x0fffffffu;

constexpr u64 kNsPerMs = 1'000'000ull;
constexpr u64 kNsPerSecond = 1'000'000'000ull;

bool pirq_target_valid(u8 t) {
    switch (t) {
    case 3: case 4: case 5: case 6: case 7:
    case 9: case 10: case 11: case 12: case 14: case 15:
        return true;
    default:
        return false;
    }
}

} // namespace

Piix4::Piix4(Bus& bus, u32 cpu_mhz, u32 memory_mb, ResetFn reset_cb)
    : PciDevice(0x8086, 0x7110, 0x06, 0x01, 0x00, 0x02), bus_(bus), cpu_mhz_(cpu_mhz), memory_mb_(memory_mb),
      pic_(bus),
      pit_(bus, cpu_mhz, [this](bool level) { pic_.set_line(0, level); }),
      rtc_(bus, [this](bool level) {
          if (level) {
              // PMSTS.RTC_STS is set whenever the internal RTC asserts IRQ8
              // (datasheet 7.2.1); RTC_EN gates the resume event, not the bit.
              pm_sts_ |= kPmRtcSts;
              if ((pm_en_ & kPmRtcEn) && power_state_ != PowerState::on) trigger_resume();
          }
          pic_.set_line(8, level);
      }),
      dma_(bus),
      keyboard_(bus, [this](int irq, bool level) {
                    // The 8042 interrupt lines feed the 8259 directly; PIRQ
          // steering cannot select IRQ1 or IRQ12, but the RIRQ latch still
          // tracks their rising edges for the read-60h side effect.
          if (level && (irq == 1 || irq == 12)) latched_irq_ |= u16(1u << (irq == 1 ? 0 : 1));
          pic_.set_line(irq, level);
      },
                [this](bool enabled) { set_a20gate(enabled); },
                // 8042 command FEh / output-port bit 0 pulse RCIN#, which the
                // PIIX4 turns into INIT (datasheet 4.2.7.4 and INIT pin
                // description): the CPU restarts, RAM/CMOS/chipset state stay.
                [this]() { if (reset_) reset_(false); }),
      smbus_(bus), reset_(std::move(reset_cb)) {
    set_name("82371EB PIIX4E ISA Bridge");

    // Function 0 configuration reset values (datasheet 4.1).
    cfg_[0x04] = 0x07; cfg_[0x05] = 0x00; // PCICMD = 0007h (bits 2:0 wired 1)
    cfg_[0x06] = 0x80; cfg_[0x07] = 0x02; // PCISTS = 0280h
    cfg_[0x4c] = 0x4d; // IORT
    cfg_[0x4d] = 0x00;
    cfg_[0x4e] = 0x03; // XBCS: RTC/KBC chip selects enabled
    cfg_[0x4f] = 0x00;
    cfg_[0x60] = cfg_[0x61] = cfg_[0x62] = cfg_[0x63] = 0x80; // PIRQRC[A:D]
    cfg_[0x64] = 0x10; // SERIRQC
    cfg_[0x69] = 0x02; // TOM
    cfg_[0x76] = 0x04; cfg_[0x77] = 0x04; // MBDMA[1:0]
    cfg_[0x80] = 0x00; // APICBASE
    cfg_[0x82] = 0x00; // DLC
    cfg_[0x90] = 0x00; cfg_[0x91] = 0x00; // PDMACFG
    cfg_[0x92] = cfg_[0x93] = cfg_[0x94] = cfg_[0x95] = 0x00; // DDMABP
    cfg_[0xb0] = 0x04; // GENCFG: CONFIG1 = 1 (Pentium II strap)
    cfg_[0xb1] = cfg_[0xb2] = cfg_[0xb3] = 0x00;
    cfg_[0xcb] = 0x21; // RTCCFG

    // Internal I/O decode.  Ports 60h-67h are owned by this function so that
    // the RIRQ read side effect, the 61h alias and the USB legacy traps all
    // see the accesses; the 8042 itself is reached through the forwarding
    // helpers below.
    bus_.map_io(0x00, 0x10, &dma_, "DMA master");
    bus_.map_io(0x20, 2, &pic_, "PIC master");
    bus_.map_io(0x40, 4, &pit_, "PIT");
    bus_.map_io(0x4d0, 2, &pic_, "PIC ELCR");
    bus_.map_io(0x60, 8, this, "PIIX4 NMISC/KBC/RIRQ");
    bus_.map_io(0x70, 8, this, "CMOS RTC");
    bus_.map_io(0x80, 0x10, &dma_, "DMA pages");
    bus_.map_io(0x90, 0x10, this, "PIIX4 port 92h / DMA page alias");
    bus_.map_io(0xa0, 2, &pic_, "PIC slave");
    bus_.map_io(0xb2, 2, this, "PIIX4 APM");
    bus_.map_io(0xc0, 0x20, &dma_, "DMA slave/extended");
    bus_.map_io(0xf0, 1, this, "PIIX4 coprocessor error");

    smbus_.generate_spd(memory_mb, 1);
    smbus_.set_irq([this](bool level) {
        smbus_irq_level_ = level;
        if (level && !smbus_irq9_) {
            smbus_smi_pending_ = true;
        } else if (!level) {
            smbus_smi_pending_ = false;
        }
        update_internal_irq9();
        refresh_smi();
    });
    rtc_.set_cpu_mhz(cpu_mhz_);
    reset();
    // Compatibility modules are initialised to the state the BIOS expects
    // (master vector base 08h, slave 70h, IRQ2 cascade).  This must follow
    // reset() so the stored ICW bytes are also visible in ALT access mode.
    pic_.set_spurious_vector(0x07);
    pic_.io_write8(0x20, 0x11);
    pic_.io_write8(0x21, 0x08);
    pic_.io_write8(0x21, 0x04);
    pic_.io_write8(0x21, 0x01);
    pic_.io_write8(0xa0, 0x11);
    pic_.io_write8(0xa1, 0x70);
    pic_.io_write8(0xa1, 0x02);
    pic_.io_write8(0xa1, 0x01);
    pic_.io_write8(0x21, 0x00);
    pic_.io_write8(0xa1, 0x00);
    update_pirq_routing();
    update_sci();
}

Piix4::~Piix4() = default;

void Piix4::set_cpu_mhz(u32 mhz) {
    mhz = mhz ? mhz : 1;
    if (mhz != cpu_mhz_) {
        ns_rem_ = rescale_clock_remainder(ns_rem_, cpu_mhz_, mhz);
        cpu_mhz_ = mhz;
    }
    // Always propagate: a save-state load can have restored the RTC's own
    // clock to the value from the snapshot and it must follow the machine.
    pit_.set_cpu_mhz(mhz);
    rtc_.set_cpu_mhz(mhz);
}

void Piix4::reset() {
    cfg_[0xcb] = 0x21; // RTCCFG reset value (datasheet 4.1.20)
    pic_.reset();
    pit_.reset();
    rtc_.reset();
    dma_.reset();
    keyboard_.reset();
    smbus_.reset();
    a20_gate_ = false; // 8042 output-port A20GATE is low after reset
    port92_ = 0x00; // datasheet default (bit 1 = 0: A20 gate follows A20GATE)
    prev_cf9_ = 0;
    rtc_index_ = 0;
    nmi_disabled_ = true;
    nmisc_ = 0;
    serr_sts_ = iochk_sts_ = serr_in_ = iochk_in_ = nmi_status_ = nmi_line_ = false;
    ferr_ = ignne_ = false;
    apmc_ = apms_ = 0;
    pirq_asserted_.fill(false);
    pirq_target_.fill(0);
    pirq_routed_mask_ = pirq_irq_levels_ = 0;
    isa_irq_levels_ = isa_pin_levels_ = internal_irq_levels_ = latched_irq_ = 0;
    pcists_hi_ = 0x02;
    mstat_ = 0;
    pm_sts_ = pm_en_ = pm_cnt_ = 0;
    pm_tmr_ = 0;
    pm_tmr_rem_ = 0;
    ns_acc_ = ns_rem_ = ns_total_ = 0;
    gp_sts_ = gp_en_ = 0;
    pm_cfg_.fill(0);
    p_cntrl_ = 0;
    glb_sts_ = glb_en_ = 0;
    glb_ctl_ = 0;
    dev_ctl_ = 0;
    gstby_ns_ = 0;
    gpio_out_ = 0x7fffbfffu;
    gpio_in_ = 0x003fffffu;
    idle_ns_.fill(0);
    idle_running_.fill(false);
    burst_ns_.fill(0);
    burst_running_.fill(false);
    clock_control_ = false;
    clock_level_ = 0;
    ide_drv_[0] = ide_drv_[1] = 0;
    power_state_ = PowerState::on;
    suspend_type_ = 0;
    smi_asserted_ = sci_asserted_ = false;
    // GLBCTL keeps its 00h reset value, but the SMI logic itself leaves reset
    // Armed (datasheet 11.5.1, Figure 31).  The Award POST installs its SMI
    // handler by writing APMC (port B2h) before it ever sets EOS; with the
    // logic Unarmed until a software EOS write, that first SMI is lost, the
    // handler is never relocated out of conventional memory and Windows 95
    // dies at DEVICEINIT = VPOWERD.
    smi_armed_ = true;
    sus_stat1_ = sus_stat2_ = susa_ = susb_ = susc_ = true;
    lid_in_ = ri_in_ = pwrbtn_in_ = thrm_in_ = extsmi_in_ = smbalert_in_ = false;
    lid_assert_ns_ = pwrbtn_assert_ns_ = thrm_assert_ns_ = 0;
    lid_debounce_ = pwrbtn_debounce_ = pwrbtn_override_ = false;
    power_off_ns_ = 0;
    smbus_irq9_ = false;
    smbus_irq_level_ = false;
    smbus_smi_pending_ = false;
    sci_level_ = false;
    update_a20();
}

void Piix4::reset_control_state() {
    prev_cf9_ = 0x00;
    cfg_[0xcb] = 0x21; // RTCCFG returns to its reset value on PCIRST#
    rtc_.reset_rtc_config();
}

void Piix4::tick(u64 cpu_cycles) {
    {
        PerfScope scope(PerfNode::Pit);
        pit_.tick(cpu_cycles);
    }
    {
        PerfScope scope(PerfNode::Rtc);
        rtc_.tick(cpu_cycles);
    }
    {
        PerfScope scope(PerfNode::Dma);
        dma_.tick(cpu_cycles);
    }
    {
        PerfScope scope(PerfNode::Kbc);
        keyboard_.tick(cpu_cycles);
    }
    PerfScope scope(PerfNode::Chipset);
    pm_tick(cpu_cycles);
}

void Piix4::pm_tick(u64 cpu_cycles) {
    // Convert the guest cycle count to nanoseconds with a remainder so the
    // 24-bit ACPI timer and the power-management timers do not drift.
    const u64 scaled = cpu_cycles * 1000ull + ns_rem_;
    const u64 ns = scaled / cpu_mhz_;
    ns_rem_ = scaled % cpu_mhz_;
    ns_acc_ += ns;
    ns_total_ += ns;

    // PMTMR: 24-bit free-running counter at 3.579545 MHz; TMROF_STS is set
    // whenever bit 23 toggles (datasheet 7.2.4).
    const u64 total = ns * 3579545ull + pm_tmr_rem_;
    const u32 inc = u32(total / 1'000'000'000ull);
    pm_tmr_rem_ = total % 1'000'000'000ull;
    if (inc) {
        const bool was_hi = (pm_tmr_ & 0x800000u) != 0;
        pm_tmr_ = (pm_tmr_ + inc) & 0xffffffu;
        if (was_hi != ((pm_tmr_ & 0x800000u) != 0)) {
            pm_sts_ |= kPmTmrOfSts;
            update_sci();
        }
    }
    monitor_tick(ns);
}

// ---------------------------------------------------------------------------
// A20 / reset control
// ---------------------------------------------------------------------------

void Piix4::a20(bool enabled) {
    a20_ = enabled;
    // The gate output leaves the chip as A20M# into the CPU; the mask itself
    // lives on the processor.  Unwired (chipset-only tests) keeps the old
    // direct bus behaviour.
    if (a20m_) a20m_(!enabled);
    else bus_.set_a20(enabled);
}

void Piix4::set_a20gate(bool enabled) {
    a20_gate_ = enabled;
    update_a20();
}

void Piix4::update_a20() {
    // A20M# is asserted (A20 off) only when FAST_A20 is 0 and A20GATE is
    // negated (datasheet 4.2.7.2, P92 bit 1 table).
    const bool enabled = (port92_ & 0x02) != 0 || a20_gate_;
    if (enabled != a20_) a20(enabled);
}

// ---------------------------------------------------------------------------
// External interrupt inputs and PIRQ steering
// ---------------------------------------------------------------------------

void Piix4::set_irq(int irq, bool level) {
    if (irq < 0 || irq > 15) return;
    const u16 bit = u16(1u << irq);
    const bool mouse_mode = (cfg16(0x4e) & 0x0010u) != 0;
    if (level && !(isa_pin_levels_ & bit)) {
        // The PIIX4 latches low-to-high transitions on IRQ1 and, when the
        // mouse function is enabled, IRQ12/M (datasheet 4.2.7.1).
        if (irq == 1 || (irq == 12 && mouse_mode)) latched_irq_ |= u16(1u << (irq == 1 ? 0 : 1));
    }
    if (level) isa_pin_levels_ |= bit;
    else isa_pin_levels_ &= u16(~bit);

    // The RIRQ latch is kept for the read-60h side effect, but the interrupt
    // controller input follows the pin directly: the 8042 deasserts it when
    // the data register is read, and latching here would swallow the second
    // byte of an E0-prefixed scancode pair.
    const bool effective = level;
    if (effective) isa_irq_levels_ |= bit;
    else isa_irq_levels_ &= u16(~bit);

    if (level) {
        // Power-management activity events (datasheet 11.5.3).
        if (irq == 1 || irq == 12) {
            if ((pm_cfg32(0x58) & kDevActGrldKbcMs) != 0) reload_global_standby();
            if ((pm_cfg32(0x58) & kDevActBrldPme) != 0) burst_event(11);
            if (irq == 1 || mouse_mode) device_activity(11);
        }
        const bool unmasked = irq < 8 ? (pic_.imr() & (1u << irq)) == 0
                                      : ((pic_.imr() >> irq) & 1u) == 0;
        if (unmasked) {
            const u32 actb = pm_cfg32(0x58);
            const bool is_irq_event = (irq >= 1 && irq <= 7) || (irq >= 9 && irq <= 15);
            if (is_irq_event && (actb & kDevActGrldIrq)) reload_global_standby();
            if (irq == 0 && (actb & kDevActBrldIrq0)) burst_event(-1);
            if (irq == 8 && (actb & kDevActBrldIrq8)) burst_event(-1);
            if (is_irq_event && (actb & kDevActBrldIrq)) burst_event(-1);
        }
    }
    drive_irq(irq);
}

void Piix4::set_pirq(int index, bool asserted) {
    if (index < 0 || index > 3) return;
    if (pirq_asserted_[std::size_t(index)] == asserted) return;
    pirq_asserted_[std::size_t(index)] = asserted;
    update_pirq_routing();
}

void Piix4::update_pirq_routing() {
    pirq_routed_mask_ = 0;
    pirq_target_.fill(0xff);
    for (int i = 0; i < 4; ++i) {
        const u8 route = cfg_[0x60 + i];
        const bool enabled = (route & 0x80) == 0;
        const u8 target = u8(route & 0x0f);
        if (enabled && pirq_target_valid(target)) {
            pirq_target_[std::size_t(i)] = target;
            pirq_routed_mask_ |= u16(1u << target);
        }
    }
    pirq_irq_levels_ = 0;
    for (int i = 0; i < 4; ++i) {
        if (pirq_target_[std::size_t(i)] == 0xff || !pirq_asserted_[std::size_t(i)]) continue;
        pirq_irq_levels_ |= u16(1u << pirq_target_[std::size_t(i)]);
    }
    for (int irq = 0; irq < 16; ++irq) drive_irq(irq);
}

bool Piix4::irq_is_pirq_routed(int irq) const {
    return irq >= 0 && irq < 16 && (pirq_routed_mask_ & (1u << irq)) != 0;
}

void Piix4::drive_irq(int irq) {
    if (irq < 0 || irq > 15) return;
    // IRQ0 (PIT), IRQ8 (RTC) and IRQ13 (FERR#) are internal PIIX4 lines with
    // their own drivers; the ISA/PIRQ path must not disturb them.
    if (irq == 0 || irq == 8 || irq == 13) return;
    const u16 bit = u16(1u << irq);
    u16 combined = internal_irq_levels_ & bit;
    if (irq_is_pirq_routed(irq)) {
        // Routing a PIRQx# to an IRQ masks the corresponding ISA input
        // (datasheet 4.1.10).
        if (pirq_irq_levels_ & bit) combined |= bit;
    } else {
        if (isa_irq_levels_ & bit) combined |= bit;
    }
    pic_.set_line(irq, combined != 0);
}

// ---------------------------------------------------------------------------
// NMI, coprocessor error, APM
// ---------------------------------------------------------------------------

void Piix4::update_nmi() {
    const bool status = (serr_sts_ && (nmisc_ & 0x04) == 0) ||
                        (iochk_sts_ && (nmisc_ & 0x08) == 0);
    nmi_status_ = status;
    const bool line = status && !nmi_disabled_;
    if (line && !nmi_line_) {
        nmi_line_ = true;
        if (nmi_) nmi_();
    } else if (!line) {
        nmi_line_ = false;
    }
}

void Piix4::set_iochk(bool asserted) {
    if (asserted && !iochk_in_ && (nmisc_ & 0x08) == 0) {
        iochk_sts_ = true;
        update_nmi();
    }
    iochk_in_ = asserted;
    if (!asserted && iochk_sts_) {
        // The status bit is only cleared by writing 1 to NMISC bit 3; the
        // level itself just stops being a new NMI source.
    }
    update_nmi();
}

void Piix4::set_serr(bool asserted) {
    if (asserted && !serr_in_ && (nmisc_ & 0x04) == 0) {
        serr_sts_ = true;
        pcists_hi_ |= 0x40; // PCISTS.SERRS (R/WC)
        mstat_ |= 0x8000;   // MSTAT bit 15 (R/WC)
        update_nmi();
    }
    serr_in_ = asserted;
    update_nmi();
}

void Piix4::set_ferr(bool asserted) {
    if (asserted && !ferr_ && (cfg16(0x4e) & 0x0020u)) {
        // XBCS bit 5 enables the coprocessor error function: FERR# asserts
        // the internal IRQ13 and gates IGNNE# (datasheet 4.1.9/8.10).
        pic_.set_line(13, true);
    }
    if (!asserted && ferr_) {
        pic_.set_line(13, false);
        ignne_ = false;
    }
    ferr_ = asserted;
}

void Piix4::write_port61(u8 value) {
    // Bits 7:4 are status only; software writes a 1 to bit 3/2 to clear the
    // corresponding NMI source and disable it until the bit is written 0.
    nmisc_ = u8(value & 0x0f);
    if (value & 0x08) iochk_sts_ = false;
    if (value & 0x04) serr_sts_ = false;
    pit_.io_write8(0x61, u8(value & 0x03));
    update_nmi();
}

u8 Piix4::read_port61() {
    u8 v = u8(nmisc_ & 0x0f);
    if (serr_sts_) v |= 0x80;
    if (iochk_sts_) v |= 0x40;
    v |= u8(pit_.io_read8(0x61) & 0x30); // timer 2 OUT and refresh toggle
    return v;
}

// ---------------------------------------------------------------------------
// Power-management timers and device monitors
// ---------------------------------------------------------------------------

u64 Piix4::idle_period_ns(int dev) const {
    const u32 cnta = pm_cfg32(0x44);
    const u32 cntb = pm_cfg32(0x48);
    u32 count = 0;
    u64 unit = kNsPerSecond;
    switch (dev) {
    case 0: case 1: case 2: {
        count = cnta & 0x0f;
        const bool minute = (dev == 2) ? (cnta & (1u << 6)) != 0
                           : (dev == 1) ? (cnta & (1u << 5)) != 0
                                        : (cnta & (1u << 4)) != 0;
        unit = minute ? kNsPerSecond : 8ull * kNsPerSecond;
        break;
    }
    case 3:
        count = (cnta >> 8) & 0x0f;
        unit = (cnta & (1u << 7)) ? kNsPerMs : 8ull * kNsPerSecond;
        break;
    case 4: case 5: case 6: case 7:
        count = (cnta >> 12) & 0x1f;
        unit = kNsPerSecond;
        break;
    case 8:
        count = (cntb >> 18) & 0x1f;
        unit = (cntb & (1u << 15)) ? kNsPerMs : kNsPerSecond;
        break;
    case 9: case 10:
        count = (cnta >> 17) & 0x1f;
        unit = kNsPerSecond;
        break;
    case 11:
        count = (cnta >> 23) & 0x1f;
        unit = (cnta & (1u << 22)) ? 60ull * kNsPerSecond : kNsPerSecond;
        break;
    default:
        return 0;
    }
    return u64(count + 1) * unit;
}

void Piix4::start_idle_timer(int device) {
    if (device < 0 || device > 11) return;
    const u64 period = idle_period_ns(device);
    idle_ns_[std::size_t(device)] = period;
    idle_running_[std::size_t(device)] = period != 0;
}

void Piix4::device_activity(int device) {
    if (device < 0 || device > 13) return;
    const u32 acta = pm_cfg32(0x54);
    if (device < 12) {
        if (dev_ctl_ & kDevCtlIdlBit(device)) {
            if (!(device == 3 && (dev_ctl_ & (1u << 26)))) // IDL_RLD_EN_DEV3
                start_idle_timer(device);
        }
    }
    if (acta & kDevActGrldBit(device)) reload_global_standby();
    if (acta & kDevActBrldBit(device)) burst_event(device);
}

void Piix4::device_trap(int device) {
    if (device < 0 || device > 13) return;
    dev_sts_ |= u32(1u << (16 + device));
    refresh_smi();
}

void Piix4::idle_timer_expired(int device) {
    dev_sts_ |= u32(1u << device);
    refresh_smi();
}

void Piix4::reload_global_standby() {
    if ((glb_en_ & kGlbGstbyEn) == 0) return;
    const u32 sel = ((glb_ctl_ & kGlbCtlSelA) ? 1u : 0u) |
                    ((glb_ctl_ & kGlbCtlSelB) ? 2u : 0u);
    u64 unit = 32ull * kNsPerSecond;
    switch (sel) {
    case 0: unit = 32ull * kNsPerSecond; break;
    case 1: unit = 4ull * 60ull * kNsPerSecond; break;
    case 2: unit = 4ull * kNsPerMs; break;
    case 3: unit = 4ull * kNsPerSecond; break;
    }
    const u32 count = (glb_ctl_ & kGlbCtlGstbyCnt) >> 9;
    gstby_ns_ = u64(count + 1) * unit;
}

void Piix4::global_standby_tick(u64 ns) {
    if ((glb_en_ & kGlbGstbyEn) == 0) return;
    if (power_state_ == PowerState::on && (glb_ctl_ & kGlbCtlSmFreeze)) return;
    if (gstby_ns_ == 0) return;
    if (ns >= gstby_ns_) {
        gstby_ns_ = 0;
        glb_sts_ |= kGlbGstbySts;
        if (power_state_ != PowerState::on && (glb_en_ & kGlbGstbyEn)) trigger_resume();
        refresh_smi();
    } else {
        gstby_ns_ -= ns;
    }
}

void Piix4::burst_event(int device) {
    const u32 p = p_cntrl_;
    if ((p & kPCntrlCcEn) == 0) return;
    if ((p & kPCntrlBstEn) == 0) {
        // Stop Break event: return to full-speed operation until software
        // re-enters a clock-control state.
        if (clock_control_) {
            clock_control_ = false;
            clock_level_ = 0;
            p_cntrl_ &= ~kPCntrlCcSts;
        }
        return;
    }
    // Burst event: reload the fast or slow burst timer.
    const u32 acta = pm_cfg32(0x54);
    bool fast = true;
    if (device >= 0) {
        if (device == 1 || device == 2 || device == 3 || device == 5) {
            const u32 bit = device == 1 ? 28u : device == 2 ? 29u : device == 3 ? 30u : 31u;
            fast = (acta & (1u << bit)) != 0;
        } else if (device == 4 || device == 6 || device == 7 || device == 8 || device == 11) {
            fast = true;
        }
    }
    const u32 cntb = pm_cfg32(0x48);
    const u32 cnta = pm_cfg32(0x44);
    if (fast) {
        const u32 fb = cntb & 0x1f;
        burst_ns_[0] = u64(fb + 1) * kNsPerMs;
        burst_running_[0] = true;
    } else {
        const u32 sb = (cnta >> 28) & 0x0f;
        burst_ns_[1] = u64(sb + 1) * kNsPerSecond;
        burst_running_[1] = true;
    }
    clock_control_ = true;
    p_cntrl_ |= kPCntrlCcSts;
}

void Piix4::monitor_tick(u64 ns) {
    global_standby_tick(ns);

    if (!(glb_ctl_ & kGlbCtlSmFreeze) || power_state_ != PowerState::on) {
        for (int d = 0; d < 12; ++d) {
            if (!idle_running_[std::size_t(d)]) continue;
            if ((dev_ctl_ & kDevCtlIdlBit(d)) == 0) {
                idle_running_[std::size_t(d)] = false;
                continue;
            }
            if (ns >= idle_ns_[std::size_t(d)]) {
                idle_ns_[std::size_t(d)] = 0;
                idle_running_[std::size_t(d)] = false;
                idle_timer_expired(d);
            } else {
                idle_ns_[std::size_t(d)] -= ns;
            }
        }
    }
    for (int t = 0; t < 2; ++t) {
        if (!burst_running_[std::size_t(t)]) continue;
        if (ns >= burst_ns_[std::size_t(t)]) {
            burst_running_[std::size_t(t)] = false;
            burst_ns_[std::size_t(t)] = 0;
        } else {
            burst_ns_[std::size_t(t)] -= ns;
        }
    }

    // Input debounce and slow thermal logic.
    if (pwrbtn_in_) {
        if (pwrbtn_assert_ns_ == 0) pwrbtn_assert_ns_ = ns_total_;
        const u64 held = ns_total_ - pwrbtn_assert_ns_;
        if (!pwrbtn_debounce_ && held >= 16 * kNsPerMs) {
            pwrbtn_debounce_ = true;
            pm_sts_ |= kPmPwrBtnSts;
            update_sci();
            refresh_smi();
            // PWRBTN# is always enabled to generate a resume event.
            if (power_state_ != PowerState::on) trigger_resume();
        }
        if (!pwrbtn_override_ && (pm_en_ & kPmPwrBtnEn) && held >= 4 * kNsPerSecond) {
            pwrbtn_override_ = true;
            pm_sts_ &= u16(~kPmPwrBtnSts);
            pm_sts_ |= kPmPwrBtnOrSts;
            suspend_type_ = 0;
            set_power_state(PowerState::soft_off);
            refresh_smi();
        }
    } else {
        pwrbtn_debounce_ = false;
        pwrbtn_assert_ns_ = 0;
    }

    const bool lid_asserted = (glb_ctl_ & kGlbCtlLidPol) ? !lid_in_ : lid_in_;
    if (lid_asserted) {
        if (lid_assert_ns_ == 0) lid_assert_ns_ = ns_total_;
        if (!lid_debounce_ && ns_total_ - lid_assert_ns_ >= 16 * kNsPerMs) {
            lid_debounce_ = true;
            gp_sts_ |= kGpLidSts;
            update_sci();
            refresh_smi();
            if (power_state_ != PowerState::on && (gp_en_ & kGpLidEn)) trigger_resume();
            if ((pm_cfg32(0x58) & kDevActBrldPme) != 0) burst_event(-1);
        }
    } else {
        lid_debounce_ = false;
        lid_assert_ns_ = 0;
    }

    const bool thrm_asserted = (glb_ctl_ & kGlbCtlThrmPol) ? !thrm_in_ : thrm_in_;
    if (thrm_asserted) {
        if (thrm_assert_ns_ == 0) thrm_assert_ns_ = ns_total_;
        if ((gp_sts_ & kGpThrmSts) == 0) {
            gp_sts_ |= kGpThrmSts;
            update_sci();
            refresh_smi();
        }
        if ((gp_sts_ & kGpThrmOrSts) == 0 && ns_total_ - thrm_assert_ns_ >= 2 * kNsPerSecond) {
            gp_sts_ |= kGpThrmOrSts;
            // Thermal override starts clock throttling (datasheet 11.2.1).
            if ((p_cntrl_ & kPCntrlThtEn) == 0) {
                clock_control_ = true;
                p_cntrl_ |= kPCntrlCcSts;
            }
        }
    } else {
        thrm_assert_ns_ = 0;
    }
}

// ---------------------------------------------------------------------------
// SMI / SCI generation
// ---------------------------------------------------------------------------

bool Piix4::smi_status_pending() const {
    // PWRBTN / LID / GPI1 / THRM generate an SMI when SCI_EN = 0.
    if (!(pm_cnt_ & 1)) {
        if ((pm_sts_ & kPmPwrBtnSts) && (pm_en_ & kPmPwrBtnEn)) return true;
        if ((gp_sts_ & kGpLidSts) && (gp_en_ & kGpLidEn)) return true;
        if ((gp_sts_ & kGpGpiSts) && (gp_en_ & kGpGpiEn)) return true;
        if ((gp_sts_ & kGpThrmSts) && (gp_en_ & kGpThrmEn)) return true;
    }
    if ((pm_sts_ & kPmPwrBtnOrSts) && (pm_en_ & kPmPwrBtnEn)) return true;
    if ((pm_sts_ & kPmBmSts) && (glb_en_ & kGlbBmTrpEn)) return true;

    const u32 actb = pm_cfg32(0x58);
    if ((glb_sts_ & kGlbApmSts) && (actb & kDevActApmcEn)) return true;
    if ((glb_sts_ & kGlbBiosSts) && (glb_en_ & kGlbBiosEn)) return true;
    if ((glb_sts_ & kGlbExtSmiSts) && (glb_en_ & kGlbExtSmiEn)) return true;
    if ((glb_sts_ & kGlbGstbySts) && (glb_en_ & kGlbGstbyEn)) return true;
    if ((glb_sts_ & kGlbP4maSts) && (glb_en_ & kGlbP4maEn)) return true;
    if ((glb_sts_ & kGlbLegacyUsbSts) && (glb_en_ & kGlbLegacyUsbEn)) return true;

    for (int d = 0; d < 12; ++d) {
        if ((dev_sts_ & (u32(1u << d))) && (dev_ctl_ & kDevCtlIdlBit(d))) return true;
    }
    for (int d = 0; d < 14; ++d) {
        if ((dev_sts_ & (u32(1u << (16 + d)))) && (dev_ctl_ & kDevCtlTrpBit(d))) return true;
    }
    if (smbus_smi_pending_) return true;
    return false;
}

void Piix4::refresh_smi() {
    if (!smi_status_pending()) {
        smi_asserted_ = false;
        return;
    }
    if ((glb_ctl_ & kGlbCtlSmiEn) == 0) return;
    if (!smi_armed_) return;
    if (smi_asserted_) return;
    // The event disarms the logic and EOS clears itself (GLBCTL bit 16 is
    // "cleared automatically upon generation of an SMI#"); SMI# stays low
    // until the handler ends with EOS.
    smi_armed_ = false;
    glb_ctl_ &= ~kGlbCtlEos;
    smi_asserted_ = true;
    if (smi_) smi_();
}

void Piix4::raise_smi_event() { refresh_smi(); }

void Piix4::update_sci() {
    const bool sci_en = (pm_cnt_ & 0x0001) != 0;
    bool level = false;
    if (sci_en) {
        level = ((pm_sts_ & kPmPwrBtnSts) && (pm_en_ & kPmPwrBtnEn)) ||
                ((gp_sts_ & kGpLidSts) && (gp_en_ & kGpLidEn)) ||
                ((gp_sts_ & kGpGpiSts) && (gp_en_ & kGpGpiEn)) ||
                ((gp_sts_ & kGpThrmSts) && (gp_en_ & kGpThrmEn));
    }
    level = level || ((pm_sts_ & kPmTmrOfSts) && (pm_en_ & kPmTmrOfEn)) ||
            ((pm_sts_ & kPmGblSts) && (pm_en_ & kPmGblEn));
    sci_level_ = level;
    if (level != sci_asserted_) {
        sci_asserted_ = level;
        if (sci_) sci_(level);
    }
    update_internal_irq9();
}

void Piix4::update_internal_irq9() {
    // SCI is an internal IRQ9 source; the SMBus controller can also drive
    // IRQ9 when SMB_INTRSEL selects it (datasheet 7.1.28/11.6.1).
    const bool level = sci_level_ || (smbus_irq9_ && smbus_irq_level_);
    if (level) internal_irq_levels_ |= 0x0200;
    else internal_irq_levels_ &= u16(~0x0200);
    drive_irq(9);
}

void Piix4::usb_legacy_smi() {
    glb_sts_ |= kGlbLegacyUsbSts;
    refresh_smi();
}

void Piix4::usb_resume_event() {
    gp_sts_ |= kGpUsbSts;
    if (power_state_ != PowerState::on && (gp_en_ & kGpUsbEn)) trigger_resume();
    update_sci();
    refresh_smi();
}

void Piix4::set_smbus_irq9(bool irq9) {
    if (irq9 == smbus_irq9_) return;
    smbus_irq9_ = irq9;
    if (!irq9 && smbus_irq_level_) {
        smbus_smi_pending_ = true;
    } else if (irq9 && smbus_smi_pending_) {
        smbus_smi_pending_ = false;
    }
    update_internal_irq9();
    refresh_smi();
}

// ---------------------------------------------------------------------------
// Power state / suspend / resume
// ---------------------------------------------------------------------------

void Piix4::set_power_state(PowerState s) {
    power_state_ = s;
    update_power_signals();
}

void Piix4::update_power_signals() {
    switch (power_state_) {
    case PowerState::on:
        sus_stat1_ = sus_stat2_ = susa_ = susb_ = susc_ = true;
        break;
    case PowerState::pos:
        sus_stat1_ = sus_stat2_ = susa_ = false;
        susb_ = susc_ = true;
        break;
    case PowerState::str:
        sus_stat1_ = sus_stat2_ = susa_ = susb_ = false;
        susc_ = true;
        break;
    case PowerState::soft_off:
        sus_stat1_ = sus_stat2_ = susa_ = susb_ = susc_ = false;
        break;
    }
}

void Piix4::enter_suspend() {
    const u8 type = u8((pm_cnt_ >> 10) & 0x07);
    suspend_type_ = type;
    pm_cnt_ &= u16(~0x2000); // SUS_EN is write-only and reads 0
    switch (type) {
    case 0: set_power_state(PowerState::soft_off); break;
    case 1: set_power_state(PowerState::str); break;
    case 2: case 3: case 4: set_power_state(PowerState::pos); break;
    case 5: break; // Working: information only, no transition
    default: break;
    }
    if (type <= 4 && suspend_) suspend_();
}

void Piix4::trigger_resume() {
    if (power_state_ == PowerState::on) return;
    pm_sts_ |= kPmRsmSts;
    set_power_state(PowerState::on);
    if (resume_) resume_();
    update_sci();
}

void Piix4::leave_suspend() { set_power_state(PowerState::on); }

// ---------------------------------------------------------------------------
// External signal inputs
// ---------------------------------------------------------------------------

void Piix4::set_lid(bool asserted) {
    if (lid_in_ == asserted) return;
    lid_in_ = asserted;
    if (asserted) lid_assert_ns_ = ns_total_ + 1;
    else {
        lid_assert_ns_ = 0;
        lid_debounce_ = false;
    }
}

void Piix4::set_power_button(bool asserted) {
    if (pwrbtn_in_ == asserted) return;
    pwrbtn_in_ = asserted;
    if (asserted) pwrbtn_assert_ns_ = ns_total_ + 1;
    else {
        pwrbtn_assert_ns_ = 0;
        pwrbtn_debounce_ = false;
    }
}

void Piix4::set_thermal(bool asserted) {
    if (thrm_in_ == asserted) return;
    thrm_in_ = asserted;
    if (asserted) thrm_assert_ns_ = ns_total_ + 1;
    else thrm_assert_ns_ = 0;
}

void Piix4::set_ring(bool asserted) {
    if (ri_in_ == asserted) return;
    ri_in_ = asserted;
    if (asserted) {
        gp_sts_ |= kGpRiSts;
        update_sci();
        refresh_smi();
        if (power_state_ != PowerState::on && (gp_en_ & kGpRiEn)) trigger_resume();
    }
}

void Piix4::set_extsmi(bool asserted) {
    if (extsmi_in_ == asserted) return;
    extsmi_in_ = asserted;
    if (asserted) {
        glb_sts_ |= kGlbExtSmiSts;
        refresh_smi();
        if (power_state_ != PowerState::on && (glb_en_ & kGlbExtSmiEn)) trigger_resume();
        if ((pm_cfg32(0x58) & kDevActBrldPme) != 0) burst_event(-1);
    }
}

void Piix4::set_smbalert(bool asserted) {
    if (smbalert_in_ == asserted) return;
    smbalert_in_ = asserted;
    smbus_.set_alert(asserted);
}

void Piix4::set_gpi(int index, bool level) {
    if (index < 0 || index > 21) return;
    const u32 bits_before = gpio_in_;
    if (level) gpio_in_ |= (1u << index);
    else gpio_in_ &= ~(1u << index);
    if (index == 1 && !level && (bits_before & 0x0002u)) {
        // GPI1 is asserted low (datasheet 11.5.2).
        gp_sts_ |= kGpGpiSts;
        update_sci();
        refresh_smi();
        if (power_state_ != PowerState::on && (gp_en_ & kGpGpiEn)) trigger_resume();
        if ((pm_cfg32(0x58) & kDevActBrldPme) != 0) burst_event(-1);
    }
}

bool Piix4::gpi(int index) const {
    if (index < 0 || index > 21) return false;
    return (gpio_in_ & (1u << index)) != 0;
}

bool Piix4::gpo(int index) const {
    if (index < 0 || index > 30) return false;
    return (gpio_out_ & (1u << index)) != 0;
}

// ---------------------------------------------------------------------------
// Device monitor I/O ranges
// ---------------------------------------------------------------------------

void Piix4::notify_io(u16 port, bool write, u8 value) {
    // Shadow the IDE drive select bit used by device monitors 0-3.
    if (write && port == 0x1f6) ide_drv_[0] = u8((value >> 4) & 1);
    if (write && port == 0x176) ide_drv_[1] = u8((value >> 4) & 1);

    const u32 acta = pm_cfg32(0x54);
    const u32 actb = pm_cfg32(0x58);
    if (dev_ctl_ == 0 && acta == 0 && actb == 0) return;

    for (int dev = 0; dev < 14; ++dev) {
        bool match = false;
        switch (dev) {
        case 0:
            match = ((port >= 0x1f0 && port <= 0x1f7) || port == 0x3f6) && ide_drv_[0] == 0;
            break;
        case 1:
            match = ((port >= 0x1f0 && port <= 0x1f7) || port == 0x3f6) && ide_drv_[0] == 1;
            break;
        case 2:
            match = ((port >= 0x170 && port <= 0x177) || port == 0x376) && ide_drv_[1] == 0;
            break;
        case 3:
            match = ((port >= 0x170 && port <= 0x177) || port == 0x376) && ide_drv_[1] == 1;
            break;
        case 4: {
            const u32 r = pm_cfg32(0x5c);
            // MIDI_SEL is 2 bits: 00=300,01=310,10=320,11=330.
            const u16 midi_base = u16(0x300 + (((r >> 1) & 3) * 0x10));
            const bool midi = (r & 0x01) && port >= midi_base && port <= midi_base + 3;
            const bool game = (r & 0x10) && port >= 0x200 && port <= 0x207;
            const bool sb = (r & 0x08) &&
                            ((port >= 0x220 && port <= 0x22f) || (port >= 0x230 && port <= 0x233) ||
                             (port >= 0x240 && port <= 0x24f) || (port >= 0x250 && port <= 0x253) ||
                             (port >= 0x260 && port <= 0x26f) || (port >= 0x270 && port <= 0x273) ||
                             (port >= 0x280 && port <= 0x28f) || (port >= 0x290 && port <= 0x293) ||
                             (port >= 0x388 && port <= 0x38b));
            const bool mss = (r & 0x80) &&
                             ((port >= 0x530 && port <= 0x537) || (port >= 0x604 && port <= 0x60b) ||
                              (port >= 0xe80 && port <= 0xe87) || (port >= 0xf40 && port <= 0xf47));
            match = midi || game || sb || mss;
            break;
        }
        case 5: {
            const u32 r50 = pm_cfg32(0x50);
            const u32 r60 = pm_cfg32(0x60);
            if (r50 & 0x1000) {
                if (r60 & 0x10000000u)
                    match = (port >= 0x370 && port <= 0x375) || port == 0x377;
                else
                    match = (port >= 0x3f0 && port <= 0x3f5) || port == 0x3f7;
            }
            break;
        }
        case 6: case 7: {
            const u32 r50 = pm_cfg32(0x50);
            const u32 r64 = pm_cfg32(0x64);
            const u32 en = dev == 6 ? 0x4000u : 0x10000u;
            const u32 sel = dev == 6 ? ((r64 >> 24) & 7) : ((r64 >> 28) & 7);
            if (r50 & en) {
                static constexpr u16 bases[8] = {0x3f8, 0x2f8, 0x220, 0x228,
                                                 0x238, 0x2e8, 0x338, 0x3e8};
                const u16 b = bases[sel];
                match = port >= b && port <= b + 7;
            }
            break;
        }
        case 8: {
            const u32 r50 = pm_cfg32(0x50);
            const u32 r60 = pm_cfg32(0x60);
            if (r50 & 0x40000u) {
                static constexpr u16 bases[4] = {0x3bc, 0x378, 0x278, 0x000};
                const u16 b = bases[(r60 >> 25) & 3];
                if (b) match = port >= b && port <= b + 3;
            }
            break;
        }
        case 9: case 10: {
            const u32 reg = dev == 9 ? pm_cfg32(0x60) : pm_cfg32(0x64);
            if (reg & 0x00200000u) {
                const u16 base = u16(reg & 0xffff);
                const u16 mask = u16((reg >> 16) & 0x0f);
                match = (port & ~mask) == (base & ~mask) && (port & 0xffff) != 0;
            }
            break;
        }
        case 11: {
            const u32 r5c = pm_cfg32(0x5c);
            match = ((r5c & 0x10000000u) && ((port == 0x60) || (port == 0x64))) ||
                    ((r5c & 0x04000000u) && port >= 0x3b0 && port <= 0x3df);
            break;
        }
        case 12: case 13: {
            const u32 reg = dev == 12 ? pm_cfg32(0x68) : pm_cfg32(0x70);
            if (reg & 0x00100000u) {
                const u16 base = u16(reg & 0xffff);
                const u16 mask = u16((reg >> 16) & 0x0f);
                match = (port & ~mask) == (base & ~mask) && (port & 0xffff) != 0;
            }
            break;
        }
        default:
            break;
        }
        if (!match) continue;
        const bool idle_en = dev < 12 && (dev_ctl_ & kDevCtlIdlBit(dev));
        const bool trap_en = (dev_ctl_ & kDevCtlTrpBit(dev)) != 0;
        if (trap_en) {
            device_trap(dev);
        } else {
            device_activity(dev);
        }
        if (idle_en && !trap_en) {
            // device_activity already reloaded the idle timer.
        }
    }
}

// ---------------------------------------------------------------------------
// PM I/O register file
// ---------------------------------------------------------------------------

void Piix4::set_pm_base(u16 base) { pm_base_ = base; }

u8 Piix4::pm_config_read8(u8 off) {
    if (off < 0x40 || off > 0x7f) return 0;
    // Reserved bytes read as 0 (datasheet 7.1.14-7.1.25).
    if (off == 0x53 || off == 0x6b || off == 0x73) return 0;
    return pm_cfg8(off);
}

void Piix4::pm_config_write8(u8 off, u8 value) {
    if (off < 0x40 || off > 0x7f) return;
    if (off == 0x53 || off == 0x6b || off == 0x73) return;
    if (off == 0x4b) {
        // CNTB bit 24 is VID_STS, R/WC; bits 31:25 read as 0.
        const u8 old = u8(pm_cfg_[0x4b - 0x40] & 0x01u);
        pm_cfg_[0x4b - 0x40] = u8(old & (value & 0x01u ? 0x00u : 0x01u));
        return;
    }
    pm_cfg_[std::size_t(off - 0x40)] = value;
}

u8 Piix4::pm_read(u16 port) {
    const u16 off = u16(port - pm_base_);
    switch (off) {
    case 0x00: return u8(pm_sts_);
    case 0x01: return u8(pm_sts_ >> 8);
    case 0x02: return u8(pm_en_);
    case 0x03: return u8(pm_en_ >> 8);
    case 0x04: return u8(pm_cnt_ & ~0x2000u); // SUS_EN is write-only
    case 0x05: return u8(pm_cnt_ >> 8);
    case 0x08: return u8(pm_tmr_);
    case 0x09: return u8(pm_tmr_ >> 8);
    case 0x0a: return u8(pm_tmr_ >> 16);
    case 0x0b: return 0; // PMTMR is 24 bits
    case 0x0c: return u8(gp_sts_);
    case 0x0d: return u8(gp_sts_ >> 8);
    case 0x0e: return u8(gp_en_);
    case 0x0f: return u8(gp_en_ >> 8);
    case 0x10: case 0x11: case 0x12: case 0x13:
        return u8(p_cntrl_ >> ((off - 0x10) * 8));
    case 0x14:
        // A read of LVL2 enters Stop Grant / Quick Start (datasheet 7.2.8).
        if (p_cntrl_ & kPCntrlCcEn) {
            clock_control_ = true;
            clock_level_ = 2;
            p_cntrl_ |= kPCntrlCcSts;
        }
        return 0;
    case 0x15:
        if (p_cntrl_ & kPCntrlCcEn) {
            clock_control_ = true;
            clock_level_ = 3;
            p_cntrl_ |= kPCntrlCcSts;
        }
        return 0;
    case 0x18: {
        u16 v = u16(glb_sts_ & u16(kGlbStsW1c));
        if (gp_sts_) v |= 0x0080;
        if (pm_sts_) v |= 0x0040;
        if (dev_sts_) v |= 0x0010;
        return u8(v);
    }
    case 0x19: {
        u16 v = u16(glb_sts_ & u16(kGlbStsW1c));
        if (gp_sts_) v |= 0x0080;
        if (pm_sts_) v |= 0x0040;
        if (dev_sts_) v |= 0x0010;
        return u8(v >> 8);
    }
    case 0x1c: case 0x1d: case 0x1e: case 0x1f:
        return u8(dev_sts_ >> ((off - 0x1c) * 8));
    case 0x20: return u8(glb_en_);
    case 0x21: return u8(glb_en_ >> 8);
    case 0x28: return u8(glb_ctl_ & ~kGlbCtlBiosRls);
    case 0x29: return u8(glb_ctl_ >> 8);
    case 0x2a: return u8(glb_ctl_ >> 16);
    case 0x2b: return u8(glb_ctl_ >> 24);
    case 0x2c: case 0x2d: case 0x2e: case 0x2f:
        return u8(dev_ctl_ >> ((off - 0x2c) * 8));
    case 0x30: return u8(gpio_in_);
    case 0x31: return u8(gpio_in_ >> 8);
    case 0x32: return u8(gpio_in_ >> 16);
    case 0x33: return 0;
    case 0x34: return u8(gpio_out_);
    case 0x35: return u8(gpio_out_ >> 8);
    case 0x36: return u8(gpio_out_ >> 16);
    case 0x37: return u8(gpio_out_ >> 24);
    default: return 0;
    }
}

void Piix4::pm_write(u16 port, u8 value) {
    const u16 off = u16(port - pm_base_);
    switch (off) {
    case 0x00:
        pm_sts_ &= u16(~(u16(value) & kPmStsW1c));
        update_sci();
        refresh_smi();
        break;
    case 0x01:
        pm_sts_ &= u16(~(u16(value) << 8));
        update_sci();
        refresh_smi();
        break;
    case 0x02:
        pm_en_ = u16((pm_en_ & 0xff00u) | (value & 0x21u));
        update_sci();
        refresh_smi();
        break;
    case 0x03:
        pm_en_ = u16((pm_en_ & 0x00ffu) | ((u16(value) & 0x05u) << 8));
        update_sci();
        refresh_smi();
        break;
    case 0x04: {
        const u16 old = pm_cnt_;
        pm_cnt_ = u16((pm_cnt_ & 0xff00u) | (value & 0x07u));
        if (value & 0x04) {
            // GBL_RLS: raise BIOS_STS and, when enabled, an SCI.
            glb_sts_ |= kGlbBiosSts;
            update_sci();
        }
        (void)old;
        update_sci();
        break;
    }
    case 0x05: {
        const u8 hi = u8(value & 0x3c); // SUS_TYP[2:0] + SUS_EN
        const bool suspend = (hi & 0x20) != 0;
        pm_cnt_ = u16((pm_cnt_ & 0x00ffu) | (u16(hi) << 8));
        if (suspend) enter_suspend();
        update_sci();
        refresh_smi();
        break;
    }
    case 0x08: case 0x09: case 0x0a: case 0x0b:
        break; // PMTMR is read-only
    case 0x0c:
        gp_sts_ &= u16(~(u16(value) & kGpStsW1c));
        update_sci();
        refresh_smi();
        break;
    case 0x0d:
        gp_sts_ &= u16(~(u16(value) << 8));
        update_sci();
        refresh_smi();
        break;
    case 0x0e:
        gp_en_ = u16((gp_en_ & 0xff00u) | (value & 0x01u));
        update_sci();
        refresh_smi();
        break;
    case 0x0f:
        gp_en_ = u16((gp_en_ & 0x00ffu) | ((u16(value) & 0x0fu) << 8));
        update_sci();
        refresh_smi();
        break;
    case 0x10:
        p_cntrl_ = (p_cntrl_ & 0xffffff00u) | (value & 0x1eu);
        update_sci();
        break;
    case 0x11:
        p_cntrl_ = (p_cntrl_ & 0xffff00ffu) | (u32(value) << 8);
        break;
    case 0x12:
        p_cntrl_ = (p_cntrl_ & 0xff00ffffu) | (u32(value) << 16);
        break;
    case 0x13:
        p_cntrl_ = (p_cntrl_ & 0x00ffffffu) | (u32(value) << 24);
        break;
    case 0x14: case 0x15:
        break; // writes have no effect
    case 0x18:
        glb_sts_ &= u16(~(u16(value) & kGlbStsW1c));
        refresh_smi();
        break;
    case 0x19:
        glb_sts_ &= u16(~(u16(value) << 8));
        refresh_smi();
        break;
    case 0x1c:
        dev_sts_ &= ~(u32(value) & 0x00000fffu);
        refresh_smi();
        break;
    case 0x1d:
        dev_sts_ &= ~((u32(value) & 0x000000ffu) << 8);
        refresh_smi();
        break;
    case 0x1e:
        dev_sts_ &= ~((u32(value) & 0x000000ffu) << 16);
        refresh_smi();
        break;
    case 0x1f:
        dev_sts_ &= ~((u32(value) & 0x0000003fu) << 24);
        refresh_smi();
        break;
    case 0x20:
        glb_en_ = u16((glb_en_ & 0xff00u) | (value & kGlbEnMask));
        if (value & 0x01) reload_global_standby();
        refresh_smi();
        break;
    case 0x21:
        glb_en_ = u16((glb_en_ & 0x00ffu) | ((u16(value) & 0x8du) << 8));
        if (value & 0x01) reload_global_standby();
        update_sci();
        refresh_smi();
        break;
    case 0x28: {
        const u32 before = glb_ctl_;
        glb_ctl_ = (glb_ctl_ & 0xffffff00u) | (value & 0x07u);
        glb_ctl_ &= ~kGlbCtlBiosRls;
        if (value & 0x02) {
            glb_sts_ |= kPmGblSts;
            update_sci();
        }
        if ((value & 0x01) && !(before & 0x01)) refresh_smi();
        if (((value & 0x01) == 0) && (before & 0x01)) smi_asserted_ = false;
        update_sci();
        break;
    }
    case 0x29:
        glb_ctl_ = (glb_ctl_ & 0xffff00ffu) | (u32(value) << 8);
        break;
    case 0x2a:
        glb_ctl_ = (glb_ctl_ & 0xff00ffffu) | (u32(value) << 16);
        if (value & 0x01) {
            // Writing EOS=1 releases SMI#; a still-pending event re-asserts it.
            smi_armed_ = true;
            smi_asserted_ = false;
            refresh_smi();
        }
        break;
    case 0x2b:
        glb_ctl_ = (glb_ctl_ & 0x00ffffffu) | (u32(value) << 24);
        break;
    case 0x2c:
        dev_ctl_ = (dev_ctl_ & 0xffffff00u) | value;
        dev_ctl_ &= kDevCtlMask;
        for (int d = 0; d < 12; ++d)
            if ((value & u8(kDevCtlIdlBit(d) & 0xffu)) && !idle_running_[std::size_t(d)])
                start_idle_timer(d);
        refresh_smi();
        break;
    case 0x2d:
        dev_ctl_ = (dev_ctl_ & 0xffff00ffu) | (u32(value) << 8);
        dev_ctl_ &= kDevCtlMask;
        for (int d = 0; d < 12; ++d) {
            if (d < 4) continue;
            if (d < 8 && (value & u8(kDevCtlIdlBit(d) >> 8)) && !idle_running_[std::size_t(d)])
                start_idle_timer(d);
        }
        refresh_smi();
        break;
    case 0x2e:
        dev_ctl_ = (dev_ctl_ & 0xff00ffffu) | (u32(value) << 16);
        dev_ctl_ &= kDevCtlMask;
        for (int d = 8; d < 12; ++d)
            if ((value & u8(kDevCtlIdlBit(d) >> 16)) && !idle_running_[std::size_t(d)])
                start_idle_timer(d);
        refresh_smi();
        break;
    case 0x2f:
        dev_ctl_ = (dev_ctl_ & 0x00ffffffu) | (u32(value) << 24);
        dev_ctl_ &= kDevCtlMask;
        refresh_smi();
        break;
    case 0x30: case 0x31: case 0x32: case 0x33:
        break; // GPIREG is read-only
    case 0x34:
        gpio_out_ = (gpio_out_ & 0xffffff00u) | value;
        break;
    case 0x35:
        gpio_out_ = (gpio_out_ & 0xffff00ffu) | (u32(value) << 8);
        break;
    case 0x36:
        gpio_out_ = (gpio_out_ & 0xff00ffffu) | (u32(value) << 16);
        break;
    case 0x37:
        gpio_out_ = (gpio_out_ & 0x00ffffffu) | (u32(value) << 24);
        break;
    default:
        break;
    }
}

// ---------------------------------------------------------------------------
// Configuration space (PCI function 0)
// ---------------------------------------------------------------------------

void Piix4::set_cfg_field(u8 off, u32 mask, u32 value) {
    u32 v = cfg32(off);
    v = (v & ~mask) | (value & mask);
    set_cfg32(off, v);
}

u8 Piix4::config_read8(u8 off) {
    switch (off) {
    case 0x04: return u8(cfg_[0x04] & 0x08u) | 0x07u; // PCICMD bits 2:0 wired 1
    case 0x05: return 0x00;
    case 0x06: return 0x80; // FBC = 1
    case 0x07: return u8(pcists_hi_ & 0x7au) | 0x02u; // DEVT = 01, FBC in byte 6
    case 0x0a: return (cfg_[0xb0] & 0x02u) ? 0x80u : 0x01u; // GENCFG positive decode
    case 0x0b: return 0x06;
    case 0x0e: return 0x80; // multifunction header
    case 0x4e: return u8(cfg_[0x4e] & 0xffu);
    case 0x4f: return u8(cfg_[0x4f] & 0x07u);
    case 0x60: case 0x61: case 0x62: case 0x63:
        return u8(cfg_[off] & 0x8fu);
    case 0x69: return u8(cfg_[0x69] & 0xfeu);
    case 0x6a: return u8(cfg_[0x6a] & 0x80u);
    case 0x6b: return u8(mstat_ >> 8);
    case 0x76: case 0x77: return u8(cfg_[off] & 0x87u);
    case 0x80: return u8(cfg_[0x80] & 0x7fu);
    case 0x82: return u8(cfg_[0x82] & 0x0fu);
    case 0x90: case 0x91: return cfg_[off];
    case 0x92: return u8(cfg_[0x92] & 0xc0u);
    case 0x93: return cfg_[0x93];
    case 0x94: return u8(cfg_[0x94] & 0xc0u);
    case 0x95: return cfg_[0x95];
    case 0xb0: return u8(cfg_[0xb0] & ~0x08u);
    case 0xb1: case 0xb2: case 0xb3: return cfg_[off];
    case 0xcb: return rtc_.rtc_config();
    case 0x08: return cfg_[0x08];
    default: return PciDevice::config_read8(off);
    }
}

u16 Piix4::config_read16(u8 off) {
    return u16(config_read8(off)) | (u16(config_read8(u8(off + 1))) << 8);
}

u32 Piix4::config_read32(u8 off) {
    u32 v = 0;
    for (int i = 0; i < 4; ++i) v |= u32(config_read8(u8(off + i))) << (8 * i);
    return v;
}

void Piix4::config_write8(u8 off, u8 value) {
    switch (off) {
    case 0x00: case 0x01: case 0x02: case 0x03:
    case 0x05: case 0x06: case 0x08: case 0x09: case 0x0a: case 0x0b:
    case 0x0e:
        return; // read-only
    case 0x04:
        cfg_[0x04] = u8((value & 0x08u) | 0x07u);
        return;
    case 0x07:
        pcists_hi_ &= u8(~(value & 0x78u));
        return;
    case 0x4c:
        cfg_[0x4c] = value;
        return;
    case 0x4d:
        cfg_[0x4d] = value;
        return;
    case 0x4e: case 0x4f: {
        u16 v = cfg16(0x4e);
        if (off == 0x4e) v = u16((v & 0xff00u) | value);
        else v = u16((v & 0x00ffu) | (u16(value) << 8));
        v &= 0x07ffu;
        set_cfg16(0x4e, v);
        drive_irq(12); // mouse function select
        return;
    }
    case 0x60: case 0x61: case 0x62: case 0x63:
        cfg_[off] = u8(value & 0x8fu);
        update_pirq_routing();
        return;
    case 0x64:
        cfg_[0x64] = value;
        return;
    case 0x69:
        cfg_[0x69] = u8(value & 0xfeu);
        return;
    case 0x6a:
        cfg_[0x6a] = u8(value & 0x80u);
        return;
    case 0x6b:
        mstat_ &= u16(~(u16(value & 0x80u) << 8));
        return;
    case 0x76: case 0x77:
        cfg_[off] = u8(value & 0x87u);
        return;
    case 0x80:
        cfg_[0x80] = u8(value & 0x7fu);
        return;
    case 0x82:
        cfg_[0x82] = u8(value & 0x0fu);
        return;
    case 0x90: case 0x91:
        cfg_[off] = value;
        return;
    case 0x92:
        cfg_[0x92] = u8(value & 0xc0u);
        return;
    case 0x93:
        cfg_[0x93] = value;
        return;
    case 0x94:
        cfg_[0x94] = u8(value & 0xc0u);
        return;
    case 0x95:
        cfg_[0x95] = value;
        return;
    case 0xb0: {
        const u8 old = cfg_[0xb0];
        cfg_[0xb0] = u8((value & ~0x08u) | 0x04u); // CONFIG1 = 1, CONFIG2 = 0
        if (((old ^ cfg_[0xb0]) & 0x20u) != 0) {
            const bool alt = (cfg_[0xb0] & 0x20u) != 0;
            dma_.set_alt_access(alt);
            pit_.set_alt_access(alt);
            pic_.set_alt_access(alt);
        }
        return;
    }
    case 0xb1: case 0xb2: case 0xb3:
        cfg_[off] = value;
        return;
    case 0xcb:
        rtc_.set_rtc_config(value); // bank enables / write-once lock bits
        cfg_[0xcb] = rtc_.rtc_config();
        return;
    default:
        if (off >= 0x40) cfg_[off] = value;
        return;
    }
}

void Piix4::config_write16(u8 off, u16 value) {
    config_write8(off, u8(value));
    config_write8(u8(off + 1), u8(value >> 8));
}

void Piix4::config_write32(u8 off, u32 value) {
    for (int i = 0; i < 4; ++i) config_write8(u8(off + i), u8(value >> (8 * i)));
}

void Piix4::configure_irqs(const AudioConfig& audio) {
    // PCI PIRQ routing is programmable; the reference board keeps the derived
    // defaults from the PCI configuration space.
    (void)audio;
}

// ---------------------------------------------------------------------------
// I/O space
// ---------------------------------------------------------------------------

u8 Piix4::read_rtc_port(u16 port) {
    // The internal RTC is enabled by RTCCFG bit 0, not by the X-Bus RTCCS#
    // chip select: the reference board's BIOS programs XBCS for the external
    // X-Bus devices only and still uses the internal RTC.
    switch (port) {
    case 0x70:
        return u8(rtc_index_ | (nmi_disabled_ ? 0x80u : 0x00u));
    case 0x71: case 0x72: case 0x73:
        return rtc_.io_read8(port);
    default:
        return 0xff;
    }
}

void Piix4::write_rtc_port(u16 port, u8 value) {
    if (port == 0x70) {
        rtc_index_ = u8(value & 0x7f);
        nmi_disabled_ = (value & 0x80) != 0;
        rtc_.io_write8(0x70, value);
        update_nmi();
        return;
    }
    if (port >= 0x71 && port <= 0x73) rtc_.io_write8(port, value);
}

u8 Piix4::read_keyboard_port(u16 port) {
    // The reference board's 8042 is on the internal ISA side, not behind the
    // X-Bus KBCCS# chip select, so XBCS bit 1 does not gate it.  (Award writes
    // XBCS = 0041h during POST and still talks to the controller.)
    u8 v;
    if (port == 0x60) {
        // A read of 60h clears the internally latched IRQ1 and IRQ12/M
        // signals (RIRQ, datasheet 4.2.7.1).  The 8042 itself deasserts the
        // line while the data register is read.
        latched_irq_ = 0;
        v = keyboard_.io_read8(0x60);
        last_reads_[3] = last_reads_[2];
        last_reads_[2] = last_reads_[1];
        last_reads_[1] = last_reads_[0];
        last_reads_[0] = v;
    } else {
        v = keyboard_.io_read8(port);
    }
    return v;
}

void Piix4::write_keyboard_port(u16 port, u8 value) {
    keyboard_.io_write8(port, value);
}

u8 Piix4::io_read8(u16 port) {
    switch (port) {
    case 0x60: return read_keyboard_port(0x60);
    case 0x61: return read_port61();
    case 0x62: case 0x66:
        return 0xff; // MCCS# (microcontroller) if enabled: no device responds
    case 0x63: case 0x65: case 0x67:
        if (cfg16(0x4e) & 0x0008u) return read_port61(); // port 61h alias
        return 0xff;
    case 0x64: return read_keyboard_port(0x64);
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
        return read_rtc_port(port);
    case 0x90: case 0x91: case 0x93: case 0x94: case 0x95: case 0x96:
    case 0x97: case 0x98: case 0x99: case 0x9a: case 0x9b: case 0x9c:
    case 0x9d: case 0x9e: case 0x9f:
        // IORT[DMAAC]=0 aliases 90-9F to the DMA page registers 80-8F.
        if ((cfg_[0x4c] & 0x80u) == 0) return dma_.io_read8(u16(port - 0x10));
        return 0xff;
    case 0x92:
        return u8(port92_ & 0x02u); // FAST_INIT always reads 0
    case 0xb2: return apmc_;
    case 0xb3: return apms_;
    case 0xcf9:
        return u8(prev_cf9_ & 0x02u); // RCPU cannot be read as 1
    case 0xf0:
        return 0xff; // CERR is write-only
    default:
        return 0xff;
    }
}

void Piix4::io_write8(u16 port, u8 value) {
    switch (port) {
    case 0x60: case 0x64:
        write_keyboard_port(port, value);
        return;
    case 0x61:
        write_port61(value);
        return;
    case 0x62: case 0x66:
        return;
    case 0x63: case 0x65: case 0x67:
        if (cfg16(0x4e) & 0x0008u) write_port61(value);
        return;
    case 0x70: case 0x71: case 0x72: case 0x73:
    case 0x74: case 0x75: case 0x76: case 0x77:
        write_rtc_port(port, value);
        return;
    case 0x90: case 0x91: case 0x93: case 0x94: case 0x95: case 0x96:
    case 0x97: case 0x98: case 0x99: case 0x9a: case 0x9b: case 0x9c:
    case 0x9d: case 0x9e: case 0x9f:
        if ((cfg_[0x4c] & 0x80u) == 0) dma_.io_write8(u16(port - 0x10), value);
        return;
    case 0x92: {
        if (std::getenv("OLDBOX_RESET_TRACE"))
            std::fprintf(stderr, "PIIX4 92h <- %02x pc=%04x:%04x\n", value, bus_.watch_cs(), bus_.watch_pc());
        const u8 old = port92_;
        port92_ = u8(value & 0x03u); // bits 7:2 are reserved and read 0
        if ((value & 0x01) && !(old & 0x01)) {
            if (reset_) reset_(false); // FAST_INIT: INIT, not a hard reset
        }
        update_a20();
        return;
    }
    case 0xb2:
        apmc_ = value;
        if (pm_cfg32(0x58) & kDevActApmcEn) {
            glb_sts_ |= kGlbApmSts;
            refresh_smi();
        }
        return;
    case 0xb3:
        apms_ = value;
        return;
    case 0xcf9:
        if (std::getenv("OLDBOX_RESET_TRACE"))
            std::fprintf(stderr, "PIIX4 cf9h <- %02x pc=%04x:%04x\n", value, bus_.watch_cs(), bus_.watch_pc());
        // RC (datasheet 4.2.7.4): a 0->1 transition of RCPU (bit 2)
        // initiates a reset; SRST (bit 1) selects hard vs soft reset.
        if ((value & 0x04) && !(prev_cf9_ & 0x04) && reset_)
            reset_((value & 0x02) != 0);
        prev_cf9_ = u8(value & 0x06u);
        return;
    case 0xf0:
        // CERR: assert IGNNE# (when FERR# is active) and negate IRQ13.
        if (ferr_) {
            ignne_ = true;
            pic_.set_line(13, false);
        }
        return;
    default:
        return;
    }
}

std::string Piix4::status() const {
    std::ostringstream o;
    const char* state = power_state_ == PowerState::on ? "on"
                      : power_state_ == PowerState::pos ? "POS"
                      : power_state_ == PowerState::str ? "STR" : "SOFF";
    o << "PIIX4 PMBASE=" << std::hex << pm_base_ << " PMSTS=" << pm_sts_
      << " GLBSTS=" << glb_sts_ << " DEVSTS=" << dev_sts_ << std::dec
      << " state=" << state
      << " PIC IRR=" << pic_.irr() << " ISR=" << pic_.isr() << " IMR=" << pic_.imr()
      << " A20=" << (a20_ ? "on" : "off");
    return o.str();
}

// ===========================================================================
// SMBus / power-management PCI function (device 7, function 3)
// ===========================================================================

SmbusPci::SmbusPci(Bus& bus, Smbus& smbus, Piix4* piix4)
    : PciDevice(0x8086, 0x7113, 0x06, 0x80, 0x00, 0x02), bus_(bus), smbus_(smbus),
      pm_io_(piix4 ? piix4->pm_io_device() : nullptr), piix4_(piix4) {
    set_name("82371EB PIIX4E SMBus");
    cfg_[0x06] = 0x80; cfg_[0x07] = 0x02; // PCISTS = 0280h
    cfg_[0x0e] = 0x00; // function 1..3 headers are type 0
    cfg_[0x3c] = 0x00;
    cfg_[0x3d] = 0x01; // INTPN = PIRQA#
    cfg_[0x40] = 0x01; // PMBA = 00000001h (bit 0 RTE hardwired 1)
    cfg_[0x41] = cfg_[0x42] = cfg_[0x43] = 0;
    cfg_[0x80] = 0x00; // PMREGMISC
    cfg_[0x90] = 0x01; // SMBBA = 00000001h
    cfg_[0x91] = cfg_[0x92] = cfg_[0x93] = 0;
    cfg_[0xd2] = 0x00; // SMBHSTCFG
    cfg_[0xd3] = 0x00;
    cfg_[0xd4] = cfg_[0xd5] = 0;
    cfg_[0xd6] = 0x00; // SMBREV
    if (piix4_) piix4_->set_smbus_irq9(false);
}

SmbusPci::~SmbusPci() {
    if (smbus_.base()) bus_.unmap_io(smbus_.base(), 0x10);
    if (pm_mapped_ && pm_io_) bus_.unmap_io(pm_base_, 0x40);
}

void SmbusPci::update_enabled() {
    enabled_ = (cfg_[0xd2] & 0x01u) != 0 && iose_;
    remap();
}

u8 SmbusPci::config_read8(u8 off) {
    switch (off) {
    case 0x04: return u8(cfg_[0x04] & 0x01u); // PCICMD: IOSE only
    case 0x05: return 0;
    case 0x06: return 0x80;
    case 0x07: return 0x02;
    case 0x3d: return 0x01;
    case 0x40: return u8((cfg_[0x40] & 0xc0u) | 0x01u);
    case 0x41: return cfg_[0x41];
    case 0x42: case 0x43: return 0;
    case 0x80: return u8(cfg_[0x80] & 0x01u);
    case 0x90: return u8((cfg_[0x90] & 0xf0u) | 0x01u);
    case 0x91: return cfg_[0x91];
    case 0x92: case 0x93: return 0;
    case 0xd2: return cfg_[0xd2];
    case 0xd3: case 0xd4: case 0xd5: return cfg_[off];
    case 0xd6: return 0; // SMBREV is read-only
    default:
        if (off >= 0x44 && off <= 0x7f && piix4_) return piix4_->pm_config_read8(off);
        return PciDevice::config_read8(off);
    }
}

u32 SmbusPci::config_read32(u8 off) {
    u32 v = 0;
    for (int i = 0; i < 4; ++i) v |= u32(config_read8(u8(off + i))) << (8 * i);
    return v;
}

void SmbusPci::config_write8(u8 off, u8 value) {
    switch (off) {
    case 0x04:
        cfg_[0x04] = u8(value & 0x01u);
        iose_ = (cfg_[0x04] & 0x01u) != 0;
        update_enabled();
        return;
    case 0x06: return;
    case 0x07: return;
    case 0x40:
        cfg_[0x40] = u8((value & 0xc0u) | 0x01u);
        remap_pm();
        return;
    case 0x41:
        cfg_[0x41] = value;
        remap_pm();
        return;
    case 0x42: case 0x43:
        return; // bits 31:16 hardwired 0
    case 0x80:
        cfg_[0x80] = u8(value & 0x01u);
        remap_pm();
        return;
    case 0x90:
        cfg_[0x90] = u8((value & 0xf0u) | 0x01u);
        remap();
        return;
    case 0x91:
        cfg_[0x91] = value;
        remap();
        return;
    case 0x92: case 0x93:
        return;
    case 0xd2: {
        cfg_[0xd2] = u8(value & 0x0fu);
        if (piix4_) piix4_->set_smbus_irq9(((cfg_[0xd2] >> 1) & 0x07u) == 4);
        update_enabled();
        return;
    }
    case 0xd3: case 0xd4: case 0xd5:
        cfg_[off] = value;
        smbus_.set_slave_config(cfg_[0xd3], cfg_[0xd4], cfg_[0xd5]);
        return;
    case 0xd6: return;
    default:
        if (off >= 0x44 && off <= 0x7f && piix4_) {
            piix4_->pm_config_write8(off, value);
            return;
        }
        cfg_[off] = value;
        return;
    }
}

void SmbusPci::config_write32(u8 off, u32 value) {
    for (int i = 0; i < 4; ++i) config_write8(u8(off + i), u8(value >> (8 * i)));
}

void SmbusPci::remap() {
    const u16 base = u16((cfg_[0x90] & 0xf0u) | (u16(cfg_[0x91]) << 8));
    const u16 target = enabled_ ? base : 0;
    if (std::getenv("OLDBOX_SMBUS_TRACE"))
        std::fprintf(stderr, "SMBBA -> %04x (enabled=%d)\n", unsigned(target), int(enabled_));
    if (smbus_.base() == target) return;
    if (smbus_.base()) bus_.unmap_io(smbus_.base(), 0x10);
    smbus_.set_base(target);
    if (target) bus_.map_io(target, 0x10, &smbus_, "PIIX4 SMBus");
}

void SmbusPci::remap_pm() {
    // PMBA bits 15:6 select the 64-byte PM register block; PMIOSE (PMREGMISC
    // bit 0) enables the decode (datasheet 7.1.10/7.1.26).
    const u16 base = u16((cfg_[0x40] & 0xc0u) | (u16(cfg_[0x41]) << 8));
    const bool enabled = (cfg_[0x80] & 0x01u) != 0 && base != 0;
    if (pm_mapped_ && (pm_base_ != base || !enabled)) {
        if (pm_io_) bus_.unmap_io(pm_base_, 0x40);
        pm_mapped_ = false;
    }
    pm_base_ = enabled ? base : 0;
    if (piix4_) piix4_->set_pm_base(pm_base_);
    if (enabled && !pm_mapped_ && pm_io_) {
        bus_.map_io(base, 0x40, pm_io_, "PIIX4 power management");
        pm_mapped_ = true;
    }
    if (std::getenv("OLDBOX_PM_TRACE"))
        std::fprintf(stderr, "PMBA -> %04x (enabled=%d)\n", unsigned(pm_base_), int(enabled));
}

void SmbusPci::pci_reset() {
    cfg_[0x04] = 0;
    iose_ = false;
    cfg_[0x40] = 0x01;
    cfg_[0x41] = cfg_[0x42] = cfg_[0x43] = 0;
    cfg_[0x80] = 0;
    cfg_[0x90] = 0x01;
    cfg_[0x91] = cfg_[0x92] = cfg_[0x93] = 0;
    for (int i = 0xd2; i <= 0xd5; ++i) cfg_[i] = 0;
    for (int i = 0x44; i <= 0x7f; ++i) {
        cfg_[i] = 0;
        if (piix4_) piix4_->pm_config_write8(u8(i), 0);
    }
    smbus_.set_slave_config(0, 0, 0);
    enabled_ = false;
    if (piix4_) piix4_->set_smbus_irq9(false);
    remap();
    remap_pm();
}

// ===========================================================================
// USB UHCI PCI function (device 7, function 2)
// ===========================================================================

UsbController::UsbController(Bus& bus, Piix4* piix4)
    : PciDevice(0x8086, 0x7112, 0x0c, 0x03, 0x00, 0x01), bus_(bus), piix4_(piix4), uhci_(bus, 48) {
    set_name("PIIX4 USB UHCI");
    set_bar(4, 32, true);
    cfg_[0x04] = 0x00;
    cfg_[0x06] = 0x80; cfg_[0x07] = 0x02; // PCISTS = 0280h
    cfg_[0x0e] = 0x00;
    cfg_[0x3d] = 0x04; // INTPN = PIRQD#
    cfg_[0x60] = 0x10; // SBRNUM: USB release 1.0
    cfg_[0xc0] = 0x00; cfg_[0xc1] = 0x20; // LEGSUP = 2000h (USBPIRQDEN)
    cfg_[0xff] = 0x00; // MISCSUP
    uhci_.set_irq_callback([this](bool level) {
        if (piix4_) piix4_->set_pirq(3, level); // USB interrupt is PIRQD#
    });
    uhci_.set_smi_callback([this]() {
        if (piix4_) piix4_->usb_legacy_smi();
    });
    uhci_.set_resume_callback([this]() {
        if (piix4_) piix4_->usb_resume_event();
    });
    apply_legacy();
}

UsbController::~UsbController() {
    if (mapped_ && base_) bus_.unmap_io(base_, 0x20);
}

void UsbController::apply_legacy() {
    const u16 legs = u16(cfg_[0xc0]) | (u16(cfg_[0xc1]) << 8);
    uhci_.set_legacy_routing((legs & 0x2000u) != 0, (legs & 0x0010u) != 0);
}

u32 UsbController::config_read32(u8 off) {
    switch (off) {
    case 0x04: return u32(cfg_[0x04] & 0x05u);
    case 0x60: return 0x10;
    case 0xc0: {
        u32 v = u32(cfg_[0xc0]) | (u32(cfg_[0xc1]) << 8);
        if (uhci_.usb_irq_status()) v |= 0x00001000u; // USBIRQS (RO)
        return v;
    }
    default: return PciDevice::config_read32(off);
    }
}

void UsbController::config_write32(u8 off, u32 value) {
    switch (off) {
    case 0x04:
        cfg_[0x04] = u8(value & 0x05u);
        iose_ = (value & 0x01u) != 0;
        remap();
        return;
    case 0x60: return; // SBRNUM RO
    case 0xc0:
        cfg_[0xc0] = u8(value);
        cfg_[0xc1] = u8(value >> 8);
        apply_legacy();
        return;
    case 0xff: return;
    default:
        PciDevice::config_write32(off, value);
        return;
    }
}

u8 UsbController::config_read8(u8 off) {
    switch (off) {
    case 0x04: return u8(cfg_[0x04] & 0x05u);
    case 0x05: return 0;
    case 0x60: return 0x10;
    case 0xc0: return cfg_[0xc0];
    case 0xc1: {
        u8 v = cfg_[0xc1];
        if (uhci_.usb_irq_status()) v |= 0x10; // USBIRQS (bit 12)
        return v;
    }
    case 0xff: return u8(cfg_[0xff] & 0x10u);
    default: return PciDevice::config_read8(off);
    }
}

void UsbController::config_write8(u8 off, u8 value) {
    switch (off) {
    case 0x04:
        cfg_[0x04] = u8(value & 0x05u);
        iose_ = (value & 0x01u) != 0;
        remap();
        return;
    case 0x05: return;
    case 0x60: return;
    case 0xc0:
        cfg_[0xc0] = value;
        apply_legacy();
        return;
    case 0xc1:
        cfg_[0xc1] = value;
        apply_legacy();
        return;
    case 0xff:
        cfg_[0xff] = u8(value & 0x10u);
        return;
    default:
        PciDevice::config_write8(off, value);
        return;
    }
}

void UsbController::on_bar_written(u8 index, u32 value, u32 size) {
    (void)value;
    (void)size;
    if (index == 4) remap();
}

void UsbController::remap() {
    const u16 bar_base = u16(bars_[4] & ~0x1fu);
    const u16 target = iose_ ? bar_base : 0;
    if (target == base_) return;
    if (mapped_ && base_) bus_.unmap_io(base_, 0x20);
    mapped_ = false;
    base_ = target;
    if (target) {
        bus_.map_io(target, 0x20, &uhci_, "PIIX4 USB UHCI");
        mapped_ = true;
    }
}

void UsbController::pci_reset() {
    iose_ = false;
    cfg_[0x04] = 0;
    bars_[4] = 0x1;
    for (int i = 0; i < 4; ++i) cfg_[0x10 + 4 * 4 + i] = u8(bars_[4] >> (8 * i));
    cfg_[0xc0] = 0x00;
    cfg_[0xc1] = 0x20;
    cfg_[0xff] = 0x00;
    uhci_.reset();
    apply_legacy();
    remap();
}

} // namespace oldbox
