#pragma once
#include "common.hpp"
#include "bus.hpp"
#include "cpu_exception.hpp"
#include <array>
#include <functional>
#include <deque>
#include <memory>

namespace oldbox {

class Cpu;
class CpuJit;

struct CpuJitStats {
    u64 blocks = 0;
    u64 instructions = 0;
    u64 x87 = 0;
};

enum : u32 {
    CF = 1u << 0,  PF = 1u << 2,  AF = 1u << 4,  ZF = 1u << 6,
    SF = 1u << 7,  TF = 1u << 8,  IF = 1u << 9,  DF = 1u << 10,
    OF = 1u << 11, IOPL = 3u << 12, NT = 1u << 14, RF = 1u << 16,
    VM = 1u << 17, AC = 1u << 18, VIF = 1u << 19, VIP = 1u << 20, ID = 1u << 21,
};

enum class CpuMode { real, protected_mode, virtual86 };
enum class SegReg : unsigned { es = 0, cs = 1, ss = 2, ds = 3, fs = 4, gs = 5 };

struct Segment {
    u16 selector = 0;
    u32 base = 0;
    u32 limit = 0xffff;
    u8 access = 0x93;
    u8 flags = 0;
    bool valid = true;
};

struct Descriptor {
    u32 base = 0;
    u32 limit = 0xffff;
    u8 access = 0;
    u8 flags = 0;
    // Gate/system-descriptor fields (unused for ordinary code/data segments).
    u32 offset = 0;
    u16 selector = 0;
    u8 param_count = 0;
};

struct FpuReg {
    long double value = 0.0L;
    bool empty = true;
    // An exact 80-bit guest representation from a data-transfer instruction.
    // The host value remains the approximation used by arithmetic operations.
    u8 ext80_valid = 0;
    u16 ext80_sign_exp = 0;
    u64 ext80_significand = 0;
};

struct CpuState {
    u32 gpr[8]{};       // eax, ecx, edx, ebx, esp, ebp, esi, edi
    u32 eip = 0;
    u32 eflags = 0x00000002;
    Segment seg[6];
    u32 cr0 = 0x60000010;
    u32 cr2 = 0;
    u32 cr3 = 0;
    u32 cr4 = 0;
    u32 dr[8]{};
    u32 gdtr_base = 0, gdtr_limit = 0;
    u32 idtr_base = 0, idtr_limit = 0;
    u16 ldtr = 0, tr = 0;
    u64 tsc = 0;
    u32 sysenter_cs = 0, sysenter_esp = 0, sysenter_eip = 0;
    u64 pat = 0x0007040600070406ull;
    u64 mtrr[16]{}; // MTRRphysBase0..7, MTRRphysMask0..7 at 0x200..0x20f
    u64 mtrrcap = 0x0000000000000508ull;
    u32 mtrrdef = 0x00000000;
    u32 mxcsr = 0x1f80;
    u32 saturating = 0;

    CpuMode mode = CpuMode::real;
    bool halted = false;
    bool in_interrupt = false;
    bool nmi_pending = false;
    bool shutdown = false;
    bool smm = false;
    bool smi_pending = false;
    u32 smbase = 0x30000;

    // Slot 1 pin inputs and their latches (see the pin contract on Cpu).
    // The input levels survive a core reset: they are board driven.
    bool a20m = false;        // A20M#: mask physical address bit 20
    bool ignne = false;       // IGNNE#: ignore numeric error
    bool stpclk = false;      // STPCLK#: Stop-Grant state
    bool init_pending = false;   // INIT# assertion awaiting the safe point
    bool reset_pending = false;  // RESET# assertion awaiting the safe point

    u64 instructions = 0;
    u64 cycles = 0;
    u64 voodoo_writes = 0;
    u64 io_reads = 0;
    u64 io_writes = 0;

