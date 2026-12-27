#include "cpu.hpp"

#if defined(__APPLE__) && defined(__aarch64__) && !defined(__arm64e__)
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <libkern/OSCacheControl.h>
#include <new>
#include <pthread.h>
#include <sys/mman.h>
#endif

namespace oldbox {

Cpu::DecodedInstruction Cpu::decode_ram_instruction(const u8* code) {
    DecodedInstruction decoded;
    const u8 op = code[0];
    decoded.opcode = op;
    decoded.size = (op & 1) ? 4 : 1;
    decoded.mod = 3;
    if (op < 0x40 && (op & 7) < 4) decoded.op = DecodedOp::alu;
    else if (op == 0x84 || op == 0x85) decoded.op = DecodedOp::test;
    else if (op == 0x88 || op == 0x89) decoded.op = DecodedOp::store;
    else if (op == 0x8a || op == 0x8b) decoded.op = DecodedOp::load;
    else if (op == 0x8d) decoded.op = DecodedOp::lea;
    else if (op >= 0x70 && op <= 0x7f) {
        decoded.op = DecodedOp::jcc;
        decoded.literal = u32(i32(i8(code[1])));
        decoded.length = 2;
        return decoded;
    } else if (op >= 0xb0 && op <= 0xbf) {
        decoded.op = DecodedOp::mov_imm;
        decoded.size = (op & 8) ? 4 : 1;
        decoded.reg = op & 7;
        decoded.literal = decoded.size == 4 ? le32(code + 1) : code[1];
        decoded.length = 1 + decoded.size;
        return decoded;
    } else if (op >= 0x40 && op <= 0x4f) {
        decoded.op = DecodedOp::incdec;
        decoded.reg = op & 7;
        decoded.length = 1;
        return decoded;
    } else {
        decoded.length = 1;
        return decoded;
    }

    decode_ram_modrm(code, decoded);
    return decoded;
}

void Cpu::decode_ram_modrm(const u8* code, DecodedInstruction& decoded) {
    const u8 raw = code[1];
    decoded.mod = raw >> 6;
    decoded.reg = (raw >> 3) & 7;
    decoded.rm = raw & 7;
    u32 next = 2;
    if (decoded.mod != 3) {
        decoded.base = decoded.rm;
        if (decoded.rm == 4) {
            const u8 sib = code[next++];
            decoded.base = sib & 7;
            decoded.index = (sib >> 3) & 7;
            decoded.scale = sib >> 6;
        }
        const bool no_base = decoded.mod == 0 && decoded.base == 5;
        if (no_base || decoded.mod == 2) {
            decoded.literal = le32(code + next);
            next += 4;
        } else if (decoded.mod == 1) {
            decoded.literal = u32(i32(i8(code[next++])));
        }
        if (no_base) decoded.base = 8;
        if (decoded.base == 4 || decoded.base == 5) decoded.segment = u8(SegReg::ss);
    }
    decoded.length = u8(next);
}


#if defined(__APPLE__) && defined(__aarch64__) && !defined(__arm64e__)
namespace {

constexpr unsigned max_instructions = 16;
constexpr u32 x86_max_bytes = 15;
constexpr size_t arena_bytes = 32 * 1024 * 1024;

// Emit A64 instructions with fixed registers and a bounded instruction
// buffer. Guest bytes can select only the understood operations, constants,
// and registers below.
struct A64 {
    enum Reg : u32 { x0, x1, x2, x3, x4, x9 = 9, x16 = 16, x19 = 19, x20 };
    static constexpr u32 add = 0x0b000000, sub = 0x4b000000;
    static constexpr u32 and_ = 0x0a000000, or_ = 0x2a000000, xor_ = 0x4a000000;

    std::array<u32, 48 * max_instructions + 16> words{};
    unsigned count = 0;

