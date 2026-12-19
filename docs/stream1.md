# Результаты стрима 1

В этом документе зафиксировано исследование контрактов эмулятора и то как агенты разработали изначально архитектуру мат. платы / чипов.

- Северный мост определяется в chipset.hpp (абстрактно). Чтоза SmramWindow. Проверить PAM по даташиту.
- Sound Blaster определяется в audio.hpp (по идее там должен быть бекенд для вывода звука, а не железо)
- Нет IsaDevice -- вместо него похоже IoDevice (абстрактно)
- Надо разлепить эмуляция железа и самого эмулятора (UI, дебаг, бекенды и проч.)
- Чем отличается PciBus от PciDevice
- Легаси девайсы определить по месту жительства (SuperIO? PIIX?)
- Подробнее изучить архитектуру платы 
- Понять назначение класса IoDevice
- Добавить на виртуальный CD-ROM кнопки управления CD-DA и проверить как всё это соединяется со звуковухой

Промпт для агента: `Сверь контракты эмулятора и состав модулей cpp/h с аппаратными интерфейсами микросхем.
Править ничего не надо, дай отчёт о идентичности набора API с набором сигналов.`


## Отчёт: контракты эмулятора ↔ сигналы микросхем

Изменений в коде и документации не вносил. Проверены публичные API в `src/*.hpp`, реализация, разводка в `Machine`, даташиты из `specs/` и фото reference board.

Критерий строгой идентичности: каждому внешнему выводу/линии микросхемы соответствует отдельный метод или callback с правильным направлением, и наоборот — каждый метод API является сигналом. Регистровые, транзакционные и диагностические методы сигналами не считал.

### Главный вывод

**Строгой идентичности «набор API = набор сигналов» нет ни у одного модуля.** Максимально близки два случая:

