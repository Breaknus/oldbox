# Windows 95 OSR2 setup: history of blockers

> Состояние на декабрь 2026: блокеры DOSX устранены (см. ниже), загрузка
> установленной Windows 95 в Normal режиме работает. Защищённый IDE
> обслуживает только первичный канал; **в защищённом режиме CD-ROM в
> проводнике отсутствует**, но real-mode обход (QCDROM+MSCDEX из
> CONFIG.SYS/AUTOEXEC.BAT на C:) повторно применён 12.12.2026 — CD виден
> в пунктах 11 и 13 `run.bat`. Полное расследование в конце этого файла
> («Blocker: CD-ROM не виден в проводнике»).

> Состояние на конец ноября 2026: описанные ниже блокеры DOSX устранены
> исправлениями CPU (LAR для дескрипторов с P=0, доставка #UD, RETF на
> not-present LDT-селектор с сохранением кадра, call gate с RPL=3 на ring-0
> цель).  Setup проходит лицензию, анализ конфигурации и полное копирование
> файлов; актуальный журнал — [docs/dosx-investigation.md](dosx-investigation.md).
> Отдельный блокер загрузки с IDE-диска (`DISK BOOT FAILURE`) исправлен в
> модели ATA: после сброса регистр Error содержит диагностический код 01h —
> см. [specs/ata-ide.md](../specs/ata-ide.md).
> Декабрь 2026: загрузка установленной Windows 95 в Normal режиме тоже
> исправлена — три дефекта эмулятора (область сохранения SMM, состояние
> SMI-логики PIIX4 после сброса, ширина обращений в окне A0000h-BFFFFh);
> итог и отмена прежних «корневых причин» — в финальном разделе
> [docs/dosx-investigation.md](dosx-investigation.md).

Этот файл сохраняет историю первоначального блокера (нулевой LDT-алиас
DOSX).  Все гостевые обходы (identity-перенос LDT, посев shadow, fallback
сырых селекторов, фрагментатор XMS, заранее заполненный C:) удалены;
остались только исправления CPU/эмулятора и диагностика только для чтения.

## Symptom

DOSX (the Windows 95 standard-mode DOS extender) builds an LDT alias for a
real-mode code segment and the monitor jumps into it:

```
lcall 0x0387:0x0B7E          ; alias CS base 0x0040DE20, limit 0x2ABF
```

The alias block is zero.  Execution walks through zero bytes until the limit
and faults:

```
EXC 13  csip=0387:2AC0  op=00...   Standard Mode: Fault outside of MS-DOS Extender
```

## What has been verified (emulator side)

* XMS `MoveExtendedMemoryBlock` (HIMEM) copies data correctly (dedicated COM
  test moves a pattern to an XMS block and back, buffers compare equal).
* Protected-mode `rep movsd` above 1 MB copies correctly
  (`mode_protected_rep_movsd_above_1mb`).
* `repe cmpsb` and `rep movsb` behave per specification.
* `LAR`/`LSL` and outer-ring `IRET` (IOPL/IF) were fixed; `FE /2../7` now
  raises `#UD`.
* A20-off alias (`0x00DE20`) does not contain the copy either.
* DOSX does **not** install an INT 21 hook in the IVT before the EXEC; the
  only IVT[0x21] write from its stub (`4DFA:0924`) restores the DOS vector
  during the fatal-error cleanup.
* The loader EXECs `C:\WININST0.400\krnl386.exe` (`INT 21 AX=4B00` from
  `4DFA:00EF`).  DOS loads it low (segment 0x387); the high block stays empty.
* The `INT 21 AX=3F` from `5EDB:1AD4` is a SYSTEM.INI read into the low
  bounce buffer `0x666F0`, not the kernel image.

## Where the missing copy must be

The block base `0x0040DE20` is installed by DOSX's internal DPMI Set Descriptor
(`0x37F:0x2B77`); it is not derived through the public INT 31 set-base path
(only selectors 0x277/0x33F get low bases through `INT 31 AX=0007/0008`, and
`INT 31 AX=000A` is used once for 0x307).  Therefore the transfer of the
real-mode segment into `0x0040DE20` is internal DOSX/KRNL386 loader logic.

The next step is to trace that internal loader (protected CS 0x53/0x307), find
the transfer and the condition that skips it.  No guest-state substitution is
acceptable as a fix.