    void emit(u32 word) { words[count++] = word; }
    void alu(u32 op, Reg dst, Reg lhs, Reg rhs, unsigned shift = 0) {
        emit(op | (rhs << 16) | (shift << 10) | (lhs << 5) | dst);
    }
    void imm(Reg dst, u64 value, bool wide = false) {
        const u32 sf = wide ? 0x80000000 : 0;
        emit(sf | 0x52800000 | (u32(value & 0xffff) << 5) | dst); // MOVZ
        for (unsigned i = 1; (value >>= 16) != 0; ++i) {
            if (value & 0xffff) emit(sf | 0x72800000 | (i << 21) | (u32(value & 0xffff) << 5) | dst); // MOVK
        }
    }
    void move(Reg dst, Reg src) { emit(0xaa0003e0 | (src << 16) | dst); }
    void load(Reg dst, Reg base, u32 offset, u32 bytes = 4) {
        access(0x00400000, dst, base, offset, bytes);
    }
    void store(Reg src, Reg base, u32 offset, u32 bytes = 4) {
        access(0, src, base, offset, bytes);
    }
    void access(u32 read, Reg data, Reg base, u32 offset, u32 bytes) {
        const u32 size = bytes == 8 ? 3 : bytes == 4 ? 2 : 0;
        emit(0x39000000 | (size << 30) | read | ((offset >> size) << 10) | (base << 5) | data);
    }
    template<class F>
    void call(F function) {
        imm(x16, reinterpret_cast<std::uintptr_t>(function), true);
        emit(0xd63f0200); // BLR x16
    }
};

struct JitWrite {
    void* destination;
    const u32* source;
    size_t bytes;
};

int write_code(void* opaque) noexcept {
    const auto& write = *static_cast<const JitWrite*>(opaque);
    std::memcpy(write.destination, write.source, write.bytes);
    return 0;
}
PTHREAD_JIT_WRITE_ALLOW_CALLBACKS_NP(write_code);

} // namespace

class CpuJit {
public:
    CpuJit() {
        if (__builtin_available(macOS 11.4, *)) {
            if (!pthread_jit_write_protect_supported_np()) return;
            void* region = mmap(nullptr, arena_bytes, PROT_READ | PROT_WRITE | PROT_EXEC,
                                MAP_PRIVATE | MAP_ANON | MAP_JIT, -1, 0);
            if (region != MAP_FAILED) arena_ = static_cast<u8*>(region);
        }
    }

    ~CpuJit() { if (arena_) munmap(arena_, arena_bytes); }
    bool available() const { return arena_ != nullptr; }
    bool run(Cpu& cpu, u64 deadline, u64 instruction_limit);

private:
    enum class Op : u8 { invalid, nop, copy, immediate, lea, alu, incdec, branch, jump,
                         push, pop, call, ret, x87 };
    struct Instruction {
        Cpu::DecodedInstruction decoded;
        Op op = Op::invalid;
        u32 immediate = 0; // distinct from the addressing displacement
        Cpu::NativeX87 fpu = nullptr;
        u8 ip_offset = 0;
        u8 kind = 0;
        u8 reg = 0;
        u8 width = 0;
        bool rhs_imm = false;
        bool rm_dest = false;
        bool write = false;
    };
    struct Context {
        Cpu* cpu;
        u32 code_phys;
        u32 code_size;
        u32 next_eip;
    };
    using Native = unsigned (*)(Context*, CpuState*) noexcept;
    static constexpr unsigned set_count = 16384, way_count = 4;
    struct Set {
        std::array<u64, way_count> tags{}; // full linear address and EIP
        std::array<u8, way_count> negative_visits{};
        u8 valid = 0;
        u8 next = 0; // round-robin victim when every way is valid
    };
    struct Block {
        unsigned length = 0;
        unsigned count = 0;
        bool uses_fpu = false;
        Native native = nullptr;
        std::array<u8, max_instructions * x86_max_bytes> bytes;
        std::array<u8, max_instructions> offsets, opcodes, fpu_counts;
    };
    // Negative-cache lookups only touch the compact index. Allocate the
    // larger block data on demand at compilation and reuse it on eviction.
    std::array<Set, set_count> sets_{};
    std::array<std::array<std::unique_ptr<Block>, way_count>, set_count> blocks_{};
    u8* arena_ = nullptr;
    size_t used_ = 0;

