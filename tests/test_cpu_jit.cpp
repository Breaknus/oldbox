#include "tests/cpu_harness.hpp"
#include "cpu_jit_host.hpp"
#include <algorithm>
#include <bit>
#include <cstring>
#include <limits>

using namespace oldbox;
using namespace oldbox::test;

#if defined(OLDBOX_NATIVE_JIT)
#include "cpu_jit_memory.hpp"

namespace {
void run_to(CpuHarness& h, u64 deadline, u64 limit = 0) {
    while (h.state().cycles < deadline && (!limit || h.state().instructions < limit) &&
           !h.state().shutdown && !h.state().halted) {
        if (!h.cpu.try_jit_block(deadline, limit)) h.cpu.step();
    }
}

void install_gate(CpuHarness& h, u32 vector) {
    h.state().idtr_base = 0x600;
    h.state().idtr_limit = 0x7f;
    h.mem().write32(0x600 + 8 * vector, 0x00081100); // CS 8, handler at 1100h
    h.mem().write32(0x604 + 8 * vector, 0x00008e00); // present 32-bit interrupt gate
    h.set_r(4, 0x5000);
}

void check_cpu(CpuHarness& native, CpuHarness& interpreted) {
    auto& a = native.state();
    auto& b = interpreted.state();
    CHECK(std::equal(std::begin(a.gpr), std::end(a.gpr), std::begin(b.gpr)));
    CHECK_EQ(a.eip, b.eip);
    CHECK_EQ(a.eflags, b.eflags);
    CHECK_EQ(a.cycles, b.cycles);
    CHECK_EQ(a.tsc, b.tsc);
    CHECK_EQ(a.instructions, b.instructions);
    CHECK_EQ(a.cr2, b.cr2);
    CHECK_EQ(native.cpu.last_exception_vector(), interpreted.cpu.last_exception_vector());
    CHECK_EQ(a.fpu_last_ip, b.fpu_last_ip);
    CHECK_EQ(a.fpu_last_cs, b.fpu_last_cs);
    CHECK_EQ(a.fpu_last_op, b.fpu_last_op);
    CHECK_EQ(a.fpu_control, b.fpu_control);
    CHECK_EQ(a.fpu_status, b.fpu_status);
    CHECK_EQ(a.fpu_tag, b.fpu_tag);
    CHECK_EQ(a.fpu_top, b.fpu_top);
    CHECK_EQ(a.fpu_invalid, b.fpu_invalid);
    for (int i = 0; i < 8; ++i) {
        // All native targets are little-endian. On extended-precision hosts
        // compare the 80 meaningful bits, ignoring object padding. This
        // checks NaN payloads and signed zero without narrowing to double.
        constexpr size_t value_bytes = std::numeric_limits<long double>::digits == 64
                                      ? 10 : sizeof(long double);
        CHECK(std::memcmp(&a.fpu[i].value, &b.fpu[i].value, value_bytes) == 0);
        CHECK_EQ(a.fpu[i].empty, b.fpu[i].empty);
        CHECK_EQ(a.fpu[i].ext80_valid, b.fpu[i].ext80_valid);
        if (a.fpu[i].ext80_valid) {
            CHECK_EQ(a.fpu[i].ext80_sign_exp, b.fpu[i].ext80_sign_exp);
            CHECK_EQ(a.fpu[i].ext80_significand, b.fpu[i].ext80_significand);
        }
    }
    CHECK(native.cpu.recent_pcs() == interpreted.cpu.recent_pcs());
    CHECK_EQ(native.cpu.recent_pc_pos(), interpreted.cpu.recent_pc_pos());
}
}

TEST(cpu_jit_integer_and_x87_loop_matches_interpreter) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.set_tsc_mhz(233);
        h->set_r(1, 200);
        h->set_r(6, 0x3400);
        h->mem().write32(0x3400, std::bit_cast<u32>(1.25f));
        h->bytes({
            0xd9, 0x06,         // fld dword [esi]
            0xd9, 0xc0,         // fld st0
            0xd9, 0xc9,         // fxch st1
            0xd8, 0x06,         // fadd dword [esi]
            0xde, 0xc1,         // faddp st1,st0
            0xd9, 0x5e, 0x04,   // fstp dword [esi+4]
            0x8b, 0x5e, 0x04,   // mov ebx,[esi+4]
            0x83, 0xc0, 0x03,   // add eax,3
            0x01, 0xd8,         // add eax,ebx
            0x49,               // dec ecx
            0x75, 0xe8,         // jnz 1000h
        });
        h->halt();
    }
    for (u64 deadline = 512; deadline <= 5120 && !native.cpu.halted(); deadline += 512) {
        run_to(native, deadline);
        run_to(interp, deadline);
        check_cpu(native, interp);
    }
    CHECK(native.cpu.halted());
    CHECK_EQ(native.mem().read32(0x3404), std::bit_cast<u32>(3.75f));
    CHECK(native.cpu.jit_stats().blocks > 100);
    CHECK(native.cpu.jit_stats().instructions > 1000);
    CHECK(native.cpu.jit_stats().x87 > 600);
    CHECK_EQ(interp.cpu.jit_stats().instructions, 0u);
}

TEST(cpu_jit_validates_code_and_stops_at_budget) {
    CpuHarness h;
    h.bytes({0x40, 0x40, 0x40, 0xeb, 0xfb});  // inc eax three times; jmp 1000h
    run_to(h, 1024);
    CHECK(h.cpu.jit_stats().blocks > 0);
    CHECK_EQ(h.eip(), 0x1000u);
    auto before = h.cpu.jit_stats().instructions;
    h.mem().write8(0x1001, 0x48);             // the second increment becomes a decrement
    const u32 eax = h.r(0);
    run_to(h, 1024 + 2 * 4 * 32);
    CHECK_EQ(h.r(0), eax + 32);
    CHECK(h.cpu.jit_stats().instructions > before);
    const u64 cycles = h.state().cycles, instructions = h.state().instructions;
    CHECK(!h.cpu.try_jit_block(cycles + 7));
    CHECK(!h.cpu.try_jit_block(cycles + 8, instructions + 3));
    run_to(h, cycles + 7, instructions + 3);
    CHECK_EQ(h.state().cycles, cycles + 6);
    CHECK_EQ(h.state().instructions, instructions + 3);

    h.state().eip = 0x1000;
    h.cpu.set_trace([](const CpuState&, u16) {});
    CHECK(!h.cpu.try_jit_block(h.state().cycles + 32));
    h.cpu.set_trace({});
    h.cpu.assert_reset();
    CHECK(!h.cpu.try_jit_block(h.state().cycles + 32));
}
TEST(cpu_jit_preserves_x87_nan_payloads) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->set_r(1, 64);
        h->set_r(6, 0x3400);
        h->mem().write32(0x3400, 0x7fc01234u);
        h->mem().write32(0x3404, 0x7f803456u);
        h->bytes({
            0xd9, 0x06,         // fld dword [esi]
            0xd9, 0x46, 0x04,   // fld dword [esi+4]
            0xd9, 0xc9,         // fxch st1
            0xd8, 0x4e, 0x04,   // fmul dword [esi+4]
            0xde, 0xc1,         // faddp st1,st0
            0xd9, 0x5e, 0x08,   // fstp dword [esi+8]
            0x49,               // dec ecx
            0x75, 0xed,         // jnz 1000h
        });
        h->halt();
    }
    run_to(native, 2048);
    run_to(interp, 2048);
    check_cpu(native, interp);
    CHECK(native.cpu.halted());
    CHECK(native.cpu.jit_stats().x87 > 100);
    CHECK_EQ(native.mem().read32(0x3408), interp.mem().read32(0x3408));
}

