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
    CHECK(std::equal(std::begin(a.mmx), std::end(a.mmx), std::begin(b.mmx)));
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

TEST(cpu_jit_slice_warmed_blocks_match_one_block_and_interpreter) {
    CpuHarness slice, single, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&slice, &single, &interp}) {
        h->cpu.set_tsc_mhz(233);
        h->set_eip(0x1800);
        h->bytes({0x0f, 0x30, 0x0f, 0x30}); // WRMSR twice
        h->set_r(1, 0x187);
        h->set_r(0, 0x004200d0u);
        h->cpu.step();
        h->set_r(1, 0x186);
        h->set_r(0, 0x004200c0u);
        h->cpu.step();
        h->set_eip(0x1000);
        h->bytes({0x40, 0xeb, 0x0d}); // inc eax; jmp 1010h
        h->code = 0x1010;
        h->bytes({0x41, 0xeb, 0xed}); // inc ecx; jmp 1000h
        // The first loop installs the two tags, the second compiles them.
        run_to(*h, h->state().cycles + 16);
    }
    for (auto* h : {&slice, &single}) CHECK_EQ(h->cpu.jit_stats().blocks, 2u);
    for (unsigned i = 0; i < 6; ++i) {
        const u64 cycles = slice.state().cycles, instructions = slice.state().instructions;
        const u64 before = slice.cpu.jit_stats().blocks;
        const u64 deadline = cycles + (i % 2 ? 256 : 32);
        const u64 limit = i % 2 ? instructions + 16 : 0;
        CHECK(slice.cpu.try_jit_slice(deadline, limit));
        CHECK_EQ(slice.state().cycles, cycles + 32);
        CHECK_EQ(slice.state().instructions, instructions + 16);
        CHECK_EQ(slice.cpu.jit_stats().blocks, before + 8);
        run_to(single, deadline, limit);
        run_to(interp, deadline, limit);
        check_cpu(slice, single);
        check_cpu(slice, interp);
        CHECK_EQ(slice.cpu.current_instruction_ip(), single.cpu.current_instruction_ip());
        CHECK_EQ(slice.cpu.current_instruction_cs(), single.cpu.current_instruction_cs());
        CHECK_EQ(slice.cpu.perf_counter(0), interp.cpu.perf_counter(0));
        CHECK_EQ(slice.cpu.perf_counter(1), interp.cpu.perf_counter(1));
    }
    const u64 cycles = slice.state().cycles, before = slice.cpu.jit_stats().blocks;
    CHECK(slice.cpu.try_jit_slice(cycles + 512));
    CHECK_EQ(slice.cpu.jit_stats().blocks, before + 16);
    CHECK_EQ(slice.state().cycles, cycles + 64);
    run_to(single, cycles + 64);
    run_to(interp, cycles + 64);
    check_cpu(slice, single);
    check_cpu(slice, interp);
    // The public single-block entry still stops after exactly one block.
    const u64 instructions = slice.state().instructions;
    CHECK(slice.cpu.try_jit_block(slice.state().cycles + 128));
    CHECK_EQ(slice.state().instructions, instructions + 2);
}

TEST(cpu_jit_slice_rejection_after_success_preserves_cold_visit_and_budget) {
    CpuHarness h;
    h.bytes({0x40, 0xeb, 0x0d}); // inc eax; jmp 1010h
    h.code = 0x1010;
    h.bytes({0x41, 0xeb, 0xed}); // inc ecx; jmp 1000h
    // Warm only the first block.  The cold second block must be attempted
    // exactly once before handing control to the interpreter.
    CHECK(!h.cpu.try_jit_block(64));
    CHECK(h.cpu.try_jit_block(64));
    h.state().eip = 0x1000;
    CHECK(!h.cpu.try_jit_slice(64));
    CHECK_EQ(h.eip(), 0x1010u);
    CHECK_EQ(h.state().instructions, 4u);
    CHECK_EQ(h.cpu.jit_stats().blocks, 2u);
    h.cpu.step();
    CHECK_EQ(h.eip(), 0x1011u);
    CHECK_EQ(h.r(1), 1u);
    h.state().eip = 0x1010;
    CHECK(h.cpu.try_jit_block(64)); // the cold visit installed the tag
    CHECK_EQ(h.eip(), 0x1000u);

    const u64 cycles = h.state().cycles, instructions = h.state().instructions;
    // A successful block followed by a block that doesn't fit still returns
    // false, so Machine must interpret the pending instruction.
    CHECK(!h.cpu.try_jit_slice(cycles + 5));
    CHECK_EQ(h.state().cycles, cycles + 4);
    CHECK_EQ(h.state().instructions, instructions + 2);
    CHECK_EQ(h.eip(), 0x1010u);
    h.cpu.step();
    CHECK_EQ(h.eip(), 0x1011u);

    h.state().eip = 0x1000;
    const u64 limit = h.state().instructions + 3;
    CHECK(!h.cpu.try_jit_slice(h.state().cycles + 128, limit));
    CHECK_EQ(h.state().instructions, limit - 1);
    CHECK_EQ(h.eip(), 0x1010u);
    h.cpu.step();
    CHECK_EQ(h.state().instructions, limit);
    CHECK(!h.cpu.try_jit_slice(h.state().cycles + 128, limit));
}

TEST(cpu_jit_slice_revalidates_next_block_after_physical_alias_store) {
    CpuHarness slice, single, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&slice, &single, &interp}) {
        h->set_r(7, 0x3500);
        h->set_r(3, 0xeceb4148u);
        h->bytes({0x89, 0x1f, 0xeb, 0x0c}); // mov [edi],ebx; jmp 1010h
        h->code = 0x1010;
        h->bytes({0x40, 0x41, 0xeb, 0xec}); // inc eax; inc ecx; jmp 1000h
        run_to(*h, 20);
        h->cpu.drive_a20m(true);
        h->set_r(7, 0x101010); // masked alias of the *next* block
    }
    const u32 eax = slice.r(0);
    const u64 deadline = slice.state().cycles + 64;
    CHECK(!slice.cpu.try_jit_slice(deadline));
    CHECK(single.cpu.try_jit_block(deadline));
    CHECK(!single.cpu.try_jit_block(deadline));
    interp.cpu.step();
    interp.cpu.step();
    CHECK_EQ(slice.eip(), 0x1010u);
    CHECK_EQ(slice.mem().read8(0x1010), 0x48u);
    CHECK_EQ(slice.r(0), eax);
    check_cpu(slice, single);
    check_cpu(slice, interp);
    for (auto* h : {&slice, &single, &interp}) h->cpu.step();
    CHECK_EQ(slice.r(0), eax - 1);
    check_cpu(slice, single);
    check_cpu(slice, interp);
}

TEST(cpu_jit_slice_checks_next_page_mapping_and_cs_bound) {
    CpuHarness slice, single, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&slice, &single, &interp}) {
        h->state().cr0 |= 0x80000000u;
        h->state().cr3 = 0x8000;
        h->mem().write32(0x8000, 0x9003);
        h->mem().write32(0x9004, 0x1003);
        h->mem().write32(0x9008, 0x2003);
        h->bytes({0x40, 0xe9}); h->emit32(0xffa); // inc eax; jmp 2000h
        h->code = 0x2000;
        h->bytes({0x41, 0xe9}); h->emit32(0xffffeffa); // inc ecx; jmp 1000h
        h->code = 0x3000;
        h->bytes({0x49, 0xe9}); h->emit32(0xffffeffa); // same linear branch, dec ecx
        // First loop fills the TLB, second installs tags and third
        // compiles the two native blocks.
        run_to(*h, 24);
        // Change the mapping of the next block and populate its new TLB
        // entry. The old cached translation is still indexed by linear IP.
        h->mem().write32(0x9008, 0x3003);
        h->cpu.invalidate_tlb_page(0x2000);
        CHECK_EQ(h->physical(0x2000), 0x3000u);
    }
    CHECK_EQ(slice.cpu.jit_stats().blocks, 2u);
    CHECK_EQ(single.cpu.jit_stats().blocks, 2u);
    const u64 deadline = slice.state().cycles + 64;
    const u32 ecx = slice.r(1);
    CHECK(!slice.cpu.try_jit_slice(deadline));
    CHECK(single.cpu.try_jit_block(deadline));
    CHECK(!single.cpu.try_jit_block(deadline));
    interp.cpu.step();
    interp.cpu.step();
    CHECK_EQ(slice.eip(), 0x2000u);
    CHECK_EQ(slice.r(1), ecx);
    check_cpu(slice, single);
    check_cpu(slice, interp);

    // With the changed bytes, recompile at the same linear address.
    CHECK(slice.cpu.try_jit_block(deadline));
    CHECK(single.cpu.try_jit_block(deadline));
    interp.cpu.step();
    interp.cpu.step();
    CHECK_EQ(slice.r(1), ecx - 1);
    check_cpu(slice, single);
    check_cpu(slice, interp);

    // The next block is warm, but only one byte of it fits in CS.
    for (auto* h : {&slice, &single, &interp})
        h->state().seg[unsigned(SegReg::cs)].limit = 0x2000;
    CHECK(!slice.cpu.try_jit_slice(deadline));
    CHECK(single.cpu.try_jit_block(deadline));
    CHECK(!single.cpu.try_jit_block(deadline));
    interp.cpu.step();
    interp.cpu.step();
    CHECK_EQ(slice.eip(), 0x2000u);
    check_cpu(slice, single);
    check_cpu(slice, interp);
    for (auto* h : {&slice, &single, &interp}) h->cpu.step();
    CHECK_EQ(slice.eip(), 0x2001u);
    CHECK_EQ(slice.r(1), ecx - 2);
    check_cpu(slice, single);
    check_cpu(slice, interp);
}

TEST(cpu_jit_slice_stops_before_cross_page_decode) {
    CpuHarness slice, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&slice, &interp}) {
        h->bytes({0x40, 0xe9}); h->emit32(0xff9); // inc eax; jmp 1fffh
        h->code = 0x1fff;
        h->bytes({0xb9}); h->emit32(0x12345678); // mov ecx, imm32 across page end
    }
    CHECK(!slice.cpu.try_jit_block(64));
    CHECK(!slice.cpu.try_jit_slice(64));
    interp.cpu.step();
    interp.cpu.step();
    CHECK_EQ(slice.eip(), 0x1fffu);
    CHECK_EQ(slice.r(1), 0u);
    check_cpu(slice, interp);
    slice.cpu.step();
    interp.cpu.step();
    CHECK_EQ(slice.r(1), 0x12345678u);
    CHECK_EQ(slice.eip(), 0x2004u);
    check_cpu(slice, interp);
}

TEST(cpu_jit_slice_retires_precise_prefix_before_fault) {
    CpuHarness slice, single, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&slice, &single, &interp}) {
        install_gate(*h, 13);
        h->set_r(7, 0x3000);
        h->bytes({0x40, 0xeb, 0x0d}); // inc eax; jmp 1010h
        h->code = 0x1010;
        h->bytes({0x41, 0x89, 0x07, 0xeb, 0xeb}); // inc ecx; mov [edi],eax; jmp 1000h
        run_to(*h, 20);
        h->state().seg[unsigned(SegReg::ds)].limit = 0x2fff;
    }
    const u64 deadline = slice.state().cycles + 64;
    const u32 eax = slice.r(0), ecx = slice.r(1);
    CHECK(slice.cpu.try_jit_slice(deadline)); // full A, partial B
    CHECK(single.cpu.try_jit_block(deadline));
    CHECK(single.cpu.try_jit_block(deadline));
    for (int i = 0; i < 3; ++i) interp.cpu.step();
    CHECK_EQ(slice.eip(), 0x1011u);
    CHECK_EQ(slice.r(0), eax + 1);
    CHECK_EQ(slice.r(1), ecx + 1);
    check_cpu(slice, single);
    check_cpu(slice, interp);
    CHECK(!slice.cpu.try_jit_slice(deadline));
    CHECK(!single.cpu.try_jit_block(deadline));
    for (auto* h : {&slice, &single, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->cpu.last_exception_vector(), 13);
        CHECK_EQ(h->eip(), 0x1100u);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1011u);
        CHECK_EQ(h->mem().read32(0x3000), eax);
    }
    check_cpu(slice, single);
    check_cpu(slice, interp);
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

TEST(cpu_jit_cs16_register_loop_matches_interpreter) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[1].flags = 0;
        h->cpu.set_tsc_mhz(233);
        h->set_r(0, 0xaaaa1234);
        h->set_r(1, 0xbbbb0010);
        h->set_r(4, 0xcccc5678);
        h->set_r(7, 0xdddd9abc);
        h->bytes({
            0xb8, 0xff, 0x7f, // mov ax,7fffh
            0x89, 0xc4,       // mov sp,ax
            0x8b, 0xfc,       // mov di,sp
            0x47,             // inc di
            0x49,             // dec cx
            0x75, 0xf5,       // jnz start
        });
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 6);
    CHECK_EQ(native.r(7), 0xdddd8000u);
    run_to(native, 192);
    run_to(interp, 192);
    check_cpu(native, interp);
    CHECK_EQ(native.cpu.jit_stats().blocks, 16u);
    CHECK_EQ(native.r(0), 0xaaaa7fffu);
    CHECK_EQ(native.r(1), 0xbbbb0000u);
    CHECK_EQ(native.r(4), 0xcccc7fffu);
    CHECK_EQ(native.eip(), native.code);
}

TEST(cpu_jit_cs16_word_flags_and_aliases) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    // Finish each block with the operation under test so no later flag
    // update can hide an incorrect width, overflow, carry or borrow.
    for (u8 op : {0x40, 0x48, 0x01, 0x03, 0x09, 0x0b, 0x21, 0x23,
                  0x29, 0x2b, 0x31, 0x33, 0x39, 0x3b, 0x85}) {
        const bool unary = op == 0x40 || op == 0x48;
        for (bool alias : {false, true}) {
            if (unary && alias) continue;
            for (auto* h : {&native, &interp}) {
                h->state().seg[1].flags = 0;
                h->set_eip(ip);
                h->bytes({0xbb, 1, 0, op}); // mov bx,1
                if (!unary) h->emit(alias ? 0xc0 : (op & 2) ? 0xc3 : 0xd8); // ax,ax or ax,bx
                h->halt();
            }
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            for (u32 value : {0u, 1u, 0x7fffu, 0x8000u, 0xffffu}) {
                for (u32 carry : {0u, 1u}) {
                    for (auto* h : {&native, &interp}) {
                        h->state().eip = ip;
                        h->state().eflags = 2 | carry;
                        h->set_r(0, 0xaaaa0000 | value);
                        h->set_r(3, 0x5555ffff);
                    }
                    check_native_steps(native, interp, 2);
                    if (unary) CHECK_EQ(native.flag(CF), carry);
                    if (op == 0x39 || op == 0x3b || op == 0x85)
                        CHECK_EQ(native.r(0), 0xaaaa0000 | value);
                }
            }
            ip += 32;
        }
    }
}

TEST(cpu_jit_cs16_cache_separates_both_code_sizes) {
    for (bool first_word : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        auto enter = [&](u32 ip, bool word) {
            for (auto* h : {&native, &interp}) {
                h->state().eip = ip;
                h->state().seg[1].flags = word ? 0 : 0x40;
                h->set_r(0, 0x1234ffff);
            }
        };
        for (auto* h : {&native, &interp}) {
            h->bytes({0xb8, 0xff, 0xff, 0x40, 0x48, 0x41, 0xf4}); // four vs two instructions
            h->code = 0x1100;
            if (first_word) h->bytes({0x40, 0x90, 0xf4}); // NOP is CS32-only here
            else h->bytes({0xb8, 1, 0, 0x40, 0xf4, 0xf4}); // INC inside imm32
        }
        for (bool word : {first_word, !first_word}) {
            enter(0x1000, word);
            CHECK(!native.cpu.try_jit_block(100));
            check_native_steps(native, interp, word ? 4 : 2);
        }
        enter(0x1000, first_word);
        check_native_steps(native, interp, first_word ? 4 : 2);
        for (auto* h : {&native, &interp}) h->mem().write8(0x1002, 0x11);
        for (bool word : {first_word, !first_word}) {
            enter(0x1000, word);
            CHECK(!native.cpu.try_jit_block(100)); // each entry must revalidate its own bytes
            check_native_steps(native, interp, word ? 4 : 2);
        }
        enter(0x1100, first_word);
        CHECK(!native.cpu.try_jit_block(100));
        CHECK(!native.cpu.try_jit_block(100)); // negative cache
        enter(0x1100, !first_word);
        CHECK(!native.cpu.try_jit_block(100));
        check_native_steps(native, interp, 2);
        enter(0x1100, first_word);
        CHECK(!native.cpu.try_jit_block(100));
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_cs16_short_branch_and_fallthrough_across_64k) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        auto& cs = h->state().seg[1];
        cs.flags = 0;
        cs.base = 0x100; // cross 64 KiB within a single linear page
        cs.limit = 0x1ffff;
        h->code = cs.base + 0xfffe;
        h->bytes({0x40, 0x74, 0x06}); // inc ax; jz 0007h
        h->state().eip = 0xfffe;
    }
    CHECK(!native.cpu.try_jit_block(64));
    for (bool taken : {false, true}) {
        for (auto* h : {&native, &interp}) {
            h->state().eip = 0xfffe;
            h->set_r(0, taken ? 0xaaaaffff : 0xaaaa0000);
        }
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.eip(), taken ? 7u : 0x10001u);
    }
}

TEST(cpu_jit_cs16_word_memory_and_lea_addressing) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    for (unsigned mod = 0; mod < 3; ++mod) {
        for (unsigned rm = 0; rm < 8; ++rm, ip += 32) {
            for (auto* h : {&native, &interp}) {
                h->set_eip(ip);
                h->state().seg[1].flags = 0;
                h->state().seg[2].base = 0x20000;
                h->state().seg[3].base = 0x30000;
                h->state().eflags = 0x8d7;
                h->set_r(0, 0xaaaa1111);
                h->set_r(1, 0xbbbbbeef);
                h->set_r(2, 0xcccc2222);
                h->set_r(3, 0xddddfff0);
                h->set_r(5, 0xeeee1010);
                h->set_r(6, 0xffff0031);
                h->set_r(7, 0xeeee1201);
                auto emit = [&](u8 op, unsigned reg) {
                    h->bytes({op, u8((mod << 6) | (reg << 3) | rm)});
                    if (mod == 1) h->emit(0x80); // negative, including underflow
                    if (mod == 2 || (mod == 0 && rm == 6)) h->emit16(0xff40);
                };
                emit(0x8d, 0); // lea ax,[...]
                emit(0x8b, 2); // mov dx,[...]
                emit(0x89, 1); // mov [...],cx
                emit(0x8b, 3); // mov bx,[...] may replace its own base
                h->halt();
            }
            // Use the interpreter's LEA as the offset oracle, with distinct
            // backing memory so a wrong choice of segment cannot round-trip.
            interp.cpu.step();
            const bool bp = rm == 2 || rm == 3 || (rm == 6 && mod != 0);
            const u32 addr = (bp ? 0x20000 : 0x30000) + interp.r16(0);
            for (auto* h : {&native, &interp}) h->mem().write32(addr - 1, 0x5a4321a5);
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            CHECK(native.cpu.try_jit_block(native.state().cycles + 8));
            for (int i = 0; i < 3; ++i) interp.cpu.step();
            check_cpu(native, interp);
            CHECK_EQ(native.r(2), 0xcccc4321u);
            CHECK_EQ(native.r(3), 0xddddbeefu);
            CHECK_EQ(native.mem().read32(addr - 1), 0x5abeefa5u);
            CHECK_EQ(native.mem().read32(addr - 1), interp.mem().read32(addr - 1));
        }
    }
    CHECK_EQ(native.cpu.jit_stats().instructions, 24u * 4);
}

TEST(cpu_jit_cs16_byte_memory_preserves_neighbours_and_registers) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (unsigned reg = 0; reg < 8; ++reg) {
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            h->set_eip(0x1000 + reg * 32);
            h->set_r(0, 0x12348001);
            h->set_r(1, 0x23459002);
            h->set_r(2, 0x3456a003);
            h->set_r(3, 0x4567b004);
            h->set_r(6, 0xcafe5000);
            h->state().eflags = 0x8d7;
            h->mem().write32(0x3000, 0xabcd0001);
            const u8 modrm = u8(0x80 | (reg << 3)); // BX+SI+disp16 wraps
            h->bytes({0x88, modrm, 0xfd, 0x2f,  // mov [3001h],r8
                      0x8a, modrm, 0xfe, 0x2f,  // mov r8,[3002h], including BL/BH
                      0xf4});
        }
        const u32 expected = 0xabcd0001 | (u32(native.r8(reg)) << 8);
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.r8(reg), 0xcdu);
        CHECK_EQ(native.mem().read32(0x3000), expected);
        CHECK_EQ(native.mem().read32(0x3000), interp.mem().read32(0x3000));
    }
}

TEST(cpu_jit_cs16_compare_memory_forms) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    auto compare = [&](std::initializer_list<u8> bytes, u32 addr) {
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            h->state().seg[2].base = 0x20000;
            h->state().seg[3].base = 0x30000;
            h->set_r(0, 0xaaaa8001);
            h->set_r(3, 0xbbbbfff0);
            h->set_r(5, 0xcccc0010);
            h->set_r(6, 0xdddd0041);
            h->set_eip(ip);
            h->bytes({0x89, 0xc9}); // mov cx,cx
            h->bytes(bytes);        // last in block, no Jcc required
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        for (u32 value : {0u, 1u, 0x80u, 0x7fffu, 0x8000u, 0x8001u, 0xff80u, 0xffffu}) {
            const u32 data = 0xa500005a | (value << 8);
            for (auto* h : {&native, &interp}) {
                h->state().eip = ip;
                h->state().eflags = 0x8d7;
                h->mem().write32(addr - 1, data);
            }
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.eip(), native.code - 1);
            CHECK_EQ(native.r(0), 0xaaaa8001u);
            CHECK_EQ(native.mem().read32(addr - 1), data);
        }
        ip += 32;
    };
    compare({0x39, 0x00}, 0x30031);                   // cmp [bx+si],ax
    compare({0x3b, 0x00}, 0x30031);                   // cmp ax,[bx+si]
    compare({0x81, 0x7e, 0x80, 0x01, 0x80}, 0x2ff90); // cmp [bp-128],8001h
    compare({0x83, 0xb8, 0xe0, 0xff, 0x80}, 0x30011); // cmp [bx+si-32],-128
    compare({0xf6, 0x42, 0xf0, 0x81}, 0x20041);       // test byte [bp+si-16],81h
    compare({0xf7, 0x06, 0x45, 0x23, 1, 0x80}, 0x32345); // test word [2345h],8001h
}

