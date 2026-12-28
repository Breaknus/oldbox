#include "tests/cpu_harness.hpp"
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>

using namespace oldbox;
using namespace oldbox::test;

static double read_double(CpuHarness& h, u32 addr) {
    return std::bit_cast<double>(h.bus.read64(addr));
}

TEST(fpu_load_store_and_arithmetic) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8); // fld1
    h.emit(0xd9); h.emit(0xe8); // fld1
    h.emit(0xde); h.emit(0xc1); // faddp st1,st0
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3000); // fstp qword [0x3000]
    h.halt(); h.run(6);
    CHECK(std::fabs(read_double(h, 0x3000) - 2.0) < 1e-12);
    CHECK_EQ(h.cpu.state().fpu_top, 0);

    CpuHarness g;
    g.emit(0xd9); g.emit(0xeb); // fldpi
    g.emit(0xdd); g.emit(0x1d); g.emit32(0x3008);
    g.emit(0xf4); g.run(3);
    CHECK(std::fabs(read_double(g, 0x3008) - 3.14159265358979323846) < 1e-9);
}

TEST(fpu_arithmetic_and_constants) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8); // 1
    h.emit(0xd9); h.emit(0xee); // 0
    h.emit(0xd9); h.emit(0xe8); // 1
    h.emit(0xde); h.emit(0xc1); // st1 += st0 -> 1
    h.emit(0xde); h.emit(0xc1); // st1 += st0 -> 2
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3100);
    h.emit(0xf4); h.run(8);
    CHECK(std::fabs(read_double(h, 0x3100) - 2.0) < 1e-12);
    // SQRT(2)
    CpuHarness s;
    s.emit(0xd9); s.emit(0xe8); // 1
    s.emit(0xd9); s.emit(0xe8); // 1
    s.emit(0xde); s.emit(0xc1); // 2
    s.emit(0xd9); s.emit(0xfa); // fsqrt
    s.emit(0xdd); s.emit(0x1d); s.emit32(0x3200);
    s.emit(0xf4); s.run(7);
    CHECK(std::fabs(read_double(s, 0x3200) - std::sqrt(2.0)) < 1e-12);
}

TEST(fpu_integer_and_float_stores) {
    CpuHarness h;
    h.bus.write32(0x3000, 12345);
    h.emit(0xdb); h.emit(0x05); h.emit32(0x3000); // fild dword [0x3000]
    h.emit(0xdb); h.emit(0x1d); h.emit32(0x3004); // fistp dword [0x3004]
    h.emit(0xf4); h.run(4);
    CHECK_EQ(h.bus.read32(0x3004), 12345u);

    CpuHarness f;
    f.bus.write32(0x3010, 0x40490fdb); // 3.1415927f
    f.emit(0xd9); f.emit(0x05); f.emit32(0x3010); // fld dword
    f.emit(0xd9); f.emit(0x1d); f.emit32(0x3014); // fstp dword
    f.emit(0xf4); f.run(4);
    CHECK_EQ(f.bus.read32(0x3014), 0x40490fdbu);
}

TEST(fpu_compare_status_and_control) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8); // st0=1
    h.emit(0xd9); h.emit(0xe8); // st0=1, st1=1
    h.emit(0xd8); h.emit(0xd1); // fcom st1
    h.emit(0xdf); h.emit(0xe0); // fnstsw ax
    h.halt(); h.run(6);
    CHECK(h.r16(0) & 0x4000u);       // FPU C3 = equal
    CHECK(!(h.r16(0) & 0x0100u));    // FPU C0 = less
    CHECK(!(h.r16(0) & 0x0400u));    // FPU C2 = unordered
    CHECK_EQ((h.r16(0) & 0x3800u) >> 11, 6u); // TOP after two pushes
    // Control word load/store.
    CpuHarness c;
    c.bus.write16(0x3000, 0x037f);
    c.emit(0xd9); c.emit(0x2d); c.emit32(0x3000); // fldcw [0x3000]
    c.emit(0xd9); c.emit(0x3d); c.emit32(0x3004); // fnstcw [0x3004]
    c.emit(0xf4); c.run(4);
    CHECK_EQ(c.bus.read16(0x3004), 0x037fu);
}

TEST(fpu_compare_status_relations_and_stack) {
    // Intel PRM Vol. 2: C3/C2/C0 = 000 greater, 001 less, 100 equal,
    // 111 unordered. Exercise the decoder, including the two double-pop forms.
    enum class Source { stack, real32, real64, int32, int16 };
    struct Op { const char* name; u8 opcode; u8 modrm; Source source; int pops; };
    const Op ops[] = {
        {"fcom st1", 0xd8, 0xd1, Source::stack, 0},
        {"fcomp st1", 0xd8, 0xd9, Source::stack, 1},
        {"fcompp", 0xde, 0xd9, Source::stack, 2},
        {"fucom st1", 0xdd, 0xe1, Source::stack, 0},
        {"fucomp st1", 0xdd, 0xe9, Source::stack, 1},
        {"fucompp", 0xda, 0xe9, Source::stack, 2},
        {"fcom m32real", 0xd8, 0x15, Source::real32, 0},
        {"fcomp m32real", 0xd8, 0x1d, Source::real32, 1},
        {"fcom m64real", 0xdc, 0x15, Source::real64, 0},
        {"fcomp m64real", 0xdc, 0x1d, Source::real64, 1},
        {"ficom m32int", 0xda, 0x15, Source::int32, 0},
        {"ficomp m32int", 0xda, 0x1d, Source::int32, 1},
        {"ficom m16int", 0xde, 0x15, Source::int16, 0},
        {"ficomp m16int", 0xde, 0x1d, Source::int16, 1},
    };
    struct Relation { const char* name; u32 lhs; u32 rhs; u16 cc; };
    const Relation relations[] = {
        {"less", 0x3f800000u, 0x40000000u, 0x0100},
        {"equal", 0x40000000u, 0x40000000u, 0x4000},
        {"greater", 0x40400000u, 0x40000000u, 0x0000},
        {"NaN left", 0x7fc00000u, 0x40000000u, 0x4500},
        {"NaN right", 0x40000000u, 0x7fc00000u, 0x4500},
    };
    for (const auto& op : ops) for (const auto& rel : relations) {
        if ((op.source == Source::int32 || op.source == Source::int16) && rel.rhs == 0x7fc00000u)
            continue;
        CpuHarness h;
        h.state().fpu_status = rel.cc ^ 0x4500; // every condition bit starts inverted
        h.bus.write32(0x3000, rel.lhs);
        h.bus.write32(0x3004, rel.rhs);
        h.bus.write64(0x3010, std::bit_cast<u64>(double(std::bit_cast<float>(rel.rhs))));
        h.bus.write32(0x3018, 2);
        h.bus.write16(0x301c, 2);
        h.emit(0xd9); h.emit(0xe8); // sentinel: fld1
        if (op.source == Source::stack) {
            h.emit(0xd9); h.emit(0x05); h.emit32(0x3004); // fld rhs
        }
        h.emit(0xd9); h.emit(0x05); h.emit32(0x3000); // fld lhs
        h.emit(op.opcode); h.emit(op.modrm);
        switch (op.source) {
        case Source::stack: break;
        case Source::real32: h.emit32(0x3004); break;
        case Source::real64: h.emit32(0x3010); break;
        case Source::int32: h.emit32(0x3018); break;
        case Source::int16: h.emit32(0x301c); break;
        }
        h.emit(0xdf); h.emit(0xe0); // fnstsw ax
        h.halt(); h.run(10);
        const u16 sw = h.r16(0);
        const int initial_top = op.source == Source::stack ? 5 : 6;
        const int top = (initial_top + op.pops) & 7;
        bool popped_empty = true;
        for (int i = 0; i < op.pops; ++i) popped_empty &= h.state().fpu[(initial_top + i) & 7].empty;
        const float expected_top = op.pops == 0 ? std::bit_cast<float>(rel.lhs) :
            (op.source == Source::stack && op.pops == 1 ? std::bit_cast<float>(rel.rhs) : 1.0f);
        const long double actual_top = h.cpu.fpu_st(0);
        if ((sw & 0x4500u) != rel.cc || ((sw >> 11) & 7) != top ||
            !popped_empty || h.state().fpu[top].empty ||
            !(std::isnan(expected_top) ? std::isnan(actual_top) : actual_top == expected_top)) {
            oldbox::test::fail(__FILE__, __LINE__, std::format("{} {}: status {:#06x}, expected condition {:#06x}, TOP {}",
                op.name, rel.name, sw, rel.cc, top));
        }
    }
}