TEST(cpu_jit_self_modifying_store_exits_before_physical_alias_write) {
    CpuHarness h;
    h.set_r(7, 0x3500);
    h.set_r(3, 0xf9eb464au);
    h.bytes({0x40, 0x89, 0x1f, 0x42, 0x46, 0xeb, 0xf9});
    // inc eax; mov [edi],ebx; inc edx; inc esi; jmp 1000h
    run_to(h, 1000);
    CHECK(h.cpu.jit_stats().blocks > 0);
    CHECK_EQ(h.eip(), 0x1000u);
    h.cpu.drive_a20m(true);
    h.set_r(7, 0x101003); // physical alias of the next instruction
    const auto old = h.state().instructions;
    const auto edx = h.r(2);
    CHECK(h.cpu.try_jit_block(h.state().cycles + 16));
    CHECK_EQ(h.state().instructions, old + 1);
    CHECK_EQ(h.eip(), 0x1001u);
    CHECK_EQ(h.mem().read8(0x1003), 0x42u);
    h.cpu.step();
    CHECK_EQ(h.mem().read8(0x1003), 0x4au); // inc edx -> dec edx
    h.cpu.step();
    CHECK_EQ(h.r(2), edx - 1);
}

TEST(cpu_jit_paging_permissions_and_pending_interrupt_exit) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().cr0 |= 0x80010000u; // paging, write protect even at CPL0
        h->state().cr3 = 0x8000;
        h->mem().write32(0x8000, 0x9003); // page directory
        h->mem().write32(0x9000, 0x0003); // GDT and IDT
        h->mem().write32(0x9004, 0x1003); // code
        h->mem().write32(0x900c, 0x3003); // data
        h->mem().write32(0x9010, 0x4003); // stack
        install_gate(*h, 14);
        h->set_r(7, 0x3000);
        h->bytes({0x40, 0x89, 0x07, 0x90, 0xeb, 0xfa});
        // inc eax; mov [edi],eax; nop; jmp 1000h
        run_to(*h, 800);
        CHECK_EQ(h->mem().read32(0x3000), 100u);
        h->mem().write32(0x900c, 0x3001);
        h->cpu.invalidate_tlb_page(0x3000);
    }
    CHECK(native.cpu.jit_stats().blocks > 0);
    native.cpu.pulse_nmi();
    CHECK(!native.cpu.try_jit_block(1000));
    native.state().nmi_pending = false;
    CHECK(native.cpu.try_jit_block(1000));
    CHECK_EQ(native.eip(), 0x1001u);
    CHECK_EQ(native.mem().read32(0x3000), 100u);
    interp.cpu.step();

    for (auto* h : {&native, &interp}) {
        h->cpu.step(); // deliver the same #PF at the faulting MOV
        CHECK_EQ(h->state().cr2, 0x3000u);
        CHECK_EQ(h->cpu.last_exception_vector(), 14);
        CHECK_EQ(h->eip(), 0x1100u);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
        CHECK_EQ(h->mem().read32(0x3000), 100u);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_respects_expand_down_segments_with_nonzero_base) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        auto& ds = h->state().seg[unsigned(SegReg::ds)];
        ds.base = 0x1000;
        ds.limit = 0xffff;
        ds.access = 0x97; // expand-down writable data
        install_gate(*h, 13);
        h->set_r(7, 0x10200);
        h->bytes({0x40, 0x89, 0x07, 0xeb, 0xfb}); // inc eax; mov [edi],eax; jmp 1000h
        run_to(*h, 600);
        CHECK_EQ(h->eip(), 0x1000u);
        CHECK_EQ(h->mem().read32(0x11200), 100u);
        h->set_r(7, 0xfffcu); // every byte is at or below the lower limit
    }
    CHECK(native.cpu.jit_stats().instructions > 250);
    CHECK(native.cpu.try_jit_block(1000));
    CHECK_EQ(native.eip(), 0x1001u);
    interp.cpu.step();
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->cpu.last_exception_vector(), 13);
        CHECK_EQ(h->eip(), 0x1100u);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
        CHECK_EQ(h->mem().read32(0x10ffc), 0u);
    }
    check_cpu(native, interp);
}

namespace {
void check_native_steps(CpuHarness& native, CpuHarness& interp, unsigned count) {
    const u64 before = native.state().instructions;
    const auto stats = native.cpu.jit_stats().instructions;
    CHECK(native.cpu.try_jit_block(native.state().cycles + 64));
    CHECK_EQ(native.state().instructions, before + count);
    CHECK_EQ(native.cpu.jit_stats().instructions, stats + count);
    for (unsigned i = 0; i < count; ++i) interp.cpu.step();
    check_cpu(native, interp);
}
}

TEST(cpu_jit_immediate_shifts_match_interpreter) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    for (u8 kind : {4, 5, 7}) {
        for (u8 count : {0, 1, 2, 7, 16, 31, 32, 33, 63, 255}) {
            for (u32 value : {0u, 1u, 0x7fffffffu, 0x80000000u, 0x80000001u, 0xffffffffu}) {
                const u8 reg = u8((count + (ip >> 5)) & 7);
                for (u32 initial : {2u, 2u | CF | PF | AF | ZF | SF | IF | DF | OF}) {
                    for (auto* h : {&native, &interp}) {
                        h->set_eip(ip);
                        for (int i = 0; i < 8; ++i) h->set_r(i, 0x87654321u + i);
                        h->set_r(reg, value);
                        h->state().eflags = initial;
                        h->bytes({0xc1, u8(0xc0 | (kind << 3) | reg), count, 0x90});
                        h->halt();
                    }
                    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
                    CHECK(!native.cpu.try_jit_block(native.state().cycles + 3));
                    CHECK(!native.cpu.try_jit_block(native.state().cycles + 4, native.state().instructions + 1));
                    check_native_steps(native, interp, 2);
                    CHECK_EQ(native.eip(), ip + 4);
                    if ((count & 31) == 0) {
                        CHECK_EQ(native.r(reg), value);
                        CHECK_EQ(native.eflags(), initial);
                    }
                    ip += 32;
                }
            }
        }
    }
}

TEST(cpu_jit_byte_register_move_lanes) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    for (u8 op : {0x88, 0x8a}) {
        for (u8 source = 0; source < 8; ++source) {
            for (u8 dest = 0; dest < 8; ++dest) {
                for (auto* h : {&native, &interp}) {
                    h->set_eip(ip);
                    for (int i = 0; i < 8; ++i) h->set_r(i, 0x98765410u + 0x101u * i);
                    h->state().eflags = 2 | CF | AF | OF | DF;
                    const u8 modrm = op == 0x88 ? u8((source << 3) | dest) : u8((dest << 3) | source);
                    h->bytes({op, u8(0xc0 | modrm), 0x90});
                    h->halt();
                }
                const auto value = native.r8(source);
                CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
                check_native_steps(native, interp, 2);
                CHECK_EQ(native.r8(dest), value);
                CHECK_EQ(native.eflags(), 2u | CF | AF | OF | DF);
                CHECK_EQ(native.eip(), ip + 3);
                ip += 32;
            }
        }
    }
}

