#include "cpu.hpp"
#include "cpu_jit_host.hpp"
#include "cpu_exception.hpp"
#include <bit>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>

namespace oldbox {
namespace {

[[nodiscard]] long double ext80_value(u64 mant, u16 se) {
    const int exp = se & 0x7fff;
    const bool sign = (se & 0x8000) != 0;
    if (exp == 0x7fff) {
        if (mant != 0x8000000000000000ull) return std::numeric_limits<long double>::quiet_NaN();
        return sign ? -INFINITY : INFINITY;
    }
    if (mant == 0) return sign ? -0.0L : 0.0L;
    long double v = (long double)mant / 9223372036854775808.0L; // mant / 2^63
    v = std::ldexp(v, (exp ? exp : 1) - 16383);
    return sign ? -v : v;
}

[[nodiscard]] FpuReg from_ext80(const u8* p) {
    const u64 mant = u64(le32(p)) | (u64(le32(p + 4)) << 32);
    const u16 se = u16(p[8]) | (u16(p[9]) << 8);
    return {ext80_value(mant, se), false, 1, se, mant};
}

[[nodiscard]] FpuReg from_i64(u64 bits) {
    const bool negative = (bits >> 63) != 0;
    const u64 magnitude = negative ? u64(0) - bits : bits;
    u64 mant = 0;
    u16 se = 0;
    if (magnitude) {
        const int shift = std::countl_zero(magnitude);
        mant = magnitude << shift;
        se = u16((16383 + 63 - shift) | (negative ? 0x8000 : 0));
    }
    return {static_cast<long double>(std::bit_cast<i64>(bits)), false, 1, se, mant};
}

[[nodiscard]] FpuReg change_sign(FpuReg r, bool absolute) {
    r.value = absolute ? std::fabs(r.value) : -r.value;
    if (r.ext80_valid) {
        if (absolute) r.ext80_sign_exp &= 0x7fff;
        else r.ext80_sign_exp ^= 0x8000;
    }
    return r;
}

// FXAM class bits C3/C2/C0 (Intel PRM Vol. 2, FXAM and section 7.4.4).
[[nodiscard]] u16 fxam_class(const FpuReg& r) {
    if (r.empty) return 0x4100;
    if (r.ext80_valid) {
        const u16 exp = r.ext80_sign_exp & 0x7fffu;
        const u64 mant = r.ext80_significand;
        constexpr u64 integer_bit = u64(1) << 63;
        if (exp == 0) {
            if (mant == 0) return 0x4000; // zero
            // The manual treats the exponent of a pseudo-denormal (J=1)
            // as one when used as an operand.
            return (mant & integer_bit) ? 0x0400 : 0x4400;
        }
        if (!(mant & integer_bit)) return 0x0000; // unsupported encoding
        if (exp == 0x7fff) return mant == integer_bit ? 0x0500 : 0x0100;
        return 0x0400; // normal
    }
    switch (std::fpclassify(r.value)) {
    case FP_NAN: return 0x0100;
    case FP_INFINITE: return 0x0500;
    case FP_ZERO: return 0x4000;
    case FP_SUBNORMAL:
        // On a binary64 host, a subnormal host value is still normal in
        // the extended-real format. Compare against the x87 exponent limit.
        return std::ilogb(r.value) < -16382 ? 0x4400 : 0x0400;
    default: return 0x0400;
    }
}

// Convert a preserved extended-real transfer to an integer without using the
// host floating-point mantissa. The remainder is retained for guest RC even
// when the host has already rounded the cached value to a different integer.
[[nodiscard]] bool round_ext80_to_i64(const FpuReg& r, u16 control, i64& result) {
    const int exp = r.ext80_sign_exp & 0x7fff;
    const bool negative = (r.ext80_sign_exp & 0x8000) != 0;
    const u64 mant = r.ext80_significand;
    constexpr u64 sign_bit = u64(1) << 63;
    if (exp == 0x7fff || (exp != 0 && !(mant & sign_bit))) return false;
    const int shift = 63 + 16383 - std::max(exp, 1);
    if (shift < 0) return false;

    u64 magnitude = 0;
    u64 remainder = mant;
    if (shift < 64) {
        magnitude = mant >> shift;
        remainder = mant & ((u64(1) << shift) - 1);
    }
    if (remainder) {
        switch (control & 0x0c00u) {
        case 0x0400: if (negative) ++magnitude; break;
        case 0x0800: if (!negative) ++magnitude; break;
        case 0x0c00: break;
        default:
            if (shift <= 64) {
                const u64 half = u64(1) << (shift - 1);
                if (remainder > half || (remainder == half && (magnitude & 1))) ++magnitude;
            }
            break;
        }
    }
    if (magnitude > (negative ? sign_bit : sign_bit - 1)) return false;
    result = std::bit_cast<i64>(negative ? u64(0) - magnitude : magnitude);
    return true;
}

[[nodiscard]] long double from_bcd80(const u8* p) {
    long double v = 0.0L;
    for (int i = 8; i >= 0; --i) {
        v = v * 100.0L + (p[i] >> 4) * 10.0L + (p[i] & 0x0f);
    }
    return (p[9] & 0x80u) ? -v : v;
}

void to_bcd80(long double v, u8* p) {
    const bool neg = std::signbit(v);
    long double a = std::fabs(v);
    if (!std::isfinite(a)) a = 0;
    a = std::floor(a + 0.5L);
    for (int i = 0; i < 9; ++i) {
        int d = int(std::fmod(a, 100.0L));
        a = std::floor(a / 100.0L);
        p[i] = u8(((d / 10) << 4) | (d % 10));
    }
    p[9] = neg ? 0x80 : 0x00;
}

void to_ext80(long double v, u8* p) {
    std::memset(p, 0, 10);
    if (std::isnan(v) || std::isinf(v)) {
        p[7] = std::isnan(v) ? 0xc0 : 0x80; // explicit integer bit and quiet NaN bit
        p[8] = 0xff; p[9] = std::signbit(v) ? 0xff : 0x7f;
        return;
    }
    if (v == 0.0L) { p[9] = std::signbit(v) ? 0x80 : 0; return; }
    int e = 0;
    long double m = std::frexp(std::fabs(v), &e); // [0.5,1)
    const int biased = e - 1 + 16383;
    const u16 exp = u16(std::max(biased, 0));
    const long double scaled = std::ldexp(m, biased > 0 ? 64 : 63 + biased);
    const u64 mant = u64(scaled);
    for (int i = 0; i < 8; ++i) p[i] = u8(mant >> (i * 8));
    p[8] = u8(exp);
    p[9] = u8((exp >> 8) | (std::signbit(v) ? 0x80 : 0));
}

void to_ext80(const FpuReg& r, u8* p) {
    if (!r.ext80_valid) {
        to_ext80(r.value, p);
        return;
    }
    put_le32(p, u32(r.ext80_significand));
    put_le32(p + 4, u32(r.ext80_significand >> 32));
    p[8] = u8(r.ext80_sign_exp);
    p[9] = u8(r.ext80_sign_exp >> 8);
}

// The cached host value may round 2^63 - 0.5 to 2^63. For a preserved
// finite normalized operand the biased exponent decides the range exactly.
[[nodiscard]] bool single_trig_out_of_range(const FpuReg& r) {
    const int exp = r.ext80_sign_exp & 0x7fff;
    if (r.ext80_valid && exp != 0x7fff && (r.ext80_significand >> 63))
        return exp >= 16383 + 63;
    return std::fabs(r.value) >= 9223372036854775808.0L;
}

}

void Cpu::execute_x87(u8 opcode) {
    if ((state_.cr0 & 0x0cu) != 0) throw CpuException{7, 0, false};
    const ModRm m = decode_modrm(4, false);
    const bool reg_form = m.mod == 3;
    const bool env32 = opsize32_;
    if (!reg_form) {
        // Escape opcode and ModR/M.reg select the operand, not the default
        // integer width. Positive sizes read, negative sizes write, and
        // zero denotes an undefined memory encoding (including SSE3 FISTTP).
        static constexpr int sizes[8][8] = {
            {4, 4,  4,  4,   4,  4,    4,   4}, // D8
            {4, 0, -4, -4,  28,  2,  -28,  -2}, // D9
            {4, 4,  4,  4,   4,  4,    4,   4}, // DA
            {4, 0, -4, -4,   0, 10,    0, -10}, // DB
            {8, 8,  8,  8,   8,  8,    8,   8}, // DC
            {8, 0, -8, -8, 108,  0, -108,  -2}, // DD
            {2, 2,  2,  2,   2,  2,    2,   2}, // DE
            {2, 0, -2, -2,  10,  8,  -10,  -8}, // DF
        };
        const int access = sizes[opcode - 0xd8][m.reg_field];
        if (!access) raise_exception(6);
        u32 width = u32(std::abs(access));
        // 16-bit environment and save images are 14 bytes shorter.
        if (!env32 && width >= 28) width -= 14;
        // Validate the entire operand before any transfer or x87 state
        // change (including last-instruction metadata and TOP).
        check_segment(m.segment, m.offset, width, access < 0);
    }
    const bool control = (!reg_form && ((opcode == 0xd9 && m.reg_field >= 4) ||
        (opcode == 0xdd && m.reg_field >= 4))) ||
        (reg_form && ((opcode == 0xdb && m.raw >= 0xe0 && m.raw <= 0xe4) ||
                      (opcode == 0xdf && m.raw == 0xe0)));
    if (!control) {
        state_.fpu_last_ip = opcode_ip_;
        state_.fpu_last_cs = state_.seg[unsigned(SegReg::cs)].selector;
        state_.fpu_last_op = u16(((opcode & 7u) << 8) | m.raw);
    }
    auto& fs = state_.fpu_status;
    auto status_word = [&]() -> u16 { return u16(fs | (u16(state_.fpu_top & 7u) << 11)); };
    // Environment image size: 14 bytes for 16-bit operand size, 28 bytes for
    // 32-bit operand size.  Real/V86 and protected layouts differ, and the
    // 32-bit real format has no selectors (Intel PRM Vol. 2, Figures 7-13
    // through 7-16).
    const bool env_protected = state_.mode == CpuMode::protected_mode;
    const u32 env_size = env32 ? 28u : 14u;
    auto write_env = [&](u32 base, SegReg seg) {
        const u16 cw = state_.fpu_control;
        const u16 sw = status_word();
        const u16 tw = state_.fpu_tag;
        const u32 ip_off = state_.fpu_last_ip;
        const u16 cs = state_.fpu_last_cs;
        const u16 fop = u16(state_.fpu_last_op & 0x07ffu);
        if (env32 && env_protected) {
            write_mem(base + 0, cw, 2, seg);
            write_mem(base + 2, 0, 2, seg);
            write_mem(base + 4, sw, 2, seg);
            write_mem(base + 6, 0, 2, seg);
            write_mem(base + 8, tw, 2, seg);
            write_mem(base + 10, 0, 2, seg);
            write_mem(base + 12, ip_off, 4, seg);
            write_mem(base + 16, cs, 2, seg);
            write_mem(base + 18, fop, 2, seg);
            write_mem(base + 20, 0, 4, seg); // data operand offset (not tracked)
            write_mem(base + 24, 0, 2, seg);
            write_mem(base + 26, 0, 2, seg);
        } else if (env32) { // 32-bit real-address / V86 format
            const u32 fip = (u32(cs) << 4) + ip_off;
            write_mem(base + 0, cw, 2, seg);
            write_mem(base + 2, 0, 2, seg);
            write_mem(base + 4, sw, 2, seg);
            write_mem(base + 6, 0, 2, seg);
            write_mem(base + 8, tw, 2, seg);
            write_mem(base + 10, 0, 2, seg);
            write_mem(base + 12, u16(fip), 2, seg);
            write_mem(base + 14, 0, 2, seg);
            write_mem(base + 16, u16(fip >> 16), 2, seg);
            write_mem(base + 18, fop, 2, seg);
            write_mem(base + 20, 0, 4, seg); // data operand pointer
            write_mem(base + 24, 0, 4, seg);
        } else if (env_protected) { // 16-bit protected format
            write_mem(base + 0, cw, 2, seg);
            write_mem(base + 2, sw, 2, seg);
            write_mem(base + 4, tw, 2, seg);
            write_mem(base + 6, u16(ip_off), 2, seg);
            write_mem(base + 8, cs, 2, seg);
            write_mem(base + 10, 0, 2, seg); // operand offset
            write_mem(base + 12, 0, 2, seg); // operand selector
        } else { // 16-bit real-address / V86 format
            const u32 fip = (u32(cs) << 4) + ip_off;
            write_mem(base + 0, cw, 2, seg);
            write_mem(base + 2, sw, 2, seg);
            write_mem(base + 4, tw, 2, seg);
            write_mem(base + 6, u16(fip), 2, seg);
            write_mem(base + 8, u16((((fip >> 16) & 0x0fu) << 12) | fop), 2, seg);
            write_mem(base + 10, 0, 2, seg); // operand pointer low
            write_mem(base + 12, 0, 2, seg); // operand pointer 19:16
        }
    };
    auto read_env = [&](u32 base, SegReg seg) {
        if (env32 && env_protected) {
            state_.fpu_control = u16(read_mem(base + 0, 2, seg));
            state_.fpu_status = u16(read_mem(base + 4, 2, seg) & ~0x3800u);
            state_.fpu_top = (read_mem(base + 4, 2, seg) >> 11) & 7;
            state_.fpu_tag = u16(read_mem(base + 8, 2, seg));
            state_.fpu_last_ip = read_mem(base + 12, 4, seg);
            state_.fpu_last_cs = u16(read_mem(base + 16, 2, seg));
            state_.fpu_last_op = u16(read_mem(base + 18, 2, seg) & 0x07ffu);
        } else if (env32) { // 32-bit real format
            state_.fpu_control = u16(read_mem(base + 0, 2, seg));
            state_.fpu_status = u16(read_mem(base + 4, 2, seg) & ~0x3800u);
            state_.fpu_top = (read_mem(base + 4, 2, seg) >> 11) & 7;
            state_.fpu_tag = u16(read_mem(base + 8, 2, seg));
            state_.fpu_last_ip = u32(read_mem(base + 12, 2, seg)) |
                                 (u32(read_mem(base + 16, 2, seg)) << 16);
            state_.fpu_last_cs = 0;
            state_.fpu_last_op = u16(read_mem(base + 18, 2, seg) & 0x07ffu);
        } else if (env_protected) { // 16-bit protected format
            state_.fpu_control = u16(read_mem(base + 0, 2, seg));
            state_.fpu_status = u16(read_mem(base + 2, 2, seg) & ~0x3800u);
            state_.fpu_top = (read_mem(base + 2, 2, seg) >> 11) & 7;
            state_.fpu_tag = u16(read_mem(base + 4, 2, seg));
            state_.fpu_last_ip = read_mem(base + 6, 2, seg);
            state_.fpu_last_cs = u16(read_mem(base + 8, 2, seg));
            state_.fpu_last_op = 0;
        } else { // 16-bit real format
            state_.fpu_control = u16(read_mem(base + 0, 2, seg));
            state_.fpu_status = u16(read_mem(base + 2, 2, seg) & ~0x3800u);
            state_.fpu_top = (read_mem(base + 2, 2, seg) >> 11) & 7;
            state_.fpu_tag = u16(read_mem(base + 4, 2, seg));
            const u16 ip_lo = u16(read_mem(base + 6, 2, seg));
            const u16 hi = u16(read_mem(base + 8, 2, seg));
            state_.fpu_last_ip = u32(ip_lo) | (u32((hi >> 12) & 0x0fu) << 16);
            state_.fpu_last_cs = 0;
            state_.fpu_last_op = u16(hi & 0x07ffu);
        }
        for (int i = 0; i < 8; ++i)
            state_.fpu[i].empty = ((state_.fpu_tag >> (i * 2)) & 3) == 3;
    };
    auto set_c = [&](bool c0, bool c2, bool c3) {
        fs = u16((fs & ~0x4700u) | (c0 ? 0x0100u : 0) | (c2 ? 0x0400u : 0) | (c3 ? 0x4000u : 0));
    };
    auto compare_status = [&](long double a, long double b) {
        // Intel PRM: C3/C2/C0 are 000 (greater), 001 (less),
        // 100 (equal), or 111 (unordered).
        if (std::isnan(a) || std::isnan(b)) set_c(true, true, true);
        else set_c(a < b, false, a == b);
    };
    auto set_fcomi_flags = [&](long double a, long double b) {
        const bool unordered = std::isnan(a) || std::isnan(b);
        set_flag(CF, unordered || a < b);
        set_flag(ZF, unordered || a == b);
        set_flag(PF, unordered);
        set_flag(OF, false);
        set_flag(SF, false);
        set_flag(AF, false);
        // FCOMI changes EFLAGS, not C0/C2/C3 in the x87 status word.
    };
    auto invalid = [&] { state_.fpu_invalid = true; fs |= 0x0001; };
    auto division_flags = [&](long double num, long double den) {
        if (den != 0.0L) return;
        if (num == 0.0L || std::isnan(num)) invalid();
        else fs |= 0x0004; // #Z
    };
    auto pop = [&] { bool empty; const long double v = fpu_pop(empty); if (empty) invalid(); return v; };
    auto st0 = [&] { return fpu_st(0); };
    auto setst = [&](int i, long double v) { fpu_set_st(i, v); };
    auto round_to_int = [&](i64& result) {
        const auto& r = fpu_st_register(0);
        if (r.ext80_valid) return round_ext80_to_i64(r, state_.fpu_control, result);
        long double v = r.value;
        switch (state_.fpu_control & 0x0c00u) {
        case 0x0400: v = std::floor(v); break;
        case 0x0800: v = std::ceil(v); break;
        case 0x0c00: v = std::trunc(v); break;
        default: v = std::nearbyint(v); break;
        }
        if (!std::isfinite(v) || v >= 9223372036854775808.0L || v < -9223372036854775808.0L)
            return false;
        result = i64(v);
        return true;
    };
    auto store_i32 = [&](u32 off, SegReg seg, bool popit) {
        i64 v;
        if (!round_to_int(v) || v < std::numeric_limits<i32>::min() || v > std::numeric_limits<i32>::max()) {
            invalid();
            write_mem(off, 0x80000000u, 4, seg);
        } else {
            write_mem(off, u32(v), 4, seg);
        }
        if (popit) pop();
    };
    auto store_i16 = [&](u32 off, SegReg seg, bool popit) {
        i64 v;
        if (!round_to_int(v) || v < std::numeric_limits<i16>::min() || v > std::numeric_limits<i16>::max()) {
            invalid();
            write_mem(off, 0x8000u, 2, seg);
        } else {
            write_mem(off, u32(v) & 0xffffu, 2, seg);
        }
        if (popit) pop();
    };

    switch (opcode) {
    case 0xd8:
        if (!reg_form) {
            const float f = std::bit_cast<float>(u32(read_rm(m, 4)));
            const long double v = f;
            switch (m.reg_field) {
            case 0: fpu_set_st(0, st0() + v); break;
            case 1: fpu_set_st(0, st0() * v); break;
            case 2: compare_status(st0(), v); break;
            case 3: compare_status(st0(), v); pop(); break;
            case 4: fpu_set_st(0, st0() - v); break;
            case 5: fpu_set_st(0, v - st0()); break;
            case 6: division_flags(st0(), v); fpu_set_st(0, st0() / v); break;
            case 7: division_flags(v, st0()); fpu_set_st(0, v / st0()); break;
            }
        } else {
            const int i = m.rm;
            switch (m.reg_field) {
            case 0: fpu_set_st(0, st0() + fpu_st(i)); break;
            case 1: fpu_set_st(0, st0() * fpu_st(i)); break;
            case 2: compare_status(st0(), fpu_st(i)); break;
            case 3: compare_status(st0(), fpu_st(i)); pop(); break;
            case 4: fpu_set_st(0, st0() - fpu_st(i)); break;
            case 5: fpu_set_st(0, fpu_st(i) - st0()); break;
            case 6: division_flags(st0(), fpu_st(i)); fpu_set_st(0, st0() / fpu_st(i)); break;
            case 7: division_flags(fpu_st(i), st0()); fpu_set_st(0, fpu_st(i) / st0()); break;
            }
        }
        break;
    case 0xd9:
        if (!reg_form) {
            switch (m.reg_field) {
            case 0: fpu_push(std::bit_cast<float>(u32(read_rm(m, 4)))); break;
            case 2: write_rm(m, std::bit_cast<u32>(float(st0())), 4); break;
            case 3: write_rm(m, std::bit_cast<u32>(float(st0())), 4); pop(); break;
            case 4: read_env(m.offset, m.segment); break;
            case 5: state_.fpu_control = u16(read_rm(m, 2)); break;
            case 6: write_env(m.offset, m.segment); state_.fpu_control |= 0x003fu; break;
            case 7: write_rm(m, state_.fpu_control, 2); break;
            default: break;
            }
        } else {
            switch (m.raw) {
            case 0xc0: case 0xc1: case 0xc2: case 0xc3:
            case 0xc4: case 0xc5: case 0xc6: case 0xc7:
                fpu_push(fpu_st_register(m.raw & 7)); break;
            case 0xc8: case 0xc9: case 0xca: case 0xcb:
            case 0xcc: case 0xcd: case 0xce: case 0xcf: {
                const int i = m.raw & 7;
                const FpuReg a = fpu_st_register(0); fpu_set_st(0, fpu_st_register(i)); fpu_set_st(i, a); break;
            }
            case 0xd0: break; // FNOP
            case 0xe0: fpu_set_st(0, change_sign(fpu_st_register(0), false)); break;                 // FCHS
            case 0xe1: fpu_set_st(0, change_sign(fpu_st_register(0), true)); break;       // FABS
            case 0xe4: compare_status(st0(), 0.0L); break; // FTST
            case 0xe5: { // FXAM
                const FpuReg& r = fpu_st_register(0);
                const bool negative = r.ext80_valid ? (r.ext80_sign_exp & 0x8000u) != 0
                                                     : std::signbit(r.value);
                fs = u16((fs & ~0x4700u) | fxam_class(r) | (negative ? 0x0200u : 0));
                // FXAM neither modifies the stack/tag word nor raises an x87 exception.
                return;
            }
            case 0xe8: fpu_push(1.0L); break;
            case 0xe9: fpu_push(3.32192809488736234787L); break;
            case 0xea: fpu_push(1.44269504088896340736L); break;
            case 0xeb: fpu_push(3.14159265358979323846L); break;
            case 0xec: fpu_push(0.30102999566398119521L); break;
            case 0xed: fpu_push(0.69314718055994530942L); break;
            case 0xee: fpu_push(0.0L); break;
            case 0xf0: fpu_set_st(0, std::exp2(st0()) - 1.0L); break;
            case 0xf1: {
                if (st0() < 0.0L || std::isnan(st0())) invalid();
                else if (st0() == 0.0L) fs |= 0x0004u;
                const long double x = pop();
                const long double y = st0();
                setst(0, y * std::log2(x));
            } break;
            case 0xf2: {
                if (std::fabs(st0()) >= 9223372036854775808.0L) { fs |= 0x0400u; break; }
                const long double t = std::tan(st0());
                fpu_set_st(0, t);
                fpu_push(1.0L);
                set_c(false, false, false);
            } break; // FPTAN
            case 0xf3: { const long double x = pop(); setst(0, std::atan2(st0(), x)); } break;
            case 0xf4: { // FXTRACT: ST(0)=significand, ST(1)=unbiased exponent
                const long double x = st0();
                if (x == 0.0L) fs |= 0x0004u; // #Z
                int e = 0;
                const long double mant = std::frexp(x, &e);
                const long double sig = std::isfinite(x) ? std::ldexp(mant, 1) : x;
                const long double exp = std::isfinite(x) ? static_cast<long double>(e - 1)
                                                         : (std::isnan(x) ? x : -INFINITY);
                fpu_set_st(0, exp);
                fpu_push(sig);
                break;
            }
            case 0xf5: case 0xf8: { // FPREM / FPREM1
                const long double x = st0();
                const long double y = fpu_st(1);
                if (!std::isfinite(x) || std::isnan(y) || y == 0.0L) {
                    fs |= 0x0001u; // #IA
                    set_c(true, true, false);
                    break;
                }
                if (x != 0 && std::isfinite(y) && std::ilogb(x) - std::ilogb(y) >= 64) {
                    // Vol. 2 permits an implementation-dependent reduction
                    // of 32..63 exponent bits per iteration. Choose 32.
                    const int shift = std::ilogb(x) - std::ilogb(y) - 32;
                    fpu_set_st(0, std::fmod(x, std::ldexp(y, shift)));
                    fs |= 0x0400u;
                    break;
                }
                int quotient = 0;
                long double r = std::remquo(x, y, &quotient);
                if (m.raw == 0xf8 && r != 0 && std::signbit(r) != std::signbit(x)) {
                    r += std::copysign(std::fabs(y), x);
                    quotient -= std::signbit(x) == std::signbit(y) ? 1 : -1;
                }
                const u32 qi = u32(quotient) & 7u;
                set_c((qi & 4) != 0, false, (qi & 2) != 0);
                fs = u16((fs & ~0x0200u) | ((qi & 1) ? 0x0200u : 0));
                fpu_set_st(0, r);
                break;
            }
            case 0xf6: state_.fpu_top = (state_.fpu_top + 1) & 7; break;
            case 0xf7: state_.fpu_top = (state_.fpu_top - 1) & 7; break;
            case 0xf9: {
                if (st0() < -1.0L || std::isnan(st0())) invalid();
                else if (st0() == -1.0L) fs |= 0x0004u;
                const long double x = pop();
                setst(0, st0() * std::log2(x + 1.0L));
            } break; // FYL2XP1
            case 0xfa: if (st0() < 0.0L) invalid(); fpu_set_st(0, std::sqrt(st0())); break;
            case 0xfb: { // FSINCOS: ST(0)=cos, ST(1)=sin
                const long double x = st0();
                if (std::fabs(x) >= 9223372036854775808.0L) { fs |= 0x0400u; break; }
                const long double s = std::sin(x);
                const long double c = std::cos(x);
                fpu_set_st(0, s);
                fpu_push(c);
                set_c(false, false, false);
                break;
            }
            case 0xfc: { // FRNDINT observes RC and does not narrow to a host integer.
                long double v = st0();
                switch (state_.fpu_control & 0x0c00u) {
                case 0x0400: v = std::floor(v); break;
                case 0x0800: v = std::ceil(v); break;
                case 0x0c00: v = std::trunc(v); break;
                default: v = std::nearbyint(v); break;
                }
                if (std::isfinite(st0()) && v != st0()) fs |= 0x20u;
                fpu_set_st(0, v);
                break;
            }
            case 0xfd: { // FSCALE leaves ST(1) and TOP intact.
                const long double exponent = std::trunc(fpu_st(1));
                if (std::isnan(exponent)) fpu_set_st(0, exponent);
                else {
                    const int e = int(std::clamp(exponent, -32768.0L, 32768.0L));
                    fpu_set_st(0, std::ldexp(st0(), e));
                }
                break;
            }
            case 0xfe: case 0xff: { // FSIN / FCOS
                const auto& r = fpu_st_register(0);
                if (single_trig_out_of_range(r)) { fs |= 0x0400u; break; }
                if (std::isfinite(r.value)) fs = u16(fs & ~0x0400u);
                fpu_set_st(0, m.raw == 0xfe ? std::sin(r.value) : std::cos(r.value));
                break;
            }
            default: invalid(); break;
            }
        }
        break;
    case 0xda:
        if (!reg_form) {
            const i32 v = i32(read_rm(m, 4));
            switch (m.reg_field) {
            case 0: fpu_set_st(0, st0() + v); break;
            case 1: fpu_set_st(0, st0() * v); break;
            case 2: compare_status(st0(), v); break;
            case 3: compare_status(st0(), v); pop(); break;
            case 4: fpu_set_st(0, st0() - v); break;
            case 5: fpu_set_st(0, v - st0()); break;
            case 6: division_flags(st0(), v); fpu_set_st(0, st0() / v); break;
            case 7: division_flags(v, st0()); fpu_set_st(0, v / st0()); break;
            }
        } else if ((m.raw & 0xe0) == 0xc0) {
            const bool cf = get_flag(CF), zf = get_flag(ZF), pf = get_flag(PF);
            bool take = false;
            if (m.raw < 0xc8) take = cf;
            else if (m.raw < 0xd0) take = zf;
            else if (m.raw < 0xd8) take = cf || zf;
            else take = pf;
            if (take) fpu_set_st(0, fpu_st_register(m.rm));
        } else if (m.raw == 0xe9) { compare_status(st0(), fpu_st(1)); pop(); pop(); }
        break;
    case 0xdb:
        if (!reg_form) {
            switch (m.reg_field) {
            case 0: fpu_push(i32(read_rm(m, 4))); break;
            case 2: store_i32(m.offset, m.segment, false); break;
            case 3: store_i32(m.offset, m.segment, true); break;
            case 5: { u8 b[10]{}; for (int i = 0; i < 10; ++i) b[i] = u8(read_mem(m.offset + u32(i), 1, m.segment)); fpu_push(from_ext80(b)); break; }
            case 7: { u8 b[10]; to_ext80(fpu_st_register(0), b); for (int i = 0; i < 10; ++i) write_mem(m.offset + u32(i), b[i], 1, m.segment); pop(); break; }
            default: break;
            }
        } else if ((m.raw & 0xe0) == 0xc0) {
            const bool cf = get_flag(CF), zf = get_flag(ZF), pf = get_flag(PF);
            bool take = false;
            if (m.raw < 0xc8) take = !cf;
            else if (m.raw < 0xd0) take = !zf;
            else if (m.raw < 0xd8) take = !cf && !zf;
            else take = !pf;
            if (take) fpu_set_st(0, fpu_st_register(m.rm));
        } else if (m.raw == 0xe2) { fs &= ~0x80ffu; state_.fpu_invalid = false; }
        else if (m.raw == 0xe3) { // FINIT
            state_.fpu_control = 0x037f; state_.fpu_status = 0; state_.fpu_top = 0; state_.fpu_tag = 0xffff;
            state_.fpu_last_ip = 0; state_.fpu_last_cs = 0; state_.fpu_last_op = 0;
            state_.fpu_invalid = false;
            for (auto& r : state_.fpu) { r.empty = true; r.ext80_valid = 0; }
        }
        else if ((m.raw & 0xf8) == 0xe8 || (m.raw & 0xf8) == 0xf0) {
            set_fcomi_flags(st0(), fpu_st(m.raw & 7));
        }
        break;
    case 0xdc:
        if (!reg_form) {
            const double d = std::bit_cast<double>(u64(read_mem(m.offset, 4, m.segment)) | (u64(read_mem(m.offset + 4, 4, m.segment)) << 32));
            switch (m.reg_field) {
            case 0: fpu_set_st(0, st0() + d); break;
            case 1: fpu_set_st(0, st0() * d); break;
            case 2: compare_status(st0(), d); break;
            case 3: compare_status(st0(), d); pop(); break;
            case 4: fpu_set_st(0, st0() - d); break;
            case 5: fpu_set_st(0, d - st0()); break;
            case 6: division_flags(st0(), d); fpu_set_st(0, st0() / d); break;
            case 7: division_flags(d, st0()); fpu_set_st(0, d / st0()); break;
            }
        } else {
            const int i = m.rm;
            switch (m.reg_field) {
            case 0: fpu_set_st(i, fpu_st(i) + st0()); break;
            case 1: fpu_set_st(i, fpu_st(i) * st0()); break;
            case 4: fpu_set_st(i, st0() - fpu_st(i)); break;
            case 5: fpu_set_st(i, fpu_st(i) - st0()); break;
            case 6: division_flags(st0(), fpu_st(i)); fpu_set_st(i, st0() / fpu_st(i)); break;
            case 7: division_flags(fpu_st(i), st0()); fpu_set_st(i, fpu_st(i) / st0()); break;
            }
        }
        break;
    case 0xdd:
        if (!reg_form) {
            switch (m.reg_field) {
            case 0: { const u64 v = u64(read_mem(m.offset, 4, m.segment)) | (u64(read_mem(m.offset + 4, 4, m.segment)) << 32); fpu_push(std::bit_cast<double>(v)); break; }
            case 2: { const double d = double(st0()); const u64 v = std::bit_cast<u64>(d); write_mem(m.offset, u32(v), 4, m.segment); write_mem(m.offset + 4, u32(v >> 32), 4, m.segment); break; }
            case 3: { const double d = double(st0()); const u64 v = std::bit_cast<u64>(d); write_mem(m.offset, u32(v), 4, m.segment); write_mem(m.offset + 4, u32(v >> 32), 4, m.segment); pop(); break; }
            case 4: { // FRSTOR
                read_env(m.offset, m.segment);
                for (int i = 0; i < 8; ++i) {
                    u8 b[10]{};
                    for (int j = 0; j < 10; ++j) b[j] = u8(read_mem(m.offset + env_size + u32(i * 10 + j), 1, m.segment));
                    const int idx = (state_.fpu_top + i) & 7;
                    state_.fpu[idx] = from_ext80(b);
                    // The tag word is indexed by physical register number.
                    state_.fpu[idx].empty = ((state_.fpu_tag >> (idx * 2)) & 3) == 3;
                }
                break;
            }
            case 6: { // FNSAVE
                write_env(m.offset, m.segment);
                for (int i = 0; i < 8; ++i) {
                    u8 b[10]{};
                    const int idx = (state_.fpu_top + i) & 7;
                    to_ext80(state_.fpu[idx].empty ? FpuReg{} : state_.fpu[idx], b);
                    for (int j = 0; j < 10; ++j) write_mem(m.offset + env_size + u32(i * 10 + j), b[j], 1, m.segment);
                }
                // FNSAVE re-initializes the FPU to its FINIT defaults.
                state_.fpu_control = 0x037f;
                state_.fpu_status = 0;
                state_.fpu_top = 0;
                state_.fpu_tag = 0xffff;
                state_.fpu_last_ip = 0;
                state_.fpu_last_cs = 0;
                state_.fpu_last_op = 0;
                state_.fpu_invalid = false;
                for (auto& r : state_.fpu) { r.empty = true; r.ext80_valid = 0; }
                break;
            }
            case 7: write_rm(m, status_word(), 2); break;
            default: break;
            }
        } else {
            const u8 sub = m.raw & 0xf8;
            if (sub == 0xc0) state_.fpu[(state_.fpu_top + m.rm) & 7].empty = true;
            else if (sub == 0xd0) fpu_set_st(m.rm, fpu_st_register(0));
            else if (sub == 0xd8) { fpu_set_st(m.rm, fpu_st_register(0)); pop(); }
            else if (sub == 0xe0) compare_status(st0(), fpu_st(m.rm));
            else if (sub == 0xe8) { compare_status(st0(), fpu_st(m.rm)); pop(); }
            fpu_update_tag();
        }
        break;
    case 0xde:
        if (!reg_form) {
            const i16 v = i16(u16(read_rm(m, 2)));
            switch (m.reg_field) {
            case 0: fpu_set_st(0, st0() + v); break;
            case 1: fpu_set_st(0, st0() * v); break;
            case 2: compare_status(st0(), v); break;
            case 3: compare_status(st0(), v); pop(); break;
            case 4: fpu_set_st(0, st0() - v); break;
            case 5: fpu_set_st(0, v - st0()); break;
            case 6: division_flags(st0(), v); fpu_set_st(0, st0() / v); break;
            case 7: division_flags(v, st0()); fpu_set_st(0, v / st0()); break;
            }
        } else {
            const int i = m.rm;
            switch (m.reg_field) {
            case 0: fpu_set_st(i, fpu_st(i) + st0()); pop(); break;
            case 1: fpu_set_st(i, fpu_st(i) * st0()); pop(); break;
            case 3: { compare_status(st0(), fpu_st(1)); pop(); pop(); break; }
            case 4: fpu_set_st(i, st0() - fpu_st(i)); pop(); break;
            case 5: fpu_set_st(i, fpu_st(i) - st0()); pop(); break;
            case 6: division_flags(st0(), fpu_st(i)); fpu_set_st(i, st0() / fpu_st(i)); pop(); break;
            case 7: division_flags(fpu_st(i), st0()); fpu_set_st(i, fpu_st(i) / st0()); pop(); break;
            }
        }
        break;
    case 0xdf:
        if (!reg_form) {
            switch (m.reg_field) {
            case 0: fpu_push(i16(u16(read_rm(m, 2)))); break;
            case 2: store_i16(m.offset, m.segment, false); break;
            case 3: store_i16(m.offset, m.segment, true); break;
            case 4: { u8 b[10]{}; for (int i = 0; i < 10; ++i) b[i] = u8(read_mem(m.offset + u32(i), 1, m.segment)); fpu_push(from_bcd80(b)); break; }
            case 5: { const u64 v = u64(read_mem(m.offset, 4, m.segment)) | (u64(read_mem(m.offset + 4, 4, m.segment)) << 32); fpu_push(from_i64(v)); break; }
            case 6: { u8 b[10]; to_bcd80(st0(), b); for (int i = 0; i < 10; ++i) write_mem(m.offset + u32(i), b[i], 1, m.segment); pop(); break; }
            case 7: {
                i64 v;
                if (!round_to_int(v)) { invalid(); v = std::numeric_limits<i64>::min(); }
                write_mem(m.offset, u32(v), 4, m.segment);
                write_mem(m.offset + 4, u32(u64(v) >> 32), 4, m.segment);
                pop();
                break;
            }
            default: break;
            }
        } else if (m.raw == 0xe0) set_reg16(0, status_word());
        else if ((m.raw & 0xf8) == 0xe8 || (m.raw & 0xf8) == 0xf0) {
            set_fcomi_flags(st0(), fpu_st(m.raw & 7));
            pop();
        }
        break;
    default: break;
    }
    // Summary status: any unmasked exception sets ES.
    if ((fs & 0x003fu) & ~(state_.fpu_control & 0x003fu)) fs |= 0x0080u;
    fpu_update_tag();
}

#if defined(OLDBOX_NATIVE_JIT)
// The emitter selects the operation during translation. Its RAM operand,
// when present, has already passed all segment, paging and bus checks.
template<u8 Opcode, u8 Kind, bool Memory>
bool Cpu::run_native_x87(Cpu* cpu, u32 ip, u32 opcode, u8* ram) noexcept {
    const u8 raw = u8(opcode);
    const int i = raw & 7;
    auto record = [&] {
        cpu->state_.fpu_last_ip = ip;
        cpu->state_.fpu_last_cs = cpu->state_.seg[unsigned(SegReg::cs)].selector;
        cpu->state_.fpu_last_op = u16(((Opcode & 7u) << 8) | raw);
    };
    auto invalid = [&] {
        cpu->state_.fpu_invalid = true;
        cpu->state_.fpu_status |= 0x0001;
    };
    auto pop = [&] {
        bool empty;
        cpu->fpu_pop_without_tag(empty);
        if (empty) invalid();
    };
    auto read_real = [&]() -> long double {
        if constexpr (Opcode == 0xdd || Opcode == 0xdc) {
            const u64 bits = u64(le32(ram)) | (u64(le32(ram + 4)) << 32);
            return std::bit_cast<double>(bits);
        } else {
            return std::bit_cast<float>(le32(ram));
        }
    };
    if constexpr (Memory && (Opcode == 0xd9 || Opcode == 0xdd)) {
        record();
        if constexpr (Kind == 0) {
            cpu->fpu_push_without_tag(read_real());
        } else {
            const auto value = cpu->fpu_st(0);
            if constexpr (Opcode == 0xd9) {
                put_le32(ram, std::bit_cast<u32>(float(value)));
            } else {
                const u64 bits = std::bit_cast<u64>(double(value));
                put_le32(ram, u32(bits));
                put_le32(ram + 4, u32(bits >> 32));
            }
            if constexpr (Kind == 3) pop();
        }
    } else if constexpr (Opcode == 0xd9) {
        record();
        if constexpr (Kind == 0xc0) cpu->fpu_push_without_tag(cpu->fpu_st_register(i));
        if constexpr (Kind == 0xc8) {
            const FpuReg first = cpu->fpu_st_register(0);
            cpu->fpu_set_st_without_tag(0, cpu->fpu_st_register(i));
            cpu->fpu_set_st_without_tag(i, first);
        }
        if constexpr (Kind == 0xe0) cpu->fpu_set_st_without_tag(0, change_sign(cpu->fpu_st_register(0), false));
        if constexpr (Kind == 0xe1) cpu->fpu_set_st_without_tag(0, change_sign(cpu->fpu_st_register(0), true));
        if constexpr (Kind == 0xe8) cpu->fpu_push_without_tag(1.0L);
        if constexpr (Kind == 0xee) cpu->fpu_push_without_tag(0.0L);
    } else if constexpr (Opcode == 0xdd) {
        record();
        cpu->fpu_set_st_without_tag(i, cpu->fpu_st_register(0));
        if constexpr (Kind == 3) pop();
    } else {
        constexpr bool dst_st0 = Memory || Opcode == 0xd8;
        const long double st0 = cpu->fpu_st(0);
        const long double other = Memory ? read_real() : cpu->fpu_st(i);
        // Clang can choose a different operand order for commutative
        // operations in the interpreter. With two NaNs that affects which
        // payload survives. Exit before changing FPU state in that case.
        if (std::isnan(st0) && std::isnan(other)) return false;
        record();
        long double result;
        if constexpr (Kind == 0) result = st0 + other;
        if constexpr (Kind == 1) result = st0 * other;
        if constexpr (Kind == 4) result = st0 - other;
        if constexpr (Kind == 5) result = other - st0;
        if constexpr (Kind == 6 || Kind == 7) {
            const long double num = Kind == 6 ? st0 : other;
            const long double den = Kind == 6 ? other : st0;
            if (den == 0.0L) {
                if (num == 0.0L || std::isnan(num)) invalid();
                else cpu->state_.fpu_status |= 0x0004;
            }
            result = num / den;
        }
        cpu->fpu_set_st_without_tag(dst_st0 ? 0 : i, result);
        if constexpr (Opcode == 0xde) pop();
    }
    auto& fs = cpu->state_.fpu_status;
    if ((fs & 0x003fu) & ~(cpu->state_.fpu_control & 0x003fu)) fs |= 0x0080u;
    return true;
}

Cpu::NativeX87 Cpu::native_x87(u8 opcode, u8 raw) {
    const bool memory = raw < 0xc0;
    const u8 kind = (raw >> 3) & 7;

    if (opcode == 0xd9) {
        if (memory) {
            switch (kind) {
            case 0: return run_native_x87<0xd9, 0, true>;
            case 2: return run_native_x87<0xd9, 2, true>;
            case 3: return run_native_x87<0xd9, 3, true>;
            default: return nullptr;
            }
        }
        if (raw < 0xc8) return run_native_x87<0xd9, 0xc0, false>;
        if (raw < 0xd0) return run_native_x87<0xd9, 0xc8, false>;
        switch (raw) {
        case 0xd0: return run_native_x87<0xd9, 0xd0, false>;
        case 0xe0: return run_native_x87<0xd9, 0xe0, false>;
        case 0xe1: return run_native_x87<0xd9, 0xe1, false>;
        case 0xe8: return run_native_x87<0xd9, 0xe8, false>;
        case 0xee: return run_native_x87<0xd9, 0xee, false>;
        default: return nullptr;
        }
    }
    if (opcode == 0xdd) {
        if (memory) {
            switch (kind) {
            case 0: return run_native_x87<0xdd, 0, true>;
            case 2: return run_native_x87<0xdd, 2, true>;
            case 3: return run_native_x87<0xdd, 3, true>;
            default: return nullptr;
            }
        }
        if (kind == 2) return run_native_x87<0xdd, 2, false>;
        if (kind == 3) return run_native_x87<0xdd, 3, false>;
        return nullptr;
    }

    auto binary = [kind]<u8 Opcode, bool Memory>() -> NativeX87 {
        switch (kind) {
        case 0: return run_native_x87<Opcode, 0, Memory>;
        case 1: return run_native_x87<Opcode, 1, Memory>;
        case 4: return run_native_x87<Opcode, 4, Memory>;
        case 5: return run_native_x87<Opcode, 5, Memory>;
        case 6: return run_native_x87<Opcode, 6, Memory>;
        case 7: return run_native_x87<Opcode, 7, Memory>;
        default: return nullptr;
        }
    };
    if (opcode == 0xd8) return memory ? binary.operator()<0xd8, true>() : binary.operator()<0xd8, false>();
    if (opcode == 0xdc) return memory ? binary.operator()<0xdc, true>() : binary.operator()<0xdc, false>();
    if (opcode == 0xde && !memory) return binary.operator()<0xde, false>();
    return nullptr;
}
#endif

} // namespace oldbox