    FpuReg fpu[8];
    u64 mmx[8]{};
    int fpu_top = 0;
    u16 fpu_control = 0x037f;
    u16 fpu_status = 0;
    u16 fpu_tag = 0xffff;
    u32 fpu_last_ip = 0;
    u16 fpu_last_cs = 0;
    u16 fpu_last_op = 0;
    bool fpu_invalid = false;
};

struct ModRm {
    u8 raw = 0;
    u8 mod = 0, reg_field = 0, rm = 0;
    bool is_register = false;
    int size = 4;
    int address_size = 4;
    u32 offset = 0;
    u32 linear = 0;
    SegReg segment = SegReg::ds;
    // True when the effective address uses ESP as its base.  POP r/m must
    // compute such an address *after* the stack pointer is incremented
    // (Intel SDM Vol. 2B, POP): Windows 95's KRNL386 relies on it for
    // "pop [esp+8]" while it rewrites a far-return frame.
    bool esp_base = false;
};

class Cpu {
    friend class StateCodec;
public:
    Cpu(Bus& bus, u32 mhz, bool deschutes = false);
    ~Cpu();

    void reset();
    void step();
    void set_jit_enabled(bool enabled) { jit_enabled_ = enabled; }
    [[nodiscard]] bool try_jit_block(u64 deadline, u64 instruction_limit = 0);
    // For Machine's uninterrupted CPU phase. False means the next
    // instruction needs step(), even if earlier blocks in this call retired.
    // True returns control to Machine's scheduling checks.
    [[nodiscard]] bool try_jit_slice(u64 deadline, u64 instruction_limit = 0);
    [[nodiscard]] CpuJitStats jit_stats() const { return jit_stats_; }
    void run_cycles(u64 cycles);

    // ---- Slot 1 / S.E.C. processor interface --------------------------------
    // The public entry points of the CPU model are the pins of the Slot 1
    // connector (Intel 24333503, Appendix A.1, and Table 34 "Input Signals").
    // On the reference board the PIIX4E drives them through the 74F244
    // buffer, the ICS 9250 clock generator supplies BCLK/PICCLK, and the
    // Machine performs the board-level actions (init()/hard_reset()) when a
    // latched pin is serviced at a safe point.
    //
    // LINT0/INTR: level input from the PIIX4 PIC (virtual-wire mode).  The
    // PIC refreshes it whenever a request line, the IMR or an EOI changes;
    // caching the level lets the interpreter skip the acknowledge cycle on
    // every instruction.
    void drive_intr(bool level) {
        irq_line_ = level;
        irq_line_known_ = true;
    }
    // LINT1/NMI: edge input; each assertion is latched exactly once (the
    // PIIX4 NMI logic invokes the callback on the rising edge of the level).
    void pulse_nmi() { state_.nmi_pending = true; }
    // SMI#: assertion is latched and enters SMM at an instruction boundary.
    void assert_smi() { state_.smi_pending = true; }
    // INIT#: soft reset — restart at F000:FFF0 while DRAM, CMOS and the
    // chipset keep their state.  Latched; Machine::init() services it.
    void assert_init() { state_.init_pending = true; }
    // RESET#: full processor reset (the PIIX4 CF9h RCPU path and the reset
    // button).  Latched; Machine::hard_reset() services it — on the board
    // RESET# also resets the chipset, which is not CPU state.
    void assert_reset() { state_.reset_pending = true; }
    // A20M#: asserted masks physical address bit 20 for processor accesses
    // (8086 wraparound emulation; only meaningful in real mode).  The mask
    // is applied below the CPU, so DMA bus masters are unaffected exactly
    // as on the board.
    void drive_a20m(bool asserted);
    // IGNNE#: ignore numeric error.  Paired with the FERR# output through
    // the PIIX4 coprocessor-error function (XBCS bit 5, port F0h CERR).
    // Stored as pin state; #MF delivery itself is a documented CPU gap
    // (docs/cpu.md).
    void drive_ignne(bool asserted) { state_.ignne = asserted; }
    // STPCLK#: Stop-Grant — the core clock stops while the bus and APIC
    // units keep running.  Interrupts are recognised and serviced while the
    // pin is asserted; execution resumes when it is deasserted.
    void drive_stpclk(bool asserted) { state_.stpclk = asserted; }
    // FLUSH#: write back all modified lines and invalidate the internal
    // caches.  There is no cache model, so the observable effect is a full
    // TLB invalidation.
    void assert_flush() { flush_tlb(); }
    // APIC bus interrupt message (PICD[1:0] serial delivery): a vector
    // handed to the local APIC's interrupt queue (IPIs from Machine's
    // LocalApic block).
    void apic_bus_message(int vector) { apic_vectors_.push_back(vector); }
    // Interrupt-acknowledge cycle: after accepting INTR the processor issues
    // the two INTA host-bus transactions; the PIIX4 forwards them to the PIC
    // and returns the vector (negative when the request vanished).
    using IntaCycle = std::function<int()>;
    void set_inta_cycle(IntaCycle ack) { irq_ack_ = std::move(ack); }
    // FERR# output: asserted while an unmasked x87 exception is pending in
    // the status word (387 ERROR# compatibility; PIIX4 turns it into IRQ13).
    [[nodiscard]] bool ferr() const { return (state_.fpu_status & ~state_.fpu_control & 0x3fu) != 0; }
    // Pin observers (state save/tests).
    [[nodiscard]] bool a20m() const { return state_.a20m; }
    [[nodiscard]] bool ignne() const { return state_.ignne; }
    [[nodiscard]] bool stop_grant() const { return state_.stpclk; }