TEST(cpu_jit_absolute_and_byte_memory_moves_match_interpreter) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[unsigned(SegReg::ds)].base = 0x10000;
        h->state().seg[unsigned(SegReg::ss)].base = 0x20000;
        h->set_r(0, 0x87654321);
        h->set_r(3, 0xabcdef01);
        h->set_r(4, 0x100);
        h->set_r(7, 0x200);
        h->state().eflags = 2 | CF | AF | OF | DF;
        h->mem().write32(0x10100, 0x11223344);
        h->mem().write32(0x10104, 0x55667788);
        h->mem().write32(0x10200, 0xaabbccdd);
        h->mem().write32(0x20100, 0xa1b2c3d4);
        h->bytes({0xa0, 0x00, 0x01, 0x00, 0x00, // mov AL,DS:[100h]
                  0xa2, 0x05, 0x01, 0x00, 0x00, // mov DS:[105h],AL
                  0xa1, 0x01, 0x01, 0x00, 0x00, // unaligned mov EAX,DS:[101h]
                  0xa3, 0x01, 0x02, 0x00, 0x00, // unaligned mov DS:[201h],EAX
                  0x88, 0x64, 0x24, 0x01,       // mov SS:[ESP+1],AH
                  0x8a, 0x7c, 0x24, 0x02,       // mov BH,SS:[ESP+2]
                  0x88, 0x7f, 0x00,             // mov DS:[EDI],BH
                  0x8a, 0x34, 0x3d, 0, 0, 0, 0, // mov DH,DS:[EDI] (no base SIB)
                  0x8a, 0x40, 0x00,             // mov AL,DS:[EAX] (address uses old EAX)
        });
        // The last load uses an offset outside plain RAM and must fall back.
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 8);
    CHECK_EQ(native.eip(), 0x1026u);
    CHECK_EQ(native.r(0), 0x88112233u);
    CHECK_EQ(native.r(3), 0xabcdb201u);
    CHECK_EQ(native.r8(6), 0xb2u);
    CHECK_EQ(native.eflags(), 2u | CF | AF | OF | DF);
    for (u32 addr : {0x10100u, 0x10104u, 0x10200u, 0x10204u, 0x20100u})
        CHECK_EQ(native.mem().read32(addr), interp.mem().read32(addr));
    CHECK_EQ(native.mem().read32(0x10104), 0x55664488u);
    CHECK_EQ(native.mem().read32(0x10200), 0x112233b2u);
    CHECK_EQ(native.mem().read8(0x10204), 0x88u);
    CHECK_EQ(native.mem().read32(0x20100), 0xa1b222d4u);
    native.cpu.step();
    interp.cpu.step();
    check_cpu(native, interp);
}

TEST(cpu_jit_byte_moves_address_register_alias) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->set_r(0, 0x3000);
        h->mem().write32(0x3000, 0xaabbcc04);
        h->mem().write32(0x3004, 0x12345678);
        h->bytes({0x8a, 0x00, // mov AL,[EAX] uses the old EAX
                  0x88, 0x20, // mov [EAX],AH uses the modified EAX
        });
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.r(0), 0x3004u);
    CHECK_EQ(native.mem().read32(0x3000), 0xaabbcc04u);
    CHECK_EQ(native.mem().read32(0x3004), 0x12345630u);
    CHECK_EQ(native.mem().read32(0x3000), interp.mem().read32(0x3000));
    CHECK_EQ(native.mem().read32(0x3004), interp.mem().read32(0x3004));
}

// The prefix retires once, then the normal instruction raises the same fault.
TEST(cpu_jit_move_segment_fault_preserves_unfinished_state) {
    for (u8 op : {0xa0, 0xa1, 0xa2, 0xa3, 0x88, 0x8a}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        const bool absolute = op >= 0xa0;
        const bool wide = absolute && (op & 1);
        for (auto* h : {&native, &interp}) {
            install_gate(*h, 13);
            h->set_r(0, 0x87654321);
            h->set_r(7, 0x3000);
            h->state().seg[unsigned(SegReg::ds)].limit = wide ? 0x3002 : 0x2fff;
            h->mem().write32(0x3000, 0x12345678);
            h->emit(0x42); // inc EDX
            h->emit(op);
            if (absolute) h->emit32(0x3000);
            else h->emit(0x27); // AH, [EDI]
            h->nop();
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(0), 0x87654321u);
        CHECK_EQ(native.mem().read32(0x3000), 0x12345678u);
        CHECK(!native.cpu.try_jit_block(64)); // first visit to faulting MOV
        CHECK(!native.cpu.try_jit_block(64)); // compiled MOV refuses access without retiring
        check_cpu(native, interp);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->cpu.last_exception_vector(), 13);
            CHECK_EQ(h->eip(), 0x1100u);
            CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
            CHECK_EQ(h->r(0), 0x87654321u);
            CHECK_EQ(h->mem().read32(0x3000), 0x12345678u);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_moves_exit_on_page_crossing_and_tlb_permissions) {
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        const bool page_crossing = scenario == 0;
        const bool write_fault = scenario == 1;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        const u32 address = page_crossing ? 0x3ffe : 0x3000;
        for (auto* h : {&native, &interp}) {
            h->state().cr0 |= 0x80010000u;
            h->state().cr3 = 0x8000;
            h->mem().write32(0x8000, 0x9003);
            h->mem().write32(0x9000, 0x0003); // GDT and IDT
            h->mem().write32(0x9004, 0x1003); // code
            h->mem().write32(0x900c, write_fault ? 0x3001 : 0x3003);
            h->mem().write32(0x9010, 0x4003); // stack and adjacent data page
            install_gate(*h, 14);
            h->set_r(0, 0x89abcdef);
            h->set_r(7, address);
            h->mem().write32(address, 0x12345678);
            h->emit(0x42);
            if (page_crossing) {
                h->emit(0xa1); h->emit32(address); // unaligned dword load
            } else {
                h->bytes({0x88, 0x27}); // mov [EDI],AH on a read-only or clean page
            }
            h->nop();
            h->halt();
            CHECK_EQ(h->physical(0x1000), 0x1000u); // fetch TLB hit
            CHECK_EQ(h->physical(address), address); // data read allowed
            CHECK(!(h->mem().read32(0x900c) & 0x40)); // not dirty
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(0), 0x89abcdefu);
        CHECK_EQ(native.mem().read32(address), 0x12345678u);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            if (page_crossing) {
                CHECK_EQ(h->r(0), 0x12345678u);
                CHECK_EQ(h->eip(), 0x1006u);
            } else if (write_fault) {
                CHECK_EQ(h->cpu.last_exception_vector(), 14);
                CHECK_EQ(h->state().cr2, address);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
            } else {
                CHECK_EQ(h->eip(), 0x1003u);
                CHECK_EQ(h->mem().read32(address), 0x123456cdu);
                CHECK(h->mem().read32(0x900c) & 0x40); // promoted by interpreter
            }
            CHECK_EQ(h->mem().read32(address), page_crossing || write_fault ? 0x12345678u : 0x123456cdu);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_byte_moves_mmio_fall_back_once) {
    struct ByteDevice : MemoryDevice {
        u8 value = 0x7d;
        unsigned reads = 0, writes = 0;
        u8 read8(u32) override { ++reads; return value; }
        void write8(u32, u8 v) override { ++writes; value = v; }
    };
    for (u8 op : {0xa0, 0xa2, 0x88, 0x8a}) {
        ByteDevice devices[2];
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        unsigned index = 0;
        for (auto* h : {&native, &interp}) {
            h->set_r(0, 0x87654321);
            h->set_r(7, 0x16000);
            h->bus.map_mmio(0x16000, 1, &devices[index++], "byte move");
            h->emit(0x42);
            h->emit(op);
            if (op >= 0xa0) h->emit32(0x16000);
            else h->emit(0x27); // AH, [EDI]
            h->nop();
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.r(0), 0x87654321u);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(devices[0].reads, 0u);
        CHECK_EQ(devices[0].writes, 0u);
        for (auto* h : {&native, &interp}) h->cpu.step();
        check_cpu(native, interp);
        for (auto& device : devices) {
            const bool store = op == 0xa2 || op == 0x88;
            CHECK_EQ(device.reads, store ? 0u : 1u);
            CHECK_EQ(device.writes, store ? 1u : 0u);
            CHECK_EQ(device.value, op == 0xa2 ? 0x21u : op == 0x88 ? 0x43u : 0x7du);
        }
    }
}