    static Instruction decode(const u8* code);
    Native compile(Block& block, const u8* code, u32 available, u32 ip, Set& set, unsigned way);
    static u8* ram_address(Context* ctx, u32 offset, u32 access) noexcept;
    static bool push_stack(Context* ctx, u32 value) noexcept;
    static u8* stack_read_address(Context* ctx) noexcept;
    static void emit_instruction(A64& a, const Instruction& ins, u32 ip, unsigned completed,
                                 std::array<unsigned, 2 * max_instructions>& exits, unsigned& exit_count);
    static void emit_alu(A64& a, const Instruction& ins);
    static void emit_offset(A64& a, const Cpu::DecodedInstruction& decoded);
    static void emit_exit(A64& a, u32 condition, unsigned completed,
                          std::array<unsigned, 2 * max_instructions>& exits, unsigned& exit_count) {
        a.emit(condition);
        a.imm(A64::x0, completed);
        exits[exit_count++] = a.count;
        a.emit(0x14000000); // B to epilogue, patched after emission
    }
    static u32 branch(Cpu* cpu, u32 condition, u32 taken, u32 sequential) noexcept {
        return cpu->cond(int(condition)) ? taken : sequential;
    }
    template<u8 Kind>
    static void flags(Cpu* cpu, u32 a, u32 b, u32 result) noexcept {
        if constexpr (Kind == 0) cpu->set_add(a, b, result, 4);
        else if constexpr (Kind == 5 || Kind == 7) cpu->set_sub(a, b, result, 4);
        else if constexpr (Kind == 8 || Kind == 9) cpu->set_incdec(a, result, 4, Kind == 8);
        else cpu->set_logic(result, 4);
    }
};

CpuJit::Instruction CpuJit::decode(const u8* code) {
    Instruction ins;
    const u8 op = code[0];
    auto& d = ins.decoded;
    d = Cpu::decode_ram_instruction(code);

    using Decoded = Cpu::DecodedOp;
    switch (d.op) {
    case Decoded::mov_imm:
        if (d.size == 4) {
            ins.op = Op::immediate;
            ins.reg = d.reg;
            ins.immediate = d.literal;
        }
        break;
    case Decoded::load:
    case Decoded::store:
        if (d.size == 4) {
            ins.op = Op::copy;
            ins.reg = d.reg;
            ins.rm_dest = d.op == Decoded::store;
            ins.write = ins.rm_dest;
            ins.width = 4;
        }
        break;
    case Decoded::lea:
        if (d.mod != 3) ins.op = Op::lea;
        break;
    case Decoded::jcc: ins.op = Op::branch; break;
    case Decoded::incdec:
        ins.op = Op::incdec;
        ins.reg = d.reg;
        ins.kind = (op & 8) ? 9 : 8;
        break;
    case Decoded::alu:
    case Decoded::test:
        if (d.size != 4) break;
        ins.kind = d.op == Decoded::test ? 4 : op >> 3;
        if (ins.kind == 2 || ins.kind == 3) break; // ADC/SBB
        ins.op = Op::alu;
        ins.rm_dest = d.op == Decoded::alu && (op & 2) == 0;
        ins.write = d.op == Decoded::alu && ins.kind != 7;
        ins.width = 4;
        break;
    case Decoded::ordinary:
        if (op == 0x90) ins.op = Op::nop;
        else if (op >= 0x50 && op <= 0x5f) {
            ins.op = op < 0x58 ? Op::push : Op::pop;
            ins.reg = op & 7;
        } else if (op == 0x68 || op == 0x6a) {
            ins.op = Op::push;
            ins.rhs_imm = true;
            ins.immediate = op == 0x6a ? u32(i32(i8(code[1]))) : le32(code + 1);
            d.length = op == 0x6a ? 2 : 5;
        } else if (op == 0xff) {
            Cpu::decode_ram_modrm(code, d);
            if (d.reg == 6) {
                ins.op = Op::push;
                ins.reg = d.rm;
                ins.width = 4;
            }
        } else if (op == 0xe8) {
            ins.op = Op::call;
            d.length = 5;
            d.literal = le32(code + 1);
        } else if (op == 0xc3 || op == 0xc2) {
            ins.op = Op::ret;
            d.length = op == 0xc2 ? 3 : 1;
            ins.immediate = op == 0xc2 ? le16(code + 1) : 0;
        } else if (op == 0xeb || op == 0xe9) {
            ins.op = Op::jump;
            d.length = op == 0xeb ? 2 : 5;
            d.literal = op == 0xeb ? u32(i32(i8(code[1]))) : le32(code + 1);
        } else if (op == 0x81 || op == 0x83 || op == 0xc7) {
            Cpu::decode_ram_modrm(code, d);
            ins.kind = d.reg;
            ins.width = 4;
            ins.immediate = op == 0x83 ? u32(i32(i8(code[d.length]))) : le32(code + d.length);
            d.length += op == 0x83 ? 1 : 4;
            ins.rm_dest = true;
            if (op == 0xc7) {
                if (!d.reg) {
                    ins.op = d.mod == 3 ? Op::immediate : Op::copy;
                    ins.reg = d.rm;
                    ins.rhs_imm = true;
                    ins.write = true;
                }
            } else if (ins.kind != 2 && ins.kind != 3) {
                ins.op = Op::alu;
                ins.rhs_imm = true;
                ins.write = ins.kind != 7;
            }
        } else if (op < 0x40 && (op & 7) == 5) {
            ins.kind = op >> 3;
            if (ins.kind == 2 || ins.kind == 3) break;
            ins.op = Op::alu;
            d.length = 5;
            ins.immediate = le32(code + 1);
            ins.rhs_imm = true;
            ins.write = ins.kind != 7;
        } else if (op >= 0xd8 && op <= 0xde) {
            ins.fpu = Cpu::native_x87(op, code[1]);
            if (!ins.fpu) break;
            Cpu::decode_ram_modrm(code, d);
            ins.op = Op::x87;
            ins.immediate = code[1];
            ins.width = (op == 0xdc || op == 0xdd) ? 8 : 4;
            ins.write = d.mod != 3 && (op == 0xd9 || op == 0xdd) && d.reg != 0;
        }
        break;
    }
    return ins;
}

u8* CpuJit::ram_address(Context* ctx, u32 offset, u32 access) noexcept {
    auto& cpu = *ctx->cpu;
    auto& bus = cpu.bus_;
    const u32 width = access & 15u;
    const auto& seg = cpu.state_.seg[(access >> 4) & 7u];
    const bool write = (access & 0x80u) != 0;
    const bool code = (seg.access & 0x18u) == 0x18u;
    if (!seg.valid || Cpu::segment_limit_fault(seg, offset, width) ||
        (write ? code || !(seg.access & 2u) : code && !(seg.access & 2u))) return nullptr;

    const u32 linear = seg.base + offset;
    if ((linear & 0xfffu) > 0x1000u - width) return nullptr;
    u32 phys = linear;
    if (cpu.state_.cr0 & 0x80000000u) {
        const u32 tag = linear >> 12;
        const u32 page = tag & 0x3ffu;
        const u32 flags = cpu.tlb_flags_[page];
        const bool user = cpu.cpl() == 3;
        if (!flags || cpu.tlb_tag_[page] != tag || (user && !(flags & 4u)) ||
            (write && (!(flags & 16u) || (!(flags & 2u) && (user || (cpu.state_.cr0 & 0x10000u))))))
            return nullptr;
        phys = cpu.tlb_phys_[page] | (linear & 0xfffu);
    }
    const u32 masked = phys & bus.a20_mask_;
    // Compare physical spans after A20 masking, so aliases cannot modify
    // any already-validated instruction inside the running block.
    if (write && u64(masked) < u64(ctx->code_phys) + ctx->code_size &&
                 u64(ctx->code_phys) < u64(masked) + width) return nullptr;
    return bus.plain_ram_span(masked, width);
}

bool CpuJit::push_stack(Context* ctx, u32 value) noexcept {
    auto& cpu = *ctx->cpu;
    if (!cpu.stack32()) return false;
    const u32 sp = cpu.state_.gpr[4] - 4;
    const u32 access = 4 | (u32(SegReg::ss) << 4) | 0x80u;
    auto* ram = ram_address(ctx, sp, access);
    if (!ram) return false;
    // Commit ESP only once the write can no longer fault or modify this block.
    put_le32(ram, value);
    cpu.state_.gpr[4] = sp;
    return true;
}

u8* CpuJit::stack_read_address(Context* ctx) noexcept {
    auto& cpu = *ctx->cpu;
    if (!cpu.stack32()) return nullptr;
    return ram_address(ctx, cpu.state_.gpr[4], 4 | (u32(SegReg::ss) << 4));
}

void CpuJit::emit_offset(A64& a, const Cpu::DecodedInstruction& d) {
    using enum A64::Reg;
    a.imm(x1, d.literal);
    if (d.base < 8) {
        a.load(x9, x20, 4 * d.base);
        a.alu(A64::add, x1, x1, x9);
    }
    if (d.index != 4) {
        a.load(x9, x20, 4 * d.index);
        a.alu(A64::add, x1, x1, x9, d.scale);
    }
}

void CpuJit::emit_alu(A64& a, const Instruction& ins) {
    using enum A64::Reg;
    const auto& d = ins.decoded;
    const bool memory = d.mod != 3;
    const u32 reg = 4 * d.reg;
    const u32 rm = 4 * d.rm;
    if (ins.rm_dest && memory) a.load(x1, x4, 0);
    else a.load(x1, x20, ins.rm_dest ? rm : reg);

    if (ins.rhs_imm) a.imm(x2, ins.immediate);
    else if (!ins.rm_dest && memory) a.load(x2, x4, 0);
    else a.load(x2, x20, ins.rm_dest ? reg : rm);

    constexpr u32 alu_ops[]{A64::add, A64::or_, 0, 0, A64::and_, A64::sub, A64::xor_, A64::sub};
    a.alu(alu_ops[ins.kind], x3, x1, x2);
    if (ins.write) {
        if (ins.rm_dest && memory) a.store(x3, x4, 0);
        else a.store(x3, x20, ins.rm_dest ? rm : reg);
    }
    a.load(x0, x19, offsetof(Context, cpu), 8);
    if (ins.kind == 0) a.call(flags<0>);
    else if (ins.kind == 5 || ins.kind == 7) a.call(flags<5>);
    else a.call(flags<4>);
}

void CpuJit::emit_instruction(A64& a, const Instruction& ins, u32 ip, unsigned completed,
                              std::array<unsigned, 2 * max_instructions>& exits, unsigned& exit_count) {
    using enum A64::Reg;
    const auto& d = ins.decoded;
    const bool memory = d.mod != 3;
    if (memory && (ins.op == Op::copy || ins.op == Op::alu || ins.op == Op::x87 || ins.op == Op::push)) {
        emit_offset(a, d);
        a.move(x0, x19);
        a.imm(x2, u32(ins.width) | (u32(d.segment) << 4) |
                    (ins.write && (ins.op != Op::alu || ins.rm_dest) ? 0x80u : 0));
        a.call(ram_address);
        emit_exit(a, 0xb5000060, completed, exits, exit_count); // CBNZ x0, +12
        a.move(x4, x0);
    }
    switch (ins.op) {
    case Op::immediate:
        a.imm(x1, ins.immediate);
        a.store(x1, x20, 4 * ins.reg);
        break;
    case Op::copy:
        if (ins.rhs_imm) a.imm(x1, ins.immediate);
        else if (memory && !ins.rm_dest) a.load(x1, x4, 0);
        else a.load(x1, x20, 4 * (ins.rm_dest ? ins.reg : d.rm));
        if (memory && ins.rm_dest) a.store(x1, x4, 0);
        else a.store(x1, x20, 4 * (ins.rm_dest ? d.rm : ins.reg));
        break;
    case Op::lea:
        emit_offset(a, d);
        a.store(x1, x20, 4 * d.reg);
        break;
    case Op::alu: emit_alu(a, ins); break;
    case Op::incdec:
        a.load(x1, x20, 4 * ins.reg);
        a.imm(x2, 1);
        a.alu(ins.kind == 8 ? A64::add : A64::sub, x3, x1, x2);
        a.store(x3, x20, 4 * ins.reg);
        a.load(x0, x19, offsetof(Context, cpu), 8);
        if (ins.kind == 8) a.call(flags<8>);
        else a.call(flags<9>);
        break;
    case Op::branch:
        a.load(x0, x19, offsetof(Context, cpu), 8);
        a.imm(x1, d.opcode & 15);
        a.imm(x2, ip + d.length + d.literal);
        a.imm(x3, ip + d.length);
        a.call(branch);
        a.store(x0, x19, offsetof(Context, next_eip));
        break;
    case Op::jump:
        a.imm(x0, ip + d.length + d.literal);
        a.store(x0, x19, offsetof(Context, next_eip));
        break;
    case Op::push:
    case Op::call:
        // In particular PUSH ESP and PUSH [ESP+disp] consume the old ESP.
        if (ins.op == Op::call) a.imm(x1, ip + d.length);
        else if (ins.rhs_imm) a.imm(x1, ins.immediate);
        else if (memory) a.load(x1, x4, 0);
        else a.load(x1, x20, 4 * ins.reg);
        a.move(x0, x19);
        a.call(push_stack);
        emit_exit(a, 0x37000060, completed, exits, exit_count); // TBNZ x0, #0, +12
        if (ins.op == Op::call) {
            a.imm(x0, ip + d.length + d.literal);
            a.store(x0, x19, offsetof(Context, next_eip));
        }
        break;
    case Op::pop:
    case Op::ret:
        a.move(x0, x19);
        a.call(stack_read_address);
        emit_exit(a, 0xb5000060, completed, exits, exit_count); // CBNZ x0, +12
        a.load(x1, x0, 0);
        a.load(x2, x20, 4 * 4);
        a.imm(x3, 4 + ins.immediate);
        a.alu(A64::add, x2, x2, x3);
        a.store(x2, x20, 4 * 4);
        // POP ESP replaces the incremented pointer with the popped value.
        if (ins.op == Op::pop) a.store(x1, x20, 4 * ins.reg);
        else a.store(x1, x19, offsetof(Context, next_eip));
        break;
    case Op::x87:
        a.load(x0, x19, offsetof(Context, cpu), 8);
        a.imm(x1, ip);
        a.imm(x2, ins.immediate);
        if (memory) a.move(x3, x4);
        else a.imm(x3, 0);
        a.call(ins.fpu);
        emit_exit(a, 0x37000060, completed, exits, exit_count); // TBNZ x0, #0, +12
        break;
    default: break;
    }
}

CpuJit::Native CpuJit::compile(Block& block, const u8* code, u32 available, u32 ip, Set& set, unsigned way) {
    std::array<Instruction, max_instructions> instructions;
    u32 length = 0;
    unsigned count = 0;
    bool uses_fpu = false;
    while (count < max_instructions && available - length >= x86_max_bytes) {
        auto ins = decode(code + length);
        if (ins.op == Op::invalid) break;
        ins.ip_offset = u8(length);
        instructions[count++] = ins;
        length += ins.decoded.length;
        uses_fpu |= ins.op == Op::x87;
        if (ins.op == Op::branch || ins.op == Op::jump || ins.op == Op::call || ins.op == Op::ret) break;
    }

    if (count < 2) {
        // Cache a negative result for this exact input. Changes in adjacent
        // bytes may make a previously short block worthwhile.
        block.count = 0;
        block.length = std::min(available, 2 * x86_max_bytes);
        std::memcpy(block.bytes.data(), code, block.length);
        return nullptr;
    }

    static_assert(offsetof(CpuState, gpr) == 0);
    A64 a;
    using enum A64::Reg;
    a.emit(0xa9be7bfd); // STP x29, x30, [sp, #-32]!
    a.emit(0x910003fd); // MOV x29, sp
    a.emit(0xa90153f3); // STP x19, x20, [sp, #16]
    a.move(x19, x0);
    a.move(x20, x1);
    std::array<unsigned, 2 * max_instructions> exits;
    unsigned exit_count = 0;
    u8 fpu_count = 0;
    for (unsigned i = 0; i < count; ++i) {
        const auto& ins = instructions[i];
        emit_instruction(a, ins, ip + ins.ip_offset, i, exits, exit_count);
        block.offsets[i] = ins.ip_offset;
        block.opcodes[i] = ins.decoded.opcode;
        fpu_count += u8(ins.op == Op::x87);
        block.fpu_counts[i] = fpu_count;
    }
    a.imm(x0, count);
    const unsigned epilogue = a.count;
    for (unsigned i = 0; i < exit_count; ++i) a.words[exits[i]] |= epilogue - exits[i];
    a.emit(0xa94153f3); // LDP x19, x20, [sp, #16]
    a.emit(0xa8c27bfd); // LDP x29, x30, [sp], #32
    a.emit(0xd65f03c0); // RET

    const size_t code_size = a.count * sizeof(u32);
    if (code_size > arena_bytes - used_) {
        // No native frame is active here. Invalidate all code references
        // before recycling the bounded executable area.
        for (auto& entry : sets_) entry.valid = 0;
        set.valid = u8(1u << way);
        used_ = 0;
    }
    if (__builtin_available(macOS 11.4, *)) {
        u8* destination = arena_ + used_;
        JitWrite write{destination, a.words.data(), code_size};
        if (pthread_jit_write_with_callback_np(write_code, &write) != 0) return nullptr;
        sys_icache_invalidate(destination, code_size);

        used_ += code_size;
        block.length = length;
        block.count = count;
        block.uses_fpu = uses_fpu;
        std::memcpy(block.bytes.data(), code, length);
        return reinterpret_cast<Native>(destination);
    }
    return nullptr;
}

bool CpuJit::run(Cpu& cpu, u64 deadline, u64 instruction_limit) {
    auto& state = cpu.state_;
    const auto& cs = state.seg[unsigned(SegReg::cs)];
    const u32 ip = state.eip;
    const u32 linear = cs.base + ip;
    const u32 index = (linear ^ (linear >> 12) ^ (linear >> 19)) & (set_count - 1);
    auto& set = sets_[index];
    const u64 tag = (u64(linear) << 32) | ip;
    unsigned way = 0;
    for (; way < way_count; ++way) {
        if (set.tags[way] == tag && (set.valid & (1u << way))) break;
    }
    const bool hit = way < way_count;
    if (hit && set.negative_visits[way]) {
        --set.negative_visits[way];
        return false;
    }

    if (state.mode != CpuMode::protected_mode || !(cs.flags & 0x40) ||
        state.smm || state.halted || state.shutdown || state.stpclk ||
        state.reset_pending || state.init_pending || state.smi_pending || state.nmi_pending ||
        deadline <= state.cycles || (instruction_limit && instruction_limit <= state.instructions) ||
        cpu.ss_inhibit_ || cpu.sti_inhibit_ || (state.eflags & (TF | RF | AC)) ||
        (state.dr[7] & 0xffu) || cpu.trace_ || cpu.control_trace_ || cpu.memory_logging_ ||
        cpu.bus_.access_trace_enabled() || cpu.bus_.write_slow_required()) return false;

    cpu.cpl_override_ = -1;
    if (cpu.interrupts_enabled() &&
        (!cpu.apic_vectors_.empty() || (cpu.irq_line_known_ ? cpu.irq_line_ : bool(cpu.irq_ack_)))) return false;

    if (ip > cs.limit || (linear & 0xfffu) > 0x1000u - x86_max_bytes) return false;
    u32 phys;
    if (!cpu.lookup_fetch_address(linear, phys)) return false;
    phys &= cpu.bus_.a20_mask_;
    const u32 available = u32(std::min<u64>(0x1000u - (linear & 0xfffu), u64(cs.limit) - ip + 1));
    const u32 span = std::min(available, max_instructions * x86_max_bytes);
    if (span < x86_max_bytes) return false;
    const auto* code = cpu.bus_.plain_ram_span(phys, span);
    if (!code) return false;

    if (!hit) {
        if (set.valid != (1u << way_count) - 1) {
            way = std::countr_zero(~unsigned(set.valid));
        } else {
            way = set.next;
            set.next = (set.next + 1) % way_count;
        }
        // A recycled or evicted slot may still contain old native metadata.
        // Reset it before making the new tag visible to the next visit.
        if (auto& block = blocks_[index][way]) {
            block->length = 0;
            block->native = nullptr;
        }
        set.tags[way] = tag;
        set.negative_visits[way] = 0;
        set.valid |= u8(1u << way);
        return false;
    }
    auto& slot = blocks_[index][way];
    if (!slot) {
        slot.reset(new (std::nothrow) Block);
        if (!slot) {
            cpu.jit_enabled_ = false;
            return false;
        }
    }
    auto& block = *slot;
    if (!block.length) block.native = compile(block, code, span, ip, set, way);
    if (!block.length || block.length > span ||
        std::memcmp(code, block.bytes.data(), block.length) != 0) {
        block.length = 0;
        block.native = nullptr;
        return false;
    }
    if (!block.native) {
        set.negative_visits[way] = 127;
        return false;
    }
    if ((block.uses_fpu && (state.cr0 & 0x0cu)) ||
        deadline - state.cycles < 2 * block.count ||
        (instruction_limit && instruction_limit - state.instructions < block.count)) return false;

    Context ctx{&cpu, phys, block.length, ip + block.length};
    const unsigned retired = block.native(&ctx, &state);
    if (!retired) return false;
    // No native instruction consumes the tag word. Refresh it only if an
    // x87 instruction actually retired, including on a partial block exit.
    const auto retired_x87 = block.fpu_counts[retired - 1];
    if (retired_x87) cpu.fpu_update_tag();
    state.eip = retired == block.count ? ctx.next_eip : ip + block.offsets[retired];
    const u32 ring_cs = u32(cs.selector) << 16;
    for (unsigned i = 0; i < retired; ++i)
        cpu.pc_ring_[cpu.pc_ring_pos_++ & 63u] = ring_cs | ((ip + block.offsets[i]) & 0xffffu);

    cpu.opcode_ip_ = ip + block.offsets[retired - 1];
    cpu.opcode_cs_ = cs.selector;
    cpu.last_opcode_ = block.opcodes[retired - 1];
    cpu.instruction_bytes_ = (retired == block.count ? block.length : block.offsets[retired]) -
                             block.offsets[retired - 1];
    cpu.clear_prefixes();
    cpu.cycles_ = 2;
    cpu.debug_pending_ = 0;
    cpu.update_performance_counters(true, false, retired);
    state.instructions += retired;
    state.cycles += 2 * retired;
    cpu.advance_tsc(2 * retired);
    ++cpu.jit_stats_.blocks;
    cpu.jit_stats_.instructions += retired;
    cpu.jit_stats_.x87 += retired_x87;
    return true;
}

void Cpu::JitDeleter::operator()(CpuJit* jit) const { delete jit; }

bool Cpu::try_jit_block(u64 deadline, u64 instruction_limit) {
    if (!jit_enabled_) return false;
    if (!jit_) {
        if (state_.mode != CpuMode::protected_mode ||
            !(state_.seg[unsigned(SegReg::cs)].flags & 0x40)) return false;
        jit_.reset(new (std::nothrow) CpuJit());
        if (!jit_ || !jit_->available()) {
            jit_.reset();
            jit_enabled_ = false;
            return false;
        }
    }
    return jit_->run(*this, deadline, instruction_limit);
}

#else

void Cpu::JitDeleter::operator()(CpuJit*) const {}

bool Cpu::try_jit_block(u64, u64) { return false; }

#endif

} // namespace oldbox