TEST(fpu_ftst_status_relations) {
    struct Case { u32 value; u16 cc; };
    const Case cases[] = {{0xbf800000u, 0x0100}, {0x00000000u, 0x4000},
                          {0x3f800000u, 0x0000}, {0x7fc00000u, 0x4500}};
    for (const auto& c : cases) {
        CpuHarness h;
        h.state().fpu_status = c.cc ^ 0x4500;
        h.bus.write32(0x3000, c.value);
        h.emit(0xd9); h.emit(0x05); h.emit32(0x3000); // fld m32real
        h.emit(0xd9); h.emit(0xe4); // ftst
        h.emit(0xdf); h.emit(0xe0); // fnstsw ax
        h.halt(); h.run(5);
        CHECK_EQ(h.r16(0) & 0x4500u, c.cc);
        CHECK_EQ((h.r16(0) >> 11) & 7u, 7u);
    }
}

TEST(fpu_fxam_exact_extended_classes) {
    // C3/C2/C0 are the class; C1 is the sign. The cached host value can
    // overflow to infinity, underflow to zero, or lose the sign of a NaN.
    struct Case { const char* name; u64 mantissa; u16 exponent; u16 cc; bool empty = false; };
    constexpr Case cases[] = {
        {"normal",          0x8000000000000000ull, 0x3fff, 0x0400},
        {"tiny normal",     0x8000000000000001ull, 0x0001, 0x0400},
        {"large normal",    0xffffffffffffffffull, 0x7ffe, 0x0400},
        {"denormal",        0x0000000000000001ull, 0x0000, 0x4400},
        {"pseudo-denormal", 0x8000000000000001ull, 0x0000, 0x0400},
        {"quiet NaN",       0xc000000000000001ull, 0x7fff, 0x0100},
        {"signaling NaN",   0x8000000000000001ull, 0x7fff, 0x0100},
        {"infinity",        0x8000000000000000ull, 0x7fff, 0x0500},
        {"zero",            0x0000000000000000ull, 0x0000, 0x4000},
        {"unnormal",        0x4000000000000000ull, 0x3fff, 0x0000},
        {"pseudo-zero",     0x0000000000000000ull, 0x3fff, 0x0000},
        {"pseudo-infinity", 0x0000000000000000ull, 0x7fff, 0x0000},
        {"pseudo-NaN",      0x4000000000000001ull, 0x7fff, 0x0000},
        {"empty",           0xc000000000000001ull, 0x7fff, 0x4100, true},
    };
    for (const auto& c : cases) for (u16 sign : {0, 0x8000}) {
        CpuHarness h;
        h.cpu.set_jit_enabled(false);
        h.bus.write64(0x3000, c.mantissa);
        h.bus.write16(0x3008, c.exponent | sign);
        h.bytes({0xd9, 0xe8}); // FLD1, sentinel below ST(0)
        h.bytes({0xdb, 0x2d}); h.emit32(0x3000); // FLD m80real
        if (c.empty) h.bytes({0xdd, 0xc0}); // FFREE ST(0), leaving the bits intact
        h.bytes({0xd9, 0xe5, 0xd9, 0xe5, 0xdf, 0xe0}); // FXAM twice; FNSTSW AX
        h.run(c.empty ? 3 : 2);

        auto& s = h.state();
        const u16 expected = c.cc | (sign ? 0x0200 : 0);
        s.fpu_status = (expected ^ 0x4700u) | 0x8025u; // invert all four C bits; retain exception flags
        s.eflags = 0x08d7u;
        const u16 status = expected | 0x8025u;
        // Preserve a nonempty special tag too, if one was supplied by the guest.
        if (!c.empty) s.fpu_tag |= u16(2u << (s.fpu_top * 2));
        const u16 tag = s.fpu_tag;
        const FpuReg reg = s.fpu[6];
        constexpr size_t value_bytes = std::numeric_limits<long double>::digits == 64
                                       ? 10 : sizeof(long double);
        for (int i = 0; i < 2; ++i) {
            h.cpu.step();
            if (s.fpu_status != status) {
                oldbox::test::fail(__FILE__, __LINE__, std::format("FXAM {} sign {:#06x}: status {:#06x}, expected {:#06x}",
                    c.name, sign, s.fpu_status, status));
            }
            CHECK_EQ(s.fpu_top, 6);
            CHECK_EQ(s.fpu_tag, tag);
            CHECK_EQ(s.eflags, 0x08d7u);
            CHECK_EQ(s.fpu_control, 0x037fu);
            CHECK(!s.fpu_invalid);
            CHECK_EQ(s.fpu[6].empty, c.empty);
            CHECK_EQ(s.fpu[6].ext80_valid, 1u);
            CHECK_EQ(s.fpu[6].ext80_sign_exp, c.exponent | sign);
            CHECK_EQ(s.fpu[6].ext80_significand, c.mantissa);
            CHECK(std::memcmp(&s.fpu[6].value, &reg.value, value_bytes) == 0);
            CHECK(!s.fpu[7].empty);
            CHECK_EQ(s.fpu[7].value, 1.0L);
        }
        h.cpu.step();
        CHECK_EQ(h.r16(0), status | (6u << 11));
    }
}

TEST(fpu_fxam_host_values) {
    struct Case { long double value; u16 cc; };
    const Case cases[] = {
        {1.0L, 0x0400}, {0.0L, 0x4000},
        {std::numeric_limits<long double>::infinity(), 0x0500},
        {std::numeric_limits<long double>::quiet_NaN(), 0x0100},
        // A subnormal double is well within the x87 normal exponent range.
        {std::numeric_limits<double>::denorm_min(), 0x0400},
        {std::numeric_limits<long double>::denorm_min(),
            std::numeric_limits<long double>::min_exponent == -16381 ? u16(0x4400) : u16(0x0400)},
    };
    for (const auto& c : cases) for (bool negative : {false, true}) for (bool empty : {false, true}) {
        CpuHarness h;
        h.state().fpu[0] = {std::copysign(c.value, negative ? -1.0L : 1.0L), empty};
        h.state().fpu_tag = empty ? 0xffff : 0xfffc;
        const u16 expected = (empty ? 0x4100 : c.cc) | (negative ? 0x0200 : 0);
        h.state().fpu_status = expected ^ 0x4700;
        h.bytes({0xd9, 0xe5, 0xdf, 0xe0}); // FXAM; FNSTSW AX
        h.run(2);
        CHECK_EQ(h.r16(0), expected);
        CHECK_EQ(h.state().fpu[0].empty, empty);
        CHECK_EQ(h.state().fpu[0].ext80_valid, 0u);
    }
}