TEST(cpu_jit_cs16_test_byte_register_aliases) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (u8 rm = 0; rm < 8; ++rm) {
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            h->state().eflags = 0x8d7;
            for (int i = 0; i < 8; ++i) h->set_r(i, 0xaaaa0101);
            h->set_r8(rm, 0x82);
            h->set_eip(0x1000 + 32 * rm);
            h->bytes({0xf6, u8(0xc0 | rm), 0x81, // test r8,81h
                      0x89, 0xc9, 0xf4});        // mov cx,cx
        }
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.r8(rm), 0x82u);
        check_flags(native, ref_logic(0x80, 1), __LINE__);
    }
}

TEST(cpu_jit_cs16_compare_short_conditions) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x10100;
    for (u8 op : {0x81, 0x83, 0xf7}) {
        for (u8 jcc = 0x70; jcc <= 0x7f; ++jcc, ip += 32) {
            for (auto* h : {&native, &interp}) {
                h->state().seg[1].flags = 0;
                h->set_eip(ip);
                if (op == 0xf7) h->bytes({op, 0xc5, 0x81, 0x80}); // test bp,8081h
                else if (op == 0x81) h->bytes({op, 0xfd, 1, 0});   // cmp bp,1
                else h->bytes({op, 0xfd, 0xff});                  // cmp bp,-1
                h->bytes({jcc, 7, 0x40}); // Jcc ends the block
            }
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            bool taken = false, sequential = false;
            for (u32 value : {0u, 1u, 2u, 0x7fffu, 0x8000u, 0xffffu}) {
                for (auto* h : {&native, &interp}) {
                    h->state().eip = ip;
                    h->state().eflags = 0x8d7;
                    h->set_r(5, 0xbeef0000 | value);
                }
                check_native_steps(native, interp, 2);
                CHECK_EQ(native.r(5), 0xbeef0000 | value);
                taken |= native.eip() == u16(native.code - 1 + 7);
                sequential |= native.eip() == native.code - 1;
            }
            // CMP against +1 can produce both outcomes for every condition.
            if (op == 0x81) CHECK(taken && sequential);
        }
    }
}

TEST(cpu_jit_cs16_compare_read_only_page_and_fault) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[1].flags = 0;
        h->state().seg[3].access = 0x90; // read-only segment
        h->state().cr0 |= 0x80010000u;
        h->state().cr3 = 0x8000;
        h->mem().write32(0x8000, 0x9003);
        h->mem().write32(0x9000, 0x0003);
        h->mem().write32(0x9040, 0x10003);
        h->mem().write32(0x9010, 0x4003);
        h->mem().write32(0x9018, 0x3ff001); // read-only, last page of RAM
        h->mem().write16(0x3ffffe, 0x80ff);
        install_gate(*h, 14);
        h->set_eip(0x10100);
        h->set_r(0, 0xaaaaffff);
        h->set_r(6, 0xbbbb6fff);
        h->bytes({0x83, 0xf8, 0xff, // cmp ax,-1
                  0x39, 0x44, 0xff, // cmp [si-1],ax
                  0xf6, 0x04, 0x80, // test byte [si],80h
                  0x3b, 0x04,       // cmp ax,[si] crosses into absent page
                  0xf4});
        CHECK_EQ(h->physical(0x10100), 0x10100u);
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 1); // cold data TLB
    CHECK_EQ(native.eip(), 0x10103u);
    CHECK(native.flag(ZF));
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read32(0x9018) & 0x60, 0u);
        h->cpu.step(); // fill the TLB by reading the last word
        CHECK_EQ(h->mem().read32(0x9018) & 0x60, 0x20u);
        h->state().eip = 0x10100;
    }
    check_native_steps(native, interp, 3);
    CHECK_EQ(native.eip(), 0x10109u);
    check_flags(native, ref_logic(0x80, 1), __LINE__);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->cpu.last_exception_vector(), 14);
        CHECK_EQ(h->state().cr2, 0x7000u);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x10109u);
        CHECK_EQ(h->mem().read32(0x9018) & 0x60, 0x20u);
        CHECK_EQ(h->mem().read16(0x3ffffe), 0x80ffu);
    }
    check_cpu(native, interp);
}

namespace {
void check_compare_budget_observation_and_mmio_retry(bool cs16) {
    struct Device : MemoryDevice {
        unsigned reads = 0, writes = 0;
        u8 read8(u32) override { ++reads; return 0x80; }
        void write8(u32, u8) override { ++writes; }
    } devices[2];
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[3].base = 0x110000;
        h->set_r(6, 0x6000);
        h->mem().write8(0x16000, 0x80);
        h->cpu.drive_a20m(true);
        if (cs16) {
            h->state().seg[1].flags = 0;
            h->bytes({0x81, 0xf8, 0, 0, // cmp ax,0
                      0xf6, 0x04, 0x80, // test byte [si],80h
                      0xf4});
        } else {
            h->set_r8(4, 0x80);
            h->bytes({0x3c, 0,    // cmp al,0
                      0x84, 0x26, // test [esi],ah
                      0xf4});
        }
    }
    CHECK(!native.cpu.try_jit_block(64));
    CHECK(!native.cpu.try_jit_block(3));
    CHECK(!native.cpu.try_jit_block(4, 1));
    native.bus.set_access_trace([](const BusAccess&) {});
    CHECK(!native.cpu.try_jit_block(64));
    native.bus.set_access_trace({});
    check_native_steps(native, interp, 2);
    CHECK(native.flag(SF)); // masked physical alias
    unsigned index = 0;
    for (auto* h : {&native, &interp}) {
        h->state().eip = 0x1000;
        h->bus.map_mmio(0x16000, 1, &devices[index++], "byte test");
    }
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.eip(), cs16 ? 0x1004u : 0x1002u);
    CHECK(native.flag(ZF));
    CHECK_EQ(devices[0].reads, 0u);
    native.cpu.step();
    interp.cpu.step();
    check_cpu(native, interp);
    CHECK(native.flag(SF));
    CHECK_EQ(devices[0].reads, 1u);
    CHECK_EQ(devices[0].writes, 0u);
}
}

TEST(cpu_jit_cs16_compare_budget_observation_and_mmio_retry) {
    check_compare_budget_observation_and_mmio_retry(true);
}

TEST(cpu_jit_cs32_byte_budget_observation_and_mmio_retry) {
    check_compare_budget_observation_and_mmio_retry(false);
}

TEST(cpu_jit_cs16_compare_encoding_and_fetch_guards) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    auto fallback = [&](std::initializer_list<u8> bytes, bool cs16 = true) {
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = cs16 ? 0 : 0x40;
            h->set_eip(ip);
            h->bytes({0x40, 0x41});
            h->bytes(bytes);
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.eip(), ip + 2);
        ip += 32;
    };
    fallback({0xf6, 0xcc, 0x80}); // undocumented /1
    fallback({0xf7, 0x0c, 1, 0});
    fallback({0x81, 0xc0, 1, 0}); // ADD
    fallback({0x83, 0x34, 1});    // XOR
    fallback({0x85, 0x04});       // TEST with memory and register
    for (u8 op : {0x84, 0x38, 0x3a, 0x3c, 0x80}) {
        fallback({op, 0xfc, 1}); // byte forms remain interpreted in CS16
        for (u8 prefix : {0x66, 0x67, 0x26, 0xf3, 0xf0}) fallback({prefix, op, 0xfc, 1}, false);
    }
    for (u8 group = 0; group < 7; ++group) fallback({0x80, u8(0xc0 | (group << 3)), 1}, false);
    for (u8 op : {0x00, 0x02, 0x28, 0x2a, 0x82}) fallback({op, 0xc0, 1}, false);
    for (u8 prefix : {0x66, 0x67, 0x26, 0xf3}) fallback({prefix, 0x83, 0x3c, 1});
    const u32 lock_ip = ip + 2;
    fallback({0xf0, 0x83, 0x3c, 1});
    for (auto* h : {&native, &interp}) {
        install_gate(*h, 6);
        h->cpu.step(); // LOCK CMP
        CHECK_EQ(h->cpu.last_exception_vector(), 6);
        CHECK_EQ(h->mem().read32(h->r(4)), lock_ip);
    }
    check_cpu(native, interp);

    CpuHarness h;
    h.state().seg[1].flags = 0;
    for (u32 start : {0x1ffdu, 0x2200u}) {
        h.set_eip(start);
        h.bytes({0x81, 0xf8, 1, 0, 0x41, 0xf4});
        if (start == 0x2200) h.state().seg[1].limit = start + 2;
        CHECK(!h.cpu.try_jit_block(64));
        CHECK(!h.cpu.try_jit_block(64));
        CHECK_EQ(h.eip(), start);
    }
}

TEST(cpu_jit_cs16_lea_ignores_unusable_segments) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[1].flags = 0;
        h->state().seg[2].valid = h->state().seg[3].valid = false;
        h->set_r(3, 0x1234fffe);
        h->set_r(5, 0x56780001);
        h->set_r(6, 0x9abc0007);
        h->bytes({0x8d, 0x00,       // lea ax,[bx+si]
                  0x8d, 0x6e, 0xfd, // lea bp,[bp-3]
                  0xf4});
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.r16(0), 5u);
    CHECK_EQ(native.r(5), 0x5678fffeu);
}

TEST(cpu_jit_cs16_last_byte_and_word_crossing) {
    for (bool segment : {true, false}) {
        const u32 addr = segment ? 0x30ff : 0x2fff;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->set_eip(0x10100);
            h->state().seg[1].flags = 0;
            h->state().seg[3].base = segment ? 0x200 : 0;
            h->state().seg[3].limit = segment ? 0x2eff : 0xffff;
            h->set_r(6, segment ? 0x2eff : 0x2fff);
            h->set_r(0, 0x1234abcd);
            h->mem().write32(addr - 1, 0x44332211);
            h->bytes({0x88, 0x24, // mov [si],ah
                      0x89, 0x04, // mov [si],ax
                      0x41, 0xf4});
            if (segment) install_gate(*h, 13);
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x10102u);
        for (auto* h : {&native, &interp}) {
            CHECK_EQ(h->mem().read32(addr - 1), 0x4433ab11u);
            h->cpu.step();
            if (segment) {
                CHECK_EQ(h->cpu.last_exception_vector(), 13);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x10102u);
                CHECK_EQ(h->mem().read32(addr - 1), 0x4433ab11u);
            } else {
                CHECK_EQ(h->mem().read32(addr - 1), 0x44abcd11u);
                CHECK_EQ(h->eip(), 0x10104u);
            }
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_cs16_memory_tlb_and_dirty_promotion) {
    for (bool writable : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            h->state().cr0 |= 0x80010000u; // paging and supervisor write protection
            h->state().cr3 = 0x8000;
            h->mem().write32(0x8000, 0x9003);
            h->mem().write32(0x9000, 0x0003);
            h->mem().write32(0x9004, 0x1003);
            h->mem().write32(0x900c, writable ? 0x6003 : 0x6001);
            h->mem().write32(0x9010, 0x4003);
            install_gate(*h, 14);
            h->set_r(7, 0xabcd3000);
            h->mem().write16(0x6000, 0x2481);
            h->bytes({0x41, 0x8a, 0x25, 0x88, 0x65, 1, 0xf4}); // inc cx; mov ah,[di]; mov [di+1],ah
            CHECK_EQ(h->physical(0x1000), 0x1000u);
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1); // no translation for the load
        for (auto* h : {&native, &interp}) {
            CHECK_EQ(h->mem().read32(0x900c) & 0x60, 0u);
            h->cpu.step(); // read walk sets A, but not D
            CHECK_EQ(h->mem().read32(0x900c) & 0x60, 0x20u);
            h->state().eip = 0x1000;
        }
        check_native_steps(native, interp, 2); // same block, store still needs a walk
        CHECK_EQ(native.eip(), 0x1003u);
        for (auto* h : {&native, &interp}) {
            CHECK_EQ(h->mem().read16(0x6000), 0x2481u);
            CHECK_EQ(h->mem().read32(0x900c) & 0x60, 0x20u);
            h->cpu.step();
            if (writable) {
                CHECK_EQ(h->mem().read16(0x6000), 0x8181u);
                CHECK_EQ(h->mem().read32(0x900c) & 0x60, 0x60u);
                h->mem().write16(0x6000, 0x7766);
                h->state().eip = 0x1000;
            } else {
                CHECK_EQ(h->cpu.last_exception_vector(), 14);
                CHECK_EQ(h->state().cr2, 0x3001u);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1003u);
                CHECK_EQ(h->mem().read16(0x6000), 0x2481u);
                CHECK_EQ(h->mem().read32(0x900c) & 0x60, 0x20u);
            }
        }
        check_cpu(native, interp);
        if (writable) {
            check_native_steps(native, interp, 3);
            CHECK_EQ(native.mem().read16(0x6000), 0x6666u);
        }
    }
}

TEST(cpu_jit_cs16_byte_store_checks_budget_watches_and_code_alias) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[1].flags = 0;
        h->state().seg[3].base = 0x100000;
        h->cpu.drive_a20m(true);
        h->set_r(0, 0x4a);
        h->set_r(3, 0x1003);
        h->bytes({0x41, 0x88, 0x07, 0x42, 0xf4}); // inc cx; mov [bx],al; inc dx
    }
    CHECK(!native.cpu.try_jit_block(64));
    CHECK(!native.cpu.try_jit_block(5));
    CHECK(!native.cpu.try_jit_block(6, 2));
    native.bus.set_write_watch(0x1000, 0x1004, [](u32, u32, int) {});
    CHECK(!native.cpu.try_jit_block(64));
    native.bus.set_write_watch(0, 0, {});
    check_native_steps(native, interp, 1);
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read8(0x1003), 0x42u);
        h->cpu.step(); // interpreter changes INC DX to DEC DX
        CHECK_EQ(h->mem().read8(0x1003), 0x4au);
        h->cpu.step();
        CHECK_EQ(h->r16(2), 0xffffu);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_cs16_mmio_exit_and_retry_once) {
    struct Device : MemoryDevice {
        u8 value = 0x21;
        unsigned reads = 0, writes = 0;
        u8 read8(u32) override { ++reads; return value; }
        void write8(u32, u8 v) override { ++writes; value = v; }
    } devices[2];
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    unsigned index = 0;
    for (auto* h : {&native, &interp}) {
        h->state().seg[1].flags = 0;
        h->state().seg[3].base = 0x10000;
        h->bus.map_mmio(0x16000, 1, &devices[index++], "byte test");
        h->set_r(6, 0x6000);
        h->set_r(0, 0xab10);
        h->bytes({0x8a, 0x04, 0x88, 0x24, 0x41, 0xf4}); // mov al,[si]; mov [si],ah; inc cx
    }
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(!native.cpu.try_jit_block(64));
        CHECK(!native.cpu.try_jit_block(64)); // first access denied, no native retirement
        check_cpu(native, interp);
        CHECK_EQ(devices[0].reads, i);
        CHECK_EQ(devices[0].writes, 0u);
        native.cpu.step();
        interp.cpu.step();
        check_cpu(native, interp);
    }
    for (auto& device : devices) {
        CHECK_EQ(device.reads, 1u);
        CHECK_EQ(device.writes, 1u);
        CHECK_EQ(device.value, 0xabu);
    }
    CHECK_EQ(native.r16(0), 0xab21u);
}

TEST(cpu_jit_cs16_memory_fetch_boundary_and_prefixes) {
    CpuHarness h;
    h.state().seg[1].flags = 0;
    for (u32 ip : {0x1ffeu, 0x2200u}) {
        h.set_eip(ip);
        h.bytes({0x8b, 0x06, 0x00, 0x30, 0x41, 0xf4});
        if (ip == 0x2200) h.state().seg[1].limit = ip + 1;
        CHECK(!h.cpu.try_jit_block(64));
        CHECK(!h.cpu.try_jit_block(64));
        CHECK_EQ(h.eip(), ip);
    }
    h.state().seg[1].limit = 0xffff;
    u32 ip = 0x2300;
    for (u8 prefix : {0x66, 0x67, 0x26, 0x36, 0xf0, 0xf3}) {
        for (u8 op : {0x89, 0xff}) {
            h.set_eip(ip);
            h.bytes({0x41, prefix, op, u8(op == 0x89 ? 0x07 : 0x37), 0xf4}); // mov [bx],ax or push [bx]
            CHECK(!h.cpu.try_jit_block(64));
            CHECK(!h.cpu.try_jit_block(64));
            CHECK_EQ(h.eip(), ip);
            ip += 32;
        }
    }
    CHECK_EQ(h.state().instructions, 0u);
}

TEST(cpu_jit_cs16_byte_emission) {
    jit::Emitter code;
    using enum jit::Reg;
    code.load(arg1, state, 1, 1);
    code.store(arg1, result, 0, 1);
    CHECK(code.valid);
#if defined(OLDBOX_JIT_A64)
    CHECK_EQ(code.size, 8u);
    CHECK_EQ(le32(code.bytes.data()), 0x39400681u); // ldrb w1,[x20,#1]
    CHECK_EQ(le32(code.bytes.data() + 4), 0x39000001u); // strb w1,[x0]
#elif defined(OLDBOX_JIT_X64)
#ifdef _WIN32
    constexpr u8 expected[]{0x41, 0x0f, 0xb6, 0x95, 1, 0, 0, 0, // movzx edx,byte [r13+1]
                            0x40, 0x88, 0x90, 0, 0, 0, 0};     // mov [rax],dl
#else
    constexpr u8 expected[]{0x41, 0x0f, 0xb6, 0xb5, 1, 0, 0, 0, // movzx esi,byte [r13+1]
                            0x40, 0x88, 0xb0, 0, 0, 0, 0};     // mov [rax],sil needs REX
#endif
    CHECK_EQ(code.size, sizeof(expected));
    CHECK(std::equal(std::begin(expected), std::end(expected), code.bytes.begin()));
#endif
}

TEST(cpu_jit_cs16_stack_word_width_and_pointer_size) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[1].flags = 0;
        h->state().eflags = 0x8d7;
        h->bytes({0x54, 0x58,             // push sp; pop ax
                  0x68, 0xfe, 0xca,       // push cafeh
                  0x6a, 0x80,             // push -128
                  0x53, 0x5f, 0x5a, 0x5c, // push bx; pop di; pop dx; pop sp
                  0xf4});
    }
    CHECK(!native.cpu.try_jit_block(64));
    // Both stacks start by pushing at linear 2fffeh. Reuse the same
    // compiled block after changing SS.B and the segment base.
    for (bool wide : {false, true}) {
        for (auto* h : {&native, &interp}) {
            auto& ss = h->state().seg[2];
            ss.flags = wide ? 0xc0 : 0;
            ss.base = wide ? 0x20000u - 0x12340000u : 0x20000u;
            ss.limit = wide ? 0xffffffffu : 0xffffu;
            h->state().eip = 0x1000;
            h->set_r(0, 0xabcdffff);
            h->set_r(2, 0xdead0000);
            h->set_r(3, 0x55aa3412);
            h->set_r(4, wide ? 0x12350000 : 0x12340000);
            h->set_r(7, 0xbeef0000);
            h->mem().write32(0x2fff8, 0xaaaaaaaa);
            h->mem().write32(0x2fffc, 0xbbbbbbbb);
            h->mem().write16(0x30000, 0xcccc);
        }
        check_native_steps(native, interp, 8);
        CHECK_EQ(native.r(0), 0xabcd0000u); // pre-decrement SP
        CHECK_EQ(native.r(2), 0xdeadff80u);
        CHECK_EQ(native.r(7), 0xbeef3412u);
        CHECK_EQ(native.r(4), wide ? 0x1235cafeu : 0x1234cafeu);
        CHECK_EQ(native.eflags(), 0x8d7u);
        for (u32 addr = 0x2fff8; addr < 0x30002; ++addr)
            CHECK_EQ(native.mem().read8(addr), interp.mem().read8(addr));
        CHECK_EQ(native.mem().read32(0x2fff8), 0x3412aaaau);
        CHECK_EQ(native.mem().read32(0x2fffc), 0xcafeff80u);
        CHECK_EQ(native.mem().read16(0x30000), 0xccccu);
    }
}

TEST(cpu_jit_cs16_stack_memory_sources_and_expand_down_limit) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[1].flags = 0;
        auto& ss = h->state().seg[2];
        ss.flags = 0;
        ss.base = 0x20000;
        ss.access = 0x97; // expand down
        ss.limit = 0x5ff9;
        h->state().seg[3].base = 0x10000;
        h->set_r(3, 0xaaaafffe);
        h->set_r(4, 0xbbbb6000);
        h->set_r(5, 0xcccc6000);
        h->set_r(6, 0xdddd0006);
        h->mem().write16(0x10004, 0x1234);
        h->mem().write16(0x12ffe, 0x5678);
        h->mem().write32(0x25ff8, 0xbbaaaaaa);
        h->mem().write32(0x25ffc, 0xbbbbbbbb);
        h->bytes({0xff, 0x30,             // push [bx+si] wraps to DS:4
                  0xff, 0x36, 0xfe, 0x2f, // push [2ffeh], last word in page
                  0xff, 0x76, 0xfb,       // push [bp-5], SS overlaps destination
                  0x50, 0xf4});           // push ax below lower bound
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 3);
    CHECK_EQ(native.eip(), 0x1009u);
    CHECK_EQ(native.r(4), 0xbbbb5ffau);
    CHECK_EQ(native.mem().read32(0x25ff8), 0x78bbaaaau);
    CHECK_EQ(native.mem().read32(0x25ffc), 0x12345678u);
    for (u32 addr = 0x25ff8; addr <= 0x26000; ++addr)
        CHECK_EQ(native.mem().read8(addr), interp.mem().read8(addr));
}