    // ---- diagnostics and test helpers (not board-visible signals) ----------
    void inject_machine_check(u32 bank, u64 status, u64 address = 0);
    [[nodiscard]] u64 mc_status(u32 bank) const { return bank < mc_status_.size() ? mc_status_[bank] : 0; }
    [[nodiscard]] u64 mcg_status() const { return mcg_status_; }
    [[nodiscard]] u64 perf_counter(int i) const { return (i >= 0 && i < 2) ? perf_[i] : 0; }
    [[nodiscard]] u64 decode_cache_hits() const { return decode_cache_hits_; }
    [[nodiscard]] bool can_read_descriptor_directly(u32 base, u16 selector) const {
        return descriptor_ram(base, selector) != nullptr;
    }
    void enter_smm();
    void resume_smm();
    [[nodiscard]] bool in_smm() const { return state_.smm; }
    void set_trace(std::function<void(const CpuState&, u16)> cb) { trace_ = std::move(cb); }
    void set_control_trace(std::function<void(std::string)> cb) { control_trace_ = std::move(cb); }
    // The instruction currently being interpreted.  Unlike state().eip (which
    // points past the decoded opcode/operands after a bus cycle), this is the
    // address of the instruction that issued the access.
    [[nodiscard]] u16 current_instruction_cs() const { return opcode_cs_; }
    [[nodiscard]] u32 current_instruction_ip() const { return opcode_ip_; }
    // Called from the exception path before the CPU state is modified, so the
    // callback sees the faulting CS:IP, opcode and error code.
    using ExceptionHook = std::function<void(int vector, u32 error, u32 cs, u32 ip, u16 op)>;
    void set_exception_hook(ExceptionHook cb) { exception_hook_ = std::move(cb); }
    // Called for every software INT before it is delivered.
    using IntHook = std::function<void(int vector, u16 ax, u32 cs, u32 ip)>;
    void set_int_hook(IntHook cb) { int_hook_ = std::move(cb); }
    void set_memory_logging(bool v) { memory_logging_ = v; }

    [[nodiscard]] CpuState& state() { return state_; }
    [[nodiscard]] const CpuState& state() const { return state_; }
    [[nodiscard]] Bus& bus() { return bus_; }
    [[nodiscard]] bool halted() const { return state_.halted; }
    [[nodiscard]] u64 instruction_count() const { return state_.instructions; }
    [[nodiscard]] std::array<u32, 64> recent_pcs() const { return pc_ring_; }
    [[nodiscard]] u32 recent_pc_pos() const { return pc_ring_pos_; }
    [[nodiscard]] u32 mhz() const { return mhz_; }
    // TSC ticks at the CPU's nominal clock even when the interpreter
    // schedules guest instructions at a lower rate for host performance.
    void set_tsc_mhz(u32 mhz) {
        tsc_mhz_ = mhz ? mhz : mhz_;
        tsc_scale_ = mhz_ ? ((u64(tsc_mhz_) << 32) / mhz_) : 0;
    }
    [[nodiscard]] u32 tsc_mhz() const { return tsc_mhz_; }
    // Live scheduler clock change: instruction costs stay in cycles, and the
    // TSC keeps ticking at the nominal CPU frequency.
    void set_sched_mhz(u32 mhz) {
        mhz_ = mhz ? mhz : 1;
        tsc_scale_ = tsc_mhz_ ? ((u64(tsc_mhz_) << 32) / mhz_) : 0;
    }
    void advance_tsc(u64 cycles);
    void set_deschutes(bool v) { deschutes_ = v; }
    [[nodiscard]] bool deschutes() const { return deschutes_; }