TEST(cpu_jit_moves_exit_before_a20_code_alias) {
    for (u8 op : {0xa2, 0xa3, 0x88}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        const u32 target = op == 0x88 ? 0x1003 : 0x1006;
        for (auto* h : {&native, &interp}) {
            h->cpu.drive_a20m(true);
            h->set_r(0, 0x90904a4a);
            h->set_r(7, target + 0x100000);
            h->emit(0x42); // inc EDX before the store
            h->emit(op);
            if (op == 0x88) h->emit(0x27);
            else h->emit32(target + 0x100000);
            h->bytes({0x42, 0x42, 0x90, 0x90});
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(2), 1u);
        CHECK_EQ(native.mem().read8(target), 0x42u);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->eip(), target);
            CHECK_EQ(h->mem().read8(target), 0x4au);
            h->cpu.step(); // DEC EDX replaced INC
            CHECK_EQ(h->r(2), 0u);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_new_instruction_forms_leave_unsupported_to_interpreter) {
    const std::initializer_list<u8> unsupported[] = {
        {0xc1, 0xc0, 1}, // ROL
        {0xc1, 0xf0, 1}, // /6
        {0xc1, 0x27, 1}, // memory SHL
        {0x66, 0xc1, 0xe0, 1}, // 16-bit SHL
        {0x67, 0xa0, 0x00, 0x30}, // 16-bit moffs
        {0x66, 0xa1, 0x00, 0x30, 0x00, 0x00}, // 16-bit accumulator
        {0x64, 0x88, 0x27}, // FS override
    };
    for (auto bytes : unsupported) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->set_r(0, 0x87654321);
            h->set_r(7, 0x3000);
            h->mem().write32(0x3000, 0x12345678);
            h->bytes({0x90, 0x90});
            h->bytes(bytes);
            h->nop();
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.eip(), 0x1002u);
        CHECK(!native.cpu.try_jit_block(64));
        native.cpu.step();
        interp.cpu.step();
        CHECK_EQ(native.eip(), 0x1002u + bytes.size());
        CHECK_EQ(native.mem().read32(0x3000), interp.mem().read32(0x3000));
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_register_arguments_and_address_wrap) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->set_r(6, 0xfffffff0);
        h->set_r(1, 0x2000);
        h->set_r(0, 0x7fffffff);
        h->set_r(3, 1);
        h->set_r(4, 0x8000);
        h->bytes({
            0x01, 0xd8,             // add eax,ebx: signed overflow
            0x8d, 0x7c, 0x4e, 0x20, // lea edi,[esi+ecx*2+0x20]: wraps to 4010h
            0x89, 0x44, 0x4e, 0x20, // mov [esi+ecx*2+0x20],eax
            0x8b, 0x17,             // mov edx,[edi]
            0x29, 0xda,             // sub edx,ebx
            0x31, 0xd8,             // xor eax,ebx
            0x83, 0xc8, 0x04,       // or eax,4
            0x83, 0xe0, 0xfe,       // and eax,-2
            0x52,                   // push edx
            0x5d,                   // pop ebp
            0x39, 0xd5,             // cmp ebp,edx
            0x74, 0x02,             // jz over two NOPs (distinct branch arguments)
            0x90, 0x90,
        });
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 12);
    CHECK_EQ(native.eip(), native.code - 1);
    CHECK_EQ(native.r(0), 0x80000004u);
    CHECK_EQ(native.r(2), 0x7fffffffu);
    CHECK_EQ(native.r(5), 0x7fffffffu);
    CHECK_EQ(native.r(7), 0x4010u);
    CHECK_EQ(native.mem().read32(0x4010), 0x80000000u);
    CHECK_EQ(native.mem().read32(0x7ffc), 0x7fffffffu);
    CHECK_EQ(native.r(4), 0x8000u);
    CHECK(native.eflags() & ZF);
}

TEST(cpu_jit_memory_alu_retires_before_following_fault) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        install_gate(*h, 13);
        h->state().seg[unsigned(SegReg::ds)].limit = 0x3fff;
        h->set_r(0, 5);
        h->set_r(3, 3);
        h->set_r(6, 0x4000);
        h->set_r(7, 0x3000);
        h->mem().write32(0x3000, 0xfffffffe);
        h->mem().write32(0x4000, 0x12345678);
        h->bytes({
            0x83, 0x07, 0x03, // add dword [edi],3: wraps to 1
            0x03, 0x07,       // add eax,[edi]: 6
            0x85, 0x1f,       // test [edi],ebx
            0x89, 0x06,       // mov [esi],eax: segment fault
            0x42,             // inc edx: must not execute
        });
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 3);
    CHECK_EQ(native.eip(), 0x1007u);
    CHECK_EQ(native.r(0), 6u);
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read32(0x3000), 1u);
        CHECK_EQ(h->mem().read32(0x4000), 0x12345678u);
        h->cpu.step(); // only the faulting MOV is interpreted, no replay
        CHECK_EQ(h->cpu.last_exception_vector(), 13);
        CHECK_EQ(h->eip(), 0x1100u);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1007u);
        CHECK_EQ(h->mem().read32(0x3000), 1u);
        CHECK_EQ(h->mem().read32(0x4000), 0x12345678u);
        CHECK_EQ(h->r(2), 0u);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_recreated_cpu_and_disabled_mode) {
    for (u32 value : {0x12345678u, 0x87654321u}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->emit(0xb8); h->emit32(value); // mov eax,imm32
            h->bytes({0x40, 0xeb, 0xf8});   // inc eax; jmp 1000h
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 3);
        CHECK_EQ(native.r(0), value + 1);
        native.cpu.set_jit_enabled(false);
        const auto retired = native.cpu.jit_stats().instructions;
        CHECK(!native.cpu.try_jit_block(64));
        run_to(native, 12);
        run_to(interp, 12);
        check_cpu(native, interp);
        CHECK_EQ(native.cpu.jit_stats().instructions, retired);
        CHECK_EQ(interp.cpu.jit_stats().blocks, 0u);
        CHECK_EQ(interp.cpu.jit_stats().instructions, 0u);
        CHECK_EQ(interp.cpu.jit_stats().x87, 0u);
        native.cpu.set_jit_enabled(true);
        check_native_steps(native, interp, 3);
    }
}

TEST(cpu_jit_bounded_emitter_rejects_overflow) {
    jit::CodeBuffer code;
    while (code.size < code.bytes.size()) code.word(0);
    CHECK(code.valid);
    code.byte(0);
    CHECK(!code.valid);
    CHECK_EQ(code.size, code.bytes.size());

    jit::Emitter emitter;
    emitter.patch(0, false); // no emitted branch to patch
    CHECK(!emitter.valid);
}

