#include "tests/cpu_harness.hpp"
#include <cmath>
#include <limits>

using namespace oldbox;
using namespace oldbox::test;

// Regressions found while comparing the interpreter against the Pentium Pro
// Family Developer's Manual (Volumes 1-3) and the Pentium II datasheet.
namespace {

void gate(CpuHarness& h, int vector, u16 selector, u32 off, u8 type = 0x8e) {
    const u32 g = 0x600 + u32(vector) * 8;
    h.bus.write16(g, u16(off));
    h.bus.write16(g + 2, selector);
    h.bus.write8(g + 4, 0);
    h.bus.write8(g + 5, type);
    h.bus.write16(g + 6, u16(off >> 16));
}

void install_idt(CpuHarness& h, std::initializer_list<int> vectors) {
    h.state().idtr_base = 0x600;
    h.state().idtr_limit = 0x7ff;
    h.bus.write8(0x3000, 0xf4); // handler: hlt
    for (int v : vectors) gate(h, v, 0x08, 0x3000);
}

void segment_desc(CpuHarness& h, u32 at, u32 base, u32 limit, u8 access, u8 flags = 0) {
    h.bus.write16(at, u16(limit & 0xffff));
    h.bus.write16(at + 2, u16(base & 0xffff));
    h.bus.write8(at + 4, u8(base >> 16));
    h.bus.write8(at + 5, access);
    h.bus.write8(at + 6, u8(((limit >> 16) & 0x0f) | (flags & 0xf0)));
    h.bus.write8(at + 7, u8(base >> 24));
}

void call_gate_desc(CpuHarness& h, u32 at, u16 selector, u32 offset, u8 access = 0xec, u8 params = 0) {
    h.bus.write16(at, u16(offset & 0xffff));
    h.bus.write16(at + 2, selector);
    h.bus.write8(at + 4, params);
    h.bus.write8(at + 5, access);
    h.bus.write16(at + 6, u16(offset >> 16));
}

void enter_v86(CpuHarness& h, u32 eip = 0x1000, u16 cs = 0, u16 ss = 0x2000,
               u32 esp = 0x800, u32 iopl = 3, u32 extra_flags = IF) {
    auto& s = h.cpu.state();
    s.mode = CpuMode::virtual86;
    s.cr0 = 0x60000001;
    s.eflags = 2u | VM | (iopl << 12) | extra_flags;
    for (int i = 0; i < 6; ++i) {
        s.seg[i].selector = 0;
        s.seg[i].base = 0;
        s.seg[i].limit = 0xffff;
        s.seg[i].flags = 0;
        s.seg[i].access = i == 1 ? 0x9b : 0x93;
        s.seg[i].valid = true;
    }
    s.seg[1].selector = cs;
    s.seg[1].base = u32(cs) << 4;
    s.seg[2].selector = ss;
    s.seg[2].base = u32(ss) << 4;
    s.eip = eip;
    s.gpr[4] = esp;
    h.code = (u32(cs) << 4) + eip;
}

} // namespace

TEST(audit_parity_flag_is_even_and_jp_uses_it) {
    for (u8 input : {u8(0x00), u8(0x01), u8(0x03), u8(0x7f), u8(0xff)}) {
        CpuHarness h;
        h.set_r(1, input); // CL
        h.emit(0xf6); h.emit(0xc1); h.emit(0xc0); // test cl, c0h
        h.emit(0x7a); h.emit(0x04); // jp taken
        h.emit(0xb0); h.emit(0x01); // mov al, 1 (not taken)
        h.emit(0xeb); h.emit(0x02); // jmp done
        h.emit(0xb0); h.emit(0x02); // mov al, 2 (taken)
        h.cpu.step();
        const bool even = ((input & 0xc0u) == 0 || (input & 0xc0u) == 0xc0u);
        CHECK_EQ(h.flag(PF) != 0, even);
        h.cpu.step();
        h.cpu.step();
        CHECK_EQ(h.r(0) & 0xffu, even ? 2u : 1u);
    }
}

TEST(audit_parity_covers_all_low_byte_values) {
    CpuHarness h;
    h.enter_flat_protected();
    h.emit(0x85); h.emit(0xc0); // test eax, eax
    for (u32 high : {0u, 0x12345600u, 0xffffff00u}) {
        for (u32 low = 0; low < 256; ++low) {
            h.state().eip = h.code - 2;
            h.set_r(0, high | low);
            h.cpu.step();
            unsigned bits = 0;
            for (unsigned bit = 0; bit < 8; ++bit) bits += (low >> bit) & 1u;
            CHECK_EQ(h.flag(PF) != 0, bits % 2 == 0);
        }
    }
}

TEST(audit_mov_from_segment_zero_extends_32bit_register) {
    CpuHarness h;
    h.enter_flat_protected();
    h.set_r(3, 0xdeadbeef);
    h.emit(0x8c); h.emit(0xdb); // mov ebx, ds
    h.cpu.step();
    CHECK_EQ(h.r(3), 0x10u); // DS selector; upper half cleared

    CpuHarness g;
    g.enter_flat_protected();
    g.set_r(3, 0xdeadbeef);
    g.emit(0x66); g.emit(0x8c); g.emit(0xdb); // mov bx, ds
    g.cpu.step();
    CHECK_EQ(g.r(3), 0xdead0010u); // 16-bit operand size preserves the upper half
}

TEST(audit_lar_reports_nonpresent_descriptor) {
    CpuHarness h;
    h.enter_flat_protected();
    segment_desc(h, 0x528, 0x12000, 0x1fff, 0x12); // valid data, P=0
    h.state().gdtr_limit = 0x2f;
    h.set_r(0, 0x28);
    h.emit(0x0f); h.emit(0x02); h.emit(0xc0); // lar eax, eax
    h.cpu.step();
    CHECK(h.flag(ZF));
    CHECK_EQ(h.r(0), 0x1200u);
}

TEST(audit_ud0_raises_invalid_opcode) {
    CpuHarness h;
    h.enter_flat_protected();
    install_idt(h, {6});
    h.bytes({0x0f, 0xff});
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 6);
    CHECK_EQ(h.state().eip, 0x3000u);
    CHECK_EQ(h.bus.read32(h.r(4)), 0x1000u);
}

TEST(audit_mov_from_segment_rejects_register_fields_6_and_7) {
    for (u8 modrm : {u8(0xf0), u8(0xf8)}) { // /6 and /7
        CpuHarness h;
        h.enter_flat_protected();
        h.emit(0x8c); h.emit(modrm);
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6); // #UD
    }
}

TEST(audit_mov_to_segment_not_present_raises_np_or_ss) {
    {
        CpuHarness h;
        h.enter_flat_protected();
        install_idt(h, {11});
        h.bus.write8(0x515, 0x12); // GDT[2] data, DPL0, P=0
        h.set_r(0, 0x10);
        h.emit(0x8e); h.emit(0xd8); // mov ds, ax
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 11); // #NP
        CHECK_EQ(h.cpu.last_exception_error(), 0x10u);
    }
    {
        CpuHarness h;
        h.enter_flat_protected();
        install_idt(h, {12});
        h.bus.write8(0x515, 0x12); // GDT[2] writable data, P=0
        h.set_r(0, 0x10);
        h.emit(0x8e); h.emit(0xd0); // mov ss, ax
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 12); // #SS
        CHECK_EQ(h.cpu.last_exception_error(), 0x10u);
    }
}

TEST(audit_current_ss_modrm_limit_uses_resolved_segment) {
    struct Operand { std::initializer_list<u8> bytes; u32 ebp; };
    const Operand operands[] = {
        {{0x8b, 0x45, 0x00}, 0x9000},             // mov eax,[ebp]
        {{0x36, 0x8b, 0x06}, 0x9000},             // mov eax,ss:[esi]
        {{0x67, 0x8b, 0x46, 0x00}, 0xabcd9000},  // mov eax,[bp] with 16-bit address size
        {{0x8b, 0x04, 0x8c}, 0x9000},             // mov eax,[esp+ecx*4]
    };
    for (const auto& operand : operands) {
        for (u32 limit : {0x8fffu, 0x9001u, 0x9003u}) {
            CpuHarness h;
            h.enter_flat_protected();
            install_idt(h, {12});
            gate(h, 13, 0x08, 0x3100);
            h.state().seg[2].limit = limit;
            h.set_r(0, 0xdeadbeef);
            h.set_r(1, 0x400);
            h.set_r(5, operand.ebp);
            h.set_r(6, 0x9000);
            h.bus.write32(0x9000, 0xabcdeff0);
            h.bytes(operand.bytes);
            h.cpu.step();
            CHECK(!h.state().shutdown);
            if (limit == 0x9003) { // last byte exactly on the limit
                CHECK_EQ(h.cpu.last_exception_vector(), -1);
                CHECK_EQ(h.eip(), h.code);
                CHECK_EQ(h.r(0), 0xabcdeff0u);
                CHECK_EQ(h.r(4), 0x8000u);
            } else {
                CHECK_EQ(h.cpu.last_exception_vector(), 12);
                CHECK_EQ(h.cpu.last_exception_error(), 0u);
                CHECK_EQ(h.eip(), 0x3000u);
                CHECK_EQ(h.r(0), 0xdeadbeefu);
                CHECK_EQ(h.r(4), 0x7ff0u);
                CHECK_EQ(h.bus.read32(0x7ff0), 0u);
                CHECK_EQ(h.bus.read32(0x7ff4), 0x1000u); // includes prefix
                CHECK_EQ(h.bus.read32(0x7ff8), 0x08u);
            }
            CHECK_EQ(h.bus.read32(0x9000), 0xabcdeff0u);
        }
    }
}

TEST(audit_current_ss_ds_override_keeps_ds_limit_behavior) {
    for (bool ds_fault : {false, true}) {
        CpuHarness h;
        h.enter_flat_protected();
        install_idt(h, {13});
        h.state().seg[2].limit = 0x8fff;
        if (ds_fault) h.state().seg[3].limit = 0x8fff;
        h.set_r(0, 0xdeadbeef);
        h.set_r(5, 0x9000);
        h.bus.write32(0x9000, 0xabcdeff0);
        h.bytes({0x3e, 0x8b, 0x45, 0x00}); // mov eax,ds:[ebp]
        h.cpu.step();
        CHECK(!h.state().shutdown);
        if (ds_fault) {
            CHECK_EQ(h.cpu.last_exception_vector(), 13);
            CHECK_EQ(h.cpu.last_exception_error(), 0x10u);
            CHECK_EQ(h.bus.read32(h.r(4)), 0x10u);
            CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
            CHECK_EQ(h.r(0), 0xdeadbeefu);
        } else {
            CHECK_EQ(h.cpu.last_exception_vector(), -1);
            CHECK_EQ(h.r(0), 0xabcdeff0u);
            CHECK_EQ(h.r(4), 0x8000u);
        }
    }
}

TEST(audit_current_ss_pop_limit_restores_stack_and_destination) {
    for (bool memory_destination : {false, true}) {
        for (bool fault : {false, true}) {
            CpuHarness h;
            h.enter_flat_protected();
            install_idt(h, {12, 13});
            // POP [ESP] reads a valid dword at ESP, increments ESP and
            // then attempts the store at ESP+4 (outside the limit on fault).
            const u32 last_byte = memory_destination ? 0x8007 : 0x8003;
            h.state().seg[2].limit = last_byte - (fault ? 2 : 0);
            h.set_r(0, 0xdeadbeef);
            h.bus.write32(0x8000, 0xabcdeff0);
            h.bus.write32(0x8004, 0x13579bdf);
            if (memory_destination) h.bytes({0x8f, 0x04, 0x24}); // pop [esp]
            else h.emit(0x58); // pop eax
            h.cpu.step();
            CHECK(!h.state().shutdown);
            CHECK_EQ(h.bus.read32(0x8000), 0xabcdeff0u);
            if (fault) {
                CHECK_EQ(h.cpu.last_exception_vector(), 12);
                CHECK_EQ(h.cpu.last_exception_error(), 0u);
                CHECK_EQ(h.eip(), 0x3000u);
                CHECK_EQ(h.r(4), 0x7ff0u); // exception frame below original ESP
                CHECK_EQ(h.bus.read32(0x7ff0), 0u);
                CHECK_EQ(h.bus.read32(0x7ff4), 0x1000u);
                CHECK_EQ(h.r(0), 0xdeadbeefu);
                CHECK_EQ(h.bus.read32(0x8004), 0x13579bdfu);
            } else {
                CHECK_EQ(h.cpu.last_exception_vector(), -1);
                CHECK_EQ(h.r(4), 0x8004u);
                CHECK_EQ(h.r(0), memory_destination ? 0xdeadbeefu : 0xabcdeff0u);
                CHECK_EQ(h.bus.read32(0x8004), memory_destination ? 0xabcdeff0u : 0x13579bdfu);
            }
        }
    }
}

TEST(audit_current_ss_expand_down_segment_limit) {
    for (bool modrm : {false, true}) {
        // B=0: valid offsets 9000h..FFFFh, including the full width.
        for (u32 offset : {0x8fffu, 0x9000u, 0xfffcu, 0xfffeu}) {
            CpuHarness h;
            h.enter_flat_protected();
            install_idt(h, {12, 13});
            auto& ss = h.state().seg[2];
            ss.access = 0x96;
            ss.flags = 0;
            ss.limit = 0x8fff;
            h.set_r(4, 0xa000);
            h.set_r(5, offset);
            h.set_r(0, 0xdeadbeef);
            h.bus.write32(offset, 0xabcdeff0);
            if (modrm) h.bytes({0x89, 0x45, 0x00}); // mov [ebp],eax
            else { h.bytes({0x36, 0xa3}); h.emit32(offset); } // mov ss:[offset],eax
            h.cpu.step();
            CHECK(!h.state().shutdown);
            if (offset == 0x9000 || offset == 0xfffc) {
                CHECK_EQ(h.cpu.last_exception_vector(), -1);
                CHECK_EQ(h.r(4), 0xa000u);
                CHECK_EQ(h.bus.read32(offset), 0xdeadbeefu);
            } else {
                CHECK_EQ(h.cpu.last_exception_vector(), 12);
                CHECK_EQ(h.cpu.last_exception_error(), 0u);
                CHECK_EQ(h.r(4), 0x9ff0u);
                CHECK_EQ(h.bus.read32(0x9ff0), 0u);
                CHECK_EQ(h.bus.read32(0x9ff4), 0x1000u);
                CHECK_EQ(h.bus.read32(offset), 0xabcdeff0u);
                CHECK_EQ(h.r(0), 0xdeadbeefu);
            }
        }
    }
}

TEST(audit_current_ss_real_and_v86_limit_behavior) {
    {
        CpuHarness h;
        h.reset_real();
        h.bus.write16(0xffff, 0xabcd);
        h.bytes({0x36, 0xa1, 0xff, 0xff}); // mov ax,ss:[ffffh]
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), -1);
        CHECK_EQ(h.r16(0), 0xabcdu);
    }
    {
        CpuHarness h;
        h.enter_flat_protected();
        h.state().gdtr_limit = 0x2f;
        segment_desc(h, 0x528, 0x2000, 0x67, 0x89); // 32-bit TSS
        h.bus.write32(0x2004, 0x9000);
        h.bus.write16(0x2008, 0x10);
        h.set_r(0, 0x28);
        h.bytes({0x0f, 0x00, 0xd8}); // ltr ax
        h.cpu.step();
        CHECK_EQ(h.state().tr, 0x28u);
        install_idt(h, {12});
        enter_v86(h, 0x1100, 0, 0x2000);
        h.set_r(0, 0xdeadbeef);
        h.bytes({0x36, 0xa1, 0xff, 0xff});
        h.cpu.step();
        CHECK(!h.state().shutdown);
        CHECK_EQ(h.cpu.last_exception_vector(), 12);
        CHECK_EQ(h.cpu.last_exception_error(), 0x2000u); // existing V86 behavior
        CHECK_EQ(h.eip(), 0x3000u);
        CHECK_EQ(h.r(0), 0xdeadbeefu);
        CHECK_EQ(h.bus.read32(h.r(4)), 0x2000u);
        CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1100u);
    }
}

TEST(audit_sti_delays_maskable_interrupts_by_one_instruction) {
    CpuHarness h;
    h.enter_flat_protected();
    install_idt(h, {0x20});
    h.emit(0xfb);                      // sti
    h.emit(0xb8); h.emit32(0x12345678); // mov eax,...
    h.emit(0xf4);                      // hlt
    int calls = 0;
    h.cpu.set_inta_cycle([&] { return calls++ == 0 ? 0x20 : -1; });
    h.cpu.step(); // STI
    CHECK(h.flag(IF));
    h.cpu.step(); // the following MOV must execute before the IRQ
    CHECK_EQ(h.r(0), 0x12345678u);
    CHECK_EQ(calls, 0);
    CHECK_EQ(h.cpu.last_interrupt(), 0u);
    h.cpu.step(); // now the interrupt is delivered
    CHECK_EQ(calls, 1);
    CHECK_EQ(h.cpu.last_interrupt(), 0x20u);
    CHECK_EQ(h.state().eip, 0x3001u);
}