TEST(cpu_jit_cs16_stack_push_memory_dirty_retry_and_write_fault) {
    for (bool writable : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            // Give #PF a separate ring-0 stack so it can report a fault
            // on the ring-3 stack itself without overwriting the operand.
            h->mem().write32(0x528, 0x20000067); // TSS at 2000h
            h->mem().write32(0x52c, 0x8900);
            h->state().gdtr_limit = 0x2f;
            h->mem().write32(0x2004, 0x7000);
            h->mem().write16(0x2008, 0x10);
            h->set_r(0, 0x28);
            h->bytes({0x0f, 0x00, 0xd8}); // ltr ax
            h->cpu.step();
            CHECK_EQ(h->state().tr, 0x28u);
            h->enter_flat_protected(true);
            install_gate(*h, 14);
            h->state().seg[1].flags = 0;
            h->state().cr0 |= 0x80010000u;
            h->state().cr3 = 0x8000;
            h->mem().write32(0x8000, 0x9007);
            h->mem().write32(0x9000, 0x0003);
            h->mem().write32(0x9008, 0x2003);
            h->mem().write32(0x900c, 0x3ff005); // read-only source at end of RAM
            h->mem().write32(0x9010, writable ? 0x4007 : 0x4005);
            h->mem().write32(0x9018, 0x6003);
            h->mem().write32(0x9040, 0x10007);
            h->mem().write16(0x3ffffe, 0xabcd);
            h->mem().write32(0x4ffc, 0x12345678);
            h->set_r(7, 0x3ffe);
            h->set_eip(0x10100);
            h->bytes({0x41, 0xff, 0x35, 0x58, 0xf4}); // inc cx; push [di]; pop ax
            CHECK_EQ(h->physical(0x10100), 0x10100u);
            CHECK_EQ(h->physical(0x3ffe), 0x3ffffeu);
            CHECK_EQ(h->physical(0x4ffe), 0x4ffeu); // no dirty translation yet
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        for (auto* h : {&native, &interp}) {
            CHECK_EQ(h->eip(), 0x10101u);
            CHECK_EQ(h->r(1), 1u);
            CHECK_EQ(h->r(4), 0x5000u);
            CHECK_EQ(h->mem().read32(0x4ffc), 0x12345678u);
            CHECK_EQ(h->mem().read32(0x9010) & 0x60, 0x20u);
            h->cpu.step();
            CHECK_EQ(h->mem().read32(0x900c) & 0x60, 0x20u);
            CHECK_EQ(h->r(1), 1u);
            if (writable) {
                CHECK_EQ(h->eip(), 0x10103u);
                CHECK_EQ(h->r(4), 0x4ffeu);
                CHECK_EQ(h->mem().read32(0x4ffc), 0xabcd5678u);
                CHECK_EQ(h->mem().read32(0x9010) & 0x60, 0x60u);
                h->state().eip = 0x10100;
                h->set_r(4, 0x5000);
                h->mem().write16(0x4ffe, 0);
            } else {
                CHECK_EQ(h->cpu.last_exception_vector(), 14);
                CHECK_EQ(h->state().cr2, 0x4ffeu);
                CHECK_EQ(h->eip(), 0x1100u);
                CHECK_EQ(h->mem().read32(h->r(4)), 7u);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x10101u);
                CHECK_EQ(h->mem().read32(h->r(4) + 16), 0x5000u);
                CHECK_EQ(h->mem().read32(0x4ffc), 0x12345678u);
            }
        }
        check_cpu(native, interp);
        if (writable) {
            check_native_steps(native, interp, 3);
            CHECK_EQ(native.r(0), 0xabcdu);
            CHECK_EQ(native.mem().read32(0x4ffc), 0xabcd5678u);
        }
    }
}

TEST(cpu_jit_cs16_stack_cross_page_retry_and_segment_fault) {
    for (bool fault : {false, true}) {
        const u32 addr = fault ? 0x4ffe : 0x4fff;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            h->state().seg[2].flags = 0;
            install_gate(*h, 12);
            h->mem().write32(addr - 1, 0x12345678);
            h->set_r(0, 0xabcd);
            h->set_r(3, 0xdeadbeef);
            h->set_r(4, addr + 2);
            h->bytes({0x41, 0x50, 0x42, 0x5b, 0xf4}); // inc cx; push ax; inc dx; pop bx
        }
        CHECK(!native.cpu.try_jit_block(64));
        if (fault) {
            // End the block immediately before POP by shrinking SS on
            // the next entry. First prove the last full word is usable.
            check_native_steps(native, interp, 4);
            for (auto* h : {&native, &interp}) {
                h->state().eip = 0x1002;
                h->set_r(3, 0xdeadbeef);
                h->set_r(4, addr);
                h->state().seg[2].limit = addr;
            }
        } else {
            check_native_steps(native, interp, 1);
            for (auto* h : {&native, &interp}) {
                CHECK_EQ(h->r(4), addr + 2);
                CHECK_EQ(h->mem().read32(addr - 1), 0x12345678u);
                h->cpu.step();
            }
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        for (auto* h : {&native, &interp}) {
            CHECK_EQ(h->eip(), 0x1003u);
            CHECK_EQ(h->r(4), addr);
            CHECK_EQ(h->mem().read32(addr - 1), 0x12abcd78u);
            CHECK_EQ(h->r(3), 0xdeadbeefu);
            h->cpu.step();
            if (fault) {
                CHECK_EQ(h->cpu.last_exception_vector(), 12);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1003u);
                CHECK_EQ(h->r(3), 0xdeadbeefu);
            } else {
                CHECK_EQ(h->r(4), 0x5001u);
                CHECK_EQ(h->r(3), 0xdeadabcdu);
            }
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_cs16_stack_mmio_falls_back_once) {
    struct Device : MemoryDevice {
        unsigned reads = 0, writes = 0;
        u16 value = 0x1234;
        u8 read8(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
        u16 read16(u32) override { ++reads; return value; }
        void write16(u32, u16 v) override { ++writes; value = v; }
    };
    for (bool source : {true, false}) {
        Device devices[2];
        unsigned index = 0;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            // Keep MMIO out of the 64 KiB RAM region containing the code.
            h->state().seg[2].base = 0x20000;
            h->state().seg[3].base = 0x10000;
            h->set_r(4, 0x6002);
            h->set_r(7, 0x3000);
            h->mem().write16(0x13000, 0x5678);
            h->bus.map_mmio(source ? 0x13000 : 0x26000, 2, &devices[index++], "word stack");
            h->bytes({0x41, 0xff, 0x35, 0x58, 0x42, 0xf4}); // inc cx; push [di]; pop ax; inc dx
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        CHECK_EQ(devices[0].reads, 0u);
        CHECK_EQ(devices[0].writes, 0u);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->r(4), 0x6000u);
        }
        if (!source) {
            CHECK(!native.cpu.try_jit_block(64));
            CHECK(!native.cpu.try_jit_block(64));
            CHECK_EQ(devices[0].reads, 0u);
        }
        native.cpu.step();
        interp.cpu.step();
        check_cpu(native, interp);
        CHECK_EQ(native.r(0), source ? 0x1234u : 0x5678u);
        for (auto& device : devices) {
            CHECK_EQ(device.reads, 1u);
            CHECK_EQ(device.writes, source ? 0u : 1u);
        }
    }
}

TEST(cpu_jit_cs16_stack_budget_watches_and_a20_code_alias) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[1].flags = 0;
        h->state().seg[2].base = 0x100000;
        h->cpu.drive_a20m(true);
        h->set_r(0, 0xf44a);
        h->set_r(4, 0x1004);
        h->bytes({0x41, 0x50, 0x42, 0xf4}); // inc cx; push ax; inc dx
    }
    CHECK(!native.cpu.try_jit_block(64));
    CHECK(!native.cpu.try_jit_block(5));
    CHECK(!native.cpu.try_jit_block(6, 2));
    native.bus.set_write_watch(0x1000, 0x1004, [](u32, u32, int) {});
    CHECK(!native.cpu.try_jit_block(64));
    native.bus.set_write_watch(0, 0, {});
    check_native_steps(native, interp, 1);
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read16(0x1002), 0xf442u);
        CHECK_EQ(h->r(4), 0x1004u);
        h->cpu.step();
        CHECK_EQ(h->mem().read16(0x1002), 0xf44au);
        h->cpu.step(); // modified DEC DX
        CHECK_EQ(h->r16(2), 0xffffu);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_leave_operand_and_stack_sizes) {
    for (bool cs16 : {true, false}) {
        const u32 width = cs16 ? 2 : 4;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = cs16 ? 0 : 0xc0;
            h->state().eflags = 0x8d7;
            h->bytes({0xc9, 0x89, 0xe8, 0xf4}); // leave; mov (e)ax,(e)bp
        }
        CHECK(!native.cpu.try_jit_block(64));
        // Reuse the block with different bases and stack address sizes.
        for (bool wide : {false, true}) {
            const u32 frame = 0x20000 - width;
            const u32 addr = (wide ? 0x50000 : 0x30000) - width;
            for (auto* h : {&native, &interp}) {
                auto& ss = h->state().seg[2];
                ss.flags = wide ? 0x40 : 0;
                ss.base = wide ? 0x30000 : 0x20000;
                ss.access = 0x97; // expand down
                ss.limit = (wide ? frame : u16(frame)) - 1;
                h->state().eip = 0x1000;
                h->set_r(0, 0xabcd0000);
                h->set_r(4, 0x98765432);
                h->set_r(5, frame);
                h->mem().write32(addr, 0x8765cafe);
            }
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.r(0), cs16 ? 0xabcdcafeu : 0x8765cafeu);
            CHECK_EQ(native.r(4), wide ? 0x20000u : 0x98760000u);
            CHECK_EQ(native.r(5), cs16 ? 0x1cafeu : 0x8765cafeu);
            CHECK_EQ(native.eflags(), 0x8d7u);
            CHECK_EQ(native.mem().read32(addr), 0x8765cafeu);
            for (auto* h : {&native, &interp}) {
                h->state().eip = 0x1000;
                h->set_r(5, frame);
                ++h->state().seg[2].limit; // first byte now outside SS
            }
            CHECK(!native.cpu.try_jit_block(64));
            check_cpu(native, interp);
        }
    }
}

TEST(cpu_jit_leave_ret_partial_exit) {
    for (bool cs16 : {true, false}) {
        const u32 width = cs16 ? 2 : 4;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = cs16 ? 0 : 0xc0;
            h->bytes({0xc9, 0xc3, 0x40}); // leave; ret; inc (e)ax
            h->set_r(5, 0x6000);
            h->mem().write32(0x6000, 0x1234abcd);
            h->mem().write32(0x6000 + width, 0x5678beef);
        }
        CHECK(!native.cpu.try_jit_block(64));
        CHECK(!native.cpu.try_jit_block(3));
        CHECK(!native.cpu.try_jit_block(4, 1));
        check_cpu(native, interp);
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.eip(), cs16 ? 0xbeefu : 0x5678beefu);
        CHECK_EQ(native.r(4), 0x6000 + 2 * width);

        if (!cs16) {
            // LEAVE works on a narrow stack. The existing CS32 RET still exits.
            for (auto* h : {&native, &interp}) {
                h->state().seg[2].flags = 0;
                h->state().eip = 0x1000;
                h->set_r(5, 0x6000);
            }
            check_native_steps(native, interp, 1);
            CHECK_EQ(native.eip(), 0x1001u);
            CHECK_EQ(native.r(4), 0x6004u);
        }
        for (auto* h : {&native, &interp}) {
            h->state().seg[2].flags = 0xc0;
            install_gate(*h, 12);
            h->state().eip = 0x1000;
            h->set_r(5, 0x6000);
            h->state().seg[2].limit = 0x6000 + 2 * width - 2; // last RET byte invalid
        }
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(4), 0x6000 + width);
        CHECK_EQ(native.r(5), cs16 ? 0xabcdu : 0x1234abcdu);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->cpu.last_exception_vector(), 12);
            CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_leave_cold_tlb_read_only_and_cross_page_fault) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        install_gate(*h, 14);
        h->state().cr0 |= 0x80010000u;
        h->state().cr3 = 0x8000;
        h->mem().write32(0x8000, 0x9003);
        h->mem().write32(0x9000, 0x0003);
        h->mem().write32(0x9004, 0x1003);
        h->mem().write32(0x9010, 0x4003);
        h->mem().write32(0x9018, 0x3ff001); // last RAM page, read-only
        h->mem().write32(0x3ffffc, 0x1234abcd);
        h->set_r(5, 0x6ffc);
        h->bytes({0x41, 0xc9, 0x42, 0xf4}); // inc ecx; leave; inc edx
        CHECK_EQ(h->physical(0x1000), 0x1000u);
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.mem().read32(0x9018) & 0x60, 0u);
    for (auto* h : {&native, &interp}) {
        h->cpu.step(); // fill the TLB
        CHECK_EQ(h->r(5), 0x1234abcdu);
        h->state().eip = 0x1000;
        h->set_r(4, 0x5000);
        h->set_r(5, 0x6ffc);
    }
    check_native_steps(native, interp, 3);
    CHECK_EQ(native.mem().read32(0x9018) & 0x60, 0x20u);
    for (auto* h : {&native, &interp}) {
        h->state().eip = 0x1000;
        h->set_r(4, 0x5000);
        h->set_r(5, 0x6ffd); // final byte on an absent page
    }
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.r(4), 0x5000u);
    CHECK_EQ(native.r(5), 0x6ffdu);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->cpu.last_exception_vector(), 14);
        CHECK_EQ(h->state().cr2, 0x7000u);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_cs16_leave_ret_mmio_no_speculative_reads) {
    struct Device : MemoryDevice {
        unsigned reads = 0;
        u8 read8(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
        u16 read16(u32) override { ++reads; return 0x5678; }
    };
    for (bool ret : {false, true}) {
        Device devices[2];
        unsigned index = 0;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            h->state().seg[2].base = 0x20000;
            // Separate the two words across the bus's 64 KiB mapping boundary.
            h->set_r(5, 0xfffe);
            h->mem().write16(0x2fffe, 0x1234);
            h->bus.map_mmio(ret ? 0x30000 : 0x2fffe, 2, &devices[index++], "frame");
            h->bytes({0x41, 0xc9, 0xc3}); // inc cx; leave; ret
        }
        CHECK(!native.cpu.try_jit_block(64));
        native.bus.set_access_trace([](const BusAccess&) {});
        CHECK(!native.cpu.try_jit_block(64));
        native.bus.set_access_trace({});
        check_native_steps(native, interp, ret ? 2 : 1);
        CHECK_EQ(devices[0].reads, 0u);
        native.cpu.step();
        interp.cpu.step();
        check_cpu(native, interp);
        CHECK_EQ(ret ? native.eip() : native.r(5), 0x5678u);
        CHECK(devices[1].reads > 0);
        CHECK_EQ(devices[0].reads, devices[1].reads);
    }
}

TEST(cpu_jit_cs16_near_high_eip_and_stack_width) {
    struct Transfer {
        std::initializer_list<u8> bytes;
        u32 target;
    };
    const Transfer cases[]{
        {{0xe8, 0x70, 0x00}, 0x0035}, {{0xe8, 0x00, 0x80}, 0x7fc5},
        {{0xe9, 0x70, 0x00}, 0x0035}, {{0xe9, 0x00, 0x80}, 0x7fc5},
        {{0xeb, 0x70}, 0x0034},       {{0xeb, 0x80}, 0xff44},
        {{0xc3}, 0xfedc},             {{0xc2, 0x03, 0x80}, 0xfedc},
    };
    for (const auto& t : cases) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        const u8 op = *t.bytes.begin();
        const bool call = op == 0xe8;
        const bool ret = op == 0xc2 || op == 0xc3;
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            h->state().eflags = 0x8d7;
            h->set_eip(0x1ffc0);
            h->bytes({0x89, 0xc1}); // mov cx,ax
            h->bytes(t.bytes);
            h->emit(0x40); // must not execute
        }
        CHECK(!native.cpu.try_jit_block(64));
        for (bool wide : {false, true}) {
            const u32 sp = wide ? 0x1fffeu : 0xabcdfffeu;
            for (auto* h : {&native, &interp}) {
                h->state().eip = 0x1ffc0;
                h->state().seg[2].flags = wide ? 0x40 : 0;
                h->state().seg[2].base = wide ? 0x10000 : 0x20000;
                h->set_r(4, call ? (wide ? 0x20000 : 0xabcd0000) : sp);
                h->mem().write32(0x2fffd, 0x55fedcaa); // return word at end of page
            }
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.eip(), t.target);
            CHECK_EQ(native.eflags(), 0x8d7u);
            const u32 extra = op == 0xc2 ? 0x8003 : 0;
            CHECK_EQ(native.r(4), ret ? (wide ? 0x20000u : 0xabcd0000u) + extra : sp);
            CHECK_EQ(native.mem().read32(0x2fffd), call ? 0x55ffc5aau : 0x55fedcaau);
            CHECK_EQ(native.mem().read32(0x2fffd), interp.mem().read32(0x2fffd));
        }
    }
}

TEST(cpu_jit_cs16_near_cached_limit_and_deferred_fetch_fault) {
    for (u8 op : {0xe8, 0xe9, 0xeb, 0xc2, 0xc3}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            install_gate(*h, 13);
            h->state().seg[1].flags = 0;
            h->state().seg[1].limit = 0x1040;
            h->mem().write16(0x5000, 0x1040);
            h->bytes({0x41, op}); // inc cx; transfer to last valid byte
            if (op == 0xeb) h->emit(0x3d);
            else if (op != 0xc3) h->emit16(op == 0xc2 ? 4 : 0x3c);
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.eip(), 0x1040u);
        for (auto* h : {&native, &interp}) {
            h->state().eip = 0x1000;
            h->state().seg[1].limit = 0x103f;
            h->set_r(4, 0x5000);
            h->mem().write16(0x4ffe, 0xabcd);
        }
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(4), 0x5000u);
        CHECK_EQ(native.mem().read16(0x4ffe), 0xabcdu);
        for (auto* h : {&native, &interp}) {
            h->cpu.step(); // interpreter finishes the transfer
            CHECK_EQ(h->eip(), 0x1040u);
            CHECK(h->cpu.last_exception_vector() != 13);
            if (op == 0xe8) CHECK_EQ(h->mem().read16(0x4ffe), 0x1004u);
            h->cpu.step(); // fault on target fetch
            CHECK_EQ(h->cpu.last_exception_vector(), 13);
            CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1040u);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_cs16_near_call_dirty_retry_and_a20_alias) {
    for (bool alias : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            h->bytes({0x41, 0xe8, 0xfc, 0x00}); // inc cx; call 1100h
            h->set_r(4, alias ? 0x1004 : 0x5000);
            if (alias) {
                h->state().seg[2].base = 0x100000;
                h->cpu.drive_a20m(true);
            } else {
                h->state().cr0 |= 0x80010000u;
                h->state().cr3 = 0x8000;
                h->mem().write32(0x8000, 0x9003);
                h->mem().write32(0x9004, 0x1003);
                h->mem().write32(0x9010, 0x4003);
                CHECK_EQ(h->physical(0x1000), 0x1000u);
                CHECK_EQ(h->physical(0x4ffe), 0x4ffeu);
            }
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        const u32 addr = alias ? 0x1002 : 0x4ffe;
        CHECK_EQ(native.r(4), addr + 2);
        CHECK_EQ(native.mem().read16(addr), alias ? 0xfcu : 0u);
        for (auto* h : {&native, &interp}) {
            if (!alias) CHECK_EQ(h->mem().read32(0x9010) & 0x60, 0x20u);
            h->cpu.step();
            CHECK_EQ(h->mem().read16(addr), 0x1004u);
            CHECK_EQ(h->eip(), 0x1100u);
            if (!alias) {
                CHECK_EQ(h->mem().read32(0x9010) & 0x60, 0x60u);
                h->state().eip = 0x1000;
                h->set_r(4, 0x5000);
                h->mem().write16(addr, 0);
            }
        }
        check_cpu(native, interp);
        if (!alias) {
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.mem().read16(addr), 0x1004u);
        }
    }
}

TEST(cpu_jit_near_excludes_prefixes_and_far_transfers) {
    const std::initializer_list<u8> excluded[]{
        {0x66, 0xc9}, {0x67, 0xc9}, {0x36, 0xc9}, {0xf0, 0xc9},
        {0x66, 0xe8}, {0x67, 0xe9}, {0x66, 0xeb}, {0x66, 0xc2}, {0xf3, 0xc3},
        {0x9a}, {0xea}, {0xca}, {0xcb},
    };
    for (bool cs16 : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        u32 ip = 0x1000;
        for (auto bytes : excluded) {
            for (auto* h : {&native, &interp}) {
                h->state().seg[1].flags = cs16 ? 0 : 0xc0;
                h->set_eip(ip);
                h->bytes({0x41, 0x42});
                h->bytes(bytes);
            }
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.eip(), ip + 2);
            ip += 32;
        }
    }
}

TEST(cpu_jit_cs16_stops_before_unsupported_forms_and_faults) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x10000;
    for (u8 op : {0x66, 0x67, 0x60, 0x61, 0x8f, 0xff, 0x06, 0x07, 0x9c, 0x9d,
                  0x8d, 0x11, 0x19, 0x88, 0x8a, 0x01, 0xd9, 0x0f, 0x8b}) {
        for (auto* h : {&native, &interp}) {
            h->state().seg[1].flags = 0;
            h->set_eip(ip);
            h->bytes({0x40, 0x41, op});
            if (op == 0x8b) {
                h->bytes({0x06, 0x00, 0x30}); // mov ax,[3000h]
                h->state().seg[3].limit = 0x2fff;
                install_gate(*h, 13);
            } else if (op == 0x66 || op == 0x67) h->emit(0x40);
            else if (op == 0x8f) h->emit(0x07); // pop [bx]
            else if (op == 0xff) h->emit(0xf0); // FF /6 register encoding
            else if (op == 0x01) h->emit(0x00); // add [bx+si],ax
            else h->emit(0xc0); // LEA with a register source is invalid
        }
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.eip(), ip + 2);
        if (op == 0x66 || op == 0x67 || op == 0x8b) {
            native.cpu.step();
            interp.cpu.step();
            check_cpu(native, interp);
        }
        if (op == 0x8b) {
            CHECK_EQ(native.cpu.last_exception_vector(), 13);
            CHECK_EQ(native.mem().read32(native.r(4) + 4), ip + 2);
        }
        ip += 32;
    }
}

