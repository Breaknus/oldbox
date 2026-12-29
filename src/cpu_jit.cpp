#include "cpu.hpp"
#include "cpu_jit_host.hpp"

#if defined(OLDBOX_NATIVE_JIT)
#include "cpu_jit_emit.hpp"
#include "cpu_jit_memory.hpp"
#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstring>
#include <new>
#include <optional>
#endif

namespace oldbox {

Cpu::DecodedInstruction Cpu::decode_ram_instruction(const u8* code, bool cs32) {
    DecodedInstruction decoded;
    const u8 op = code[0];
    const u8 default_size = cs32 ? 4 : 2;
    decoded.cs32 = cs32;
    decoded.opcode = op;
    decoded.size = (op & 1) ? default_size : 1;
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
        decoded.size = (op & 8) ? default_size : 1;
        decoded.reg = op & 7;
        decoded.literal = decoded.size == 1 ? code[1] : (cs32 ? le32(code + 1) : le16(code + 1));
        decoded.length = 1 + decoded.size;
        return decoded;
    } else if (op >= 0x40 && op <= 0x4f) {
        decoded.op = DecodedOp::incdec;
        decoded.size = default_size;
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
        if (!decoded.cs32) {
            const bool direct = decoded.mod == 0 && decoded.rm == 6;
            if (direct || decoded.mod == 2) {
                decoded.literal = le16(code + next);
                next += 2;
            } else if (decoded.mod == 1) {
                decoded.literal = u32(i32(i8(code[next++])));
            }
            if (!direct && (decoded.rm == 2 || decoded.rm == 3 || decoded.rm == 6))
                decoded.segment = u8(SegReg::ss);
        } else {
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
    }
    decoded.length = u8(next);
}


#if defined(OLDBOX_NATIVE_JIT)
namespace {

constexpr unsigned max_instructions = 16;
constexpr u32 x86_max_bytes = 15;
using jit::Emitter;
using jit::Reg;
using jit::Alu;
using jit::Success;

// Both native hosts are little-endian. AH..BH are byte 1 of the
// first four GPRs, not the low byte of ESP..EDI.
constexpr u32 gpr_offset(u8 reg, u8 width) {
    return width == 1 ? 4 * (reg & 3u) + (reg >> 2) : 4 * reg;
}

} // namespace

class CpuJit {
public:
    bool available() const { return arena_.available(); }
    bool run(Cpu& cpu, u64 deadline, u64 instruction_limit, unsigned block_limit);

private:
    enum class Op : u8 { invalid, nop, copy, immediate, lea, alu, shift, incdec, branch, jump,
                         jump_indirect, push, pop, leave, call, call_indirect, ret, x87, movq, test_imm8 };
    struct Instruction {
        Cpu::DecodedInstruction decoded;
        Op op = Op::invalid;
        u32 immediate = 0; // distinct from the addressing displacement
        Cpu::NativeX87 fpu = nullptr;
        u8 ip_offset = 0;
        u8 kind = 0;
        u8 reg = 0;
        u8 width = 0;
        u8 cycles = 2;
        bool address16 = false;
        bool rhs_imm = false;
        bool rm_dest = false;
        bool write = false;
    };
    struct Context {
        Cpu* cpu;
        u32 code_phys;
        u32 code_size;
        u32 next_eip;
        // One SS translation per invocation. Native operations (including
        // x87 and DS accesses) only probe the TLB and touch plain RAM. They
        // cannot evict entries, change CPL/WP, A20, mappings or observation.
        u32 ss_read_page = ~0u;
        u32 ss_write_page = ~0u;
        u32 ss_phys_page = 0; // A20 already applied
    };
    using Native = unsigned (*)(Context*, CpuState*) noexcept;
    using RamAddress = u8* (*)(Context*, u32) noexcept;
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
        std::array<u8, max_instructions> offsets, fpu_counts, cycle_counts;
        std::array<u16, max_instructions> opcodes;
        std::array<bool, max_instructions> refresh_fpu_tags;
    };
    struct InterpreterExit {
        u64 tag;
        u64 instructions;
    };
    std::optional<InterpreterExit> interpreter_exit_;
    // Negative-cache lookups only touch the compact index. Allocate the
    // larger block data on demand at compilation and reuse it on eviction.
    std::array<Set, set_count> sets_{};
    std::array<std::array<std::unique_ptr<Block>, way_count>, set_count> blocks_{};
    jit::ExecutableArena arena_;