TEST(cpu_jit_code_publication_and_reuse) {
    using Native = unsigned (*)(void*, void*) noexcept;
    jit::ExecutableArena arena;
    CHECK(arena.available());
    if (!arena.available()) return;
    auto publish = [&](u32 value) {
        jit::Emitter code;
        code.prologue();
        code.imm(jit::Reg::result, value);
        code.epilogue();
        CHECK(code.valid);
        CHECK(!arena.needs_recycle(code.size, code.unwind_info()));
        return arena.publish({code.bytes.data(), code.size}, code.unwind_info());
    };
    auto* first = publish(0x12345678);
    auto* second = publish(0x87654321); // shares the first code page
    CHECK(first && second && first != second);
    if (!first || !second) return;
    CHECK_EQ(reinterpret_cast<Native>(first)(nullptr, nullptr), 0x12345678u);
    CHECK_EQ(reinterpret_cast<Native>(second)(nullptr, nullptr), 0x87654321u);
    CHECK(!arena.publish({}, {}));
    CHECK(arena.needs_recycle(jit::ExecutableArena::capacity + 1, {}));
#ifdef _WIN32
    MEMORY_BASIC_INFORMATION protection{};
    CHECK(VirtualQuery(first, &protection, sizeof(protection)) == sizeof(protection));
    CHECK_EQ(protection.Protect, DWORD(PAGE_EXECUTE_READ));
    ULONG_PTR image_base = 0;
    const auto first_pc = reinterpret_cast<ULONG_PTR>(first);
    const auto second_pc = reinterpret_cast<ULONG_PTR>(second);
    CHECK(RtlLookupFunctionEntry(second_pc, &image_base, nullptr));
#endif
    const bool reused = arena.rewind(); // drop all references before reuse
    CHECK(reused);
    if (!reused) return;
#ifdef _WIN32
    CHECK(!RtlLookupFunctionEntry(second_pc, &image_base, nullptr));
#endif
    auto* recycled = publish(0xfedcba98);
    CHECK(recycled == first);
    if (recycled) CHECK_EQ(reinterpret_cast<Native>(recycled)(nullptr, nullptr), 0xfedcba98u);
    arena.release();
    CHECK(!arena.available());
    CHECK(!arena.rewind());
#ifdef _WIN32
    CHECK(!RtlLookupFunctionEntry(first_pc, &image_base, nullptr));
#endif
}

#ifdef _WIN32
TEST(cpu_jit_windows_unwinds_generated_frame) {
    jit::ExecutableArena arena;
    jit::Emitter code;
    code.prologue();
    const unsigned body = code.size;
    code.imm(jit::Reg::result, 42);
    code.epilogue();
    auto* function = arena.publish({code.bytes.data(), code.size}, code.unwind_info());
    CHECK(function);
    if (!function) return;
    const auto pc = reinterpret_cast<ULONG_PTR>(function + body);
    ULONG_PTR image_base = 0;
    auto* entry = RtlLookupFunctionEntry(pc, &image_base, nullptr);
    CHECK(entry);
    if (!entry) return;
    CONTEXT context{};
    context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
    // Synthetic stack containing the values saved by the actual generated
    // prologue. The Windows unwinder must recover the caller's stack,
    // return address and nonvolatile registers using the registered entry.
    alignas(16) std::array<u64, 8> stack{};
    const auto caller_pc = reinterpret_cast<ULONG_PTR>(&cpu_jit_windows_unwinds_generated_frame);
    constexpr u64 saved_first = 0x8877665544332211ull;
    constexpr u64 saved_second = 0x1122334455667788ull;
    const auto sp = reinterpret_cast<ULONG_PTR>(stack.data());
#if defined(OLDBOX_JIT_A64)
    stack[0] = sp + 32; // old FP
    stack[1] = caller_pc; // LR
    stack[2] = saved_first;
    stack[3] = saved_second;
    context.Sp = sp;
    context.Fp = sp;
    context.Pc = pc;
#else
    stack[5] = saved_second;
    stack[6] = saved_first;
    stack[7] = caller_pc;
    context.Rsp = sp;
    context.Rip = pc;
#endif
    PVOID handler_data = nullptr;
    ULONG_PTR establisher = 0;
    RtlVirtualUnwind(UNW_FLAG_NHANDLER, image_base, pc, entry, &context,
                     &handler_data, &establisher, nullptr);
#if defined(OLDBOX_JIT_A64)
    CHECK_EQ(context.Sp, sp + 32);
    CHECK_EQ(context.Pc, caller_pc);
    CHECK_EQ(context.Fp, sp + 32);
    CHECK_EQ(context.X19, saved_first);
    CHECK_EQ(context.X20, saved_second);
#else
    CHECK_EQ(context.Rsp, sp + 64);
    CHECK_EQ(context.Rip, caller_pc);
    CHECK_EQ(context.R12, saved_first);
    CHECK_EQ(context.R13, saved_second);
#endif
}
#endif

TEST(cpu_jit_x87_preserves_host_precision) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    const auto epsilon = std::numeric_limits<long double>::epsilon();
    for (auto* h : {&native, &interp}) {
        auto& s = h->state();
        s.fpu[0] = {1.0L, false};
        s.fpu[1] = {epsilon, false};
        s.fpu_tag = 0xfff0;
        h->bytes({0xd8, 0xc1, 0x90}); // fadd st0,st1; nop
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 2);
    CHECK(native.state().fpu[0].value == 1.0L + epsilon);
    CHECK(native.state().fpu[0].value > 1.0L);
    CHECK_EQ(native.cpu.jit_stats().x87, 1u);
    CHECK_EQ(interp.cpu.jit_stats().x87, 0u);
}

TEST(cpu_jit_cache_four_way_conflicts_and_eviction) {
    // All five linear addresses hash to the same 16K cache set.
    constexpr std::array<u32, 5> ips{0x1000, 0x5004, 0x9008, 0xd00c, 0x11010};
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        for (unsigned i = 0; i < ips.size(); ++i) {
            h->code = ips[i];
            h->bytes({u8(0x40 + i), 0x40, 0xeb, 0xfc}); // inc reg; inc eax; jmp here
        }
    }
    auto enter = [&](unsigned i) {
        native.state().eip = interp.state().eip = ips[i];
    };
    auto cold_visit = [&] {
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        check_native_steps(native, interp, 3);
    };
    for (unsigned i = 0; i < 4; ++i) {
        enter(i);
        cold_visit();
    }
    for (unsigned i = 0; i < 4; ++i) {
        enter(i);
        check_native_steps(native, interp, 3);
    }

    // Mutation of a secondary byte invalidates only the matching way.
    enter(2);
    native.mem().write8(ips[2] + 1, 0x48); // dec eax
    interp.mem().write8(ips[2] + 1, 0x48);
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    check_native_steps(native, interp, 3);

    // The fifth key evicts one way. The other three still dispatch natively.
    enter(4);
    cold_visit();
    for (unsigned i = 1; i < 4; ++i) {
        enter(i);
        check_native_steps(native, interp, 3);
    }
    enter(0);
    cold_visit();
}

TEST(cpu_jit_cache_negative_way_and_byte_revalidation) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    constexpr u32 positive = 0x1000, negative = 0x5004;
    for (auto* h : {&native, &interp}) {
        h->code = positive;
        h->bytes({0x40, 0xeb, 0xfd}); // inc eax; jmp here
        h->code = negative;
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64)); // first visit to positive entry
    check_native_steps(native, interp, 2);
    native.state().eip = negative;
    CHECK(!native.cpu.try_jit_block(64)); // first visit to negative entry
    CHECK(!native.cpu.try_jit_block(64)); // cached negative result
    native.state().eip = positive;
    check_native_steps(native, interp, 2);

    for (auto* h : {&native, &interp}) {
        h->state().eip = negative;
        h->code = negative;
        h->bytes({0x41, 0xeb, 0xfd}); // the negative entry now has a compilable block
    }
    const u64 deadline = native.state().cycles + 64;
    for (unsigned i = 0; i < 127; ++i)
        CHECK(!native.cpu.try_jit_block(deadline));
    CHECK(!native.cpu.try_jit_block(deadline)); // live-byte mismatch
    check_native_steps(native, interp, 2);
    native.state().eip = interp.state().eip = positive;
    check_native_steps(native, interp, 2);
}