TEST(audit_loop_and_jcxz_mask_eip_by_operand_size_not_address_size) {
    {
        // 32-bit operand size, 16-bit address size: CX is the counter, but the
        // target is a 32-bit EIP and must not wrap at 64 KiB.
        CpuHarness h;
        h.enter_flat_protected();
        h.set_eip(0x10000); h.code = 0x10000;
        h.set_r(1, 2);
        h.emit(0x67); h.emit(0xe2); h.emit(0x05); // loop rel8 (CX), target 10008h
        h.bus.write8(0x10008, 0xf4);
        h.run(4);
        CHECK(h.cpu.halted());
        CHECK_EQ(h.eip(), 0x10009u);
        CHECK_EQ(h.r16(1), 1u);
    }
    {
        // 16-bit operand size, 32-bit address size: ECX is the counter, but
        // the target EIP is masked to 16 bits.
        CpuHarness h;
        h.enter_flat_protected();
        h.set_eip(0x10000); h.code = 0x10000;
        h.set_r(1, 2);
        h.emit(0x66); h.emit(0xe2); h.emit(0xfe); // loop rel8 (ECX)
        h.bus.write8(0x00001, 0xf4);
        h.run(4);
        CHECK(h.cpu.halted());
        CHECK_EQ(h.eip(), 2u);
        CHECK_EQ(h.r16(1), 1u);
    }
    {
        CpuHarness h;
        h.enter_flat_protected();
        h.set_eip(0x10000); h.code = 0x10000;
        h.set_r(1, 0);
        h.emit(0x67); h.emit(0xe3); h.emit(0x00); // jcxz +0 (CX == 0)
        h.bus.write8(0x10003, 0xf4);
        h.run(3);
        CHECK(h.cpu.halted());
        CHECK_EQ(h.eip(), 0x10004u);
    }
}

TEST(audit_v86_access_crossing_64k_raises_gp) {
    CpuHarness h;
    h.enter_flat_protected();
    install_idt(h, {13});
    enter_v86(h, 0, 0, 0x2000, 0x800);
    h.emit(0x66); h.emit(0xa1); h.emit16(0xffff); // mov eax, ds:[ffffh]
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 13);
    CHECK_EQ(h.cpu.last_exception_error() & 0xffffu, 0u); // DS selector 0
}

TEST(audit_iret_to_vm_from_cpl3_raises_gp) {
    CpuHarness h;
    h.enter_flat_protected(true);
    install_idt(h, {13});
    h.state().gpr[4] = 0x7000;
    h.bus.write32(0x7000, 0x2000);          // EIP
    h.bus.write32(0x7004, 0x0000001bu);     // CS ring 3
    h.bus.write32(0x7008, 2u | VM);         // VM=1 would enter V86
    h.emit(0xcf); // iret
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 13); // #GP(0); VM is CPL0-only
    CHECK_EQ(h.cpu.last_exception_error(), 0u);
}

TEST(audit_invalid_encodings_raise_ud) {
    auto expect_ud = [](std::initializer_list<u8> bytes) {
        CpuHarness h;
        h.enter_flat_protected();
        install_idt(h, {6});
        h.bytes(bytes);
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6);
    };
    expect_ud({0x0f, 0x00, 0xf0});             // 0F 00 /6
    expect_ud({0x0f, 0x00, 0xf8});             // 0F 00 /7
    expect_ud({0x0f, 0x01, 0xc0});             // SGDT register form
    expect_ud({0x0f, 0x01, 0xd0});             // LGDT register form
    expect_ud({0x0f, 0x01, 0xf8});             // INVLPG register form
    expect_ud({0x0f, 0x01, 0xe8});             // 0F 01 /5 (no MONITOR on PII)
    expect_ud({0x0f, 0xba, 0xc0, 0x01});       // group 8 /0
    expect_ud({0x0f, 0xba, 0xd8, 0x01});       // group 8 /3
    expect_ud({0xc7, 0xc8, 0, 0, 0, 0});       // MOV r/m32,imm has only /0
    expect_ud({0xc6, 0xc8, 0});                // MOV r/m8,imm has only /0
    CpuHarness h;
    h.enter_flat_protected();
    install_idt(h, {6});
    h.emit(0x0f); h.emit(0xc7); h.emit(0xc8); // CMPXCHG8B register form
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 6);
}

TEST(audit_packssdw_packs_both_operands) {
    CpuHarness h;
    h.state().mmx[0] = 0xffffffff00000001ull; // dwords 1, -1
    h.state().mmx[1] = 0xffff800000007fffull; // dwords 0x7fff, -0x8000
    h.emit(0x0f); h.emit(0x6b); h.emit(0xc1); // packssdw mm0, mm1
    h.cpu.step();
    // words: 1, -1, 0x7fff, -0x8000
    CHECK_EQ(h.state().mmx[0], 0x80007fffffff0001ull);
}

TEST(audit_mmx_shift_counts_at_or_above_lane_width) {
    {
        CpuHarness h;
        h.state().mmx[0] = 0xffffffffffffffffull;
        h.emit(0x0f); h.emit(0x71); h.emit(0xd0); h.emit(64); // psrlw mm0,64
        h.cpu.step();
        CHECK_EQ(h.state().mmx[0], 0ull);
    }
    {
        CpuHarness h;
        h.state().mmx[0] = 0x8000000000000000ull;
        h.emit(0x0f); h.emit(0x72); h.emit(0xe0); h.emit(64); // psrad mm0,64
        h.cpu.step();
        CHECK_EQ(h.state().mmx[0], 0xffffffff00000000ull);
    }
    {
        CpuHarness h;
        h.state().mmx[0] = 0xffffffffffffffffull;
        h.state().mmx[1] = 64; // PSRLQ count
        h.emit(0x0f); h.emit(0xd3); h.emit(0xc1); // psrlq mm0,mm1
        h.cpu.step();
        CHECK_EQ(h.state().mmx[0], 0ull);
    }
    {
        CpuHarness h;
        h.state().mmx[0] = 0x8000800080008000ull;
        h.state().mmx[1] = 64; // PSRAW count
        h.emit(0x0f); h.emit(0xe1); h.emit(0xc1); // psraw mm0,mm1
        h.cpu.step();
        CHECK_EQ(h.state().mmx[0], 0xffffffffffffffffull);
    }
}

TEST(audit_unimplemented_msr_raises_gp) {
    {
        CpuHarness h;
        h.enter_flat_protected();
        install_idt(h, {13});
        h.set_r(1, 0x600); // outside the implemented P6/PII MSR space
        h.emit(0x0f); h.emit(0x32); // rdmsr
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 13);
        CHECK_EQ(h.cpu.last_exception_error(), 0u);
    }
    {
        CpuHarness h;
        h.enter_flat_protected();
        install_idt(h, {13});
        h.set_r(1, 0x600);
        h.emit(0x0f); h.emit(0x30); // wrmsr
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 13);
    }
}

TEST(audit_smm_enters_with_pe_and_pg_clear_and_rsm_restores_cr0) {
    CpuHarness h;
    h.enter_flat_protected();
    h.state().cr0 = 0x60000001;
    h.cpu.enter_smm();
    CHECK(h.cpu.in_smm());
    CHECK_EQ(h.state().cr0 & 1u, 0u);          // PE cleared
    CHECK_EQ(h.state().cr0 & 0x80000000u, 0u); // PG cleared
    h.cpu.resume_smm();
    CHECK(!h.cpu.in_smm());
    CHECK_EQ(h.state().cr0, 0x60000001u);
}

TEST(audit_lea_register_form_raises_ud) {
    CpuHarness h;
    h.enter_flat_protected();
    install_idt(h, {6});
    h.emit(0x8d); h.emit(0xc0); // lea eax, eax
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 6);
}

TEST(audit_lldt_and_ltr_reject_ldt_selectors) {
    {
        CpuHarness h;
        h.enter_flat_protected();
        install_idt(h, {13});
        // GDT[1] is a valid LDT descriptor, but selector 0x0c has TI=1 and
        // therefore selects the (empty) LDT, not the GDT.
        h.bus.write16(0x508, 0xffff);
        h.bus.write16(0x50a, 0x0800);
        h.bus.write8(0x50c, 0x00);
        h.bus.write8(0x50d, 0x82);
        h.bus.write8(0x50e, 0x00);
        h.bus.write8(0x50f, 0x00);
        h.set_r(0, 0x0c);
        h.emit(0x0f); h.emit(0x00); h.emit(0xd0); // lldt ax
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 13);
        CHECK_EQ(h.cpu.last_exception_error(), 0x0cu);
    }
    {
        CpuHarness h;
        h.enter_flat_protected();
        install_idt(h, {13});
        h.set_r(0, 0x04); // index 0 with TI=1 is not the null LDT selector
        h.emit(0x0f); h.emit(0x00); h.emit(0xd0); // lldt ax
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 13);
        CHECK_EQ(h.cpu.last_exception_error(), 0x04u);
    }
    {
        CpuHarness h;
        h.enter_flat_protected();
        install_idt(h, {13});
        // GDT[1] holds a valid 32-bit TSS descriptor.
        h.bus.write16(0x508, 0x0067);
        h.bus.write16(0x50a, 0x2000);
        h.bus.write8(0x50c, 0x00);
        h.bus.write8(0x50d, 0x89);
        h.bus.write8(0x50e, 0x00);
        h.bus.write8(0x50f, 0x00);
        h.set_r(0, 0x0c);
        h.emit(0x0f); h.emit(0x00); h.emit(0xd8); // ltr ax
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 13);
        CHECK_EQ(h.cpu.last_exception_error(), 0x0cu);
    }
}

TEST(audit_repeated_operand_and_address_prefixes_do_not_toggle) {
    CpuHarness h;
    h.enter_flat_protected();
    h.set_r(0, 0xaaaa0000);
    h.emit(0x66); h.emit(0x66); h.emit(0xb8); h.emit16(0x1234); // mov ax,1234h
    h.cpu.step();
    CHECK_EQ(h.r(0), 0xaaaa1234u); // still a 16-bit destination

    CpuHarness g;
    g.enter_flat_protected();
    g.set_r(3, 0x12340010); // EBX
    g.set_r(6, 0x00000020); // ESI
    g.emit(0x67); g.emit(0x67); g.emit(0x8d); g.emit(0x00); // lea eax,[bx+si]
    g.cpu.step();
    CHECK_EQ(g.r(0), 0x00000030u);
}

TEST(audit_address_size_prefix_does_not_change_stack_size) {
    CpuHarness h;
    h.enter_flat_protected();
    auto& s = h.state();
    // SS.B=0: the stack pointer is 16-bit even though CS is 32-bit.  The 67h
    // prefix changes addressing only; it must not turn PUSH into an ESP-based
    // 32-bit stack operation.
    s.seg[2].flags = 0x00;
    s.gpr[4] = 0x12340002;
    h.set_r(0, 0x11223344);
    h.emit(0x67); h.emit(0x50); // push eax with address-size override
    h.cpu.step();
    CHECK_EQ(h.r(4), 0x1234fffeu); // SP wrapped, high half preserved
    CHECK_EQ(h.bus.read32(0x0000fffEu), 0x11223344u);

    // Operand-size does control the amount pushed: 66 50 pushes AX, not EAX.
    h.emit(0x66); h.emit(0x50);
    h.cpu.step();
    CHECK_EQ(h.r(4), 0x1234fffcu);
    CHECK_EQ(h.bus.read16(0x0000fffcU), 0x3344u);

    // 67h also does not change the string index width unless 67h is actually
    // present; here it is, so SI/DI are used with the flat ES/DS bases.
    CpuHarness g;
    g.enter_flat_protected();
    g.bus.write8(0x00000001, 0x5a);
    g.set_r(6, 0x12340001); // ESI
    g.set_r(7, 0x00002000); // EDI
    g.emit(0x67); g.emit(0xa4); // movsb using DS:SI -> ES:DI
    g.cpu.step();
    CHECK_EQ(g.bus.read8(0x2000), 0x5au);
    CHECK_EQ(g.r(6), 0x12340002u); // only the low 16 bits (SI) changed
    CHECK_EQ(g.r(7), 0x00002001u);

    // LEA with 67h uses the 16-bit [bx+si] form even though EBX/ESI hold
    // values above 64K.
    CpuHarness l;
    l.enter_flat_protected();
    l.set_r(3, 0x12340010);
    l.set_r(6, 0x00000020);
    l.emit(0x67); l.emit(0x8d); l.emit(0x00); // lea eax,[bx+si]
    l.cpu.step();
    CHECK_EQ(l.r(0), 0x00000030u);
}

TEST(audit_sgdt_sidt_16bit_operand_masks_base) {
    CpuHarness h;
    h.enter_flat_protected();
    h.state().gdtr_base = 0x12345678;
    h.state().gdtr_limit = 0x1234;
    h.state().idtr_base = 0xabcdef01;
    h.state().idtr_limit = 0x5678;
    h.emit(0x66); h.emit(0x0f); h.emit(0x01); h.emit(0x05); h.emit32(0x3000); // sgdt
    h.emit(0x66); h.emit(0x0f); h.emit(0x01); h.emit(0x0d); h.emit32(0x3010); // sidt
    h.cpu.step();
    h.cpu.step();
    CHECK_EQ(h.bus.read16(0x3000), 0x1234u);
    CHECK_EQ(h.bus.read32(0x3002), 0x00345678u); // 24-bit base, high byte zero
    CHECK_EQ(h.bus.read16(0x3006), 0u);
    CHECK_EQ(h.bus.read16(0x3010), 0x5678u);
    CHECK_EQ(h.bus.read32(0x3012), 0x00cdef01u);
    CHECK_EQ(h.bus.read16(0x3016), 0u);

    // The 32-bit operand-size form stores the full base.
    h.emit(0x0f); h.emit(0x01); h.emit(0x05); h.emit32(0x3020); // sgdt
    h.cpu.step();
    CHECK_EQ(h.bus.read32(0x3022), 0x12345678u);
}

TEST(audit_descriptor_supervisor_read_miss_hit_and_tlb_collision) {
    CpuHarness h;
    h.enter_flat_protected(true);
    h.state().gdtr_base = 0x4000;
    h.state().cr0 |= 0x80000000u;
    h.state().cr3 = 0x10000;
    h.bus.write32(0x10000, 0x11007);
    h.bus.write32(0x11004, 0x01007); // user code
    h.bus.write32(0x11010, 0x20003); // supervisor GDT
    segment_desc(h, 0x20020, 0, 0x23456, 0xf2);
    h.set_r(0, 0x23);
    h.bytes({0x0f, 0x03, 0xc8, 0x8e, 0xd8, 0x8e, 0xd8}); // LSL ECX,AX; MOV DS,AX twice
    CHECK(!h.cpu.can_read_descriptor_directly(0x4000, 0x23));
    CHECK_EQ(h.bus.read32(0x11010), 0x20003u);
    h.cpu.step();
    CHECK(h.flag(ZF));
    CHECK_EQ(h.r(1), 0x23456u);
    CHECK_EQ(h.bus.read32(0x11010), 0x20023u); // accessed, clean
    CHECK_EQ(h.bus.read8(0x20025), 0xf2u);
    CHECK(h.cpu.can_read_descriptor_directly(0x4000, 0x23));

    segment_desc(h, 0x20020, 0x12345678, 0xabcde, 0xf2, 0xc0);
    h.cpu.step();
    CHECK_EQ(h.state().seg[3].base, 0x12345678u);
    CHECK_EQ(h.state().seg[3].limit, 0xabcdefffu);
    CHECK_EQ(h.bus.read8(0x20025), 0xf3u);
    CHECK_EQ(h.bus.read32(0x11010), 0x20063u); // setting A dirtied the page

    // A different linear page occupies the same TLB slot.
    h.bus.write32(0x10004, 0x12007);
    h.bus.write32(0x12010, 0x31007);
    CHECK_EQ(h.physical(0x404020), 0x31020u);
    CHECK(!h.cpu.can_read_descriptor_directly(0x4000, 0x23));
    h.bus.write32(0x11010, 0x21003);
    segment_desc(h, 0x21020, 0x76543210, 0xff, 0xf3);
    h.cpu.step();
    CHECK_EQ(h.state().seg[3].base, 0x76543210u);
    CHECK_EQ(h.bus.read32(0x11010), 0x21023u);
    CHECK_EQ(h.cpu.last_exception_vector(), -1);
}

