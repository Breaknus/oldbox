cmake_minimum_required(VERSION 3.25)
project(oldbox VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(OLDBOX_WITH_SDL "Build the SDL3 frontend" ON)
option(OLDBOX_BUILD_TESTS "Build unit and integration tests" ON)
option(OLDBOX_BUILD_BENCH "Build the standalone headless benchmark" OFF)
option(OLDBOX_VOODOO_SCALAR "Use scalar Voodoo texture filtering for reference comparisons" OFF)
option(OLDBOX_FETCH_SDL "Fetch SDL3 when no system package is found" ON)
option(OLDBOX_MACOS_FULL_LTO "Enable full link-time optimization for supported macOS Release builds" OFF)

# OldBox runs a REAL Award BIOS dump (assets/bios/EP-ZXA.bin) provided
# via --bios / assets.
function(oldbox_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE /W4 /permissive- /utf-8 /Zc:__cplusplus /bigobj)
        # The emulator deliberately uses the portable CRT functions (getenv,
        # sscanf, fopen, localtime) on every platform.  MSVC's _CRT_SECURE
        # deprecation is about optional bounds-checked replacements, not about
        # a defect in this code, so keep it out of the /W4 warning stream.
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
        # The emulator keeps a few large tables; the default Windows stack is
        # only 1 MiB, which is too tight for a stack-allocated Machine.
        target_link_options(${target} PRIVATE /STACK:8388608)
    else()
        target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Wno-unused-parameter)
    endif()
endfunction()

find_package(Threads REQUIRED)