TEST(fpu_change_sign_abs_and_exchange) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8); // 1
    h.emit(0xd9); h.emit(0xe8); // 1
    h.emit(0xd9); h.emit(0xe0); // fchs
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3000);
    h.emit(0xd9); h.emit(0xe1); // fabs
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3008);
    h.emit(0xf4); h.run(8);
    CHECK(read_double(h, 0x3000) == -1.0);
    CHECK(read_double(h, 0x3008) == 1.0);
}

TEST(fpu_environment_save_restore) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8); // fld1
    h.emit(0xd9); h.emit(0x35); h.emit32(0x3000); // fnstenv [0x3000]
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3080); // fstp [0x3080]
    h.emit(0xd9); h.emit(0x25); h.emit32(0x3000); // fldenv [0x3000]
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3088); // fstp [0x3088]
    h.emit(0xf4); h.run(10);
    CHECK(read_double(h, 0x3080) == 1.0);
    CHECK(read_double(h, 0x3088) == 1.0);
}

TEST(mmx_mov_and_packed_arithmetic) {
    CpuHarness h;
    h.bus.write64(0x3000, 0x0102030405060708ull);
    h.emit(0x0f); h.emit(0x6f); h.emit(0x05); h.emit32(0x3000); // movq mm0,[0x3000]
    h.emit(0x0f); h.emit(0x6f); h.emit(0x0d); h.emit32(0x3000); // movq mm1,[0x3000]
    h.emit(0x0f); h.emit(0xfc); h.emit(0xc1); // paddb mm0,mm1
    h.emit(0x0f); h.emit(0x7f); h.emit(0x05); h.emit32(0x3010); // movq [0x3010],mm0
    h.halt(); h.run(6);
    CHECK_EQ(h.bus.read64(0x3010), 0x020406080a0c0e10ull);

    CpuHarness g;
    g.state().mmx[0] = 0xffffffffffffffffull;
    g.state().mmx[1] = 0x0000000000000001ull;
    g.emit(0x0f); g.emit(0xfc); g.emit(0xc1); // paddb
    g.halt(); g.run(2);
    CHECK_EQ(g.state().mmx[0], 0xffffffffffffff00ull);
}

TEST(mmx_logic_compare_shift_and_pack) {
    CpuHarness h;
    h.state().mmx[0] = 0x1122334455667788ull;
    h.state().mmx[1] = 0x8877665544332211ull;
    h.emit(0x0f); h.emit(0xdb); h.emit(0xc1); // pand
    h.emit(0x0f); h.emit(0xeb); h.emit(0xc1); // por
    h.emit(0x0f); h.emit(0xef); h.emit(0xc1); // pxor
    h.halt(); h.run(4);
    CHECK_EQ(h.state().mmx[0], 0ull);

    CpuHarness c;
    c.state().mmx[0] = 0x0102030405060708ull;
    c.state().mmx[1] = 0x0102030405060708ull;
    c.emit(0x0f); c.emit(0x74); c.emit(0xc1); // pcmpeqb
    c.halt(); c.run(2);
    CHECK_EQ(c.state().mmx[0], 0xffffffffffffffffull);

    CpuHarness s;
    s.state().mmx[0] = 0x0102030405060708ull;
    s.emit(0x0f); s.emit(0x71); s.emit(0xd0); s.emit(0x04); // psrlw mm0,4
    s.halt(); s.run(2);
    CHECK_EQ(s.state().mmx[0], 0x0010003000500070ull);

    CpuHarness p;
    p.state().mmx[0] = 0x0000000001020304ull;
    p.state().mmx[1] = 0x0000000005060708ull;
    p.emit(0x0f); p.emit(0x60); p.emit(0xc1); // punpcklbw
    p.halt(); p.run(2);
    CHECK_EQ(p.state().mmx[0], 0x0501060207030804ull);
}

TEST(mmx_movd_and_emms) {
    CpuHarness h;
    h.set_r(1, 0xdeadbeef);
    h.emit(0x0f); h.emit(0x6e); h.emit(0xc1); // movd mm0, ecx
    h.emit(0x0f); h.emit(0x7e); h.emit(0xc3); // movd ebx, mm0
    h.emit(0x0f); h.emit(0x77); // emms
    h.halt(); h.run(5);
    CHECK_EQ(h.r(3), 0xdeadbeefu);
    CHECK_EQ(h.state().mmx[0] & 0xffffffffull, 0xdeadbeefull);
}

TEST(fpu_fcomi_sets_eflags_and_fcmov_uses_fpu_cc) {
    // FCOMI ST(0), ST(1): 1 == 1 -> ZF=1, CF=0, PF=0.
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8); // st0=1
    h.emit(0xd9); h.emit(0xe8); // st0=1, st1=1
    h.emit(0xdb); h.emit(0xf1); // fcomi st0, st1
    h.halt(); h.run(6);
    CHECK(h.flag(ZF));
    CHECK(!h.flag(CF));
    CHECK(!h.flag(PF));

    // FCOMI with 1 < 3 sets CF, and FCMOVB moves ST(1) into ST(0).
    CpuHarness g;
    g.emit(0xd9); g.emit(0xe8); // 1
    g.emit(0xd9); g.emit(0xe8); // 1
    g.emit(0xd9); g.emit(0xe8); // 1
    g.emit(0xd9); g.emit(0xe8); // st0=1
    g.emit(0xd9); g.emit(0xe8); // st0=1, st1=1
    // Make ST(0)=1, ST(1)=3 by pushing 3 onto the stack via FILD.
    g.bus.write32(0x3000, 3);
    g.emit(0xdb); g.emit(0x05); g.emit32(0x3000); // fild dword 3 -> st0=3
    // FCMOVB uses EFLAGS.CF, so use FCOMI to establish 1 < 3.
    g.emit(0xd9); g.emit(0xe8); // st0=1, st1=3
    g.emit(0xdb); g.emit(0xf1); // fcomi st0, st1: 1 < 3 -> CF=1
    g.emit(0xda); g.emit(0xc1); // fcmovb st0, st1
    g.emit(0xdd); g.emit(0x1d); g.emit32(0x3008); // fstp qword
    g.emit(0xf4); g.run(20);
    CHECK(std::fabs(read_double(g, 0x3008) - 3.0) < 1e-12);
}

TEST(fpu_fcomip_sets_eflags_and_pops) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8);
    h.emit(0xd9); h.emit(0xe8);
    h.emit(0xdf); h.emit(0xf1); // fcomip st0, st1
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3010); // st0 should still be 1.0
    h.emit(0xf4); h.run(8);
    CHECK(h.flag(ZF));
    CHECK(!h.flag(CF));
    CHECK(std::fabs(read_double(h, 0x3010) - 1.0) < 1e-12);
}