TEST(cpu_jit_cs16_respects_budget_mode_and_fetch_guards) {
    CpuHarness h;
    h.state().seg[1].flags = 0;
    h.bytes({0x40, 0x41, 0xf4});
    CHECK(!h.cpu.try_jit_block(4));
    CHECK(!h.cpu.try_jit_block(3));
    CHECK(!h.cpu.try_jit_block(4, 1));
    h.state().eflags |= TF;
    CHECK(!h.cpu.try_jit_block(4));
    h.state().eflags &= ~TF;
    for (auto mode : {CpuMode::real, CpuMode::virtual86}) {
        h.state().mode = mode;
        CHECK(!h.cpu.try_jit_block(4));
    }
    h.state().mode = CpuMode::protected_mode;
    h.state().seg[1].limit = 0x1000;
    CHECK(!h.cpu.try_jit_block(4));
    CHECK_EQ(h.state().instructions, 0u);
    CHECK_EQ(h.eip(), 0x1000u);
    h.state().seg[1].limit = 0xffff;
    CHECK(h.cpu.try_jit_block(4, 2));
    CHECK_EQ(h.state().cycles, 4u);
    CHECK_EQ(h.state().instructions, 2u);
    h.set_eip(0x1fff);
    h.bytes({0x40, 0x41, 0xf4});
    CHECK(!h.cpu.try_jit_block(8));
    CHECK(!h.cpu.try_jit_block(8));
    CHECK_EQ(h.eip(), 0x1fffu);
    h.cpu.step();
    CHECK_EQ(h.eip(), 0x2000u);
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

TEST(cpu_jit_cs32_byte_register_flags_and_branches) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x10100;
    for (u8 op : {0x84, 0x38, 0x3a, 0x3c, 0x80}) {
        for (u8 jcc = 0x70; jcc <= 0x7f; ++jcc, ip += 32) {
            const u8 rm = op == 0x3c ? 0 : jcc & 7;
            const u8 reg = rm ^ 4; // AL/AH, CL/CH, DL/DH, BL/BH in both orders
            for (auto* h : {&native, &interp}) {
                h->set_eip(ip);
                if (op == 0x3c) h->bytes({op, 1}); // cmp al,1
                else if (op == 0x80) h->bytes({op, u8(0xf8 | rm), 1}); // cmp r8,1
                else h->bytes({op, u8(0xc0 | (reg << 3) | rm)});
                h->bytes({jcc, 7});
            }
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            bool taken = false, sequential = false;
            const u8 mask = op == 0x84 ? 0x81 : 1;
            for (u8 value : {0, 1, 2, 0x10, 0x7f, 0x80, 0x81, 0xff}) {
                for (auto* h : {&native, &interp}) {
                    h->state().eip = ip;
                    h->state().eflags = 0x8d7;
                    h->set_r(rm & 3, 0xdeadbeef);
                    h->set_r8(rm, value);
                    h->set_r8(reg, mask);
                }
                check_native_steps(native, interp, 2);
                CHECK_EQ(native.r8(rm), value);
                CHECK_EQ(native.r8(reg), mask);
                const u32 lhs = op == 0x3a ? mask : value;
                const u32 rhs = op == 0x3a ? value : mask;
                check_flags(native, op == 0x84 ? ref_logic(lhs & rhs, 1)
                                               : ref_sub(lhs, rhs, lhs - rhs, 1), __LINE__);
                taken |= native.eip() == native.code + 7;
                sequential |= native.eip() == native.code;
            }
            if (op == 0x3c) CHECK(taken && sequential);
        }
    }
}

TEST(cpu_jit_cs32_byte_memory_addressing_and_cached_operands) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    auto compare = [&](std::initializer_list<u8> bytes, u32 addr) {
        for (auto* h : {&native, &interp}) {
            h->state().seg[2].base = 0x20000;
            h->state().seg[3].base = 0x30000;
            h->set_r(0, 0xaaaa8101);
            h->set_r(1, 4);
            h->set_r(4, 0x2020);
            h->set_r(5, 0x1030);
            h->set_eip(ip);
            h->nop();
            h->bytes(bytes);
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        for (u32 value : {0u, 1u, 0x7fu, 0x80u, 0x81u, 0xffu}) {
            const u32 data = 0xa55a000f | (value << 8);
            for (auto* h : {&native, &interp}) {
                h->state().eip = ip;
                h->state().eflags = 0x8d7;
                h->mem().write32(addr - 1, data);
            }
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.eip(), native.code - 1);
            CHECK_EQ(native.mem().read32(addr - 1), data);
        }
        ip += 32;
    };
    compare({0x84, 0x64, 0x8d, 0xef}, 0x2102f); // test [ebp+ecx*4-17],ah
    compare({0x38, 0x44, 0x24, 0xdf}, 0x21fff); // cmp [esp-33],al
    compare({0x3a, 0x24, 0x6d, 1, 0x20, 1, 0}, 0x44061); // cmp ah,[ebp*2+12001h] (DS)
    compare({0x80, 0x3c, 0xcd, 0xef, 0, 1, 0, 0x81}, 0x4010f); // cmp byte [ecx*8+100efh],81h

    for (auto* h : {&native, &interp}) {
        h->state().eip = ip - 32;
        h->mem().write8(h->code - 2, 0xff); // change only imm8 in the cached block
    }
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    check_native_steps(native, interp, 2);
    CHECK(native.flag(ZF));
}

TEST(cpu_jit_cs32_byte_read_only_page_and_fault) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[3].access = 0x90;
        h->state().seg[3].limit = 0x6fff;
        h->state().cr0 |= 0x80010000u;
        h->state().cr3 = 0x8000;
        h->mem().write32(0x8000, 0x9003);
        h->mem().write32(0x9000, 0x0003);
        h->mem().write32(0x9004, 0x1003);
        h->mem().write32(0x9010, 0x4003);
        h->mem().write32(0x9018, 0x3ff001); // read-only, last page of RAM
        h->mem().write8(0x3fffff, 0x80);
        install_gate(*h, 13);
        h->set_r(6, 0x6fff);
        h->bytes({0x3c, 0,             // cmp al,0
                  0x80, 0x3e, 1,       // cmp byte [esi],1
                  0x84, 0x46, 1,       // test [esi+1],al
                  0xf4});
        CHECK_EQ(h->physical(0x1000), 0x1000u);
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 1); // cold data TLB
    CHECK_EQ(native.eip(), 0x1002u);
    CHECK(native.flag(ZF));
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read32(0x9018) & 0x60, 0u);
        h->cpu.step(); // read the last valid byte and populate the TLB
        h->state().eip = 0x1000;
    }
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.eip(), 0x1005u);
    check_flags(native, ref_sub(0x80, 1, 0x7f, 1), __LINE__);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->cpu.last_exception_vector(), 13);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1005u);
        CHECK_EQ(h->mem().read32(0x9018) & 0x60, 0x20u);
        CHECK_EQ(h->mem().read8(0x3fffff), 0x80u);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_memory_incdec_width_flags_and_branch) {
    for (bool word : {true, false}) for (bool dec : {false, true}) {
        const u32 width = word ? 2 : 4;
        const u32 mask = word ? 0xffffu : 0xffffffffu;
        const u32 sign = (mask >> 1) + 1;
        const u32 addr = 0x24000 - width;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().seg[2].base = 0x20000;
            h->state().seg[3].base = 0x10000;
            h->set_r(5, 0xfffffff0);
            if (word) {
                h->state().seg[1].flags = 0;
                h->set_r(6, 0xaaaa4020);
                h->bytes({0xff, u8(dec ? 0x4a : 0x42), 0xee}); // [bp+si-18]
            } else {
                h->set_r(1, 0x1008);
                h->bytes({0xff, u8(dec ? 0x4c : 0x44), 0x8d, 0xec}); // [ebp+ecx*4-20]
            }
            h->bytes({0x74, 0x02}); // jz +2
        }
        CHECK(!native.cpu.try_jit_block(64));
        for (u32 value : {0u, 1u, 2u, 15u, 16u, sign - 1, sign, mask}) {
            for (u32 carry : {0u, 1u}) {
                for (auto* h : {&native, &interp}) {
                    h->state().eip = 0x1000;
                    h->state().eflags = 2 | DF | OF | ZF | carry;
                    h->mem().write8(addr - 1, 0x5a);
                    h->mem().write32(addr, value);
                    h->mem().write16(addr + width, 0xabcd);
                }
                check_native_steps(native, interp, 2);
                const u32 result = (dec ? value - 1 : value + 1) & mask;
                auto flags = dec ? ref_sub(value, 1, result, width) : ref_add(value, 1, result, width);
                flags.cf = carry != 0;
                check_flags(native, flags, __LINE__);
                CHECK(native.flag(DF));
                CHECK_EQ(native.eip(), native.code + (result ? 0 : 2));
                CHECK_EQ(native.mem().read32(addr) & mask, result);
                CHECK_EQ(native.mem().read8(addr - 1), 0x5au);
                CHECK_EQ(native.mem().read16(addr + width), 0xabcdu);
                CHECK_EQ(native.mem().read32(addr), interp.mem().read32(addr));
            }
        }
    }
}

TEST(cpu_jit_memory_incdec_dirty_retry_and_write_fault) {
    for (bool word : {true, false}) for (bool writable : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            install_gate(*h, 14);
            if (word) h->state().seg[1].flags = 0;
            h->state().cr0 |= 0x80000000u;
            h->state().cr3 = 0x8000;
            h->mem().write32(0x8000, 0x9003);
            h->mem().write32(0x9000, 0x0003);
            h->mem().write32(0x900c, writable ? 0x3003 : 0x3001);
            h->mem().write32(0x9010, 0x4003);
            h->mem().write32(0x9040, 0x10003);
            h->mem().write32(0x3000, 1);
            h->set_r(7, 0x3000);
            h->set_eip(0x10100);
            h->bytes({0x41, 0xff, u8(word ? 0x0d : 0x0f), 0x42, 0xf4}); // inc (e)cx; dec [(e)di]; inc (e)dx
            CHECK_EQ(h->physical(0x10100), 0x10100u);
            // Keep the writable translation clean. Prime the read-only one
            // with WP clear so dirtiness alone cannot authorize a write.
            CHECK_EQ(h->cpu.translate(0x3000, !writable), 0x3000u);
            h->state().cr0 |= 0x10000u;
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        for (auto* h : {&native, &interp}) {
            CHECK_EQ(h->eip(), 0x10101u);
            CHECK_EQ(h->eflags(), 2u);
            CHECK_EQ(h->mem().read32(0x3000), 1u);
            CHECK_EQ(h->mem().read32(0x900c) & 0x60, writable ? 0x20u : 0x60u);
            h->cpu.step();
            CHECK_EQ(h->r(1), 1u);
            if (writable) {
                CHECK_EQ(h->eip(), 0x10103u);
                CHECK_EQ(h->mem().read32(0x3000), 0u);
                CHECK(h->flag(ZF));
                CHECK_EQ(h->mem().read32(0x900c) & 0x60, 0x60u);
            } else {
                CHECK_EQ(h->cpu.last_exception_vector(), 14);
                CHECK_EQ(h->state().cr2, 0x3000u);
                CHECK_EQ(h->eip(), 0x1100u);
                CHECK_EQ(h->mem().read32(h->r(4)), 3u);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x10101u);
                CHECK_EQ(h->mem().read32(h->r(4) + 12) & (CF | OF | ZF | SF | AF | PF), 0u);
                CHECK_EQ(h->mem().read32(0x3000), 1u);
            }
        }
        check_cpu(native, interp);
        if (writable) {
            native.state().eip = interp.state().eip = 0x10100;
            check_native_steps(native, interp, 3);
            CHECK_EQ(native.mem().read32(0x3000), word ? 0xffffu : 0xffffffffu);
            CHECK_EQ(native.mem().read32(0x3000), interp.mem().read32(0x3000));
        }
    }
}

TEST(cpu_jit_memory_incdec_cross_page_and_segment_limit) {
    for (bool word : {true, false}) for (bool fault : {false, true}) {
        const u32 addr = fault ? 0x3100 : 0x3fff;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            install_gate(*h, 13);
            if (word) h->state().seg[1].flags = 0;
            if (fault) h->state().seg[3].limit = addr + (word ? 0 : 2);
            h->set_r(7, addr);
            h->mem().write32(addr, 0xffff);
            h->bytes({0x41, 0xff, u8(word ? 0x05 : 0x07), 0x42, 0xf4});
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        for (auto* h : {&native, &interp}) {
            CHECK_EQ(h->eip(), 0x1001u);
            CHECK_EQ(h->mem().read32(addr), 0xffffu);
            h->cpu.step();
            if (fault) {
                CHECK_EQ(h->cpu.last_exception_vector(), 13);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
                CHECK_EQ(h->mem().read32(addr), 0xffffu);
            } else {
                CHECK_EQ(h->eip(), 0x1003u);
                CHECK_EQ(h->mem().read32(addr), word ? 0u : 0x10000u);
            }
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_memory_incdec_mmio_first_instruction) {
    struct Device : MemoryDevice {
        unsigned reads = 0, writes = 0;
        u32 value = 0xffff;
        u8 read8(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
        u16 read16(u32) override { ++reads; return u16(value); }
        void write16(u32, u16 v) override { ++writes; value = v; }
        u32 read32(u32) override { ++reads; return value; }
        void write32(u32, u32 v) override { ++writes; value = v; }
    };
    for (bool word : {true, false}) {
        Device devices[2];
        unsigned index = 0;
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            if (word) h->state().seg[1].flags = 0;
            h->state().seg[3].base = 0x10000;
            h->set_r(7, 0x3000);
            h->bus.map_mmio(0x13000, 4, &devices[index++], "inc");
            h->bytes({0xff, u8(word ? 0x05 : 0x07), 0x42, 0xf4});
        }
        CHECK(!native.cpu.try_jit_block(64));
        CHECK(!native.cpu.try_jit_block(64));
        check_cpu(native, interp);
        CHECK_EQ(devices[0].reads, 0u);
        CHECK_EQ(devices[0].writes, 0u);
        native.cpu.step();
        interp.cpu.step();
        check_cpu(native, interp);
        for (auto& device : devices) {
            CHECK_EQ(device.reads, 1u);
            CHECK_EQ(device.writes, 1u);
            CHECK_EQ(device.value, word ? 0u : 0x10000u);
        }
        // Reuse the same compiled block with a plain RAM destination.
        for (auto* h : {&native, &interp}) {
            h->state().eip = 0x1000;
            h->state().seg[3].base = 0;
        }
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.mem().read32(0x3000), 1u);
    }
}

TEST(cpu_jit_memory_incdec_budget_watch_and_a20_alias) {
    for (bool word : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            if (word) h->state().seg[1].flags = 0;
            h->state().seg[3].base = 0x100000;
            h->cpu.drive_a20m(true);
            h->set_r(7, 0x1003);
            h->bytes({0x41, 0xff, u8(word ? 0x05 : 0x07), 0x42, 0xf4});
        }
        CHECK(!native.cpu.try_jit_block(64));
        CHECK(!native.cpu.try_jit_block(5));
        CHECK(!native.cpu.try_jit_block(6, 2));
        native.bus.set_write_watch(0x1000, 0x1007, [](u32, u32, int) {});
        CHECK(!native.cpu.try_jit_block(64));
        native.bus.set_write_watch(0, 0, {});
        check_native_steps(native, interp, 1);
        for (auto* h : {&native, &interp}) {
            CHECK_EQ(h->eip(), 0x1001u);
            CHECK_EQ(h->mem().read8(0x1003), 0x42u);
            h->cpu.step();
            CHECK_EQ(h->mem().read8(0x1003), 0x43u);
            h->cpu.step(); // modified INC (E)BX
            CHECK_EQ(h->r(3), 1u);
            CHECK_EQ(h->r(2), 0u);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_memory_incdec_excludes_other_encodings) {
    const std::initializer_list<u8> excluded[]{
        {0xff, 0xc0}, {0xff, 0xc8}, // register
        {0xfe, 0x00}, {0xfe, 0x08}, {0xf0, 0xff, 0x00},
        {0x66, 0xff, 0x08}, {0x67, 0xff, 0x00}, {0x26, 0xff, 0x08},
    };
    for (bool word : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        u32 ip = 0x1000;
        for (auto bytes : excluded) {
            for (auto* h : {&native, &interp}) {
                if (word) h->state().seg[1].flags = 0;
                h->set_eip(ip);
                h->set_r(0, 0x3000);
                h->set_r(3, 0x3000);
                h->bytes({0x41, 0x42});
                h->bytes(bytes);
                h->halt();
            }
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.eip(), ip + 2);
            ip += 32;
        }
    }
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

TEST(cpu_jit_current_ss_limit_fallback_preserves_prefix) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    unsigned native_faults = 0, interp_faults = 0;
    native.cpu.set_exception_hook([&](int, u32, u32, u32, u16) { ++native_faults; });
    interp.cpu.set_exception_hook([&](int, u32, u32, u32, u16) { ++interp_faults; });
    for (auto* h : {&native, &interp}) {
        install_gate(*h, 12);
        install_gate(*h, 13);
        h->set_r(4, 0x8000);
        h->set_r(5, 0x9000);
        h->bytes({
            0x40,             // inc eax
            0x89, 0x45, 0x00, // mov [ebp],eax
            0xeb, 0xfa,       // jmp 1000h
        });
        // First exercise the full block with a valid stack segment.
        run_to(*h, 96);
        CHECK_EQ(h->eip(), 0x1000u);
        CHECK_EQ(h->mem().read32(0x9000), h->r(0));
        CHECK_EQ(h->cpu.last_exception_vector(), -1);
        h->state().seg[unsigned(SegReg::ss)].limit = 0x9001; // store straddles limit
        h->mem().write32(0x9000, 0x12345678);
    }
    CHECK(native.cpu.jit_stats().instructions > 0);
    CHECK_EQ(interp.cpu.jit_stats().instructions, 0u);
    check_cpu(native, interp);
    const u32 eax = native.r(0);
    check_native_steps(native, interp, 1); // JIT stops before MOV, no replay
    CHECK_EQ(native.eip(), 0x1001u);
    CHECK_EQ(native.r(0), eax + 1);
    CHECK_EQ(native.r(4), 0x8000u);
    CHECK_EQ(native_faults, 0u);
    CHECK_EQ(interp_faults, 0u);
    const u32 flags = native.eflags();
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read32(0x9000), 0x12345678u);
        h->cpu.step(); // interpreter delivers the same precise #SS(0)
        CHECK(!h->state().shutdown);
        CHECK_EQ(h->cpu.last_exception_vector(), 12);
        CHECK_EQ(h->cpu.last_exception_error(), 0u);
        CHECK_EQ(h->eip(), 0x1100u);
        CHECK_EQ(h->r(0), eax + 1);
        CHECK_EQ(h->r(4), 0x7ff0u);
        CHECK_EQ(h->mem().read32(0x7ff0), 0u);
        CHECK_EQ(h->mem().read32(0x7ff4), 0x1001u);
        CHECK_EQ(h->mem().read32(0x7ff8), 0x08u);
        CHECK_EQ(h->mem().read32(0x7ffc), flags);
        CHECK_EQ(h->mem().read32(0x9000), 0x12345678u);
    }
    CHECK_EQ(native_faults, 1u);
    CHECK_EQ(interp_faults, 1u);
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

namespace {
void seed_mmx(CpuHarness& h) {
    auto& s = h.state();
    for (unsigned i = 0; i < 8; ++i) {
        s.mmx[i] = 0x123456789abcdef0ull ^ (0x101010101010101ull * i);
        s.fpu[i] = {i == 0 ? 9.5L : 0.0L, i != 0, u8(i == 0), 0x4002, 0x9800000000000000ull};
    }
    s.fpu_top = 3;
    s.fpu_tag = 0xfffcu;
    s.fpu_last_ip = 0x1234;
    s.fpu_last_cs = 0x08;
    s.fpu_last_op = 0x1e8;
}

void check_mmx_mode(const CpuHarness& h) {
    const auto& s = h.cpu.state();
    CHECK_EQ(s.fpu_top, 0);
    CHECK_EQ(s.fpu_tag, 0u);
    for (const auto& r : s.fpu) {
        CHECK(!r.empty);
        CHECK_EQ(r.ext80_valid, 0u);
    }
}
}

TEST(cpu_jit_mmx_movq_registers_memory_and_tags_match_interpreter) {
    constexpr u64 value = 0xFEDCBA9876543210ull;
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        seed_mmx(*h);
        h->state().seg[unsigned(SegReg::ss)].base = 0x1000;
        h->state().seg[unsigned(SegReg::ds)].base = 0x2000;
        h->set_r(5, 0x2000);
        h->set_r(1, 2);
        h->bus.write64(0x3005, value);
        h->bytes({
            0xd9, 0xe8,             // fld1, before entering MMX mode
            0x0f, 0x6f, 0x44, 0x8d, 0xfd, // movq mm0,[ebp+ecx*4-3] (SS, unaligned)
            0x0f, 0x6f, 0xf8,       // movq mm7,mm0
            0x0f, 0x7f, 0xfa,       // movq mm2,mm7
            0x0f, 0x7f, 0x15,       // movq [disp32],mm2 (DS)
        });
        h->emit32(0x1201);
        h->bytes({
            0x0f, 0x6f, 0x35,       // movq mm6,[disp32]
        });
        h->emit32(0x1201);
        h->bytes({
            0x0f, 0x6f, 0xf6,       // movq mm6,mm6
            0x0f, 0x7f, 0xf6,       // movq mm6,mm6
            0x0f, 0x77,             // EMMS interpreted
            0xd9, 0xe8,             // fld1
            0xf4,
        });
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 8);
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->state().cycles, 30u);
        CHECK_EQ(h->cpu.last_opcode(), 0x0f7fu);
        for (unsigned reg : {0u, 2u, 6u, 7u}) CHECK_EQ(h->state().mmx[reg], value);
        CHECK_EQ(h->bus.read64(0x3201), value);
        check_mmx_mode(*h);
        h->cpu.step(); // EMMS
        CHECK_EQ(h->state().fpu_tag, 0xffffu);
        for (auto& r : h->state().fpu) CHECK(r.empty);
        h->cpu.step(); // FLD1
        CHECK_EQ(h->state().fpu_top, 7);
        CHECK_EQ(h->cpu.fpu_st(0), 1.0L);
    }
    CHECK_EQ(native.cpu.jit_stats().x87, 1u);
    check_cpu(native, interp);
}

