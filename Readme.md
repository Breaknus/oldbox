# oldbox

`oldbox` — эмулятор IBM PC-совместимого компьютера 1998 года на C++20 с
SDL3-фронтендом. Проект написан с нуля по первичным спецификациям из `specs/`;
код других эмуляторов не использовался.

Целевая машина — **Reference Board** (EPoX/ProNiX EP-61BXA-M, i440BX) в
следующей конфигурации:

| Компонент | Реализация |
|---|---|
| CPU | Pentium II 233 MHz (Klamath) или 333 MHz (Deschutes), интерпретатор IA-32 и JIT на поддерживаемых хостах AArch64 и x86-64 |
| Chipset | Intel 82443BX + 82371AB PIIX4 (PCI, ISA, IDE, PIC, PIT, RTC, DMA, SMBus, 8042) |
| Hardware monitor | National LM78 (ISA 290h–297h и SMBus 2Dh; см. [docs/lm78.md](docs/lm78.md)) |
| RAM | 32/64 MiB SDRAM (настраивается, 8–512 MiB), 3 slot |
| Flash | W29C020-12 (2MBit) |
| 2D video | S3 Trio64 (86C764), 4 MiB VRAM, VGA + S3 2D engine |
| 3D video | 3dfx Voodoo Graphics (SST-1, Diamond Monster 3D), 4 MiB, программный растеризатор с поддержкой 1–4 потоков |
| Audio | Creative Sound Blaster AWE64 Gold: SB16 DSP, CT1745 mixer, CD-вход (CD-DA), MPU-401, EMU8000, полноценный OPL3 (YMF262) в отдельном модуле ([docs/opl3.md](docs/opl3.md); AWE64 CQM не моделируется) |
| Storage | PIIX4 IDE (PIO), ATA/ATAPI CD-ROM (ISO и BIN/CUE с CD-DA), 82077AA FDC 1.44 MiB |
| Input | PS/2 keyboard + PS/2 mouse через 8042 |
| Firmware | Award BIOS из `specs/`, S3 Trio64 option ROM |

## Быстрый старт

Требования: CMake ≥ 3.25, компилятор с C++20, Python 3.

Сборка на Apple Silicon и запуск `OldBox.app` из Finder описаны в
[docs/macos.md](docs/macos.md). Пресет сборки — `macos-release`.

Windows-сборка (Visual Studio 2026, MSVC, без `as`/`ld`) описана в
[docs/windows.md](docs/windows.md):
`build-windows.bat` или `cmake --preset windows-vs2026` + `cmake --build --preset windows-vs2026-release`.
После настройки откройте готовое решение [`oldbox.slnx`](oldbox.slnx) в
корне (VS2026).
Готовый бинарник Windows — `build\vs2026\Release\oldbox.exe`; быстрый запуск
оригинального Award BIOS в окне — `run.bat` (меню: обычный запуск, автовход в
Setup по Del, FreeDOS-дискета, headless-проверка). В эмуляторе: `F2` —
консоль команд (CLI), `F3` — панель счётчиков производительности, `F11` —
полный экран, `F12` — скриншот в `oldbox-screenshot.bmp`. Горячей клавиши
выхода нет:
окно закрывается только крестиком, а `Esc` и остальные клавиши уходят гостю.
Запуск `oldbox.exe` **без параметров** (или с `--launcher`) открывает
локальную библиотеку игр: плитки с обложками, страницу игры со сканами
диска/обложки/задней стороны и описанием, выбор HDD и загрузочной дискеты,
создание нового пустого HDD-образа ползунком размера (16 МБ…8 ГБ, эквивалент
`tools/make_hdd.py`; разметка — в гостевой ОС),
проверку совместимости и импорт новых игр с автоматической обработкой
сканов (поворот, восстановление обрезанного края диска, прозрачность вне
диска, выравнивание обложек), в том числе многодисковых коллекций с
отдельными сканами и выбором диска, а также просмотр дополнительных
сканов (страниц буклетов и внутренних сторон обложек) и японские символы
в описаниях (fallback-шрифт Sawarabi Gothic). Обложка, скан диска и
задняя обложка на странице игры открываются в увеличении по клику,
между сканами можно листать (стрелки, колесо, кнопки). В лаунчере есть выбор темы
оформления: «Синяя сталь», «Изумрудный терминал», «Ультрафиолет»,
«Ледяной горизонт» и пользовательская «Стиль неон панк Бегущий по Лезвию»;
выбор сохраняется в настройках. В библиотеке есть фильтр «Показывать только
игры CD» и масштабирование плиток через Ctrl+колесо (сохраняется между
запусками). База хранится в
`assets/launcher/library.json`, сканы — в `assets/launcher/scans/`, папки с
образами задаются в самом лаунчере (в меню `run.bat` это пункт 14). Встроенный
браузер образов прокручивается колесом, клавишами ↑/↓/PgUp/PgDn и ползунком
(клик по дорожке прыгает в позицию, зажатие тащит ползунок). Формат
базы, быстрые отпечатки дампов и
пакетный инструмент `oldbox_scans` описаны в
[docs/launcher.md](docs/launcher.md).
Настройки BIOS/CMOS сохраняются между запусками в
`assets\cmos\cmos.bin` (256 байт battery-backed NVRAM PIIX4: standard +
extended bank). Образ читается после начального сброса и пишется при выходе;
`--cmos-image FILE` задаёт другой файл, `--no-cmos-image` отключает
хранение. Формат и спецификация — в [docs/cmos.md](docs/cmos.md).
Жёсткий диск: `assets\hdd\oldbox-hdd-500mb.img` — 500 МБ raw-образ
(таблица разделов MBR, раздел FAT16), подключается опцией `--hdd FILE` как
Primary Master (BIOS определяет его как `LBA, Mode 4, 524MB`; параметры primary
master пишутся в CMOS при сбросе, поэтому C: переживает `Save & Exit Setup`).
Состояние исследования установки Windows 95 — в
[docs/win95-blocker.md](docs/win95-blocker.md) и
[docs/dosx-investigation.md](docs/dosx-investigation.md).  Исправления CPU,
сделавшие установку работоспособной: `RETF` на not-present LDT-селектор
оставляет кадр возврата для #NP-обработчика (SUWIN на 19%), а call gate на
ring-0 цель с RPL=3 больше не сравнивает RPL цели с новым CPL (SYSDETMG,
WINSETUP на 0147:00CA).  После них Setup проходит лицензию, анализ
конфигурации, полное копирование файлов и финальные страницы мастера;
установка с диска `C:\Isos\Windows95OSR2.iso` на чистый
`assets\hdd\win95-hdd.img` доходит до перезагрузки.  Установленная Windows 95
грузится до рабочего стола в Normal режиме — и с HDD (пункт 13 в run.bat: без
дискеты, F1 мимо «Floppy disk(s) fail», к вторичному мастеру подключён диск
WORLD9 — образ ищется как в `run-world9.bat`: переменная `WORLD9` либо
`C:\Isos\WORLD9.iso`/`.bin`/`.cue`; не найден — запуск без CD-ROM), и с
дискеты MS-DOS 7 (`c:` → `win`).
Этому мешали три дефекта эмулятора, найденные по трассам POST и GUI-фазы:
область сохранения состояния SMM лежала не в верхних 512 байтах SMRAM, и
Award POST не мог перенести SMBASE из `30000h` в `0A0000h`; логика SMI
PIIX4 после сброса была «разряжена» (нужна была запись EOS, а POST пишет
APMC раньше), и первый SMI терялся; окно compatible SMRAM 440BX разбивало
16/32-битные обращения к `A0000h` на байты, и команды движка S3 через
MMIO-оверлей выполнялись как NOP — GDI ничего не рисовал.  Все три
исправлены, каждый закрыт регрессионным тестом.  Подробности —
[docs/dosx-investigation.md](docs/dosx-investigation.md), снимок —
[docs/screens/win95-desktop.png](docs/screens/win95-desktop.png).
Сессию завершайте через «Пуск → Завершение работы» и закрывайте окно после
того, как экран погаснет.  Если закрыть окно при работающей Windows, следующий
запуск печатает «Работа Windows завершена некорректно»: нажмите любую клавишу,
в ScanDisk ответьте «Удалить» (L), затем «Без Undo» (S) — Windows загрузится
в Normal режиме; после такого ремонта сообщение выводится ещё один раз
(ScanDisk ошибок уже не находит).
Диалог «Вставка
диска» (создание системной дискеты) закрывайте клавишей Esc или кнопкой
«Отмена».  Курсор на рабочем столе рисуется аппаратным курсором S3; его
слова AND/XOR хранятся в естественном битмапном порядке — ранний
«расщеплённый» курсор был ошибкой чтения этих слов в render_hw_cursor
(декабрь 2026, см. [docs/s3.md](docs/s3.md), раздел 13).  Запуск
приложений тоже «замораживал» экран: GDI рисует через банковое окно
`A0000h` драйвера s3.drv (64-КиБ страницы `CR35`/`CR51`), а модель S3
декодировала это окно неправильно; кроме того, строки монохромных данных
движка считались с заполнением, которого драйвер не посылает.  Исправлено
([docs/s3.md](docs/s3.md), раздел 14): меню «Пуск», подменю, диалог
«Запуск программы», «Мой компьютер» и сеанс MS-DOS открываются — снимки
[docs/screens/win95-start-menu.png](docs/screens/win95-start-menu.png) и
[docs/screens/win95-mycomputer.png](docs/screens/win95-mycomputer.png).
DOS-программы с CD запускаются из «Сеанса MS-DOS» (`D:\INSTALL.EXE` диска
WORLD9, пункт 13): раньше первый же запуск ронял систему фатальной ошибкой 0E
`0028:C5D9F1FD`, потому что fault в ядре CPU не был точным — VDD Windows 95
восстанавливал образ регистров VM командами `pop` в выгруженную страницу, и
после обработки #PF команда выполнялась второй раз с уже сдвинутым стеком.
Теперь регистры откатываются к состоянию перед командой
([specs/cpu-exceptions.md](specs/cpu-exceptions.md),
[docs/win95-blocker.md](docs/win95-blocker.md)); INSTALL.EXE показывает свой
экран «Security System», сеанс возвращается в окно по Alt+Enter.
Сценариям без окна нужно удержание `--key-hold 0.08`: мгновенно нажатый
Ctrl+Esc зависит от фазы цикла простоя Windows 95
([docs/console.md](docs/console.md)).