TEST(audit_descriptor_ldt_at_end_of_page) {
    CpuHarness h;
    h.state().gdtr_limit = 0x2f;
    segment_desc(h, 0x528, 0x2ff0, 0x0f, 0x82);
    segment_desc(h, 0x2ff8, 0x89abcdef, 0x12345, 0x92, 0xc0);
    h.set_r(0, 0x28);
    h.bytes({0x0f, 0x00, 0xd0, 0x8e, 0xd8}); // LLDT AX; MOV DS,AX
    h.cpu.step();
    CHECK_EQ(h.state().ldtr, 0x28u);
    CHECK(h.cpu.can_read_descriptor_directly(0x2ff0, 0x0c));
    CHECK(!h.cpu.can_read_descriptor_directly(0x2ff1, 0x0c));
    CHECK(!h.cpu.can_read_descriptor_directly(0xfffffff8u, 0x0c)); // base + offset wraps
    h.set_r(0, 0x0c);
    h.cpu.step();
    const auto& ds = h.state().seg[3];
    CHECK_EQ(ds.selector, 0x0cu);
    CHECK_EQ(ds.base, 0x89abcdefu);
    CHECK_EQ(ds.limit, 0x12345fffu);
    CHECK_EQ(ds.flags, 0xc0u);
    CHECK_EQ(ds.access, 0x92u);
    CHECK_EQ(h.bus.read8(0x2ffd), 0x93u);
}

TEST(audit_descriptor_split_page_fault_and_restart) {
    CpuHarness h;
    install_idt(h, {14});
    h.bus.write8(0x3000, 0xcf); // IRETD
    h.state().gdtr_base = 0x4fdc;
    h.state().cr0 |= 0x80000000u;
    h.state().cr3 = 0x10000;
    h.bus.write32(0x10000, 0x11003);
    h.bus.write32(0x11000, 0x00003); // IDT
    h.bus.write32(0x11004, 0x01003); // code
    h.bus.write32(0x1100c, 0x03003); // handler
    h.bus.write32(0x11010, 0x20003); // first GDT page only
    h.bus.write32(0x1101c, 0x07003); // stack
    segment_desc(h, 0x20fe4, 0, 0xfffff, 0x9b, 0xc0); // handler CS
    h.bus.write32(0x20ffc, 0x5678bcde);
    h.bus.write32(0x31000, 0x12ca9234);
    h.set_r(0, 0x20);
    h.bytes({0x8e, 0xd8}); // MOV DS,AX
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 14);
    CHECK_EQ(h.cpu.last_exception_error(), 0u);
    CHECK_EQ(h.state().cr2, 0x5000u);
    CHECK_EQ(h.state().seg[3].selector, 0x10u);
    CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
    CHECK_EQ(h.bus.read32(0x11010), 0x20023u);
    CHECK_EQ(h.bus.read32(0x11014), 0u);
    CHECK(!h.cpu.can_read_descriptor_directly(0x4fdc, 0x20));

    h.bus.write32(0x11014, 0x31003);
    h.set_r(4, h.r(4) + 4); // discard the error code
    h.cpu.step();
    CHECK_EQ(h.eip(), 0x1000u);
    h.cpu.step();
    CHECK_EQ(h.eip(), 0x1002u);
    CHECK_EQ(h.state().seg[3].base, 0x12345678u);
    CHECK_EQ(h.state().seg[3].limit, 0xabcdefffu);
    CHECK_EQ(h.bus.read32(0x11010), 0x20023u);
    CHECK_EQ(h.bus.read32(0x11014), 0x31063u);
    CHECK_EQ(h.bus.read8(0x31001), 0x93u);
}

TEST(audit_descriptor_live_a20_rom_and_mmio_byte_cycles) {
    CpuHarness h;
    h.state().gdtr_base = 0x120000;
    segment_desc(h, 0x120010, 0x1111, 0xffff, 0x93);
    segment_desc(h, 0x20010, 0x2222, 0xffff, 0x93);
    h.set_r(0, 0x10);
    auto load = [&](u32 expected) {
        h.bytes({0x8e, 0xd8}); // MOV DS,AX
        h.cpu.step();
        CHECK_EQ(h.state().seg[3].base, expected);
    };
    load(0x1111);
    h.cpu.drive_a20m(true);
    load(0x2222);
    const u8 rom[]{0xff, 0xff, 0x33, 0x33, 0, 0x93, 0, 0};
    h.bus.map_rom(0x20010, 8, rom, "GDT ROM");
    CHECK(!h.cpu.can_read_descriptor_directly(0x120000, 0x10));
    load(0x3333);
    h.bus.unmap_rom(0x20010, 8, rom);

    struct DescriptorDevice : MemoryDevice {
        u8 bytes[8]{0xff, 0xff, 0x44, 0x44, 0, 0x92, 0, 0};
        u8 read8(u32 offset) override { return bytes[offset]; }
        u16 read16(u32) override { CHECK(false); return 0; }
        u32 read32(u32) override { CHECK(false); return 0; }
        void write8(u32 offset, u8 value) override { bytes[offset] = value; }
    } device;
    std::vector<BusAccess> trace;
    h.bus.set_access_trace([&](const BusAccess& cycle) { trace.push_back(cycle); });
    h.bus.map_mmio(0x20010, 8, &device, "GDT MMIO");
    CHECK(!h.cpu.can_read_descriptor_directly(0x120000, 0x10));
    load(0x4444);
    // Validation and load each read eight bytes, then set the Accessed bit.
    CHECK_EQ(trace.size(), 18u);
    for (size_t i = 0; i < trace.size(); ++i) {
        CHECK(trace[i].space == BusAccess::Space::mmio);
        CHECK_EQ(trace[i].size, 1u);
        CHECK_EQ(trace[i].address, 0x20010u + (i < 16 ? i % 8 : 5));
        CHECK_EQ(trace[i].write, i == 17);
    }
    CHECK_EQ(device.bytes[5], 0x93u);
    h.bus.unmap_device(0x20010, 8, &device);
    CHECK(h.cpu.can_read_descriptor_directly(0x120000, 0x10));
    load(0x2222);
}

TEST(audit_descriptor_accessed_bit_is_set_on_segment_load) {
    CpuHarness h;
    h.enter_flat_protected();
    // Clear the A bits in the flat GDT entries.
    h.bus.write8(0x50d, 0x9a); // code
    h.bus.write8(0x515, 0x92); // data
    h.set_r(0, 0x10);
    h.emit(0x8e); h.emit(0xd8); // mov ds, ax
    h.cpu.step();
    CHECK(h.bus.read8(0x515) & 0x01u);

    h.emit(0xea); h.emit32(0x1000); h.emit16(0x0008); // jmp far 08:1000
    h.cpu.step();
    CHECK(h.bus.read8(0x50d) & 0x01u);
}

TEST(audit_lldt_ltr_not_present_raise_np) {
    {
        CpuHarness h;
        h.enter_flat_protected();
        h.state().gdtr_limit = 0x37;
        install_idt(h, {11});
        // GDT[5] -> 0x28: LDT descriptor type, P=0.
        segment_desc(h, 0x528, 0x800, 0xffff, 0x02);
        h.set_r(0, 0x28);
        h.emit(0x0f); h.emit(0x00); h.emit(0xd0); // lldt ax
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 11);
        CHECK_EQ(h.cpu.last_exception_error(), 0x28u);
    }
    {
        CpuHarness h;
        h.enter_flat_protected();
        h.state().gdtr_limit = 0x37;
        install_idt(h, {11});
        // GDT[5] -> 0x28: available 32-bit TSS type, P=0.
        segment_desc(h, 0x528, 0x2000, 0x67, 0x09);
        h.set_r(0, 0x28);
        h.emit(0x0f); h.emit(0x00); h.emit(0xd8); // ltr ax
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 11);
        CHECK_EQ(h.cpu.last_exception_error(), 0x28u);
    }
}

TEST(audit_far_return_and_gate_target_not_present_raise_np) {
    {
        CpuHarness h;
        h.enter_flat_protected();
        h.state().gdtr_limit = 0x37;
        install_idt(h, {11});
        // GDT[6] -> 0x30: code segment, P=0.
        segment_desc(h, 0x530, 0, 0xffff, 0x1a, 0xc0);
        h.state().gpr[4] = 0x7000;
        h.bus.write32(0x7000, 0x1000); // return offset
        h.bus.write16(0x7004, 0x0030); // return selector
        h.emit(0xcb); // retf
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 11);
        CHECK_EQ(h.cpu.last_exception_error(), 0x30u);
    }
    {
        CpuHarness h;
        h.enter_flat_protected();
        h.state().gdtr_limit = 0x37;
        install_idt(h, {11});
        // GDT[6] -> 0x30: P=0 code segment used as an interrupt-gate target.
        segment_desc(h, 0x530, 0, 0xffff, 0x1a, 0xc0);
        gate(h, 0x20, 0x0030, 0x2000);
        h.emit(0xcd); h.emit(0x20); // int 20h
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 11);
        CHECK_EQ(h.cpu.last_exception_error(), 0x30u);
    }
}

TEST(audit_mov_ss_rejects_code_segment) {
    CpuHarness h;
    h.enter_flat_protected();
    h.state().gdtr_limit = 0x37;
    install_idt(h, {13});
    // GDT[6] -> 0x30: present DPL0 execute/read code segment.
    segment_desc(h, 0x530, 0, 0xffffffff, 0x9a, 0xc0);
    h.set_r(0, 0x30);
    h.emit(0x8e); h.emit(0xd0); // mov ss, ax
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 13);
    CHECK_EQ(h.cpu.last_exception_error(), 0x30u);
}

TEST(audit_call_gate_accepts_expand_down_stack) {
    CpuHarness h;
    h.enter_flat_protected();
    h.state().gdtr_limit = 0x3f;
    // Current TSS descriptor GDT[7] -> selector 0x38.
    segment_desc(h, 0x538, 0x2000, 0x67, 0x89);
    h.bus.write32(0x2004, 0x9000); // ESP0
    h.bus.write16(0x2008, 0x28);   // SS0 = expand-down descriptor
    h.set_eip(0x1000); h.code = 0x1000; h.set_r(0, 0x38);
    h.emit(0x0f); h.emit(0x00); h.emit(0xd8); // ltr ax
    h.cpu.step();
    CHECK_EQ(h.state().tr, 0x38u);

    // GDT[5] -> 0x528: present DPL0 writable expand-down data, B=1.
    segment_desc(h, 0x528, 0, 0x1000, 0x96, 0x40);
    // GDT[6] -> 0x530: 32-bit call gate to ring 0 at 0x3000.
    call_gate_desc(h, 0x530, 0x08, 0x3000);
    h.bus.write8(0x3000, 0xf4);

    auto& s = h.state();
    s.seg[1].selector = 0x1b; s.seg[1].base = 0; s.seg[1].limit = 0xffffffff;
    s.seg[1].flags = 0xc0; s.seg[1].access = 0xfa;
    s.seg[2] = s.seg[1]; s.seg[2].selector = 0x23; s.seg[2].access = 0xf2;
    s.seg[0] = s.seg[3] = s.seg[4] = s.seg[5] = s.seg[2];
    s.eflags = 2u; s.eip = 0x1100; h.code = 0x1100; s.gpr[4] = 0x7000;
    h.emit(0x9a); h.emit32(0); h.emit16(0x0030); // call far 30h:0
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), -1);
    CHECK_EQ(s.seg[1].selector, 0x0008u);
    CHECK_EQ(s.seg[2].selector, 0x0028u);
    CHECK_EQ(h.cpu.cpl(), 0);
    CHECK_EQ(h.r(4), 0x8ff0u); // four dwords pushed on the ring-0 stack
    CHECK_EQ(s.eip, 0x3000u);
}

TEST(audit_current_ss_call_gate_distinguishes_old_and_new_stack_limits) {
    for (bool old_stack_fault : {false, true}) {
        CpuHarness h;
        h.enter_flat_protected();
        h.state().gdtr_limit = 0x3f;
        segment_desc(h, 0x538, 0x2000, 0x67, 0x89); // TSS, ESP0/SS0
        h.bus.write32(0x2004, 0x9000);
        h.bus.write16(0x2008, 0x28);
        h.set_r(0, 0x38);
        h.bytes({0x0f, 0x00, 0xd8}); // ltr ax
        h.cpu.step();
        CHECK_EQ(h.state().tr, 0x38u);

        h.enter_flat_protected(true);
        h.state().gdtr_limit = 0x3f;
        // On the new-stack case even the first dword of the call frame
        // cannot be pushed: 8FFCh is at the expand-down limit.
        segment_desc(h, 0x528, 0, old_stack_fault ? 0x1000 : 0x8ffc, 0x96, 0x40);
        call_gate_desc(h, 0x530, 0x08, 0x3000, 0xec, old_stack_fault ? 1 : 0);
        h.state().idtr_base = 0x600;
        h.state().idtr_limit = 0x7ff;
        gate(h, 12, 0x1b, 0x3100); // handle #SS on the original ring-3 stack
        h.set_eip(0x1100);
        h.set_r(4, 0x7000);
        if (old_stack_fault) h.state().seg[2].limit = 0x7001; // parameter read crosses limit
        h.bus.write32(0x7000, 0x12345678);
        h.bus.write32(0x8ffc, 0x89abcdef);
        h.emit(0x9a); h.emit32(0); h.emit16(0x0030); // call far 30h:0
        h.cpu.step();
        CHECK(!h.state().shutdown);
        CHECK_EQ(h.cpu.last_exception_vector(), 12);
        const u32 error = old_stack_fault ? 0 : 0x28;
        CHECK_EQ(h.cpu.last_exception_error(), error);
        CHECK_EQ(h.cpu.cpl(), 3);
        CHECK_EQ(h.state().seg[2].selector, 0x23u);
        CHECK_EQ(h.eip(), 0x3100u);
        CHECK_EQ(h.r(4), 0x6ff0u);
        CHECK_EQ(h.bus.read32(0x6ff0), error);
        CHECK_EQ(h.bus.read32(0x6ff4), 0x1100u);
        CHECK_EQ(h.bus.read32(0x7000), 0x12345678u);
        CHECK_EQ(h.bus.read32(0x8ffc), 0x89abcdefu);
    }
}

TEST(audit_task_switch_accepts_expand_down_stack) {
    CpuHarness h;
    h.enter_flat_protected();
    h.state().gdtr_limit = 0x3f;
    // Current TSS descriptor GDT[7].
    segment_desc(h, 0x538, 0x2000, 0x67, 0x89);
    h.bus.write32(0x2004, 0x9000);
    h.bus.write16(0x2008, 0x10);
    h.set_eip(0x1000); h.code = 0x1000; h.set_r(0, 0x38);
    h.emit(0x0f); h.emit(0x00); h.emit(0xd8); // ltr ax
    h.cpu.step();
    CHECK_EQ(h.state().tr, 0x38u);

    // GDT[6] -> 0x530: new 32-bit available TSS at 0x2400.
    segment_desc(h, 0x530, 0x2400, 0x67, 0x89);
    h.bus.write32(0x2400 + 0x1c, 0);       // CR3
    h.bus.write32(0x2400 + 0x20, 0x2000);  // EIP
    h.bus.write32(0x2400 + 0x24, 2u | IF); // EFLAGS
    h.bus.write32(0x2400 + 0x38, 0x9000);  // ESP
    h.bus.write16(0x2400 + 0x4c, 0x0008);  // CS
    h.bus.write16(0x2400 + 0x50, 0x0028);  // SS: expand-down data
    for (int off : {0x48, 0x54, 0x58, 0x5c}) h.bus.write16(0x2400 + off, 0);
    h.bus.write16(0x2400 + 0x60, 0);       // LDT

    // GDT[5] -> 0x528: expand-down writable stack, B=1.
    segment_desc(h, 0x528, 0, 0x1000, 0x96, 0x40);
    h.set_eip(0x1100); h.code = 0x1100;
    h.emit(0x9a); h.emit32(0); h.emit16(0x0030); // call far 30h:0 -> task switch
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), -1);
    CHECK_EQ(h.state().tr, 0x0030u);
    CHECK_EQ(h.state().eip, 0x2000u);
    CHECK_EQ(h.state().seg[2].selector, 0x0028u);
    CHECK(h.state().seg[2].flags & 0x40u); // 32-bit stack (B=1)
}

TEST(audit_fnsave_and_finit_restore_default_state) {
    {
        CpuHarness h;
        h.enter_flat_protected();
        h.state().fpu_control = 0x0f7f; // round down + masks
        h.state().fpu_status = 0x0435;  // sticky flags
        h.state().fpu_top = 3;
        h.state().fpu[5].value = 1.0L;
        h.state().fpu[5].empty = false;
        h.emit(0xdd); h.emit(0x35); h.emit32(0x3000); // fnsave [3000h]
        h.cpu.step();
        CHECK_EQ(h.state().fpu_control, 0x037fu);
        CHECK_EQ(h.state().fpu_status, 0u);
        CHECK_EQ(h.state().fpu_top, 0);
        CHECK_EQ(h.state().fpu_tag, 0xffffu);
        CHECK_EQ(h.state().fpu_last_ip, 0u);
        CHECK_EQ(h.state().fpu_last_op, 0u);
        for (const auto& r : h.state().fpu) CHECK(r.empty);
    }
    {
        CpuHarness h;
        h.enter_flat_protected();
        h.state().fpu_control = 0x0f7f;
        h.state().fpu_status = 0x0435;
        h.emit(0xdb); h.emit(0xe3); // finit
        h.cpu.step();
        CHECK_EQ(h.state().fpu_control, 0x037fu);
        CHECK_EQ(h.state().fpu_status, 0u);
        CHECK_EQ(h.state().fpu_tag, 0xffffu);
    }
}

