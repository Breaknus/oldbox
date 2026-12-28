# Пинаут Pentium II (Slot 1 / S.E.C.) и контракты CPU

Источник: [24333503.pdf](24333503.pdf) — *Pentium II Processor at 233/266/300/333
MHz*, Appendix A.1 «Alphabetical Signals Reference» (стр. 83–91) и Table 33–35
(сигналы по направлениям, стр. 91). Плата-референс: EPoX EP-61BXA-M
([specs/mb/](mb/) — фотографии лицевой и обратной стороны,
[epox_ep-61bxa-m.pdf](mb/epox_ep-61bxa-m.pdf) — мануал).

## С чем процессор соединён на плате

По фотографиям платы (обратная сторона: поле пайки Slot 1 → серпантин
выравнивания длин → BGA северного моста) и маркировкам чипов:

| Группа сигналов | Пины CPU | Куда идёт на EP-61BXA-M |
|---|---|---|
| Host-шина (GTL+) | A[35:3]#, ADS#, D[63:0]#, DRDY#, DBSY#, BNR#, HIT#/HITM#, RS[2:0]#, TRDY#, DEFER#, BPRI#, BR0#, LOCK#, AP[1:0]#, RP# | Только FW82443BX (82443BX, 2 агента на шине); терминация — резисторные сборки RB/R вокруг моста |
| Асинхронные управление/прерывания | LINT0/INTR, LINT1/NMI, SMI#, INIT#, RESET#, A20M#, IGNNE#, FERR#, STPCLK#, FLUSH# | FW82371EB (PIIX4E) через буфер 74F244; RESET# дополнительно от супервизора DS1233Y и кнопки Reset (фронт-панель, колодка PWR-ON/RST/SPK/IDE LED) |
| Клоки | BCLK, PICCLK, RESET#-стрэпы | Генератор ICS 9250BF-16 + кварц 14.318 МГц; стрэп JP100 «BUS CLOCK: AUTO/PC100» |
| APIC-шина | PICD[1:0], PICCLK | Двухагентная топология (нет IOAPIC): PIIX4E не агент шины APIC, BIOS программирует LVT в режим virtual wire |
| SMBus (пассивно) | thermal-диод картриджа | MAX1617 рядом со Slot 1 — датчик температуры ядра, читается PIIX4E |
| Питание | VID[4:0] | VRM (CET CE8603L ×2): VID задаёт Vcc_CORE, не сигнальная шина |
| Тест | TCK/TDI/TDO/TMS/TRST#, BP/BPM/PM, PRDY#/PREQ# | JTAG-разъём платы; эмулятором не моделируется |

Reset-цепочка: DS1233Y (супервизор питания) и кнопка → буфер 74F244 →
RESET# процессора; PIIX4 (CF9h, порт 92h FAST_INIT, RCIN# от 8042) — через
тот же буфер. INIT# и RESET# физически различаются: INIT# не сбрасывает
никого, кроме процессора.

## Контракт CPU в oldbox

Публичные точки входа `Cpu` (src/cpu.hpp) — один-в-один пины картриджа;
каждый вызов из машинной обвязки соответствует реальной печатной связи.
Разводка живёт в конструкторе `Machine` (src/machine.cpp) и помечена
комментарием «Slot 1 wiring, pin for pin».