    [[nodiscard]] u32 reg(int i) const { return state_.gpr[i]; }
    [[nodiscard]] u32 reg16(int i) const { return state_.gpr[i] & 0xffff; }
    [[nodiscard]] u8 reg8(int i) const {
        if (i < 4) return u8(state_.gpr[i]);
        return u8(state_.gpr[i - 4] >> 8);
    }
    void set_reg(int i, u32 v) { state_.gpr[i] = v; }
    void set_reg16(int i, u16 v) { state_.gpr[i] = (state_.gpr[i] & 0xffff0000u) | v; }
    void set_reg8(int i, u8 v) {
        if (i < 4) state_.gpr[i] = (state_.gpr[i] & 0xffffff00u) | v;
        else state_.gpr[i - 4] = (state_.gpr[i - 4] & 0xffff00ffu) | (u32(v) << 8);
    }

    [[nodiscard]] u8 read_linear8(u32 addr);
    [[nodiscard]] u16 read_linear16(u32 addr);
    [[nodiscard]] u32 read_linear32(u32 addr);
    void write_linear8(u32 addr, u8 v);
    void write_linear16(u32 addr, u16 v);
    void write_linear32(u32 addr, u32 v);
    [[nodiscard]] u8 read_physical8(u32 addr) { return bus_.read8(addr); }
    // Paging fast path: the TLB hit is by far the most common case and is
    // small enough to inline into every guest load/store.  A miss falls back
    // to the page-table walk in translate_slow().
    [[nodiscard]] u32 translate(u32 linear, bool write, bool supervisor = false) {
        if (!(state_.cr0 & 0x80000000u)) return linear;
        const u32 page = (linear >> 12) & 0x3ff;
        // CR3 changes invalidate non-global entries; including it in the tag
        // both aliases unrelated pages (bitwise OR) and defeats PGE.
        const u32 tag = linear >> 12;
        const u32 flags = tlb_flags_[page];
        const bool user = !supervisor && cpl() == 3;
        if (flags && tlb_tag_[page] == tag) [[likely]] {
            if (write && !(flags & 2) && (user || (state_.cr0 & 0x10000u))) {
                state_.cr2 = linear;
                throw CpuException{14, u32(3 | (user ? 4 : 0)), true};
            }
            if (user && !(flags & 4)) {
                state_.cr2 = linear;
                throw CpuException{14, u32(5 | (write ? 2 : 0)), true};
            }
            // Keep the original leaf even for a global entry surviving CR3.
            if (write && !(flags & 16u)) {
                bus_.write32(tlb_leaf_[page], bus_.read32(tlb_leaf_[page]) | 0x40u);
                tlb_flags_[page] |= 16u;
            }
            return tlb_phys_[page] | (linear & 0xfffu);
        }
        return translate_slow(linear, write, supervisor);
    }
    void flush_tlb(bool preserve_global = false);
    void invalidate_tlb_page(u32 linear);
    [[nodiscard]] u32 translate_slow(u32 linear, bool write, bool supervisor);

    void raise_exception(int vector, u32 error = 0, bool has_error = false);
    void deliver_interrupt(int vector, bool software = false);
    [[nodiscard]] u32 get_flag(u32 f) const { return state_.eflags & f; }
    void set_flag(u32 f, bool v) { if (v) state_.eflags |= f; else state_.eflags &= ~f; }

    // Used by the FPU and CPU tests.
    void fpu_push(long double v);
    long double fpu_pop(bool& empty);
    [[nodiscard]] long double fpu_st(int i) const;
    void fpu_set_st(int i, long double v);
    void fpu_update_tag();