TEST(audit_fpu_status_scale_and_transcendentals) {
    {
        CpuHarness h;
        h.emit(0xd9); h.emit(0xe8); // fld1
        h.emit(0xdf); h.emit(0xe0); // fnstsw ax
        h.cpu.step(); h.cpu.step();
        CHECK_EQ(h.r16(0), 0x3800u); // TOP=7, no exception flags
    }
    {
        CpuHarness h;
        h.emit(0xd9); h.emit(0xe8); // st0=1
        h.emit(0xd9); h.emit(0xe8); // st0=1, st1=1
        h.emit(0xd9); h.emit(0xfd); // fscale: 1 * 2^1
        h.emit(0xdd); h.emit(0x1d); h.emit32(0x3000); // fstp qword
        h.emit(0xf4); h.run(8);
        const double v = std::bit_cast<double>(h.bus.read64(0x3000));
        CHECK(v == 2.0);
    }
    {
        CpuHarness h;
        h.emit(0xd9); h.emit(0xe8); // st0=1
        h.emit(0xd9); h.emit(0xe8); // st0=1, st1=1
        h.emit(0xd9); h.emit(0xf3); // fpatan: atan2(1,1)
        h.emit(0xdd); h.emit(0x1d); h.emit32(0x3000);
        h.emit(0xf4); h.run(8);
        const double v = std::bit_cast<double>(h.bus.read64(0x3000));
        CHECK(std::fabs(v - 0.7853981633974483) < 1e-12);
    }
    {
        CpuHarness h;
        h.emit(0xd9); h.emit(0xe8); // st0=1
        h.emit(0xd9); h.emit(0xf0); // f2xm1: 2^1 - 1
        h.emit(0xdd); h.emit(0x1d); h.emit32(0x3000);
        h.emit(0xf4); h.run(6);
        const double v = std::bit_cast<double>(h.bus.read64(0x3000));
        CHECK(v == 1.0);
    }
    {
        CpuHarness h;
        h.emit(0xd9); h.emit(0xe8); // st0=1
        h.emit(0xd9); h.emit(0xe8); // st0=1, st1=1
        h.emit(0xd9); h.emit(0xf1); // fyl2x: 1*log2(1)
        h.emit(0xdd); h.emit(0x1d); h.emit32(0x3000);
        h.emit(0xf4); h.run(8);
        const double v = std::bit_cast<double>(h.bus.read64(0x3000));
        CHECK(v == 0.0);
    }
}

TEST(audit_mmx_unpack_pack_and_reject_later_extensions) {
    {
        CpuHarness h;
        h.state().mmx[0] = 0x1111222233334444ull;
        h.state().mmx[1] = 0xaaaabbbbccccddddull;
        h.emit(0x0f); h.emit(0x61); h.emit(0xc1); // punpcklwd
        h.cpu.step();
        CHECK_EQ(h.state().mmx[0], 0xcccc3333dddd4444ull);
    }
    {
        CpuHarness h;
        h.state().mmx[0] = 0x1111222233334444ull;
        h.state().mmx[1] = 0xaaaabbbbccccddddull;
        h.emit(0x0f); h.emit(0x6a); h.emit(0xc1); // punpckhdq
        h.cpu.step();
        CHECK_EQ(h.state().mmx[0], 0xaaaabbbb11112222ull);
    }
    {
        CpuHarness h;
        h.state().mmx[0] = 0xff80007fffff0001ull;
        h.state().mmx[1] = 0x01000000ff7f0080ull;
        h.emit(0x0f); h.emit(0x63); h.emit(0xc1); // packsswb
        h.cpu.step();
        CHECK_EQ(h.state().mmx[0], 0x7f00807f807fff01ull);
    }
    {
        CpuHarness h;
        h.state().mmx[0] = 0xffffffffffffffffull;
        h.state().mmx[1] = 1;
        h.emit(0x0f); h.emit(0xd4); h.emit(0xc1); // paddq
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6);
        CHECK_EQ(h.state().mmx[0], 0xffffffffffffffffull);
    }
    {
        CpuHarness h;
        h.state().mmx[0] = 0x1122334455667788ull;
        h.emit(0x0f); h.emit(0x73); h.emit(0xf8); h.emit(0x02); // pslldq mm0,2
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6);
        CHECK_EQ(h.state().mmx[0], 0x1122334455667788ull);
    }
}

TEST(audit_pmaddwd_wraps_at_32_bits) {
    CpuHarness h;
    h.state().mmx[0] = 0x8000800080008000ull;
    h.state().mmx[1] = 0x8000800080008000ull;
    h.emit(0x0f); h.emit(0xf5); h.emit(0xc1); // pmaddwd
    h.cpu.step();
    CHECK_EQ(h.state().mmx[0], 0x8000000080000000ull);
}

TEST(audit_fpu_16bit_environment_and_save_layout) {
    CpuHarness h;
    h.reset_real();
    for (u32 i = 0; i < 0x80; ++i) h.bus.write8(0x3000 + i, 0xa5);
    h.emit(0xd9); h.emit(0xe8);                   // fld1
    h.emit(0xd9); h.emit(0x36); h.emit16(0x3000); // fnstenv [3000h] (16-bit)
    h.emit(0xf4);
    h.run(4);
    CHECK_EQ(h.bus.read16(0x3000) & 0x3fu, 0x3fu); // control word, exceptions masked
    CHECK_EQ(h.bus.read16(0x3002) & 0x3800u, 0x3800u); // status word: TOP=7 after FLD1
    CHECK_EQ(h.bus.read16(0x3004), 0x3fffu);       // one valid register, seven empty
    // A 16-bit environment is 14 bytes; the following bytes must be untouched.
    bool untouched = true;
    for (u32 i = 14; i < 28; ++i) untouched = untouched && h.bus.read8(0x3000 + i) == 0xa5;
    CHECK(untouched);

    CpuHarness s;
    s.reset_real();
    for (u32 i = 0; i < 0x80; ++i) s.bus.write8(0x3100 + i, 0xa5);
    s.emit(0xd9); s.emit(0xe8);                   // fld1
    s.emit(0xdd); s.emit(0x36); s.emit16(0x3100); // fnsave [3100h]
    s.emit(0xf4);
    s.run(4);
    // Environment occupies 14 bytes, register ST(0) follows at offset 14.
    CHECK_EQ(s.bus.read8(0x3100 + 14 + 7), 0x80u); // 1.0 significand MSB
    CHECK_EQ(s.bus.read8(0x3100 + 14 + 8), 0xffu); // exponent low
    CHECK_EQ(s.bus.read8(0x3100 + 14 + 9), 0x3fu); // exponent high/sign
    CHECK_EQ(s.bus.read8(0x3100 + 94), 0xa5u);     // 94-byte image only
}

TEST(audit_pii_lmsw_cannot_clear_pe) {
    CpuHarness h;
    h.set_r(0, 0x0e);
    h.bytes({0x0f, 0x01, 0xf0});
    h.cpu.step();
    CHECK_EQ(h.state().cr0 & 15u, 15u);
    CHECK(h.state().mode == CpuMode::protected_mode);
}

TEST(audit_pii_rdpmc_checks_pce_and_full_counter_index) {
    for (u32 cr4 : {0u, 4u, 0x100u, 0x104u}) {
        CpuHarness h;
        h.enter_flat_protected(true);
        h.state().cr4 = cr4;
        h.set_r(1, 0);
        h.bytes({0x0f, 0x33});
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), (cr4 & 0x100) ? -1 : 13);
    }
    for (u32 index : {2u, 3u, 4u, 0x10000u, 0xffffffffu}) {
        CpuHarness h;
        install_idt(h, {13});
        h.set_r(0, 0xabcdef);
        h.set_r(1, index);
        h.bytes({0x0f, 0x33});
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 13);
        CHECK_EQ(h.cpu.last_exception_error(), 0u);
        CHECK_EQ(h.r(0), 0xabcdefu);
    }
}

TEST(audit_pii_instruction_length_includes_immediates) {
    for (bool real : {false, true}) {
        for (unsigned length : {15u, 16u}) {
            CpuHarness h;
            if (real) h.reset_real();
            else install_idt(h, {13});
            h.set_r(0, 0x12345678);
            const unsigned immediate = real ? 2 : 4;
            for (unsigned i = 0; i < length - 1 - immediate; ++i) h.emit(0x2e);
            h.emit(0xb8);
            if (real) h.emit16(0x4321); else h.emit32(0x87654321);
            h.cpu.step();
            CHECK_EQ(h.cpu.last_exception_vector(), length == 15 ? -1 : 13);
            CHECK_EQ(h.r(0), length == 16 ? 0x12345678u : (real ? 0x12344321u : 0x87654321u));
        }
    }
}

TEST(audit_pii_fetch_reuses_the_tlb_and_reads_live_code) {
    CpuHarness h;
    h.state().cr0 |= 0x80000000u;
    h.state().cr3 = 0x10000;
    constexpr u32 code_pte = 0x11004;
    h.bus.write32(0x10000, 0x11003);
    h.bus.write32(0x10004, 0x12003);
    h.bus.write32(code_pte, 0x20003);
    h.bus.write32(0x12004, 0x30003); // 401000h collides in the direct-mapped TLB
    h.bus.write8(0x20000, 0xb8); // MOV EAX, imm32
    h.bus.write32(0x20001, 0x12345678);
    h.bus.write8(0x21000, 0xb8);
    h.bus.write32(0x21001, 0x89abcdef);
    auto run_mov = [&](u32 expected) {
        h.state().eip = 0x1000;
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), -1);
        CHECK_EQ(h.r(0), expected);
        CHECK_EQ(h.eip(), 0x1005u);
    };

    run_mov(0x12345678);
    CHECK_EQ(h.bus.read32(0x10000) & 0x20u, 0x20u);
    CHECK_EQ(h.bus.read32(code_pte) & 0x60u, 0x20u);
    h.cpu.write_linear32(0x1001, 0x76543210);
    CHECK_EQ(h.bus.read32(code_pte) & 0x60u, 0x60u);
    h.bus.write32(code_pte, 0x21003);
    run_mov(0x76543210);
    CHECK_EQ(h.bus.read32(code_pte) & 0x60u, 0u); // no new page-table walk

    CHECK_EQ(h.cpu.read_linear8(0x401000), 0u);
    run_mov(0x89abcdef);
    CHECK_EQ(h.bus.read32(code_pte) & 0x60u, 0x20u);
    h.bus.write32(code_pte, 0x20003);
    h.cpu.invalidate_tlb_page(0x1000);
    run_mov(0x76543210);
    h.bus.write32(code_pte, 0x21003);
    h.cpu.assert_flush();
    run_mov(0x89abcdef);
}

TEST(audit_pii_fetch_checks_privilege_on_a_warm_tlb_entry) {
    CpuHarness h;
    h.state().cr0 |= 0x80000000u;
    h.state().cr3 = 0x10000;
    h.bus.write32(0x10000, 0x11007);
    h.bus.write32(0x11000, 0x00007); // IDT and GDT
    h.bus.write32(0x11004, 0x20003); // supervisor-only code
    h.bus.write32(0x1101c, 0x07007); // ring-3 exception stack
    h.bus.write8(0x20000, 0x90);
    h.cpu.step();
    CHECK_EQ(h.eip(), 0x1001u);

    h.enter_flat_protected(true);
    h.state().cr0 |= 0x80000000u;
    install_idt(h, {14});
    gate(h, 14, 0x1b, 0x3000);
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 14);
    CHECK_EQ(h.cpu.last_exception_error(), 5u);
    CHECK_EQ(h.state().cr2, 0x1000u);
    CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
}

TEST(audit_pii_decode_cache_reuses_static_fields_and_checks_live_bytes) {
    CpuHarness h;
    h.bytes({0x8b, 0x44, 0x8c, 0xfc}); // MOV EAX,[ESP+ECX*4-4]
    h.state().seg[2].base = 0x8000;
    h.set_r(4, 0x1000);
    h.set_r(1, 2);
    h.bus.write32(0x9004, 0x12345678);
    h.bus.write32(0x9008, 0x22345678);
    h.bus.write32(0x900c, 0x32345678);
    auto run = [&](u32 value, u64 hits) {
        const auto cycles = h.state().cycles;
        h.state().eip = 0x1000;
        h.cpu.step();
        CHECK_EQ(h.r(0), value);
        CHECK_EQ(h.eip(), 0x1004u);
        CHECK_EQ(h.state().cycles - cycles, 2u);
        CHECK_EQ(h.cpu.decode_cache_hits(), hits);
    };
    run(0x12345678, 0);
    h.set_r(1, 3);
    run(0x22345678, 1);
    h.bus.write8_raw(0x1003, 0); // bus-master mutation of the displacement
    run(0x32345678, 1);
    h.bus.write8(0x1004, 0x90); // adjacent instruction does not affect the entry
    run(0x32345678, 2);

    h.bus.ram_data()[0x1002] = 0x4c; // new SIB scale through direct RAM access
    h.set_r(1, 4);
    run(0x22345678, 2);
    run(0x22345678, 3);
    h.state().seg[2].base = 0x9000;
    h.bus.write32(0xa008, 0x42345678);
    run(0x42345678, 4);

    h.bus.write8(0x1000, 0x8d); // LEA, same addressing bytes
    run(0x1008, 4);
    run(0x1008, 5);
}

TEST(audit_pii_decode_cache_preserves_fetch_faults_and_remaps) {
    CpuHarness h;
    install_idt(h, {13, 14});
    h.state().cr0 |= 0x80000000u;
    h.state().cr3 = 0x10000;
    constexpr u32 code_pte = 0x11004;
    h.bus.write32(0x10000, 0x11003);
    h.bus.write32(0x11000, 0x00003); // IDT and GDT
    h.bus.write32(code_pte, 0x20003);
    h.bus.write32(0x1100c, 0x03003); // handler
    h.bus.write32(0x1101c, 0x07003); // exception stack
    h.bus.write8(0x3000, 0xcf); // IRETD
    h.bus.write16(0x20000, 0xc38b); // MOV EAX,EBX
    h.bus.write16(0x21000, 0xc18b); // MOV EAX,ECX
    h.set_r(3, 42);
    h.set_r(1, 17);
    h.cpu.step(); // fill the fetch TLB
    h.state().eip = 0x1000;
    h.cpu.step(); // store the static decode
    h.state().eip = 0x1000;
    h.cpu.step();
    CHECK_EQ(h.r(0), 42u);
    CHECK_EQ(h.cpu.decode_cache_hits(), 1u);

    h.bus.write32(code_pte, 0x21003);
    h.cpu.invalidate_tlb_page(0x1000);
    h.state().eip = 0x1000;
    h.cpu.step();
    CHECK_EQ(h.r(0), 17u);
    CHECK_EQ(h.cpu.decode_cache_hits(), 1u);
    CHECK_EQ(h.bus.read32(code_pte), 0x21023u);
    h.state().eip = 0x1000;
    h.cpu.step(); // warm the entry for the new mapping
    h.state().eip = 0x1000;
    h.cpu.step();
    CHECK_EQ(h.cpu.decode_cache_hits(), 2u);
    const auto hits = h.cpu.decode_cache_hits();

    h.state().seg[1].limit = 0x1000;
    h.state().eip = 0x1000;
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 13);
    CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
    CHECK_EQ(h.cpu.decode_cache_hits(), hits);
    h.set_r(4, h.r(4) + 4);
    h.cpu.step();
    CHECK_EQ(h.eip(), 0x1000u);

    h.bus.write32(code_pte, 0);
    h.cpu.invalidate_tlb_page(0x1000);
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 14);
    CHECK_EQ(h.state().cr2, 0x1000u);
    CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
    CHECK_EQ(h.cpu.decode_cache_hits(), hits);
}