TEST(cpu_jit_mmx_movq_x87_observes_transition_in_same_block) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        seed_mmx(*h);
        h->set_r(6, 0x3400);
        h->bytes({
            0x0f, 0x6f, 0xc1, // movq mm0,mm1
            0xd9, 0x1e,       // fstp dword [esi]; TOP must already be zero
            0x40,             // inc eax
        });
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 3);
    CHECK_EQ(native.cpu.jit_stats().x87, 1u);
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->bus.read32(0x3400), std::bit_cast<u32>(9.5f));
        CHECK_EQ(h->state().fpu_top, 1);
        CHECK_EQ(h->state().fpu_tag, 0x0003u);
        CHECK_EQ(h->state().fpu_invalid, false);
    }
}

TEST(cpu_jit_mmx_movq_respects_mixed_cycle_and_instruction_limits) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        seed_mmx(*h);
        h->cpu.set_tsc_mhz(233);
        h->bytes({0x40, 0x0f, 0x6f, 0xc1, 0x0f, 0x7f, 0xc2});
        h->halt(); // inc eax; movq mm0,mm1; movq mm2,mm0
    }
    CHECK(!native.cpu.try_jit_block(64));
    CHECK(!native.cpu.try_jit_block(9));
    CHECK(!native.cpu.try_jit_block(10, 2));
    check_cpu(native, interp);
    CHECK_EQ(native.cpu.jit_stats().instructions, 0u);
    CHECK(native.cpu.try_jit_block(10, 3));
    for (int i = 0; i < 3; ++i) interp.cpu.step();
    CHECK_EQ(native.cpu.jit_stats().instructions, 3u);
    CHECK_EQ(native.state().cycles, 10u);
    CHECK_EQ(native.state().eip, 0x1007u);
    CHECK_EQ(native.cpu.current_instruction_ip(), 0x1004u);
    CHECK_EQ(native.cpu.last_opcode(), 0x0f7fu);
    CHECK_EQ(native.cpu.jit_stats().x87, 0u);
    check_cpu(native, interp);
}

TEST(cpu_jit_mmx_movq_cross_page_failure_and_restart) {
    constexpr u64 value = 0x10203040A1B2C3D4ull;
    for (bool store : {false, true}) for (bool prefix : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        const u32 fault_ip = 0x1000 + (prefix ? 4 : 0);
        for (auto* h : {&native, &interp}) {
            seed_mmx(*h);
            h->state().mmx[0] = value;
            h->state().cr0 |= 0x80010000u; // paging and supervisor write protect
            h->state().cr3 = 0x8000;
            h->mem().write32(0x8000, 0x9003); // page directory
            h->mem().write32(0x9000, 0x0003); // GDT/IDT
            h->mem().write32(0x9004, 0x1003); // code/handler
            h->mem().write32(0x9010, 0x4003); // exception stack
            h->mem().write32(0x9014, 0x5003); // first data fragment
            install_gate(*h, 14);
            h->set_r(6, 0x5ffc);
            h->mem().write32(0x5ffc, 0x89abcdef);
            h->mem().write32(0x6000, 0x76543210);
            if (prefix) h->bytes({0x40, 0x0f, 0x6f, 0xd0}); // inc eax; movq mm2,mm0
            h->bytes({0x0f, u8(store ? 0x7f : 0x6f), 0x06, 0x90});
            h->halt();
            h->set_eip(0x1100);
            h->bytes({0x83, 0xc4, 0x04, 0xcf}); // add esp,4; iret
            h->set_eip(0x1000);
            CHECK_EQ(h->cpu.translate(0x1000, false), 0x1000u);
            CHECK_EQ(h->cpu.translate(0x5ffc, store), 0x5ffcu);
        }
        CHECK(!native.cpu.try_jit_block(64));
        if (prefix) {
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.state().cycles, 6u);
            CHECK_EQ(native.cpu.last_opcode(), 0x0f6fu);
        } else {
            CHECK(!native.cpu.try_jit_block(64));
            CHECK_EQ(native.cpu.jit_stats().instructions, 0u);
            check_cpu(native, interp);
        }
        CHECK_EQ(native.eip(), fault_ip);
        CHECK_EQ(native.mem().read32(0x5ffc), 0x89abcdefu); // no native half-store
        CHECK_EQ(native.cpu.jit_stats().x87, 0u);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->cpu.last_exception_vector(), 14);
            CHECK_EQ(h->state().cr2, 0x6000u);
            CHECK_EQ(h->eip(), 0x1100u);
            CHECK_EQ(h->mem().read32(h->r(4) + 4), fault_ip);
            CHECK_EQ(h->mem().read32(0x5ffc), store ? u32(value) : 0x89abcdefu);
            CHECK_EQ(h->state().mmx[0], value);
            CHECK_EQ(h->state().fpu_tag, prefix ? 0u : 0xfffcu);
        }
        check_cpu(native, interp);
        for (auto* h : {&native, &interp}) {
            h->mem().write32(0x9018, 0x6003); // map second fragment
            h->cpu.invalidate_tlb_page(0x6000);
            h->cpu.step(); // add esp,4
            h->cpu.step(); // iret
            CHECK_EQ(h->eip(), fault_ip);
            h->cpu.step(); // restarted MOVQ
            CHECK_EQ(h->eip(), fault_ip + 3);
            CHECK_EQ(h->mem().read64(0x5ffc), store ? value : 0x7654321089abcdefull);
            CHECK_EQ(h->state().mmx[0], store ? value : 0x7654321089abcdefull);
            check_mmx_mode(*h);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_mmx_movq_store_respects_dirty_and_write_protection) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        seed_mmx(*h);
        h->state().cr0 |= 0x80010000u;
        h->state().cr3 = 0x8000;
        h->mem().write32(0x8000, 0x9003);
        h->mem().write32(0x9000, 0x0003); // GDT/IDT
        h->mem().write32(0x9004, 0x1003); // code
        h->mem().write32(0x900c, 0x3003); // data
        h->mem().write32(0x9010, 0x4003); // stack
        install_gate(*h, 14);
        h->set_r(6, 0x3000);
        h->bytes({0x0f, 0x7f, 0x06, 0x90}); // movq [esi],mm0; nop
        h->halt();
        CHECK_EQ(h->cpu.translate(0x1000, false), 0x1000u);
        CHECK_EQ(h->cpu.translate(0x3000, false), 0x3000u);
    }
    CHECK(!native.cpu.try_jit_block(64));
    CHECK(!native.cpu.try_jit_block(64)); // must not promote a clean TLB entry
    check_cpu(native, interp);
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read64(0x3000), 0u);
        CHECK(!(h->mem().read32(0x900c) & 0x40));
        h->cpu.step(); // interpreter fills dirty bit
        h->cpu.step();
        CHECK(h->mem().read32(0x900c) & 0x40);
        seed_mmx(*h);
        h->state().mmx[0] = 0xF1E2D3C4B5A69788ull;
        h->state().eip = 0x1000;
    }
    check_native_steps(native, interp, 2); // cached translation now permits native access
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read64(0x3000), 0xF1E2D3C4B5A69788ull);
        check_mmx_mode(*h);
        h->state().eip = 0x1000;
        seed_mmx(*h);
        h->mem().write32(0x900c, 0x3001);
        h->cpu.invalidate_tlb_page(0x3000);
        CHECK_EQ(h->cpu.translate(0x3000, false), 0x3000u);
    }
    CHECK(!native.cpu.try_jit_block(128));
    check_cpu(native, interp);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->cpu.last_exception_vector(), 14);
        CHECK_EQ(h->state().cr2, 0x3000u);
        CHECK_EQ(h->eip(), 0x1100u);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1000u);
        CHECK_EQ(h->mem().read64(0x3000), 0xF1E2D3C4B5A69788ull);
        CHECK_EQ(h->state().fpu_tag, 0xfffcu);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_mmx_movq_second_half_segment_fault_preserves_order) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        seed_mmx(*h);
        h->state().seg[unsigned(SegReg::ds)].limit = 0x3003;
        install_gate(*h, 13);
        h->set_r(6, 0x3000);
        h->bytes({0x40, 0x0f, 0x7f, 0x06, 0x90}); // inc eax; movq [esi],mm0; nop
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.eip(), 0x1001u);
    CHECK_EQ(native.mem().read64(0x3000), 0u);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->cpu.last_exception_vector(), 13);
        CHECK_EQ(h->eip(), 0x1100u);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
        CHECK_EQ(h->mem().read64(0x3000), u64(u32(h->state().mmx[0])));
        CHECK_EQ(h->state().fpu_tag, 0xfffcu);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_mmx_movq_guarded_store_rejects_a20_code_alias) {
    constexpr u64 value = 0x909090909090904aull;
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        seed_mmx(*h);
        h->state().mmx[0] = value;
        h->bytes({0x40, 0x0f, 0x7f, 0x07, 0x42, 0x90});
        h->halt();
        h->cpu.drive_a20m(true);
        h->set_r(7, 0x101004); // aliases the next instruction
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.eip(), 0x1001u);
    CHECK_EQ(native.mem().read8(0x1004), 0x42u);
    CHECK_EQ(native.state().fpu_tag, 0xfffcu);
    for (auto* h : {&native, &interp}) {
        h->cpu.step(); // store changes inc edx to dec edx
        CHECK_EQ(h->mem().read64(0x1004), value);
        check_mmx_mode(*h);
        h->cpu.step();
        CHECK_EQ(h->r(2), 0xffffffffu);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_mmx_movq_rechecks_cr0_and_defers_prefixes) {
    for (u32 cr0 : {4u, 8u, 12u}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            seed_mmx(*h);
            install_gate(*h, (cr0 & 4) ? 6 : 7);
            h->set_r(6, 0x3000);
            h->mem().write64(0x3000, 0x89abcdef01234567ull);
            h->bytes({0x0f, 0x6f, 0x06, 0x90}); // movq mm0,[esi]; nop
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 2);
        for (auto* h : {&native, &interp}) {
            seed_mmx(*h);
            h->state().eip = 0x1000;
            h->state().cr0 |= cr0;
            h->state().seg[unsigned(SegReg::ds)].limit = 0x100;
        }
        CHECK(!native.cpu.try_jit_block(128));
        check_cpu(native, interp);
        for (auto* h : {&native, &interp}) {
            h->cpu.step(); // MMX fault takes priority over invalid DS access
            CHECK_EQ(h->cpu.last_exception_vector(), (cr0 & 4) ? 6 : 7);
            CHECK_EQ(h->eip(), 0x1100u);
            CHECK_EQ(h->mem().read32(h->r(4)), 0x1000u);
            CHECK_EQ(h->state().fpu_tag, 0xfffcu);
            CHECK_EQ(h->state().mmx[0], 0x123456789abcdef0ull);
        }
        check_cpu(native, interp);
    }
    for (u8 prefix : {u8(0xf0), u8(0x66), u8(0x67), u8(0xf2), u8(0xf3), u8(0x3e)}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            seed_mmx(*h);
            install_gate(*h, 6);
            h->bytes({prefix, 0x0f, 0x6f, 0xc1, 0x90});
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(64));
        CHECK(!native.cpu.try_jit_block(64));
        CHECK_EQ(native.cpu.jit_stats().instructions, 0u);
        check_cpu(native, interp);
        for (auto* h : {&native, &interp}) h->cpu.step();
        check_cpu(native, interp);
        if (prefix == 0xf0) CHECK_EQ(native.cpu.last_exception_vector(), 6);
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

TEST(cpu_jit_x87_memory_span_fault_after_warm_prefix) {
    constexpr u32 operand = 0x9000;
    constexpr u64 sentinel = 0xaabbccdddeadbeefull;
    for (bool use_ss : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        const auto seg = unsigned(use_ss ? SegReg::ss : SegReg::ds);
        const int vector = use_ss ? 12 : 13;
        for (auto* h : {&native, &interp}) {
            install_gate(*h, vector);
            h->state().seg[seg].limit = operand + 7;
            h->set_r(use_ss ? 5 : 6, operand);
            h->bytes({0xd9, 0xe8}); // fld1, the retired prefix
            if (use_ss) h->bytes({0xdd, 0x5d, 0}); // fstp qword [ebp]
            else h->bytes({0xdd, 0x1e});          // fstp qword [esi]
            h->emit(0x40); // inc eax
            h->emit(0xeb); h->emit(u8(0x1000 - (h->code + 1))); // jmp 1000h
            h->bus.write64(operand, sentinel);
        }
        CHECK(!native.cpu.try_jit_block(64)); // first visit
        check_native_steps(native, interp, 4);
        CHECK_EQ(native.eip(), 0x1000u);
        CHECK_EQ(native.cpu.jit_stats().x87, 2u);
        CHECK_EQ(native.bus.read64(operand), std::bit_cast<u64>(1.0));
        // The block is already translated. Only its final data byte is
        // now out of bounds, so the check must use the live segment cache.
        for (auto* h : {&native, &interp}) {
            h->state().seg[seg].limit = operand + 6;
            h->bus.write64(operand, sentinel);
        }
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1002u);
        CHECK_EQ(native.cpu.jit_stats().x87, 3u);
        CHECK_EQ(native.state().fpu_tag, 0x3fffu);
        for (auto* h : {&native, &interp}) {
            h->cpu.step(); // fallback at the rejected FSTP, no partial write or pop
            CHECK_EQ(h->cpu.last_exception_vector(), vector);
            CHECK_EQ(h->eip(), 0x1100u);
            CHECK_EQ(h->bus.read32(h->r(4) + 4), 0x1002u);
            CHECK_EQ(h->state().fpu_last_ip, 0x1000u);
            CHECK_EQ(h->state().fpu_last_op, 0x1e8u);
            CHECK_EQ(h->state().fpu_top, 7);
            CHECK_EQ(h->state().fpu_tag, 0x3fffu);
            CHECK(h->cpu.fpu_st(0) == 1.0L);
            CHECK_EQ(h->bus.read64(operand), sentinel);
        }
        check_cpu(native, interp);
        CHECK_EQ(native.cpu.last_exception_error(), interp.cpu.last_exception_error());
    }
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

TEST(cpu_jit_ss_page_stack_ds_and_x87) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.set_tsc_mhz(233);
        h->state().seg[2].base = 0x20000;
        h->state().seg[3].base = 0x10000;
        h->set_r(0, 0x12345678);
        h->set_r(3, 0xabcdef01);
        h->set_r(4, 0x5208);
        h->set_r(5, 0x5210);
        h->set_r(7, 0x5200);
        h->state().cr0 |= 0x80010000u;
        h->state().cr3 = 0x8000;
        h->mem().write32(0x8000, 0x9003);
        h->mem().write32(0x9004, 0x1003);
        h->mem().write32(0x9054, 0x15001); // DS, read-only
        h->mem().write32(0x9094, 0x35003); // SS, non-identity mapping
        CHECK_EQ(h->physical(0x1000), 0x1000u);
        CHECK_EQ(h->physical(0x15200), 0x15200u);
        CHECK_EQ(h->cpu.translate(0x25200, true), 0x35200u);
        h->mem().write32(0x15200, std::bit_cast<u32>(1.25f));
        h->bytes({0x50, 0x53,       // push eax; push ebx
                  0x8b, 0x37,       // mov esi,[edi] via DS
                  0xd9, 0x07,       // fld dword [edi]
                  0xdd, 0x5d, 0,    // fstp qword [ebp] via SS
                  0x8b, 0x04, 0x24, // mov eax,[esp]
                  0x59, 0x5a, 0xf4}); // pop ecx; pop edx
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 8);
    CHECK_EQ(native.r(0), 0xabcdef01u);
    CHECK_EQ(native.r(1), 0xabcdef01u);
    CHECK_EQ(native.r(2), 0x12345678u);
    CHECK_EQ(native.r(4), 0x5208u);
    CHECK_EQ(native.r(6), std::bit_cast<u32>(1.25f));
    for (u32 addr = 0x35200; addr < 0x35218; ++addr)
        CHECK_EQ(native.mem().read8(addr), interp.mem().read8(addr));
}

TEST(cpu_jit_ss_page_remap_dirty_retry_and_write_protect) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        install_gate(*h, 14);
        h->state().cr0 |= 0x80000000u;
        h->state().cr3 = 0x8000;
        h->mem().write32(0x8000, 0x9003);
        h->mem().write32(0x9000, 0x0003); // GDT and IDT
        h->mem().write32(0x9004, 0x1003);
        h->mem().write32(0x9010, 0x4003); // exception frame
        h->set_r(5, 0x3000);
        h->set_r(3, 0x12345678);
        h->bytes({0x8b, 0x45, 0,    // mov eax,[ebp]
                  0x89, 0x5d, 4,    // mov [ebp+4],ebx
                  0x8b, 0x4d, 4,    // mov ecx,[ebp+4]
                  0xf4});
        CHECK_EQ(h->physical(0x1000), 0x1000u);
    }
    CHECK(!native.cpu.try_jit_block(64));
    // Reuse the same compiled code. Only the first mapping starts writable
    // and dirty. The last one is dirty from a supervisor write with WP clear.
    for (u32 pte : {0x3003u, 0x6003u, 0x6001u}) {
        const u32 phys = pte & ~0xfffu;
        const bool clean = pte == 0x6003;
        const bool fault = pte == 0x6001;
        for (auto* h : {&native, &interp}) {
            h->state().eip = 0x1000;
            h->state().cr0 &= ~0x10000u;
            h->mem().write32(0x900c, pte);
            h->cpu.invalidate_tlb_page(0x3000);
            CHECK_EQ(h->cpu.translate(0x3000, !clean), phys);
            h->state().cr0 |= 0x10000u;
            h->mem().write32(phys, pte);
            h->mem().write32(phys + 4, 0xabcdef01);
        }
        check_native_steps(native, interp, clean || fault ? 1 : 3);
        CHECK_EQ(native.r(0), pte);
        if (clean || fault) {
            for (auto* h : {&native, &interp}) {
                CHECK_EQ(h->eip(), 0x1003u);
                CHECK_EQ(h->mem().read32(phys + 4), 0xabcdef01u);
                CHECK_EQ(h->mem().read32(0x900c) & 0x40u, clean ? 0u : 0x40u);
                h->cpu.step();
                if (fault) {
                    CHECK_EQ(h->cpu.last_exception_vector(), 14);
                    CHECK_EQ(h->state().cr2, 0x3004u);
                    CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1003u);
                } else {
                    CHECK_EQ(h->eip(), 0x1006u);
                    CHECK(h->mem().read32(0x900c) & 0x40u);
                }
            }
            check_cpu(native, interp);
        }
        CHECK_EQ(native.mem().read32(phys + 4), fault ? 0xabcdef01u : 0x12345678u);
        CHECK_EQ(native.mem().read32(phys + 4), interp.mem().read32(phys + 4));
    }
}