    [[nodiscard]] bool in_protected_mode() const { return state_.mode == CpuMode::protected_mode; }
    [[nodiscard]] bool in_virtual86_mode() const { return state_.mode == CpuMode::virtual86; }
    [[nodiscard]] u16 cs_selector() const { return state_.seg[1].selector; }
    [[nodiscard]] int cpl() const {
        // CPL is architecturally fixed at 3 in virtual-8086 mode and at 0 in
        // real mode; the low bits of an 8086-style selector are not a
        // privilege level there.  In protected mode the CPL is the DPL cached
        // in the CS descriptor at load time — a CS loaded in real mode caches
        // DPL 0, so right after MOV CR0 (PE=1) the CPL is still 0 until the
        // first far transfer reloads CS.  During an interrupt frame setup the
        // privilege change is already effective before CS is loaded, so a
        // temporary override is used.
        if (cpl_override_ >= 0) return cpl_override_;
        if (state_.mode == CpuMode::virtual86) return 3;
        if (state_.mode == CpuMode::real) return 0;
        return (state_.seg[unsigned(SegReg::cs)].access >> 5) & 3;
    }
    [[nodiscard]] bool io_allowed(u16 port);
    [[nodiscard]] bool interrupts_enabled() const;

    // Diagnostics: last decoded instruction and interrupt vector for tests.
    [[nodiscard]] u32 last_interrupt() const { return last_interrupt_; }
    [[nodiscard]] u32 last_opcode() const { return last_opcode_; }
    [[nodiscard]] u32 last_exception_error() const { return last_exception_error_; }
    [[nodiscard]] int last_exception_vector() const { return last_exception_vector_; }
    [[nodiscard]] int last_delivery_size() const { return last_delivery_size_; }
    [[nodiscard]] bool irq_line() const { return irq_line_; }
    [[nodiscard]] bool irq_line_known() const { return irq_line_known_; }
    [[nodiscard]] u32 ldt_base() const { return ldt_base_; }
    [[nodiscard]] u32 ldt_limit() const { return ldt_limit_; }
    [[nodiscard]] u32 tr_base() const { return tr_base_; }
    [[nodiscard]] u32 tr_limit() const { return tr_limit_; }
    [[nodiscard]] bool tr_32bit() const { return tr_32bit_; }
    void clear_last_exception() { last_exception_vector_ = -1; last_exception_error_ = 0; }

private:
    friend class X87;
    Bus& bus_;
    u32 mhz_;
    u32 tsc_mhz_ = 0;
    u64 tsc_scale_ = 0; // 32.32 fixed-point TSC ticks per scheduler tick
    u64 tsc_frac_ = 0;
    bool deschutes_ = false;
    CpuState state_{};
    CpuState smm_saved_{};
    u32 smm_saved_ldt_base_ = 0, smm_saved_ldt_limit_ = 0;
    u32 smm_saved_tr_base_ = 0, smm_saved_tr_limit_ = 0;
    u16 smm_saved_tr_selector_ = 0;
    bool smm_saved_tr_32bit_ = true;
    std::deque<int> apic_vectors_;
    std::array<u32, 64> pc_ring_{};
    u32 pc_ring_pos_ = 0;
    u32 ldt_base_ = 0, ldt_limit_ = 0;
    u32 tr_base_ = 0, tr_limit_ = 0;
    u16 tr_selector_ = 0;
    bool tr_32bit_ = true;
    u32 apic_base_ = 0xfee00000;
    std::array<u64, 0x400> msr_{};
    std::array<u64, 4> perf_{};
    u64 mcg_status_ = 0;
    std::array<u64, 5> mc_ctl_{};
    std::array<u64, 5> mc_status_{};
    std::array<u64, 5> mc_addr_{};
    std::array<u64, 5> mc_misc_{};
    IntaCycle irq_ack_;
    bool irq_line_ = false;
    bool irq_line_known_ = false; // false: standalone CPU tests poll irq_ack_ every instruction
    std::function<void(std::string)> control_trace_;
    ExceptionHook exception_hook_;
    IntHook int_hook_;
    std::function<void(const CpuState&, u16)> trace_;
    bool memory_logging_ = false;
    bool ss_inhibit_ = false;
    bool sti_inhibit_ = false;
    int cpl_override_ = -1;
    bool debug_suppress_ = false;
    u32 debug_pending_ = 0;
    u32 last_interrupt_ = 0;
    u32 last_opcode_ = 0;
    u32 last_exception_error_ = 0;
    int last_exception_vector_ = -1;
    int last_delivery_size_ = 4;