TEST(audit_pii_decode_cache_observes_a20_and_replaced_code_mappings) {
    CpuHarness h;
    constexpr u32 code = 0x101000;
    h.bus.write16(code, 0xc38b); // MOV EAX,EBX
    h.bus.write16(0x1000, 0xc18b); // MOV EAX,ECX
    h.set_r(3, 42);
    h.set_r(1, 17);
    h.set_r(2, 23);
    auto run = [&](u32 expected, u64 hits) {
        h.state().eip = code;
        h.cpu.step();
        CHECK_EQ(h.r(0), expected);
        CHECK_EQ(h.eip(), code + 2);
        CHECK_EQ(h.cpu.decode_cache_hits(), hits);
    };
    run(42, 0);
    run(42, 1);
    h.cpu.drive_a20m(true);
    run(17, 1);
    run(17, 2);

    struct CodeDevice : MemoryDevice {
        Bus& bus;
        Cpu& cpu;
        std::vector<u32> offsets;
        CodeDevice(Bus& b, Cpu& c) : bus(b), cpu(c) {}
        u8 read8(u32 offset) override {
            CHECK(bus.code_fetch());
            CHECK_EQ(cpu.state().eip, code + offset);
            offsets.push_back(offset);
            return offset == 0 ? 0x8b : 0xc2; // MOV EAX,EDX
        }
        u16 read16(u32) override { CHECK(false); return 0; }
        u32 read32(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override {}
    } device(h.bus, h.cpu);
    h.bus.map_mmio(0x1000, 2, &device, "instruction test");
    run(23, 2);
    CHECK((device.offsets == std::vector<u32>{0, 1}));
    CHECK(!h.bus.code_fetch());
    h.bus.unmap_device(0x1000, 2, &device);
    run(17, 3);

    h.state().seg[1].flags &= ~0x40u; // same bytes in a 16-bit code segment
    h.set_r(0, 0x76540000);
    run(0x76540011, 3);
}

TEST(audit_pii_decode_cache_immediates_and_branches_use_current_state) {
    CpuHarness h;
    // MOV EAX,7fffffffh; INC EAX; JO +2
    h.bytes({0xb8, 0xff, 0xff, 0xff, 0x7f, 0x40, 0x70, 0x02});
    std::vector<std::pair<u32, u16>> trace;
    h.cpu.set_trace([&](const CpuState& state, u16 op) { trace.emplace_back(state.eip, op); });
    h.cpu.set_flag(CF, true);
    auto run = [&](u32 eax, u32 end, u64 hits) {
        trace.clear();
        const auto cycles = h.state().cycles;
        h.state().eip = 0x1000;
        h.run(3);
        CHECK_EQ(h.r(0), eax);
        CHECK_EQ(h.eip(), end);
        CHECK_EQ(h.state().cycles - cycles, 6u);
        CHECK_EQ(h.cpu.decode_cache_hits(), hits);
        CHECK(h.cpu.get_flag(CF)); // INC does not change CF
        CHECK((trace == std::vector<std::pair<u32, u16>>{
            {0x1000, 0xb8}, {0x1005, 0x40}, {0x1006, 0x70}
        }));
    };
    run(0x80000000, 0x100a, 0);
    run(0x80000000, 0x100a, 3);
    h.bus.write32_raw(0x1001, 0);
    run(1, 0x1008, 5);
}

TEST(audit_pii_decode_cache_restores_flags_on_cached_write_fault) {
    CpuHarness h;
    install_idt(h, {13});
    h.bytes({0x01, 0x08}); // ADD [EAX],ECX
    h.set_r(0, 0x4000);
    h.set_r(1, 1);
    h.bus.write32(0x4000, 0xffffffffu);
    h.cpu.step();
    CHECK_EQ(h.bus.read32(0x4000), 0u);
    CHECK_EQ(h.cpu.decode_cache_hits(), 0u);

    h.state().eflags = 2;
    h.state().eip = 0x1000;
    h.state().seg[3].access &= ~0x02u; // DS stays readable
    h.bus.write32(0x4000, 0xffffffffu);
    h.cpu.step();
    CHECK_EQ(h.cpu.decode_cache_hits(), 1u);
    CHECK_EQ(h.cpu.last_exception_vector(), 13);
    CHECK_EQ(h.cpu.last_opcode(), 0x01u);
    CHECK_EQ(h.bus.read32(0x4000), 0xffffffffu);
    CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
    CHECK_EQ(h.bus.read32(h.r(4) + 12), 2u);
}

namespace oldbox {
struct CpuModRmProbe {
    static const u8* lookup(Cpu& cpu, bool addr32 = true, unsigned used = 1, bool lock = false) {
        cpu.addrsize32_ = addr32;
        cpu.instruction_bytes_ = used;
        cpu.lock_ = lock;
        return cpu.lookup_modrm_ram();
    }
    static unsigned length(const Cpu& cpu) { return cpu.instruction_bytes_; }
};
}

TEST(audit_modrm_ram_window_uses_address_size_and_exact_bounds) {
    for (bool addr32 : {false, true}) {
        CpuHarness h;
        const unsigned width = addr32 ? 6 : 3;
        auto& cs = h.state().seg[1];
        cs.base = 3;
        cs.limit = 0x10ffc; // last linear byte is 10fffh
        h.set_eip(cs.limit + 1 - width);
        const auto* bytes = h.bus.ram_data() + 0x11000 - width;
        CHECK(CpuModRmProbe::lookup(h.cpu, addr32, 15 - width) == bytes);
        CHECK_EQ(CpuModRmProbe::length(h.cpu), 15 - width);
        CHECK_EQ(h.eip(), h.code);
        CHECK(!CpuModRmProbe::lookup(h.cpu, addr32, 16 - width));
        CHECK(!CpuModRmProbe::lookup(h.cpu, addr32, 2, true));
        --cs.limit;
        CHECK(!CpuModRmProbe::lookup(h.cpu, addr32));
        cs.limit += 2;
        ++h.state().eip;
        CHECK(!CpuModRmProbe::lookup(h.cpu, addr32)); // crosses only the page
        h.reset_real();
        h.set_eip(0x1000);
        CHECK(!CpuModRmProbe::lookup(h.cpu, addr32));
        enter_v86(h);
        CHECK(!CpuModRmProbe::lookup(h.cpu, addr32));
    }
}

TEST(audit_modrm_ram_probe_never_walks_page_tables) {
    CpuHarness h;
    h.state().cr0 |= 0x80000000u;
    h.state().cr3 = 0x10000;
    h.state().cr2 = 0xdeadbeef;
    h.bus.write32(0x10000, 0x11007);
    h.bus.write32(0x11004, 0x20003); // supervisor only
    h.bus.write8(0x20000, 0x90);
    CHECK(!CpuModRmProbe::lookup(h.cpu));
    CHECK_EQ(h.bus.read32(0x10000), 0x11007u);
    CHECK_EQ(h.bus.read32(0x11004), 0x20003u);
    h.cpu.step(); // warm the code translation
    CHECK(CpuModRmProbe::lookup(h.cpu) == h.bus.ram_data() + 0x20001);
    h.state().seg[1].access = 0xfa; // CPL3
    CHECK(!CpuModRmProbe::lookup(h.cpu));
    CHECK_EQ(h.bus.read32(0x11004), 0x20023u);
    CHECK_EQ(h.state().cr2, 0xdeadbeefu);
}

TEST(audit_modrm_ram_sib_segments_and_pop) {
    CpuHarness h;
    h.state().seg[2].base = 0x10000;
    h.state().seg[3].base = 0x20000;
    h.set_r(1, 2);
    h.set_r(5, 0x100);
    h.bus.write32(0x10104, 11);
    h.bus.write32(0x20104, 13);
    h.bytes({0x6b, 0x44, 0x8d, 0xfc, 3}); // IMUL EAX,[EBP+ECX*4-4],3 (SS)
    h.cpu.step();
    CHECK_EQ(h.r(0), 33u);
    CHECK_EQ(h.eip(), h.code);
    h.bytes({0x3e, 0x8b, 0x84, 0x8d, 0xfc, 0xff, 0xff, 0xff}); // DS override, disp32
    h.cpu.step();
    CHECK_EQ(h.r(0), 13u);
    CHECK_EQ(h.eip(), h.code);
    h.bytes({0x6b, 0x04, 0x8d, 0xfc, 0, 0, 0, 5}); // no base, DS:[ECX*4+fch]
    h.cpu.step();
    CHECK_EQ(h.r(0), 65u);
    CHECK_EQ(h.eip(), h.code);
    h.bus.write32(0x18000, 0xabcdef01);
    h.bytes({0x8f, 0x44, 0x24, 8}); // POP [ESP+8] uses the incremented ESP
    h.cpu.step();
    CHECK_EQ(h.r(4), 0x8004u);
    CHECK_EQ(h.bus.read32(0x1800c), 0xabcdef01u);
    CHECK_EQ(h.eip(), h.code);
}

TEST(audit_modrm_ram_address16_wrap_and_full_protected_eip) {
    CpuHarness h;
    h.state().seg[2].base = 0x10000;
    h.state().seg[3].base = 0x20000;
    h.set_r(5, 0xabcdffff);
    h.set_r(6, 5);
    h.bus.write32(0x10002, 0x11223344);
    h.bus.write16(0x20002, 0x5678);
    h.bytes({0x67, 0x8b, 0x42, 0xfe}); // MOV EAX,[BP+SI-2] (SS)
    h.cpu.step();
    CHECK_EQ(h.r(0), 0x11223344u);
    CHECK_EQ(h.eip(), h.code);
    h.state().seg[1].flags &= ~0x40u;
    h.set_eip(0x11000);
    h.state().seg[1].limit = 0x11003;
    h.bytes({0x8b, 0x06, 2, 0}); // MOV AX,[disp16] (DS)
    h.cpu.step();
    CHECK_EQ(h.r(0), 0x11225678u);
    CHECK_EQ(h.eip(), h.code);
}

TEST(audit_modrm_ram_register_reads_live_code_and_a20) {
    CpuHarness h;
    h.set_r(1, 7);
    h.set_r(3, 11);
    h.bytes({0x6b, 0xc1, 3}); // IMUL EAX,ECX,3
    h.set_eip(0x101000);
    h.bytes({0x6b, 0xc3, 3}); // IMUL EAX,EBX,3
    auto run = [&](u32 expected) {
        h.state().eip = 0x101000;
        h.cpu.step();
        CHECK_EQ(h.r(0), expected);
        CHECK_EQ(h.eip(), h.code);
        CHECK_EQ(CpuModRmProbe::length(h.cpu), 3u);
    };
    run(33);
    h.cpu.drive_a20m(true);
    run(21);
    h.bus.write8_raw(0x1001, 0xc3);
    run(33);
}

TEST(audit_modrm_ram_fetches_immediate_after_mmio_operand) {
    CpuHarness h;
    struct Operand : MemoryDevice {
        Cpu& cpu;
        unsigned reads = 0;
        explicit Operand(Cpu& c) : cpu(c) {}
        u32 read32(u32) override {
            CHECK_EQ(cpu.state().eip, 0x101002u);
            CHECK(!cpu.bus().code_fetch());
            ++reads;
            cpu.drive_a20m(true); // subsequent code fetches see the low alias
            return 11;
        }
        u8 read8(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
    } operand(h.cpu);
    h.bus.map_mmio(0x20000, 4, &operand, "operand");
    h.set_r(3, 0x20000);
    h.bus.write8(0x1002, 7);
    h.set_eip(0x101000);
    h.bytes({0x6b, 0x03, 3}); // IMUL EAX,[EBX],imm8
    h.cpu.step();
    CHECK_EQ(operand.reads, 1u);
    CHECK_EQ(h.r(0), 77u);
    CHECK_EQ(h.eip(), h.code);
}

TEST(audit_modrm_ram_mmio_code_reads_only_consumed_bytes) {
    CpuHarness h;
    struct Code : MemoryDevice {
        Cpu& cpu;
        unsigned reads = 0;
        explicit Code(Cpu& c) : cpu(c) {}
        u8 read8(u32 offset) override {
            CHECK(cpu.bus().code_fetch());
            CHECK_EQ(cpu.state().eip, 0x1000u + offset);
            CHECK_EQ(offset, reads);
            ++reads;
            return offset == 0 ? 0x8b : 0xc3; // MOV EAX,EBX
        }
        u16 read16(u32) override { CHECK(false); return 0; }
        u32 read32(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
    } code(h.cpu);
    h.bus.map_mmio(0x1000, 8, &code, "code");
    h.set_r(3, 42);
    CHECK(!CpuModRmProbe::lookup(h.cpu));
    h.cpu.step();
    CHECK_EQ(h.r(0), 42u);
    CHECK_EQ(h.eip(), 0x1002u);
    CHECK_EQ(code.reads, 2u);
}

TEST(audit_modrm_ram_page_fault_priority_and_restart) {
    for (u32 start : {0x1ffdu, 0x1fffu}) for (bool limit_fault : {false, true}) {
        CpuHarness h;
        install_idt(h, {13, 14});
        h.state().cr0 |= 0x80000000u;
        h.state().cr3 = 0x10000;
        h.state().cr2 = 0xdeadbeef;
        h.bus.write32(0x10000, 0x11003);
        for (u32 page : {0u, 1u, 3u, 7u}) h.bus.write32(0x11000 + page * 4, (page << 12) | 3);
        h.bus.write8(0x3000, 0xcf); // IRETD
        h.set_r(3, 42);
        h.set_eip(0x1ffe);
        h.bytes({0x8b, 0xc3}); // MOV EAX,EBX fits even though the window does not
        if (limit_fault) h.state().seg[1].limit = 0x1fff;
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), -1);
        CHECK_EQ(h.r(0), 42u);
        CHECK_EQ(h.eip(), 0x2000u);
        // LEA EAX,[disp32] first needs the missing page for disp32 or ModR/M.
        h.set_eip(start);
        h.bytes({0x8d, 0x05, 0x78, 0x56, 0x34, 0x12});
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), limit_fault ? 13 : 14);
        CHECK_EQ(h.cpu.last_exception_error(), 0u);
        CHECK_EQ(h.state().cr2, limit_fault ? 0xdeadbeefu : 0x2000u);
        CHECK_EQ(h.r(0), 42u);
        CHECK_EQ(h.bus.read32(h.r(4) + 4), start);
        CHECK_EQ(h.bus.read32(0x11004), 0x1023u);
        CHECK_EQ(h.bus.read32(0x11008), 0u);
        h.bus.write32(0x11008, 0x2003);
        h.set_r(4, h.r(4) + 4);
        h.cpu.step();
        CHECK_EQ(h.eip(), start);
        h.cpu.step();
        CHECK_EQ(h.r(0), 0x12345678u);
        CHECK_EQ(h.eip(), h.code);
        CHECK_EQ(h.bus.read32(0x11008), 0x2023u);
    }
}

TEST(audit_modrm_ram_length_counts_only_decoded_bytes) {
    for (bool sib : {false, true}) {
        CpuHarness h;
        install_idt(h, {13});
        h.set_r(3, 0x4001);
        h.bus.write32(0x4000, 11);
        for (int i = 0; i < 8; ++i) h.emit(0x3e);
        h.emit(0x69); // IMUL EAX,[EBX-1],imm32; exactly six bytes remain
        if (sib) h.bytes({0x44, 0x23}); else h.emit(0x43);
        h.emit(0xff);
        h.emit32(3);
        h.cpu.step();
        CHECK_EQ(CpuModRmProbe::length(h.cpu), 15u);
        CHECK_EQ(h.cpu.last_exception_vector(), sib ? 13 : -1);
        CHECK_EQ(h.r(0), sib ? 0u : 33u);
        if (sib) CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
        else CHECK_EQ(h.eip(), h.code);
    }

    CpuHarness h;
    install_idt(h, {13});
    h.state().seg[3].limit = 0x100;
    h.bytes({0x69, 0x84, 0x23, 0, 2, 0, 0}); // DS fault precedes the immediate
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 13);
    CHECK_EQ(h.cpu.last_exception_error(), 0x10u);
    CHECK_EQ(CpuModRmProbe::length(h.cpu), 7u);
    CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
}

TEST(audit_modrm_ram_real_and_v86_wrap_ip) {
    for (bool v86 : {false, true}) {
        CpuHarness h;
        if (v86) enter_v86(h); else h.reset_real();
        h.set_eip(0xfffd);
        h.bytes({0x8b, 0x06, 0x34}); // MOV AX,[disp16], high byte at IP=0
        h.bus.write8(0, 0x12);
        h.bus.write16(0x1234, 0xabcd);
        h.cpu.step();
        CHECK_EQ(h.r(0), 0xabcdu);
        CHECK_EQ(h.eip(), 1u);
    }
}

TEST(audit_pii_fetch_page_split_fault_priority_and_restart) {
    for (bool limit_fault : {false, true}) {
        CpuHarness h;
        install_idt(h, {13, 14});
        h.state().cr0 |= 0x80000000u;
        h.state().cr3 = 0x10000;
        h.state().cr2 = 0xdeadbeef;
        h.bus.write32(0x10000, 0x11003);
        h.bus.write32(0x11000, 0x00003); // IDT and GDT
        h.bus.write32(0x11004, 0x20003);
        h.bus.write32(0x1100c, 0x03003); // handler
        h.bus.write32(0x1101c, 0x07003); // exception stack
        h.bus.write8(0x3000, 0xcf); // IRETD
        h.set_eip(0x1ffd);
        h.set_r(0, 0xaabbccdd);
        h.bus.write8(0x20ffd, 0xb8);
        h.bus.write16(0x20ffe, 0x5678);
        if (limit_fault) h.state().seg[1].limit = 0x1fff;
        h.cpu.step();

        CHECK_EQ(h.cpu.last_exception_vector(), limit_fault ? 13 : 14);
        CHECK_EQ(h.cpu.last_exception_error(), 0u);
        CHECK_EQ(h.state().cr2, limit_fault ? 0xdeadbeefu : 0x2000u);
        CHECK_EQ(h.r(0), 0xaabbccddu);
        CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1ffdu);
        CHECK_EQ(h.bus.read32(0x11004) & 0x60u, 0x20u);
        CHECK_EQ(h.bus.read32(0x11008), 0u);

        h.bus.write32(0x11008, 0x31003);
        h.bus.write16(0x31000, 0x1234);
        h.set_r(4, h.r(4) + 4); // discard the error code
        h.cpu.step();
        CHECK_EQ(h.eip(), 0x1ffdu);
        h.cpu.step();
        CHECK_EQ(h.r(0), 0x12345678u);
        CHECK_EQ(h.eip(), 0x2002u);
        CHECK_EQ(h.bus.read32(0x11008) & 0x60u, 0x20u);
    }
}