TEST(mmx_packed_multiply_add_sad_and_saturation) {
    // PMADDWD: [1,2] * [1,1] + [-1,3] * [1,1] -> dwords 3, 2.
    {
        CpuHarness h;
        h.state().mmx[0] = 0x0003FFFF'00020001ull;
        h.state().mmx[1] = 0x00010001'00010001ull;
        h.emit(0x0f); h.emit(0xf5); h.emit(0xc1); // pmaddwd
        h.halt(); h.run(2);
        CHECK_EQ(h.state().mmx[0], 0x00000002'00000003ull);
    }
    // PMULHUW is an SSE extension, absent on Pentium II.
    {
        CpuHarness h;
        h.state().mmx[0] = 0xffffffffffffffffull;
        h.state().mmx[1] = 0xffffffffffffffffull;
        h.emit(0x0f); h.emit(0xe4); h.emit(0xc1);
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6);
    }
    // PMULHW -2 * 3 = -6 -> high word 0xffff.
    {
        CpuHarness h;
        h.state().mmx[0] = 0xfffefffefffefffeull;
        h.state().mmx[1] = 0x0003000300030003ull;
        h.emit(0x0f); h.emit(0xe5); h.emit(0xc1);
        h.halt(); h.run(2);
        CHECK_EQ(h.state().mmx[0], 0xffffffffffffffffull);
    }
    // PSADBW: |1-4| + |2-5| + |3-6| + |4-7| = 12 in the low word.
    {
        CpuHarness h;
        h.state().mmx[0] = 0x0403020104030201ull;
        h.state().mmx[1] = 0x0706050407060504ull;
        h.emit(0x0f); h.emit(0xf6); h.emit(0xc1);
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6); // PSADBW requires SSE
    }
    // PSUBSW saturates at -32768.
    {
        CpuHarness h;
        h.state().mmx[0] = 0x8000800080008000ull;
        h.state().mmx[1] = 0x0001000100010001ull;
        h.emit(0x0f); h.emit(0xe9); h.emit(0xc1);
        h.halt(); h.run(2);
        CHECK_EQ(h.state().mmx[0], 0x8000800080008000ull);
    }
    // PAVGW: (1+4+1)/2 = 3, (2+5+1)/2 = 4.
    {
        CpuHarness h;
        h.state().mmx[0] = 0x0002000200020002ull;
        h.state().mmx[1] = 0x0005000500050005ull;
        h.emit(0x0f); h.emit(0xe3); h.emit(0xc1);
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6); // PAVGW requires SSE
    }
    // PMINSW signed: min(-5, 3) = -5.
    {
        CpuHarness h;
        h.state().mmx[0] = 0xfffbfffbfffbfffbull;
        h.state().mmx[1] = 0x0003000300030003ull;
        h.emit(0x0f); h.emit(0xea); h.emit(0xc1);
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6); // PMINSW requires SSE
    }
}

TEST(mmx_pshufw_packuswb_movmskb_and_byte_shifts) {
    CpuHarness h;
    h.state().mmx[0] = 0x4444333322221111ull;
    h.emit(0x0f); h.emit(0x70); h.emit(0xc0); h.emit(0x1b); // pshufw mm0,mm0,0x1b
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 6); // PSHUFW requires SSE

    CpuHarness p;
    p.state().mmx[0] = 0x000200010000ffffull;
    p.state().mmx[1] = 0x0006000500040003ull;
    p.emit(0x0f); p.emit(0x67); p.emit(0xc1); // packuswb
    p.halt(); p.run(2);
    CHECK_EQ(p.state().mmx[0], 0x0605040302010000ull);

    CpuHarness m;
    m.state().mmx[0] = 0x8080808000000001ull;
    m.emit(0x0f); m.emit(0xd7); m.emit(0xc0); // pmovmskb eax, mm0
    m.cpu.step();
    CHECK_EQ(m.cpu.last_exception_vector(), 6); // PMOVMSKB requires SSE

    CpuHarness d;
    d.state().mmx[0] = 0x1122334455667788ull;
    d.emit(0x0f); d.emit(0x73); d.emit(0xd8); d.emit(0x02); // psrldq mm0,2
    d.cpu.step();
    CHECK_EQ(d.cpu.last_exception_vector(), 6); // no MMX PSRLDQ
}

TEST(fpu_fbld_fbstp_bcd_roundtrip) {
    CpuHarness h;
    h.bus.write32(0x3000, 123456789);
    h.emit(0xdb); h.emit(0x05); h.emit32(0x3000); // fild dword 123456789
    h.emit(0xdf); h.emit(0x35); h.emit32(0x3000); // fbstp [0x3000]
    h.emit(0xdf); h.emit(0x25); h.emit32(0x3000); // fbld [0x3000]
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3010); // fstp qword
    h.emit(0xf4); h.run(10);
    CHECK_EQ(h.bus.read8(0x3000), 0x89u);
    CHECK_EQ(h.bus.read8(0x3001), 0x67u);
    CHECK_EQ(h.bus.read8(0x3002), 0x45u);
    CHECK_EQ(h.bus.read8(0x3003), 0x23u);
    CHECK_EQ(h.bus.read8(0x3004), 0x01u);
    CHECK(std::fabs(read_double(h, 0x3010) - 123456789.0) < 1e-6);
}

TEST(fpu_fild_negative_and_fist_rounding) {
    {
        CpuHarness h;
        h.bus.write32(0x3000, 0xffffcfc7u); // -12345
        h.emit(0xdb); h.emit(0x05); h.emit32(0x3000); // fild dword
        h.emit(0xdb); h.emit(0x1d); h.emit32(0x3004); // fistp dword
        h.halt(); h.run(4);
        CHECK_EQ(h.bus.read32(0x3004), 0xffffcfc7u);
    }
    // Round-to-nearest-even, floor, ceil and truncate.
    for (u32 cw : {0x037fu, 0x077fu, 0x0b7fu, 0x0f7fu}) {
        for (double value : {2.5, 3.5, -2.5, -3.5}) {
            CpuHarness h;
            h.bus.write16(0x3000, u16(cw));
            h.bus.write64(0x3010, std::bit_cast<u64>(value));
            h.emit(0xd9); h.emit(0x2d); h.emit32(0x3000); // fldcw
            h.emit(0xdd); h.emit(0x05); h.emit32(0x3010); // fld qword
            h.emit(0xdb); h.emit(0x1d); h.emit32(0x3020); // fistp dword
            h.halt(); h.run(6);
            i64 expected = 0;
            switch (cw & 0x0c00u) {
            case 0x0400: expected = i64(std::floor(value)); break;
            case 0x0800: expected = i64(std::ceil(value)); break;
            case 0x0c00: expected = i64(std::trunc(value)); break;
            default: expected = i64(std::nearbyint(value)); break;
            }
            CHECK_EQ(i32(h.bus.read32(0x3020)), i32(expected));
        }
    }
    // FISTTP belongs to SSE3 and must fault on Pentium II.
    CpuHarness h;
    h.bus.write64(0x3010, std::bit_cast<u64>(-2.9));
    h.emit(0xdd); h.emit(0x05); h.emit32(0x3010); // fld qword
    h.emit(0xdb); h.emit(0x0d); h.emit32(0x3020); // fisttp dword
    h.cpu.step(); h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 6);
    CHECK_EQ(h.bus.read32(0x3020), 0u);
}