TEST(cpu_jit_cache_exact_linear_and_eip_tags) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        for (u32 linear : {0u, 0x1000u, 0x5004u}) {
            h->code = linear;
            h->bytes({0x40, 0xeb, 0xfd}); // identical bytes, branch target uses EIP
        }
    }
    auto enter = [&](u32 linear, u32 ip) {
        for (auto* h : {&native, &interp}) {
            h->state().seg[unsigned(SegReg::cs)].base = linear - ip;
            h->state().eip = ip;
        }
    };
    auto cold_visit = [&] {
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        check_native_steps(native, interp, 2);
    };
    enter(0, 0); // a legitimate all-zero tag
    cold_visit();
    check_native_steps(native, interp, 2);
    enter(0x1000, 0x1000);
    cold_visit();
    enter(0x5004, 0x1000); // same EIP and hash, different linear
    cold_visit();
    enter(0x1000, 0x200); // same linear, different EIP
    cold_visit();
    enter(0x1000, 0x1000);
    check_native_steps(native, interp, 2);
    enter(0x5004, 0x1000);
    check_native_steps(native, interp, 2);
    enter(0x1000, 0x200);
    check_native_steps(native, interp, 2);
}

TEST(cpu_jit_cache_arena_recycle_invalidates_all_other_ways) {
    // The first four blocks share one set. The fifth is in another set.
    constexpr std::array<u32, 5> ips{0x1000, 0x5004, 0x9008, 0xd00c, 0x1230};
    CpuHarness h;
    for (u32 ip : ips) {
        h.set_eip(ip);
        for (unsigned i = 0; i < 16; ++i) h.emit(0x40); // 16 x inc eax
        CHECK(!h.cpu.try_jit_block(h.state().cycles + 64));
        CHECK(h.cpu.try_jit_block(h.state().cycles + 64));
    }
    constexpr u32 hot = ips[2];
    // Both backends use at least 28 bytes per INC/DEC (including its flags
    // helper call). 80,000 translations of 16 operations exceed 32 MiB.
    for (unsigned i = 0; i < 80000; ++i) {
        h.state().eip = hot;
        h.mem().write8(hot + 1, i % 2 ? 0x40 : 0x48);
        const u32 eax = h.r(0);
        CHECK(!h.cpu.try_jit_block(h.state().cycles + 64)); // changed bytes
        CHECK(h.cpu.try_jit_block(h.state().cycles + 64));
        CHECK_EQ(h.r(0), eax + (i % 2 ? 16u : 14u));
        CHECK_EQ(h.eip(), hot + 16);
    }
    h.state().eip = hot;
    CHECK(h.cpu.try_jit_block(h.state().cycles + 64)); // selected way survived recycle
    for (u32 ip : ips) {
        if (ip == hot) continue;
        h.state().eip = ip;
        CHECK(!h.cpu.try_jit_block(h.state().cycles + 64)); // invalidated, even though bytes match
        const u32 eax = h.r(0);
        CHECK(h.cpu.try_jit_block(h.state().cycles + 64));
        CHECK_EQ(h.r(0), eax + 16);
        CHECK_EQ(h.eip(), ip + 16);
    }
}

TEST(cpu_jit_x87_materializes_tags_on_partial_exit) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->set_r(6, 0x3000);
        h->state().seg[unsigned(SegReg::ds)].limit = 0x2fff;
        install_gate(*h, 13);
        h->bytes({
            0xd9, 0xe8, // fld1
            0xd9, 0x1e, // fstp dword [esi] (out of segment)
            0x40,      // inc eax
        });
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64)); // first visit
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.eip(), 0x1002u);
    CHECK_EQ(native.state().fpu_top, 7);
    CHECK_EQ(native.state().fpu_tag, 0x3fffu);
    CHECK_EQ(native.cpu.jit_stats().x87, 1u);
    for (auto* h : {&native, &interp}) {
        h->cpu.step(); // interpreter delivers #GP without popping ST0
        CHECK_EQ(h->cpu.last_exception_vector(), 13);
        CHECK_EQ(h->eip(), 0x1100u);
        CHECK_EQ(h->state().fpu_tag, 0x3fffu);
        CHECK_EQ(h->mem().read32(0x3000), 0u);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_x87_rejected_first_operation_preserves_tags) {
    for (bool integer_prefix : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            auto& s = h->state();
            s.fpu[0] = {std::bit_cast<double>(0x7ff8000000001234ull), false};
            s.fpu[1] = {std::bit_cast<double>(0x7ff8000000005678ull), false};
            s.fpu_tag = 0xfffau; // physical R0 and R1 both have special tags
            s.fpu_last_ip = 0x2345;
            s.fpu_last_cs = 0x08;
            s.fpu_last_op = 0x1e8;
            if (integer_prefix) h->emit(0x40); // inc eax
            h->bytes({0xd8, 0xc1, 0x90}); // fadd st0,st1 (dual NaN); nop
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(64)); // first visit
        if (integer_prefix) check_native_steps(native, interp, 1);
        else {
            CHECK(!native.cpu.try_jit_block(64));
            CHECK_EQ(native.cpu.jit_stats().instructions, 0u);
            check_cpu(native, interp);
        }
        CHECK_EQ(native.state().fpu_tag, 0xfffau);
        CHECK_EQ(native.state().fpu_last_ip, 0x2345u);
        CHECK_EQ(native.cpu.jit_stats().x87, 0u);
        for (auto* h : {&native, &interp}) h->cpu.step();
        check_cpu(native, interp);
        CHECK_EQ(native.state().fpu_tag, 0xfff0u);
    }
}

