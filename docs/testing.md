# Тестирование

```
ctest --test-dir build --output-on-failure
# или
./build/oldbox_tests
# только тесты, в имени которых есть подстрока:
./build/oldbox_tests audit_
```

775 тестов, сгруппированных по файлам:

| Файл | Что проверяет |
|---|---|
| `test_cpu.cpp` | базовые ALU/флаги, строки, FPU, protected/paging/PAE, MSR |
| `test_cpu_audit.cpp` | регрессии аудита 2026: MOV Sreg (#UD/#NP/#SS, zero-extension, запрет code→SS), STI shadow, LOOP/JCXZ EIP mask, 66/67 (включая повторные префиксы), стек по SS.B, V86 64K-доступ, IRET в V86 с CPL>0, невалидные кодировки, PACKSSDW, MMX-сдвиги, PMADDWD, MSR #GP, PE/PG в SMM, FPU 16-bit env/FNSAVE/FINIT, SGDT/SIDT 16-bit, accessed-bit, expand-down SS в call gate/task switch, #NP для LDT/TSS/CS |
| `test_cpu_instructions.cpp` | ALU всех размеров, INC/DEC, NEG/NOT, MUL/DIV, сдвиги/вращения, BT/BTS/BTR/BTC со знаковыми смещениями, BSF/BSR, SETcc/CMOVcc, MOVZX/MOVSX, стек/call/popad (включая POP r/m с адресацией от ESP), строки + REPZ/REPNE, BCD, ENTER/LEAVE/XLAT, IN/OUT, 16-битные near-переходы и LOOP, KRNL386-подобный `pop [esp+8]` + `retfd` |
| `test_cpu_modes.cpp` | real 16/32, segment wrap, A20, protected limits, LDT, IDT error code 16/32, TSS ring3→ring0→ring3, call gates 16/32, task switching/IRET NT/TSS T-bit, 4K/PSE/PAE, WP, V86-сегментация/прерывания/IRET/VME, SGDT/LGDT layout |
| `test_cpu_system.cpp` | CPUID 233/333/VME/кэш-дескрипторы, MSR PAT/MTRR/MCA/perf, unknown MSR #GP, SYSENTER/SYSEXIT, RDTSC/RDPMC, CMPXCHG/CMPXCHG8B, BOUND, LDS/LSS/LFS/LGS, far call, #NM, CR/DR/CLTS, debug-регистры и breakpoints, CLI privilege, ARPL/VERR/VERW/LAR/LSL, PUSHF/POPF/LAHF/SAHF/CMC, INTO, SMSW/LMSW/SIDT, XCHG/XADD/BSWAP, SMM |
| `test_cpu_fpu.cpp` | x87 load/store/arith/compare/control/env, MMX mov/padd/pand/compare/shift/unpack/movd/emms |
| `test_io.cpp` | Bus I/O dispatch 8/16/32, boundaries, port 0x80, A20, CPU in/out, IOPL/CPL, TSS bitmap, 0x92/8042 A20 |
| `test_trace.cpp` | наблюдатель шины: IO/MMIO-циклы, разбиение между устройствами, имена регионов; DMA-переносы и IRQ-линии/векторы PIC; фильтры диапазонов/направлений/каналов/линий, лимит/задержка, формат строк, разбор SPEC и CLI-опций |
| `test_voodoo.cpp` | 28 тестов Voodoo: PCI/BAR, регистры, треугольники, клиппинг, Z/alpha/chroma/fog/stipple, текстуры/mip/bilinear, LFB, swap |
| `test_s3.cpp` | PCI/ROM/BAR, VGA text/mode13/12, raster ops, S3 engine (line, rectangle, BitBLT, PatBLT, image transfer, polygon/trapezoid/pattern, short stroke), регистры S3/clock/PLL/status/IRQ/DPMS, linear modes, timing |
| `test_audio.cpp` | DSP reset/version/UART, CT1745 mixer и алиасы, CD-вход и его громкость, EMU8000 SF2-банк/регистры/звуковая память, 8/16-бит DMA, ADPCM, OPL3 (два массива регистров, OPL2-совместимость, 8 waveform, все схемы 4-оп, 5 ритм-звуков, LFO, CHA–CHD, таймеры, стерео, отсутствие провалов звука), MPU-401, DAC/DMA IRQ |
| `test_storage.cpp` | ATA IDENTIFY/read-write, LBA48, missing drive, FDC read/write, ATAPI ISO, BIN/CUE (MODE1/2352 + CD-DA, несколько FILE), TOC/READ CD/PLAY/PAUSE/STOP/SUB-CHANNEL, native BAR |
| `test_devices.cpp` | PIC/PIT/RTC/SMBus |
| `test_chipset.cpp` | PIIX4 function 0 маски регистров, PIRQ-стеринг, NMI/APM, PM/ACPI (PMTMR, suspend/resume, GPIO, idle/trap, global standby, alternate access), SMBus host/slave/IRQ9, IDE IDETIM/SIDETIM/UDMACTL/UDMATIM; i440BX, PAM, ATA/FDC, CMOS/NVRAM (standard + extended банк, RTCCFG/lock, образ 256 байт) |
| `test_usb.cpp` | UHCI: регистры/reset/halt, W1C статусы, root hub (connect/reset/enable), OUT/IN TD через frame list → QH → TD, IRQ |
| `test_machine.cpp` | сквозная загрузка FreeDOS с настоящим `EP-ZXA.bin` до промпта `A:\>`; hard reset с сохранением DRAM/CMOS; заполнение Award-геометрии primary master из подключённого HDD; созданный лаунчером образ виден FreeDOS как пустой FAT32 `C:` (`c:` + `dir` → «File not found»); без дискеты Award INT 19h выполняет MBR-стаб образа до сообщения «no operating system» |
| `test_hdd_format.cpp` | образы нового HDD из лаунчера: планировка FAT32/FAT16 по размеру (спец-минимум 65525 кластеров), MBR (активный раздел от LBA 63, типы 0x04/0x0B/0x0C, CHS 16×63 с насыщением 1023), BPB (размеры кластера как у FORMAT), FSInfo с честными свободными кластерами, FAT и копии boot/FSInfo в секторах 6/7, sparse-размер до 8 ГБ; обратная проверка через `inspect_disk_image` |
| `test_console.cpp` | токенизатор CLI, insert/eject дискет A:/B:, извлечение CD (TEST UNIT READY → `NOT READY/3Ah`), команды `floppy`/`cdrom`/`insert`/`eject`/`key`, пауза и шаг, дополнение путей, включение и перенастройка `trace` на ходу |

## Принципы

- Все тесты используют настоящий `Bus`, `Cpu`, `PciBus` и устройства, а не
  заглушки; тестовый harness только задаёт начальное состояние регистров.
- Тесты инструкций сверяют не только результат, но и CF/PF/AF/ZF/SF/OF,
  причём для ALU есть независимая эталонная модель (`ref_add`/`ref_sub`/
  `ref_logic`), а не повторение формулы из эмулятора.
- Граничные случаи перебираются явно: полный перебор 8-битных DAA/DAS
  (256 значений × AF × CF), ADC/SBB с `src=0xFF/0xFFFF/0xFFFFFFFF` и CF=1,
  сдвиги с count=1 и CF=0/1, `INT_MIN / -1` для IDIV.
- Тесты режимов проверяют наблюдаемые архитектурные эффекты: CR2,
  error code, селекторы, TSS-стек, переходы колец.
- Любая найденная ошибка сначала воспроизводится тестом, затем правится
  ядро. Так были найдены и исправлены: порядок limit/base в LGDT/SGDT,
  селектор/offset в IDT-гейте, DPL в битах 6:5, D-бит сегмента, REPZ/REPNE
  termination, 16-битные умолчания real mode, LDS/LSS far pointer, LEAVE,
  I/O 16/32 на границе 64K и A20. Итерация V86 добавила тесты на IDT/TSS-стек,
  IOPL-проверки, VME redirection/VIF, task gate, 16-битный error code,
  знаковые смещения BT, BSWAP и запрет эскалации привилегий.
- Аудит 2024/2025: ADC/SBB с переполнением `src+carry` (из-за этого не
  загружался FreeDOS), флаги IMUL/MUL, AAM/AAA/AAS, ENTER, OF у вращений,
  `MOV CS`/BOUND (#UD), wrap IP в real mode, XLAT, SHLD/SHRD, IDIV overflow,
  адрес возобновления после исключения, V86/VME, BSWAP, группа 0F 01,
  VERR/VERW, task gate, FAR-переходы. Подробности — `docs/cpu-audit.md`.
- Аудит 2026 (Pentium Pro Vol. 1–3 + Pentium II datasheet): zero-extension
  `MOV r32,Sreg` и #UD для `/6,/7`, #NP/#SS при загрузке отсутствующего
  сегмента, задержка STI, маска EIP у LOOP/JCXZ по operand-size, доступ
  через границу 64K в V86, IRET в V86 только с CPL0, #UD для невалидных
  форм групп 6/7/8, C6/C7, 0F C7 и LEA, PACKSSDW, насыщение MMX-сдвигов,
  wrap PMADDWD, #GP для незадействованных MSR и fixed-MTRR, PE/PG в SMM,
  форматы x87 environment 14/28 байт, сброс состояния FNSAVE/FINIT и
  физическая индексация tag word. Регрессии — `test_cpu_audit.cpp`.

Сквозной тест FreeDOS пропускается, если в `assets/` нет `EP-ZXA.bin` или
`freedos1440.img` (они не входят в репозиторий). Он запускает машину на
несколько эмуляционных секунд и ищет `A:\>` в VGA text buffer.