## Blocker: CD-ROM не виден в проводнике (декабрь 2026)

### Состояние после «ata fixes» 12.12.2026 (трассы I/O полной загрузки)

Трассы `--trace-io 170-177,376,1f0-1f7,3f6,f000-f00f` + `--trace-irq 14,15`
headless-загрузок конфигурации пункта 13 `run.bat` (win95-hdd.img +
WORLD9 на вторичном мастере, 130–160 с):

- **Первый слой (конфликт фиктивных BAR) устранён.**  BOOTLOG.TXT теперь
  показывает `Init Success esdi_506.pdr` + `INITCOMPLETESUCCESS = ESDI_506`,
  IOS.LOG не создаётся; первичный канал обслуживается защищённым esdi_506
  (сегмент VMM ring-0 0028: ~1.3 млн обращений к 1F0h за 130 с).  Пункты
  1/3/4 ниже («весь IDE через real mode», «esdi валится до всякого обращения
  к портам при NoIDE=1») относятся к сборке до удаления BAR — на текущей
  сборке NoIDE=1 инициализации esdi_506 больше не мешает.
- **CD нет потому, что вторичный канал esdi_506 не зондирует вовсе**: за 130 с
  ноль обращений из защищённого режима к 170h/376h и ноль IRQ 15.  BIOS сам
  обнаруживает привод в POST (выбор A0h, команда A1h Identify Packet, DRQ
  58h) — эмуляторная сторона (порты совместимости, PCI-заголовок PIIX4 IDE,
  ATAPI-сигнатура) отвечает корректно.  Список устройств esdi_506 строит из
  INT 13h/FDPT (там только диск 80h) и вторичную пару не проверяет; CDFS
  (cdfs.vxd/necatapi.vxd) грузится, но ATAPI-устройство не регистрируется —
  буквы D: нет.
- **Второй слой не устранён фиксами ATA.**  Повторный эксперимент NoIDE=0
  (патч байта значения в SYSTEM.DAT копии образа) на текущей сборке
  воспроизводит п.5 один в один: esdi_506 не стартует (0 обращений из
  защищённого режима), ATA-команды только от BIOS до t≈97, затем программное
  выключение (PM state=SOFF, CPU в реальном режиме в цикле выключения).
- **Real-mode обход утерян и повторно применён.**  QCDROM.SYS и MSCDEX.EXE
  в C:\WINDOWS\COMMAND уцелели бит-в-бит с дискетой, но строки в
  CONFIG.SYS/AUTOEXEC.BAT затёрты (вероятно, при переустановке/восстановлении
  образа).  После повторной инъекции помеченных `rem oldbox-cd:` строк
  загрузка пункта 13 держит GUI сколь угодно долго (PM state=on на t=150),
  QCDROM шлёт ATAPI-пакеты (команда A0h, сегмент 06b5: ~625 тыс. обращений
  к 170h) — CD снова виден как D:.

### Цепочка симптомов (все шаги подтверждены образами и трассами; сборка до «ata fixes» 12.12.2026)

1. `C:\BOOTLOG.TXT` каждой загрузки: `Init Failure esdi_506.pdr` — **два
   экземпляра** (оба канала). `C:\WINDOWS\IOS.LOG`: «Unit 00/01/02 going
   through real mode drivers» — весь IDE работает в режиме совместимости
   MS-DOS через BIOS INT 13h; C: поэтому работает, а ATAPI-привод на
   вторичном мастере в защищённом режиме не опрашивается и CDFS не создаёт
   букву `D:`.
2. Реального запасного пути нет: `CONFIG.SYS`/`AUTOEXEC.BAT` на C: не
   содержат QCDROM/MSCDEX (setup их не сохранил; `DETLOG.TXT`:
   `SetVar: CDROM_Any=` пуст).
3. В `C:\CONFIG.SYS`-стиле реестра: **`HKLM\System\CurrentControlSet\Services\VxD\IOS` содержит
   значение `NoIDE = 1`** (найдено в SYSTEM.DAT, подтверждено Hex-дампом).
   Это документированный флаг «запретить защищённый IDE»: IOS с ним
   умышленно валит `esdi_506.pdr` на инициализации **до всякого обращения
   к портам** (трассы I/O: ноль обращений к 1F0h/170h/BMIA из защищённого
   режима; команды ATA в трассе — только от BIOS, `pc=f000`).
