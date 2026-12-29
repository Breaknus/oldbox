# oldbox

**oldbox** — низкоуровневый эмулятор IBM PC-совместимого компьютера 1998 года
на C++20 с SDL3-фронтендом. Целевая машина — плата EPoX/ProNiX EP-61BXA-M
(i440BX): Pentium II 233/333 МГц, S3 Trio64, 3dfx Voodoo Graphics и
Sound Blaster AWE64 Gold. Проект написан с нуля по первичным спецификациям
из [`specs/`](specs/): гость исполняет настоящий Award BIOS, FreeDOS,
MS-DOS, Windows 95/98 и DOS- и Windows-игры — без высокоуровневых подмен.

![Библиотека игр oldbox](docs/screens/launcher-library.png)

*Лаунчер: библиотека игр с обложками и сканами, выбор носителей и настроек.*

## Скриншоты

| Quake II | StarCraft: Brood War |
|:---:|:---:|
| ![Quake II в oldbox](docs/screens/quake-2.jpg) | ![StarCraft: Brood War в oldbox](docs/screens/starcraft-brood-war.jpg) |
| **Windows 95 OSR2** | **HUD: управление, консоль и профайлер** |
| ![Рабочий стол Windows 95 OSR2](docs/screens/win95-desktop.png) | ![Боковой HUD oldbox](docs/screens/hud-control.png) |

## Возможности

- **Гость.** Award BIOS проходит POST и входит в Setup; FreeDOS 1.2
  загружается до `A:\>`, MS-DOS 7 — до командной строки, Windows 95 OSR2
  устанавливается с CD и загружается до рабочего стола, установленная
  Windows 98 SE с драйвером S3 — тоже.
- **Процессор.** Pentium II 233 или 333 МГц: интерпретатор IA-32 с x87 и MMX
  (real/protected/V86, SMM, APIC) и JIT для x86-64 и AArch64.
- **Платформа.** i440BX + PIIX4: PCI/ISA, IDE/ATA/ATAPI, PIC, PIT, RTC, DMA,
  SMBus, UHCI USB, 8042 и LM78. S3 Trio64 (VGA, VBE, 2D-движок) и
  3dfx Voodoo Graphics (SST-1: текстуры, Z/alpha, LFB, swapbuffer).
- **Звук.** Sound Blaster AWE64 Gold (SB16 DSP, CT1745, MPU-401, EMU8000),
  OPL3 и PC Speaker; CD-DA через CD-вход карты.
- **Носители и ввод.** Жёсткие диски, CD-ROM (ISO и BIN/CUE с CD-DA),
  дискеты 1.44 МиБ, PS/2 клавиатура и мышь.
- **Лаунчер.** Локальная библиотека игр с обложками, сканами и описаниями,
  импорт коллекций, выбор HDD и загрузочной дискеты, создание новых образов.
- **HUD и отладка.** Боковая панель `Ctrl+F1` (управление, консоль,
  профайлер), снимки машины, трассировка I/O, MMIO, DMA и IRQ,
  headless-режим.

## Быстрый старт

Нужны CMake ≥ 3.25, компилятор C++20 и Python 3 для вспомогательных
скриптов. Если системного SDL3 нет, CMake скачает SDL 3.2.30 сам; на Linux
для окна также понадобятся заголовки X11/Wayland.

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j
ctest --test-dir build --output-on-failure
```

В Windows сборка и тесты запускаются через `build-windows.bat`
(Visual Studio 2026, результат — `build\vs2026\Release\oldbox.exe`).
В macOS используется пресет `macos-release`; подробности — в
[docs/windows.md](docs/windows.md) и [docs/macos.md](docs/macos.md).

Без аргументов `oldbox` открывает лаунчер. Прямой запуск FreeDOS с
настоящим Award BIOS:

```bash
./build/oldbox --bios assets/bios/EP-ZXA.bin \
               --vga-bios assets/vga/S3Trio64_1_14-04.bin \
               --floppy assets/floppy/freedos1440.img
```

Дампы Award BIOS и S3 Trio64 option ROM, образы дисков и игр в репозиторий
не входят. `python3 tools/prepare_assets.py --floppy` и
`python3 tools/make_freedos_floppy.py` готовят прошивки и тестовую дискету
из локальных файлов; образы подключаются в лаунчере или флагами `--hdd`,
`--cdrom`, `--floppy`.

## Документация

- [Архитектура](docs/architecture.md) — слои, поток кадра, память и часы.
- [Лаунчер](docs/launcher.md) — библиотека, импорт, сканы, HDD и настройки.
- [HUD](docs/hud.md), [консоль команд](docs/console.md), [профайлер](docs/perf.md).
- [CPU](docs/cpu.md), [PIIX4](docs/piix4.md), [S3 Trio64](docs/s3.md),
  [Voodoo](docs/voodoo.md), [OPL3](docs/opl3.md).
- [Отладка](docs/debugging.md), [снимки машины](docs/state.md),
  [тесты](docs/testing.md), [производительность](docs/benchmark.md).
- [Сборка под Windows](docs/windows.md) и [macOS](docs/macos.md).

Остальные материалы — в [docs/](docs/), первичные спецификации — в
[specs/](specs/).