    enum class BlockResult { rejected, partial, complete };
    BlockResult run_block(Cpu& cpu, u64 deadline, u64 instruction_limit, bool first);
    static void decode_modrm16(const u8* code, Cpu::DecodedInstruction& d);
    static Instruction decode(const u8* code, bool cs16);
    Native compile(Block& block, const u8* code, u32 available, u32 ip, bool cs16, Set& set, unsigned way);
    template<SegReg Seg, u32 Width, bool Write>
    static u8* ram_address(Context* ctx, u32 offset) noexcept;
    template<SegReg Seg>
    static RamAddress select_ram_address(u8 width, bool write) noexcept;
    template<unsigned Width>
    static bool push_stack(Context* ctx, u32 value) noexcept;
    static bool pop_word(Context* ctx, u32 reg) noexcept;
    template<unsigned Width>
    static bool leave_frame(Context* ctx) noexcept;
    template<bool Call>
    static bool direct_word(Context* ctx, u32 target) noexcept;
    static bool ret_word(Context* ctx, u32 extra) noexcept;
    static u8* stack_read_address(Context* ctx) noexcept;
    static void enter_mmx(CpuState* state) noexcept;
    static void emit_instruction(Emitter& a, const Instruction& ins, u32 ip, unsigned completed,
                                 std::array<unsigned, 2 * max_instructions>& exits, unsigned& exit_count);
    static void emit_alu(Emitter& a, const Instruction& ins);
    static void emit_offset(Emitter& a, const Cpu::DecodedInstruction& decoded);
    static void emit_exit(Emitter& a, Success condition, unsigned completed,
                          std::array<unsigned, 2 * max_instructions>& exits, unsigned& exit_count) {
        const unsigned success = a.branch_success(condition);
        a.imm(Reg::result, completed);
        if (exit_count == exits.size()) { a.valid = false; return; }
        exits[exit_count++] = a.jump();
        a.patch(success, true);
    }
    static u32 branch(Cpu* cpu, u32 condition, u32 taken, u32 sequential) noexcept {
        return cpu->cond(int(condition)) ? taken : sequential;
    }
    static void test_reg8(Cpu* cpu, u32 reg, u32 mask) noexcept {
        cpu->set_logic(cpu->reg8(int(reg)) & mask, 1);
    }
    static void test_ram8(Cpu* cpu, const u8* ram, u32 mask) noexcept {
        cpu->set_logic(*ram & mask, 1);
    }
    template<u8 Kind, int Width>
    static void flags(Cpu* cpu, u32 a, u32 b, u32 result) noexcept {
        if constexpr (Kind == 0) cpu->set_add(a, b, result, Width);
        else if constexpr (Kind == 5 || Kind == 7) cpu->set_sub(a, b, result, Width);
        else if constexpr (Kind == 8 || Kind == 9) cpu->set_incdec(a, result, Width, Kind == 8);
        else cpu->set_logic(result, Width);
    }
    template<u8 Kind>
    static void shift(Cpu* cpu, u32 reg, u32 count) noexcept {
        // The lowering omits masked-zero counts. Match the interpreter's
        // deterministic OF for larger counts, and leave AF unchanged.
        auto& dest = cpu->state_.gpr[reg];
        const u32 value = dest;
        bool carry, overflow;
        constexpr u32 sign = 0x80000000u;
        if constexpr (Kind == 4) {
            dest = value << count;
            carry = (value >> (32 - count)) & 1u;
            overflow = ((dest & sign) != 0) != carry;
        } else {
            carry = (value >> (count - 1)) & 1u;
            if constexpr (Kind == 5) {
                dest = value >> count;
                overflow = (value & sign) != 0;
            } else {
                dest = u32(i32(value) >> count);
                overflow = false;
            }
        }
        cpu->set_flag(CF, carry);
        cpu->set_flag(OF, overflow);
        cpu->set_szp(dest, 4);
    }
};

// Intel vol. 2, Table 11-1. Unlike CS32, r/m=4 has no SIB and the
// displacement-only encoding is mod=00, r/m=6.
void CpuJit::decode_modrm16(const u8* code, Cpu::DecodedInstruction& d) {
    d.opcode = code[0];
    d.mod = code[1] >> 6;
    d.reg = (code[1] >> 3) & 7;
    d.rm = code[1] & 7;
    d.length = 2;
    if (d.mod == 3) return;
    const bool direct = d.mod == 0 && d.rm == 6;
    if (!direct) {
        // BX+SI, BX+DI, BP+SI, BP+DI, SI, DI, BP, BX.
        constexpr u8 bases[]{3, 3, 5, 5, 6, 7, 5, 3};
        d.base = bases[d.rm];
        if (d.rm < 4) d.index = 6 + (d.rm & 1);
        if (d.base == 5) d.segment = u8(SegReg::ss);
    }
    if (direct || d.mod == 2) {
        d.literal = le16(code + 2);
        d.length = 4;
    } else if (d.mod == 1) {
        d.literal = u32(i32(i8(code[2])));
        d.length = 3;
    }
}

