# Precise faults in the Pentium II core

Ядро CPU в `src/cpu.cpp` (`Cpu::step()`) доставляет fault'ы так, как это
делает Pentium Pro/Pentium II: Pentium Pro Family Developer's Manual, Vol. 3 —
[`242692-001.pdf`](242692-001.pdf), разделы 5.3 «Exception Classifications» и
5.4 «Program or Task Restart» (стр. 5-4).  Ниже — контракт, на который
опирается гостевая ОС.

## Контракт

- **Fault точен.**  «When a fault is reported, the processor restores the
  machine state to the state prior to the beginning of execution of the
  faulting instruction.  The return address (saved contents of the CS and EIP
  registers) for the fault handler points to the faulting instruction».  Обработчик,
  устранив причину, просто возвращается (IRET), и команда выполняется заново.
- **Что откатывается.**  «To insure that this instruction restart is handled
  transparently to the currently executing program or task, the processor
  saves the necessary registers and stack pointers to allow it to restore
  itself to its state prior to the execution of the faulting instruction».
  В модели это регистры общего назначения (включая ESP), EFLAGS, EIP и
  сегментные регистры целиком (селектор и скрытую часть): снимок делается
  перед каждой инструкцией и восстанавливается перед доставкой исключения,
  поднятого самой инструкцией.
- **Что не откатывается.**  CR2 (адрес страничной ошибки), DR6/DR7, A/D-биты,
  проставленные при обходе таблиц страниц, пометка accessed в дескрипторах и
  записи в память, которые инструкция успела сделать: процессор тоже не
  возвращает их.
- **REP-строки — единственное исключение.**  Процессор «saves the necessary
  registers … to allow it to restore itself», но для команд с префиксом
  повторения работа идёт итерациями: прерывание берётся «at the end of the
  current iteration with the registers set to execute the next iteration», и
  fault внутри итерации — на той же границе.  Выполненные итерации не
  повторяются, ECX/ESI/EDI показывают прогресс; ядро фиксирует снимок после
  каждой завершённой итерации MOVS/CMPS/STOS/LODS/SCAS и INS/OUTS (циклы
  порта тем более нельзя повторять).
- Трапы и аборты не менялись: адрес возврата трапа указывает на следующую
  команду, двойная ошибка по-прежнему останавливает ядро.

## Граница нативного блока

Для ближних `CALL r/m32` и `JMP r/m32` (Intel Vol. 2,
[`242691-001.pdf`](242691-001.pdf), стр. 11-42 и 11-241) JIT проверяет
операнд в памяти по текущему эффективному адресу. CALL сохраняет цель
до изменения ESP и записи адреса возврата. Если проверка чтения цели
или записи в стек не проходит, нативный блок завершает только предыдущие
инструкции. EIP указывает на непройденный CALL или JMP, который выполняет
интерпретатор. Непройденная команда до выхода из JIT не изменяет ESP, стек
или состояние устройства. JMP оставляет ESP и область стека неизменными.

## Где контракт нарушался

`POP r/m32` читает значение стека и увеличивает ESP **до** записи в приёмник
(порядок эффективного адреса для `[esp+n]` от этого зависит — см. `case 0x8f`
в `src/cpu.cpp`).  Если приёмник отсутствует в памяти, запись давала #PF
после того, как ESP уже ушёл на 4 байта; откат не выполнялся ни для этой
команды, ни для любых других, меняющих состояние до fault'а (IRET к
not-present сегменту оставлял стек без кадра возврата и т.п.).  После IRET
обработчика команда выполнялась второй раз с уже сдвинутым ESP.

## Зачем это гостю

Windows 95 держит страницы DOS-виртуальной машины в подкачке, и её VDD
(видео-VxD) восстанавливает образ регистров VM командами `pop [eax+off]` в
страницу BDA этой VM.  Первый же `pop dword [eax+10Ch]` на `0028:C0246C0A`
давал #PF (запись в отсутствующую страницу `C5C00000`), VMM подгружал
страницу и возвращался, команда снимала со стека второй dword — и все
следующие `pop` читали кадр на 4 байта выше.  `ret` обработчика уходил на
указатель per-VM данных VDD (`0028:C5D9F1FC`), ring 0 исполнял данные как
код: фатальная ошибка 0E `0028:C5D9F1FD` при любом запуске DOS-программы из
«Сеанса MS-DOS» (`D:\INSTALL.EXE` с диска WORLD9, пункт 13 `run.bat`).
Полная история — [docs/win95-blocker.md](../docs/win95-blocker.md), раздел
«Причина найдена: неточный fault в ядре CPU».

## Регрессионные тесты

`tests/test_cpu_modes.cpp`:

- `mode_pop_mem_page_fault_leaves_esp_unchanged` — обработчик #PF видит кадр
  под нетронутым ESP и, сделав страницу присутствующей, возвращает к `pop`,
  который выполняется ровно один раз;
- `mode_rep_movsd_page_fault_resumes_at_faulting_element` — `rep movsd` через
  границу страницы продолжается с fault'ящего элемента (источник на элемент
  выше приёмника: полный перезапуск перечитал бы перезаписанное);
- `mode_iret_to_not_present_segment_keeps_frame` — IRET к not-present
  сегменту даёт #NP(selector) с кадром возврата, всё ещё лежащим в стеке.