TEST(cpu_jit_ss_page_rechecks_full_operand) {
    for (bool fault : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            install_gate(*h, 12);
            const u32 addr = fault ? 0x5ff0 : 0x5ffc;
            if (fault) h->state().seg[2].limit = addr + 3;
            h->set_r(5, addr);
            h->mem().write32(addr, 1);
            h->mem().write32(addr + 4, 0x3ff00000);
            h->bytes({0x8b, 0x45, 0,   // mov eax,[ebp] fits
                      0xdd, 0x45, 0,   // fld qword [ebp] exceeds SS or page
                      0xf4});
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.r(0), 1u);
        CHECK_EQ(native.eip(), 0x1003u);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            if (fault) {
                CHECK_EQ(h->cpu.last_exception_vector(), 12);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1003u);
            } else {
                CHECK_EQ(h->eip(), 0x1006u);
                CHECK_EQ(h->state().fpu_top, 7);
            }
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_ss_page_second_push_a20_code_alias) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.drive_a20m(true);
        h->set_r(0, 0x12345678);
        h->set_r(3, 0x9090904a);
        h->set_r(4, 0x10100b);
        h->bytes({0x50, 0x53, 0x41, 0x42, 0xf4}); // push eax; push ebx; inc ecx; inc edx
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.r(4), 0x101007u);
    CHECK_EQ(native.eip(), 0x1001u);
    CHECK_EQ(native.mem().read32(0x1007), 0x12345678u);
    CHECK_EQ(native.mem().read8(0x1003), 0x42u);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->mem().read32(0x1003), 0x9090904au);
        h->cpu.step();
        h->cpu.step(); // dec edx after self-modification
        CHECK_EQ(h->r(2), 0xffffffffu);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_ss_page_linear_boundary_to_device) {
    struct Device : MemoryDevice {
        unsigned reads = 0;
        u8 read8(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
        u32 read32(u32) override { ++reads; return 0x89abcdef; }
    } devices[2];
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    unsigned index = 0;
    for (auto* h : {&native, &interp}) {
        // Offsets share a page, but SS.base puts them in different linear pages.
        h->state().seg[2].base = 0x10001;
        h->set_r(5, 0xfffb);
        h->mem().write32(0x1fffc, 0x12345678);
        h->bus.map_mmio(0x20000, 4, &devices[index++], "SS boundary");
        h->bytes({0x8b, 0x45, 0, 0x8b, 0x5d, 4, 0xf4}); // mov eax,[ebp]; mov ebx,[ebp+4]
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.r(0), 0x12345678u);
    CHECK_EQ(native.eip(), 0x1003u);
    for (auto& device : devices) CHECK_EQ(device.reads, 0u);
    for (auto* h : {&native, &interp}) h->cpu.step();
    for (auto& device : devices) CHECK_EQ(device.reads, 1u);
    CHECK_EQ(native.r(3), 0x89abcdefu);
    check_cpu(native, interp);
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

TEST(cpu_jit_near_indirect_targets_are_live_and_end_blocks) {
    struct Operand {
        u8 modrm; // excluding the group-5 extension
        std::initializer_list<u8> tail;
        i32 source_disp;
    };
    const Operand forms[] = {
        {0xc4, {}, 0},           // ESP
        {0xc7, {}, 0},           // EDI
        {0x04, {0x24}, 0},       // [ESP]
        {0x44, {0x24, 0xfc}, -4}, // [ESP-4], overlaps the return address
        {0x44, {0x8c, 0xf8}, 4}, // [ESP+ECX*4-8], ECX=3
    };
    for (bool call : {true, false}) {
        for (const auto& form : forms) {
            CpuHarness native, interp;
            interp.cpu.set_jit_enabled(false);
            const u32 return_ip = 0x1003 + u32(form.tail.size());
            for (auto* h : {&native, &interp}) {
                auto& ss = h->state().seg[unsigned(SegReg::ss)];
                ss.base = 0x2000;
                if (!call) ss.flags &= ~0x40u; // JMP does not require stack32
                h->state().eflags |= CF | PF | AF | ZF | SF | OF;
                h->set_r(1, 3);
                h->bytes({0x90, 0xff, u8(form.modrm | (call ? 0x10 : 0x20))});
                h->bytes(form.tail);
                h->bytes({0x43, 0x90}); // must never enter the block
            }
            CHECK(!native.cpu.try_jit_block(64)); // cache the first visit
            for (u32 visit = 0; visit < 2; ++visit) {
                const u32 sp = 0x6100 + 0x100 * visit;
                const u32 stack = 0x2000 + sp - 4;
                const u32 source = 0x2000 + sp + form.source_disp;
                const u32 target = form.modrm == 0xc4 ? sp : 0x1100 + 0x100 * visit;
                const u32 old_stack = source == stack ? target : 0xabcdef01;
                for (auto* h : {&native, &interp}) {
                    h->state().eip = 0x1000;
                    h->set_r(4, sp);
                    h->set_r(7, target);
                    h->mem().write32(stack, old_stack);
                    h->mem().write32(source, target);
                }
                const u64 cycles = native.state().cycles;
                const u64 instructions = native.state().instructions;
                const u32 flags = native.eflags();
                CHECK(!native.cpu.try_jit_block(cycles + 3));
                CHECK(!native.cpu.try_jit_block(cycles + 4, instructions + 1));
                check_cpu(native, interp);
                check_native_steps(native, interp, 2);
                CHECK_EQ(native.eip(), target);
                CHECK_EQ(native.r(4), call ? sp - 4 : sp);
                CHECK_EQ(native.mem().read32(stack), call ? return_ip : old_stack);
                CHECK_EQ(native.mem().read32(stack), interp.mem().read32(stack));
                CHECK_EQ(native.r(3), 0u);
                CHECK_EQ(native.eflags(), flags);
                CHECK_EQ(native.cpu.last_opcode(), 0xffu);
                CHECK_EQ(native.cpu.current_instruction_ip(), 0x1001u);
            }
        }
    }
}

TEST(cpu_jit_near_indirect_call_checks_target_and_stack_tlb) {
    for (bool target_fault : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().cr0 |= 0x80010000u;
            h->state().cr3 = 0x8000;
            h->mem().write32(0x8000, 0x9003);
            h->mem().write32(0x9000, 0x0003); // GDT, IDT
            h->mem().write32(0x9004, 0x1003); // code
            h->mem().write32(0x900c, 0x3003); // target operand
            h->mem().write32(0x9010, 0x4003); // stack
            install_gate(*h, 14);
            h->set_r(7, 0x3000);
            h->mem().write32(0x3000, 0x1200);
            h->bytes({0x40, 0xff, 0x17, 0xeb, 0xfb}); // inc eax; call [edi]; jmp 1000h
            h->mem().write8(0x1200, 0xc3); // ret
            run_to(*h, 96);
            CHECK_EQ(h->eip(), 0x1000u);
            h->mem().write32(0x4ffc, 0x12345678);
            if (target_fault) {
                h->mem().write32(0x900c, 0);
                h->cpu.invalidate_tlb_page(0x3000);
            } else {
                h->mem().write32(0x9010, 0x4003);
                h->cpu.invalidate_tlb_page(0x4000);
                CHECK_EQ(h->physical(0x4ffc), 0x4ffcu);
                CHECK(!(h->mem().read32(0x9010) & 0x40));
            }
        }
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(4), 0x5000u);
        CHECK_EQ(native.mem().read32(0x4ffc), 0x12345678u);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            if (target_fault) {
                CHECK_EQ(h->cpu.last_exception_vector(), 14);
                CHECK_EQ(h->state().cr2, 0x3000u);
                CHECK_EQ(h->eip(), 0x1100u);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
            } else {
                CHECK_EQ(h->eip(), 0x1200u);
                CHECK_EQ(h->r(4), 0x4ffcu);
                CHECK_EQ(h->mem().read32(0x4ffc), 0x1003u);
                CHECK(h->mem().read32(0x9010) & 0x40);
            }
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_near_indirect_rejects_page_crossing_and_segment_limit) {
    for (bool call : {true, false}) {
        for (bool target_fault : {true, false}) {
            CpuHarness native, interp;
            interp.cpu.set_jit_enabled(false);
            const u32 source = target_fault ? 0x3000 : 0x3ffe;
            for (auto* h : {&native, &interp}) {
                install_gate(*h, 13);
                h->set_r(7, source);
                h->mem().write32(source, 0x1200);
                h->mem().write32(0x4ffc, 0x12345678);
                if (target_fault) h->state().seg[unsigned(SegReg::ds)].limit = 0x3002;
                h->bytes({0x40, 0xff, u8(call ? 0x17 : 0x27), 0x90});
            }
            CHECK(!native.cpu.try_jit_block(64));
            check_native_steps(native, interp, 1);
            CHECK_EQ(native.eip(), 0x1001u);
            CHECK_EQ(native.r(4), 0x5000u);
            CHECK_EQ(native.mem().read32(0x4ffc), 0x12345678u);
            for (auto* h : {&native, &interp}) {
                h->cpu.step();
                if (target_fault) {
                    CHECK_EQ(h->cpu.last_exception_vector(), 13);
                    CHECK_EQ(h->eip(), 0x1100u);
                    CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
                } else {
                    CHECK_EQ(h->eip(), 0x1200u);
                    CHECK_EQ(h->r(4), call ? 0x4ffcu : 0x5000u);
                    CHECK_EQ(h->mem().read32(0x4ffc), call ? 0x1003u : 0x12345678u);
                }
            }
            check_cpu(native, interp);
        }
    }
}

TEST(cpu_jit_near_indirect_call_rejects_stack_crossing_and_a20_code_alias) {
    for (bool alias : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        const u32 sp = alias ? 0x101005 : 0x5002;
        const u32 destination = alias ? 0x1001 : sp - 4;
        for (auto* h : {&native, &interp}) {
            h->cpu.drive_a20m(alias);
            h->set_r(4, sp);
            h->set_r(7, 0x3000);
            h->mem().write32(0x3000, 0x1200);
            h->bytes({0x40, 0xff, 0x17, 0x90, 0x90}); // inc eax; call [edi]; nop; nop
            if (!alias) h->mem().write32(destination, 0x12345678);
        }
        const u32 unchanged = native.mem().read32(destination);
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(4), sp);
        CHECK_EQ(native.mem().read32(destination), unchanged);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->eip(), 0x1200u);
            CHECK_EQ(h->r(4), sp - 4);
            CHECK_EQ(h->mem().read32(destination), 0x1003u);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_near_indirect_call_rejects_stack_permissions_and_narrow_stack) {
    for (bool narrow : {true, false}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        const u32 sp = narrow ? 0x39006000 : 0x6000;
        for (auto* h : {&native, &interp}) {
            auto& ss = h->state().seg[unsigned(SegReg::ss)];
            if (narrow) {
                ss.flags &= ~0x40u;
                ss.limit = 0xffff;
            } else {
                ss.access &= ~2u; // non-writable segment
            }
            h->set_r(4, sp);
            h->set_r(7, 0x1200);
            h->mem().write32(0x5ffc, 0x12345678);
            h->bytes({0x40, 0xff, 0xd7, 0x90}); // inc eax; call edi; nop
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.r(4), sp);
        CHECK_EQ(native.mem().read32(0x5ffc), 0x12345678u);
        for (auto* h : {&native, &interp}) {
            // Repair the access right before retry, avoiding an exception on
            // the same non-writable stack.
            h->state().seg[unsigned(SegReg::ss)].access |= 2u;
            h->cpu.step();
            CHECK_EQ(h->eip(), 0x1200u);
            CHECK_EQ(h->r(4), sp - 4);
            CHECK_EQ(h->mem().read32(0x5ffc), 0x1003u);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_near_indirect_mmio_reads_and_writes_fall_back_once) {
    struct Device : MemoryDevice {
        u32 value = 0x1100;
        unsigned reads = 0, writes = 0;
        u8 read8(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
        u32 read32(u32) override { ++reads; return value; }
        void write32(u32, u32 v) override { ++writes; value = v; }
    };
    for (bool call : {true, false}) {
        for (bool mmio_target : {true, false}) {
            Device targets[2], stacks[2];
            CpuHarness native, interp;
            interp.cpu.set_jit_enabled(false);
            unsigned index = 0;
            for (auto* h : {&native, &interp}) {
                h->set_r(4, 0x26004);
                h->set_r(7, 0x16000);
                h->mem().write32(0x16000, 0x1200);
                h->bytes({0x40, 0xff, u8(call ? 0x17 : 0x27), 0x90});
                if (mmio_target) h->bus.map_mmio(0x16000, 4, &targets[index], "indirect target");
                h->bus.map_mmio(0x26000, 4, &stacks[index++], "return stack");
            }
            CHECK(!native.cpu.try_jit_block(64));
            const bool fallback = mmio_target || call;
            check_native_steps(native, interp, fallback ? 1 : 2);
            CHECK_EQ(native.r(4), 0x26004u);
            CHECK_EQ(targets[0].reads, 0u);
            CHECK_EQ(stacks[0].writes, 0u);
            if (fallback) {
                CHECK_EQ(native.eip(), 0x1001u);
                CHECK_EQ(stacks[0].reads, 0u);
                for (auto* h : {&native, &interp}) h->cpu.step();
            }
            check_cpu(native, interp);
            CHECK_EQ(native.eip(), mmio_target ? 0x1100u : 0x1200u);
            CHECK_EQ(native.r(4), call ? 0x26000u : 0x26004u);
            for (unsigned i = 0; i < 2; ++i) {
                CHECK_EQ(targets[i].reads, mmio_target ? 1u : 0u);
                CHECK_EQ(targets[i].writes, 0u);
                CHECK_EQ(stacks[i].reads, 0u);
                CHECK_EQ(stacks[i].writes, call ? 1u : 0u);
                if (call) CHECK_EQ(stacks[i].value, 0x1003u);
            }
        }
    }
}

TEST(cpu_jit_near_indirect_far_and_prefixed_forms_remain_interpreted) {
    const std::initializer_list<u8> forms[] = {
        {0xff, 0x1f},       // far CALL [EDI]
        {0xff, 0x2f},       // far JMP [EDI]
        {0x66, 0xff, 0xd4}, // CALL SP
        {0x66, 0xff, 0xe4}, // JMP SP
        {0x67, 0xff, 0x17}, // CALL [BX] in 32-bit code
        {0x67, 0xff, 0x27}, // JMP [BX] in 32-bit code
    };
    for (auto form : forms) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->set_r(3, 0x3000);
            h->set_r(4, 0x6000);
            h->set_r(7, 0x3000);
            h->mem().write32(0x3000, 0x1200);
            h->mem().write16(0x3004, 0x08);
            h->nop();
            h->bytes(form);
            h->halt();
        }
        CHECK(!native.cpu.try_jit_block(64));
        CHECK(!native.cpu.try_jit_block(64));
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            h->cpu.step();
        }
        check_cpu(native, interp);
        CHECK_EQ(native.cpu.jit_stats().instructions, 0u);
    }
    for (bool call : {true, false}) {
        CpuHarness single;
        single.bytes({0xff, u8(call ? 0xd4 : 0xe4), 0x90});
        CHECK(!single.cpu.try_jit_block(64));
        CHECK(!single.cpu.try_jit_block(64));
        CHECK_EQ(single.cpu.jit_stats().instructions, 0u);

        CpuHarness h;
        h.state().seg[unsigned(SegReg::cs)].flags &= ~0x40u;
        h.set_r(4, 0x6000);
        h.bytes({0x90, 0xff, u8(call ? 0xd4 : 0xe4)});
        CHECK(!h.cpu.try_jit_block(64));
        CHECK(!h.cpu.try_jit_block(64));
        h.cpu.step();
        h.cpu.step();
        CHECK_EQ(h.eip(), 0x6000u);
        CHECK_EQ(h.r(4), call ? 0x5ffeu : 0x6000u);
        CHECK_EQ(h.cpu.jit_stats().instructions, 0u);
    }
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
            else {
                CHECK_EQ(h->cpu.last_exception_error(), 0u);
                CHECK_EQ(h->mem().read32(h->r(4)), 0u);
            }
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
TEST(cpu_jit_x87_single_trig_fallback) {
    for (u8 modrm : {0xfe, 0xff}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->bus.write64(0x3000, 0x8000000000000000ull);
            h->bus.write16(0x3008, 0x403e); // 2^63
            h->bus.write64(0x3010, 0xffffffffffffffffull);
            h->bus.write16(0x3018, 0x403d); // 2^63 - 0.5
            for (u32 addr : {0x3000u, 0x3010u}) {
                h->bytes({0xdb, 0x2d}); h->emit32(addr); // interpreted FLD m80real
                h->bytes({0xd9, 0xe0, 0x90, 0xd9, modrm}); // native FCHS; NOP; fallback FSIN/FCOS
                h->bytes({0xdf, 0xe0, 0xdd, 0xd8}); // FNSTSW AX; FSTP ST0
            }
        }
        for (bool outside : {true, false}) {
            for (auto* h : {&native, &interp}) h->cpu.step();
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            check_native_steps(native, interp, 2); // FCHS and NOP, exact operand intact
            CHECK_EQ(native.state().fpu[7].ext80_sign_exp, outside ? 0xc03eu : 0xc03du);
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            for (auto* h : {&native, &interp}) {
                h->cpu.step(); // FSIN/FCOS must execute in the interpreter
                h->cpu.step(); // FNSTSW AX
                CHECK_EQ(h->r16(0), outside ? 0x3c00u : 0x3800u);
                CHECK_EQ(h->state().fpu[7].ext80_valid, outside ? 1u : 0u);
                h->cpu.step(); // FSTP ST0
            }
            check_cpu(native, interp);
        }
        CHECK_EQ(native.cpu.jit_stats().x87, 2u);
        CHECK_EQ(interp.cpu.jit_stats().x87, 0u);
    }
}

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

TEST(cpu_jit_x87_fxam_mixed_execution) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->bus.write64(0x3000, 0xffffffffffffffffull);
        h->bus.write16(0x3008, 0x7ffe); // finite m80real beyond the double range
        h->bus.write64(0x3010, 0x0000000000000001ull); // smallest subnormal double
        h->bus.write64(0x3020, std::bit_cast<u64>(1.0));
        h->bytes({0xdb, 0x2d}); h->emit32(0x3000); // interpreted FLD m80real
        h->bytes({0xd9, 0xe0, 0xd9, 0xc0}); // native FCHS; FLD ST0
        h->bytes({0xd9, 0xe5, 0xdf, 0xe0}); // interpreted FXAM; FNSTSW AX
        h->bytes({0xdd, 0x05}); h->emit32(0x3010); // native FLD m64real
        h->bytes({0xdc, 0x0d}); h->emit32(0x3020); // native FMUL m64real
        h->bytes({0xd9, 0xe5, 0xdf, 0xe0}); // interpreted FXAM; FNSTSW AX
        h->halt();
        h->cpu.step();
    }
    CHECK(!native.cpu.try_jit_block(64)); // first visit
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.cpu.jit_stats().x87, 2u);
    CHECK_EQ(native.eip(), 0x100au);
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    for (auto* h : {&native, &interp}) {
        h->run(2);
        CHECK_EQ(h->r16(0), 0x3600u); // negative normal, TOP=6
        CHECK_EQ(h->state().fpu[6].ext80_sign_exp, 0xfffeu);
    }
    check_cpu(native, interp);

    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64)); // first visit
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.cpu.jit_stats().x87, 4u);
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    for (auto* h : {&native, &interp}) {
        h->run(2);
        CHECK_EQ(h->r16(0), 0x2c00u); // positive normal, TOP=5
        CHECK_EQ(h->state().fpu[5].ext80_valid, 0u);
    }
    check_cpu(native, interp);
}
#endif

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

TEST(cpu_jit_cached_memory_access_uses_live_ds_and_ss_bases) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        install_gate(*h, 13);
        h->set_r(6, 0x4000);
        h->set_r(5, 0x4000);
        h->bytes({
            0x8b, 0x5d, 0x00, // mov ebx,[ebp] (SS)
            0x8b, 0x06,       // mov eax,[esi] (DS)
            0x89, 0x5e, 0x04, // mov [esi+4],ebx
            0x89, 0x45, 0x04, // mov [ebp+4],eax
            0xeb, 0xf3,       // jmp 1000h
        });
    }
    for (u32 base : {0x10000u, 0x30000u}) {
        for (auto* h : {&native, &interp}) {
            auto& ds = h->state().seg[unsigned(SegReg::ds)];
            auto& ss = h->state().seg[unsigned(SegReg::ss)];
            ds.base = base;
            ss.base = base + 0x10000;
            if (base == 0x30000) {
                ds.access = ss.access = 0x97; // expand-down writable data
                ds.limit = ss.limit = 0x3fff;
            }
            h->mem().write32(base + 0x4000, base + 1);
            h->mem().write32(base + 0x14000, base + 2);
        }
        if (base == 0x10000) CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 5);
        CHECK_EQ(native.eip(), 0x1000u);
        CHECK_EQ(native.r(0), base + 1);
        CHECK_EQ(native.r(3), base + 2);
        CHECK_EQ(native.mem().read32(base + 0x4004), base + 2);
        CHECK_EQ(native.mem().read32(base + 0x14004), base + 1);
        CHECK_EQ(native.mem().read32(base + 0x4004), interp.mem().read32(base + 0x4004));
        CHECK_EQ(native.mem().read32(base + 0x14004), interp.mem().read32(base + 0x14004));
    }
    CHECK_EQ(native.mem().read32(0x14004), 0x10002u);
    CHECK_EQ(native.mem().read32(0x24004), 0x10001u);
    for (auto* h : {&native, &interp})
        h->state().seg[unsigned(SegReg::ds)].limit = 0x4000;
    check_native_steps(native, interp, 1); // DS read now fails the expand-down limit
    CHECK_EQ(native.eip(), 0x1003u);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->cpu.last_exception_vector(), 13);
        CHECK_EQ(h->eip(), 0x1100u);
        CHECK_EQ(h->mem().read32(0x40000 + h->r(4) + 4), 0x1003u);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_memory_alu_read_and_rmw_permissions_on_cached_block) {
    for (bool paging : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            if (paging) {
                h->state().cr0 |= 0x80010000u; // paging and supervisor write protection
                h->state().cr3 = 0x8000;
                h->mem().write32(0x8000, 0x9003);
                h->mem().write32(0x9000, 0x0003); // GDT and IDT
                h->mem().write32(0x9004, 0x1003); // code
                h->mem().write32(0x900c, 0x3003); // data
                h->mem().write32(0x9010, 0x4003); // stack
            }
            install_gate(*h, paging ? 14 : 13);
            h->set_r(6, 0x3000);
            h->bytes({
                0x03, 0x06, // add eax,[esi] (memory read)
                0x85, 0x06, // test [esi],eax (memory read)
                0x39, 0x06, // cmp [esi],eax (memory read)
                0x01, 0x06, // add [esi],eax (memory RMW)
                0xeb, 0xf6, // jmp 1000h
            });
            run_to(*h, 100);
            CHECK_EQ(h->eip(), 0x1000u);
            h->set_r(0, 5);
            h->mem().write32(0x3000, 3);
            if (paging) {
                h->mem().write32(0x900c, 0x3001);
                h->cpu.invalidate_tlb_page(0x3000);
                CHECK_EQ(h->physical(0x3000), 0x3000u); // read-only TLB hit
            } else {
                h->state().seg[unsigned(SegReg::ds)].access = 0x90; // read-only data
            }
        }
        CHECK(native.cpu.jit_stats().blocks > 0);
        check_native_steps(native, interp, 3);
        CHECK_EQ(native.eip(), 0x1006u);
        CHECK_EQ(native.r(0), 8u);
        CHECK_EQ(native.mem().read32(0x3000), 3u);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->cpu.last_exception_vector(), paging ? 14 : 13);
            CHECK_EQ(h->eip(), 0x1100u);
            CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1006u);
            CHECK_EQ(h->mem().read32(0x3000), 3u);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_x87_memory_width_and_page_crossing_on_cached_block) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    constexpr u64 input = std::bit_cast<u64>(2.5);
    constexpr u64 output = std::bit_cast<u64>(1.25);
    for (auto* h : {&native, &interp}) {
        h->state().seg[unsigned(SegReg::ds)].base = 0x10000;
        h->state().seg[unsigned(SegReg::ss)].base = 0x20000;
        h->set_r(6, 0x3400);
        h->set_r(5, 0x3400);
        h->mem().write32(0x13400, std::bit_cast<u32>(1.25f));
        h->mem().write32(0x23400, u32(input));
        h->mem().write32(0x23404, u32(input >> 32));
        h->bytes({
            0xd9, 0x06,       // fld dword [esi]
            0xdd, 0x5d, 0x08, // fstp qword [ebp+8]
            0xdd, 0x45, 0x00, // fld qword [ebp]
            0xd9, 0x5e, 0x04, // fstp dword [esi+4]
            0xeb, 0xf3,       // jmp 1000h
        });
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 5);
    CHECK_EQ(native.eip(), 0x1000u);
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read32(0x23408), u32(output));
        CHECK_EQ(h->mem().read32(0x2340c), u32(output >> 32));
        CHECK_EQ(h->mem().read32(0x13404), std::bit_cast<u32>(2.5f));
        h->set_r(5, 0x3ff4); // qword store crosses the page, dword would fit
        h->mem().write32(0x23ffc, 0x12345678);
        h->mem().write32(0x24000, 0x87654321);
    }
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.eip(), 0x1002u);
    for (auto* h : {&native, &interp}) {
        CHECK_EQ(h->mem().read32(0x23ffc), 0x12345678u);
        CHECK_EQ(h->mem().read32(0x24000), 0x87654321u);
        h->cpu.step(); // interpreter completes the cross-page store once
        CHECK_EQ(h->mem().read32(0x23ffc), u32(output));
        CHECK_EQ(h->mem().read32(0x24000), u32(output >> 32));
        CHECK_EQ(h->eip(), 0x1005u);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_near_jcc_conditions_and_deadlines) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.set_tsc_mhz(233);
        // Enable both retired and decoded instruction counters.
        for (u32 msr : {0x187u, 0x186u}) {
            h->set_r(1, msr);
            h->set_r(0, msr == 0x187 ? 0x004200d0u : 0x004200c0u);
            h->set_r(2, 0);
            h->bytes({0x0f, 0x30}); // WRMSR
            h->cpu.step();
        }
        h->set_r(7, 0x30000);
    }

    // The even condition of each inverse pair is true with this flag set,
    // and false when all condition flags are clear.
    constexpr u32 even_true[]{OF, CF, ZF, CF, SF, PF, SF, ZF};
    for (unsigned cc = 0; cc < 16; ++cc) {
        for (u32 disp : {0x00012345u, 0xfffdcba9u}) {
            const u32 ip = 0x2000 + 64 * cc + (disp >> 31) * 32;
            for (auto* h : {&native, &interp}) {
                h->set_eip(ip);
                h->bytes({0x89, 0x07, 0x0f, u8(0x80 + cc)}); // mov [edi],eax; Jcc
                h->emit32(disp);
                h->bytes({0x40, 0x90}); // beyond the terminal branch
            }
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 6)); // cold visit
            for (bool flag_set : {false, true}) {
                const u32 flags = 2 | (flag_set ? even_true[cc / 2] : 0);
                const bool take = flag_set != bool(cc & 1);
                const u64 cycles = native.state().cycles, instructions = native.state().instructions;
                const u64 pmc = native.cpu.perf_counter(0);
                const auto stats = native.cpu.jit_stats().instructions;
                for (auto* h : {&native, &interp}) {
                    h->state().eip = ip;
                    h->state().eflags = flags;
                    h->set_r(0, u32(instructions));
                    h->mem().write32(0x30000, 0xdeadbeef);
                }

                CHECK(!native.cpu.try_jit_block(cycles + 5));
                CHECK(!native.cpu.try_jit_block(cycles + 6, instructions + 1));
                CHECK_EQ(native.cpu.jit_stats().instructions, stats);
                CHECK_EQ(native.mem().read32(0x30000), 0xdeadbeefu);
                check_cpu(native, interp);

                CHECK(native.cpu.try_jit_block(cycles + 6, instructions + 2));
                interp.cpu.step();
                interp.cpu.step();
                check_cpu(native, interp);
                CHECK_EQ(native.eip(), ip + 8 + (take ? disp : 0));
                CHECK_EQ(native.eflags(), flags);
                CHECK_EQ(native.state().cycles, cycles + 6);
                CHECK_EQ(native.state().instructions, instructions + 2);
                CHECK_EQ(native.cpu.jit_stats().instructions, stats + 2);
                CHECK_EQ(native.cpu.last_opcode(), 0x0f80u + cc);
                CHECK_EQ(native.cpu.last_opcode(), interp.cpu.last_opcode());
                CHECK_EQ(native.cpu.perf_counter(0), pmc + 2);
                CHECK_EQ(native.cpu.perf_counter(0), interp.cpu.perf_counter(0));
                CHECK_EQ(native.cpu.perf_counter(1), interp.cpu.perf_counter(1));
                CHECK_EQ(native.mem().read32(0x30000), u32(instructions));
                CHECK_EQ(native.mem().read32(0x30000), interp.mem().read32(0x30000));
            }
        }
    }

    // The original short form must still cost two cycles per instruction.
    for (auto* h : {&native, &interp}) {
        h->set_eip(0x4000);
        h->state().eflags = 2;
        h->bytes({0x90, 0x75, 0xfd});
    }
    const u64 cycles = native.state().cycles;
    CHECK(!native.cpu.try_jit_block(cycles + 4));
    CHECK(!native.cpu.try_jit_block(cycles + 3));
    CHECK(native.cpu.try_jit_block(cycles + 4));
    interp.cpu.step();
    interp.cpu.step();
    check_cpu(native, interp);
    CHECK_EQ(native.eip(), 0x4000u);
    CHECK_EQ(native.state().cycles, cycles + 4);
    CHECK_EQ(native.cpu.last_opcode(), 0x75u);
}