TEST(cpu_jit_x87_normalizes_tags_for_fnop_and_store) {
    for (bool store : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            auto& s = h->state();
            s.fpu_top = 2;
            s.fpu[2] = {-2.5L, false};
            s.fpu_tag = 0xffefu; // R2 has a noncanonical nonempty tag
            h->set_r(6, 0x3400);
            h->emit(0x40); // inc eax
            if (store) h->bytes({0xd9, 0x16}); // fst dword [esi]
            else h->bytes({0xd9, 0xd0});       // fnop
            h->bytes({0xd9, 0x35}); h->emit32(0x3500); // fnstenv, interpreter
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.cpu.jit_stats().x87, 1u);
        CHECK_EQ(native.state().fpu_tag, 0xffcfu);
        CHECK_EQ(native.eip(), 0x1003u);
        CHECK_EQ(native.mem().read32(0x3400), store ? std::bit_cast<u32>(-2.5f) : 0u);
        for (auto* h : {&native, &interp}) h->cpu.step(); // FNSTENV
        CHECK_EQ(native.mem().read16(0x3508), 0xffcfu);
        CHECK_EQ(native.mem().read16(0x3504), 2u << 11);
        CHECK_EQ(native.mem().read32(0x350c), 0x1001u);
        for (u32 offset = 0; offset < 28; ++offset)
            CHECK_EQ(native.mem().read8(0x3500 + offset), interp.mem().read8(0x3500 + offset));
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_x87_stack_aliases_wrap_and_exceptions_match_interpreter) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        auto& s = h->state();
        s.fpu[0].value = -2.0L;
        s.fpu[1].value = 3.0L;
        s.fpu[2].value = 4.0L;
        s.fpu[7].value = 7.0L;
        s.fpu_control &= ~0x5u; // unmask invalid and divide by zero
        h->set_r(6, 0x3400);
        h->bytes({
            0xd9, 0xc7,       // fld st7: source aliases new TOP, wraps 0 -> 7
            0xd9, 0xca,       // fxch st2: marks both physical R7 and R1 nonempty
            0xdd, 0xd8,       // fstp st0: sets then pops R7, wraps 7 -> 0
            0xde, 0xc0,       // faddp st0,st0: sets then pops previously empty R0
            0xd9, 0x1e,       // fstp dword [esi]: pop R1
            0xd9, 0x5e, 0x04, // fstp dword [esi+4]: invalid, pop empty R2
            0xd9, 0xe8,       // fld1: push R2
            0xd8, 0x76, 0x08, // fdiv dword [esi+8]: divide by zero
        });
        h->bytes({0xd9, 0x35}); h->emit32(0x3500); // fnstenv
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 8);
    CHECK_EQ(native.cpu.jit_stats().x87, 8u);
    CHECK_EQ(native.state().fpu_top, 2);
    CHECK_EQ(native.state().fpu_tag, 0xffcfu);
    CHECK_EQ(native.state().fpu[0].value, -4.0L);
    CHECK_EQ(native.state().fpu[1].value, 7.0L);
    CHECK_EQ(native.state().fpu[7].value, 3.0L);
    CHECK_EQ(native.mem().read32(0x3400), std::bit_cast<u32>(7.0f));
    CHECK_EQ(native.mem().read32(0x3404), std::bit_cast<u32>(4.0f));
    CHECK_EQ(native.state().fpu_status & 0x85u, 0x85u);
    CHECK(native.state().fpu_invalid);
    CHECK(native.cpu.ferr());
    for (auto* h : {&native, &interp}) h->cpu.step();
    CHECK_EQ(native.mem().read16(0x3508), 0xffcfu);
    CHECK_EQ(native.mem().read16(0x3504), (2u << 11) | 0x85u);
    for (u32 offset = 0; offset < 28; ++offset)
        CHECK_EQ(native.mem().read8(0x3500 + offset), interp.mem().read8(0x3500 + offset));
    check_cpu(native, interp);
}

TEST(cpu_jit_stack_push_pop_matches_interpreter) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[unsigned(SegReg::ss)].base = 0x2000;
        h->set_r(4, 0x6100);
        h->set_r(1, 32);
        h->mem().write32(0x8100, 0x76543210);
        h->mem().write32(0x8104, 0x89abcdef);
        h->bytes({
            0x54,                         // push esp (old ESP)
            0x58,                         // pop eax
            0x68, 0x78, 0x56, 0x34, 0x12, // push imm32
            0x6a, 0x80,                   // push signed imm8
            0x5a,                         // pop edx
            0x5b,                         // pop ebx
            0xff, 0x74, 0x24, 0x04,       // push [esp+4] (old ESP, SS base)
            0x5e,                         // pop esi
            0xff, 0x74, 0x24, 0xfe,       // push [esp-2] (overlaps destination)
            0x5f,                         // pop edi
            0xff, 0xf4,                   // push esp (FF /6 register form)
            0x5c,                         // pop esp overrides increment
            0x49,                         // dec ecx
            0x75, 0xe5,                   // jnz 1000h
        });
        h->halt();
        run_to(*h, 12 * 28);
        CHECK_EQ(h->eip(), 0x1000u);
    }
    check_cpu(native, interp);
    check_native_steps(native, interp, 14);
    CHECK_EQ(native.r(0), 0x6100u);
    CHECK_EQ(native.r(2), 0xffffff80u);
    CHECK_EQ(native.r(3), 0x12345678u);
    CHECK_EQ(native.r(4), 0x6100u);
    CHECK_EQ(native.r(6), 0x89abcdefu);
    CHECK_EQ(native.r(7), 0x321089abu);
    CHECK_EQ(native.mem().read32(0x80f8), 0xffffff80u);
    CHECK_EQ(native.mem().read32(0x80fc), 0x6100u);
    CHECK_EQ(native.mem().read32(0x80fc), interp.mem().read32(0x80fc));
}

TEST(cpu_jit_stack_call_and_returns_end_blocks) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->set_r(1, 32);
        h->set_r(4, 0x6000);
        h->bytes({
            0x6a, 0x07,                   // push 7
            0xe8, 0xf9, 0x00, 0x00, 0x00, // call 1100h (return 1007h)
            0x43,                         // inc ebx
            0xe8, 0xf3, 0x01, 0x00, 0x00, // call 1200h (return 100dh)
            0x49,                         // dec ecx
            0x75, 0xf0,                   // jnz 1000h
        });
        h->halt();
        h->code = 0x1100;
        h->bytes({0x8b, 0x44, 0x24, 0x04, // mov eax,[esp+4]
                  0xc2, 0x04, 0x00});    // ret 4
        h->code = 0x1200;
        h->bytes({0x54, 0x5e, 0xc3});    // push esp; pop esi; ret
        run_to(*h, 12 * 22);
        CHECK_EQ(h->eip(), 0x1000u);
    }
    check_cpu(native, interp);
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.eip(), 0x1100u);
    CHECK_EQ(native.mem().read32(0x5ff8), 0x1007u);
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.eip(), 0x1007u);
    CHECK_EQ(native.r(0), 7u);
    CHECK_EQ(native.r(4), 0x6000u);
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.eip(), 0x1200u);
    CHECK_EQ(native.mem().read32(0x5ffc), 0x100du);
    check_native_steps(native, interp, 3);
    CHECK_EQ(native.eip(), 0x100du);
    CHECK_EQ(native.r(4), 0x6000u);
    CHECK_EQ(native.r(6), 0x5ffcu);
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.eip(), 0x1000u);

    // A control trace must still observe the ordinary interpreter's CALL.
    std::vector<std::string> trace;
    native.cpu.set_control_trace([&](std::string line) { trace.push_back(line); });
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    native.cpu.step();
    native.cpu.step();
    CHECK_EQ(trace.size(), 1u);
    if (!trace.empty()) CHECK(trace.front().starts_with("CALL "));
}