4. Реверс `esdi_506.pdr` (вытянут из образа, capstone): функция
   классификации диска по списку сигнатур {ёмкость, контрольная сумма
   первого сектора} (`call 0x43c2`) при бите `0x40` («NoIDE») в контексте
   IOS возвращает `al=1`, после чего инициализация прерывается; при снятом
   бите инициализация продолжается до чтения альтернативного статуса и
   ATAPI-сигнатуры (`in al,dx; cmp al,0x50/0xeb/0x14`).
5. Эксперимент: `NoIDE=0` в копии SYSTEM.DAT → Windows начинает
   переконфигурацию IDE, но **уходит в программное выключение** в первые
   ~90 секунд (экран «Теперь питание компьютера можно отключить», CPU
   в цикле `0f99`, BOOTLOG.TXT удалён при чистом shutdown). То есть под
   заглушкой NoIDE остаётся второй слой: собственная safe-проверка IOS/esdi
   всё ещё не проходит на исправленной сборке — при этом портами она также
   не касается (команды ATA в трассе только от BIOS до t≈40, дальше ноль).

### Причинно-следственная связь с фиктивными BAR

Модель PIIX4 IDE раньше рекламировала четыре перемещаемые BAR каналов
(10h–1Ch), которых у 82371AB нет (см. [../specs/ata-ide.md](../specs/ata-ide.md)).
Окно 4-байтового BAR при базовом 3F6h декодирует 3F4h–3F7h — диапазон
портов флоппи; PCI-арбитр Windows не может назначить такие ресурсы, функция
IDE целиком теряет конфигурацию, esdi_506 не проходит инициализацию. BAR
убраны (тест `ata_pci_config_compat_channels`), но штамп `NoIDE=1` в
реестре гостя остался с эпохи старой сборки, а его снятие показывает
следующий слой (п. 5) — точное место оставшейся safe-проверки не
локализовано.

### Быстрый обход для существующей установки (декабрь 2026, применён; утерян при переустановке образа, повторно применён 12.12.2026)

Пока второй слой не починен, CD доступен через real-mode путь: в образ
установленной системы инъекцией добавлены `C:\WINDOWS\COMMAND\QCDROM.SYS`
(из `assets/floppy/msdos7-win95.img`) и строки

    CONFIG.SYS:   DEVICE=C:\WINDOWS\COMMAND\QCDROM.SYS /D:OLDBOX /UX
    AUTOEXEC.BAT: C:\WINDOWS\COMMAND\MSCDEX.EXE /D:OLDBOX /L:D

(помечены `rem oldbox-cd:`). MSCDEX-диск Windows интегрирует в проводник
даже при мёртвом защищённом IDE. Откат: удалить две помеченные строки и
`QCDROM.SYS`.

### Что дальше

- **Переустановка Windows 95 на исправленной сборке** — самый надёжный путь
  (детекция setup пройдёт уже без конфликта ресурсов).
- Разовая регенерация в госте (удалить `NoIDE`, дать Windows пере-детектить
  IDE при мониторе и мыши — диалоги переконфигурации в headless не
  отработать) — может вскрыть и вциклится в тот же shutdown, пока не
  найдено место оставшейся safe-проверки.
- Для доступа к CD до починки — пункт 11 `run.bat` (MS-DOS 7 дискета с
  QCDROM+MSCDEX, CD виден как D: уже в DOS).

### Материалы расследования

`temp/` (восстановимо из образа): `esdi_506.pdr` (capstone-дизассемблер),
`w95-system.dat`, `w95-mshdc.inf`, выжимки DETLOG/BOOTLOG/SETUPLOG.
Ключевые адреса esdi_506: классификация `0x43c2` (список сигнатур из
`[ios+0x1374]+0x38`, записи 0xB байт), FDPT-чтение INT 41h/46h (`0x104`/
`0x118` → `0x4726`, валидатор всегда `clc`), проверка CMOS-суммы 10h–2Dh
(`0x4870`; на текущем образе сумма не совпадает — 0x7BE против 0xFE07),
ATAPI-сигнатура `0x422f`.

## Запуск INSTALL.EXE с CD в сеансе MS-DOS Windows 95 (декабрь 2026, расследование)