    // Precise faults: the register image as it stood when the current
    // instruction began.  step() puts it back before delivering a fault the
    // instruction itself raised, so a handler that removes the cause returns
    // to an instruction that has had no effect.  CR2, the debug registers and
    // the page-table A/D bits are not part of the image.
    struct RestartImage {
        u32 gpr[8];
        u32 eip;
        u32 eflags;
        Segment seg[6];
        CpuMode mode;
    };
    RestartImage restart_image_{};
    void save_restart_image();

    // Prefixes for the current instruction.
    bool opsize32_ = false;
    bool addrsize32_ = false;
    bool opsize_prefix_seen_ = false;
    bool addrsize_prefix_seen_ = false;
    bool rep_ = false;
    bool repne_ = false;
    bool lock_ = false;
    std::optional<SegReg> seg_override_;

    // Decoder state.
    u32 opcode_ip_ = 0;
    u16 opcode_cs_ = 0;
    unsigned instruction_bytes_ = 0;
    int cycles_ = 0;
    // Only static instruction fields, validated against CS.D and live RAM
    // before use. No address translations or host pointers survive a step.
    enum class DecodedOp : u8 { ordinary, alu, test, store, load, lea, jcc, mov_imm, incdec };
    struct DecodedInstruction {
        u64 encoding = 1; // empty entry cannot match under a zero mask
        u64 byte_mask = 0;
        u32 literal = 0;
        u8 length = 0;
        u8 opcode = 0;
        DecodedOp op = DecodedOp::ordinary;
        u8 size = 0;
        u8 mod = 0;
        u8 reg = 0;
        u8 rm = 0;
        u8 base = 8;  // no base
        u8 index = 4; // no index
        u8 scale = 0;
        u8 segment = u8(SegReg::ds);
        bool cs32 = false;
    };
    static_assert(sizeof(DecodedInstruction) == 32);
    friend class CpuJit;
    [[nodiscard]] bool try_jit_blocks(u64 deadline, u64 instruction_limit, unsigned block_limit);
    struct JitDeleter { void operator()(CpuJit* jit) const; };
    std::unique_ptr<CpuJit, JitDeleter> jit_;
    CpuJitStats jit_stats_;
    bool jit_enabled_ = true;
    // Shared physical stack mutations. The public helpers refresh the tag
    // immediately; native x87 blocks refresh it after their retired prefix.
    [[nodiscard]] const FpuReg& fpu_st_register(int i) const {
        return state_.fpu[(state_.fpu_top + i) & 7];
    }
    void fpu_push_without_tag(FpuReg r) {
        state_.fpu_top = (state_.fpu_top - 1) & 7;
        fpu_set_st_without_tag(0, r);
    }
    void fpu_push_without_tag(long double v) { fpu_push_without_tag(FpuReg{v, false}); }
    void fpu_push(FpuReg r) {
        fpu_push_without_tag(r);
        fpu_update_tag();
    }
    void fpu_set_st(int i, FpuReg r) {
        fpu_set_st_without_tag(i, r);
        fpu_update_tag();
    }
    long double fpu_pop_without_tag(bool& empty) {
        auto& r = state_.fpu[state_.fpu_top];
        empty = r.empty;
        const long double v = r.value;
        r.empty = true;
        state_.fpu_top = (state_.fpu_top + 1) & 7;
        return v;
    }
    void fpu_set_st_without_tag(int i, FpuReg r) {
        r.empty = false;
        state_.fpu[(state_.fpu_top + i) & 7] = r;
    }
    void fpu_set_st_without_tag(int i, long double v) { fpu_set_st_without_tag(i, FpuReg{v, false}); }
    using NativeX87 = bool (*)(Cpu*, u32 ip, u32 opcode, u8* ram) noexcept;
    static NativeX87 native_x87(u8 opcode, u8 modrm);
    template<u8 Opcode, u8 Kind, bool Memory>
    static bool run_native_x87(Cpu* cpu, u32 ip, u32 opcode, u8* ram) noexcept;