TEST(cpu_jit_stack_write_exits_on_16bit_stack_and_page_crossing) {
    for (bool narrow_stack : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->set_r(4, 0x6000);
            h->bytes({0x40, 0x54, 0x5a, 0xeb, 0xfb}); // inc eax; push esp; pop edx; jmp
            run_to(*h, 96);
            CHECK_EQ(h->eip(), 0x1000u);
            if (narrow_stack) {
                auto& ss = h->state().seg[unsigned(SegReg::ss)];
                ss.flags &= ~0x40u;
                ss.limit = 0xffff;
                h->set_r(4, 0x39006000);
            } else {
                h->set_r(4, 0x5002);
            }
        }
        check_cpu(native, interp);
        const auto sp = native.r(4);
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(4), sp);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->r(4), sp - 4);
            CHECK_EQ(h->mem().read32(narrow_stack ? 0x5ffc : 0x4ffe), sp);
            h->cpu.step();
            CHECK_EQ(h->r(2), sp);
            CHECK_EQ(h->r(4), sp);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_stack_pop_exits_before_page_or_segment_fault) {
    for (bool paging : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            if (paging) {
                h->state().cr0 |= 0x80010000u;
                h->state().cr3 = 0x8000;
                h->mem().write32(0x8000, 0x9003); // page directory
                h->mem().write32(0x9000, 0x0003); // GDT and IDT
                h->mem().write32(0x9004, 0x1003); // code
                h->mem().write32(0x9010, 0x4003); // stack, next page not present
            }
            install_gate(*h, paging ? 14 : 12);
            h->set_r(4, 0x4004);
            h->mem().write32(0x4004, 0x89abcdef);
            h->bytes({0x40, 0x5b, 0x53, 0xeb, 0xfb}); // inc eax; pop ebx; push ebx; jmp
            run_to(*h, 96);
            CHECK_EQ(h->eip(), 0x1000u);
            if (!paging) h->state().seg[unsigned(SegReg::ss)].limit = 0x5000;
            h->set_r(4, 0x5000);
        }
        check_cpu(native, interp);
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(4), 0x5000u);
        CHECK_EQ(native.r(3), 0x89abcdefu);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->cpu.last_exception_vector(), paging ? 14 : 12);
            CHECK_EQ(h->eip(), 0x1100u);
            CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
            CHECK_EQ(h->r(3), 0x89abcdefu);
            if (paging) CHECK_EQ(h->state().cr2, 0x5000u);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_stack_write_exits_before_a20_code_alias) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.drive_a20m(false);
        h->set_r(4, 0x6000);
        h->set_r(3, 0x90909048);
        h->bytes({0x40, 0x53, 0x5b, 0x40, 0xeb, 0xfa}); // inc; push; pop; inc; jmp
        run_to(*h, 120);
        CHECK_EQ(h->eip(), 0x1000u);
        h->cpu.drive_a20m(true);
        h->set_r(4, 0x101007); // new ESP aliases the instruction after POP
    }
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.r(4), 0x101007u);
    CHECK_EQ(native.eip(), 0x1001u);
    CHECK_EQ(native.mem().read8(0x1003), 0x40u);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->r(4), 0x101003u);
        CHECK_EQ(h->mem().read8(0x1003), 0x48u);
        h->cpu.step(); // pop ebx
        h->cpu.step(); // interpreter sees the modified DEC
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_stack_push_rm_checks_source_and_stack_tlb) {
    for (bool source_fault : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().cr0 |= 0x80010000u;
            h->state().cr3 = 0x8000;
            h->mem().write32(0x8000, 0x9003);
            h->mem().write32(0x9000, 0x0003); // GDT and IDT
            h->mem().write32(0x9004, 0x1003); // code
            h->mem().write32(0x900c, 0x3003); // source
            h->mem().write32(0x9010, 0x4003); // stack
            install_gate(*h, 14);
            h->set_r(7, 0x3000);
            h->mem().write32(0x3000, 0x87654321);
            h->bytes({0x40, 0xff, 0x37, 0x5b, 0xeb, 0xfa}); // inc eax; push [edi]; pop ebx; jmp
            run_to(*h, 96);
            CHECK_EQ(h->eip(), 0x1000u);
            h->mem().write32(0x4ffc, 0x12345678);
            if (source_fault) {
                h->mem().write32(0x900c, 0);
                h->cpu.invalidate_tlb_page(0x3000);
            } else {
                // The native store must leave dirty promotion to the normal walk.
                h->mem().write32(0x9010, 0x4003);
                h->cpu.invalidate_tlb_page(0x4000);
                CHECK_EQ(h->physical(0x4ffc), 0x4ffcu); // read-only TLB fill
                CHECK(!(h->mem().read32(0x9010) & 0x40));
            }
        }
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(4), 0x5000u);
        CHECK_EQ(native.mem().read32(0x4ffc), 0x12345678u);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            if (source_fault) {
                CHECK_EQ(h->cpu.last_exception_vector(), 14);
                CHECK_EQ(h->state().cr2, 0x3000u);
                CHECK_EQ(h->eip(), 0x1100u);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
            } else {
                CHECK_EQ(h->eip(), 0x1003u);
                CHECK_EQ(h->r(4), 0x4ffcu);
                CHECK_EQ(h->mem().read32(0x4ffc), 0x87654321u);
                CHECK(h->mem().read32(0x9010) & 0x40);
            }
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_stack_mmio_reads_and_writes_fall_back_once) {
    struct StackDevice : MemoryDevice {
        u32 value = 0x12345678;
        unsigned reads = 0, writes = 0;
        u8 read8(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
        u32 read32(u32) override { ++reads; return value; }
        void write32(u32, u32 v) override { ++writes; value = v; }
    };
    for (bool mmio_source : {true, false}) {
        StackDevice devices[2];
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        unsigned index = 0;
        for (auto* h : {&native, &interp}) {
            h->set_r(4, 0x26004);
            h->set_r(7, 0x16000);
            h->mem().write32(0x16000, 0xcafebeef);
            h->bytes({0x40, 0xff, 0x37, 0x5b, 0xeb, 0xfa}); // inc eax; push [edi]; pop ebx; jmp
            run_to(*h, 96);
            CHECK_EQ(h->eip(), 0x1000u);
            h->bus.map_mmio(mmio_source ? 0x16000 : 0x26000, 4, &devices[index++], "stack test");
        }
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(4), 0x26004u);
        CHECK_EQ(devices[0].reads, 0u);
        CHECK_EQ(devices[0].writes, 0u);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->r(4), 0x26000u);
            if (!mmio_source) CHECK(!h->cpu.try_jit_block(h->state().cycles + 64));
            h->cpu.step();
            CHECK_EQ(h->r(3), mmio_source ? 0x12345678u : 0xcafebeefu);
            CHECK_EQ(h->r(4), 0x26004u);
        }
        check_cpu(native, interp);
        for (auto& device : devices) {
            CHECK_EQ(device.reads, 1u);
            CHECK_EQ(device.writes, mmio_source ? 0u : 1u);
        }
    }
}
#else
TEST(cpu_jit_unsupported_host_uses_interpreter) {
    CpuHarness h;
    h.bytes({0x40, 0x40, 0x90});
    CHECK(!h.cpu.try_jit_block(64));
    h.cpu.step();
    CHECK(!h.cpu.try_jit_block(64));
    CHECK_EQ(h.r(0), 1u);
    CHECK_EQ(h.cpu.jit_stats().instructions, 0u);
}
#endif

#if defined(OLDBOX_NATIVE_JIT)
TEST(cpu_jit_x87_exact_i64_mixed_execution) {
    constexpr u64 value = 0x6b926b926b926b92ull;
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->bus.write64(0x3000, value);
        h->bytes({0xdf, 0x2d}); h->emit32(0x3000); // interpreted FILD
        h->bytes({0xd9, 0xc0, 0xd9, 0xe0, 0xd9, 0xc9, 0xd9, 0xe1, 0xdd, 0xd1});
        // FLD ST0; FCHS; FXCH ST1; FABS; FST ST1
        h->bytes({0xdf, 0x3d}); h->emit32(0x3010); // interpreted FISTP
        h->bytes({0xd8, 0xe0, 0x90}); // native FSUB ST0,ST0; NOP
        h->bytes({0xdf, 0x3d}); h->emit32(0x3020); // FISTP arithmetic result
        h->cpu.step();
    }
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 128));
    check_native_steps(native, interp, 5);
    CHECK_EQ(native.cpu.jit_stats().x87, 5u);
    for (auto* h : {&native, &interp}) h->cpu.step();
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    check_native_steps(native, interp, 2);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->bus.read64(0x3010), value);
        CHECK_EQ(h->bus.read64(0x3020), 0u);
        CHECK_EQ(h->state().fpu_tag, 0xffffu);
    }
    check_cpu(native, interp);
}
#endif