| Пин (A.1) | Метод | Драйвер на плате | Реализация |
|---|---|---|---|
| LINT0/INTR | `drive_intr(bool)` | PIC PIIX4E (`pic().set_pending_callback`) | Уровень кэшируется в CPU, интерпретатор не опрашивает PIC на каждой инструкции |
| LINT1/NMI | `pulse_nmi()` | NMI-логика PIIX4E (`set_nmi_callback`, фронт SERR#/IOCHK#) | Фиксация фронта, доставка вектора 2 |
| SMI# | `assert_smi()` | `set_smi_callback` (в т.ч. USB-контроллер PIIX4E) | Фиксация, вход в SMM на границе инструкции |
| INTA-циклы | `set_inta_cycle(IntaCycle)` | Хост-шина → PIIX4E → PIC | Два INTA-цикла, PIC отдаёт вектор |
| INIT# | `assert_init()` | ResetFn PIIX4E (FAST_INIT, RCIN#) | Фиксация в `CpuState.init_pending`; машинный цикл выполняет `Machine::init()` в безопасной точке |
| RESET# | `assert_reset()` | ResetFn PIIX4E (CF9h RCPU), супервизор/кнопка | Фиксация в `CpuState.reset_pending`; `Machine::hard_reset()` (на плате RESET# сбрасывает и чипсет) |
| A20M# | `drive_a20m(bool)` | Гейт PIIX4E (порт 92h FAST_A20 + 8042 A20GATE) через `set_a20m_callback` | Маска бита 20 адресов процессора; шинные мастера (DMA) не гейтятся — как на плате |
| STPCLK# | `drive_stpclk(bool)` | Не подключён на плате-референсе (зарезервирован PIIX4E throttle) | Stop-Grant: ядро стоит, SMI#/NMI/INTR распознаются |
| FLUSH# | `assert_flush()` | Не подключён (не активен) | Запись назад + инвалидация кэшей → в модели полная очистка TLB |
| IGNNE# | `drive_ignne(bool)` | PIIX4E (порт F0h CERR, XBCS bit 5) | Уровень сохраняется; доставка #MF — известный пробел CPU (docs/cpu.md) |
| FERR# (O) | `ferr()` | → PIIX4E (внутренний IRQ13) | Неподмаскированные биты исключений x87 в FPU status |
| PICD[1:0] | `apic_bus_message(int)` | Локальный APIC (`LocalApic::deliver_`) | Очередь векторов локального APIC |

Состояние пинов (`a20m`, `ignne`, `stpclk`, latch-и INIT#/RESET#) хранится в
`CpuState` и попадает в save-state; уровни входов переживают `reset()`
(RESET# сбрасывает ядро, а не разъём), latch-и потребляются сбросом.

## A20M# и выборка BIOS после сброса

При активном A20M# процессор обнуляет бит 20 физического адреса до
обращения к шине ([24333503, A.1.2](24333503.pdf.txt)). Согласно разделу
High BIOS Area в [описании 82443BX](i440bx.md), мост направляет верхние
2 МиБ на PCI. Там предусмотрено и второе отображение системного BIOS.

В модели EP-61BXA-M микросхема W29C020 занимает 256 КиБ в конце адресного
пространства (`FFFC0000h–FFFFFFFFh`). Обнуление бита 20 даёт второе окно
`FFEC0000h–FFEFFFFFh`. Оба окна постоянно доступны. По одинаковым смещениям
они адресуют одни и те же байты flash, а команды через любое окно меняют
состояние одной микросхемы. Остальная часть этих 2 МиБ не отведена под
W29C020. Регистры PAM по-прежнему управляют нижней областью BIOS.

После сброса `CS.base = FFFF0000h` и `EIP = FFF0h`. При включённой A20
процессор читает первую инструкцию по адресу `FFFFFFF0h`, при выключенной
по адресу `FFEFFFF0h`. В обоих случаях смещение в микросхеме равно `3FFF0h`.

## Упрощения относительно кремния

- Stop-Grant при прерывании: после обработки прерывания ядро остаётся
  активным, а не возвращается в Stop-Grant до деassertции STPCLK#
  (24333503, A.1.44 — кремний возвращается).
- Virtual wire: LINT0/LINT1 в модели идут мимо блоков LVT локального APIC
  (после сброса LVT-входы замаскированы, как и на кремнии; BIOS их
  программирует, но интерпретатор доставляет INTR/NMI напрямую).
- INIT# в модели выполняет полный сброс ядра (`Cpu::reset`), тогда как на
  P6 INIT сохраняет MSR/MTRR/TSC и не сбрасывает часть состояния — см.
  docs/cpu.md (TODO INIT-семантика).
- FLUSH# Acknowledge transaction и другие транзакции GTL+ (Snoop, Flush
  Ack, Stop Grant Ack, SMI Ack) на хост-шине не воспроизводятся: `Bus`
  моделирует только сами доступы памяти/I/O.
- Сигналы ошибок шины (AERR#/BERR#/BINIT#/MCERR#), arbitration (BPRI#/BR0#)
  и JTAG-группа не моделируются — arbitration на двухагентной шине тривиален,
  а ошибки шины относятся к МСА (вопрос отдельный).

## Тесты

- `tests/test_cpu_pins.cpp` — поведение каждого пина картриджа (A20M#, NMI,
  STPCLK#, FLUSH#, FERR#/IGNNE#, INIT#/RESET# latch, сообщение APIC-шины).
- `tests/test_machine.cpp::piix4_iochk_nmi_reaches_the_cpu_lint1_input` —
  печатная связь NMI: IOCHK# PIIX4E → LINT1 → вектор 2 в CPU.
- `tests/test_chipset.cpp::piix4_port92_a20_and_fast_init` — гейт A20
  PIIX4E теперь управляет выходом A20M#, а не шиной напрямую.
- `tests/test_machine.cpp` — тесты `machine_high_bios_*` проверяют адрес
  первой выборки при обоих уровнях A20M#, границы окон, общее состояние
  команд flash и независимость теневой памяти PAM.