TEST(audit_pii_fetch_checks_the_cs_limit_within_one_page) {
    for (u32 limit : {0x1003u, 0x1004u}) {
        CpuHarness h;
        install_idt(h, {13});
        h.state().seg[1].limit = limit;
        h.set_r(0, 0xaabbccdd);
        h.emit(0xb8);
        h.emit32(0x12345678);
        h.cpu.step();
        if (limit == 0x1004) {
            CHECK_EQ(h.cpu.last_exception_vector(), -1);
            CHECK_EQ(h.r(0), 0x12345678u);
            CHECK_EQ(h.eip(), 0x1005u);
        } else {
            CHECK_EQ(h.cpu.last_exception_vector(), 13);
            CHECK_EQ(h.cpu.last_exception_error(), 0u);
            CHECK_EQ(h.r(0), 0xaabbccddu);
            CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
        }
    }
}

TEST(audit_pii_fetch_immediate_wraps_in_real_and_virtual86_modes) {
    for (bool virtual86 : {false, true}) {
        CpuHarness h;
        if (virtual86) enter_v86(h, 0xfffe, 0x101);
        else {
            h.reset_real();
            h.state().seg[1].base = 0x1010;
            h.state().eip = 0xfffe;
        }
        h.bus.write8(0x1100e, 0xb8); // MOV AX, imm16 spans IP ffff -> 0000
        h.bus.write8(0x1100f, 0x34);
        h.bus.write8(0x11010, 0xff);
        h.bus.write8(0x1010, 0x12);
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), -1);
        CHECK_EQ(h.r(0), 0x1234u);
        CHECK_EQ(h.eip(), 1u);
    }
}

TEST(audit_pii_fetch_applies_a20_and_remapped_mmio_byte_cycles) {
    CpuHarness h;
    constexpr u32 code = 0x101000;
    h.set_eip(code);
    h.bus.write8(code, 0xb8);
    h.bus.write32(code + 1, 0x12345678);
    h.bus.write8(0x1000, 0xb8);
    h.bus.write32(0x1001, 0x87654321);
    h.cpu.step();
    CHECK_EQ(h.r(0), 0x12345678u);
    h.cpu.drive_a20m(true);
    h.state().eip = code;
    h.cpu.step();
    CHECK_EQ(h.r(0), 0x87654321u);

    struct CodeDevice : MemoryDevice {
        Bus& bus;
        Cpu& cpu;
        std::vector<u32> offsets;
        CodeDevice(Bus& b, Cpu& c) : bus(b), cpu(c) {}
        u8 read8(u32 offset) override {
            constexpr u8 bytes[]{0xb8, 0x0d, 0xf0, 0xfe, 0xca};
            CHECK(bus.code_fetch());
            CHECK_EQ(cpu.state().eip, 0x101000u + offset);
            offsets.push_back(offset);
            return bytes[offset];
        }
        u16 read16(u32) override { CHECK(false); return 0; }
        u32 read32(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override {}
    } device(h.bus, h.cpu);
    h.bus.map_mmio(0x1000, 5, &device, "instruction test");
    h.state().eip = code;
    h.cpu.step();
    CHECK_EQ(h.r(0), 0xcafef00du);
    CHECK((device.offsets == std::vector<u32>{0, 1, 2, 3, 4}));
    CHECK(!h.bus.code_fetch());
    h.bus.unmap_device(0x1000, 5, &device);
    h.state().eip = code;
    h.cpu.step();
    CHECK_EQ(h.r(0), 0x87654321u);
}

TEST(audit_pii_lock_rejects_invalid_forms_before_side_effects) {
    for (auto bytes : {std::initializer_list<u8>{0xf0, 0x90}, {0xf0, 0x01, 0xc8},
                      {0xf0, 0x03, 0x08}, {0xf0, 0x83, 0x38, 0},
                      {0xf0, 0x0f, 0xa3, 0x08}, {0xf0, 0xff, 0x30},
                      {0xf0, 0xf7, 0x20}, {0xf0, 0x0f, 0xba, 0x20, 1},
                      {0xf0, 0x0f, 0x77}}) {
        CpuHarness h;
        install_idt(h, {6});
        h.set_r(0, 0x4000);
        h.bus.write32(0x4000, 0x12345678);
        h.bytes(bytes);
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6);
        CHECK_EQ(h.bus.read32(0x4000), 0x12345678u);
        CHECK_EQ(h.bus.read32(h.r(4)), 0x1000u); // fault returns to LOCK
    }
    CpuHarness h;
    h.set_r(0, 0x4000); h.set_r(1, 7);
    h.bus.write32(0x4000, 9);
    h.bytes({0xf0, 0x01, 0x08}); // lock add [eax],ecx
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), -1);
    CHECK_EQ(h.bus.read32(0x4000), 16u);
}

TEST(audit_pii_paging_sets_accessed_and_dirty_on_tlb_hit) {
    for (bool pae : {false, true}) for (bool large : {false, true}) {
        CpuHarness h;
        h.enter_flat_protected(true);
        h.state().cr0 |= 0x80010000u;
        h.state().cr3 = 0x10000;
        h.state().cr4 = pae ? 0x20 : (large ? 0x10 : 0);
        const u32 directory = pae ? 0x11000 : 0x10000;
        const u32 leaf = large ? directory : 0x12000;
        if (pae) h.bus.write64(0x10000, 0x11001); // PDPTE has no U/S bit
        h.bus.write32(directory, large ? 0x87 : 0x12007);
        if (!large) h.bus.write32(leaf, 0x30007);
        const u32 physical = large ? 0x100 : 0x30100;
        h.bus.write32(physical, 0x11223344);
        CHECK_EQ(h.cpu.read_linear32(0x100), 0x11223344u);
        CHECK_EQ(h.bus.read32(directory) & 0x20u, 0x20u);
        CHECK_EQ(h.bus.read32(leaf) & 0x60u, 0x20u);
        h.cpu.write_linear32(0x100, 0xaabbccdd); // same cached translation
        CHECK_EQ(h.bus.read32(leaf) & 0x60u, 0x60u);
        CHECK_EQ(h.bus.read32(physical), 0xaabbccddu);
        if (pae) CHECK_EQ(h.bus.read64(0x10000), 0x11001ull);
    }
}

TEST(audit_pii_paging_denied_write_does_not_set_dirty) {
    CpuHarness h;
    h.enter_flat_protected(true);
    h.state().cr0 |= 0x80010000u;
    h.state().cr3 = 0x10000;
    h.bus.write32(0x10000, 0x11007);
    h.bus.write32(0x11000, 0x30005); // user read-only
    CHECK_EQ(h.cpu.read_linear32(0), 0u);
    bool fault = false;
    try { h.cpu.write_linear32(0, 0x1234); }
    catch (const CpuException& e) { fault = true; CHECK_EQ(e.vector, 14); CHECK_EQ(e.error, 7u); }
    CHECK(fault);
    CHECK_EQ(h.bus.read32(0x11000) & 0x40u, 0u);
    CHECK_EQ(h.bus.read32(0x30000), 0u);
}

TEST(audit_pii_tlb_tags_do_not_alias_linear_pages) {
    CpuHarness h;
    h.state().cr0 |= 0x80000000u;
    h.state().cr3 = 0x10000; // used to collide with linear page bit 16
    h.bus.write32(0x10000, 0x11003);
    h.bus.write32(0x10100, 0x12003); // PDE for linear 10000000h
    h.bus.write32(0x11000, 0x30003);
    h.bus.write32(0x12000, 0x31003);
    h.bus.write32(0x30000, 1); h.bus.write32(0x31000, 2);
    CHECK_EQ(h.cpu.read_linear32(0), 1u);
    CHECK_EQ(h.cpu.read_linear32(0x10000000), 2u);
    CHECK_EQ(h.cpu.read_linear32(0), 1u);
}

TEST(audit_pii_mmx_unsigned_saturation_and_pandn) {
    for (u8 op : {u8(0xd8), u8(0xd9), u8(0xdc), u8(0xdd)}) {
        const bool words = op & 1;
        const bool add = op & 4;
        const u32 max = words ? 65535 : 255;
        for (u32 a : {0u, 1u, max - 1, max}) for (u32 b : {0u, 1u, max - 1, max}) {
            CpuHarness h;
            const u64 broadcast = words ? 0x0001000100010001ull : 0x0101010101010101ull;
            h.state().mmx[0] = a * broadcast; h.state().mmx[1] = b * broadcast;
            h.bytes({0x0f, op, 0xc1}); h.cpu.step();
            const u32 result = add ? std::min(max, a + b) : (a < b ? 0 : a - b);
            CHECK_EQ(h.state().mmx[0], result * broadcast);
        }
    }
    CpuHarness h;
    h.state().mmx[0] = 0xff00ff00ff00ff00ull;
    h.state().mmx[1] = 0x123456789abcdef0ull;
    h.bytes({0x0f, 0xdf, 0xc1}); h.cpu.step();
    CHECK_EQ(h.state().mmx[0], 0x0034007800bc00f0ull);
}

TEST(audit_pii_mmx_availability_and_emms_tags) {
    for (u32 cr0 : {4u, 8u, 12u}) for (u8 op : {u8(0x6f), u8(0x77)}) {
        CpuHarness h;
        install_idt(h, {6, 7});
        h.state().cr0 |= cr0;
        h.bytes({0x0f, op, 0xc1}); h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), (cr0 & 4) ? 6 : 7);
        CHECK_EQ(h.state().fpu_tag, 0xffffu);
    }
    CpuHarness h;
    h.cpu.fpu_push(1);
    h.bytes({0x0f, 0xef, 0xc0, 0x0f, 0x77});
    h.cpu.step();
    CHECK_EQ(h.state().fpu_tag, 0u); CHECK_EQ(h.state().fpu_top, 0);
    h.cpu.step();
    CHECK_EQ(h.state().fpu_tag, 0xffffu);
    for (const auto& r : h.state().fpu) CHECK(r.empty);
}

TEST(audit_pii_rejects_post_pii_integer_extensions) {
    for (int op : {0x70, 0xd4, 0xd7, 0xda, 0xde, 0xe0, 0xe3, 0xe4, 0xe7,
                  0xea, 0xee, 0xf4, 0xf6, 0xf7, 0xfb}) {
        CpuHarness h;
        install_idt(h, {6});
        h.state().mmx[0] = 0x12345678;
        h.bytes({0x0f, u8(op), 0xc1, 0}); h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6);
        CHECK_EQ(h.state().mmx[0], 0x12345678ull);
    }
}

TEST(audit_pii_x87_scale_round_and_register_arithmetic) {
    CpuHarness h;
    h.cpu.fpu_push(-2.75L); h.cpu.fpu_push(3.0L);
    h.bytes({0xd9, 0xfd}); h.cpu.step(); // FSCALE
    CHECK_EQ(h.state().fpu_top, 6);
    CHECK(h.cpu.fpu_st(0) == 0.75L); CHECK(h.cpu.fpu_st(1) == -2.75L);
    for (u32 rc : {0u, 0x400u, 0x800u, 0xc00u}) {
        CpuHarness g;
        g.state().fpu_control = u16(0x37f | rc);
        g.cpu.fpu_push(-2.5L); g.bytes({0xd9, 0xfc}); g.cpu.step();
        CHECK(g.cpu.fpu_st(0) == (rc == 0x400 ? -3.0L : -2.0L));
        CHECK_EQ(g.state().fpu_top, 7);
    }
    const long double results[] = {-6, 6, 0.25L, 4};
    for (int i = 0; i < 4; ++i) {
        CpuHarness g;
        g.cpu.fpu_push(8); g.cpu.fpu_push(2);
        g.bytes({0xdc, u8(0xe1 + i * 8)}); g.cpu.step();
        CHECK(g.cpu.fpu_st(1) == results[i]); CHECK(g.cpu.fpu_st(0) == 2);
    }
}

TEST(audit_pii_x87_remainders_use_correct_rounding_and_quotient_bits) {
    for (u8 op : {u8(0xf5), u8(0xf8)}) for (int q = 0; q < 8; ++q) {
        CpuHarness h;
        h.cpu.fpu_push(4); h.cpu.fpu_push(q * 4 + 3);
        h.bytes({0xd9, op}); h.cpu.step();
        const unsigned quotient = op == 0xf5 ? (q + 1) & 7 : q;
        CHECK(h.cpu.fpu_st(0) == (op == 0xf5 ? -1.0L : 3.0L));
        CHECK_EQ(h.state().fpu_status & 0x4500u,
                 ((quotient & 4) ? 0x100u : 0) | ((quotient & 2) ? 0x4000u : 0));
        CHECK_EQ((h.state().fpu_status >> 9) & 1u, quotient & 1u);
    }
}

TEST(audit_pii_x87_environment_preserves_last_instruction_and_clears_exceptions) {
    CpuHarness h;
    h.bytes({0xd9, 0xe8, 0xd9, 0x35}); h.emit32(0x4000); // FLD1; FNSTENV
    h.cpu.step(); h.cpu.step();
    CHECK_EQ(h.bus.read32(0x400c), 0x1000u);
    CHECK_EQ(h.bus.read16(0x4012), 0x1e8u);
    h.state().fpu_status = 0xc7ff;
    h.state().fpu_invalid = true;
    h.bytes({0xdb, 0xe2}); h.cpu.step();
    CHECK_EQ(h.state().fpu_status & 0x80ffu, 0u);
    CHECK_EQ(h.state().fpu_status & 0x4700u, 0x4700u);
    CHECK(!h.state().fpu_invalid);
}

TEST(audit_pii_x87_extended_special_values_and_free_register) {
    for (bool nan : {false, true}) {
        CpuHarness h;
        h.bus.write64(0x4000, nan ? 0xc000000000000000ull : 0x8000000000000000ull);
        h.bus.write16(0x4008, 0x7fff);
        h.bytes({0xdb, 0x2d}); h.emit32(0x4000);
        h.bytes({0xdb, 0x3d}); h.emit32(0x4010);
        h.cpu.step();
        CHECK(nan ? std::isnan(h.cpu.fpu_st(0)) : std::isinf(h.cpu.fpu_st(0)));
        h.cpu.step();
        CHECK_EQ(h.bus.read64(0x4010), nan ? 0xc000000000000000ull : 0x8000000000000000ull);
        CHECK_EQ(h.bus.read16(0x4018) & 0x7fffu, 0x7fffu);
    }
    CpuHarness h;
    h.cpu.fpu_push(1); h.cpu.fpu_push(2);
    h.bytes({0xdd, 0xc1}); h.cpu.step(); // FFREE ST(1) = physical R7
    CHECK(h.state().fpu[7].empty); CHECK(!h.state().fpu[6].empty);
    CHECK_EQ(h.state().fpu_top, 6);
}

TEST(audit_pii_tss_selector_slots_and_io_map_are_independent) {
    CpuHarness h;
    h.state().gdtr_limit = 0x37;
    segment_desc(h, 0x528, 0x2000, 0x100, 0x89);
    segment_desc(h, 0x530, 0x2400, 0x100, 0x89);
    h.set_r(0, 0x28); h.bytes({0x0f, 0x00, 0xd8}); h.cpu.step();
    for (u32 off : {0x4au, 0x4eu, 0x52u, 0x56u, 0x5au, 0x5eu}) {
        h.bus.write16(0x2000 + off, 0xa5a5);
        h.bus.write16(0x2400 + off, 0xa5a5); // reserved halves are not selectors
    }
    h.bus.write32(0x2420, 0x1800); h.bus.write32(0x2424, 2);
    h.bus.write32(0x2438, 0x9000);
    h.bus.write16(0x244c, 8); h.bus.write16(0x2450, 0x10);
    for (u32 off : {0x48u, 0x54u, 0x58u, 0x5cu}) h.bus.write16(0x2400 + off, 0x10);
    h.bus.write16(0x2464, 0); // T independent of I/O map
    h.bus.write16(0x2466, 0x81); // an odd bitmap offset must be preserved
    h.bus.write8(0x2480, 0xff); h.bus.write8(0x2481, 0x02);
    h.bytes({0xea}); h.emit32(0); h.emit16(0x30); h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), -1);
    CHECK_EQ(h.state().tr, 0x30u);
    CHECK_EQ(h.state().eip, 0x1800u);
    for (unsigned i = 0; i < 6; ++i) {
        CHECK_EQ(h.bus.read16(0x2048 + i * 4), i == 1 ? 8u : 0x10u);
        CHECK_EQ(h.bus.read16(0x204a + i * 4), 0xa5a5u);
        CHECK_EQ(h.state().seg[i].selector, i == 1 ? 8u : 0x10u);
    }
    h.state().seg[1].access = 0xfa; // CPL3 consults the bitmap
    CHECK(h.cpu.io_allowed(0));
    CHECK(!h.cpu.io_allowed(1));
}

