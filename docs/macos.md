# OldBox на macOS

Пресет `macos-release` собирает OldBox с интерпретатором IA-32 и оконным
фронтендом SDL3. Сборка проверена на Apple Silicon (`arm64`). Понадобятся
актуальные Xcode Command Line Tools и Homebrew.

Установите инструменты сборки:

```sh
brew install cmake sdl3
```

Для первого запуска извлеките BIOS и S3 Trio64 option ROM из архивов в
`download/`. Эти команды выполняются из корня репозитория. Если нужные
дампы уже лежат в `assets/`, пропустите извлечение.

```sh
mkdir -p assets/bios assets/vga
unzip -p download/bxc09406.zip EP-ZXA.bin > assets/bios/EP-ZXA.bin
tar -xOf download/s3trio64-1-14-04-bin.7z S3Trio64_1_14-04.bin > assets/vga/S3Trio64_1_14-04.bin
```

## Приложение для Finder

```sh
./tools/package_macos.sh /path/to/boot.img
```

Откройте `build/macos/OldBox.app` двойным щелчком в Finder. Пакет включает
SDL3 и прошивки. При запуске без параметров переданный образ подключается в
дисковод A: с защитой от записи. Для загрузки в Award BIOS без дискеты
запустите `package_macos.sh` без аргументов. При запуске исполняемого файла
из пакета с параметрами укажите нужный носитель явно (`--floppy`, `--hdd`
или `--cdrom`): образ дискеты из пакета автоматически не подключается.
Настройки CMOS и `oldbox.log` лежат в
`~/Library/Application Support/OldBox`.

## Запуск из терминала

```sh
cmake --preset macos-release
cmake --build --preset macos-release --parallel
./build/macos/oldbox
```

Пресет включает full LTO для AppleClang в конфигурации Release. Чтобы собрать
без LTO, передайте при конфигурации `-DOLDBOX_MACOS_FULL_LTO=OFF`.

Команда без параметров открывает библиотеку игр. Для прямой загрузки с
дискеты запустите `./build/macos/oldbox --floppy /path/to/boot.img`.

Проверка из корня репозитория:

```sh
./build/macos/oldbox --selftest
./build/macos/oldbox --headless --seconds 30 --dump-text --no-cmos-image
python3 tools/prepare_assets.py --floppy
ctest --preset macos-release
```

`prepare_assets.py --floppy` создаёт пустой образ дискеты, необходимый
тестам контроллера дисковода.
