# CPU: Pentium II

`oldbox` моделирует архитектурно видимое поведение Pentium II, а не
микроархитектуру (суперскалярность, предсказание переходов и т.п. не
воспроизводятся). Основная модель — функциональный интерпретатор регистров,
флагов, сегментов, таблиц страниц и MSR. Полное архитектурное соответствие
пока не достигнуто; см. [повторный аудит](pentium2-spec-audit.md).

## Интерфейс Slot 1 (контракт пинов)

Публичный API `Cpu` — это пины картриджа Slot 1 / S.E.C. (Intel 24333503,
Appendix A.1), а не произвольные «запросы к процессору»:
`drive_intr`/`pulse_nmi`/`assert_smi` — LINT0/LINT1/SMI#,
`assert_init`/`assert_reset` — INIT#/RESET# (фиксируются в `CpuState` и
выполняются машинным циклом в безопасной точке), `drive_a20m` — A20M#,
`drive_ignne`/`ferr` — пара IGNNE#/FERR#, `drive_stpclk` — Stop-Grant
(STPCLK#), `assert_flush` — FLUSH#, `apic_bus_message` — сообщения APIC-шины
PICD[1:0], `set_inta_cycle` — INTA-циклы хост-шины. Разводка Machine →
PIIX4E/PIC/APIC соответствует печатным связям платы EP-61BXA-M; полная
таблица «пин ↔ метод ↔ драйвер» — [specs/pentium2-pinout.md](../specs/pentium2-pinout.md).
До этого контракта NMI-выход PIIX4 вообще не был подключён к CPU, A20
управляла шиной напрямую, минуя процессор, а группа FERR#/IGNNE# была мертва
с обеих сторон.

## Модели

| Модель | CPUID family/model | Особенности |
|---|---|---|
| Pentium II 233 (Klamath) | 6/3 | MMX, 512 KiB L2, без SSE |
| Pentium II 333 (Deschutes) | 6/5 | MMX, 512 KiB L2, без SSE |

CPUID leaf 1 выставляет FPU, VME, DE, PSE, TSC, MSR, PAE, MCE, CX8, SEP,
CMOV, PAT, PSE36, MMX; SSE/SSE2/FXSR не выставляются.

## Режимы

- **Real mode**: 16-битные умолчания, 0x66/0x67 префиксы, 20-битная
  адресация с A20, IVT в младшей памяти, 16-битный стек.
- **Protected mode**: GDT/LDT, проверки DPL/RPL/CPL, expand-down сегменты,
  conforming code, call gates 16/32-бит с копированием параметров и
  переключением стека, task gates, переключение задач через FAR JMP/CALL
  и IRET с NT, busy/link-поля TSS, 16/32-битные TSS, IDT interrupt/trap/task
  gates, переключение стека при смене кольца, IRET с возвратом в ring 3.
  Проверки доставки прерывания через IDT идут в порядке i386 PRM
  (INT pseudo-code, p. 11-219): выход за лимит IDT или не-гейт-тип
  дескриптора дают `#GP(vector*8+2+EXT)`, software INT через гейт с
  DPL < CPL — `#GP(vector*8+2)`, валидный гейт с P=0 —
  `#NP(vector*8+2+EXT)`. Все три — обычные фолты, которые гость может
  обработать: EMM386 держит IDT с гейтами только на тех векторах, которые
  перехватывает, и ловит фолты от остальных INT DOS-задачи (V86, IOPL=3).
  Вход в обработчик прерывания/исключения сохраняет EFLAGS в кадре и
  очищает в EFLAGS обработчика TF, NT, RF и VM (Intel SDM Vol. 3,
  6.12.1.2); это же правило действует для real mode и V86.
- **Virtual-8086**: 8086-сегментация (base=selector<<4, лимит 64 KiB),
  16-битные умолчания, CPL=3, user-доступ к страницам. Прерывания и
  исключения идут через protected-mode IDT с переключением на ring-0 стек
  из TSS и сохранением GS/FS/DS/ES/SS/ESP/EFLAGS/CS/EIP; IRET возвращает в
  V86 и восстанавливает сегменты. Реализованы IOPL-проверки INTn/PUSHF/
  POPF/IRET/CLI/STI, I/O permission bitmap и VME: CR4.VME, interrupt
  redirection bitmap, VIF/VIP, перенаправление software INT в IVT (method 5)
  и method-4 кадр для аппаратных прерываний. Образ флагов, помещаемый в стек
  INTn/PUSHF в V86, всегда несёт IOPL=3 независимо от хранимого IOPL
  (Intel SDM Vol. 1, 21.1: «the IOPL field is always 3»); NT помещается в
  кадр как есть.  При входе в ring-0 обработчик EFLAGS обработчика
  очищается от NT, тогда как сохранённый образ флагов по-прежнему содержит
  NT.  Это важно для VMM Windows 9x, который помечает NT=1 кадры V86.
  V86-задача может быть запущена через IRET или task gate.
- **Paging**: 4 KiB, PSE 4 MiB, PAE (3 уровня, 2 MiB/4 KiB), CR0.WP, U/S,
  page-fault error code (P/W/U), CR2, A/D-биты, TLB с учётом CR3/CR4/PGE.
- **Точные исключения (precise faults)**: перед каждой инструкцией ядро снимает
  образ GPR/EFLAGS/EIP/сегментов, и fault, поднятый самой инструкцией, доставляется
  после отката к этому образу (CR2, DR6 и A/D-биты страниц остаются):
  обработчик, устранив причину, просто возвращается, и инструкция выполняется ровно
  один раз — как требует Pentium Pro Family Developer's Manual, Vol. 3, 5.3–5.4.
  Единственное исключение — REP-строки: завершённые итерации не повторяются, а
  ECX/ESI/EDI показывают прогресс. Контракт и история краха Windows 95 в
  «Сеансе MS-DOS» — [specs/cpu-exceptions.md](../specs/cpu-exceptions.md).
- **SMM**: вход по SMI, handler на `SMBASE+8000` (`SMBASE` по умолчанию
  `0x30000`).  Область сохранения состояния — верхние 512 байт 64-КиБ
  SMRAM, `[SMBASE+FE00h]..[SMBASE+FFFFh]`; отсчёты таблицы сохранения
  (CR0 `7FFCh`, поле SMBASE `7EF8h`, auto-HALT `7F02h`, …) считаются от
  сегмента кода `SMBASE+8000h`, т.е. CS-относительно — именно так Award POST
  переносит SMRAM: заглушка в `0x38000` выполняет `mov cs:[0FEF8h], eax` с
  `eax=0A0000h` и `rsm`, после чего обработчик живёт в совместимом SMRAM
  `A0000h-BFFFFh` (Pentium Pro Family Developer's Manual, Vol. 3, 9.4–9.5,
  9.11).  Окружение входа — по Table 9-2: PE/EM/TS/PG в CR0 сброшены,
  `CS = SMBASE>>4:SMBASE` с лимитом 4 ГиБ, сегменты данных с нулевой базой
  и лимитом 4 ГиБ, `EFLAGS=2`, `DR7=400h`.  Циклы сохранения идут при
  активном SMM-декоде, поэтому область попадает в DRAM за закрытым SMRAM.
  `RSM` читает все поля, пока процессор ещё в SMM, восстанавливает контекст,
  LDT base, auto-HALT restart (Table 9-3), отложенный NMI и новое значение
  SMBASE; счётчики тактов/инструкций, TSC, DR0–DR3 и FPU не откатываются.
  Это отдельный режим CPU.
- **Debug/performance**: DR0–DR7, DR4/DR5 alias через CR4.DE, GD, data- и
  instruction-breakpoints, single-step TF, RF, #DB/DR6, task-switch BT;
  EVNTSEL0/1 и PerfCtr0/1 (INST_RETIRED/INST_DECODED/HW_INT_RX).
- **Machine Check**: MCG_CAP/STATUS, пять банков MCi_CTL/STATUS/ADDR/MISC,
  #MC (vector 18), MCIP/shutdown при повторном событии.
- **Local APIC**: MMIO `FEE00000`, ID/version/TPR/APR/PPR/EOI/LDR/DFR/SVR/
  ESR, ISR/TMR/IRR, ICR (fixed/lowest/NMI), LVT, timer one-shot/periodic,
  divide 2…128/1, приоритетная доставка и EOI.
  Модуль лежит в `src/cpu_apic.cpp`, а не в чипсете.

## Инструкции

Покрыты:

- вся базовая целочисленная группа 1-байтовых опкодов: ALU, INC/DEC, PUSH/POP,
  PUSHA/POPA, BOUND, ARPL, IMUL, INS/OUTS, Jcc, группы 1–5, MOV/MOVSX/MOVZX,
  LEA, LDS/LES/LSS/LFS/LGS, строковые MOVS/CMPS/STOS/LODS/SCAS с REP/REPZ/REPNE,
  CALL/JMP/RET/RETF/INT/IRET, ENTER/LEAVE, XLAT, BCD (DAA/DAS/AAA/AAS),
  сдвиги/вращения, MUL/IMUL/DIV/IDIV, BT/BTS/BTR/BTC, BSF/BSR, SHLD/SHRD;
- двухбайтовые (0F): системные группы 6/7, LAR/LSL, MOV CR/DR, CLTS, INVD,
  WBINVD, INVLPG, WRMSR/RDMSR/RDPMC, RDTSC, SYSENTER/SYSEXIT, CMOVcc, SETcc,
  Jcc rel32, CMPXCHG/CMPXCHG8B, XADD, BSWAP, MOVZX/MOVSX, MMX (частично,
  основные packed-операции);
- x87: загрузка/сохранение 32/64/80-bit и целых форматов, арифметика,
  сравнения, FCOMI/FCOMIP/FUCOMI/FUCOMIP, FCMOVcc по EFLAGS,
  константы, FABS/FCHS/FSQRT/FSIN/FCOS/FSCALE,
  FNSTSW/FNSTCW/FLDCW, FSTENV/FLDENV/FNSAVE/FRSTOR, FBLD/FBSTP;
- MMX: PADDB/W/D, PSUBB/W/D, PADDSB/W, PSUBSB/W, PADDUSB/W,
  PSUBUSB/W, PMULHW, PMULLW, PMADDWD, PAND/POR/PXOR/PANDN,
  PUNPCK*, PACKSS/PACKUS, PCMPEQ/GT, PSLL/PSRL/PSRA, MOVD/MOVQ, EMMS.
  Поздние SSE/SSE2 packed-расширения и FISTTP дают #UD.

Известные пробелы CPU (не маскируются): FXSAVE/FXRSTOR (у PII нет SSE,
но FXSR-check отдельный), часть редких MMX-форм, а также трансцендентные x87
считаются через host long double, а не по таблицам Intel; FPREM/FPREM1
выполняют пошаговое уменьшение с C2; #MF не доставляется,
флаги OE/UE/PE и округление арифметики по CW моделируются частично.
`FISTTP` (`DB/DD/DF /1`) не определён на Pentium II и даёт #UD.
MSR-пространство ниже `0x200` (включая
PII BBL/L2 MSR) хранится как обычные регистры, поскольку у модели нет
кэша; `#GP` для неизвестных MSR выдаётся выше этого диапазона.
`FF /7` даёт #UD. VME method-6 для исключений реализован; порядок редких
ошибок повреждённого TSS упрощён. Эти пункты отмечены как TODO, а не выданы за
готовые.

Исправлено при аудите: ADC/SBB (перенос при переполнении src+carry — именно
это блокировало загрузку FreeDOS), флаги IMUL/MUL, AAM/AAA/AAS, ENTER,
OF у ROL/ROR/RCL/RCR, `MOV CS` и BOUND (#UD), wrap IP в real mode, XLAT,
SHLD/SHRD, IDIV overflow, адрес возобновления после исключения
(`opcode_ip_`). В очередной итерации исправлены V86-сегментация/CPL/стек
прерываний, VME (redirection bitmap, VIF/VIP), BSWAP (лишний ModRM),
группа 0F 01 (/6 LMSW, /7 INVLPG), VERR/VERW и LAR/LSL в real/V86,
знаковые смещения BT, 16-битные near-переходы/LOOP, межкольцевой RETF,
task gate и запрет эскалации привилегий через FAR JMP/CALL. Далее добавлены
call gates, task switching через TSS/IRET NT, 16-битные TSS/gates,
debug-регистры и breakpoints, PGE/PVI/AC, machine check, MTRR/perf MSR,
APIC priority/timer, SMM LDT/auto-HALT/NMI и исправления x87. Аудит 2026
добавил zero-extension `MOV r32,Sreg`, #NP/#SS для отсутствующих сегментов,
STI shadow, маску EIP LOOP/JCXZ по operand-size, проверку границы 64K в V86,
#GP для IRET в V86 с CPL>0, #UD для невалидных форм групп 6/7/8, C6/C7,
0F C7 и LEA, исправление PACKSSDW и насыщение MMX-сдвигов, wrap PMADDWD,
строгий #GP для незадействованных MSR (с хранением PII BBL/fixed-MTRR),
PE/PG в SMM, 14/28-байтовые x87 env-форматы, сброс FNSAVE/FINIT и
физическую индексацию FPU tag word. Последующая проверка 66/67-префиксов
и дескрипторов добавила идемпотентность повторных префиксов, 24-битный
base у 16-битных SGDT/SIDT, запрет code-сегмента в SS, #NP для
отсутствующих LDT/TSS/CS/IDT-target, поддержку expand-down SS в
call gate/task switch и выставление accessed-bit. Аудит CPU 2026 исправил
инвертированный OF у INC/DEC (эталонная формула и тест), знаковое расширение
dword в PACKSSDW и UB сдвига в PSRAQ при count >= 64. Полная матрица —
[docs/cpu-features.md](cpu-features.md), детали — [docs/cpu-audit.md](cpu-audit.md).

## MSR

Реализованы: TSC (0x10), APIC_BASE (0x1B, только хранение), EBL_CR_POWERON
(0x2A), BIOS_UPDT_TRIG/BIOS_SIGN (0x79/0x8B), MTRRCAP (0xFE),
SYSENTER_CS/ESP/EIP (0x174–0x176), MCG_CAP/STATUS (0x179/0x17A),
EVNTSEL/PERFCTR (0x186–0x18A), DEBUGCTLMSR (0x1D9), LASTBRANCH (0x1DB),
PAT (0x277), MTRRdef (0x2FF), MTRRphysBase/Mask (0x200–0x20F),
fixed-MTRR (0x250–0x26F). Пространство ниже 0x200 (включая PII BBL/L2 MSR)
хранится как регистры; неизвестный MSR вне его даёт #GP(0).

## FPU/MMX

x87-стек хранится как `long double` + теги; 80-битные форматы
преобразуются в/из x87 extended. MMX-регистры — отдельный массив `u64`.
MMX не разделяет физические данные с x87 (ограничение); MMX выставляет
TOP=0 и valid-теги, EMMS очищает теги. На MSVC `long double` не обеспечивает
точности/диапазона Intel extended. Полный MMX FSAVE/FRSTOR ещё не реализован.

## Сверка с RTL-ядром z86

Независимая проверка модели: открытый P6-класс RTL [z86](https://github.com/nand2mario/z86)
(форк в `z86/`) собирается Verilator'ом в программную модель и исполняет тот
же гостевой код, что и интерпретатор; контексты сверяются инструкция-за-
инструкцией. Пин-мэппинг, методика и пробелы — [docs/cpu-z86.md](cpu-z86.md);
тесты `z86_compare_*` (`tests/test_cpu_z86.cpp`) собираются опцией
`OLDBOX_WITH_Z86=ON` и в составе полного прогона пока не нашли расхождений.

## Тесты

CPU-тесты: `tests/test_cpu*.cpp` (инструкции, режимы, система, пины Slot 1,
FPU/MMX), `tests/test_cpu_audit.cpp` (регрессии аудита 2026), `tests/test_io.cpp`
(I/O-привилегии и A20) и `tests/test_machine.cpp` (сквозная
загрузка FreeDOS интерпретатором и печатная связь NMI). Полный список — `./build/oldbox_tests`.

Аудит инструкций, найденные ошибки и остаточные пробелы описаны в
[docs/cpu-audit.md](cpu-audit.md).