TEST(audit_pii_global_translation_and_dirty_survive_cr3_reload) {
    CpuHarness h;
    h.state().cr0 |= 0x80000000u;
    h.state().cr4 = 0x80;
    h.state().cr3 = 0x10000;
    h.bus.write32(0x10000, 0x11003);
    h.bus.write32(0x11004, 0x1003); // code
    h.bus.write32(0x11010, 0x30103); // global data
    h.bus.write32(0x11014, 0x31003); // non-global data
    h.bus.write32(0x20000, 0x21003);
    h.bus.write32(0x21010, 0x32103); h.bus.write32(0x21014, 0x33003);
    CHECK_EQ(h.cpu.translate(0x4000, false), 0x30000u);
    CHECK_EQ(h.cpu.translate(0x5000, false), 0x31000u);
    h.set_r(0, 0x20000); h.bytes({0x0f, 0x22, 0xd8}); h.cpu.step(); // MOV CR3,EAX
    CHECK_EQ(h.cpu.translate(0x4000, true), 0x30000u);
    CHECK_EQ(h.bus.read32(0x11010) & 0x40u, 0x40u);
    CHECK_EQ(h.bus.read32(0x21010) & 0x60u, 0u);
    CHECK_EQ(h.cpu.translate(0x5000, false), 0x33000u);
    h.cpu.invalidate_tlb_page(0x4000);
    CHECK_EQ(h.cpu.translate(0x4000, false), 0x32000u);
}

TEST(audit_pii_shld_shrd_define_overflow_for_count_one) {
    for (u8 op : {u8(0xa4), u8(0xac)}) for (u32 value : {0u, 0x40000000u, 0x80000000u, 0xffffffffu}) {
        CpuHarness h;
        h.set_r(0, value); h.set_r(1, 1);
        h.bytes({0x0f, op, 0xc8, 1}); h.cpu.step();
        const u32 result = op == 0xa4 ? value << 1 : (value >> 1) | 0x80000000u;
        CHECK_EQ(h.r(0), result);
        CHECK_EQ(h.flag(OF) != 0, ((value ^ result) & 0x80000000u) != 0);
    }
}

TEST(audit_pii_verr_verw_ignore_present_bit) {
    for (u8 modrm : {u8(0xe0), u8(0xe8)}) {
        CpuHarness h;
        segment_desc(h, 0x510, 0, 0xffff, 0x12);
        h.set_r(0, 0x10); h.bytes({0x0f, 0x00, modrm}); h.cpu.step();
        CHECK(h.flag(ZF));
        CHECK_EQ(h.cpu.last_exception_vector(), -1);
    }
}

TEST(audit_pii_x87_partial_remainder_requires_multiple_steps) {
    for (u8 op : {u8(0xf5), u8(0xf8)}) {
        CpuHarness h;
        h.cpu.fpu_push(3); h.cpu.fpu_push(std::ldexp(1.0L, 100));
        h.bytes({0xd9, op}); h.cpu.step();
        CHECK(h.state().fpu_status & 0x0400u);
        for (int i = 0; i < 8 && (h.state().fpu_status & 0x0400u); ++i) {
            h.state().eip = 0x1000; h.cpu.step();
        }
        CHECK_EQ(h.state().fpu_status & 0x0400u, 0u);
        CHECK(h.cpu.fpu_st(0) == 1.0L);
        CHECK_EQ(h.state().fpu_top, 6);
    }
}

TEST(audit_pii_fucomi_nan_sets_all_three_flags_without_changing_c0_c2_c3) {
    CpuHarness h;
    h.cpu.fpu_push(1); h.cpu.fpu_push(std::numeric_limits<long double>::quiet_NaN());
    h.state().fpu_status = 0x4100;
    h.state().eflags |= OF | SF | AF;
    h.bytes({0xdb, 0xe9}); h.cpu.step();
    CHECK_EQ(h.state().eflags & (ZF | PF | CF | OF | SF | AF), u32(ZF | PF | CF));
    CHECK_EQ(h.state().fpu_status & 0x4500u, 0x4100u);
}

TEST(audit_pii_sysenter_sysexit_use_flat_caches_without_gdt_access) {
    CpuHarness h;
    h.enter_flat_protected(true);
    h.state().gdtr_base = 0xffff0000; h.state().gdtr_limit = 0;
    h.state().sysenter_cs = 8;
    h.state().sysenter_eip = 0x2000; h.state().sysenter_esp = 0x9000;
    h.state().eflags = 2 | IF | CF;
    h.bytes({0x0f, 0x34}); h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), -1);
    CHECK_EQ(h.cpu.cpl(), 0); CHECK_EQ(h.r(4), 0x9000u);
    CHECK_EQ(h.state().eflags, 2u | CF);
    CHECK_EQ(h.state().seg[1].base, 0u); CHECK_EQ(h.state().seg[1].limit, 0xffffffffu);
    CHECK_EQ(h.state().seg[2].base, 0u); CHECK_EQ(h.state().seg[2].limit, 0xffffffffu);
    h.set_eip(0x2000); h.bytes({0x0f, 0x35}); h.set_r(2, 0x3000); h.set_r(1, 0x7000);
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), -1);
    CHECK_EQ(h.cpu.cpl(), 3); CHECK_EQ(h.r(4), 0x7000u); CHECK_EQ(h.eip(), 0x3000u);
    CHECK_EQ(h.state().eflags, 2u | CF); // SYSEXIT does not force IF
    CHECK_EQ(h.state().seg[1].selector, 0x1bu); CHECK_EQ(h.state().seg[2].selector, 0x23u);
}

TEST(audit_pii_sysenter_sysexit_reject_real_mode_and_zero_cs) {
    for (bool real : {false, true}) for (u8 op : {u8(0x34), u8(0x35)}) {
        CpuHarness h;
        if (real) h.reset_real();
        h.state().sysenter_cs = real ? 8 : 0;
        h.bytes({0x0f, op}); h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 13);
        CHECK_EQ(h.cpu.last_exception_error(), 0u);
    }
}

TEST(audit_pii_smm_return_invalidates_cached_translation) {
    CpuHarness h;
    h.state().cr0 |= 0x80000000u; h.state().cr3 = 0x10000;
    h.bus.write32(0x10000, 0x11003); h.bus.write32(0x11000, 0x20003);
    CHECK_EQ(h.cpu.translate(0, false), 0x20000u);
    h.cpu.enter_smm();
    h.bus.write32(0x11000, 0x21003);
    h.cpu.resume_smm();
    CHECK_EQ(h.cpu.translate(0, false), 0x21000u);
}

TEST(audit_pii_pmullw_high_unsigned_products_wrap_without_signed_overflow) {
    CpuHarness h;
    h.state().mmx[0] = 0xffffffffffffffffull;
    h.state().mmx[1] = 0xffffffffffffffffull;
    h.bytes({0x0f, 0xd5, 0xc1}); h.cpu.step();
    CHECK_EQ(h.state().mmx[0], 0x0001000100010001ull);
}

// Exercise the interpreter's side-effect-free probe separately from MOV via step().
namespace oldbox {
struct CpuRamProbe {
    static u8* lookup(Cpu& cpu, u32 offset, u32 size, SegReg seg, bool write) {
        return cpu.lookup_operand_ram(offset, size, seg, write);
    }
};
}

TEST(audit_operand_ram_widths_segments_and_page_edges) {
    for (u32 size : {1u, 2u, 4u}) {
        CpuHarness h;
        h.state().seg[3].base = 0x20000;
        h.state().seg[2].base = 0x30000;
        const u32 offset = 0x1000 - size;
        const u32 mask = 0xffffffffu >> (32 - 8 * size);
        for (auto seg : {SegReg::ds, SegReg::ss}) {
            const u32 addr = h.state().seg[unsigned(seg)].base + offset;
            for (bool write : {true, false}) {
                CHECK(CpuRamProbe::lookup(h.cpu, offset, size, seg, write) == h.bus.ram_data() + addr);
                if (size > 1) CHECK(!CpuRamProbe::lookup(h.cpu, offset + 1, size, seg, write));
                if (seg == SegReg::ss) h.emit(0x36);
                if (size == 2) h.emit(0x66);
                h.emit(u8((write ? 0xa2 : 0xa0) + (size != 1)));
                h.emit32(offset);
            }
            const u32 value = seg == SegReg::ds ? 0x12345678u : 0xabcdef01u;
            h.bus.write32(addr, 0);
            h.set_r(0, value);
            h.cpu.step();
            CHECK_EQ(h.bus.read32(addr), value & mask);
            h.set_r(0, 0);
            h.cpu.step();
            CHECK_EQ(h.r(0), value & mask);
            CHECK_EQ(h.eip(), h.code);
        }
    }
}

TEST(audit_operand_ram_tlb_dirty_wp_and_restart) {
    CpuHarness h;
    install_idt(h, {14});
    h.state().cr3 = 0x10000;
    h.bus.write32(0x10000, 0x11007);
    for (u32 page : {0u, 1u, 7u}) h.bus.write32(0x11000 + page * 4, (page << 12) | 7);
    h.bus.write32(0x11010, 0x20001); // supervisor, read-only, initially WP=0
    h.bus.write32(0x20010, 0x11223344);
    h.state().cr0 |= 0x80000000u;
    for (u8 op : {0xa1, 0xa3, 0xa3, 0xa3}) { h.emit(op); h.emit32(0x4010); }
    auto lookup = [&](bool write) { return CpuRamProbe::lookup(h.cpu, 0x4010, 4, SegReg::ds, write); };
    CHECK(!lookup(false));
    CHECK_EQ(h.bus.read32(0x11010), 0x20001u);
    h.cpu.step();
    CHECK_EQ(h.r(0), 0x11223344u);
    CHECK(lookup(false) == h.bus.ram_data() + 0x20010);
    CHECK(!lookup(true));
    CHECK_EQ(h.bus.read32(0x11010), 0x20021u);
    h.set_r(0, 1);
    h.cpu.step();
    CHECK_EQ(h.bus.read32(0x11010), 0x20061u);
    CHECK_EQ(h.bus.read32(0x20010), 1u);
    CHECK(lookup(true) == h.bus.ram_data() + 0x20010);
    h.set_r(0, 2);
    h.cpu.step();
    CHECK_EQ(h.bus.read32(0x20010), 2u);
    h.state().seg[1].access = 0xfa; // same translation, CPL3
    CHECK(!lookup(false));
    CHECK(!lookup(true));
    h.state().seg[1].access = 0x9a;
    h.state().cr0 |= 0x10000u;
    h.state().cr2 = 0xfeed;
    CHECK(!lookup(true));
    CHECK_EQ(h.state().cr2, 0xfeedu);
    h.set_r(0, 3);
    const u32 fault_ip = h.eip();
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 14);
    CHECK_EQ(h.cpu.last_exception_error(), 3u);
    CHECK_EQ(h.state().cr2, 0x4010u);
    CHECK_EQ(h.bus.read32(h.r(4) + 4), fault_ip);
    CHECK_EQ(h.bus.read32(0x20010), 2u);
}

TEST(audit_operand_ram_split_pages_use_both_translations) {
    CpuHarness h;
    h.state().cr3 = 0x10000;
    h.bus.write32(0x10000, 0x11007);
    h.bus.write32(0x11004, 0x1007);
    h.bus.write32(0x11010, 0x20007);
    h.bus.write32(0x11014, 0x30007);
    h.state().cr0 |= 0x80000000u;
    h.cpu.write_linear8(0x4fff, 0x78); // warm, writable first page
    h.bus.write32(0x30000, 0x123456);
    h.emit(0xa1); h.emit32(0x4fff);
    h.emit(0xa3); h.emit32(0x4fff);
    h.cpu.step();
    CHECK_EQ(h.r(0), 0x12345678u);
    h.set_r(0, 0xaabbccdd);
    h.cpu.step();
    CHECK_EQ(h.bus.read8(0x20fff), 0xddu);
    CHECK_EQ(h.bus.read32(0x30000), 0xaabbccu);
    CHECK_EQ(h.bus.read32(0x21000), 0u);
}

TEST(audit_operand_ram_live_a20_mapping_and_write_watch) {
    CpuHarness h;
    struct Device : MemoryDevice {
        int reads = 0, writes = 0;
        u8 value = 0x18;
        u8 read8(u32) override { ++reads; return value; }
        void write8(u32, u8 v) override { ++writes; value = v; }
    } device;
    h.bus.write8(0x120000, 0x12);
    h.bus.write8(0x20000, 0x34);
    for (u8 op : {0xa0, 0xa0, 0xa0, 0xa2, 0xa2}) { h.emit(op); h.emit32(0x120000); }
    h.cpu.step();
    CHECK_EQ(h.r8(0), 0x12u);
    h.bus.set_a20(false);
    h.cpu.step();
    CHECK_EQ(h.r8(0), 0x34u);
    h.bus.map_mmio(0x20000, 1, &device, "operand");
    h.cpu.step();
    CHECK_EQ(h.r8(0), 0x18u);
    h.set_r(0, 0x5a);
    h.cpu.step();
    CHECK_EQ(device.reads, 1);
    CHECK_EQ(device.writes, 1);
    CHECK_EQ(device.value, 0x5au);
    h.bus.unmap_device(0x20000, 1, &device);
    CHECK_EQ(h.bus.read8(0x20000), 0x34u);
    int writes = 0;
    h.bus.set_write_watch(0x20000, 0x20000, [&](u32 addr, u32 v, int bits) {
        ++writes;
        CHECK_EQ(addr, 0x20000u);
        CHECK_EQ(v, 0x5au);
        CHECK_EQ(bits, 8);
    });
    h.cpu.step();
    CHECK_EQ(writes, 1);
    CHECK_EQ(h.bus.read8(0x20000), 0x5au);
    h.bus.set_a20(true);
    CHECK_EQ(h.bus.read8(0x120000), 0x12u);
}

TEST(audit_operand_ram_segment_faults_precede_paging) {
    for (auto seg : {SegReg::ds, SegReg::ss}) {
        CpuHarness h;
        install_idt(h, {12, 13});
        auto& s = h.state().seg[unsigned(seg)];
        s.access = 0x96; // expand down
        s.limit = 0x4000;
        if (seg == SegReg::ss) h.emit(0x36);
        h.emit(0xa3); h.emit32(0x4000);
        h.state().cr3 = 0x10000;
        h.bus.write32(0x10000, 0x11007);
        for (u32 page : {0u, 1u, 7u}) h.bus.write32(0x11000 + page * 4, (page << 12) | 7);
        h.state().cr0 |= 0x80000000u;
        h.state().cr2 = 0xfeed;
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), seg == SegReg::ss ? 12 : 13);
        CHECK_EQ(h.cpu.last_exception_error(), seg == SegReg::ss ? 0u : 0x10u);
        CHECK_EQ(h.state().cr2, 0xfeedu);
        CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
    }
    CpuHarness h;
    install_idt(h, {13});
    h.state().seg[3].base = 0x20003; // wrapped linear address would be plain RAM
    h.emit(0xa3); h.emit32(0xfffffffe);
    h.set_r(0, 0x12345678);
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 13);
    CHECK_EQ(h.bus.read32(0x20001), 0u);
}

TEST(audit_operand_ram_alignment_and_debug_checks) {
    CpuHarness h;
    h.enter_flat_protected(true);
    h.state().seg[3].base = 0x20001;
    h.state().cr0 |= 0x40000u;
    h.state().eflags |= AC;
    h.state().idtr_base = 0x600;
    h.state().idtr_limit = 0x7ff;
    gate(h, 17, 0x1b, 0x3000);
    h.emit(0xa3); h.emit32(0);
    h.set_r(0, 0x11223344);
    h.cpu.step();
    CHECK_EQ(h.cpu.last_exception_vector(), 17);
    CHECK_EQ(h.bus.read32(0x20001), 0u);
    CHECK_EQ(h.bus.read32(h.r(4)), 0x1000u);

    CpuHarness g;
    install_idt(g, {1});
    g.state().seg[3].base = 0x20000;
    g.state().dr[0] = 0x20002;
    g.state().dr[7] = 0x00010001u; // one byte within the store
    g.emit(0xa3); g.emit32(0);
    g.set_r(0, 0x11223344);
    g.cpu.step();
    CHECK_EQ(g.cpu.last_interrupt(), 1u);
    CHECK(g.state().dr[6] & 1u);
    CHECK_EQ(g.bus.read32(0x20000), 0x11223344u);
    CHECK_EQ(g.bus.read32(g.r(4)), g.code); // trap after the completed store
}