add_library(oldbox_core STATIC
    src/common.cpp
    src/config.cpp
    src/hotkey.cpp
    src/bus.cpp
    src/trace.cpp
    src/flash.cpp
    src/pci.cpp
    src/cpu.cpp
    src/cpu_jit.cpp
    src/cpu_jit_memory.cpp
    src/cpu_0f.cpp
    src/cpu_x87.cpp
    src/cpu_system.cpp
    src/cpu_apic.cpp
    src/machine.cpp
    src/cmos_image.cpp
    src/state.cpp
    src/console.cpp
    src/perf.cpp
    src/keymap.cpp
    src/i440bx.cpp
    src/piix4.cpp
    src/usb.cpp
    src/pic.cpp
    src/pit.cpp
    src/rtc.cpp
    src/dma.cpp
    src/keyboard.cpp
    src/smbus.cpp
    src/lm78.cpp
    src/w83877tf.cpp
    src/s3_trio64.cpp
    src/voodoo.cpp
    src/awe64.cpp
    src/opl3.cpp
    src/emu8000.cpp
    src/ata.cpp
    src/floppy.cpp
    src/sha256.cpp
    src/scan_process.cpp
    src/disk_inspect.cpp
    src/hdd_format.cpp
    src/game_library.cpp
    src/launch_plan.cpp
    src/ui_scroll.cpp
)
target_include_directories(oldbox_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_include_directories(oldbox_core SYSTEM PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann)
target_link_libraries(oldbox_core PRIVATE Threads::Threads)
if(WIN32)
    # Dynamic unwind table registration for generated native JIT code.
    target_link_libraries(oldbox_core PRIVATE ntdll)
endif()
target_compile_definitions(oldbox_core PUBLIC OLDBOX_VERSION="${PROJECT_VERSION}")
oldbox_warnings(oldbox_core)
if(OLDBOX_VOODOO_SCALAR)
    set_source_files_properties(src/voodoo.cpp PROPERTIES COMPILE_DEFINITIONS OLDBOX_VOODOO_SCALAR=1)
endif()

if(OLDBOX_WITH_SDL)
    if(OLDBOX_FETCH_SDL)
        # The console overlay uses SDL_RenderDebugText (SDL 3.2+).
        find_package(SDL3 3.2 QUIET)
        if(NOT SDL3_FOUND)
            if(UNIX AND NOT APPLE)
                include(CheckIncludeFile)
                check_include_file(X11/Xlib.h OLDBOX_HAVE_X11)
                check_include_file(wayland-client.h OLDBOX_HAVE_WAYLAND)
                if(NOT OLDBOX_HAVE_X11 AND NOT OLDBOX_HAVE_WAYLAND)
                    set(SDL_UNIX_CONSOLE_BUILD ON CACHE BOOL "" FORCE)
                endif()
            endif()
            include(FetchContent)
            FetchContent_Declare(SDL3
                URL https://github.com/libsdl-org/SDL/releases/download/release-3.2.30/SDL3-3.2.30.tar.gz
                URL_HASH SHA256=4c3b09330d866dc52eb65b66259a6684ad387252ca8c57901b3a2b534eb42e3d
                DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
            set(SDL_SHARED OFF CACHE BOOL "" FORCE)
            set(SDL_STATIC ON CACHE BOOL "" FORCE)
            set(SDL_TEST OFF CACHE BOOL "" FORCE)
            set(SDL_TESTS OFF CACHE BOOL "" FORCE)
            set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
            FetchContent_MakeAvailable(SDL3)
        endif()
    else()
        find_package(SDL3 3.2 REQUIRED)
    endif()
    add_executable(oldbox src/main.cpp src/sdl3.cpp src/launcher.cpp src/ui_text.cpp)
    target_compile_definitions(oldbox PRIVATE OLDBOX_WITH_SDL)
    target_link_libraries(oldbox PRIVATE oldbox_core SDL3::SDL3)
    target_include_directories(oldbox SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb)
    if(APPLE)
        target_link_libraries(oldbox PRIVATE "-framework CoreFoundation")
        target_link_options(oldbox PRIVATE "LINKER:-headerpad_max_install_names")
        configure_file(tools/OldBox-Info.plist.in OldBox-Info.plist @ONLY)
    endif()
    if(WIN32)
        target_compile_definitions(oldbox PRIVATE SDL_MAIN_HANDLED NOMINMAX WIN32_LEAN_AND_MEAN)
    endif()
    oldbox_warnings(oldbox)
else()
    add_executable(oldbox src/main.cpp)
    target_link_libraries(oldbox PRIVATE oldbox_core)
endif()

if(WIN32)
    # Explorer/taskbar icon embedded in oldbox.exe.  The artwork is generated
    # by tools/make_icon.py; the window icon set at runtime lives in
    # src/icon_rgba.inc.
    enable_language(RC)
    target_sources(oldbox PRIVATE src/oldbox.rc)
endif()

# Batch scan preprocessor (disc deskew/restoration, cover deskew).  The
# launcher applies the same code when importing scans.
add_executable(oldbox_scans src/scan_tool.cpp)
target_link_libraries(oldbox_scans PRIVATE oldbox_core)
oldbox_warnings(oldbox_scans)

if(OLDBOX_BUILD_BENCH)
    add_executable(oldbox_bench tools/oldbox_bench.cpp)
    target_link_libraries(oldbox_bench PRIVATE oldbox_core)
    target_include_directories(oldbox_bench SYSTEM PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/third_party/nlohmann)
    target_compile_definitions(oldbox_bench PRIVATE
        OLDBOX_BENCH_SYSTEM="${CMAKE_SYSTEM_NAME}"
        OLDBOX_BENCH_COMPILER="${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}"
        OLDBOX_BENCH_BUILD_TYPE="$<CONFIG>"
        OLDBOX_BENCH_SCALAR=$<BOOL:${OLDBOX_VOODOO_SCALAR}>)
    oldbox_warnings(oldbox_bench)
endif()

if(OLDBOX_BUILD_TESTS)
    enable_testing()
    add_executable(oldbox_tests tests/test_main.cpp tests/test_cpu.cpp tests/test_cpu_audit.cpp tests/test_cpu_instructions.cpp tests/test_cpu_modes.cpp tests/test_cpu_system.cpp tests/test_cpu_pins.cpp tests/test_cpu_fpu.cpp tests/test_cpu_jit.cpp tests/test_io.cpp tests/test_trace.cpp tests/test_voodoo.cpp
        tests/test_s3.cpp tests/test_audio.cpp tests/test_audio_config.cpp tests/test_opl_timing.cpp tests/test_opl_envelope.cpp tests/test_storage.cpp tests/test_devices.cpp
        tests/test_chipset.cpp
        tests/test_keyboard.cpp tests/test_machine.cpp tests/test_console.cpp tests/test_perf.cpp tests/test_sdl_frame_loop.cpp
        tests/test_usb.cpp tests/test_state.cpp tests/test_launcher_core.cpp tests/test_hdd_format.cpp
        tests/test_hotkey.cpp)
    target_link_libraries(oldbox_tests PRIVATE oldbox_core)
    target_include_directories(oldbox_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    oldbox_warnings(oldbox_tests)
    if(MSVC)
        target_compile_options(oldbox_tests PRIVATE /bigobj)
    endif()
    add_test(NAME oldbox_tests COMMAND oldbox_tests)
    # Tests use the asset paths published in the repository (assets/...).
    set_tests_properties(oldbox_tests PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    if(TARGET oldbox_bench)
        add_executable(oldbox_bench_fixture tests/bench_fixture.cpp)
        target_link_libraries(oldbox_bench_fixture PRIVATE oldbox_core)
        target_include_directories(oldbox_bench_fixture PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
        oldbox_warnings(oldbox_bench_fixture)
        add_test(NAME oldbox_bench_cli COMMAND ${CMAKE_COMMAND}
            "-DBENCH=$<TARGET_FILE:oldbox_bench>"
            "-DFIXTURE=$<TARGET_FILE:oldbox_bench_fixture>"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/test_bench.cmake)
    endif()
endif()

if(OLDBOX_MACOS_FULL_LTO)
    set(oldbox_mac_release_lto_flag "$<$<AND:$<PLATFORM_ID:Darwin>,$<CXX_COMPILER_ID:AppleClang>,$<CONFIG:Release>>:-flto=full>")
    foreach(target IN ITEMS oldbox_core oldbox oldbox_scans)
        target_compile_options(${target} PRIVATE "${oldbox_mac_release_lto_flag}")
    endforeach()
    if(TARGET oldbox_tests)
        target_compile_options(oldbox_tests PRIVATE "${oldbox_mac_release_lto_flag}")
        target_link_options(oldbox_tests PRIVATE "${oldbox_mac_release_lto_flag}")
    endif()
    target_link_options(oldbox PRIVATE "${oldbox_mac_release_lto_flag}")
    target_link_options(oldbox_scans PRIVATE "${oldbox_mac_release_lto_flag}")
    if(TARGET oldbox_bench)
        target_compile_options(oldbox_bench PRIVATE "${oldbox_mac_release_lto_flag}")
        target_link_options(oldbox_bench PRIVATE "${oldbox_mac_release_lto_flag}")
        if(TARGET oldbox_bench_fixture)
            target_compile_options(oldbox_bench_fixture PRIVATE "${oldbox_mac_release_lto_flag}")
            target_link_options(oldbox_bench_fixture PRIVATE "${oldbox_mac_release_lto_flag}")
        endif()
    endif()
endif()

install(TARGETS oldbox RUNTIME DESTINATION bin)