Симптом: пункт 13 `run.bat`, в проводнике запускается `D:\INSTALL.EXE`
(WORLD9) — программа не стартует; проявления разные от запуска к запуску:
фатальная ошибка 0E в ring-0, «Программа выполнила некорректную операцию
… попытка исполнить недопустимую инструкцию FF33:0005», зависание сеанса.
Воспроизведено и на `copy d:\install.exe c:` в «Сеансе MS-DOS».

### Что известно про файл

`INSTALL.EXE` на WORLD9 — **файл размером с весь диск**: запись в корневом
каталоге ISO (host-файл `WORLD9.bin`, LBA 20) задаёт ext_lba=21 и размер
679 442 351 байт (флаги 0xFD, формат записей каталога нестандартно короткий,
-5 байт от стандартных). Это фирменный паттерн сборок: валидный MZ-стаб
(~6.5 КиБ загрузки) читает остальную часть диска как данные через MSCDEX.
`copy` такого файла = ~332 000 секторов через форвардинг MSCDEX в глобальном
DOS VM (~10 минут эмулированного времени). Мелкие копии (AUTORUN.INF 29 байт,
SETUP-эквиваленты) проходят; большой файл рвёт сеанс через ~5-25 с
(~2500-12000 форвардингов) — отсюда «каждый раз разные».

### Проверено и исключено

- **CD-данные не искажаются**: READ(10) LBA 20 через модель ATAPI возвращает
  байт-в-байт содержимое host-файла (диагностическая проверка, 0 различий);
  суммы размеров в DIR гостя (29 + 679 442 351 = 679 442 380) сходятся
  с каталогом ISO точно.
- **Paging эмулятора корректен**: PTE страницы C5D9F000 в гостевых таблицах
  (CR3 0x456000 из save-state) честно not-present — VMM сам разыменовывает
  несуществующую память.
- **Стек V86 не переполняется**: под watch адреса кадров стоят на месте
  (0x18DFF-0x18E78, константа), кадры сбалансированы.
- **Исправлен попутный дефект ATAPI**: модель писала фазовый маркер в Byte
  Count (+4) вместо Interrupt Reason в Sector Count (+2); QCDROM читал
  BC=0x0802 вместо 0x0800 и гонял drain-цикл. Исправлено и покрыто тестами
  (`atapi_data_in_reports_byte_count_and_interrupt_reason`,
  `atapi_byte_count_limit_splits_large_read_into_blocks`) — см.
  [specs/ata-ide.md](../specs/ata-ide.md). Крах этот фикс не убирает.
- **Порча зеркального сегмента 1723 наблюдена** (голова 1723:0000-0x0220
  затёрта в одном из крахов; в здоровых сессиях там нули), но watch
  phys 0x17230-0x27230 в другом прогоне поймал только кадры отражений на
  стеке — адрес порчи варьируется от запуска к запуску.

### Наблюдения watch (169 568 записей за копирование)

Пишуat: отражатель VMM `c000253c/c0002575`, «сборщик кадров» `c002defd-3f`,
BIOS `f000:a59b/a59c`, `f000:9d0b/9d2e/9d6b/9d75/a076`, V86-хук `0db2:10f-12e`
— все строят кадры {F000:9Dxx, F000:A04A, F000:ED4E, FD2F:2827, флаги 3246}
на стеке бокса с каденцией ~10 мс. Сегмент FF33 в записях не встречается
ни разу — прыжок на FF33:0005 приходит из указателя вне наблюдаемого региона
(ring-0 таблицы VMM в high memory типа 0xC13C2004 — см. раунды 3/6
в [dosx-investigation.md](dosx-investigation.md)).

### Следующий шаг

Ловля порчащей записи в ring-0 таблицах форвардинга: `--instr-log` с
`--trace-start`/`--trace-limit` в окне копирования (ограничить объём),
либо watch конкретной физической страницы таблицы bounce (адрес из
`jmp [ebp*8+0xC13C2004]`), либо_exc-trace по вектору 6 с гейтом
`--trace-start` точно на момент #UD (шторм штатных #UD забирает бюджет
512 записей за ~25 мс, поэтому гейт должен открываться внутри ~25 мс-окна
краха — надёжнее брейкпоинт по адресу стаба, который известен из «Подробнее»
диалога краха: ff33:0005).
Рабочий комплект: `temp/w95dbg2/` (копия HDD, чекпоинт рабочего стола v8
`w95-desktop3.state`, состояния крахов, трассы, методика прогонов).