TEST(cpu_jit_near_jcc_revalidates_full_encoding) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->bytes({0x90, 0x0f, 0x85}); // nop; jnz with rel32 = -7
        h->emit32(0xfffffff9);
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(6));
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.eip(), 0x1000u);

    // Individually change every displacement byte and the condition opcode.
    for (unsigned i = 0; i < 5; ++i) {
        const u32 address = i < 4 ? 0x1003 + i : 0x1002;
        const u8 value = i < 4 ? u8(0x11 * (i + 1)) : u8(0x84);
        for (auto* h : {&native, &interp}) {
            h->state().eip = 0x1000;
            h->state().eflags = 2 | (i == 4 ? ZF : 0);
            h->mem().write8(address, value);
        }
        const auto stats = native.cpu.jit_stats().instructions;
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 6)); // byte mismatch
        CHECK_EQ(native.cpu.jit_stats().instructions, stats);
        check_cpu(native, interp);
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.eip(), 0x1007u + native.mem().read32(0x1003));
        CHECK_EQ(native.cpu.last_opcode(), i == 4 ? 0x0f84u : 0x0f85u);
    }
}

TEST(cpu_jit_near_jcc_partial_retirement) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.set_tsc_mhz(233);
        h->state().cr0 |= 0x80010000u;
        h->state().cr3 = 0x8000;
        h->mem().write32(0x8000, 0x9003);
        h->mem().write32(0x9000, 0x0003); // GDT and IDT
        h->mem().write32(0x9004, 0x1003); // code
        h->mem().write32(0x900c, 0x3003); // store
        h->mem().write32(0x9010, 0x4003); // stack
        h->mem().write32(0x9018, 0x6003); // load
        install_gate(*h, 14);
        h->set_r(6, 0x3000);
        h->set_r(7, 0x6000);
        h->set_r(0, 0x12345678);
        h->mem().write32(0x6000, 0xcafebabe);
        h->bytes({0x89, 0x06, 0x8b, 0x1f, 0x0f, 0x85});
        h->emit32(0xfffffff6); // mov [esi],eax; mov ebx,[edi]; jnz 1000h
        run_to(*h, 64);
        CHECK_EQ(h->eip(), 0x1000u);
        h->set_r(0, 0xdeadbeef);
        h->mem().write32(0x9018, 0);
        h->cpu.invalidate_tlb_page(0x6000);
    }

    // A hit must budget for the whole block, even if it would exit early.
    const auto cycles = native.state().cycles;
    CHECK(!native.cpu.try_jit_block(cycles + 7));
    check_cpu(native, interp);
    CHECK_EQ(native.mem().read32(0x3000), 0x12345678u);
    check_native_steps(native, interp, 1);
    CHECK_EQ(native.state().cycles, cycles + 2);
    CHECK_EQ(native.cpu.last_opcode(), 0x89u);
    CHECK_EQ(native.eip(), 0x1002u);
    CHECK_EQ(native.mem().read32(0x3000), 0xdeadbeefu);
    CHECK_EQ(native.mem().read32(0x3000), interp.mem().read32(0x3000));
    CHECK_EQ(native.r(3), 0xcafebabeu);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->cpu.last_exception_vector(), 14);
        CHECK_EQ(h->state().cr2, 0x6000u);
        CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1002u);
    }
    check_cpu(native, interp);
}

TEST(cpu_jit_near_jcc_prefixed_and_unsupported_fallback) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (u8 prefix : {0x66, 0x67, 0x2e, 0xf2, 0xf3, 0x00}) {
        const u32 ip = 0x2000 + 32 * prefix;
        for (auto* h : {&native, &interp}) {
            h->set_eip(ip);
            h->state().eflags = 2;
            h->nop();
            if (prefix) {
                h->bytes({prefix, 0x0f, 0x85});
                if (prefix == 0x66) h->emit16(32);
                else h->emit32(32);
            } else h->bytes({0x0f, 0x90, 0xc0}); // SETO AL
        }
        for (unsigned visit = 0; visit < 2; ++visit)
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        check_cpu(native, interp);
        for (auto* h : {&native, &interp}) {
            h->cpu.step(); // isolated NOP before the unsupported form
            h->cpu.step();
        }
        check_cpu(native, interp);
        CHECK_EQ(native.cpu.last_opcode(), prefix ? 0x0f85u : 0x0f90u);
    }

    for (auto* h : {&native, &interp}) {
        h->set_eip(0x5000);
        h->state().seg[unsigned(SegReg::cs)].flags &= ~0x40u;
        h->state().eflags = 2;
        h->bytes({0x90, 0x0f, 0x85, 0x20, 0x00}); // 16-bit default
    }
    for (unsigned visit = 0; visit < 2; ++visit)
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    check_cpu(native, interp);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        h->cpu.step();
    }
    check_cpu(native, interp);
    CHECK_EQ(native.eip(), 0x5025u);
    CHECK_EQ(native.cpu.jit_stats().instructions, 0u);
}

TEST(cpu_jit_near_jcc_fetch_bounds) {
    for (bool paging : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        const u32 ip = paging ? 0x1ffb : 0x1000;
        for (auto* h : {&native, &interp}) {
            install_gate(*h, paging ? 14 : 13);
            h->set_eip(ip);
            h->bytes({0x90, 0x0f, 0x85}); // near Jcc crosses the current fetch bound
            h->emit32(0xfffffff9);
            if (paging) {
                h->state().cr0 |= 0x80010000u;
                h->state().cr3 = 0x8000;
                h->mem().write32(0x8000, 0x9003);
                h->mem().write32(0x9000, 0x0003);
                h->mem().write32(0x9004, 0x1003);
                h->mem().write32(0x9010, 0x4003);
                CHECK_EQ(h->physical(ip), ip); // populate the code TLB
            }
        }
        if (!paging) {
            CHECK(!native.cpu.try_jit_block(6));
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.eip(), ip);
            // The existing cached block spans beyond the new CS limit.
            for (auto* h : {&native, &interp})
                h->state().seg[unsigned(SegReg::cs)].limit = ip + 4;
        }
        for (unsigned visit = 0; visit < 2; ++visit)
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
        check_cpu(native, interp);
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            CHECK_EQ(h->eip(), ip + 1);
            CHECK(!h->cpu.try_jit_block(h->state().cycles + 64));
            h->cpu.step();
            CHECK_EQ(h->cpu.last_exception_vector(), paging ? 14 : 13);
            if (paging) CHECK_EQ(h->state().cr2, 0x2000u);
            CHECK_EQ(h->mem().read32(h->r(4) + 4), ip + 1);
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_test_immediate_register) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.set_tsc_mhz(233);
        for (u32 msr : {0x187u, 0x186u}) {
            h->set_r(1, msr);
            h->set_r(0, msr == 0x187 ? 0x004200d0u : 0x004200c0u);
            h->set_r(2, 0);
            h->bytes({0x0f, 0x30});
            h->cpu.step();
        }
    }
    u32 ip = 0x2000;
    for (u8 op : {0xa8, 0xa9, 0xf6, 0xf7}) {
        const bool byte = !(op & 1);
        const u32 sign = byte ? 0x80u : 0x80000000u;
        for (unsigned reg = 0; reg < (op < 0xf6 ? 1u : 8u); ++reg) {
            for (u32 mask : {0u, sign, 1u, sign | 0xffu}) {
                for (auto* h : {&native, &interp}) {
                    h->set_eip(ip);
                    h->state().eflags = 2 | CF | AF | OF | DF | SF | ZF | PF;
                    for (unsigned i = 0; i < 8; ++i)
                        h->set_r(i, 0x800081c3u ^ (0x11010403u * i));
                    h->emit(op);
                    if (op >= 0xf6) h->emit(u8(0xc0 | reg));
                    if (byte) h->emit(u8(mask));
                    else h->emit32(mask);
                    h->bytes({0x0f, 0x88}); // JS rel32 reads the TEST flags
                    h->emit32(11);
                }
                const u32 value = byte ? native.r8(reg) : native.r(reg);
                const auto expected = ref_logic(value & mask, byte ? 1 : 4);
                const u64 cycles = native.state().cycles;
                const u64 pmc = native.cpu.perf_counter(0);
                CHECK(!native.cpu.try_jit_block(cycles + 6));
                CHECK(!native.cpu.try_jit_block(cycles + 5));
                check_native_steps(native, interp, 2);
                check_flags(native, expected, __LINE__);
                for (unsigned i = 0; i < 8; ++i)
                    CHECK_EQ(native.r(i), 0x800081c3u ^ (0x11010403u * i));
                CHECK(native.flag(DF));
                CHECK_EQ(native.eip(), native.code + (expected.sf ? 11 : 0));
                CHECK_EQ(native.state().cycles, cycles + 6);
                CHECK_EQ(native.cpu.perf_counter(0), pmc + 2);
                CHECK_EQ(native.cpu.perf_counter(0), interp.cpu.perf_counter(0));
                CHECK_EQ(native.cpu.perf_counter(1), interp.cpu.perf_counter(1));
                CHECK_EQ(native.cpu.last_opcode(), 0x0f88u);
                ip += 32;
            }
        }
    }
}

TEST(cpu_jit_test_immediate_memory) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    for (u8 op : {0xf6, 0xf7}) {
        const bool byte = op == 0xf6;
        for (unsigned form = 0; form < 5; ++form) {
            for (auto* h : {&native, &interp}) {
                auto& ds = h->state().seg[unsigned(SegReg::ds)];
                ds.base = 0x10000; ds.access = 0x90; ds.limit = 0x3fff; // read-only DS
                auto& ss = h->state().seg[unsigned(SegReg::ss)];
                ss.base = 0x20000; ss.limit = 0x3fff;
                const u32 offset = byte ? 0x3fffu : 0x3ffcu;
                h->set_r(7, offset);
                h->set_r(5, offset - 9);
                h->set_r(4, offset - 0x300);
                h->set_r(1, 4);
                h->mem().write32(0x13ffc, 0x81000081);
                h->mem().write32(0x23ffc, 0x42000042);
                h->set_eip(ip);
                h->state().eflags = 2 | CF | OF | AF;
                h->emit(op);
                switch (form) {
                case 0: h->emit(0x07); break; // [edi]
                case 1: h->bytes({0x44, 0x8d, 0xf9}); break; // [ebp+ecx*4-7], SS
                case 2: h->bytes({0x04, 0x4d}); h->emit32(offset - 8); break; // [ecx*2+disp32], DS
                case 3: h->emit(0x05); h->emit32(offset); break; // [disp32], DS
                case 4: h->bytes({0x84, 0x24}); h->emit32(0x300); break; // [esp+disp32], SS
                }
                if (byte) h->emit(0x80);
                else h->emit32(0x80000000);
                h->bytes({0x74, 0x07}); // JZ rel8
            }
            const bool zero = form == 1 || form == 4;
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 4));
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.eip(), native.code + (zero ? 7 : 0));
            CHECK_EQ(bool(native.flag(ZF)), zero);
            CHECK_EQ(bool(native.flag(SF)), !zero);
            CHECK_EQ(native.mem().read32(0x13ffc), 0x81000081u);
            CHECK_EQ(native.mem().read32(0x23ffc), 0x42000042u);
            ip += 32;
        }
    }
}

TEST(cpu_jit_test_immediate_readonly_page_and_partial_exit) {
    for (bool byte : {true, false}) {
        for (bool segment_fault : {true, false}) {
            CpuHarness native, interp;
            interp.cpu.set_jit_enabled(false);
            const u32 offset = byte ? 0x3fffu : 0x3ffcu;
            for (auto* h : {&native, &interp}) {
                auto& ds = h->state().seg[unsigned(SegReg::ds)];
                ds.access = 0x90; // read-only data descriptor
                h->state().cr0 |= 0x80010000u; // paging and WP
                h->state().cr3 = 0x8000;
                h->mem().write32(0x8000, 0x9003);
                h->mem().write32(0x9000, 0x0003); // GDT and IDT
                h->mem().write32(0x9004, 0x1003); // code
                h->mem().write32(0x900c, 0x3001); // read-only data (next page unmapped)
                h->mem().write32(0x9014, 0x5003); // stack
                install_gate(*h, segment_fault ? 13 : 14);
                h->set_r(4, 0x6000);
                h->set_r(7, offset);
                h->mem().write32(0x3ffc, 0x81234689);
                h->bytes({0x42, u8(byte ? 0xf6 : 0xf7), 0x07}); // inc edx; test [edi],imm
                if (byte) h->emit(0xff);
                else h->emit32(0xffffffffu);
                h->bytes({0x75, u8(0x1000 - (h->code + 2))}); // JNZ loops
                CHECK_EQ(h->physical(0x1000), 0x1000u);
                CHECK_EQ(h->physical(offset), offset);
            }
            CHECK(!native.cpu.try_jit_block(64));
            check_native_steps(native, interp, 3);
            CHECK_EQ(native.eip(), 0x1000u);
            CHECK_EQ(native.mem().read32(0x3ffc), 0x81234689u);
            CHECK(!(native.mem().read32(0x900c) & 0x40)); // read does not dirty the page

            for (auto* h : {&native, &interp}) {
                if (segment_fault) h->state().seg[unsigned(SegReg::ds)].limit = 0x3ffe;
                else h->set_r(7, offset + 1); // next page, or dword crossing page boundary
            }
            check_native_steps(native, interp, 1);
            CHECK_EQ(native.eip(), 0x1001u);
            CHECK_EQ(native.cpu.last_opcode(), 0x42u);
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            for (auto* h : {&native, &interp}) {
                h->cpu.step();
                CHECK_EQ(h->cpu.last_exception_vector(), segment_fault ? 13 : 14);
                if (!segment_fault) CHECK_EQ(h->state().cr2, 0x4000u);
                CHECK_EQ(h->eip(), 0x1100u);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
                CHECK_EQ(h->mem().read32(0x3ffc), 0x81234689u);
            }
            check_cpu(native, interp);
        }
    }
}

TEST(cpu_jit_test_immediate_mmio_falls_back_once) {
    struct TestDevice : MemoryDevice {
        unsigned reads8 = 0, reads32 = 0;
        u8 read8(u32) override { ++reads8; return 0x81; }
        u32 read32(u32) override { ++reads32; return 0x80000001; }
        void write8(u32, u8) override { CHECK(false); }
        void write32(u32, u32) override { CHECK(false); }
    };
    for (bool byte : {true, false}) {
        TestDevice devices[2];
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        unsigned index = 0;
        for (auto* h : {&native, &interp}) {
            h->set_r(7, 0x16000);
            h->mem().write32(0x16000, 0x80000081);
            h->bytes({0x42, u8(byte ? 0xf6 : 0xf7), 0x07});
            if (byte) h->emit(0x80);
            else h->emit32(0x80000000);
            h->bytes({0x75, u8(0x1000 - (h->code + 2))});
        }
        CHECK(!native.cpu.try_jit_block(64));
        check_native_steps(native, interp, 3);
        for (auto* h : {&native, &interp})
            h->bus.map_mmio(0x16000, 4, &devices[index++], "TEST device");
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(devices[0].reads8, 0u);
        CHECK_EQ(devices[0].reads32, 0u);
        native.cpu.step();
        interp.cpu.step();
        check_cpu(native, interp);
        for (auto& device : devices) {
            CHECK_EQ(device.reads8, byte ? 1u : 0u);
            CHECK_EQ(device.reads32, byte ? 0u : 1u);
        }
    }
}

TEST(cpu_jit_test_immediate_revalidates_masks) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    for (u8 op : {0xa8, 0xa9, 0xf6, 0xf7}) {
        const unsigned width = (op & 1) ? 4 : 1;
        u32 mask_address = 0;
        for (auto* h : {&native, &interp}) {
            h->set_eip(ip);
            h->set_r(0, 0xffffffffu);
            h->emit(op);
            if (op >= 0xf6) h->emit(0xc0);
            mask_address = h->code;
            for (unsigned i = 0; i < width; ++i) h->emit(0);
            h->bytes({0x74, 0x07}); // JZ
        }
        CHECK(!native.cpu.try_jit_block(native.state().cycles + 4));
        check_native_steps(native, interp, 2);
        CHECK_EQ(native.eip(), native.code + 7);
        for (unsigned i = 0; i < width; ++i) {
            for (auto* h : {&native, &interp}) {
                h->state().eip = ip;
                h->mem().write8(mask_address + i, 0x80);
            }
            const auto stats = native.cpu.jit_stats().instructions;
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 4));
            CHECK_EQ(native.cpu.jit_stats().instructions, stats);
            check_cpu(native, interp);
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.eip(), native.code);
        }
        ip += 32;
    }
}

TEST(cpu_jit_test_immediate_prefixed_and_group_fallback) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    for (u8 op : {0xf6, 0xf7}) {
        for (unsigned subop = 1; subop < 8; ++subop) {
            for (auto* h : {&native, &interp}) {
                h->set_eip(ip);
                h->set_r(0, 4); h->set_r(2, 0); h->set_r(3, 5);
                h->nop();
                h->bytes({op, u8(0xc3 | (subop << 3))});
                if (subop == 1) {
                    if (op == 0xf6) h->emit(5);
                    else h->emit32(5);
                }
                h->halt();
            }
            for (unsigned visit = 0; visit < 2; ++visit)
                CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            native.run(2); interp.run(2);
            check_cpu(native, interp);
            ip += 32;
        }
    }
    for (u8 prefix : {0x66, 0x67, 0x2e, 0xf2, 0xf3}) {
        for (u8 op : {0xa8, 0xa9, 0xf6, 0xf7}) {
            for (auto* h : {&native, &interp}) {
                h->set_eip(ip);
                h->nop();
                h->bytes({prefix, op});
                if (op >= 0xf6) h->emit(0xc0);
                if (!(op & 1)) h->emit(1);
                else if (prefix == 0x66) h->emit16(1);
                else h->emit32(1);
                h->halt();
            }
            for (unsigned visit = 0; visit < 2; ++visit)
                CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            native.run(2); interp.run(2);
            check_cpu(native, interp);
            ip += 32;
        }
    }
    CHECK_EQ(native.cpu.jit_stats().instructions, 0u);
}