    std::array<DecodedInstruction, 4096> decode_cache_{};
    u64 decode_cache_hits_ = 0;
    static void decode_ram_modrm(const u8* code, DecodedInstruction& decoded);
    static DecodedInstruction decode_ram_instruction(const u8* code, bool cs32);
    enum class InstructionResult : u8 { completed, invalid_opcode };
    [[nodiscard]] InstructionResult execute_instruction();
    void execute_decoded(const DecodedInstruction& entry);
    [[nodiscard]] InstructionResult execute_opcode(u8 op);
    [[nodiscard]] bool lookup_fetch_address(u32 linear, u32& phys) const;
    template<u32 Size>
    [[nodiscard]] const u8* lookup_code_ram(u32 off, u32 limit) const;
    template<u32 Size>
    [[nodiscard]] const u8* try_fetch_ram();
    u8 fetch8();
    u16 fetch16();
    u32 fetch32();
    u16 fetch_imm16();
    u32 fetch_imm();
    i32 fetch_simm();
    void clear_prefixes();
    u8 default_operand_size() const;
    u8 default_address_size() const;
    int opsize() const { return opsize32_ ? 4 : 2; }

    ModRm decode_modrm(int operand_size, bool check_limit = true);
    friend struct CpuModRmProbe;
    [[nodiscard]] const u8* lookup_modrm_ram() const;
    template<bool FromRam>
    ModRm decode_modrm_raw(int operand_size, bool check_limit, const u8* code);
    void resolve_modrm_segment(ModRm& m, SegReg segment, bool check_limit);
    void execute_alu_modrm(u8 opcode, int size, const ModRm& m);
    u32 modrm_offset_16(u8 rm);
    [[nodiscard]] u32 seg_base(SegReg s) const { return state_.seg[unsigned(s)].base; }
    [[nodiscard]] u32 seg_limit(SegReg s) const { return state_.seg[unsigned(s)].limit; }
    [[nodiscard]] u32 offset_mask(int address_size) const;
    [[nodiscard]] u32 near_ip(u32 v) const;
    [[nodiscard]] u32 loop_ip(u32 v) const;
    [[nodiscard]] bool stack32() const {
        return state_.mode == CpuMode::protected_mode && (state_.seg[unsigned(SegReg::ss)].flags & 0x40) != 0;
    }
    [[nodiscard]] u32 stack_pointer() const;
    void set_stack_pointer(u32 v);
    void push16(u16 v);
    void push32(u32 v);
    u16 pop16();
    u32 pop32();
    void push_value(u32 v, int size);
    u32 pop_value(int size);
    [[nodiscard]] u32 read_rm(const ModRm& m, int size);
    void write_rm(const ModRm& m, u32 v, int size);
    friend struct CpuRamProbe;
    [[nodiscard]] u8* lookup_operand_ram(u32 offset, u32 size, SegReg seg, bool write) const noexcept;
    [[nodiscard]] u32 read_mem(u32 offset, int size, SegReg seg);
    void write_mem(u32 offset, u32 v, int size, SegReg seg);
    [[nodiscard]] u32 read_reg_field(const ModRm& m, int size);
    void write_reg_field(const ModRm& m, u32 v, int size);
    [[nodiscard]] u32 read_reg_index(int index, int size);
    void write_reg_index(int index, u32 v, int size);

    [[nodiscard]] bool cond(int cc) const;
    void set_szp(u32 result, int size);
    void set_add(u32 a, u32 b, u32 result, int size, u32 carry = 0);
    void set_sub(u32 a, u32 b, u32 result, int size, u32 carry = 0);
    void set_logic(u32 result, int size);
    void set_incdec(u32 a, u32 result, int size, bool inc);
    [[nodiscard]] static bool parity(u8 v);
    [[nodiscard]] static u32 sign_bit(int size) { return size == 1 ? 0x80u : (size == 2 ? 0x8000u : 0x80000000u); }
    [[nodiscard]] static u32 size_mask(int size) { return size == 1 ? 0xffu : (size == 2 ? 0xffffu : 0xffffffffu); }