CpuJit::Instruction CpuJit::decode(const u8* code, bool cs16) {
    Instruction ins;
    const u8 op = code[0];
    auto& d = ins.decoded;
    if (cs16) {
        const bool memory = code[1] < 0xc0;
        const u8 group = (code[1] >> 3) & 7;
        const bool move = memory && ((op >= 0x88 && op <= 0x8b) || op == 0x8d);
        const bool cmp = memory && (op == 0x39 || op == 0x3b);
        const bool cmp_imm = (op == 0x81 || op == 0x83) && group == 7;
        const bool test_imm = (op == 0xf6 || op == 0xf7) && group == 0;
        if (move || cmp || cmp_imm || test_imm) {
            decode_modrm16(code, d);
            ins.address16 = true;
            ins.width = (op & 1) ? 2 : 1;
            if (move) {
                ins.op = op == 0x8d ? Op::lea : Op::copy;
                ins.reg = d.reg;
                ins.rm_dest = op == 0x88 || op == 0x89;
                ins.write = ins.rm_dest;
                return ins;
            }
            ins.op = Op::alu;
            ins.kind = test_imm ? 4 : 7;
            ins.rm_dest = op != 0x3b; // r/m is the left operand, never written
            ins.rhs_imm = cmp_imm || test_imm;
            if (ins.rhs_imm) {
                if (op == 0x83) ins.immediate = u32(i32(i8(code[d.length++])));
                else if (op == 0xf6) ins.immediate = code[d.length++];
                else {
                    ins.immediate = le16(code + d.length);
                    d.length += 2;
                }
            }
            return ins;
        }
    }
    const bool word_mov = !cs16 && op == 0x66 && (code[1] == 0x89 || code[1] == 0x8b);
    d = Cpu::decode_ram_instruction(code + unsigned(word_mov), true);
    if (word_mov) {
        d.size = 2;
        ++d.length; // include the one operand-size prefix
        ins.cycles = 4;
    }

    using Decoded = Cpu::DecodedOp;
    // The common decoder has a full 15-byte window and assumes CS32.
    // CS16 memory forms use decode_modrm16, including group 5 below.
    if (cs16) {
        if (d.mod != 3 || d.op == Decoded::lea) return ins;
        if (d.op == Decoded::mov_imm && d.size == 4) {
            d.length = 3;
            d.literal = u16(d.literal);
        }
    }
    ins.width = cs16 ? 2 : 4;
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
        if (!cs16 || d.size == 4) {
            ins.op = Op::copy;
            ins.reg = d.reg;
            ins.rm_dest = d.op == Decoded::store;
            ins.write = ins.rm_dest;
            if (!cs16) ins.width = d.size;
        }
        break;
    case Decoded::lea:
        if (d.mod != 3) ins.op = Op::lea;
        break;
    case Decoded::jcc:
        ins.op = Op::branch;
        ins.kind = op & 15;
        break;
    case Decoded::incdec:
        ins.op = Op::incdec;
        ins.reg = d.reg;
        ins.kind = (op & 8) ? 9 : 8;
        break;
    case Decoded::alu:
    case Decoded::test:
        if (d.size == 1) {
            if (cs16 || (op != 0x84 && op != 0x38 && op != 0x3a)) break;
            ins.width = 1; // TEST and CMP only, no byte writeback
        }
        ins.kind = d.op == Decoded::test ? 4 : op >> 3;
        if (ins.kind == 2 || ins.kind == 3) break; // ADC/SBB
        ins.op = Op::alu;
        ins.rm_dest = d.op == Decoded::alu && (op & 2) == 0;
        ins.write = d.op == Decoded::alu && ins.kind != 7;
        break;
    case Decoded::ordinary:
        if (op >= 0x50 && op <= 0x5f) {
            ins.op = op < 0x58 ? Op::push : Op::pop;
            ins.reg = op & 7;
        } else if (op == 0x68 || op == 0x6a) {
            ins.op = Op::push;
            ins.rhs_imm = true;
            if (op == 0x6a) {
                ins.immediate = u32(i32(i8(code[1])));
                d.length = 2;
            } else {
                ins.immediate = cs16 ? le16(code + 1) : le32(code + 1);
                d.length = 1 + ins.width;
            }
        } else if (op == 0xff) {
            if (cs16) {
                decode_modrm16(code, d);
                ins.address16 = true;
            } else Cpu::decode_ram_modrm(code, d);
            if (d.mod != 3 && d.reg <= 1) {
                ins.op = Op::incdec;
                ins.kind = 8 + d.reg;
                ins.write = true;
            } else if (!cs16 && d.reg == 2) {
                ins.op = Op::call_indirect;
                ins.reg = d.rm;
            } else if (!cs16 && d.reg == 4) {
                ins.op = Op::jump_indirect;
                ins.reg = d.rm;
            } else if (d.reg == 6 && (!cs16 || d.mod != 3)) {
                ins.op = Op::push;
                ins.reg = d.rm;
            }
        } else if (op == 0xc9) {
            ins.op = Op::leave;
        } else if (op == 0xe8 || op == 0xe9 || op == 0xeb) {
            ins.op = op == 0xe8 ? Op::call : Op::jump;
            d.length = op == 0xeb ? 2 : 1 + ins.width;
            if (op == 0xeb) d.literal = u32(i32(i8(code[1])));
            else d.literal = cs16 ? u32(i32(i16(le16(code + 1)))) : le32(code + 1);
        } else if (op == 0xc3 || op == 0xc2) {
            ins.op = Op::ret;
            d.length = op == 0xc2 ? 3 : 1;
            ins.immediate = op == 0xc2 ? le16(code + 1) : 0;
        } else if (cs16) break; // remaining encodings are CS32 only
        else if (op == 0x0f && (code[1] & 0xf0) == 0x80) {
            ins.op = Op::branch;
            ins.kind = code[1] & 15;
            d.length = 6;
            d.literal = le32(code + 2);
            ins.cycles = 4;
        } else if (op == 0xc1) {
            Cpu::decode_ram_modrm(code, d);
            if (d.mod == 3 && (d.reg == 4 || d.reg == 5 || d.reg == 7)) {
                ins.op = Op::shift;
                ins.kind = d.reg;
                ins.reg = d.rm;
                ins.immediate = code[d.length++] & 31u;
            }
        } else if (op >= 0xa0 && op <= 0xa3) {
            // moffs32 is a DS-relative offset with no base or index register.
            d.mod = 0;
            d.literal = le32(code + 1);
            d.length = 5;
            ins.op = Op::copy;
            ins.rm_dest = op >= 0xa2;
            ins.write = ins.rm_dest;
            ins.width = d.size;
        } else if (op == 0x90) ins.op = Op::nop;
        else if (op == 0x0f && (code[1] == 0x6f || code[1] == 0x7f)) {
            // No prefixes: the shared ModR/M decoder starts at the second
            // opcode byte, so its length excludes the leading 0F.
            Cpu::decode_ram_modrm(code + 1, d);
            ++d.length;
            d.size = 8;
            ins.op = Op::movq;
            ins.width = 8;
            ins.rm_dest = code[1] == 0x7f;
            ins.write = ins.rm_dest;
            ins.cycles = 4;
        } else if (op == 0x3c || op == 0x80) {
            if (op == 0x80) {
                Cpu::decode_ram_modrm(code, d);
                if (d.reg != 7) break;
                ins.rm_dest = true;
            } // 3Ch uses the default register field 0 (AL).
            ins.op = Op::alu;
            ins.kind = 7;
            ins.width = 1;
            ins.rhs_imm = true;
            ins.immediate = code[d.length++];
        } else if (op == 0xa8 || op == 0xa9 || op == 0xf6 || op == 0xf7) {
            if (op >= 0xf6) {
                Cpu::decode_ram_modrm(code, d);
                if (d.reg != 0) break; // Only group 3 TEST /0.
            }
            ins.width = d.size;
            ins.immediate = d.size == 1 ? code[d.length] : le32(code + d.length);
            d.length += d.size;
            ins.op = d.size == 1 ? Op::test_imm8 : Op::alu;
            ins.kind = 4; // AND flags, with no writeback.
            ins.rm_dest = true;
            ins.rhs_imm = true;
        } else if (op == 0x81 || op == 0x83 || op == 0xc7) {
            Cpu::decode_ram_modrm(code, d);
            ins.kind = d.reg;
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

template<SegReg Seg, u32 Width, bool Write>
u8* CpuJit::ram_address(Context* ctx, u32 offset) noexcept {
    auto& cpu = *ctx->cpu;
    auto& bus = cpu.bus_;
    const auto& seg = cpu.state_.seg[unsigned(Seg)];
    const bool code = (seg.access & 0x18u) == 0x18u;
    if (!seg.valid || Cpu::segment_limit_fault(seg, offset, Width) ||
        (Write ? code || !(seg.access & 2u) : code && !(seg.access & 2u))) return nullptr;

    const u32 linear = seg.base + offset;
    if ((linear & 0xfffu) > 0x1000u - Width) return nullptr;
    const auto overlaps_code = [&](u32 masked) {
        return Write && u64(masked) < u64(ctx->code_phys) + ctx->code_size &&
                         u64(ctx->code_phys) < u64(masked) + Width;
    };
    const u32 linear_page = linear & ~0xfffu;
    if constexpr (Seg == SegReg::ss) {
        if (linear_page == (Write ? ctx->ss_write_page : ctx->ss_read_page)) {
            const u32 masked = ctx->ss_phys_page | (linear & 0xfffu);
            return overlaps_code(masked) ? nullptr : bus.ram_base_ + masked;
        }
    }
    u32 phys = linear;
    if (cpu.state_.cr0 & 0x80000000u) {
        const u32 tag = linear >> 12;
        const u32 page = tag & 0x3ffu;
        const u32 flags = cpu.tlb_flags_[page];
        const bool user = cpu.cpl() == 3;
        if (!flags || cpu.tlb_tag_[page] != tag || (user && !(flags & 4u)) ||
            (Write && (!(flags & 16u) || (!(flags & 2u) && (user || (cpu.state_.cr0 & 0x10000u))))))
            return nullptr;
        phys = cpu.tlb_phys_[page] | (linear & 0xfffu);
    }
    const u32 masked = phys & bus.a20_mask_;
    if (overlaps_code(masked)) return nullptr;
    if constexpr (Seg == SegReg::ss) {
        const u32 phys_page = masked & ~0xfffu;
        if (auto* ram = bus.plain_ram_span(phys_page, 0x1000u)) {
            ctx->ss_read_page = linear_page;
            ctx->ss_write_page = Write ? linear_page : ~0u;
            ctx->ss_phys_page = phys_page;
            return ram + (linear & 0xfffu);
        }
        // An operand in a partial RAM page can still be valid on its own.
    }
    return bus.plain_ram_span(masked, Width);
}

template<SegReg Seg>
CpuJit::RamAddress CpuJit::select_ram_address(u8 width, bool write) noexcept {
    switch (width) {
    case 1: return write ? ram_address<Seg, 1, true> : ram_address<Seg, 1, false>;
    case 2: return write ? ram_address<Seg, 2, true> : ram_address<Seg, 2, false>;
    case 4: return write ? ram_address<Seg, 4, true> : ram_address<Seg, 4, false>;
    case 8: return write ? ram_address<Seg, 8, true> : ram_address<Seg, 8, false>;
    default: return nullptr;
    }
}

template<unsigned Width>
bool CpuJit::push_stack(Context* ctx, u32 value) noexcept {
    auto& cpu = *ctx->cpu;
    const bool wide = cpu.stack32();
    if (Width == 4 && !wide) return false;
    const u32 next = cpu.state_.gpr[4] - Width;
    const u32 sp = wide ? next : u16(next);
    auto* ram = ram_address<SegReg::ss, Width, true>(ctx, sp);
    if (!ram) return false;
    // Commit ESP only once the write can no longer fault or modify this block.
    if constexpr (Width == 2) {
        put_le16(ram, u16(value));
        cpu.set_stack_pointer(sp);
    } else {
        put_le32(ram, value);
        cpu.state_.gpr[4] = sp;
    }
    return true;
}

bool CpuJit::pop_word(Context* ctx, u32 reg) noexcept {
    auto& cpu = *ctx->cpu;
    const u32 sp = cpu.stack_pointer();
    const auto* ram = ram_address<SegReg::ss, 2, false>(ctx, sp);
    if (!ram) return false;
    const u16 value = le16(ram);
    // POP SP preserves any carry into the upper half of a 32-bit pointer.
    cpu.set_stack_pointer(sp + 2);
    cpu.set_reg16(reg, value);
    return true;
}

template<unsigned Width>
bool CpuJit::leave_frame(Context* ctx) noexcept {
    auto& cpu = *ctx->cpu;
    // SS.B selects the original frame offset, CS.D selects the saved value.
    const u32 frame = cpu.stack32() ? cpu.state_.gpr[5] : cpu.reg16(5);
    const auto* ram = ram_address<SegReg::ss, Width, false>(ctx, frame);
    if (!ram) return false;
    cpu.set_stack_pointer(frame + Width);
    if constexpr (Width == 2) cpu.set_reg16(5, le16(ram));
    else cpu.state_.gpr[5] = le32(ram);
    return true;
}

template<bool Call>
bool CpuJit::direct_word(Context* ctx, u32 target) noexcept {
    // CS.limit can change while a block is cached. Leave an invalid
    // transfer to step(), including its fault on the next instruction fetch.
    if (target > ctx->cpu->seg_limit(SegReg::cs)) return false;
    if constexpr (Call) {
        // CALL terminates the block, so its return IP is the fallthrough IP.
        if (!push_stack<2>(ctx, ctx->next_eip)) return false;
    }
    ctx->next_eip = target;
    return true;
}

bool CpuJit::ret_word(Context* ctx, u32 extra) noexcept {
    auto& cpu = *ctx->cpu;
    const u32 sp = cpu.stack_pointer();
    const auto* ram = ram_address<SegReg::ss, 2, false>(ctx, sp);
    if (!ram) return false;
    const u32 target = le16(ram);
    if (target > cpu.seg_limit(SegReg::cs)) return false;
    cpu.set_stack_pointer(sp + 2 + extra);
    ctx->next_eip = target;
    return true;
}

u8* CpuJit::stack_read_address(Context* ctx) noexcept {
    auto& cpu = *ctx->cpu;
    if (!cpu.stack32()) return nullptr;
    return ram_address<SegReg::ss, 4, false>(ctx, cpu.state_.gpr[4]);
}

void CpuJit::enter_mmx(CpuState* state) noexcept {
    // Match execute_0f's successful MMX transition. Native x87 operations
    // may follow this MOVQ in the same block and consume TOP/empty flags.
    state->fpu_top = 0;
    state->fpu_tag = 0;
    for (auto& reg : state->fpu) {
        reg.empty = false;
        reg.ext80_valid = 0;
    }
}

void CpuJit::emit_offset(Emitter& a, const Cpu::DecodedInstruction& d) {
    using enum Reg;
    a.imm(arg1, d.literal);
    if (d.base < 8) {
        a.load(scratch, state, 4 * d.base);
        a.alu(Alu::add, arg1, arg1, scratch);
    }
    if (d.index != 4) {
        a.load(scratch, state, 4 * d.index);
        a.alu(Alu::add, arg1, arg1, scratch, d.scale);
    }
}

void CpuJit::emit_alu(Emitter& a, const Instruction& ins) {
    using enum Reg;
    const auto& d = ins.decoded;
    const bool memory = d.mod != 3;
    const u32 reg = gpr_offset(d.reg, ins.width);
    const u32 rm = gpr_offset(d.rm, ins.width);
    if (ins.rm_dest && memory) a.load(arg1, ram, 0, ins.width);
    else a.load(arg1, state, ins.rm_dest ? rm : reg, ins.width);

    if (ins.rhs_imm) a.imm(arg2, ins.immediate);
    else if (!ins.rm_dest && memory) a.load(arg2, ram, 0, ins.width);
    else a.load(arg2, state, ins.rm_dest ? reg : rm, ins.width);

    constexpr Alu alu_ops[]{Alu::add, Alu::or_, Alu::add, Alu::sub, Alu::and_, Alu::sub, Alu::xor_, Alu::sub};
    a.alu(alu_ops[ins.kind], arg3, arg1, arg2);
    if (ins.write) {
        if (ins.rm_dest && memory) a.store(arg3, ram, 0);
        else a.store(arg3, state, ins.rm_dest ? rm : reg, ins.width);
    }
    a.load(arg0, context, offsetof(Context, cpu), 8);
    if (ins.width == 1) a.call(ins.kind == 7 ? flags<5, 1> : flags<4, 1>);
    else if (ins.kind == 0) a.call(ins.width == 2 ? flags<0, 2> : flags<0, 4>);
    else if (ins.kind == 5 || ins.kind == 7) a.call(ins.width == 2 ? flags<5, 2> : flags<5, 4>);
    else a.call(ins.width == 2 ? flags<4, 2> : flags<4, 4>);
}

void CpuJit::emit_instruction(Emitter& a, const Instruction& ins, u32 ip, unsigned completed,
                              std::array<unsigned, 2 * max_instructions>& exits, unsigned& exit_count) {
    using enum Reg;
    const auto& d = ins.decoded;
    const bool memory = d.mod != 3;
    if (memory && (ins.op == Op::copy || ins.op == Op::alu || ins.op == Op::incdec ||
                   ins.op == Op::x87 || ins.op == Op::push ||
                   ins.op == Op::call_indirect || ins.op == Op::jump_indirect ||
                   ins.op == Op::movq || ins.op == Op::test_imm8)) {
        // Only the access shape is static. The helper checks live CPU and bus state.
        const bool write = ins.write && (ins.op != Op::alu || ins.rm_dest);
        RamAddress address = nullptr;
        switch (SegReg(d.segment)) {
        case SegReg::ds: address = select_ram_address<SegReg::ds>(ins.width, write); break;
        case SegReg::ss: address = select_ram_address<SegReg::ss>(ins.width, write); break;
        default: break;
        }
        if (!address) { a.valid = false; return; }
        emit_offset(a, d);
        if (ins.address16) {
            // Wrap the complete effective offset before segment and page checks.
            a.imm(scratch, 0xffff);
            a.alu(Alu::and_, arg1, arg1, scratch);
        }
        a.move(arg0, context);
        a.call(address);
        emit_exit(a, Success::pointer, completed, exits, exit_count);
        a.move(ram, result);
    }
    switch (ins.op) {
    case Op::immediate:
        a.imm(arg1, ins.immediate);
        a.store(arg1, state, 4 * ins.reg, ins.width);
        break;
    case Op::copy: {
        if (ins.rhs_imm) a.imm(arg1, ins.immediate);
        else if (memory && !ins.rm_dest) a.load(arg1, ram, 0, ins.width);
        else a.load(arg1, state, gpr_offset(ins.rm_dest ? ins.reg : d.rm, ins.width), ins.width);
        if (memory && ins.rm_dest) a.store(arg1, ram, 0, ins.width);
        else a.store(arg1, state, gpr_offset(ins.rm_dest ? d.rm : ins.reg, ins.width), ins.width);
        break;
    }
    case Op::movq: {
        constexpr u32 base = offsetof(CpuState, mmx);
        const u32 reg = base + 8 * d.reg;
        const u32 rm = base + 8 * d.rm;
        if (memory && !ins.rm_dest) a.load(arg1, ram, 0, 8);
        else a.load(arg1, state, ins.rm_dest ? reg : rm, 8);
        if (memory && ins.rm_dest) a.store(arg1, ram, 0, 8);
        else a.store(arg1, state, ins.rm_dest ? rm : reg, 8);
        // Only the successful path can reach the architectural transition.
        a.move(arg0, state);
        a.call(enter_mmx);
        break;
    }
    case Op::lea:
        emit_offset(a, d);
        a.store(arg1, state, 4 * d.reg, ins.width);
        break;
    case Op::alu: emit_alu(a, ins); break;
    case Op::test_imm8:
        a.load(arg0, context, offsetof(Context, cpu), 8);
        a.imm(arg2, ins.immediate);
        if (memory) {
            a.move(arg1, ram);
            a.call(test_ram8);
        } else {
            a.imm(arg1, d.rm);
            a.call(test_reg8);
        }
        break;
    case Op::shift:
        if (ins.immediate) {
            a.load(arg0, context, offsetof(Context, cpu), 8);
            a.imm(arg1, ins.reg);
            a.imm(arg2, ins.immediate);
            if (ins.kind == 4) a.call(shift<4>);
            else if (ins.kind == 5) a.call(shift<5>);
            else a.call(shift<7>);
        }
        break;
    case Op::incdec: {
        // Writable plain RAM also permits the read. Use the same checked
        // pointer for both accesses, before publishing any flag changes.
        const auto base = memory ? ram : state;
        const u32 offset = memory ? 0 : 4 * ins.reg;
        a.load(arg1, base, offset, ins.width);
        a.imm(arg2, 1);
        a.alu(ins.kind == 8 ? Alu::add : Alu::sub, arg3, arg1, arg2);
        a.store(arg3, base, offset, ins.width);
        a.load(arg0, context, offsetof(Context, cpu), 8);
        if (ins.kind == 8) a.call(ins.width == 2 ? flags<8, 2> : flags<8, 4>);
        else a.call(ins.width == 2 ? flags<9, 2> : flags<9, 4>);
        break;
    }
    case Op::branch: {
        // Like near_ip(), truncate only the taken target. Sequential
        // execution in protected mode retains all 32 bits of EIP.
        const u32 target = ip + d.length + d.literal;
        a.load(arg0, context, offsetof(Context, cpu), 8);
        a.imm(arg1, ins.kind);
        a.imm(arg2, ins.width == 2 ? u16(target) : target);
        a.imm(arg3, ip + d.length);
        a.call(branch);
        a.store(result, context, offsetof(Context, next_eip));
        break;
    }
    case Op::leave:
        a.move(arg0, context);
        a.call(ins.width == 2 ? leave_frame<2> : leave_frame<4>);
        emit_exit(a, Success::boolean, completed, exits, exit_count);
        break;
    case Op::jump:
    case Op::call:
        if (ins.width == 2) {
            a.move(arg0, context);
            a.imm(arg1, u16(ip + d.length + d.literal));
            a.call(ins.op == Op::call ? direct_word<true> : direct_word<false>);
            emit_exit(a, Success::boolean, completed, exits, exit_count);
            break;
        }
        if (ins.op == Op::call) {
            a.move(arg0, context);
            a.imm(arg1, ip + d.length);
            a.call(push_stack<4>);
            emit_exit(a, Success::boolean, completed, exits, exit_count);
        }
        a.imm(arg0, ip + d.length + d.literal);
        a.store(arg0, context, offsetof(Context, next_eip));
        break;
    case Op::jump_indirect:
    case Op::call_indirect:
        // Capture the absolute target with the old ESP and before overwriting
        // any overlapping memory. next_eip survives the stack helper and is
        // only used by run() if the whole block retires.
        if (memory) a.load(arg1, ram, 0);
        else a.load(arg1, state, 4 * ins.reg);
        a.store(arg1, context, offsetof(Context, next_eip));
        if (ins.op == Op::call_indirect) {
            a.imm(arg1, ip + d.length);
            a.move(arg0, context);
            a.call(push_stack<4>);
            emit_exit(a, Success::boolean, completed, exits, exit_count);
        }
        break;
    case Op::push:
        // Capture the source before changing (E)SP, even for overlapping RAM.
        if (ins.rhs_imm) a.imm(arg1, ins.immediate);
        else if (memory) a.load(arg1, ram, 0, ins.width);
        else a.load(arg1, state, 4 * ins.reg, ins.width);
        a.move(arg0, context);
        a.call(ins.width == 2 ? push_stack<2> : push_stack<4>);
        emit_exit(a, Success::boolean, completed, exits, exit_count);
        break;
    case Op::pop:
    case Op::ret:
        if (ins.width == 2) {
            a.move(arg0, context);
            a.imm(arg1, ins.op == Op::pop ? ins.reg : ins.immediate);
            a.call(ins.op == Op::pop ? pop_word : ret_word);
            emit_exit(a, Success::boolean, completed, exits, exit_count);
            break;
        }
        a.move(arg0, context);
        a.call(stack_read_address);
        emit_exit(a, Success::pointer, completed, exits, exit_count);
        a.load(arg1, result, 0);
        a.load(arg2, state, 4 * 4);
        a.imm(arg3, 4 + ins.immediate);
        a.alu(Alu::add, arg2, arg2, arg3);
        a.store(arg2, state, 4 * 4);
        // POP ESP replaces the incremented pointer with the popped value.
        if (ins.op == Op::pop) a.store(arg1, state, 4 * ins.reg);
        else a.store(arg1, context, offsetof(Context, next_eip));
        break;
    case Op::x87:
        a.load(arg0, context, offsetof(Context, cpu), 8);
        a.imm(arg1, ip);
        a.imm(arg2, ins.immediate);
        if (memory) a.move(arg3, ram);
        else a.imm(arg3, 0);
        a.call(ins.fpu);
        emit_exit(a, Success::boolean, completed, exits, exit_count);
        break;
    default: break;
    }
}

CpuJit::Native CpuJit::compile(Block& block, const u8* code, u32 available, u32 ip, bool cs16, Set& set, unsigned way) {
    std::array<Instruction, max_instructions> instructions;
    u32 length = 0;
    unsigned count = 0;
    bool uses_fpu = false;
    while (count < max_instructions && available - length >= x86_max_bytes) {
        auto ins = decode(code + length, cs16);
        if (ins.op == Op::invalid) break;
        ins.ip_offset = u8(length);
        instructions[count++] = ins;
        length += ins.decoded.length;
        uses_fpu |= ins.op == Op::x87 || ins.op == Op::movq;
        if (ins.op == Op::branch || ins.op == Op::jump || ins.op == Op::call || ins.op == Op::ret ||
            ins.op == Op::call_indirect || ins.op == Op::jump_indirect) break;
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
    static_assert(std::endian::native == std::endian::little);
    Emitter a;
    a.prologue();
    std::array<unsigned, 2 * max_instructions> exits;
    unsigned exit_count = 0;
    u8 fpu_count = 0, cycle_count = 0;
    bool refresh_fpu_tags = false;
    for (unsigned i = 0; i < count; ++i) {
        const auto& ins = instructions[i];
        emit_instruction(a, ins, ip + ins.ip_offset, i, exits, exit_count);
        block.offsets[i] = ins.ip_offset;
        block.opcodes[i] = ins.decoded.opcode == 0x0f
                         ? u16(0x0f00u | code[ins.ip_offset + 1]) : ins.decoded.opcode;
        if (ins.op == Op::x87) {
            ++fpu_count;
            refresh_fpu_tags = true;
        } else if (ins.op == Op::movq) {
            refresh_fpu_tags = false; // MOVQ materializes the MMX tag word.
        }
        block.fpu_counts[i] = fpu_count;
        block.refresh_fpu_tags[i] = refresh_fpu_tags;
        cycle_count += ins.cycles;
        block.cycle_counts[i] = cycle_count;
    }
    a.imm(Reg::result, count);
    for (unsigned i = 0; i < exit_count; ++i) a.patch(exits[i], false);
    a.epilogue();
    if (!a.valid) {
        // The bounded buffer rejected this translation. Cache the failure
        // against the original guest bytes and leave retirement to step().
        block.count = 0;
        block.length = length;
        std::memcpy(block.bytes.data(), code, length);
        return nullptr;
    }

    const auto unwind = a.unwind_info();
    if (arena_.needs_recycle(a.size, unwind)) {
        // No native frame is active here. Invalidate all code references
        // before recycling the bounded executable area or its unwind table.
        for (auto& entry : sets_) entry.valid = 0;
        if (!arena_.rewind()) return nullptr;
        set.valid = u8(1u << way);
    }
    u8* destination = arena_.publish({a.bytes.data(), a.size}, unwind);
    if (!destination) {
        // A publish may have left a shared code page writable or failed
        // unwind registration. Never keep a reachable native reference.
        for (auto& entry : sets_) entry.valid = 0;
        arena_.release();
        return nullptr;
    }
    block.length = length;
    block.count = count;
    block.uses_fpu = uses_fpu;
    std::memcpy(block.bytes.data(), code, length);
    return reinterpret_cast<Native>(destination);
}

bool CpuJit::run(Cpu& cpu, u64 deadline, u64 instruction_limit, unsigned block_limit) {
    const auto& state = cpu.state_;
    for (unsigned i = 0; i < block_limit; ++i) {
        const auto result = run_block(cpu, deadline, instruction_limit, i == 0);
        // A failed attempt is already the attempt for this instruction.
        // Returning false makes the caller step it without another lookup.
        if (result != BlockResult::complete) return result == BlockResult::partial;
        // The original Machine loop checks these boundaries after a
        // successful block, before attempting the next cache entry.
        if (state.cycles >= deadline || state.shutdown ||
            (instruction_limit && state.instructions >= instruction_limit)) break;
    }
    return true;
}

CpuJit::BlockResult CpuJit::run_block(Cpu& cpu, u64 deadline, u64 instruction_limit, bool first) {
    auto& state = cpu.state_;
    const auto& cs = state.seg[unsigned(SegReg::cs)];
    const u32 ip = state.eip;
    const u32 linear = cs.base + ip;
    // Identical linear:EIP tags must use different sets for CS16 and
    // CS32, including negative entries. Keep all 64 address bits in the tag.
    const bool cs16 = !(cs.flags & 0x40);
    const u32 hash = linear ^ (linear >> 12) ^ (linear >> 19);
    const u32 index = (hash & (set_count - 1)) ^ (cs16 ? set_count / 2 : 0);
    auto& set = sets_[index];
    const u64 tag = (u64(linear) << 32) | ip;
    if (interpreter_exit_) {
        if (interpreter_exit_->tag == tag &&
            interpreter_exit_->instructions == state.instructions) return BlockResult::rejected;
        interpreter_exit_.reset();
    }
    unsigned way = 0;
    for (; way < way_count; ++way) {
        if (set.tags[way] == tag && (set.valid & (1u << way))) break;
    }
    const bool hit = way < way_count;
    if (hit && set.negative_visits[way]) {
        --set.negative_visits[way];
        return BlockResult::rejected;
    }

    if (first) {
        // A complete native block cannot change these entry conditions:
        // only plain RAM, registers, flags, near control flow and x87 are
        // supported. Machine does not tick devices within this slice.
        if (state.mode != CpuMode::protected_mode ||
            state.smm || state.halted || state.shutdown || state.stpclk ||
            state.reset_pending || state.init_pending || state.smi_pending || state.nmi_pending ||
            deadline <= state.cycles || (instruction_limit && instruction_limit <= state.instructions) ||
            cpu.ss_inhibit_ || cpu.sti_inhibit_ || (state.eflags & (TF | RF | AC)) ||
            (state.dr[7] & 0xffu) || cpu.trace_ || cpu.control_trace_ || cpu.memory_logging_ ||
            cpu.bus_.access_trace_enabled() || cpu.bus_.write_slow_required()) return BlockResult::rejected;

        cpu.cpl_override_ = -1;
        if (cpu.interrupts_enabled() &&
            (!cpu.apic_vectors_.empty() || (cpu.irq_line_known_ ? cpu.irq_line_ : bool(cpu.irq_ack_))))
            return BlockResult::rejected;
    }

    if (ip > cs.limit || (linear & 0xfffu) > 0x1000u - x86_max_bytes) return BlockResult::rejected;
    u32 phys;
    if (!cpu.lookup_fetch_address(linear, phys)) return BlockResult::rejected;
    phys &= cpu.bus_.a20_mask_;
    const u32 available = u32(std::min<u64>(0x1000u - (linear & 0xfffu), u64(cs.limit) - ip + 1));
    const u32 span = std::min(available, max_instructions * x86_max_bytes);
    if (span < x86_max_bytes) return BlockResult::rejected;
    const auto* code = cpu.bus_.plain_ram_span(phys, span);
    if (!code) return BlockResult::rejected;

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
        return BlockResult::rejected;
    }
    auto& slot = blocks_[index][way];
    if (!slot) {
        slot.reset(new (std::nothrow) Block);
        if (!slot) {
            cpu.jit_enabled_ = false;
            return BlockResult::rejected;
        }
    }
    auto& block = *slot;
    if (!block.length) {
        block.native = compile(block, code, span, ip, cs16, set, way);
        if (!arena_.available()) {
            cpu.jit_enabled_ = false;
            return BlockResult::rejected;
        }
    }
    if (!block.length || block.length > span ||
        std::memcmp(code, block.bytes.data(), block.length) != 0) {
        block.length = 0;
        block.native = nullptr;
        return BlockResult::rejected;
    }
    if (!block.native) {
        set.negative_visits[way] = 127;
        return BlockResult::rejected;
    }
    // Neither CR0.EM nor CR0.TS can change inside a native block.
    // Reject it before any state or memory effects; step() delivers the
    // instruction-specific exception, including MMX's #UD before #NM.
    if ((block.uses_fpu && (state.cr0 & 0x0cu)) ||
        deadline - state.cycles < block.cycle_counts[block.count - 1] ||
        (instruction_limit && instruction_limit - state.instructions < block.count)) return BlockResult::rejected;

    Context ctx{&cpu, phys, block.length, ip + block.length};
    const unsigned retired = block.native(&ctx, &state);
    if (!retired) return BlockResult::rejected;
    // Native x87 defers refreshing the tags. A successful later MOVQ
    // already materializes its own tag word, including on partial exits.
    const auto retired_x87 = block.fpu_counts[retired - 1];
    if (block.refresh_fpu_tags[retired - 1]) cpu.fpu_update_tag();
    const bool complete = retired == block.count;
    state.eip = complete ? ctx.next_eip : ip + block.offsets[retired];
    if (!complete) {
        // After a partial exit, execute the rejected instruction in the
        // interpreter. A cached block there could have a narrower code span.
        interpreter_exit_ = InterpreterExit{(u64(cs.base + state.eip) << 32) | state.eip,
                                            state.instructions + retired};
    }
    const u32 ring_cs = u32(cs.selector) << 16;
    for (unsigned i = 0; i < retired; ++i)
        cpu.pc_ring_[cpu.pc_ring_pos_++ & 63u] = ring_cs | ((ip + block.offsets[i]) & 0xffffu);

    cpu.opcode_ip_ = ip + block.offsets[retired - 1];
    cpu.opcode_cs_ = cs.selector;
    cpu.last_opcode_ = block.opcodes[retired - 1];
    cpu.instruction_bytes_ = (complete ? block.length : block.offsets[retired]) -
                             block.offsets[retired - 1];
    if (first) cpu.clear_prefixes();
    const unsigned cycles = block.cycle_counts[retired - 1];
    cpu.cycles_ = cycles - (retired > 1 ? block.cycle_counts[retired - 2] : 0);
    cpu.debug_pending_ = 0;
    cpu.update_performance_counters(true, false, retired);
    state.instructions += retired;
    state.cycles += cycles;
    cpu.advance_tsc(cycles);
    ++cpu.jit_stats_.blocks;
    cpu.jit_stats_.instructions += retired;
    cpu.jit_stats_.x87 += retired_x87;
    return retired == block.count ? BlockResult::complete : BlockResult::partial;
}

void Cpu::JitDeleter::operator()(CpuJit* jit) const { delete jit; }

bool Cpu::try_jit_blocks(u64 deadline, u64 instruction_limit, unsigned block_limit) {
    if (!jit_enabled_) return false;
    if (!jit_) {
        if (state_.mode != CpuMode::protected_mode) return false;
        jit_.reset(new (std::nothrow) CpuJit());
        if (!jit_ || !jit_->available()) {
            jit_.reset();
            jit_enabled_ = false;
            return false;
        }
    }
    const bool retired = jit_->run(*this, deadline, instruction_limit, block_limit);
    if (!jit_->available()) {
        // Reclaim the unusable cache. An explicit later re-enable will
        // attempt to construct a fresh arena, never reuse failed pages.
        jit_.reset();
        jit_enabled_ = false;
    }
    return retired;
}

#else

void Cpu::JitDeleter::operator()(CpuJit*) const {}

bool Cpu::try_jit_blocks(u64, u64, unsigned) { return false; }

#endif

bool Cpu::try_jit_block(u64 deadline, u64 instruction_limit) {
    return try_jit_blocks(deadline, instruction_limit, 1);
}

bool Cpu::try_jit_slice(u64 deadline, u64 instruction_limit) {
    constexpr unsigned blocks_per_slice = 16;
    return try_jit_blocks(deadline, instruction_limit, blocks_per_slice);
}

} // namespace oldbox
