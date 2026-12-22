cmake_minimum_required(VERSION 3.25)
project(oldbox VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(OLDBOX_WITH_SDL "Build the SDL3 frontend" ON)
option(OLDBOX_BUILD_TESTS "Build unit and integration tests" ON)
option(OLDBOX_FETCH_SDL "Fetch SDL3 when no system package is found" ON)
# z86 CPU backend (github.com/nand2mario/z86, vendored under z86/): builds the
# Verilated RTL model for side-by-side context comparison with the
# interpreter.  Requires Verilator >= 5.04 (5.032 miscompiles the RTL) and
# Python 3 with mpmath for the microcode images; Linux is the supported host.
option(OLDBOX_WITH_Z86 "Build the z86 (Verilator RTL) CPU backend" OFF)
option(OLDBOX_Z86_ASSERTS "Keep the z86 RTL verification asserts in the model" OFF)
option(OLDBOX_Z86_UC_LOW_MB "Low 1 MiB uncached (context-comparison test variant)" OFF)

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
    src/bus.cpp
    src/trace.cpp
    src/flash.cpp
    src/pci.cpp
    src/cpu.cpp
    src/cpu_jit.cpp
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
target_compile_definitions(oldbox_core PUBLIC OLDBOX_VERSION="${PROJECT_VERSION}")
oldbox_warnings(oldbox_core)

if(OLDBOX_WITH_Z86)
    find_program(VERILATOR_EXE verilator)
    if(NOT VERILATOR_EXE)
        message(FATAL_ERROR "OLDBOX_WITH_Z86 requires verilator >= 5.04 on PATH (apt verilator 5.032 is too old)")
    endif()
    execute_process(COMMAND ${VERILATOR_EXE} --getenv VERILATOR_ROOT
                    OUTPUT_VARIABLE VERILATOR_ROOT
                    OUTPUT_STRIP_TRAILING_WHITESPACE
                    RESULT_VARIABLE VERILATOR_ROOT_RC)
    if(NOT VERILATOR_ROOT_RC EQUAL 0 OR NOT VERILATOR_ROOT)
        message(FATAL_ERROR "cannot query VERILATOR_ROOT from ${VERILATOR_EXE}")
    endif()
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    execute_process(COMMAND ${Python3_EXECUTABLE} -c "import mpmath"
                    RESULT_VARIABLE Z86_MPMATH_RC OUTPUT_QUIET ERROR_QUIET)
    if(NOT Z86_MPMATH_RC EQUAL 0)
        message(FATAL_ERROR "OLDBOX_WITH_Z86 needs the Python mpmath module (python3-mpmath)")
    endif()
    set(Z86_DIR ${CMAKE_CURRENT_SOURCE_DIR}/z86)
    set(Z86_MICROCODE_DIR ${Z86_DIR}/.build/microcode-rtl)
    set(Z86_MDIR ${CMAKE_CURRENT_BINARY_DIR}/z86_model)
    set(Z86_LIB ${Z86_MDIR}/libz86model.a)
    # Microcode images (microcode/tools/build.py) feed rtl/files.f.
    add_custom_command(
        OUTPUT ${Z86_MICROCODE_DIR}/.stamp
        COMMAND ${Python3_EXECUTABLE} ${Z86_DIR}/microcode/tools/build.py --output ${Z86_MICROCODE_DIR}
        COMMAND ${CMAKE_COMMAND} -E touch ${Z86_MICROCODE_DIR}/.stamp
        DEPENDS ${Z86_DIR}/microcode/tools/build.py
        VERBATIM)
    file(GLOB_RECURSE Z86_RTL_SOURCES ${Z86_DIR}/rtl/*.sv)
    # One static archive with the Verilated model and its runtime.  The RTL's
    # verification asserts cost a large share of every eval; they are off by
    # default and can be re-enabled with OLDBOX_Z86_ASSERTS=ON for debugging.
    set(Z86_ASSERT_FLAG --assert)
    if(OLDBOX_Z86_ASSERTS)
        message(STATUS "z86 model: RTL verification asserts enabled")
    else()
        set(Z86_ASSERT_FLAG)
        message(STATUS "z86 model: RTL verification asserts disabled (OLDBOX_Z86_ASSERTS=OFF)")
    endif()
    set(Z86_UC_FLAG)
    if(OLDBOX_Z86_UC_LOW_MB)
        # Whole low 1 MiB uncached: stores become bus-observable immediately,
        # which the context-comparison tests need (the default WB L1D holds
        # them until eviction).  The Award decompressor's fast-string PM copy
        # wedges on this configuration, so the emulator binary builds with
        # the default mask - keep the two variants in separate build trees.
        set(Z86_UC_FLAG "-GLOW_1MB_UC_MASK=16'hffff")
        message(STATUS "z86 model: low 1 MiB uncached (test variant)")
    endif()
    add_custom_command(
        OUTPUT ${Z86_LIB}
        COMMAND ${CMAKE_COMMAND} -E make_directory ${Z86_MDIR}
        COMMAND ${CMAKE_COMMAND} -E chdir ${Z86_DIR}
                ${VERILATOR_EXE} --cc --build --timing ${Z86_ASSERT_FLAG} -O3 -j 32 --threads 4
                -CFLAGS -O3 -CFLAGS -march=native
                --top-module z86 -f rtl/files.f --Mdir ${Z86_MDIR}
                --lib-create z86model ${Z86_UC_FLAG}
        DEPENDS ${Z86_MICROCODE_DIR}/.stamp ${Z86_RTL_SOURCES}
        VERBATIM)
    add_library(z86_model STATIC IMPORTED GLOBAL)
    set_target_properties(z86_model PROPERTIES IMPORTED_LOCATION ${Z86_LIB})
    add_custom_target(z86_model_build DEPENDS ${Z86_LIB})
    target_sources(oldbox_core PRIVATE src/cpu_z86.cpp z86/sim/z86_model.cpp)
    target_compile_definitions(oldbox_core PUBLIC OLDBOX_WITH_Z86)
    target_include_directories(oldbox_core PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/z86
        ${Z86_MDIR}
        ${VERILATOR_ROOT}/include
        ${VERILATOR_ROOT}/include/vltstd)
    target_link_libraries(oldbox_core PUBLIC z86_model)
    add_dependencies(oldbox_core z86_model_build)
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

if(OLDBOX_BUILD_TESTS)
    enable_testing()
    add_executable(oldbox_tests tests/test_main.cpp tests/test_cpu_z86_fuzz.cpp tests/test_cpu.cpp tests/test_cpu_audit.cpp tests/test_cpu_instructions.cpp tests/test_cpu_modes.cpp tests/test_cpu_system.cpp tests/test_cpu_pins.cpp tests/test_cpu_fpu.cpp tests/test_cpu_jit.cpp tests/test_io.cpp tests/test_trace.cpp tests/test_voodoo.cpp
        tests/test_s3.cpp tests/test_audio.cpp tests/test_audio_config.cpp tests/test_opl_timing.cpp tests/test_opl_envelope.cpp tests/test_storage.cpp tests/test_devices.cpp
        tests/test_chipset.cpp
        tests/test_keyboard.cpp tests/test_machine.cpp tests/test_console.cpp tests/test_perf.cpp tests/test_sdl_frame_loop.cpp
        tests/test_usb.cpp tests/test_state.cpp tests/test_launcher_core.cpp)
    target_link_libraries(oldbox_tests PRIVATE oldbox_core)
    target_include_directories(oldbox_tests PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    oldbox_warnings(oldbox_tests)
    if(OLDBOX_WITH_Z86)
        target_sources(oldbox_tests PRIVATE tests/test_cpu_z86.cpp)
        target_compile_definitions(oldbox_tests PRIVATE OLDBOX_WITH_Z86)
    endif()
    if(MSVC)
        target_compile_options(oldbox_tests PRIVATE /bigobj)
    endif()
    add_test(NAME oldbox_tests COMMAND oldbox_tests)
    # Tests use the asset paths published in the repository (assets/...).
    set_tests_properties(oldbox_tests PROPERTIES WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
endif()

install(TARGETS oldbox RUNTIME DESTINATION bin)