TEST(audit_pii_decode_cache_cs16_distinguishes_code_size) {
    CpuHarness h;
    h.bytes({0xb8, 0x34, 0x12, 0x78, 0x56}); // MOV AX/EAX, imm16/imm32
    h.bus.write8(0x1020, 0x8a); // MOV AL, [ESP] or [SI]
    h.bus.write16(0x1021, 0x2404);
    h.set_r(6, 0x43215000);
    h.set_r(4, 0x6000);
    h.bus.write8(0x5000, 0x12);
    h.bus.write8(0x6000, 0x34);
    auto run = [&](u32 ip, u32 end, u32 result, u64 hits) {
        h.state().eip = ip;
        h.set_r(0, 0xabcd0000);
        h.cpu.step();
        CHECK_EQ(h.eip(), end);
        CHECK_EQ(h.r(0), result);
        CHECK_EQ(h.cpu.decode_cache_hits(), hits);
    };
    run(0x1000, 0x1005, 0x56781234, 0);
    run(0x1020, 0x1023, 0xabcd0034, 0);
    run(0x1000, 0x1005, 0x56781234, 1);
    run(0x1020, 0x1023, 0xabcd0034, 2);
    h.state().seg[1].flags &= ~0x40u;
    run(0x1000, 0x1003, 0xabcd1234, 2);
    run(0x1020, 0x1022, 0xabcd0012, 2);
    run(0x1000, 0x1003, 0xabcd1234, 3);
    run(0x1020, 0x1022, 0xabcd0012, 4);
    h.bus.write8_raw(0x1003, 0x90); // outside the CS16 instruction
    run(0x1000, 0x1003, 0xabcd1234, 5);
    h.bus.write8_raw(0x1002, 0xee);
    run(0x1000, 0x1003, 0xabcdee34, 5);
    run(0x1000, 0x1003, 0xabcdee34, 6);
    h.state().seg[1].flags |= 0x40u;
    run(0x1000, 0x1005, 0x5690ee34, 6);
    run(0x1020, 0x1023, 0xabcd0034, 6);
    run(0x1000, 0x1005, 0x5690ee34, 7);
    run(0x1020, 0x1023, 0xabcd0034, 8);
}

TEST(audit_pii_decode_cache_cs16_modrm_addressing) {
    CpuHarness h;
    h.state().seg[1].flags &= ~0x40u;
    h.state().seg[3].base = 0x10000; // DS
    h.state().seg[2].base = 0x30000; // SS
    h.set_r(3, 0x1234fff0); // BX
    h.set_r(5, 0x5678fffc); // BP
    h.set_r(6, 0x9abc0020); // SI
    h.set_r(7, 0xdef00008); // DI
    constexpr u16 offsets[] = {0x10, 0xfff8, 0x1c, 4, 0x20, 8, 0xfffc, 0xfff0};
    u64 hits = 0;
    auto run = [&](u32 end, u32 result, u64 expected_hits) {
        h.state().eip = 0x1000;
        h.set_r(0, 0xbeef0000);
        h.cpu.step();
        CHECK_EQ(h.eip(), end);
        CHECK_EQ(h.r(0), result);
        CHECK_EQ(h.cpu.decode_cache_hits(), expected_hits);
    };
    for (u8 mod = 0; mod < 3; ++mod) {
        for (u8 rm = 0; rm < 8; ++rm) {
            const bool direct = mod == 0 && rm == 6;
            const bool uses_bp = !direct && (rm == 2 || rm == 3 || rm == 6);
            const u16 offset = direct ? 0x1234 : u16(offsets[rm] + (mod == 1 ? -32 : mod == 2 ? 0x1234 : 0));
            const u32 length = mod == 1 ? 3 : (mod == 2 || direct ? 4 : 2);
            const u32 address = (uses_bp ? 0x30000 : 0x10000) + offset;
            h.bus.write8(0x1000, 0x8b); // MOV AX, r/m16
            h.bus.write8(0x1001, (mod << 6) | rm);
            h.bus.write16(0x1002, mod == 1 ? 0xe0 : 0x1234);
            h.bus.write16(address, 0x1234);
            run(0x1000 + length, 0xbeef1234, hits);
            // Cached addresses depend on live memory and segment bases.
            h.bus.write16(address, 0xabcd);
            run(0x1000 + length, 0xbeefabcd, ++hits);
            h.bus.write8(0x1000, 0x8d); // LEA AX, r/m16
            const auto old_ds = h.state().seg[3];
            const auto old_ss = h.state().seg[2];
            h.state().seg[3].valid = false;
            h.state().seg[3].limit = 0;
            h.state().seg[2].limit = 0;
            run(0x1000 + length, 0xbeef0000 | offset, hits);
            run(0x1000 + length, 0xbeef0000 | offset, ++hits);
            h.state().seg[3] = old_ds;
            h.state().seg[2] = old_ss;
        }
    }

    h.bus.write16(0x1000, 0x4089); // MOV [BX+SI+disp8], AX
    h.bus.write8(0x1002, 0xe0);
    h.state().eip = 0x1000;
    h.set_r(0, 0xface5678);
    h.cpu.step();
    CHECK_EQ(h.bus.read16(0x1fff0), 0x5678u);
    h.set_r(6, 0x24680030); // same instruction, new address and DS base
    h.state().seg[3].base = 0x20000;
    h.state().eip = 0x1000;
    h.set_r(0, 0xbeef4321);
    h.cpu.step();
    CHECK_EQ(h.bus.read16(0x20000), 0x4321u);
    CHECK_EQ(h.bus.read16(0x1fff0), 0x5678u);
    CHECK_EQ(h.r(0), 0xbeef4321u);
    CHECK_EQ(h.cpu.decode_cache_hits(), ++hits);
}

TEST(audit_pii_decode_cache_cs16_flags_and_branches) {
    CpuHarness h;
    h.state().seg[1].flags &= ~0x40u;
    h.bytes({0xb8, 0xff, 0x7f, 0x40, 0x48, 0x01, 0xc8, 0x19, 0xc8,
             0x39, 0xc8, 0x85, 0xc0, 0xb4, 0x12, 0x88, 0xe3});
    for (int pass = 0; pass < 2; ++pass) {
        const u64 hits = h.cpu.decode_cache_hits();
        const u64 cycles = h.state().cycles;
        h.state().eip = 0x1000;
        h.state().eflags = 2 | CF;
        h.set_r(0, 0xbeef0000);
        h.set_r(1, 0xcafe8001);
        h.set_r(3, 0xfeed0000);
        h.cpu.step(); // MOV AX,7fffh
        CHECK_EQ(h.r(0), 0xbeef7fffu);
        h.cpu.step(); // INC AX
        CHECK_EQ(h.r(0), 0xbeef8000u);
        CHECK((h.eflags() & (CF | OF | SF)) == (CF | OF | SF));
        h.cpu.step(); // DEC AX
        CHECK_EQ(h.r(0), 0xbeef7fffu);
        CHECK((h.eflags() & (CF | OF | SF)) == (CF | OF));
        h.cpu.step(); // ADD AX,CX
        CHECK_EQ(h.r(0), 0xbeef0000u);
        check_flags(h, ref_add(0x7fff, 0x8001, 0, 2), __LINE__);
        h.cpu.step(); // SBB AX,CX with CF
        CHECK_EQ(h.r(0), 0xbeef7ffeu);
        check_flags(h, ref_sub(0, 0x8001, 0x7ffe, 2, true), __LINE__);
        h.cpu.step(); // CMP AX,CX
        CHECK_EQ(h.r(0), 0xbeef7ffeu);
        check_flags(h, ref_sub(0x7ffe, 0x8001, 0xfffd, 2), __LINE__);
        h.cpu.step(); // TEST AX,AX
        check_flags(h, ref_logic(0x7ffe, 2), __LINE__);
        h.cpu.step(); // MOV AH,12h
        h.cpu.step(); // MOV BL,AH
        CHECK_EQ(h.r(0), 0xbeef12feu);
        CHECK_EQ(h.r(3), 0xfeed0012u);
        CHECK_EQ(h.eip(), 0x1011u);
        CHECK_EQ(h.state().cycles - cycles, 18u);
        CHECK_EQ(h.cpu.decode_cache_hits() - hits, pass ? 9u : 0u);
    }

    // CS base puts the 64 KiB EIP boundary in the middle of a RAM page.
    h.state().seg[1].base = 0x100;
    h.bus.write16(0x100fe, 0x0174); // JZ +1 at EIP fffeh
    h.bus.write16(0x11100, 0xfd74); // JZ -3 at EIP 11000h
    const u64 hits = h.cpu.decode_cache_hits();
    auto branch = [&](u32 ip, bool taken, u32 end, u64 expected_hits) {
        h.cpu.set_flag(ZF, taken);
        h.state().eip = ip;
        h.cpu.step();
        CHECK_EQ(h.eip(), end);
        CHECK_EQ(h.cpu.decode_cache_hits(), expected_hits);
    };
    branch(0xfffe, false, 0x10000, hits);
    branch(0xfffe, true, 1, hits + 1);
    branch(0x11000, false, 0x11002, hits + 1);
    branch(0x11000, true, 0x0fff, hits + 2);
}

TEST(audit_pii_decode_cache_cs16_fallback_modes_prefixes_and_devices) {
    CpuHarness h;
    h.state().seg[1].flags &= ~0x40u;
    h.bytes({0x8b, 0xc3}); // MOV AX,BX
    h.bus.write16(0x1010, 0x8b66); // operand override: MOV EAX,EBX
    h.bus.write8(0x1012, 0xc3);
    h.bus.write16(0x1020, 0x8b67); // address override: MOV AX,[EBX]
    h.bus.write8(0x1022, 0x03);
    h.bus.write8(0x1030, 0x90); // unsupported by decoded executor
    h.bus.write16(0x5000, 0x2468);
    auto run = [&](u32 ip, u32 end, u32 eax, u32 ebx, u64 hits) {
        h.state().eip = ip;
        h.set_r(0, 0xbeef0000);
        h.set_r(3, ebx);
        h.cpu.step();
        CHECK_EQ(h.r(0), eax);
        CHECK_EQ(h.eip(), end);
        CHECK_EQ(h.cpu.decode_cache_hits(), hits);
    };
    run(0x1000, 0x1002, 0xbeef5678, 0x12345678, 0);
    run(0x1000, 0x1002, 0xbeef5678, 0x12345678, 1);
    for (int pass = 0; pass < 2; ++pass) {
        run(0x1010, 0x1013, 0x12345678, 0x12345678, 1);
        run(0x1020, 0x1023, 0xbeef2468, 0x5000, 1);
        run(0x1030, 0x1031, 0xbeef0000, 0, 1);
    }
    struct CodeDevice : MemoryDevice {
        Bus& bus;
        Cpu& cpu;
        std::vector<u32> offsets;
        CodeDevice(Bus& b, Cpu& c) : bus(b), cpu(c) {}
        u8 read8(u32 offset) override {
            CHECK(bus.code_fetch());
            CHECK_EQ(cpu.state().eip, 0x1000u + offset);
            offsets.push_back(offset);
            return offset == 0 ? 0x8b : 0xc1; // MOV AX,CX
        }
        u16 read16(u32) override { CHECK(false); return 0; }
        u32 read32(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
    } device(h.bus, h.cpu);
    h.bus.map_mmio(0x1000, 2, &device, "CS16 instruction test");
    h.set_r(1, 0x43219abc);
    run(0x1000, 0x1002, 0xbeef9abc, 0, 1);
    CHECK((device.offsets == std::vector<u32>{0, 1}));
    h.bus.unmap_device(0x1000, 2, &device);
    CHECK(!h.bus.code_fetch());
    run(0x1000, 0x1002, 0xbeef5678, 0x12345678, 2);

    h.reset_real();
    h.state().seg[1].flags |= 0x40u; // ignored outside protected mode
    run(0x1000, 0x1002, 0xbeef5678, 0x12345678, 2);
    enter_v86(h);
    h.state().seg[1].flags |= 0x40u;
    run(0x1000, 0x1002, 0xbeef5678, 0x12345678, 2);
}

TEST(audit_pii_decode_cache_cs16_precise_faults) {
    CpuHarness h;
    install_idt(h, {13, 6});
    h.state().seg[1].flags &= ~0x40u;
    h.bytes({0x01, 0x08}); // ADD [BX+SI], CX
    h.set_r(3, 0xbeef4000);
    h.set_r(6, 0x12340000);
    h.set_r(1, 0x56780001);
    h.bus.write16(0x4000, 0xffff);
    h.cpu.step();
    CHECK_EQ(h.bus.read16(0x4000), 0u);
    CHECK_EQ(h.cpu.decode_cache_hits(), 0u);

    h.state().eip = 0x1000;
    h.state().eflags = 2;
    h.state().seg[3].access &= ~0x02u; // read succeeds, then write faults
    h.bus.write16(0x4000, 0xffff);
    h.cpu.step();
    CHECK_EQ(h.cpu.decode_cache_hits(), 1u);
    CHECK_EQ(h.cpu.last_exception_vector(), 13);
    CHECK_EQ(h.bus.read16(0x4000), 0xffffu);
    CHECK_EQ(h.r(1), 0x56780001u);
    CHECK_EQ(h.r(3), 0xbeef4000u);
    CHECK_EQ(h.r(6), 0x12340000u);
    CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1000u);
    CHECK_EQ(h.bus.read32(h.r(4) + 12), 2u);

    // Invalid register-form LEA is decoded but still takes its precise #UD.
    h.state().seg[1].flags &= ~0x40u;
    h.bus.write16(0x1010, 0xc08d);
    for (u64 expected_hits : {1u, 2u}) {
        h.state().eip = 0x1010;
        h.state().seg[1].flags &= ~0x40u;
        h.set_r(4, 0x8000);
        h.set_r(0, 0x12345678);
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), 6);
        CHECK_EQ(h.r(0), 0x12345678u);
        CHECK_EQ(h.bus.read32(h.r(4)), 0x1010u);
        CHECK_EQ(h.cpu.decode_cache_hits(), expected_hits);
    }
}

TEST(audit_pii_decode_cache_cs16_fetch_limits_and_page_split) {
    for (bool limit_fault : {false, true}) {
        CpuHarness h;
        install_idt(h, {13, 14});
        h.state().seg[1].flags &= ~0x40u;
        h.state().cr0 |= 0x80000000u;
        h.state().cr3 = 0x10000;
        h.state().cr2 = 0xdeadbeef;
        h.bus.write32(0x10000, 0x11003);
        h.bus.write32(0x11000, 0x00003); // IDT and GDT
        h.bus.write32(0x11004, 0x20003);
        h.bus.write32(0x1100c, 0x03003); // handler
        h.bus.write32(0x1101c, 0x07003); // exception stack
        h.bus.write16(0x20000, 0x34b8);
        h.bus.write8(0x20002, 0x12);
        for (int i = 0; i < 3; ++i) {
            h.state().eip = 0x1000;
            h.cpu.step(); // fetch TLB, cache miss, cache hit
        }
        CHECK_EQ(h.cpu.decode_cache_hits(), 1u);
        h.state().seg[1].limit = 0x1002; // instruction fits, 8-byte probe does not
        h.state().eip = 0x1000;
        h.set_r(0, 0xaabb0000);
        h.cpu.step();
        CHECK_EQ(h.r(0), 0xaabb1234u);
        CHECK_EQ(h.eip(), 0x1003u);
        CHECK_EQ(h.cpu.decode_cache_hits(), 1u);
        h.state().seg[1].limit = 0xffffffffu;

        h.bus.write16(0x20ffe, 0xc38b); // MOV AX,BX fits on the mapped page
        h.set_r(3, 0x87654321);
        for (int i = 0; i < 2; ++i) {
            h.state().eip = 0x1ffe;
            h.cpu.step();
            CHECK_EQ(h.r(0), 0xaabb4321u);
            CHECK_EQ(h.eip(), 0x2000u);
            CHECK_EQ(h.cpu.decode_cache_hits(), 1u);
        }
        h.set_eip(0x1ffe);
        h.set_r(0, 0xaabbccdd);
        h.bus.write16(0x20ffe, 0x78b8); // MOV AX, imm16 crosses the page
        if (limit_fault) h.state().seg[1].limit = 0x1fff;
        h.cpu.step();
        CHECK_EQ(h.cpu.last_exception_vector(), limit_fault ? 13 : 14);
        CHECK_EQ(h.cpu.last_exception_error(), 0u);
        CHECK_EQ(h.state().cr2, limit_fault ? 0xdeadbeefu : 0x2000u);
        CHECK_EQ(h.r(0), 0xaabbccddu);
        CHECK_EQ(h.bus.read32(h.r(4) + 4), 0x1ffeu);
        CHECK_EQ(h.cpu.decode_cache_hits(), 1u);
    }
}