TEST(fpu_fcomi_clears_of_sf_af) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8); // st0 = 1
    h.emit(0xd9); h.emit(0xe8); // st0 = 1, st1 = 1
    h.emit(0xdb); h.emit(0xf1); // fcomi st0, st1
    h.halt(); h.run(4);
    CHECK_EQ(h.flag(OF) != 0, false);
    CHECK_EQ(h.flag(SF) != 0, false);
    CHECK_EQ(h.flag(AF) != 0, false);
    CHECK_EQ(h.flag(ZF) != 0, true);
    CHECK_EQ(h.flag(CF) != 0, false);
    CHECK_EQ(h.flag(PF) != 0, false);
}

TEST(fpu_fstenv_saves_control_word_then_masks_exceptions) {
    CpuHarness h;
    h.bus.write16(0x3000, 0x0300); // all exception masks clear
    h.emit(0xd9); h.emit(0x2d); h.emit32(0x3000); // fldcw
    h.emit(0xd9); h.emit(0x35); h.emit32(0x3010); // fnstenv
    h.emit(0xd9); h.emit(0x3d); h.emit32(0x3020); // fnstcw
    h.halt(); h.run(5);
    CHECK_EQ(h.bus.read16(0x3010), 0x0300u); // saved CW is the original
    CHECK_EQ(h.bus.read16(0x3020), 0x033fu); // internal CW now masks exceptions
}

TEST(fpu_fprem_and_fprem1_quotient_bits) {
    CpuHarness h;
    h.bus.write32(0x3000, 3);
    h.bus.write32(0x3004, 10);
    h.emit(0xdb); h.emit(0x05); h.emit32(0x3000); // fild 3
    h.emit(0xdb); h.emit(0x05); h.emit32(0x3004); // fild 10 -> st0=10, st1=3
    h.emit(0xd9); h.emit(0xf8);                    // fprem
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3010);  // fstp qword
    h.emit(0xf4); h.run(8);
    CHECK(std::fabs(read_double(h, 0x3010) - 1.0) < 1e-12);
    CHECK(!(h.state().fpu_status & 0x0100u)); // C0 = quotient bit 2
    CHECK(h.state().fpu_status & 0x0200u); // C1 = quotient bit 0
    CHECK(!(h.state().fpu_status & 0x0400u)); // C2 = 0 (complete)
    CHECK(h.state().fpu_status & 0x4000u); // C3 = quotient bit 1

    CpuHarness g;
    g.bus.write32(0x3000, 4);
    g.bus.write32(0x3004, 10);
    g.emit(0xdb); g.emit(0x05); g.emit32(0x3000); // 4
    g.emit(0xdb); g.emit(0x05); g.emit32(0x3004); // 10
    g.emit(0xd9); g.emit(0xf5);                    // fprem1
    g.emit(0xdd); g.emit(0x1d); g.emit32(0x3010);
    g.emit(0xf4); g.run(8);
    CHECK(std::fabs(read_double(g, 0x3010) - 2.0) < 1e-12); // 10 rem 4 = 2
}

TEST(fpu_fsincos_fptan_and_fxtract) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xee);       // fldz
    h.emit(0xd9); h.emit(0xfb);       // fsincos -> st0=cos=1, st1=sin=0
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3000); // st0
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3008); // st1
    h.emit(0xf4); h.run(8);
    CHECK(std::fabs(read_double(h, 0x3000) - 1.0) < 1e-12);
    CHECK(std::fabs(read_double(h, 0x3008)) < 1e-12);

    CpuHarness t;
    t.emit(0xd9); t.emit(0xee);       // fldz
    t.emit(0xd9); t.emit(0xf2);       // fptan -> st0=tan=0, then push 1
    t.emit(0xdd); t.emit(0x1d); t.emit32(0x3000); // st0=1
    t.emit(0xdd); t.emit(0x1d); t.emit32(0x3008); // st1=0
    t.emit(0xf4); t.run(8);
    CHECK(std::fabs(read_double(t, 0x3000) - 1.0) < 1e-12);
    CHECK(std::fabs(read_double(t, 0x3008)) < 1e-12);

    CpuHarness x;
    x.bus.write32(0x3000, 8);
    x.emit(0xdb); x.emit(0x05); x.emit32(0x3000); // fild 8
    x.emit(0xd9); x.emit(0xf4);                    // fxtract -> st0=1 (significand), st1=3
    x.emit(0xdd); x.emit(0x1d); x.emit32(0x3010);
    x.emit(0xdd); x.emit(0x1d); x.emit32(0x3018);
    x.emit(0xf4); x.run(8);
    CHECK(std::fabs(read_double(x, 0x3010) - 1.0) < 1e-12);
    CHECK(std::fabs(read_double(x, 0x3018) - 3.0) < 1e-12);
}

