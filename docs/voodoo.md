# 3dfx Voodoo Graphics (SST-1)

Реализация оригинальная, по `specs/voodoo-graphics-*.pdf`. Карта — PCI
`121a:0001`, class `0380`, BAR0 16 MiB. Окно делится на:

- `0x000000–0x3FFFFF` — 4 MiB регистров (алиасинг wrap/chip/register/byte);
- `0x400000–0x7FFFFF` — linear frame buffer;
- `0x800000–0xFFFFFF` — texture memory.

Поддерживается треугольный конвейер: vertex/start/delta регистры,
`triangleCMD`/`ftriangleCMD`, `fbzColorPath`, `fogMode`, `alphaMode`,
`fbzMode`, `lfbMode`, clip, fastfill, swapbuffer, fog table, chroma key,
stipple, счётчики. Растеризация — edge walking по плоскости, с
перспективно-корректными `s/w`, `t/w`, `1/w`, LOD/mip, nearest/bilinear,
clamp/wrap, RGB565/ARGB1555/ARGB4444/8-bit форматами, Z-тестом, alpha
test/blend и dithering. На выходе формируется кадр XRGB8888.
Подробности о регистрах, ЦАП и адресации текстур приведены в
[описании SST-1](../specs/voodoo-graphics.md).

Демонстрация:

```bash
./build/oldbox --demo voodoo --headless --screenshot voodoo.ppm
```

Регистровый доступ 32-битный; byte/word к регистрам отклоняются, LFB
поддерживает 16/32-битные packed-форматы. `load_texture_rom()` принимает
дамп, texture memory сохраняется между reset.

## Проверка в Windows 95

При запуске с `--voodoo-memory 4` плата получает по 4 МиБ для FBI и TREX0.
Параметр `--no-sdl-audio` выключает звук в окне OldBox. Он сохраняет
звуковое устройство в гостевой системе.

В тестовой системе использовались драйвер Voodoo Graphics
3.01.00 с Glide 2.48 и MiniGL 1.47 для Quake II. Образы Windows, игра и
драйверы в комплект OldBox не входят. В этой конфигурации драйверу
понадобилось явно указать размер памяти и полярность переключателя
видеовыхода. Для проверки из командной строки Windows 95 задайте в том же
сеансе, в котором запускаете игру, следующие переменные.

```bat
set SST_TMUMEM_SIZE=4
set SST_FBIMEM_SIZE=4
set SST_VGA_PASS=1
set FX_GLIDE_NO_SPLASH=1
```

Для одновременного хранения двух версий MiniGL тестовая копия библиотеки
1.47 называлась `mgl147.dll`. Из каталога игры первый уровень запускался
так.

```bat
quake2.exe +set gl_driver mgl147 +set vid_ref gl +set gl_picmip 0 +set gl_mode 3 +map base1
```

В консоли игры проверьте `GL_RENDERER`. Ожидается
`3Dfx Interactive Voodoo(tm)`. Нагрузку на растеризатор можно увидеть
в панели профилировщика. Если игра стоит на паузе, введите в её консоли
`paused 0` и закройте консоль.

Второй проверенный режим задаётся командой `gl_mode 2`. После смены
режима через `vid_restart` в тестовом сеансе пришлось заново загрузить
карту. В режиме `gl_mode 0` игра перешла на программный рендерер.

С исходной библиотекой с диска заработал режим `gl_picmip 2` при
`--voodoo-memory 2` и обоих размерах памяти в окружении, равных 2.
При `gl_picmip 0` и `1` Glide сообщал о пересечении границы банка в 2 МиБ.
Это проверка одной сцены. Автоматическое определение памяти и совместимость
с другими драйверами требуют отдельной проверки.

## Известные ограничения

- `tDetail` и часть texture color-combine (`tc_*`/`tca_*`) не применяются.
- NCC/YIQ decompression приближена по Y-таблице.
- Gamma CLUT, аналоговый выход ЦАП, alpha planes/destination alpha, triple buffering,
  scan-line interleaving и точные 6-bit fog encoding не реализованы.
- Dither-матрицы — стандартный Bayer, не точные коэффициенты кремния.
- Swap выполняется сразу; отложенный vsync/swap interval не моделируется.

Эти ограничения не мешают проверять регистровую модель, геометрию,
текстурирование и формат кадра; они перечислены честно, а не спрятаны за
хост-рендерером.