    void reset_segments_real();
    void update_mode_from_cr0();
    void load_segment(SegReg seg, u16 selector);
    void load_segment_raw(SegReg seg, u16 selector);
    void load_stack_segment(u16 selector, int cpl);
    void load_segment_8086(SegReg seg, u16 selector);
    void clear_inaccessible_data_segments(int new_cpl);
    void load_cs_far(u16 selector, u32 offset, int cpl_override = -1);
    void load_cs_far_raw(u16 selector, u32 offset, int cpl_override = -1);
    void load_cs_far_8086(u16 selector, u32 offset, bool wide);
    [[nodiscard]] const u8* descriptor_ram(u32 base, u16 selector) const;
    [[nodiscard]] Descriptor read_descriptor(u32 base, u16 selector);
    [[nodiscard]] Descriptor read_descriptor_checked(u16 selector);
    void set_descriptor_accessed(u16 selector);
    void do_far_transfer(u16 selector, u32 offset, bool call, int size);
    void do_call_gate(u16 gate_selector, const Descriptor& gate, u32 offset, bool call, int size);
    void do_task_switch(u16 tss_selector, bool call, bool interrupt, bool iret);
    void note_data_access(u32 linear, int size, bool write);
    void update_performance_counters(bool instruction, bool interrupt, u64 count = 1);
    [[nodiscard]] u32 debug_instruction_breakpoint() const;
    [[nodiscard]] u32 gdt_base() const { return state_.gdtr_base; }
    [[nodiscard]] u32 idt_base() const { return state_.idtr_base; }
    static bool segment_limit_fault(const Segment& sg, u32 offset, u32 size) noexcept {
        if (size == 0) size = 1;
        const bool code = (sg.access & 0x18) == 0x18;
        const bool data = (sg.access & 0x10) && !code;
        const u64 end = u64(offset) + size - 1;
        if (data && (sg.access & 0x04)) {
            const u32 max = (sg.flags & 0x40) ? 0xffffffffu : 0xffffu;
            return offset <= sg.limit || end > max;
        }
        return end > sg.limit;
    }
    void check_segment(SegReg s, u32 offset, u32 size, bool write);
    void exception_gp(u32 error = 0);
    void exception_ss(u32 error = 0);
    void handle_exception(int vector, u32 error, bool has_error);
    void do_iret(int size);
    void do_far_return(int size, u16 extra = 0);
    void do_far_call(u16 sel, u32 off, int size);
    void do_far_jump(u16 sel, u32 off);
    void software_interrupt(int vector);
    void do_cli();
    void do_sti();
    void v86_redirect_interrupt(u8 vector);
    [[nodiscard]] bool v86_redirect_bit(u8 vector);
    bool vme_policy_fault_ = false;
    [[nodiscard]] InstructionResult execute_one();
    void execute_0f();
    void execute_grp1(u8 modrm_byte);
    void execute_grp2(u8 modrm_byte);
    void execute_grp3(u8 modrm_byte);
    void execute_grp4(u8 modrm_byte);
    void execute_grp5(u8 modrm_byte);
    void execute_string(u8 op);
    [[nodiscard]] u32 string_index(int i) const { return addrsize32_ ? state_.gpr[i] : (state_.gpr[i] & 0xffffu); }
    void set_string_index(int i, u32 v) {
        if (addrsize32_) state_.gpr[i] = v;
        else state_.gpr[i] = (state_.gpr[i] & 0xffff0000u) | (v & 0xffffu);
    }
    void advance_string(int i, int delta) {
        u32 v = string_index(i);
        v = delta >= 0 ? v + u32(delta) : v - u32(-delta);
        if (!addrsize32_) v &= 0xffffu;
        set_string_index(i, v);
    }
    void execute_x87(u8 opcode);
    [[nodiscard]] u32 ioport_read(int size);
    void ioport_write(int size, u32 value);
    void trace_current();
    void trace_control(const char* what, u32 target = 0, u32 sp = 0);
    void count_cycles(int n) { cycles_ += n; }

    [[nodiscard]] u8 read_linear8_super(u32 addr);
    [[nodiscard]] u16 read_linear16_super(u32 addr);
    [[nodiscard]] u32 read_linear32_super(u32 addr);
    void write_linear8_super(u32 addr, u8 v);
    void write_linear16_super(u32 addr, u16 v);
    void write_linear32_super(u32 addr, u32 v);
    [[nodiscard]] u64 read_msr(u32 index);
    void write_msr(u32 index, u64 value);
    void check_tsc_privilege() const;
    void check_io_privilege(u16 port, u32 size);
    void load_ldt(u16 selector);
    void load_tr(u16 selector);
    std::array<u32, 1024> tlb_tag_{};
    std::array<u32, 1024> tlb_phys_{};
    std::array<u32, 1024> tlb_leaf_{};
    std::array<u8, 1024> tlb_flags_{};
};

} // namespace oldbox
