#pragma once

#include "cpu_jit_host.hpp"
#include "common.hpp"
#include <array>
#include <cstdint>
#include <span>

namespace oldbox::jit {

// Logical registers shared by the lowering. Argument and result registers
// may alias on AArch64; x64 has a separate return register.
enum class Reg : unsigned { result, arg0, arg1, arg2, arg3, ram, scratch, context, state };
enum class Alu : unsigned { add, or_, and_, sub, xor_ };
enum class Success { pointer, boolean };

struct UnwindInfo {
    u32 packed = 0;
    std::span<const u8> data;
};

struct CodeBuffer {
    std::array<u8, 4096> bytes{};
    unsigned size = 0;
    bool valid = true;

    void byte(u8 value) {
        if (size == bytes.size()) { valid = false; return; }
        bytes[size++] = value;
    }
    void word(u32 value) {
        if (bytes.size() - size < 4) { valid = false; return; }
        put_le32(bytes.data() + size, value);
        size += 4;
    }
    void patch_word(unsigned at, u32 value) {
        if (at > size || size - at < 4) { valid = false; return; }
        put_le32(bytes.data() + at, value);
    }
};

#if defined(OLDBOX_JIT_A64)
class Emitter : public CodeBuffer {
    static constexpr u32 host_reg(Reg reg) {
        constexpr u32 registers[]{0, 0, 1, 2, 3, 4, 9, 19, 20};
        return registers[unsigned(reg)];
    }
    void access(u32 read, Reg data, Reg base, u32 offset, unsigned width) {
        const unsigned scale = width == 8 ? 3 : width == 4 ? 2 : width == 2 ? 1 : 0;
        if ((width != 1 && width != 2 && width != 4 && width != 8) ||
            (offset & (width - 1)) || (offset >> scale) >= 4096) {
            valid = false;
            return;
        }
        word(0x39000000 | (scale << 30) | read | ((offset >> scale) << 10) |
             (host_reg(base) << 5) | host_reg(data));
    }

public:
    void prologue() {
        // Canonical 32-byte frame (also representable by Windows ARM64
        // packed unwind data): save x19/x20, then chain FP/LR.
        word(0xa9bf53f3); // STP x19, x20, [sp, #-16]!
        word(0xa9bf7bfd); // STP x29, x30, [sp, #-16]!
        word(0x910003fd); // MOV x29, sp
        move(Reg::context, Reg::arg0);
        move(Reg::state, Reg::arg1);
    }
    void epilogue() {
        word(0xa8c17bfd); // LDP x29, x30, [sp], #16
        word(0xa8c153f3); // LDP x19, x20, [sp], #16
        word(0xd65f03c0); // RET
    }
    void alu(Alu op, Reg dst, Reg lhs, Reg rhs, unsigned shift = 0) {
        constexpr u32 operations[]{0x0b000000, 0x2a000000, 0x0a000000, 0x4b000000, 0x4a000000};
        word(operations[unsigned(op)] | (host_reg(rhs) << 16) | (shift << 10) |
             (host_reg(lhs) << 5) | host_reg(dst));
    }
    void imm(Reg dst, u32 value) { immediate(host_reg(dst), value, false); }
    void move(Reg dst, Reg src) { word(0xaa0003e0 | (host_reg(src) << 16) | host_reg(dst)); }
    void load(Reg dst, Reg base, u32 offset, unsigned width = 4) {
        access(0x00400000, dst, base, offset, width);
    }
    void store(Reg src, Reg base, u32 offset, unsigned width = 4) {
        access(0, src, base, offset, width);
    }
    template<class F>
    void call(F function) {
        immediate(16, reinterpret_cast<std::uintptr_t>(function), true);
        word(0xd63f0200); // BLR x16
    }
    unsigned branch_success(Success success) {
        const unsigned at = size;
        // CBNZ x0 or TBNZ w0, #0; patch the forward target after the exit.
        word(success == Success::pointer ? 0xb5000000 : 0x37000000);
        return at;
    }
    unsigned jump() {
        const unsigned at = size;
        word(0x14000000); // B
        return at;
    }
    void patch(unsigned at, bool conditional) {
        if (!valid || at >= size || (at % 4) || (size % 4)) { valid = false; return; }
        const u32 distance = (size - at) / 4;
        // The 4 KiB buffer bounds even the shorter TBNZ displacement.
        patch_word(at, le32(bytes.data() + at) | (conditional ? distance << 5 : distance));
    }
    // Windows ARM64 .pdata: Flag=1, FunctionLength=words, RegI=2,
    // RegF=H=0, CR=3 (chained FP/LR), FrameSize=2 (32 bytes).
    UnwindInfo unwind_info() const {
        return {1u | ((size / 4) << 2) | (2u << 16) | (3u << 21) | (2u << 23), {}};
    }

private:
    void immediate(u32 dst, u64 value, bool wide) {
        const u32 sf = wide ? 0x80000000 : 0;
        word(sf | 0x52800000 | (u32(value & 0xffff) << 5) | dst); // MOVZ
        for (unsigned i = 1; (value >>= 16) != 0; ++i) {
            if (value & 0xffff) word(sf | 0x72800000 | (i << 21) | (u32(value & 0xffff) << 5) | dst); // MOVK
        }
    }
};
#elif defined(OLDBOX_JIT_X64)
class Emitter : public CodeBuffer {
    // R10/R11 are volatile under both ABIs. R12/R13 hold Context/CpuState
    // across helper calls and are saved in the generated prologue.
    static constexpr unsigned host_reg(Reg reg) {
#ifdef _WIN32
        constexpr unsigned registers[]{0, 1, 2, 8, 9, 10, 11, 12, 13};
#else
        constexpr unsigned registers[]{0, 7, 6, 2, 1, 10, 11, 12, 13};
#endif
        return registers[unsigned(reg)];
    }
#ifdef _WIN32
    static constexpr u8 stack_adjust = 40; // shadow space + alignment
#else
    static constexpr u8 stack_adjust = 8;
#endif
    void rex(bool wide, unsigned field, unsigned rm, bool force = false) {
        const u8 prefix = u8(0x40 | (wide ? 8 : 0) | ((field >> 3) << 2) | (rm >> 3));
        if (force || prefix != 0x40) byte(prefix);
    }
    void reg_op(u8 opcode, unsigned dst, unsigned src, bool wide = false) {
        rex(wide, src, dst);
        byte(opcode);
        byte(u8(0xc0 | ((src & 7) << 3) | (dst & 7)));
    }
    void access(u8 opcode, Reg data, Reg base, u32 offset, unsigned width) {
        if (width != 1 && width != 2 && width != 4 && width != 8) { valid = false; return; }
        const unsigned r = host_reg(data), b = host_reg(base);
        if (width == 2 && opcode == 0x89) byte(0x66);
        // Byte stores need REX for the low bytes of host registers 4..7.
        rex(width == 8, r, b, width == 1 && opcode == 0x89);
        if (width <= 2 && opcode == 0x8b) {
            byte(0x0f); byte(width==1 ? 0xb6 : 0xb7);
        } else {
            byte(width == 1 ? 0x88 : opcode);
        }
        byte(u8(0x80 | ((r & 7) << 3) | (b & 7))); // disp32
        if ((b & 7) == 4) byte(0x24); // R12 base requires a SIB (no index)
        word(offset);
    }

public:
    void prologue() {
        // Entry RSP is 8 mod 16, so two pushes and stack_adjust align
        // every call. The Win64 unwind bytes below describe these 8 bytes.
        byte(0x41); byte(0x54); // PUSH R12
        byte(0x41); byte(0x55); // PUSH R13
        byte(0x48); byte(0x83); byte(0xec); byte(stack_adjust); // SUB RSP
        move(Reg::context, Reg::arg0);
        move(Reg::state, Reg::arg1);
    }
    void epilogue() {
        byte(0x48); byte(0x83); byte(0xc4); byte(stack_adjust); // ADD RSP
        byte(0x41); byte(0x5d); // POP R13
        byte(0x41); byte(0x5c); // POP R12
        byte(0xc3); // RET
    }
    void alu(Alu op, Reg dst, Reg lhs, Reg rhs, unsigned shift = 0) {
        constexpr u8 operations[]{0x01, 0x09, 0x21, 0x29, 0x31};
        const unsigned d = host_reg(dst), l = host_reg(lhs), r = host_reg(rhs);
        // The shared lowering needs lhs and rhs intact for the flags
        // helper. Its only shifted operand is the disposable SIB scratch.
        if ((d != l && d == r) || (shift && rhs != Reg::scratch)) { valid = false; return; }
        if (shift) {
            rex(false, 0, r);
            byte(0xc1); byte(u8(0xe0 | (r & 7))); byte(u8(shift)); // SHL r32, imm8
        }
        if (d != l) reg_op(0x89, d, l); // MOV dst32, lhs32
        reg_op(operations[unsigned(op)], d, r);
    }
    void imm(Reg dst, u32 value) {
        const unsigned d = host_reg(dst);
        rex(false, 0, d);
        byte(u8(0xb8 | (d & 7)));
        word(value); // zero extends to the full register
    }
    void move(Reg dst, Reg src) { reg_op(0x89, host_reg(dst), host_reg(src), true); }
    void load(Reg dst, Reg base, u32 offset, unsigned width = 4) {
        access(0x8b, dst, base, offset, width);
    }
    void store(Reg src, Reg base, u32 offset, unsigned width = 4) {
        access(0x89, src, base, offset, width);
    }
    template<class F>
    void call(F function) {
        const auto address = reinterpret_cast<std::uintptr_t>(function);
        byte(0x48); byte(0xb8); // MOV RAX, imm64 (not an argument register)
        word(u32(address)); word(u32(address >> 32));
        byte(0xff); byte(0xd0); // CALL RAX
    }
    unsigned branch_success(Success success) {
        if (success == Success::pointer) { byte(0x48); byte(0x85); byte(0xc0); } // TEST RAX,RAX
        else { byte(0x84); byte(0xc0); } // TEST AL,AL: high bits of a bool return are unspecified
        byte(0x0f); byte(0x85); // JNZ rel32
        const unsigned at = size;
        word(0);
        return at;
    }
    unsigned jump() {
        byte(0xe9); // JMP rel32
        const unsigned at = size;
        word(0);
        return at;
    }
    void patch(unsigned at, bool /*conditional*/) {
        if (!valid || at > size || size - at < 4) { valid = false; return; }
        patch_word(at, size - at - 4);
    }
#ifdef _WIN32
    // UNWIND_INFO v1, 8-byte prologue, 3 slots in reverse execution
    // order (allocation, push R13, push R12), and one padding slot.
    static constexpr std::array<u8, 12> unwind{
        1, 8, 3, 0, 8, 0x42, 4, 0xd0, 2, 0xc0, 0, 0
    };
    UnwindInfo unwind_info() const { return {0, unwind}; }
#else
    UnwindInfo unwind_info() const { return {}; }
#endif
};
#endif

} // namespace oldbox::jit