Установка Windows 98 SE идёт тем же пунктом 11 (`C:\Isos\win98se.iso`):
после текстовой фазы наберите `c:` и `win`.  GUI-мастер открывается на
странице «User Information».  Установленная Windows 98 с драйвером S3
загружается до рабочего стола: раньше экран оставался чёрным, потому что
драйвер S3 Windows 9x возит графический движок через MMIO-оверлей окна
A0000h (Section 13.3.1, Table 13-1: GP_STAT `9AE8h` по адресу `A9AE8h`),
а эмулятор отдавал там байты видеопамяти — драйвер вечно видел
«движок занят» и не рисовал.  Теперь оверлей диспетчеризуется в движок.
Подробности — [docs/s3.md](docs/s3.md).  Раньше здесь наступало зависание: VMM
Windows 9x помечает NT=1 кадры V86, а эмулятор не сбрасывал NT при входе в
обработчик прерывания/исключения.  Обработчик `pushf` возвращал NT=1 в
кадр, `IRET` пытался выполнить вложенный task switch через пустую link-
запись TSS и уходил в цикл #GP(0), пока ring-0 стек не переполнялся
(`A fatal exception 0D at 0028:C00015E1 in VXD VMM(01)`).  Теперь NT
сбрасывается по Intel SDM Vol. 3, 6.12.1.2; мастер принимает ввод и
переходит к странице Product Key.  Подробности —
[docs/dosx-investigation.md](docs/dosx-investigation.md).
На запросе «Вставка диска» (создание системного диска Windows 95) выбирайте
**Отмена**: установка продолжится без загрузочной дискеты. «OK» пытается
форматировать A:, где лежит загрузочная дискета MS-DOS, и затирает её.
Если это уже случилось, дискета восстанавливается командой
`python3 tools/make_msdos7_floppy.py`.
`assets\hdd\win95-hdd.img` уже размечен и отформатирован как FAT16 и пуст:
форматировать его не нужно. FreeDOS `FORMAT C:` на этом 500-МиБ разделе
создаёт FAT12 (FDISK так и показывает). Если образ испорчен, восстановите
его командой `python3 tools/make_win95_hdd.py`; скрипт проверяет FAT16 в
boot sector.
`Virus Warning` в BIOS Features Setup по умолчанию выключен
(`CMOS[3Ch] & 80h`); если он включён, boot sector не запишется без
подтверждения — см. [docs/cmos.md](docs/cmos.md#virus-warning-и-запись-boot-sector).

После завершения установки Award BIOS загружает систему с IDE-диска
напрямую: процедура INT 13h AH=00h (reset) после импульса SRST ждёт
диагностический код `01h` в регистре Error ATA-устройства, и INT 19h
передаёт управление MBR. Раньше модель возвращала там `00h`, BIOS сообщал
«reset failed» и печатал `DISK BOOT FAILURE` — детали в
[specs/ata-ide.md](specs/ata-ide.md). Пункт **12** остаётся запасным
вариантом: загрузочная дискета `assets\floppy\hddboot.img` читает MBR через
INT 13h и передаёт управление ему. Дискету собирает
`python3 tools/make_hddboot_floppy.py`.

Пункт 11 в `run.bat` — вариант установки: MS-DOS 7.
Загрузочная дискета `assets\floppy\msdos7-win95.img` собирается
`python3 tools/make_msdos7_floppy.py` (IO.SYS/MSDOS.SYS/COMMAND.COM из ISO,
boot sector MSWIN4.1 из FORMAT.COM, HIMEM.SYS, QCDROM, MSCDEX). На диске
OSR2.5 файлы лежат не в корне: `WIN95\FORMAT.COM` — отдельный файл, а
`command.com`/`winboot.sys` (это IO.SYS) и `himem.sys` — внутри
`WIN95\PRECOPY1.CAB` и `WIN95\WIN95_02.CAB`. Скрипт сам обходит дерево ISO и
распаковывает кабинеты (`expand.exe` в Windows, `cabextract` в Linux/WSL);
пути по умолчанию — `C:\Isos\Windows95OSR2.iso` и
`download\DOS Drivers.zip`. MS-DOS 7 загружается до `A:\>`, CD виден как D:,
Setup проходит лицензию и анализ конфигурации. При запросе «Вставка диска»
выбирайте «Отмена».
Отдельный `run-world9.bat` запускает игровую FreeDOS-дискету
`assets\floppy\freedos-games-cd.img` (HIMEMX + JEMM386 EMS + `MOUSE.COM`/`MOUSE.INI` + QCDROM + MSCDEX)
и диск `C:\Isos\WORLD9`: CD виден как D:, жёсткий диск — как C:.
Тот же диск WORLD9 подключает и пункт 13 `run.bat` — установленной Windows 95
(`--cdrom`, вторичный мастер). CD доступен через real-mode обход:
QCDROM+MSCDEX из CONFIG.SYS/AUTOEXEC.BAT на C: (строки помечены
`rem oldbox-cd:`). Защищённый IDE пока обслуживает только первичный канал
(esdi_506 второй канал не зондирует, CDFS букву D: не создаёт) — статус и
расследование в `docs/win95-blocker.md` (фиктивные BAR каналов PIIX4 IDE
убраны, esdi_506 теперь проходит инициализацию; снятие штампа `NoIDE=1`
вскрывает следующий слой — safe‑режим IOS всё ещё не проходит и система
уходит в программное выключение; для полноценного защищённого CD нужна
переустановка на исправленной сборке или разовая регенерация конфигурации
в госте).
В `A:\>` нужно набрать `D:` и `INSTALL.EXE`. Дискету собирает
`python3 tools/make_games_floppy.py --cd --out assets/floppy/freedos-games-cd.img`
(архив драйверов лежит в `download\DOS Drivers.zip`).
Дискета пункта 5 `run.bat` (`freedos-games.img`) собрана так же, плюс
`DEVICE=JEMM386.EXE RAM`: EMS-играм (The Elder Scrolls: Arena,
`C:\GAMES\ARENA`, запуск `A`) EMS-драйвер нужен — см.
[docs/arena.md](docs/arena.md).
Расследование падения The Secret of Monkey Island (`C:\GAMES\MONKEY_I`,
`monkey a v`): R6003 — аутентичная калибровка скорости, шторм #UD —
исследование продолжается: [docs/monkey-island.md](docs/monkey-island.md).
`run-homm2.bat` запускает Heroes of Might and Magic II (DOS) с той же
дискетой: C: — 500-МБ диск, D: — родной BIN/CUE
`C:\Isos\Heroes of Might and Magic 2.cue` (data-дорожка 2352 байта + 42
CD-DA дорожки). oldbox монтирует CUE напрямую, отдаёт data-дорожку как
2048-байтовые логические блоки и проигрывает аудио через CD-вход AWE64
(как четырёхконтактный кабель CD-ROM → звуковая карта). В `A:\>` нужно
набрать `D:`, затем `CD \HEROES2` и `INSTALL`; игра ставится в `C:\HEROES2`
(около 60 МБ), в звуковых настройках можно выбрать CD Audio.
`tools/extract_cd_iso.py` по-прежнему умеет вырезать data-дорожку в
2048-байтовый ISO для старых наборов ассетов.
SDL3 при отсутствии системного пакета скачивается CMake-ом (release 3.2.30).
На Linux без заголовков X11/Wayland SDL собирается в console-режиме; для окна
нужны `libx11-dev`/`libwayland-dev` (или Windows-сборка).

```bash
python3 tools/prepare_assets.py --floppy
# нужен FreeDOS-форматированный образ-основа (по умолчанию
# assets/floppy/awardflash1440.img; подойдёт любой FreeDOS 1.2 floppy)
python3 tools/make_freedos_floppy.py
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Запуск FreeDOS с настоящим Award-дампом (boot block загружает дискету и
передаёт управление FreeDOS; в конце виден промпт `A:\>`):

```bash
./build/oldbox --bios assets/bios/EP-ZXA.bin \
               --vga-bios assets/vga/S3Trio64_1_14-04.bin \
               --cpu 333 --memory 64 \
               --floppy assets/floppy/freedos1440.img
```

Для проверки без окна:

```bash
./build/oldbox --bios assets/bios/EP-ZXA.bin \
               --floppy assets/floppy/freedos1440.img \
               --headless --seconds 2 --dump-text
```

Если дамп не найден, эмулятор завершается с ошибкой: файл задаётся `--bios`
или автоматически ищется в `assets/bios/`.

Полезные режимы:

```bash
./build/oldbox --headless --seconds 5 --dump-text
./build/oldbox --headless --seconds 36 --floppy assets/floppy/freedos1440.img --dump-text
./build/oldbox --selftest
./build/oldbox --list-devices
./build/oldbox --headless --seconds 10 --screenshot screen.ppm
./build/oldbox --demo voodoo --headless --screenshot voodoo.ppm
./build/oldbox --headless --seconds 10 --perf
```

`--headless` не создаёт окно; `--dump-text` печатает VGA text buffer,
`--dump-ram` сохраняет первые 1 MiB гостевой RAM, `--screenshot` пишет PPM.
`--perf` открывает панель счётчиков сразу при старте окна, а в `--headless`
печатает отчёт по узлам после прогона; `--no-perf` отключает сбор.
`--sched MHz` задаёт частоту планировщика — реальную скорость эмулируемого
CPU (по умолчанию 48 МГц для 233 и 64 МГц для 333; 32/48 — консервативные
значения для медленного хоста, 233/333 — паспортные, но хост за ними не
успевает). Панель F3 показывает `host` (цикл SDL) и `guest` (реально
изменившиеся кадры игры) — это разные числа.
F1 захватывает/отпускает мышь, F2 открывает консоль команд, F3 показывает
полупрозрачную панель производительности, F11 — fullscreen,
F12 — BMP-скриншот. Выхода по горячей клавише нет: окно закрывается крестиком;
при закрытой консоли все клавиши, включая Esc, передаются гостю (F2 и F3
принадлежат только эмулятору).

Интерпретатор ускоряет выборку инструкций при попадании в TLB и может
прочитать 16- или 32-битное значение из потока инструкций одним обращением,
если оно целиком лежит в одной доступной странице обычной RAM. Для части
32-битных инструкций без префиксов интерпретатор хранит до 4096 результатов
декодирования. Перед повторным использованием он сверяет байты инструкции
в RAM через текущую трансляцию, а адреса операндов вычисляет по текущим
регистрам. При выходе за пределы сегмента или страницы и при выборке из
области устройства действует обычный декодер. При отставании эмуляции SDL
обрабатывает ввод и оконные события между гостевыми шагами по 1/60 секунды.
Если после второго шага в догоняющем пакете активен видеовыход S3, SDL
сразу показывает текущее изображение. При активном Voodoo пакет может
включать до трёх шагов. При смене буфера готовая поверхность Voodoo
передаётся SDL уже внутри гостевого шага. Если произошли два обмена,
обе поверхности могут быть показаны по порядку. При перегрузке число
показов ограничено, а пропущенные обмены учитываются в диагностике SDL.
При включённом аудиовыводе SDL получает звук после каждого шага.

### Ускорение CPU и Voodoo

JIT по умолчанию переводит повторно исполняемые блоки из 2–16 инструкций
IA-32 в нативный код AArch64 или x86-64 на macOS, Windows и Linux.
В защищённом режиме с 16-битным кодом (CS.D=0) JIT поддерживает MOV
между 16-битными регистрами и загрузку константы в регистр, INC/DEC,
регистровые ADD, OR, AND, SUB, XOR, CMP и TEST, а также короткие Jcc.
При 16-битной адресации JIT также вычисляет смещение для LEA и переводит
MOV между регистром и памятью (байт или слово, коды 88h–8Bh).
Для CMP поддерживается сравнение слова в памяти с регистром в обоих
порядках. С константой можно сравнить слово в регистре или памяти (CMP)
либо проверить биты байта или слова (TEST).
В стек можно поместить слово из регистра общего назначения, константу или
слово из памяти (PUSH), а извлечь слово можно в регистр общего назначения
(POP). Поддерживаются оба размера указателя стека, SP и ESP.
Блок могут завершать прямые ближние переходы CALL и JMP, а также ближний
RET с очисткой стека или без неё. Если команде нужен обход таблиц страниц
или доступ к устройству, блок завершается перед ней. Команды
с префиксами в 16-битном коде, реальный режим и V86 обслуживает интерпретатор.
[Правила для EIP и проверка блоков](specs/cpu-exceptions.md#16-битный-код-в-защищённом-режиме).
[Замеры времени и доля нативных 16-битных команд в играх Windows 95](docs/jit-cs16.md).

Для 32-битного кода JIT поддерживает часть целочисленных операций и команд
x87, включая загрузку, обмен, арифметику и сохранение.
Для 32-битного стека также компилируются PUSH (регистр, непосредственное
значение или r/m32), POP регистров общего назначения, ближний прямой CALL
и ближний RET.

В защищённом режиме JIT восстанавливает кадр стека командой LEAVE
без префиксов при всех сочетаниях 16- и 32-битного кода и стека.
Следующая команда, в том числе RET, может войти в тот же блок.

JIT также переводит INC и DEC в памяти без префиксов
(FFh /0 и /1). В 16-битном коде меняется слово, в 32-битном — двойное
слово. Если JIT не может подтвердить доступ на запись, блок завершается
до чтения операнда и изменения флагов.

Кэш JIT хранит до четырёх блоков с совпадающим индексом, различая их по
линейному адресу, EIP и CS.D. Метаданные блока выделяются при компиляции, а при
повторном использовании исполняемой области размером 32 МиБ старые записи
кэша инвалидируются. Перед исполнением проверяются байты кода и доступ к
памяти. Неподдерживаемые команды, обращения к устройствам и пошаговую
отладку обслуживает интерпретатор. На macOS arm64 для исполняемой памяти
используется `MAP_JIT` с защищённой записью через pthread. На macOS x86-64
(в том числе под Rosetta), Windows и Linux страницы переключаются из режима
чтения/записи в режим чтения/исполнения с очисткой кэша инструкций. Windows
требует также регистрации таблицы раскрутки стека (до 65536 записей на область).
При невозможности выделить или опубликовать исполняемый код, а также на
неподдерживаемой платформе эмуляция продолжается в интерпретаторе. ARM64e,
ARM64EC и 32-битные хосты используют интерпретатор. Оба размера кода проверены
на macOS arm64 и x86-64/Rosetta. Для 32-битного кода ранее пройдены 28
целевых тестов `cpu_jit` на Windows ARM64 и x64 (LLVM-MinGW) под Windows 11 ARM
в виртуальной машине, включая трансляцию x64. Для Linux ARM64 и x86-64
ранее проверена кросс-компиляция Zig.
MSVC, Linux с фактическим выполнением и физические Intel/AMD требуют
отдельной проверки.
Ключ `--no-jit`
отключает компиляцию. Строка `CPU JIT` в выводе `status` показывает число
выполненных блоков и инструкций, в том числе x87.

Ключ `--voodoo-threads N` задаёт от 1 до 4 потоков растеризации на всех
платформах. По умолчанию четыре рабочих потока обрабатывают разные строки
кадра, пока основной поток эмулирует CPU и накапливает следующий пакет
команд. Каждый поток применяет команды рисования и обновления
текстур в порядке гостя. При периодическом обновлении экрана основной
поток читает передний буфер параллельно с растеризацией, если ни один
из двух пакетов не может изменить видимые пиксели. При смене буфера
он всегда дожидается завершения команд. При перекрытии буферов или
вращении маски stipple растеризатор исполняет команды последовательно. Режим
`--voodoo-threads 1` отключает распараллеливание. Строка `Voodoo raster`
в выводе `status` показывает число потоков, обработанных пакетов и пикселей
на рабочих потоках. Перед сохранением машины растеризатор завершает
накопленные команды. Скомпилированный код и состояние рабочих потоков
в снимок не входят.

Когда FBI умножает каждый канал текстуры на соответствующий
интерполированный канал, растеризатор выбирает для всего треугольника
[специализированный расчёт RGBA](specs/voodoo-graphics.md#цвет-и-альфа-в-fbi).
Для пикселей, отброшенных по альфе, он пропускает округление и умножение RGB.
Код расчёта общий для всех архитектур.

Билинейная фильтрация текстур P8, RGB565 и ARGB4444 использует SIMD NEON
на little-endian ARM64 (Clang/GCC) и SSE2 в базовой сборке x86-64 при объёме
памяти TREX, равном степени двойки. В остальных случаях используется
скалярная фильтрация. Для сравнения результатов можно отключить SIMD-фильтрацию
параметром CMake `-DOLDBOX_VOODOO_SCALAR=ON`. Скалярная и векторная
фильтрация используют одинаковое округление на каждой архитектуре.

### Воспроизводимые измерения

Опциональная цель `oldbox_bench` (`-DOLDBOX_BUILD_BENCH=ON`) запускает снимок
без SDL, принимает фиксированное число гостевых шагов и последовательность
событий клавиатуры. Выдаёт JSON Lines с хешами кадров, размерами, счётчиками
работы CPU/JIT и видеоустройств и временем исполнения. Для каждого повтора
нужно восстанавливать исходную копию HDD, поскольку гость может писать в неё.
Команды, единицы и сценарии сравнения см. в [руководстве](docs/benchmark.md),
стадии проверки Windows 95 — в [матрице игровых сценариев](docs/windows95-matrix.md).

## Консоль команд (CLI)

`F2` открывает панель консоли: эмуляция продолжается, а команды выполняются
на ходу — можно вынуть и вставить дискету или CD, поставить машину на паузу,
снять скриншот, посмотреть CMOS и т.д. Если `oldbox` запущен из терминала,
те же команды можно набирать прямо в окне терминала (автоматически, либо
`--console`; `--no-console` отключает). Полный список и правила — в
[docs/console.md](docs/console.md).

```text
oldbox> floppy eject
A: disk ejected
oldbox> insert C:\Isos\Windows95OSR2.iso
D: inserted C:\Isos\Windows95OSR2.iso (611 MB, 312502 sectors)
oldbox> cdrom eject
D: CD ejected
oldbox> key ctrl+alt+del
pressed ctrl+alt+del
```

Команды: `help`, `status`, `devices`, `floppy [a|b] status|insert|eject`,
`cdrom status|insert|eject`, `insert`, `eject`, `images`, `key`, `type`,
`screenshot`, `text`, `cmos`, `perf`, `trace`, `save`, `load`, `quicksave`, `quickload`,
`pause`, `resume`, `step`, `reset`, `flush`, `version`, `quit`. В панели работают `Tab` (дополнение команд и путей),
`Up`/`Down` (история), `PgUp`/`PgDn` (прокрутка), `Ctrl+L` (очистка),
`Esc` (закрыть).

Снимки машины: `save [FILE]` / `load [FILE]` (по умолчанию
`oldbox-quicksave.state`), псевдонимы `quicksave`/`quickload`. Для headless-
отладки есть `--load-state FILE` и `--save-state FILE`. Формат, состав и
ограничения — в [docs/state.md](docs/state.md).

Технически смена носителя — это не эмуляция «горячего подключения»: дискета
взводит линию DSKCHG 82077AA (сброса контроллера нет), а CD остаётся
ATAPI-устройством и отвечает `NOT READY / 3Ah`, пока лоток пуст.

## Что уже работает

- **Передача 64-битных целых x87** — `FILD m64int` и `FISTP m64int`
  сохраняют точность на Apple Silicon, включая перенос через регистры,
  80-битный формат и снимки машины. Покрыто тестами интерпретатора и JIT.
  [Спецификация передачи данных x87](specs/x87-data-transfers.md)
- **Quake II в Windows 95 OSR2** — оригинальная игра запускается в
  программном видеорежиме. На Apple Silicon проверены запуск из рабочего
  стола, переход из меню на первый уровень и управление с клавиатуры.
  Причиной прежнего сбоя `ED_Alloc: no free edicts` и остановки кадров был
  неверный результат сравнения `FCOMPP`. [Спецификация флагов x87](specs/x87-comparison-status.md)
- **Windows 95: запуск DOS-программ из «Сеанса MS-DOS»** — fault'ы ядра CPU
  точные, как у Pentium II: команда, вызвавшая исключение, не оставляет следов
  в регистрах (ESP в том числе) и после обработки выполняется ровно один раз;
  прогресс REP-строк сохраняется.  Первый же `D:\INSTALL.EXE` раньше ронял
  систему ошибкой 0E `0028:C5D9F1FD` — [specs/cpu-exceptions.md](specs/cpu-exceptions.md).
- **Windows 95: перетаскивание окон за заголовок** — пакеты движения PS/2
  мыши несут зажатые кнопки, как у настоящей мыши (раньше каждый пакет
  движения уходил с нулевыми битами кнопок, и Windows на первом же движении
  читала это как отпускание и бросала drag); нажатие/отпускание формируют
  собственный пакет с нулевыми дельтами. Правила пакетов —
  [docs/mouse.md](docs/mouse.md).
- **Публичный API CPU — пины картриджа Slot 1** (INTR/LINT0, NMI/LINT1, SMI#,
  INIT#, RESET#, A20M#, IGNNE#/FERR#, STPCLK#, FLUSH#, APIC-шина PICD[1:0],
  INTA-циклы): разводка Machine → PIIX4E/PIC/APIC повторяет печатные связи
  платы EP-61BXA-M. До этого NMI от PIIX4 не доходил до процессора, A20
  управляла шиной мимо CPU, а группа FERR#/IGNNE# была не подключена с обеих
  сторон; теперь NMI, A20M# и INIT#/RESET# работают как сигналы.
  Таблица «пин ↔ метод ↔ драйвер» —
  [specs/pentium2-pinout.md](specs/pentium2-pinout.md).
- **Award Setup: `F10` → `Y` → `Enter` перезагружает машину** (PIIX4
  CF9h = 06h, жёсткий сброс с сохранением CMOS и DRAM); см.
  [docs/firmware.md](docs/firmware.md#сброс-init-hard-reset-и-save--exit-setup).
- **FreeDOS 1.2 загружается с дискеты до промпта `A:\>`** на реальном
  `EP-ZXA.bin` (Award BootBlock проверяет контрольную сумму, читает дискету,
  FreeDOS распаковывает `KERNEL.SYS` UPX-декомпрессором и запускает FreeCom).
- **Счётчики производительности (F3)**: полупрозрачная панель с хостовым
  временем по всем аппаратным узлам (CPU, PIT/RTC/DMA/8042/PIIX4, S3 Trio64,
  Voodoo, AWE64, ATA/IDE, FDC, APIC, аудио- и видеоэтапы фронтенда),
  счётчиками работы (инструкции, пиксели, треугольники, сэмплы, сектора),
  отдельным счётчиком реальных кадров гостя (`guest fps`) и графиком кадров
  с линией бюджета 60 Гц. Позволяет увидеть, какая модель съедает кадр
  хоста; см. [docs/perf.md](docs/perf.md).
- **Трассировка I/O, MMIO, DMA и IRQ**: `--trace-io`/`--trace-mmio` (без
  аргумента — все адреса), `--trace-dma` и `--trace-irq` логируют циклы
  шины, переносы DMA и изменения/выдачу линий IRQ. Для записей видны
  адрес/порт, направление, размер, значение, регион/канал и `CS:EIP`;
  диапазоны, направления, задержка и лимит настраиваются, вывод — в stderr
  или файл. На ходу управляется командой `trace`; см.
  [docs/debugging.md](docs/debugging.md#трассировка-io-mmio-dma-и-irq).
- Интерпретатор IA-32: real mode, protected mode, полноценный V86-monitor
  (IDT/TSS, стек ring 0, IOPL-проверки, возврат через IRET), VME
  (CR4.VME, interrupt redirection bitmap, VIF/VIP), сегментация, GDT/LDT,
  TSS и переключение стека, 4K/PSE/PAE paging, IDT/исключения, MSR, CPUID,
  SYSENTER/SYSEXIT, call/task gates, 16/32-битные TSS, debug-регистры,
  machine check, performance counters, APIC, FPU (x87), MMX, строковые
  операции, REP/REPZ/REPNE.
- i440BX/PIIX4: полный регистровый файл 82443BX Device 0/1 (PCICMD/PCISTS,
  APBASE+APSIZE, NBXCFG/DRAMC/DRAMT/PAM/DRB/FDHC/MBSC/SMRAM/ESMRAMC/RPS/
  SDRAMC/PGPOL/PMCR/SCRR, EAP/ERRCMD/ERRSTS, AGPCMD/AGPCTRL/ATTBASE, MBFS,
  BSPAD, DWTC/DRTC с TLOCK, BUFFC), декодирование системной карты (DRB/TOM,
  дыры FDHC, PAM, совместимый и расширенный SMRAM/TSEG, окна AGP, APIC/High
  BIOS), GART-трансляция графической апертуры с GTLB и SERR# в PIIX4,
  PM2_CTL (0022h) под управлением PMCR.SCRE, PCI config mechanism #1 с
  маршрутизацией Type 1 через виртуальный PCI-to-PCI мост Device 1.
  PIIX4: BAR-ы, PIC, PIT, RTC/CMOS, DMA,
  8042, SMBus host/slave + SPD EEPROM, LM78 (ISA 290h и SMBus 2Dh: мониторинг
  температуры/напряжений/вентиляторов, WATCHDOG, POST RAM, прерывания),
  полный PM/ACPI-блок (PMSTS/PMEN/PMCNTRL/PMTMR, GPSTS/GPEN, GLBSTS/GLBEN/
  GLBCTL, DEVSTS/DEVCTL, GPIO, SMI/SCI, global standby и device idle/trap
  мониторы), PIRQ-стеринг, NMI (SERR#/IOCHK#), APM (B2h/B3h), alternate
  access shadow-регистры, suspend/resume (POS/STR/STD) с сигналами
  SUS_STAT/SUS[A:C], порт 0x92 (A20/INIT), CF9h (RCPU, SRST: INIT или hard
  reset), ELCR. UHCI USB-контроллер (function 2): frame list, QH/TD,
  control/bulk/interrupt транзакции, root hub на два порта, LEGSUP.
  IDE function 1: IDETIM/SIDETIM/UDMACTL/UDMATIM. Hard reset сохраняет DRAM
  и CMOS, чтобы Award мог пройти тёплый POST после «Save & Exit Setup».
- S3 Trio64: VGA-плоскости, text 720×400, mode 13h/12h, linear modes,
  palette/DAC (запись адреса в 3C7h префетчит ячейку и сдвигает счётчик на
  latch+1, поэтому палитровый burst Star Control II — `out 3C7,0FFh` и 768
  байт в 3C9h без единого 3C8h — попадает ровно в entries 000h–0FFh; см.
  [specs/s3-trio-implementation.md](specs/s3-trio-implementation.md)),
  S3 unlock, packed MMIO 2D engine (fill/blit/line).
  В enhanced-режимах 15/16 bpp активная ширина и горизонтальный период
  рассчитываются по четырём пикселям на character clock при согласованных
  CR50/CR67 (#34). Регрессионные тесты VBE 640×480 и 800×600 проверяют
  правильные границы и содержимое соседних строк.
- Voodoo SST-1: PCI 121a:0001, 16 MiB BAR, регистровый файл, triangle setup,
  edge walking, Z/alpha/chroma/fog/stipple, перспективно-корректные текстуры,
  mip/bilinear, LFB и swapbuffer. FBI преобразует float-вершины в 12.4.
  Комбайнеры FBI обрабатывают цвет и альфа-канал по отдельности. При нижнем
  начале координат интерполяция сохраняет направление оси Y гостя.
  При двойной буферизации SWAPBUFFER выводит подготовленный задний буфер.
  Когда Voodoo выводит изображение, SDL получает готовый кадр при каждом
  SWAPBUFFER внутри гостевого шага. Повторный показ уже переданного
  изображения в конце шага исключён при неизменном выходе.
  Режим SST-1 с `X = 639`, десятью плитками и шагом плоскостей в 150 страниц
  выводит полный кадр 640×480. Совместимые старые снимки сохраняют содержимое
  обеих цветовых плоскостей, глубины и защёлкнутого кадра при расширении.
  TREX0 загружает текстуры через MMIO с адресацией по LOD, S и T.
  Опорная плата использует 24-битный `tLOD`.
  Конфигурация VGA_PASS доступна в `fbiInit3`.
  [Регистры и раскладка текстур](specs/voodoo-graphics.md).
  При загрузке снимка окно MMIO
  восстанавливается из PCI BAR. FBI читает и записывает параметры PLL и
  регистр команд внешнего ЦАП ICS5342 через `dacData` и `fbiInit2`.
  Это именно растровый софтверный конвейер,
  без Glide/OpenGL и без перехвата вызовов.
- AWE64: reset/version DSP, mixer, single/auto-init DMA, MPU-401 UART,
  EMU8000 (32 голоса), полноценный OPL3 (YMF262) FM в `src/opl3.cpp`:
  два массива регистров с независимыми защёлкиваниями, 18 каналов/36
  операторов, 6 четырёхоператорных каналов со всеми четырьмя схемами
  соединения, 5 ритм-звуков, 8 waveform, KSL/KSR/NTS, 9-битная
  огибающая в дБ, tremolo/vibrato (DAM/DVB), четыре выхода CHA–CHD,
  таймеры 80/320 мкс и статус FT1/FT2/IRQ. Звуковой тракт синтезирует
  блоками, кэширует громкости CT1745 и держит запас в аудиопотоке SDL,
  поэтому звук не заикается; см. [docs/opl3.md](docs/opl3.md).
- PC Speaker: канал 2 PIT (1193182/reload Гц) через порт 61h (gate/data),
  квадратная волна микшируется в тот же поток, что и звуковая карта, —
  бипер не блокирует и не заменяет звук AWE64.
- 8042: PS/2-мышь по IBM PS/2 HITR (статус 64h, командный байт, команды
  контроллера и устройства, 3-байтовые пакеты, IRQ12); в гостевой FreeDOS
  на `freedos-games.img` грузится штатный Microsoft `MMOUSE.COM`
  (INT 33h), собирается `tools/make_games_floppy.py`.
- ATA/ATAPI и FDC: PIO-команды, IDENTIFY, ISO9660 CD, BIN/CUE с CD-DA
  (PLAY/PAUSE/STOP, READ CD, TOC, SUB-CHANNEL) через CD-вход AWE64,
  1.44M floppy + DMA2.
- I/O: полная 64K-карта портов, 8/16/32-битные доступы, разбиение при
  пересечении границ устройств, IOPL/CPL и I/O permission bitmap в TSS.
- A20: mask в Bus, port 0x92 и 8042 output port, тесты на aliasing.

## Статус BIOS

`EP-ZXA.bin` — настоящий 256 KiB образ Award BIOS для EP-61BXA-M. Он
запускается в Award CMOS Setup.

**Жёсткие правила прошивки (обязательны):**

- Используется **только дамп настоящего Award BIOS** (`--bios`, иначе
  автоматически ищутся `assets/bios/bios.bin`, `BXC09716.BIN`,
  `EP-ZXA.bin`). Без реального дампа эмулятор отказывается стартовать.
- **Никаких хуков BIOS-сервисов.** `oldbox` — low-level эмулятор: гость
  выполняет настоящий код Award BIOS, и каждое прерывание процессора
  обязано идти в этот код и в реальные модели устройств
  (8259/82077AA/IDE/RTC/SMBus, ...). Перехват INT 10h/13h/15h/1Ah (или
  любого другого вектора) для подмены сервисов запрещён. Если гость
  зависает — чинить модель устройства или CPU, а не прошивку. См. маркер
  `NO BIOS-SERVICE HOOKS` в [src/machine.cpp](src/machine.cpp).

## Тесты

```bash
./build/oldbox_tests
```

Покрытие: 623 теста — ALU/флаги всех размеров с эталонной моделью,
ADC/SBB с граничным переносом, MUL/IMUL/DIV/IDIV, BCD (DAA/DAS полным
перебором, AAA/AAS/AAM/AAD), сдвиги/вращения и их флаги, bit scan и
BT/BTS/BTR/BTC со знаковыми смещениями, SETcc/CMOVcc, строковые операции
и REPZ/REPNE, stack/ENTER/far call, FPU и MMX, real/protected/V86,
V86-monitor и VME (IDT/TSS-стек, IOPL, redirection bitmap, VIF/VIP),
call/task gates, 16/32-битные TSS, IRET NT, debug-регистры и breakpoints,
PGE/PVI/AC, machine check, MTRR/perf MSR, APIC priority/timer, SMM
(LDT/auto-HALT/NMI), x87 FPREM/FSINCOS/FPTAN/FXTRACT, 16/32-битные
real/protected форматы FPU environment, paging 4K/PSE/PAE,
page-fault error code, MSR/CPUID/SYSENTER, I/O-привилегии и bitmap,
A20/port 0x92/8042, PCI/BAR, полный регистровый файл и адресный декодер
82443BX (Device 0/1, PAM/FDHC/SMRAM/TSEG/AGP-окна/апертура с GART,
PM2_CTL, W1C/lock-семантика), Voodoo-растеризация, S3/VGA (CRTC
start/cursor high/low, byte mode, CR9 DBL SCN), клавиатура (SDL scancode ->
PC set 1, E0-расширенные стрелки/модификаторы), PS/2 мышь (пакеты движения
с зажатыми кнопками, пакеты нажатий, стробирование отчётом/интерфейсом/remote),
ATAPI-регистры при PACKET (Interrupt Reason в Sector Count, Byte Count = остаток
DRQ-блока с лимитом хоста, разбиение больших чтений на блоки),
PIT/PC Speaker
(униполярный динамик, 70 Гц огибающая, таймлайн порта 61h), S3 atomic palette
table, ATA/ATAPI/FDC, консоль команд (смена дискет и CD на ходу,
`TEST UNIT READY` → `NOT READY/3Ah`, дополнение путей, `key`/`pause`/`step`),
SB16/EMU8000/OPL3, CMOS/NVRAM (оба банка PIIX4, RTCCFG/lock, сохранение
образа), счётчики производительности (арифметика узлов,
вычитание вложенной работы, кольцо истории и отчёт), сквозная
загрузка FreeDOS до `A:\>`
(`freedos_boots_to_command_prompt_with_reference_bios`).

Аудит инструкций и найденные ошибки: [docs/cpu-audit.md](docs/cpu-audit.md).
Повторная сверка Pentium II со спецификациями, исправления TSS/paging/MMX/x87
и оценка оставшихся пробелов: [docs/pentium2-spec-audit.md](docs/pentium2-spec-audit.md).

## Документация

- [docs/architecture.md](docs/architecture.md) — структура проекта и поток данных.
- [docs/opl3.md](docs/opl3.md) — YMF262/OPL3: сравнение с даташитом,
  покрытие возможностей чипа и меры против заикания звука.
- [docs/perf.md](docs/perf.md) — счётчики производительности (F3): где
  тормозит эмулятор, как читать панель и график, `perf`/`--perf`.
- [docs/console.md](docs/console.md) — консоль команд (F2/CLI): смена дискет и
  CD на ходу, пауза, скриншоты, `key`/`type`, `cmos` и другие команды.
- [docs/state.md](docs/state.md) — save states: формат, `save`/`load`,
  `--load-state`/`--save-state`, что входит в снимок и ограничения.
- [docs/cpu.md](docs/cpu.md) — модель Pentium II, режимы, MSR, покрытие и ограничения.
- [docs/cpu-audit.md](docs/cpu-audit.md) — методика аудита инструкций, найденные
  ошибки, покрытие по группам и остаточные пробелы.
- [docs/firmware.md](docs/firmware.md) — BIOS 256 KiB, shadow RAM, banking, POST.
- [docs/cmos.md](docs/cmos.md) — CMOS/NVRAM PIIX4: два банка по 128 байт,
  RTCCFG, `assets/cmos/cmos.bin` и сохранение настроек между запусками.
- [assets/floppy/MEMTEST_WRAPPER.IMG](assets/floppy/MEMTEST_WRAPPER.IMG) —
  FAT12-обёртка для `MEMTEST.IMG` (собирается
  `tools/make_memtest_wrapper.py`).
- `assets/floppy/dd2.img` — загрузочная FreeDOS-дискета с Dangerous Dave 2
  (HIMEMX + DOS=HIGH, AUTOEXEC запускает DAVE2.EXE), собирается
  `tools/make_dd2_floppy.py`; в `run.bat` — пункт 9.
- [docs/s3.md](docs/s3.md) — CRTC start/cursor high/low, byte mode и double
  scan S3 Trio64; ошибки, из-за которых DD2 выводил страницу не с тем
  смещением.
- [docs/keyboard.md](docs/keyboard.md) — SDL3 scancode -> PC set 1,
  E0-префикс для стрелок/правых модификаторов, исправление Alt и стрелок.
- [docs/mouse.md](docs/mouse.md) — PS/2 мышь на вспомогательном порту 8042:
  пакеты движения с зажатыми кнопками, пакеты нажатий, стробирование отчёта.
- [docs/pc-speaker.md](docs/pc-speaker.md) — PIT канал 2 и PC Speaker:
  почему заставка DD2 «пищит» вместо «БРРРР» и как сделан таймлайн гейта.
- [docs/cpu-features.md](docs/cpu-features.md) — матрица архитектурных
  возможностей Pentium Pro/Pentium II: реализовано/упрощено/не моделируется.
- [docs/io-a20.md](docs/io-a20.md) — I/O-карта, привилегии, A20.
- [docs/testing.md](docs/testing.md) — как устроены тесты и что они проверяют.
- [docs/windows.md](docs/windows.md) — сборка под Windows (Visual Studio 2026,
  CMake presets, статический SDL3).
- [docs/debugging.md](docs/debugging.md) — отладочные опции: `--exc-trace`,
  `--break CS[:IP]`, `--trace-cs`, `--watch-phys`, `--dump-phys`,
  `--trace-io`/`--trace-mmio`/`--trace-dma`/`--trace-irq` и `trace`.
- [docs/piix4.md](docs/piix4.md) — что из даташита PIIX4 реализовано:
  регистры всех четырёх PCI-функций, PM/ACPI, SMI/SCI, device monitors,
  SMBus host/slave, UHCI, alternate access и известные ограничения.
- [specs/piix.md](specs/piix.md) — даташит Intel 82371AB (PIIX4), переведённый
  в Markdown: регистровые таблицы и все рисунки (`specs/img/piix-*`).
- [specs/i440bx.md](specs/i440bx.md) — даташит Intel 82443BX (440BX AGPset),
  переведённый в Markdown: карта регистров Device 0/1, таблицы сигналов с
  bit-field-матрицами и все рисунки (`specs/img/i440bx-*`).

## Ограничения

- CPU моделирует поведение инструкций без тактовой точности
  и спекулятивного исполнения. SMM и локальный
  APIC реализованы упрощённо, часть редких MSR не реализована. Call-гейты, task gates и переходы на TSS через FAR JMP/CALL
  реализованы; упрощён порядок редких ошибок #TS/#GP при повреждённых TSS и
  VME method 3 для аппаратных прерываний.
- SSE/FXSR не эмулируются (у выбранных Klamath/Deschutes их нет).
- PIIX4: serial IRQ-кадры, PC/PCI и distributed DMA, I/O APIC (вне чипа),
  реальный останов тактов CPU при clock control и memory-мониторинг
  устройств 11–13 не моделируются; SMBus завершает транзакцию синхронно.
  Подробности — [docs/piix4.md](docs/piix4.md).
- AWE64 Gold ROM (4 MiB) отсутствует в `specs/`; по умолчанию загружается
  1 MiB E-mu GM SoundFont [assets/audio/1mgm.sf2](assets/audio/1mgm.sf2),
  из которого собирается wavetable-банк EMU8000. Если файл не найден,
  используется встроенный процедурный банк; `load_rom()` по-прежнему
  принимает внешний дамп.
- Voodoo: tDetail, часть texture-combine, NCC I/Q, gamma CLUT и triple
  buffering не реализованы; см. docs/voodoo.md.
- ATA bus-master/UDMA не реализован: используется PIO/ATAPI.
- CD-DA реализовано для CUE-образов (`PLAY AUDIO`, `PAUSE/RESUME`,
  `STOP`, `READ CD`, `READ SUB-CHANNEL`, `READ TOC`); экстракция аудио
  снимает только 2352-байтовые кадры, без коррекции C2. CD-вход AWE64
  смешивается через CT1745 (регистры 0x28/0x36/0x37).

## Лицензия и firmware

Код проекта — оригинальный. Дампы BIOS/ROM и образы из `specs/` не входят в
репозиторий; `tools/prepare_assets.py` только копирует их из локального
`specs/`. Перед распространением firmware ознакомьтесь с условиями
правообладателей.