static void check_single_trig_range(u8 modrm) {
    struct Operand {
        u64 bits;
        u16 exponent;
        bool extended;
        bool outside;
    };
    const Operand operands[] = {
        {0x8000000000000000ull, 0x403e, true, true},  // 2^63
        {0x8000000000000001ull, 0x403e, true, true},  // 2^63 + 1
        {0xffffffffffffffffull, 0x403d, true, false}, // 2^63 - 0.5
        {0, 0, true, false},                         // extended zero
        {0x43e0000000000000ull, 0, false, true},      // binary64 2^63
        {0x43e0000000000001ull, 0, false, true},      // above 2^63
        {0x43dfffffffffffffull, 0, false, false},     // immediately below 2^63
        {std::bit_cast<u64>(1.570796012878418), 0, false, false},
        {0, 0, false, false},                        // binary64 zero
    };
    constexpr u64 neighbor_mantissa = 0xabcdef0123456789ull;
    for (bool negative : {false, true}) {
        for (const auto& operand : operands) {
            CpuHarness h;
            h.cpu.set_jit_enabled(false);
            const u16 status = u16(0x4300u | (negative ? 0x0005u : 0u));
            h.state().fpu_status = status;
            h.state().fpu_invalid = negative;
            h.state().fpu_control = 0x077f;
            h.bus.write64(0x3000, neighbor_mantissa);
            h.bus.write16(0x3008, 0x4001);
            h.bytes({0xdb, 0x2d}); h.emit32(0x3000); // FLD m80real, preserved ST(1)
            h.run(1);

            if (!operand.outside) {
                // C2 must be cleared even after a previous range rejection.
                h.bus.write64(0x3010, 0x8000000000000000ull);
                h.bus.write16(0x3018, 0x403e);
                h.bytes({0xdb, 0x2d}); h.emit32(0x3010);
                h.bytes({0xd9, modrm, 0xdd, 0xd8}); // FSIN/FCOS; FSTP ST0
                h.run(3);
                CHECK_EQ(h.state().fpu_status, u16(status | 0x0400));
            }

            const u64 bits = operand.bits | (!operand.extended && negative ? (u64(1) << 63) : 0);
            const u16 se = u16(operand.exponent | (negative ? 0x8000 : 0));
            h.bus.write64(0x3020, bits);
            h.bus.write16(0x3028, se);
            h.bytes({u8(operand.extended ? 0xdb : 0xdd), u8(operand.extended ? 0x2d : 0x05)});
            h.emit32(0x3020); // FLD m80real or m64real
            h.run(1);
            const auto source = h.state().fpu[6];
            h.bytes({0xd9, modrm, 0xdf, 0xe0}); // FSIN/FCOS; FNSTSW AX
            h.run(2);

            const u16 expected_status = u16(status | (operand.outside ? 0x0400 : 0));
            CHECK_EQ(h.state().fpu_status, expected_status);
            CHECK_EQ(h.r16(0), u16(expected_status | 0x3000));
            CHECK_EQ(h.state().fpu_top, 6u);
            CHECK_EQ(h.state().fpu_tag, 0x0fffu);
            CHECK_EQ(h.state().fpu_control, 0x077fu);
            CHECK_EQ(h.state().fpu_invalid, negative);
            const auto& neighbor = h.state().fpu[7];
            CHECK(!neighbor.empty);
            CHECK_EQ(neighbor.ext80_valid, 1u);
            CHECK_EQ(neighbor.ext80_sign_exp, 0x4001u);
            CHECK_EQ(neighbor.ext80_significand, neighbor_mantissa);
            const auto& result = h.state().fpu[6];
            CHECK(!result.empty);
            if (operand.outside) {
                CHECK_EQ(result.value, source.value);
                CHECK_EQ(result.ext80_valid, source.ext80_valid);
                if (operand.extended) {
                    h.bytes({0xdb, 0x3d}); h.emit32(0x3030); // FSTP m80real
                    h.run(1);
                    CHECK_EQ(h.bus.read64(0x3030), bits);
                    CHECK_EQ(h.bus.read16(0x3038), se);
                } else {
                    h.bytes({0xdd, 0x1d}); h.emit32(0x3030); // FSTP m64real
                    h.run(1);
                    CHECK_EQ(h.bus.read64(0x3030), bits);
                }
            } else {
                CHECK_EQ(result.ext80_valid, 0u);
                CHECK(std::fabs(result.value) <= 1.0L);
                // Near 2^63, range acceptance is exact but arithmetic may
                // use a rounded host operand. Check small arguments separately.
                if (std::fabs(source.value) < 2.0L) {
                    const double x = double(source.value);
                    const double expected = modrm == 0xfe ? std::sin(x) : std::cos(x);
                    CHECK(std::fabs(result.value - expected) < 1e-12L);
                    if (x == 0.0) {
                        CHECK_EQ(result.value, modrm == 0xfe ? 0.0L : 1.0L);
                        CHECK_EQ(std::signbit(result.value), modrm == 0xfe && negative);
                    }
                }
            }
        }
    }
}

TEST(fpu_fsin_range_status) {
    check_single_trig_range(0xfe);
}

TEST(fpu_fcos_range_status) {
    check_single_trig_range(0xff);
}

TEST(fpu_fcmovnb_uses_eflags_cf) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8); // 1
    h.bus.write32(0x3000, 5);
    h.emit(0xdb); h.emit(0x05); h.emit32(0x3000); // 5 on top: st0=5, st1=1
    h.emit(0xd9); h.emit(0xe8); // st0=1, st1=5
    h.cpu.set_flag(CF, false);
    h.emit(0xdb); h.emit(0xc1); // fcmovnb st0, st1 -> 5
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3010);
    h.emit(0xf4); h.run(10);
    CHECK(std::fabs(read_double(h, 0x3010) - 5.0) < 1e-12);
}

TEST(fpu_divide_by_zero_and_invalid_status_flags) {
    CpuHarness h;
    h.emit(0xd9); h.emit(0xe8); // 1
    h.emit(0xd9); h.emit(0xee); // 0
    h.emit(0xd8); h.emit(0xf9); // fdivr st0,st1 -> 1/0
    h.emit(0xdd); h.emit(0x1d); h.emit32(0x3000);
    h.emit(0xf4); h.run(6);
    CHECK(h.state().fpu_status & 0x0004u); // ZE
    CHECK(std::isinf(read_double(h, 0x3000)));

    CpuHarness g;
    g.emit(0xd9); g.emit(0xe8); // 1
    g.emit(0xd9); g.emit(0xe0); // fchs -> -1
    g.emit(0xd9); g.emit(0xfa); // fsqrt -> invalid
    g.emit(0xf4); g.run(5);
    CHECK(g.state().fpu_status & 0x0001u); // IE
    CHECK(std::isnan(g.cpu.fpu_st(0)));
}

TEST(fpu_fist_out_of_range_stores_indefinite) {
    CpuHarness h;
    h.bus.write64(0x3000, 0x4000000000000000ull); // 2^62, outside i32
    h.emit(0xdf); h.emit(0x2d); h.emit32(0x3000); // fild qword
    h.emit(0xdb); h.emit(0x15); h.emit32(0x3008); // fist dword [3008h]
    h.emit(0xf4); h.run(5);
    CHECK(h.state().fpu_status & 0x0001u); // IE
    CHECK_EQ(h.bus.read32(0x3008), 0x80000000u);
}

TEST(fpu_exact_i64_roundtrip) {
    constexpr u64 values[] = {0, 1, ~u64(0), 0x0020000000000001ull,
        0x6b926b926b926b92ull, 0x946d946d946d946eull,
        0x7fffffffffffffffull, 0x8000000000000000ull};
    for (u16 rc : {0, 0x400, 0x800, 0xc00}) for (u64 value : values) {
        CpuHarness h;
        h.state().fpu_control = u16(0x037f | rc);
        h.bus.write64(0x3000, value);
        h.bytes({0xdf, 0x2d}); h.emit32(0x3000); // FILD m64int
        h.bytes({0xdf, 0x3d}); h.emit32(0x3010); // FISTP m64int
        h.run(2);
        CHECK_EQ(h.bus.read64(0x3010), value);
        CHECK_EQ(h.state().fpu_status & 1u, 0u);
        CHECK_EQ(h.state().fpu_top, 0);
        CHECK_EQ(h.state().fpu_tag, 0xffffu);
    }
}

TEST(fpu_exact_i64_stack_and_extended_image) {
    constexpr u64 value = 0x6b926b926b926b92ull;
    CpuHarness h;
    h.bus.write64(0x3000, value);
    h.bytes({0xdf, 0x2d}); h.emit32(0x3000); // FILD m64int
    h.bytes({0xd9, 0xc0, 0xd9, 0xe0, 0xd9, 0xc9}); // FLD ST0; FCHS; FXCH ST1
    h.bytes({0xdd, 0x35}); h.emit32(0x3100); // FNSAVE
    h.bytes({0xdd, 0x25}); h.emit32(0x3100); // FRSTOR
    h.bytes({0xdb, 0x3d}); h.emit32(0x3020); // FSTP m80real
    h.bytes({0xdb, 0x2d}); h.emit32(0x3020); // FLD m80real
    h.bytes({0xdd, 0xd0}); // FST ST0 (self copy)
    h.bytes({0xdf, 0x3d}); h.emit32(0x3030); // FISTP m64int
    h.bytes({0xd9, 0xe1}); // FABS
    h.bytes({0xdf, 0x3d}); h.emit32(0x3040); // FISTP m64int
    h.run(12);
    CHECK_EQ(h.bus.read64(0x311c), value << 1);
    CHECK_EQ(h.bus.read16(0x3124), 0x403du);
    CHECK_EQ(h.bus.read64(0x3126), value << 1);
    CHECK_EQ(h.bus.read16(0x312e), 0xc03du);
    CHECK_EQ(h.bus.read64(0x3020), value << 1);
    CHECK_EQ(h.bus.read16(0x3028), 0x403du);
    CHECK_EQ(h.bus.read64(0x3030), value);
    CHECK_EQ(h.bus.read64(0x3040), value);
    CHECK_EQ(h.state().fpu_tag, 0xffffu);
}