TEST(cpu_jit_test_immediate_fetch_bounds) {
    for (bool paging : {false, true}) {
        for (u8 op : {0xa8, 0xa9, 0xf6, 0xf7}) {
            CpuHarness native, interp;
            interp.cpu.set_jit_enabled(false);
            const unsigned length = 1 + unsigned(op >= 0xf6) + ((op & 1) ? 4 : 1);
            const u32 ip = paging ? 0x2000 - length : 0x1000;
            for (auto* h : {&native, &interp}) {
                install_gate(*h, paging ? 14 : 13);
                h->set_eip(ip);
                h->nop();
                h->emit(op);
                if (op >= 0xf6) h->emit(0xc0);
                if (op & 1) h->emit32(0x80000000);
                else h->emit(0x80);
                h->halt();
                if (paging) {
                    h->state().cr0 |= 0x80010000u;
                    h->state().cr3 = 0x8000;
                    h->mem().write32(0x8000, 0x9003);
                    h->mem().write32(0x9000, 0x0003);
                    h->mem().write32(0x9004, 0x1003);
                    h->mem().write32(0x9010, 0x4003);
                    CHECK_EQ(h->physical(ip), ip);
                }
            }
            if (!paging) {
                CHECK(!native.cpu.try_jit_block(64));
                check_native_steps(native, interp, 2);
                for (auto* h : {&native, &interp}) {
                    h->state().eip = ip;
                    h->state().seg[unsigned(SegReg::cs)].limit = ip + length - 1;
                }
            }
            for (unsigned visit = 0; visit < 2; ++visit)
                CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            check_cpu(native, interp);
            for (auto* h : {&native, &interp}) {
                h->cpu.step();
                CHECK_EQ(h->eip(), ip + 1);
                h->cpu.step();
                CHECK_EQ(h->cpu.last_exception_vector(), paging ? 14 : 13);
                if (paging) CHECK_EQ(h->state().cr2, 0x2000u);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), ip + 1);
            }
            check_cpu(native, interp);
        }
    }
}

TEST(cpu_jit_word_mov_all_register_pairs) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    for (u8 opcode : {0x89, 0x8b}) {
        for (unsigned reg = 0; reg < 8; ++reg) {
            for (unsigned rm = 0; rm < 8; ++rm, ip += 16) {
                for (auto* h : {&native, &interp}) {
                    h->set_eip(ip);
                    h->state().eflags = 2 | CF | PF | AF | ZF | SF | OF | DF;
                    for (unsigned i = 0; i < 8; ++i)
                        h->set_r(i, 0x81230000u + i * 0x10027u);
                    h->bytes({0x90, 0x66, opcode, u8(0xc0 | (reg << 3) | rm)});
                    h->halt();
                }
                const auto dest = opcode == 0x89 ? rm : reg;
                const auto src = opcode == 0x89 ? reg : rm;
                const u32 expected = (native.r(dest) & 0xffff0000u) | native.r16(src);
                const auto cycles = native.state().cycles;
                CHECK(!native.cpu.try_jit_block(cycles + 64));
                check_native_steps(native, interp, 2);
                CHECK_EQ(native.state().cycles, cycles + 6);
                CHECK_EQ(native.r(dest), expected);
                CHECK_EQ(native.cpu.current_instruction_ip(), ip + 1);
                CHECK_EQ(native.cpu.last_opcode(), opcode);
                CHECK_EQ(native.eip(), ip + 4);
            }
        }
    }
}

TEST(cpu_jit_word_mov_memory_addressing_and_exact_spans) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[unsigned(SegReg::ds)].base = 0x2000;
        h->state().seg[unsigned(SegReg::ds)].limit = 0x162;
        h->state().seg[unsigned(SegReg::ss)].base = 0x5000;
        h->state().seg[unsigned(SegReg::ss)].limit = 0x132;
        h->set_r(0, 0xaaaaabcd);
        h->set_r(1, 3);
        h->set_r(3, 0x111);
        h->set_r(4, 0x121);
        h->set_r(5, 0x131);
        h->set_r(6, 0x141);
        h->set_r(7, 0xfffffff1);
        h->mem().write32(0x2110, 0x6b889955);
        h->mem().write32(0x5120, 0x7c112255);
        h->mem().write32(0x5130, 0x8d334455);
        h->mem().write32(0x2140, 0x9e556655);
        h->mem().write32(0x2160, 0x1f778855);
        h->bytes({
            0x66, 0x89, 0x03,                   // mov [ebx],ax (DS, odd)
            0x66, 0x8b, 0x1b,                   // mov bx,[ebx] (old EBX)
            0x66, 0x89, 0x44, 0x4c, 0xfa,       // mov [esp+ecx*2-6],ax (SS)
            0x66, 0x8b, 0x6d, 0x00,             // mov bp,[ebp] (SS, old EBP)
            0x66, 0x89, 0x86, 0, 0, 0, 0,      // mov [esi+disp32],ax (DS)
            0x66, 0x8b, 0x14, 0x4d, 0x5b, 0x01, 0, 0, // mov dx,[ecx*2+15bh]
            0x66, 0x89, 0x05, 0x61, 0x01, 0, 0, // mov [disp32],ax (DS)
            0x66, 0x8b, 0x7f, 0x20,             // mov di,[edi+32] (wrap, old EDI)
        });
        h->mem().write16(0x2011, 0x4567);
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 8);
    CHECK_EQ(native.state().cycles, 32u);
    CHECK_EQ(native.r(3), 0xabcdu);
    CHECK_EQ(native.r(5), 0x3344u);
    CHECK_EQ(native.r(2), 0x7788u);
    CHECK_EQ(native.r(7), 0xffff4567u);
    CHECK_EQ(native.mem().read32(0x2110), 0x6babcd55u);
    CHECK_EQ(native.mem().read32(0x5120), 0x7cabcd55u);
    CHECK_EQ(native.mem().read32(0x5130), 0x8d334455u);
    CHECK_EQ(native.mem().read32(0x2140), 0x9eabcd55u);
    CHECK_EQ(native.mem().read32(0x2160), 0x1fabcd55u);
    for (u32 addr : {0x2110u, 0x5120u, 0x5130u, 0x2140u, 0x2160u})
        CHECK_EQ(native.mem().read32(addr), interp.mem().read32(addr));
    CHECK_EQ(native.cpu.last_opcode(), 0x8b);
    CHECK_EQ(native.cpu.current_instruction_ip(), native.code - 5);
}

TEST(cpu_jit_word_mov_mixed_budget_tsc_and_performance_counters) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.set_tsc_mhz(233);
        for (auto [msr, value] : {std::pair{0x187u, 0x004200d0u}, std::pair{0x186u, 0x004200c0u}}) {
            h->emit(0xb9); h->emit32(msr);
            h->emit(0xb8); h->emit32(value);
            h->bytes({0x31, 0xd2, 0x0f, 0x30}); // xor edx,edx; wrmsr
        }
        h->run(8);
        h->set_r(6, 0x3000);
        h->set_r(3, 0xface9876);
        h->bytes({0x66, 0x8b, 0xc3, 0x90, 0x66, 0x89, 0x06, 0x90, 0x66, 0x8b, 0x16});
        h->halt();
    }
    const auto cycles = native.state().cycles;
    const auto ins = native.state().instructions;
    const auto pmu0 = native.cpu.perf_counter(0), pmu1 = native.cpu.perf_counter(1);
    const auto ip = native.eip();
    CHECK(!native.cpu.try_jit_block(cycles + 64));
    CHECK(!native.cpu.try_jit_block(cycles + 15));
    CHECK(!native.cpu.try_jit_block(cycles + 16, ins + 4));
    check_cpu(native, interp);
    CHECK(native.cpu.try_jit_block(cycles + 16, ins + 5));
    interp.run(5);
    check_cpu(native, interp);
    CHECK_EQ(native.state().cycles, cycles + 16);
    CHECK_EQ(native.cpu.jit_stats().instructions, 5u);
    CHECK_EQ(native.cpu.perf_counter(0), pmu0 + 5);
    CHECK_EQ(native.cpu.perf_counter(1), pmu1 + 5);
    CHECK_EQ(native.cpu.perf_counter(0), interp.cpu.perf_counter(0));
    CHECK_EQ(native.cpu.perf_counter(1), interp.cpu.perf_counter(1));
    CHECK_EQ(native.eip(), ip + 11);
    CHECK_EQ(native.cpu.current_instruction_ip(), ip + 8);
    CHECK_EQ(native.cpu.last_opcode(), 0x8b);

    // Re-enter the warm block with the middle MOV unsafe. The two retired
    // instructions cost six cycles, and each counts once in both PMCs.
    for (auto* h : {&native, &interp}) {
        h->state().eip = ip;
        h->state().seg[unsigned(SegReg::ds)].limit = 0x2fff;
    }
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.state().cycles, cycles + 22);
    CHECK_EQ(native.cpu.perf_counter(0), pmu0 + 7);
    CHECK_EQ(native.cpu.perf_counter(1), pmu1 + 7);
    CHECK_EQ(native.cpu.perf_counter(0), interp.cpu.perf_counter(0));
    CHECK_EQ(native.cpu.perf_counter(1), interp.cpu.perf_counter(1));
    CHECK_EQ(native.eip(), ip + 4);
    CHECK_EQ(native.cpu.current_instruction_ip(), ip + 3);
    CHECK_EQ(native.cpu.last_opcode(), 0x90);
}

TEST(cpu_jit_word_mov_exact_page_end_and_live_opcode_revalidation) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->state().seg[unsigned(SegReg::ds)].limit = 0x3fff;
        h->set_r(6, 0x3ffe);
        h->set_r(3, 0xfeed1234);
        h->set_r(1, 0xabcd9876);
        h->mem().write32(0x3ffd, 0x55667788);
        h->bytes({0x66, 0x89, 0x1e, 0x66, 0x8b, 0x0e});
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.r(1), 0xabcd1234u);
    CHECK_EQ(native.mem().read32(0x3ffd), 0x55123488u);
    for (auto* h : {&native, &interp}) {
        h->state().eip = 0x1000;
        h->mem().write16(0x3ffe, 0x7654);
        h->mem().write8(0x1001, 0x8b); // turn the store into MOV BX,[ESI]
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_cpu(native, interp);
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.r(3), 0xfeed7654u);
    CHECK_EQ(native.r(1), 0xabcd7654u);
    CHECK_EQ(native.mem().read32(0x3ffd), 0x55765488u);
}

TEST(cpu_jit_word_mov_segment_fault_partial_retirement) {
    for (bool write : {false, true}) {
        for (bool rights : {false, true}) {
            CpuHarness native, interp;
            interp.cpu.set_jit_enabled(false);
            for (auto* h : {&native, &interp}) {
                install_gate(*h, 13);
                auto& ds = h->state().seg[unsigned(SegReg::ds)];
                if (rights) ds.access = write ? 0x90 : 0x98;
                else ds.limit = 0x3000;
                h->set_r(3, 0xfeed1234);
                h->set_r(6, 0x3000);
                h->mem().write32(0x3000, 0x9876abcd);
                h->bytes({0x66, 0x8b, 0xc3, 0x66, u8(write ? 0x89 : 0x8b), 0x1e, 0x90});
                h->halt();
            }
            CHECK(!native.cpu.try_jit_block(64));
            check_native_steps(native, interp, 1);
            CHECK_EQ(native.state().cycles, 4u);
            CHECK_EQ(native.eip(), 0x1003u);
            CHECK_EQ(native.cpu.current_instruction_ip(), 0x1000u);
            CHECK_EQ(native.cpu.last_opcode(), 0x8b);
            CHECK_EQ(native.r(3), 0xfeed1234u);
            CHECK_EQ(native.mem().read32(0x3000), 0x9876abcdu);
            CHECK(!native.cpu.try_jit_block(64));
            for (auto* h : {&native, &interp}) {
                h->cpu.step();
                CHECK_EQ(h->cpu.last_exception_vector(), 13);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1003u);
                CHECK_EQ(h->r(3), 0xfeed1234u);
                CHECK_EQ(h->mem().read32(0x3000), 0x9876abcdu);
            }
            check_cpu(native, interp);
        }
    }
}

TEST(cpu_jit_word_mov_page_crossing_and_mmio_fallback) {
    struct WordDevice : MemoryDevice {
        u16 value = 0x7654;
        unsigned reads = 0, writes = 0;
        u8 read8(u32) override { CHECK(false); return 0; }
        void write8(u32, u8) override { CHECK(false); }
        u16 read16(u32) override { ++reads; return value; }
        void write16(u32, u16 v) override { ++writes; value = v; }
    };
    for (bool mmio : {false, true}) {
        for (bool store : {false, true}) {
            WordDevice devices[2];
            CpuHarness native, interp;
            interp.cpu.set_jit_enabled(false);
            unsigned index = 0;
            const u32 addr = mmio ? 0x26000 : 0x3fff;
            for (auto* h : {&native, &interp}) {
                h->set_r(6, addr);
                h->set_r(3, 0xfeed1234);
                h->mem().write16(addr, 0x7654);
                if (mmio) h->bus.map_mmio(addr, 2, &devices[index++], "word test");
                h->bytes({0x66, u8(store ? 0x89 : 0x8b), 0x1e, 0x90});
                h->halt();
            }
            CHECK(!native.cpu.try_jit_block(64));
            CHECK(!native.cpu.try_jit_block(64)); // guard fails before any retirement
            check_cpu(native, interp);
            CHECK_EQ(native.state().cycles, 0u);
            CHECK_EQ(native.r(3), 0xfeed1234u);
            for (auto& d : devices) { CHECK_EQ(d.reads, 0u); CHECK_EQ(d.writes, 0u); }
            for (auto* h : {&native, &interp}) {
                h->cpu.step();
                CHECK_EQ(h->state().cycles, 4u);
                CHECK_EQ(h->eip(), 0x1003u);
                CHECK_EQ(h->r(3), store ? 0xfeed1234u : 0xfeed7654u);
                if (!mmio) CHECK_EQ(h->mem().read16(addr), store ? 0x1234u : 0x7654u);
            }
            check_cpu(native, interp);
            for (auto& d : devices) {
                CHECK_EQ(d.reads, mmio && !store ? 1u : 0u);
                CHECK_EQ(d.writes, mmio && store ? 1u : 0u);
                CHECK_EQ(d.value, mmio && store ? 0x1234u : 0x7654u);
            }
        }
    }
}

TEST(cpu_jit_word_mov_paging_tlb_permissions_and_dirty_promotion) {
    for (bool writable : {false, true}) {
        CpuHarness native, interp;
        interp.cpu.set_jit_enabled(false);
        for (auto* h : {&native, &interp}) {
            h->state().cr0 |= 0x80010000u;
            h->state().cr3 = 0x8000;
            h->mem().write32(0x8000, 0x9003);
            h->mem().write32(0x9000, 0x0003); // GDT and IDT
            h->mem().write32(0x9004, 0x1003); // code
            h->mem().write32(0x900c, 0x3003); // data
            h->mem().write32(0x9010, 0x4003); // stack
            install_gate(*h, 14);
            h->set_r(7, 0x3001);
            h->set_r(3, 0xfeed1234);
            h->bytes({0x90, 0x66, 0x89, 0x1f, 0xeb, 0xfa});
            run_to(*h, 80);
            CHECK_EQ(h->eip(), 0x1000u);
            h->mem().write32(0x3000, 0x9876abcd);
            h->mem().write32(0x900c, writable ? 0x3003 : 0x3001);
            h->cpu.invalidate_tlb_page(0x3000);
            CHECK_EQ(h->physical(0x3001), 0x3001u); // read-only TLB fill
        }
        check_native_steps(native, interp, 1);
        CHECK_EQ(native.eip(), 0x1001u);
        CHECK_EQ(native.mem().read32(0x3000), 0x9876abcdu);
        CHECK(!(native.mem().read32(0x900c) & 0x40));
        CHECK(!native.cpu.try_jit_block(144));
        for (auto* h : {&native, &interp}) {
            h->cpu.step();
            if (writable) {
                CHECK_EQ(h->eip(), 0x1004u);
                CHECK_EQ(h->mem().read32(0x3000), 0x981234cdu);
                CHECK(h->mem().read32(0x900c) & 0x40);
            } else {
                CHECK_EQ(h->cpu.last_exception_vector(), 14);
                CHECK_EQ(h->state().cr2, 0x3001u);
                CHECK_EQ(h->mem().read32(h->r(4) + 4), 0x1001u);
                CHECK_EQ(h->mem().read32(0x3000), 0x9876abcdu);
            }
        }
        check_cpu(native, interp);
    }
}

TEST(cpu_jit_word_mov_a20_alias_forces_one_interpreter_step_with_warm_successor) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.drive_a20m(false);
        h->set_r(7, 0x3500);
        h->set_r(3, 0xfeed4890);
        h->bytes({0x90, 0x40, 0x66, 0x89, 0x1f, 0xeb, 0xf9}); // nop; inc; mov [edi],bx; jmp
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 4); // compile the longer block
    native.state().eip = interp.state().eip = 0x1002;
    CHECK(!native.cpu.try_jit_block(164));
    check_native_steps(native, interp, 2); // separately cache the successor
    for (auto* h : {&native, &interp}) {
        h->cpu.drive_a20m(true);
        h->set_r(7, 0x101000); // alias already-retired bytes of the longer block
    }
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.eip(), 0x1002u);
    CHECK_EQ(native.mem().read16(0x1000), 0x4090);
    const auto stats = native.cpu.jit_stats().instructions;
    CHECK(!native.cpu.try_jit_block(180)); // short cached block would permit the write
    CHECK(!native.cpu.try_jit_block(180)); // no interpreted instruction has run yet
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->eip(), 0x1005u);
        CHECK_EQ(h->mem().read16(0x1000), 0x4890);
        h->state().eip = 0x1002;
    }
    CHECK_EQ(native.cpu.jit_stats().instructions, stats);
    check_cpu(native, interp);
    check_native_steps(native, interp, 2); // the one-shot fallback is consumed
}

TEST(cpu_jit_word_mov_mixed_partial_exit_forces_one_interpreter_step) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    for (auto* h : {&native, &interp}) {
        h->cpu.set_tsc_mhz(233);
        h->cpu.drive_a20m(false);
        h->set_r(7, 0x3500);
        h->set_r(3, 0x90484890);
        h->bytes({0x90, 0x66, 0x8b, 0xc3, 0x89, 0x1f, 0xeb, 0xf8}); // nop; mov ax,bx; mov [edi],ebx; jmp
    }
    CHECK(!native.cpu.try_jit_block(64));
    check_native_steps(native, interp, 4); // compile the mixed block
    native.state().eip = interp.state().eip = 0x1004;
    CHECK(!native.cpu.try_jit_block(164));
    check_native_steps(native, interp, 2); // separately cache the DWORD store and jump
    for (auto* h : {&native, &interp}) {
        h->cpu.drive_a20m(true);
        h->set_r(7, 0x101000); // alias the first four bytes of the longer block
        h->set_r(0, 0x13375678);
    }
    const auto cycles = native.state().cycles;
    const auto instructions = native.state().instructions;
    check_native_steps(native, interp, 2);
    CHECK_EQ(native.state().cycles, cycles + 6);
    CHECK_EQ(native.r(0), 0x13374890u);
    CHECK_EQ(native.eip(), 0x1004u);
    CHECK_EQ(native.cpu.current_instruction_ip(), 0x1001u);
    CHECK_EQ(native.cpu.last_opcode(), 0x8bu);
    CHECK_EQ(native.mem().read32(0x1000), 0xc38b6690u);

    const auto stats = native.cpu.jit_stats().instructions;
    CHECK(!native.cpu.try_jit_block(180)); // the shorter cached block would permit the store
    CHECK(!native.cpu.try_jit_block(180)); // retries cannot consume the fallback
    check_cpu(native, interp);
    CHECK_EQ(native.cpu.jit_stats().instructions, stats);
    CHECK_EQ(native.mem().read32(0x1000), 0xc38b6690u);
    for (auto* h : {&native, &interp}) {
        h->cpu.step();
        CHECK_EQ(h->eip(), 0x1006u);
        CHECK_EQ(h->state().cycles, cycles + 8);
        CHECK_EQ(h->state().instructions, instructions + 3);
        CHECK_EQ(h->mem().read32(0x1000), 0x90484890u);
        h->state().eip = 0x1004;
    }
    CHECK_EQ(native.cpu.jit_stats().instructions, stats);
    check_cpu(native, interp);
    check_native_steps(native, interp, 2); // the one-shot fallback is consumed
    CHECK_EQ(native.eip(), 0x1000u);
}

TEST(cpu_jit_word_mov_only_single_operand_size_prefix) {
    CpuHarness native, interp;
    interp.cpu.set_jit_enabled(false);
    u32 ip = 0x1000;
    for (auto prefix : {0x66, 0x67, 0x26, 0xf3}) {
        for (bool first : {false, true}) {
            for (auto* h : {&native, &interp}) {
                h->set_eip(ip);
                h->bytes({0x90, 0x90, u8(first ? prefix : 0x66), u8(first ? 0x66 : prefix), 0x8b, 0xc3, 0x90});
                h->halt();
            }
            CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
            check_native_steps(native, interp, 2);
            CHECK_EQ(native.eip(), ip + 2);
            native.cpu.step(); interp.cpu.step();
            check_cpu(native, interp);
            CHECK_EQ(native.eip(), ip + 6);
            ip += 16;
        }
    }

    // Fetch across a page boundary and 16-bit CS both use normal decode.
    for (auto* h : {&native, &interp}) {
        h->set_eip(0x1fff);
        h->set_r(3, 0xfeed1234);
        h->set_r(0, 0x12345678);
        h->bytes({0x66, 0x8b, 0xc3, 0x90});
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    native.cpu.step(); interp.cpu.step();
    check_cpu(native, interp);
    CHECK_EQ(native.r(0), 0x12341234u);
    for (auto* h : {&native, &interp}) {
        h->set_eip(0x2100);
        h->state().seg[unsigned(SegReg::cs)].flags &= ~0x40;
        h->bytes({0x66, 0x8b, 0xc3, 0x90});
        h->halt();
    }
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    CHECK(!native.cpu.try_jit_block(native.state().cycles + 64));
    native.cpu.step(); interp.cpu.step();
    check_cpu(native, interp);
    CHECK_EQ(native.r(0), 0xfeed1234u);
}