- асинхронная боковая группа Slot 1 у `Cpu` — совпадает с таблицей пинов из [pentium2-pinout.md](C:/Work/oldbox/specs/pentium2-pinout.md#L29-L49);
- цифровые боковые входы/выходы и функциональные аналоговые входы `Lm78`.

У остальных модулей API — это в основном **регистровый или транзакционный контракт**: PCI/ISA-шина заменена вызовами `IoDevice`/`PciDevice`, память — `MemoryDevice`, видеовыход — `VideoSource`. Кроме того, часть пиновых методов API не подключена к `Machine`, а часть физических микросхем платы заменена моделями других чипов.

### Сводка по микросхемам

| Микросхема и модуль | Что есть на пиновом уровне | Чего нет / чем заменено | Итог |
|---|---|---|---|
| **Pentium II** — `Cpu` в [cpu.hpp](C:/Work/oldbox/src/cpu.hpp#L131-L192) | Все 12 строк контрактной таблицы: INTR/LINT0, NMI/LINT1, SMI#, INTA, INIT#, RESET#, A20M#, STPCLK#, FLUSH#, IGNNE#, FERR#, PICD | Host-шина GTL+ только через `Bus`; BCLK/PICCLK; JTAG; AERR#/BERR#/BINIT#/MCERR#; VID/питание/тест; PICD — только номер вектора, не serial-протокол | Боковая группа — да, полный набор — нет |
| **82443BX** — `I440BX`, `AgpBridge` в [chipset.hpp](C:/Work/oldbox/src/chipset.hpp#L26-L128) | `set_serr_callback` = SERR#; два strap-параметра конструктора (AGP_DISABLE, 100 МГц) | Host, DRAM (RAS#/CAS#/WE/MD/MECC), PCI, AGP, PHOLD#/PHLDA#, PREQ/PGNT, WSC#, клоки, PCIRST#, CLKRUN#, SUSTAT#, BXPWROK, большинство strap-входов | Нет |
| **PIIX4 / 82371EB** — `Piix4` и подблоки в [piix4.hpp](C:/Work/oldbox/src/piix4.hpp#L31-L150) | `set_irq`, `set_pirq`, `set_iochk`, `set_serr`, `set_ferr`, `set_ring`, `set_lid`, `set_power_button`, `set_thermal`, `set_extsmi`, `set_smbalert`, `set_gpi`; callbacks NMI, SMI#, A20M#, SCI | PCI/ISA/IDE/USB-выводы; клоки; CPU_STP#/PCI_STP#/ZZ/SLP#/STPCLK#/PCIRST#/RSTDRV/SPKR; PWROK/RSMRST#/CONFIG; A20GATE/RCIN#/KBCCS# спрятаны внутри; SMBCLK/SMBDATA; SERIRQ; APICREQ#/ACK#/CS#; SUSA/B/C и SUS_STAT только геттерами | Частично |
| **LM78** — `Lm78` в [lm78.hpp](C:/Work/oldbox/src/lm78.hpp#L81-L129) | Все цифровые боковые входы/выходы и функциональные аналоговые входы; SMI#, NMI/IRQ#, RESET#, Power Switch Bypass# — callbacks с проверкой уровня | ISA- и SMBus-выводы транзакционные (`io_read8`/`io_write8`, serial hooks); NTEST не моделируется; FB5/FB6 только через расчёт `set_negative_supply`; питание/земля | Почти да |
| **S3 Trio64** — `S3Trio64` в [s3_trio64.hpp](C:/Work/oldbox/src/s3_trio64.hpp#L54-L69) | INTA# через `IrqFn`; SENSE; General Input Port | Аналоговые RGB, HSYNC/VSYNC/BLANK, PA[15:0]/feature connector, genlock, видеопамять PD/MA/RAS/CAS/WE/OE, XIN/XOUT, VCLK; PCI-выводы | Нет |
| **3dfx Voodoo SST-1** — `Voodoo` в [voodoo.hpp](C:/Work/oldbox/src/voodoo.hpp#L13-L44) | PCI-конфигурация, `MemoryDevice`, `VideoSource::frame()`; состояние passthrough | Вход VGA pass-through, DAC/монитор, связь FBI↔TREX, выводы памяти/клоков | Нет |
| **YMF262 / OPL3** — `Opl3` в [opl3.hpp](C:/Work/oldbox/src/opl3.hpp#L35-L72) | `write_index`/`write_data`/`read_status`, `reset`, `tick`, `render` | Вывод /IRQ, последовательный DAC-интерфейс DOAB/DOCD/φSY/SMPAC/SMPBD, пин-уровень /CS, /RD, /WR, A0, A1, D0–D7, TEST, φM | Частично |
| **AWE64 / EMU8000** — [audio.hpp](C:/Work/oldbox/src/audio.hpp#L20-L232) | Awe64: ISA I/O, `Dma&`, IRQ callback, CD-in, `render`; Emu8000: pointer/data-регистры и `render` | Пины карты и аналоговые входы/выходы; отдельный пиновый контракт EMU8000; AWE64 CQM не моделируется, вместо него YMF262 ([Readme.md](C:/Work/oldbox/Readme.md#L19)) | Нет, уровень карты |
| **82077AA FDC** — `FloppyController` в [storage.hpp](C:/Work/oldbox/src/storage.hpp#L311-L351) | I/O-порты, `Dma&`, IRQ callback, подключение носителя | Выводы привода DS/ME/HDSEL/STEP/DIR/WE/WRDATA/TRK0/INDEX/WP/RDATA/DSKCHG, кварц, RESET, режимные входы IDENT/MFM | Нет |
| **W83877TF / Super I/O** — `W83877TF` в [w83877tf.hpp](C:/Work/oldbox/src/w83877tf.hpp#L7-L23) | Только config-mode порты 250h–252h и 3F0h/3F1h | Host-шина, два UART, LPT, FDC, GPIO, IRQ/DMA-выводы | Нет |
| **8042** — `Keyboard` в [keyboard.hpp](C:/Work/oldbox/src/keyboard.hpp#L16-L33) | KIRQ/MIRQ, A20GATE, RCIN# — callbacks; методы со стороны PS/2 keyboard/mouse | ISA-выводы транзакционные; часть выводов 8042 спрятана внутри `Piix4`; электрическая сторона PS/2 не моделируется | Частично |
| **W29C020** — `Flash` в [flash.hpp](C:/Work/oldbox/src/flash.hpp#L14-L30) | `MemoryDevice::read8/write8`, командный автомат | CE#/OE#/WE#/WP#/RY/BY#, адресные/данные-выводы | Нет |

Подблоки PIIX4 тоже не имеют полного пинового контракта: у `Pic` есть `set_line`/INT-callback/`acknowledge`, но нет CAS/SP/EN и клоков; у `Pit` — `set_gate`/IRQ0-callback, но нет CLK/OUT1/OUT2 как линий; у `Rtc` — IRQ8 и регистровый доступ; у `Dma` — `set_dreq`, `acknowledge` и переносы, но нет DACK#/TC/EOP/HRQ/HLDA как выводов; у `Smbus` — транзакции и `set_alert`, но нет SMBCLK/SMBDATA; у `Uhci` — порты и IRQ/SMI/resume callbacks, но нет USBP0/1± и OC[1:0]#.

### Где «один-в-один» не получается даже у CPU

В [docs/cpu.md](C:/Work/oldbox/docs/cpu.md#L9-L23) и [pentium2-pinout.md](C:/Work/oldbox/specs/pentium2-pinout.md#L29-L49) контракт заявлен как «пины Slot 1 один-в-один». Фактически таблица покрывает только асинхронную группу. Host-шина, клоки, APIC-шина как физический serial-интерфейс, JTAG, VID, тестовые и питающие выводы отсутствуют. Это частично признано в самом документе в разделе «Упрощения относительно кремния» ([pentium2-pinout.md](C:/Work/oldbox/specs/pentium2-pinout.md#L55-L71)). Поэтому строгая идентичность набора API и всего набора выводов Slot 1 не выполняется: совпадает только выбранное подмножество.

### Состав модулей не повторяет состав микросхем

- Один чип разнесён по нескольким файлам: PIIX4 — `piix4`, `pic`, `pit`, `rtc`, `dma`, `smbus`, `usb`, `ata` (в `storage.hpp`), `keyboard`; CPU — `cpu`, `cpu_0f`, `cpu_system`, `cpu_x87`, `cpu_apic`.
- Несколько физических устройств объединены в один класс: `Voodoo` — FBI и TREX из SST-1; `Awe64` — DSP, CT1745, MPU-401; `AtaController` — IDE-функция PIIX4 и накопители; `FloppyController` — контроллер и носители; `Keyboard` — 8042 и PS/2-устройства; `Piix4` — сам PIIX4 и внешний 8042.
- Нет отдельных заголовков у `i440bx`, `ata`, `floppy`, `awe64`, `emu8000`: их классы объявлены в [chipset.hpp](C:/Work/oldbox/src/chipset.hpp), [storage.hpp](C:/Work/oldbox/src/storage.hpp), [audio.hpp](C:/Work/oldbox/src/audio.hpp). Это допустимая организация кода, но она скрывает границу «микросхема ↔ модуль».
- Не покрыты модулями: MAX1617 (датчик температуры ядра), UART- и LPT-функции Super I/O; клок-генератор представлен не как отдельный класс, а массивом регистров внутри `Smbus`.

### Фактическая разводка в `Machine` уже́ набора API

- Прямые пиновые связи CPU↔PIIX4 сделаны в [machine.cpp](C:/Work/oldbox/src/machine.cpp#L68-L94): INTR, NMI, SMI#, A20M#, INIT#/RESET#, FERR#/IGNNE#. Это соответствует таблице pinout.
- IRQ-линии S3, ATA, FDC и AWE64 идут **напрямую в `pic()`**, минуя входы PIIX4: [machine.cpp](C:/Work/oldbox/src/machine.cpp#L53-L57) и [machine.cpp](C:/Work/oldbox/src/machine.cpp#L410-L411). `Piix4::set_irq` для них не используется, `set_pirq` задействован только для USB PIRQD. В частности, PCI INTA# S3 Trio64 не проходит через PIRQ[A:D]# и регистры PIRQRC: он сразу превращается в готовую ISA-линию PIC. С точки зрения пинового контракта PIIX4 это важное расхождение.
- У LM78 в `Machine` подключены только ISA-окно и SMBus-привязка ([machine.cpp](C:/Work/oldbox/src/machine.cpp#L196), [machine.cpp](C:/Work/oldbox/src/machine.cpp#L447)). Выходы SMI#, NMI/IRQ#, RESET#, Power Switch Bypass# ни к чему не подключены; входы температуры/напряжений/вентиляторов также никто не задаёт. API богаче фактической схемы.
- Входы power management PIIX4 (`set_lid`, `set_power_button`, `set_thermal`, `set_ring`, `set_extsmi`, `set_smbalert`, часть GPI) в `src/` не вызываются; эти линии не сформированы. Большинство выходов `SUSA/B/C`, `SUS_STAT#`, `CPU_STP#`/`PCI_STP#`/`SLP#`/`STPCLK#` либо только читаются как регистровое состояние, либо не представлены.
- 8042 не является самостоятельным устройством верхнего уровня: он создан внутри `Piix4` и связан с ним приватными лямбдами ([piix4.cpp](C:/Work/oldbox/src/piix4.cpp#L126-L137)). Его A20GATE/RCIN#, а также KBCCS# со стороны PIIX4 не существуют как отдельные публичные пины, хотя по даташиту PIIX4 8042 — внешний чип через X-Bus.

### Идентичность железа reference board

Здесь набор модулей расходится с реальной платой не только по API:

- **Super I/O:** на фото платы читается **Winbond W83977TF-AW** ([фото](C:/Work/oldbox/specs/mb/pxl-20241103-124645756-6727c18d0ac9d064588091.jpg)), а модель и её даташит — **W83877TF** ([w83877tf.hpp](C:/Work/oldbox/src/w83877tf.hpp#L7-L23), [W83877TF datasheet](C:/Work/oldbox/specs/w83-877-td-63ed59190a37b701989616.pdf)). Модель Super I/O к тому же реализует только config mode, хотя в комментарии сама признаёт, что чип содержит FDC, два UART и LPT.
- **FDC:** FDC на плате входит в W83977TF, но в эмуляторе это отдельный `FloppyController`, описанный как Intel 82077AA. Отдельной микросхемы 82077AA на плате нет; функционально FDC совместим с 82077/765, но компоновка модулей не соответствует составу чипа.
- **SMBus-устройства:** по [pentium2-pinout.md](C:/Work/oldbox/specs/pentium2-pinout.md#L18-L20) на плате стоят **ICS 9250BF-16** и **MAX1617**. В модели SMBus есть SPD, LM78 и «ICS9248-95» по адресам 0x69 и 0x4C ([smbus.cpp](C:/Work/oldbox/src/smbus.cpp#L231)); MAX1617 отсутствует полностью. Набор устройств на шине и тип клок-генератора не совпадают с платой.
- **AWE64:** по проекту CQM не моделируется, а вместо него стоит полноценный YMF262/OPL3 ([Readme.md](C:/Work/oldbox/Readme.md#L19)). Для OPL-совместимости это функциональная замена, но состав микросхем карты она не повторяет; DAC-интерфейс YMF262 в интеграции с картой не пиновый, а поток сэмплов.
- **PIIX4:** на плате — 82371EB (PIIX4E), и `Piix4` в конструкторе называет себя «82371EB PIIX4E» ([piix4.cpp](C:/Work/oldbox/src/piix4.cpp#L139)), тогда как `Readme.md` и transcribed-спека говорят о 82371AB ([Readme.md](C:/Work/oldbox/Readme.md#L13), [piix.md](C:/Work/oldbox/specs/piix.md#L1-L7)); отдельный `FW82371EB.PDF` в `specs/` есть, но не транскрибирован. На вывод о неполной пиновой идентичности это не влияет, но ревизия чипа в документации неоднозначна.

### Оговорка по источникам

В наборе `specs/mb/` есть противоречие: руководство [bxam…pdf](C:/Work/oldbox/specs/mb/bxam-6292878438627290308580.pdf) в разделе Features говорит о VIA Apollo Pro 692/596, тогда как фото платы и [i440bx.md](C:/Work/oldbox/specs/i440bx.md) показывают Intel 82443BX + 82371EB. Для инвентаризации микросхем в этом отчёте использовано фото платы, а не текст этого руководства.

**Итог:** контракты эмулятора — функциональные и регистрово-транзакционные, а не пиновые. Набор API не идентичен набору сигналов; ближе всего к совпадению находятся только боковые сигналы `Cpu` и цифровые боковые линии `Lm78`. Дополнительно фактические связи `Machine` используют не все объявленные API, а часть чипов reference board заменена моделями других ревизий или типов.