TEST(fpu_exact_i64_register_moves_and_arithmetic_invalidation) {
    constexpr u64 value = 0x6b926b926b926b92ull;
    CpuHarness h;
    h.bus.write64(0x3000, value);
    h.bytes({0xdf, 0x2d}); h.emit32(0x3000); // FILD
    h.bytes({0xd9, 0xe8, 0xda, 0xc1, 0xdd, 0xd9}); // FLD1; FCMOVB ST1; FSTP ST1
    h.state().eflags |= CF;
    h.bytes({0xdf, 0x3d}); h.emit32(0x3010); // FISTP
    h.bytes({0xdf, 0x2d}); h.emit32(0x3000); // FILD
    h.bytes({0xd8, 0xe0}); // FSUB ST0, ST0
    h.bytes({0xdf, 0x3d}); h.emit32(0x3020); // FISTP
    h.run(8);
    CHECK_EQ(h.bus.read64(0x3010), value);
    CHECK_EQ(h.bus.read64(0x3020), 0u);
    CHECK_EQ(h.state().fpu_tag, 0xffffu);
}

TEST(fpu_exact_i64_sign_and_rounding_boundaries) {
    // Negating INT64_MIN gives +2^63 as an extended real, which is outside
    // the signed integer range. Negating it again must recover INT64_MIN.
    for (bool negate_back : {false, true}) {
        CpuHarness h;
        h.bus.write64(0x3000, 0x8000000000000000ull);
        h.bytes({0xdf, 0x2d}); h.emit32(0x3000);
        h.bytes({0xd9, 0xe1}); // FABS
        if (negate_back) h.bytes({0xd9, 0xe0});
        h.bytes({0xdf, 0x3d}); h.emit32(0x3010);
        h.run(negate_back ? 4 : 3);
        CHECK_EQ(h.bus.read64(0x3010), 0x8000000000000000ull);
        CHECK_EQ(h.state().fpu_status & 1u, negate_back ? 0u : 1u);
    }
    // Extended 2^63-0.5: its rounded integer depends on RC. The host's
    // 53-bit value alone is already +2^63, losing both the value and the tie.
    for (u16 rc : {0, 0x400, 0x800, 0xc00}) {
        CpuHarness h;
        h.state().fpu_control = u16(0x037f | rc);
        h.bus.write64(0x3000, 0xffffffffffffffffull);
        h.bus.write16(0x3008, 0x403d);
        h.bytes({0xdb, 0x2d}); h.emit32(0x3000);
        h.bytes({0xdf, 0x3d}); h.emit32(0x3010);
        h.run(2);
        const bool overflow = rc == 0 || rc == 0x800;
        CHECK_EQ(h.bus.read64(0x3010), overflow ? 0x8000000000000000ull : 0x7fffffffffffffffull);
        CHECK_EQ(h.state().fpu_status & 1u, overflow ? 1u : 0u);
    }
}

TEST(fpu_exact_i64_reset_and_mmx_invalidation) {
    for (auto op : {0xdbe3u, 0x0f77u, 0x0f6eu, 0u}) { // FNINIT, EMMS, MOVD, CPU RESET
        CpuHarness h;
        h.bus.write64(0x3000, 0x6b926b926b926b92ull);
        h.bytes({0xdf, 0x2d}); h.emit32(0x3000);
        h.cpu.step();
        CHECK_EQ(h.state().fpu[7].ext80_valid, 1u);
        if (op) {
            h.emit(u8(op >> 8)); h.emit(u8(op));
            if (op == 0x0f6e) h.emit(0xc0); // MOVD MM0, EAX
            h.cpu.step();
        } else h.cpu.reset();
        for (const auto& reg : h.state().fpu) CHECK_EQ(reg.ext80_valid, 0u);
    }
}

namespace {
constexpr u32 x87_operand = 0x9000;
constexpr u32 x87_handler = 0x3000;

void setup_x87_segment_fault(CpuHarness& h) {
    h.cpu.set_jit_enabled(false);
    h.state().idtr_base = 0x600;
    h.state().idtr_limit = 0x7ff;
    for (u32 vector : {6u, 7u, 12u, 13u}) {
        h.bus.write32(0x600 + 8 * vector, (0x08u << 16) | x87_handler);
        h.bus.write32(0x604 + 8 * vector, 0x00008e00);
    }
    h.bus.write32(x87_handler, 0xcf04c483); // add esp,4; iretd
    h.set_r(5, x87_operand);
    auto& s = h.state();
    // A nonempty stack, exact extended values and nondefault environment.
    // 2^32 also exercises invalid integer conversion in narrower stores.
    s.fpu_top = 6;
    s.fpu[6] = {4294967296.0L, false, 1, 0x401f, 0x8000000000000000ull};
    s.fpu[7] = {2.0L, false};
    s.fpu_tag = 0x0fff;
    s.fpu_control = 0x0740;
    s.fpu_status = 0x4500;
    s.fpu_last_ip = 0x2345;
    s.fpu_last_cs = 0x08;
    s.fpu_last_op = 0x1e8;
}

void check_x87_state(const CpuState& actual, const CpuState& expected) {
    CHECK_EQ(actual.fpu_top, expected.fpu_top);
    CHECK_EQ(actual.fpu_control, expected.fpu_control);
    CHECK_EQ(actual.fpu_status, expected.fpu_status);
    CHECK_EQ(actual.fpu_tag, expected.fpu_tag);
    CHECK_EQ(actual.fpu_last_ip, expected.fpu_last_ip);
    CHECK_EQ(actual.fpu_last_cs, expected.fpu_last_cs);
    CHECK_EQ(actual.fpu_last_op, expected.fpu_last_op);
    CHECK_EQ(actual.fpu_invalid, expected.fpu_invalid);
    for (int i = 0; i < 8; ++i) {
        const auto& a = actual.fpu[i];
        const auto& b = expected.fpu[i];
        CHECK(a.value == b.value);
        CHECK_EQ(a.empty, b.empty);
        CHECK_EQ(a.ext80_valid, b.ext80_valid);
        CHECK_EQ(a.ext80_sign_exp, b.ext80_sign_exp);
        CHECK_EQ(a.ext80_significand, b.ext80_significand);
    }
}
}

TEST(fpu_memory_operand_segment_boundaries) {
    struct Op { u8 opcode, field; unsigned width; bool write; bool env16 = false; };
    const Op ops[] = {
        {0xd8, 0, 4, false},  // FADD m32real
        {0xd8, 3, 4, false},  // FCOMP m32real
        {0xd9, 0, 4, false},  // FLD m32real
        {0xd9, 2, 4, true},   // FST m32real
        {0xd9, 3, 4, true},   // FSTP m32real
        {0xd9, 5, 2, false},  // FLDCW
        {0xd9, 7, 2, true},   // FNSTCW
        {0xda, 0, 4, false},  // FIADD m32int
        {0xdb, 0, 4, false},  // FILD m32int
        {0xdb, 2, 4, true},   // FIST m32int
        {0xdb, 3, 4, true},   // FISTP m32int
        {0xdb, 5, 10, false}, // FLD m80real
        {0xdb, 7, 10, true},  // FSTP m80real
        {0xdc, 0, 8, false},  // FADD m64real
        {0xdc, 3, 8, false},  // FCOMP m64real
        {0xdd, 0, 8, false},  // FLD m64real
        {0xdd, 2, 8, true},   // FST m64real
        {0xdd, 3, 8, true},   // FSTP m64real
        {0xdd, 7, 2, true},   // FNSTSW
        {0xde, 0, 2, false},  // FIADD m16int
        {0xde, 3, 2, false},  // FICOMP m16int
        {0xdf, 0, 2, false},  // FILD m16int
        {0xdf, 2, 2, true},   // FIST m16int
        {0xdf, 3, 2, true},   // FISTP m16int
        {0xdf, 4, 10, false}, // FBLD
        {0xdf, 5, 8, false},  // FILD m64int
        {0xdf, 6, 10, true},  // FBSTP
        {0xdf, 7, 8, true},   // FISTP m64int
        {0xd9, 4, 14, false, true}, {0xd9, 4, 28, false}, // FLDENV
        {0xd9, 6, 14, true, true},  {0xd9, 6, 28, true},  // FNSTENV
        {0xdd, 4, 94, false, true}, {0xdd, 4, 108, false}, // FRSTOR
        {0xdd, 6, 94, true, true},  {0xdd, 6, 108, true},  // FNSAVE
    };
    for (const auto& op : ops) for (bool ds_override : {false, true}) {
        CpuHarness exact, fault;
        const auto seg = unsigned(ds_override ? SegReg::ds : SegReg::ss);
        const u32 last_byte = x87_operand + op.width - 1;
        // EBP normally selects SS, including for an environment image.
        // The explicit DS override must use DS instead.
        for (auto* h : {&exact, &fault}) {
            setup_x87_segment_fault(*h);
            if (ds_override) h->emit(0x3e);
            if (op.env16) h->emit(0x66);
            h->bytes({op.opcode, u8(0x45 | (op.field << 3)), 0});
            for (unsigned i = 0; i < op.width; ++i)
                h->bus.write8(x87_operand + i, op.write ? 0xa5 : 0);
            // Even the last byte of a reserved environment field counts
            // toward the memory operand. Keep canaries outside both ends.
            h->bus.write8(x87_operand - 1, 0x5a);
            h->bus.write8(last_byte + 1, 0x5a);
        }
        exact.state().seg[seg].limit = last_byte;
        fault.state().seg[seg].limit = last_byte - 1;
        const auto before = fault.state();
        exact.cpu.step();
        CHECK_EQ(exact.cpu.last_exception_vector(), -1);
        CHECK_EQ(exact.eip(), exact.code);
        CHECK_EQ(exact.bus.read8(x87_operand - 1), 0x5a);
        CHECK_EQ(exact.bus.read8(last_byte + 1), 0x5a);

        fault.cpu.step();
        CHECK_EQ(fault.cpu.last_exception_vector(), ds_override ? 13 : 12);
        CHECK_EQ(fault.eip(), x87_handler);
        CHECK_EQ(fault.bus.read32(fault.r(4) + 4), before.eip);
        check_x87_state(fault.state(), before);
        for (unsigned i = 0; i < op.width; ++i)
            CHECK_EQ(fault.bus.read8(x87_operand + i), op.write ? 0xa5 : 0);
        CHECK_EQ(fault.bus.read8(x87_operand - 1), 0x5a);
        CHECK_EQ(fault.bus.read8(last_byte + 1), 0x5a);

        // Relax the offending descriptor and restart through the real
        // exception frame. The instruction must now have the same effect
        // as one successful execution with its entire operand in bounds.
        if (fault.eip() != x87_handler) continue;
        fault.state().seg[seg].limit = last_byte;
        fault.cpu.clear_last_exception();
        fault.cpu.step(); // discard error code
        fault.cpu.step(); // iretd
        CHECK_EQ(fault.eip(), before.eip);
        fault.cpu.step();
        CHECK_EQ(fault.cpu.last_exception_vector(), -1);
        CHECK_EQ(fault.eip(), exact.eip());
        CHECK_EQ(fault.r(4), before.gpr[4]);
        check_x87_state(fault.state(), exact.state());
        for (unsigned i = 0; i < op.width; ++i)
            CHECK_EQ(fault.bus.read8(x87_operand + i), exact.bus.read8(x87_operand + i));
    }
}

TEST(fpu_memory_operand_checks_access_before_state_changes) {
    for (bool write : {false, true}) {
        CpuHarness h;
        setup_x87_segment_fault(h);
        h.state().seg[unsigned(SegReg::ds)].access = write ? 0x90 : 0x98;
        h.bytes({0x3e, 0xdd, u8(write ? 0x5d : 0x45), 0}); // FSTP / FLD m64real
        h.bus.write64(x87_operand, 0xaabbccdddeadbeefull);
        const auto before = h.state();
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 13);
        CHECK_EQ(h.eip(), x87_handler);
        CHECK_EQ(h.bus.read32(h.r(4) + 4), before.eip);
        CHECK_EQ(h.bus.read64(x87_operand), 0xaabbccdddeadbeefull);
        check_x87_state(h.state(), before);
    }
}

TEST(fpu_memory_operand_nm_and_invalid_encoding_priority) {
    const std::pair<u8, u8> invalid[] = {
        {0xd9, 1}, {0xdb, 1}, {0xdb, 4}, {0xdb, 6},
        {0xdd, 1}, {0xdd, 5}, {0xdf, 1},
    };
    for (const auto& [opcode, field] : invalid) {
        for (u32 unavailable : {0u, 4u, 8u}) {
            CpuHarness h;
            setup_x87_segment_fault(h);
            h.state().cr0 |= unavailable;
            h.state().seg[unsigned(SegReg::ss)].limit = x87_operand - 1;
            h.bytes({opcode, u8(0x45 | (field << 3)), 0});
            h.bus.write64(x87_operand, 0xaabbccdddeadbeefull);
            const auto before = h.state();
            h.cpu.step();
            CHECK_EQ(h.cpu.last_exception_vector(), unavailable ? 7 : 6);
            CHECK_EQ(h.eip(), x87_handler);
            CHECK_EQ(h.bus.read32(h.r(4)), before.eip);
            CHECK_EQ(h.bus.read64(x87_operand), 0xaabbccdddeadbeefull);
            check_x87_state(h.state(), before);
        }
    }
    // #NM also precedes a segment fault for a valid memory instruction.
    for (u32 unavailable : {4u, 8u}) {
        CpuHarness h;
        setup_x87_segment_fault(h);
        h.state().cr0 |= unavailable;
        h.state().seg[unsigned(SegReg::ss)].limit = x87_operand - 1;
        h.bytes({0xdd, 0x5d, 0}); // FSTP m64real
        const auto before = h.state();
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 7);
        CHECK_EQ(h.bus.read32(h.r(4)), before.eip);
        check_x87_state(h.state(), before);
    }
}
