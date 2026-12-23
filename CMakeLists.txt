cmake_minimum_required(VERSION 3.24)

option(KZ_MACOS_PHASE0_ONLY "Configure only the macOS Phase 0 host and portable VU gates" OFF)
option(KZ_PORTABLE_VU_ONLY "Configure only the portable VU interpreter conformance gate" OFF)
if(KZ_MACOS_PHASE0_ONLY)
    project(KillzoneRecompMacPhase0 CXX)
    if(NOT APPLE)
        message(FATAL_ERROR "KZ_MACOS_PHASE0_ONLY requires a macOS host")
    endif()
    if(NOT CMAKE_SYSTEM_PROCESSOR MATCHES "arm64|aarch64|ARM64"
       AND NOT CMAKE_OSX_ARCHITECTURES MATCHES "(^|;)arm64($|;)")
        message(FATAL_ERROR "KZ_MACOS_PHASE0_ONLY requires an Apple Silicon ARM64 target")
    endif()
    enable_language(OBJCXX)
    include(CTest)
    set(KZ_SDL3_SOURCE_DIR
        "${CMAKE_SOURCE_DIR}/ext/sdl3/SDL3-3.4.16-source"
        CACHE PATH "Locked SDL 3.4.16 source tree")
    if(NOT EXISTS "${KZ_SDL3_SOURCE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR
            "The locked SDL 3.4.16 source tree is missing at ${KZ_SDL3_SOURCE_DIR}. "
            "Provision the sdl3-source record from config/dependencies.lock.json.")
    endif()
    set(SDL_SHARED ON CACHE BOOL "" FORCE)
    set(SDL_STATIC OFF CACHE BOOL "" FORCE)
    set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
    set(SDL_TESTS OFF CACHE BOOL "" FORCE)
    set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(SDL_INSTALL OFF CACHE BOOL "" FORCE)
    add_subdirectory("${KZ_SDL3_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/_deps/sdl3-build" EXCLUDE_FROM_ALL)
    add_subdirectory(host)
    add_subdirectory(ext/kzvu/portable)
    return()
endif()

if(KZ_PORTABLE_VU_ONLY)
    project(KillzoneRecompPortableVu CXX)
    include(CTest)
    add_subdirectory(ext/kzvu/portable)
    return()
endif()

set(KZ_GENERATED_DIR "${CMAKE_SOURCE_DIR}/generated" CACHE PATH "PS2Recomp output for SCUS_974.02")
include(cmake/KzPreflight.cmake)
kz_preflight_before_project()
project(KillzoneRecomp CXX C)
kz_preflight_after_project()
include(CTest)
find_package(SDL3 3.4.16 EXACT CONFIG REQUIRED
    PATHS "${CMAKE_SOURCE_DIR}/ext/sdl3/SDL3-3.4.16/cmake"
    NO_DEFAULT_PATH)
add_subdirectory(host)

# Shipping build is RelWithDebInfo (symbols for crash reports). CMake's default for it is /O2 /Ob1 (no automatic
# inlining) with security cookies and incremental linking, which cost the hot generated code measurably (out-of-line
# memory helpers, __security_check_cookie in profiles). Keep strict float semantics (no /fp:fast: PS2 float
# emulation depends on it). KZ_FAST_FLAGS=OFF restores CMake's defaults.
option(KZ_FAST_FLAGS "Release-grade optimisation flags for RelWithDebInfo" ON)
# CPU baseline of the whole build (issue #8). Every library below takes its /arch flag from KZ_ARCH_FLAG.
#   MULTI (default): one exe for any x64 CPU with SSE4.1 (Intel Core 2 Penryn / AMD Bulldozer and newer), as PCSX2's
#         multi-ISA build: everything is compiled for the baseline (MSVC: no /arch, so SSE2 code generation with SSE4.1
#         intrinsics; clang-cl: x86-64 + SSE4.1), and PCSX2's per-ISA GS / IPU / SPU2 files are compiled three times
#         (SSE4.1, AVX, AVX2) and picked at run time from CPUID (ext/kzgs/CMakeLists.txt, "MULTI").
#   AVX2: everything for AVX2 (x86-64-v3: Haswell / Ryzen and newer).
#   SSE4: everything for SSE4.2 + POPCNT (x86-64-v2: Intel Nehalem / AMD Bulldozer and newer).
set(KZ_ISA "MULTI" CACHE STRING "CPU baseline: MULTI, AVX2 or SSE4")
set_property(CACHE KZ_ISA PROPERTY STRINGS MULTI SSE4 AVX2)
if(KZ_ISA STREQUAL "SSE4")
    set(KZ_ARCH_FLAG "/arch:SSE4.2")
    set(KZ_CLANG_ARCH "/clang:-march=x86-64-v2")
elseif(KZ_ISA STREQUAL "AVX2")
    set(KZ_ARCH_FLAG "/arch:AVX2")
    set(KZ_CLANG_ARCH "/clang:-march=x86-64-v3")
elseif(KZ_ISA STREQUAL "MULTI")
    set(KZ_ARCH_FLAG "")
    set(KZ_CLANG_ARCH "/clang:-march=x86-64 /clang:-msse4.1")
else()
    message(FATAL_ERROR "KZ_ISA must be MULTI, AVX2 or SSE4 (got '${KZ_ISA}')")
endif()
set(KZGS_ISA "${KZ_ISA}" CACHE STRING "" FORCE)

# Development link: /OPT:NOICF instead of /OPT:ICF. Identical-COMDAT folding over the ~250 generated unity objects is
# most of the killzone.exe link (MSVC, warm cache: 3.8 s -> 1.0 s; the exe grows ~1.5 MB). Compile flags are unchanged,
# so toggling it on an existing build directory only relinks. Leave OFF for builds that get packaged.
option(KZ_DEV_LINK "Faster killzone.exe link for the edit-build-test loop (no identical-COMDAT folding)" OFF)
if(KZ_DEV_LINK)
    set(_kz_icf "/OPT:NOICF")
else()
    set(_kz_icf "/OPT:ICF")
endif()
# clang-cl (opt-in: configure with -DCMAKE_C_COMPILER=<llvm>/clang-cl.exe -DCMAKE_CXX_COMPILER=<llvm>/clang-cl.exe, see
# docs/findings.md "clang-cl build"): same option set, spelled for clang. Float semantics stay strict:
# -ffp-contract=off (no FMA fusing of a*b+c: PS2 float emulation is bit-exact), never /fp:fast. The kz* libraries
# (PCSX2 code) add their own /fp:contract ${KZ_ARCH_FLAG} after these, as they do with MSVC.
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    set(KZ_CLANG_CL ON)
else()
    set(KZ_CLANG_CL OFF)
endif()
# Optional clang-cl extras (all OFF by default):
#   -DKZ_CLANG_LTO=thin|full   link-time optimisation. Needs llvm-lib as the archiver (MSVC lib.exe does not index
#                              bitcode): also pass -DCMAKE_AR=<llvm>/bin/llvm-lib.exe -DCMAKE_LINKER=<llvm>/bin/lld-link.exe
#   -DKZ_CLANG_PGO_GEN=ON      instrumented build (writes <cwd>/kz_%p.profraw at exit; run a gameplay session,
#                              then llvm-profdata merge -output=kz.profdata *.profraw)
#   -DKZ_CLANG_PGO_USE=<file>  optimise with that .profdata
set(KZ_CLANG_LTO "" CACHE STRING "clang-cl LTO mode: empty, thin or full")
option(KZ_CLANG_PGO_GEN "clang-cl: build an instrumented (profile-generating) binary" OFF)
set(KZ_CLANG_PGO_USE "" CACHE FILEPATH "clang-cl: .profdata to optimise with")
if(KZ_CLANG_CL AND KZ_FAST_FLAGS)
    set(_kz_clang_opt "/Zi /O2 /Oi /Gy /Gw /GS- ${KZ_CLANG_ARCH} /clang:-ffp-contract=off /DNDEBUG")
    set(_kz_clang_link "/DEBUG /INCREMENTAL:NO /OPT:REF ${_kz_icf}")
    if(KZ_CLANG_LTO)
        string(APPEND _kz_clang_opt " /clang:-flto=${KZ_CLANG_LTO}")
        string(APPEND _kz_clang_link " /lldltocache:${CMAKE_BINARY_DIR}/lto-cache")
    endif()
    if(KZ_CLANG_PGO_GEN)
        string(APPEND _kz_clang_opt " /clang:-fprofile-instr-generate")
        get_filename_component(_kz_llvm_bin "${CMAKE_CXX_COMPILER}" DIRECTORY)
        file(GLOB _kz_prof_rt "${_kz_llvm_bin}/../lib/clang/*/lib/windows/clang_rt.profile-x86_64.lib")
        list(GET _kz_prof_rt 0 _kz_prof_rt)
        string(APPEND _kz_clang_link " \"${_kz_prof_rt}\"")
    elseif(KZ_CLANG_PGO_USE)
        string(APPEND _kz_clang_opt " /clang:-fprofile-instr-use=${KZ_CLANG_PGO_USE} /clang:-Wno-profile-instr-unprofiled /clang:-Wno-profile-instr-out-of-date /clang:-Wno-backend-plugin")
    endif()
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "${_kz_clang_opt}")
    set(CMAKE_C_FLAGS_RELWITHDEBINFO "${_kz_clang_opt}")
    set(CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO "${_kz_clang_link}")
elseif(MSVC AND KZ_FAST_FLAGS)
    set(CMAKE_CXX_FLAGS_RELWITHDEBINFO "/Zi /O2 /Ob3 /Oi /Gy /Gw /GS- /Qspectre- ${KZ_ARCH_FLAG} /DNDEBUG")
    set(CMAKE_C_FLAGS_RELWITHDEBINFO "/Zi /O2 /Ob3 /Oi /Gy /Gw /GS- /Qspectre- ${KZ_ARCH_FLAG} /DNDEBUG")
    set(CMAKE_EXE_LINKER_FLAGS_RELWITHDEBINFO "/DEBUG /INCREMENTAL:NO /OPT:REF ${_kz_icf}")
endif()

# PS2Recomp runtime + IOP only (recompiler/analyzer are built separately by tools/scripts/build_ps2recomp.bat)
set(PS2X_BUILD_RECOMP OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_ANALYZER OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_TEST OFF CACHE BOOL "" FORCE)
set(PS2X_BUILD_STUDIO OFF CACHE BOOL "" FORCE)
set(PS2X_ENABLE_AGRESSIVE_LOGS OFF CACHE BOOL "" FORCE)  # per-call enter/exit trace: ~500MB per 30s
if(BUILD_TESTING)
    set(KZGS_BUILD_TEST ON CACHE BOOL "" FORCE)
    set(KZVU_BUILD_TEST ON CACHE BOOL "" FORCE)
    set(KZIPU_BUILD_TEST ON CACHE BOOL "" FORCE)
    set(KZSPU2_BUILD_TEST ON CACHE BOOL "" FORCE)
    set(KZ_BYOD_ISO "$ENV{KZ_ISO}" CACHE FILEPATH
        "Authorized disc image used only by CTest tests labeled byod")
endif()
add_subdirectory(ext/PS2Recomp)
add_subdirectory(ext/kzgs)   # PCSX2 hardware GS as a library (ext/kzgs/README.md)
add_subdirectory(ext/kzvu)   # PCSX2 microVU (VU1 recompiler) as a library (ext/kzvu/README.md)
add_subdirectory(ext/kzvu/portable) # PS2Recomp VU interpreter without x86 microVU
add_subdirectory(ext/kzipu)  # PCSX2 IPU (MPEG decoder) as a library (ext/kzipu/README.md)
add_subdirectory(ext/kzspu2) # PCSX2 SPU2 (sound) as a library (ext/kzspu2/README.md)

# Generated code lives outside the repo (derived from the game ELF). Point KZ_GENERATED_DIR at it.
file(GLOB KZ_GENERATED_SRC CONFIGURE_DEPENDS "${KZ_GENERATED_DIR}/*.cpp")
list(LENGTH KZ_GENERATED_SRC KZ_GENERATED_COUNT)
message(STATUS "Killzone: ${KZ_GENERATED_COUNT} generated sources")

# Each PAL executable is recompiled separately with prefixed symbols and a register function that fills the live US
# function table. Missing generated directories simply leave that exact disc unsupported by the build.
set(KZ_GENERATED_PAL_DIR "${CMAKE_SOURCE_DIR}/generated_pal" CACHE PATH "PS2Recomp output for SCES_528.93; empty = unsupported")
set(KZ_GENERATED_EU_DIR "${CMAKE_SOURCE_DIR}/generated_eu" CACHE PATH "PS2Recomp output for SCES_520.04; empty = unsupported")

function(kz_find_generated_version key generated_dir register_function serial)
    set(KZ_HAVE_${key} OFF PARENT_SCOPE)
    if(generated_dir AND EXISTS "${generated_dir}/register_functions.cpp")
        file(STRINGS "${generated_dir}/register_functions.cpp" _kz_register
             REGEX "${register_function}" LIMIT_COUNT 1)
        if(_kz_register)
            # Every PAL set fills the US live table, so config/killzone.toml must reserve through its final address.
            file(STRINGS "${generated_dir}/register_functions.cpp" _kz_version_end
                 REGEX "${register_function}End = 0x" LIMIT_COUNT 1)
            file(STRINGS "${KZ_GENERATED_DIR}/register_functions.cpp" _kz_us_end
                 REGEX "g_ps2RecompiledFunctionTableEnd = 0x" LIMIT_COUNT 1)
            string(REGEX MATCH "0x[0-9a-fA-F]+" _kz_version_end "${_kz_version_end}")
            string(REGEX MATCH "0x[0-9a-fA-F]+" _kz_us_end "${_kz_us_end}")
            if(_kz_version_end AND _kz_us_end)
                math(EXPR _kz_version_end_n "${_kz_version_end}")
                math(EXPR _kz_us_end_n "${_kz_us_end}")
                if(_kz_version_end_n GREATER _kz_us_end_n)
                    message(FATAL_ERROR "Killzone: ${serial} code ends at ${_kz_version_end} but the US function table ends "
                                        "at ${_kz_us_end}: raise table_end_min in config/killzone.toml to at least "
                                        "${_kz_version_end} and regenerate the US set")
                endif()
            endif()
            file(GLOB _kz_generated_src CONFIGURE_DEPENDS "${generated_dir}/*.cpp")
            list(LENGTH _kz_generated_src _kz_generated_count)
            set(KZ_GENERATED_${key}_SRC "${_kz_generated_src}" PARENT_SCOPE)
            set(KZ_HAVE_${key} ON PARENT_SCOPE)
            message(STATUS "Killzone: ${_kz_generated_count} generated sources for ${serial}")
        else()
            message(WARNING "Killzone: ${generated_dir} was not generated with table_register_function = "
                            "${register_function}; ${serial} is not supported by this build")
        endif()
    else()
        message(STATUS "Killzone: no generated code for ${serial} (${generated_dir}); that disc is not supported")
    endif()
endfunction()

kz_find_generated_version(PAL "${KZ_GENERATED_PAL_DIR}" "kzPalRegisterFunctionTable" "SCES-52893")
kz_find_generated_version(EU "${KZ_GENERATED_EU_DIR}" "kzEuRegisterFunctionTable" "SCES-52004")

file(GLOB KZ_SRC CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/src/*.cpp")
list(FILTER KZ_SRC EXCLUDE REGEX "/kz_(crash|profiler|sampler)\\.cpp$")

# Our code lives in its own library so its dependencies (SDL3, ImGui, ...) never change the compile flags of the
# ~250 generated-code unity batches (a flag change there means a full rebuild: about 2 minutes with MSVC, 1 with
# clang-cl, on 16 cores).
include(FetchContent)
FetchContent_GetProperties(imgui SOURCE_DIR KZ_IMGUI_DIR)
add_library(kz_port STATIC
    ${KZ_SRC}
    "${KZ_IMGUI_DIR}/backends/imgui_impl_sdl3.cpp"
    "${KZ_IMGUI_DIR}/backends/imgui_impl_sdlrenderer3.cpp")
target_include_directories(kz_port PRIVATE "${CMAKE_SOURCE_DIR}/src" "${KZ_IMGUI_DIR}" "${KZ_IMGUI_DIR}/backends")
target_link_libraries(kz_port PRIVATE kz_host_core ps2_runtime SDL3::SDL3 imgui kz_pcsx2_libs) # kzgs kzvu kzipu kzspu2, see below
target_compile_definitions(kz_port PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
if(KZ_HAVE_PAL)
    target_compile_definitions(kz_port PRIVATE KZ_HAVE_PAL=1) # src/kz_region.cpp fills the function table from the PAL set
endif()
if(KZ_HAVE_EU)
    target_compile_definitions(kz_port PRIVATE KZ_HAVE_EU=1)
endif()
# The CPU check runs before the C runtime on any x64 CPU, so it is built without AVX2 (src/kz_cpucheck.cpp, issue #14).
# KZ_CPUCHECK_ISA tells it which instructions this build needs: 0 = MULTI, 1 = SSE4, 2 = AVX2.
if(KZ_ISA STREQUAL "MULTI")
    set(_kz_cpucheck_isa 0)
elseif(KZ_ISA STREQUAL "SSE4")
    set(_kz_cpucheck_isa 1)
else()
    set(_kz_cpucheck_isa 2)
endif()
set_source_files_properties("${CMAKE_SOURCE_DIR}/src/kz_cpucheck.cpp" PROPERTIES COMPILE_DEFINITIONS "KZ_CPUCHECK_ISA=${_kz_cpucheck_isa}")
if(KZ_CLANG_CL)
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/kz_cpucheck.cpp" PROPERTIES COMPILE_OPTIONS "/arch:SSE2;/clang:-march=x86-64")
elseif(MSVC)
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/kz_cpucheck.cpp" PROPERTIES COMPILE_OPTIONS "/arch:SSE2")
endif()
if(KZ_CLANG_CL AND KZ_CLANG_PGO_GEN)
    target_compile_definitions(kz_port PRIVATE KZ_PGO_GEN=1)
endif()

# The PCSX2 libraries as the exe links them: kz_pcsx2_libs (kzgs, kzvu, kzipu, kzspu2) for the game, kz_gs_libs (kzgs) for
# kz_gs_replay.
# KZ_ISA=MULTI: the AVX/AVX2 copies of the per-ISA files emit their own out-of-line copies of inline functions from the
# shared headers (STL, fmt, GSVector, ...) under the same names as the baseline code, and the linker keeps one copy of
# each (COMDAT "select any"). link.exe keeps the copy from the object it loads first; /WHOLEARCHIVE members are loaded
# like objects named on the command line, in command-line order, before any library member pulled in on demand. So the
# shared kzgs, kzipu and kzspu2 libraries are whole-archived first, then every SSE4.1 copy, then every AVX copy, then
# every AVX2 copy: a function the baseline code of those libraries uses resolves to a baseline build of it. (kz_port is
# whole-archived by the exe ahead of these.) kzvu cannot be whole-archived (it carries the same pcsx2/common objects as
# kzgs, LNK2005), so it, ps2_runtime and imgui are still pulled on demand after the per-ISA copies; a function only they
# and an AVX copy emit out of line could still resolve to the AVX copy, which a scan of the linked exe catches.
add_library(kz_pcsx2_libs INTERFACE)
add_library(kz_gs_libs INTERFACE)
if(KZ_ISA STREQUAL "MULTI")
    set(_kz_isa_libs "")
    set(_kz_gs_isa_libs "")
    foreach(_isa sse4 avx avx2)
        get_property(_libs GLOBAL PROPERTY KZ_MULTI_ISA_LIBS_${_isa})
        list(APPEND _kz_isa_libs ${_libs})
        list(FILTER _libs INCLUDE REGEX "^kzgs_")
        list(APPEND _kz_gs_isa_libs ${_libs})
    endforeach()
    list(JOIN _kz_isa_libs "," _kz_isa_libs)
    list(JOIN _kz_gs_isa_libs "," _kz_gs_isa_libs)
    target_link_libraries(kz_pcsx2_libs INTERFACE "$<LINK_LIBRARY:WHOLE_ARCHIVE,kzgs,kzipu,kzspu2,${_kz_isa_libs}>" kzvu)
    target_link_libraries(kz_gs_libs INTERFACE "$<LINK_LIBRARY:WHOLE_ARCHIVE,kzgs,${_kz_gs_isa_libs}>")
else()
    target_link_libraries(kz_pcsx2_libs INTERFACE kzgs kzvu kzipu kzspu2)
    target_link_libraries(kz_gs_libs INTERFACE kzgs)
endif()

add_executable(killzone
    ${KZ_GENERATED_SRC}
)
target_include_directories(killzone PRIVATE "${KZ_GENERATED_DIR}" "${CMAKE_SOURCE_DIR}/src")
# kz_port holds main() and the game override registration; link it whole so static registrars are kept.
target_link_libraries(killzone PRIVATE ps2_runtime "$<LINK_LIBRARY:WHOLE_ARCHIVE,kz_port>")
set_target_properties(killzone PROPERTIES
    UNITY_BUILD ON
    UNITY_BUILD_BATCH_SIZE 128
)
target_precompile_headers(killzone PRIVATE
    ext/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h
    ext/PS2Recomp/ps2xRuntime/include/ps2_runtime.h
    "${KZ_GENERATED_DIR}/ps2_recompiled_functions.h"
    "${KZ_GENERATED_DIR}/ps2_recompiled_stubs.h"
    ext/PS2Recomp/ps2xRuntime/include/ps2_syscalls.h
    ext/PS2Recomp/ps2xRuntime/include/ps2_stubs.h
)
if(MSVC)
    target_compile_options(killzone PRIVATE /bigobj /FS)
    # Start in the CPU check (src/kz_cpucheck.cpp), which then calls the normal C runtime start-up.
    target_link_options(killzone PRIVATE /ENTRY:kzCpuCheckEntry)
endif()

# PAL generated code uses the US code's flags and batching, but each set needs its own include directory and PCH so
# ps2_recompiled_functions.h resolves to that set's header.
function(kz_add_generated_version target generated_dir)
    add_library(${target} OBJECT ${ARGN})
    target_include_directories(${target} PRIVATE "${generated_dir}")
    target_link_libraries(${target} PRIVATE ps2_runtime)
    set_target_properties(${target} PROPERTIES
        UNITY_BUILD ON
        UNITY_BUILD_BATCH_SIZE 128
    )
    target_precompile_headers(${target} PRIVATE
        ext/PS2Recomp/ps2xRuntime/include/ps2_runtime_macros.h
        ext/PS2Recomp/ps2xRuntime/include/ps2_runtime.h
        "${generated_dir}/ps2_recompiled_functions.h"
        "${generated_dir}/ps2_recompiled_stubs.h"
        ext/PS2Recomp/ps2xRuntime/include/ps2_syscalls.h
        ext/PS2Recomp/ps2xRuntime/include/ps2_stubs.h
    )
    if(MSVC)
        target_compile_options(${target} PRIVATE /bigobj /FS)
    endif()
    target_sources(killzone PRIVATE $<TARGET_OBJECTS:${target}>)
endfunction()

if(KZ_HAVE_PAL)
    kz_add_generated_version(kz_generated_pal "${KZ_GENERATED_PAL_DIR}" ${KZ_GENERATED_PAL_SRC})
endif()
if(KZ_HAVE_EU)
    kz_add_generated_version(kz_generated_eu "${KZ_GENERATED_EU_DIR}" ${KZ_GENERATED_EU_SRC})
endif()
if(KZGS_ADDRESS_SANITIZER)
    target_link_options(killzone PRIVATE /fsanitize=address)
endif()

# Copy FFmpeg runtime DLLs next to killzone.exe (helper from ps2xRuntime).
ps2x_stage_ffmpeg_runtime_dlls(killzone)
kzgs_stage_resources(killzone)
# The FFmpeg package has its own libwebp.dll and libsharpyuv.dll, and the step above copies them after the link. Put the
# renderer's locked copies back, which config/package-allowlist.json expects. This has to stay after the FFmpeg step.
add_custom_command(TARGET killzone POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different ${KZGS_RUNTIME_DLLS} "$<TARGET_FILE_DIR:killzone>"
    VERBATIM)
# Keyboard and mouse button prompt pictures (Kenney Input Prompts, CC0; the licence file stays next to them): src/kz_prompts.cpp
add_custom_command(TARGET killzone POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_directory "${CMAKE_SOURCE_DIR}/resources/prompts" "$<TARGET_FILE_DIR:killzone>/resources/prompts"
    COMMENT "Staging the button prompt pictures"
    VERBATIM)
# One copy step for killzone and kz_gs_replay, which share an output directory (see kzgs_stage_resources).
add_custom_target(kz_stage_sdl3
    COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_FILE_DIR:killzone>
    COMMAND ${CMAKE_COMMAND} -E copy_if_different $<TARGET_FILE:SDL3::SDL3> $<TARGET_FILE_DIR:killzone>
    COMMENT "Staging the SDL3 runtime"
    VERBATIM)
add_dependencies(killzone kz_stage_sdl3)

# Offline GS trace replay (tools/gs_replay): renders a KZ_GS_TRACE recording through kzgs.
add_executable(kz_gs_replay tools/gs_replay/gs_replay.cpp)
target_link_libraries(kz_gs_replay PRIVATE kz_gs_libs SDL3::SDL3)
target_compile_features(kz_gs_replay PRIVATE cxx_std_20)
kzgs_stage_resources(kz_gs_replay)
add_dependencies(kz_gs_replay kz_stage_sdl3)
add_executable(kz_gs_replay_cpu tools/gs_replay/gs_replay_cpu.cpp)
target_link_libraries(kz_gs_replay_cpu PRIVATE ps2_runtime)
target_compile_features(kz_gs_replay_cpu PRIVATE cxx_std_20)

if(BUILD_TESTING)
    set(KZ_TEST_STATE_DIR "${CMAKE_BINARY_DIR}/test-state")
    set(KZ_TEST_CONFIG "${KZ_TEST_STATE_DIR}/missing/killzone.ini")
    set(KZ_TEST_VU0_CAPTURES "${KZ_TEST_STATE_DIR}/empty-vu0-captures")
    file(MAKE_DIRECTORY
        "${KZ_TEST_STATE_DIR}/product/work"
        "${KZ_TEST_STATE_DIR}/kzgs/component"
        "${KZ_TEST_STATE_DIR}/kzgs/d3d11"
        "${KZ_TEST_STATE_DIR}/kzgs/d3d12"
        "${KZ_TEST_STATE_DIR}/kzgs/vulkan"
        "${KZ_TEST_STATE_DIR}/kzipu"
        "${KZ_TEST_VU0_CAPTURES}")
    set(_kz_iso_free_environment
        "KZ_CONFIG=${KZ_TEST_CONFIG}"
        "KZ_ISO_FREE=1"
        "KZ_AUDIO_DEVICE=0"
        "PS2X_HEADLESS=1")

    function(kz_add_iso_free_test test_name target)
        add_test(NAME "${test_name}" COMMAND "$<TARGET_FILE:${target}>" ${ARGN})
        set_tests_properties("${test_name}" PROPERTIES
            LABELS "iso-free"
            ENVIRONMENT "${_kz_iso_free_environment}"
            TIMEOUT 180)
    endfunction()

    kz_add_iso_free_test(kz_product_selftest killzone --selftest)
    set_tests_properties(kz_product_selftest PROPERTIES
        LABELS "iso-free;product"
        WORKING_DIRECTORY "${KZ_TEST_STATE_DIR}/product")

    kz_add_iso_free_test(kz_spu2_component kzspu2_test)
    kz_add_iso_free_test(kz_vu1_component kzvu_test --no-bench)
    kz_add_iso_free_test(kz_vu0_component kzvu0_test "${KZ_TEST_VU0_CAPTURES}")
    kz_add_iso_free_test(kz_vu_flags_component kzvu_flags_test)
    kz_add_iso_free_test(kz_gs_component kzgs_test
        --renderer d3d11 --warp --frames 2 --stress-uploads 64
        --out "${KZ_TEST_STATE_DIR}/kzgs/component")
    kz_add_iso_free_test(kzgs_fsr1_reference kzgs_fsr1_test)
    kz_add_iso_free_test(kzgs_api_compatibility kzgs_api_compat_test)
    set_tests_properties(kzgs_api_compatibility PROPERTIES
        LABELS "iso-free;component;renderer" RESOURCE_LOCK kzgs_gpu)
    kz_add_iso_free_test(kzgs_temporal_contract kzgs_temporal_contract_test)
    kz_add_iso_free_test(kzgs_temporal_vulkan_validation kzgs_test --renderer vulkan --temporal-validation
        --out "${KZ_TEST_STATE_DIR}/kzgs/temporal")
    set_tests_properties(kzgs_temporal_vulkan_validation PROPERTIES
        LABELS "iso-free;renderer;vulkan-validation"
        RESOURCE_LOCK kzgs_gpu
        FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
    set_property(TEST kzgs_temporal_vulkan_validation APPEND PROPERTY ENVIRONMENT
        "VK_LAYER_VALIDATE_SYNC=0")
    if(KZGS_BUILD_FSR3_PROVIDER)
        kz_add_iso_free_test(kzgs_fsr3_vulkan_validation kzgs_test
            --renderer vulkan --fsr3-validation
            --out "${KZ_TEST_STATE_DIR}/kzgs/fsr3")
        set_tests_properties(kzgs_fsr3_vulkan_validation PROPERTIES
            LABELS "iso-free;renderer;vulkan-validation"
            RESOURCE_LOCK kzgs_gpu
            FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
        set_property(TEST kzgs_fsr3_vulkan_validation APPEND PROPERTY ENVIRONMENT
            "VK_LAYER_VALIDATE_SYNC=0")
    endif()
    kz_add_iso_free_test(kzgs_temporal_d3d11 kzgs_test --renderer d3d11 --warp --temporal-validation
        --out "${KZ_TEST_STATE_DIR}/kzgs/temporal-d3d11")
    set_tests_properties(kzgs_temporal_d3d11 PROPERTIES
        LABELS "iso-free;renderer"
        RESOURCE_LOCK kzgs_gpu)
    kz_add_iso_free_test(kzgs_vendor_conventions kzgs_vendor_conventions_test)
    kz_add_iso_free_test(kzgs_vendor_shim kzgs_vendor_shim_test)
    kz_add_iso_free_test(kzgs_xess_requirements kzgs_xess_requirements_test)
    kz_add_iso_free_test(kzgs_dlss_adapter kzgs_dlss_adapter_test)
    set_tests_properties(kzgs_vendor_conventions kzgs_vendor_shim kzgs_xess_requirements kzgs_dlss_adapter
        PROPERTIES LABELS "iso-free;component")
    add_test(NAME kzgs_vendor_configuration
        COMMAND "${CMAKE_COMMAND}" "-DKZGS_SOURCE=${CMAKE_SOURCE_DIR}"
            "-DKZGS_TEST_WORK=${CMAKE_BINARY_DIR}/kzgs-vendor-config-tests"
            "-DKZGS_FAKE_LIBRARY=$<TARGET_FILE:kzgs_vendor_config_stub>"
            "-DKZGS_PARTIAL_LIBRARY=$<TARGET_FILE:kzgs_vendor_config_partial_stub>"
            "-DKZGS_NEGOTIATION_LIBRARY=$<TARGET_FILE:kzgs_vendor_config_negotiation_stub>"
            "-DKZGS_GENERATOR=${CMAKE_GENERATOR}" "-DKZGS_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
            "-DKZGS_CXX_COMPILER=${CMAKE_CXX_COMPILER}"
            -P "${CMAKE_SOURCE_DIR}/ext/kzgs/test/kzgs_vendor_config_test.cmake")
    set_tests_properties(kzgs_vendor_configuration PROPERTIES LABELS "iso-free;component" TIMEOUT 120)
    kz_add_iso_free_test(kzgs_provider_vulkan_validation kzgs_provider_test "$<TARGET_FILE:kzgs_mock_provider>")
    set_tests_properties(kzgs_provider_vulkan_validation PROPERTIES
        LABELS "iso-free;renderer;vulkan-validation"
        RESOURCE_LOCK kzgs_gpu
        FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
    set_property(TEST kzgs_provider_vulkan_validation APPEND PROPERTY ENVIRONMENT
        "VK_LAYER_VALIDATE_SYNC=1")
    kz_add_iso_free_test(kzgs_provider_idle_error_validation kzgs_provider_test
        "$<TARGET_FILE:kzgs_mock_provider>" --uncertain-idle)
    set_tests_properties(kzgs_provider_idle_error_validation PROPERTIES
        LABELS "iso-free;renderer;vulkan-validation"
        RESOURCE_LOCK kzgs_gpu
        FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
    kz_add_iso_free_test(kzgs_provider_init_error_validation kzgs_provider_test
        "$<TARGET_FILE:kzgs_mock_provider>" --uncertain-init)
    set_tests_properties(kzgs_provider_init_error_validation PROPERTIES
        LABELS "iso-free;renderer;vulkan-validation"
        RESOURCE_LOCK kzgs_gpu
        FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
    kz_add_iso_free_test(kzgs_provider_reset_error_validation kzgs_provider_test
        "$<TARGET_FILE:kzgs_mock_provider>" --uncertain-reset)
    set_tests_properties(kzgs_provider_reset_error_validation PROPERTIES
        LABELS "iso-free;renderer;vulkan-validation"
        RESOURCE_LOCK kzgs_gpu
        FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
    kz_add_iso_free_test(kzgs_provider_present_validation kzgs_test
        --provider-validation "$<TARGET_FILE:kzgs_mock_provider>"
        --out "${KZ_TEST_STATE_DIR}/kzgs/provider")
    set_tests_properties(kzgs_provider_present_validation PROPERTIES
        LABELS "iso-free;renderer;vulkan-validation"
        RESOURCE_LOCK kzgs_gpu
        FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
    set_property(TEST kzgs_provider_present_validation APPEND PROPERTY ENVIRONMENT
        "VK_LAYER_VALIDATE_SYNC=0")
    kz_add_iso_free_test(kzgs_provider_gate_validation kzgs_test
        --provider-gate-validation "$<TARGET_FILE:kzgs_mock_provider>"
        --out "${KZ_TEST_STATE_DIR}/kzgs/provider-gate")
    set_tests_properties(kzgs_provider_gate_validation PROPERTIES
        LABELS "iso-free;renderer;vulkan-validation"
        RESOURCE_LOCK kzgs_gpu
        FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
    set_property(TEST kzgs_provider_gate_validation APPEND PROPERTY ENVIRONMENT
        "VK_LAYER_VALIDATE_SYNC=0")
    kz_add_iso_free_test(kzgs_fsr1_vulkan_validation kzgs_fsr1_gpu_test)
    set_tests_properties(kzgs_fsr1_vulkan_validation PROPERTIES
        LABELS "iso-free;renderer;vulkan-validation"
        RESOURCE_LOCK kzgs_gpu
        FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
    set_property(TEST kzgs_fsr1_vulkan_validation APPEND PROPERTY ENVIRONMENT
        "VK_LAYER_VALIDATE_SYNC=1")
    kz_add_iso_free_test(kzgs_vulkan_fsr1 kzgs_test --renderer vulkan --golden --fsr1-validation --frames 2
        --out "${KZ_TEST_STATE_DIR}/kzgs/fsr1")
    set_tests_properties(kzgs_vulkan_fsr1 PROPERTIES
        LABELS "iso-free;renderer;vulkan-validation"
        RESOURCE_LOCK kzgs_gpu
        FAIL_REGULAR_EXPRESSION "Validation Error;SYNC-HAZARD")
    set(_kz_fsr_replay_args
        "-DTEST_EXE=$<TARGET_FILE:kzgs_test>" "-DREPLAY_EXE=$<TARGET_FILE:kz_gs_replay>")
    if(TARGET kzgs_replay)
        list(APPEND _kz_fsr_replay_args "-DDEBUG_REPLAY_EXE=$<TARGET_FILE:kzgs_replay>")
    endif()
    add_test(NAME kzgs_fsr1_replay COMMAND "${CMAKE_COMMAND}" ${_kz_fsr_replay_args}
        -P "${CMAKE_SOURCE_DIR}/ext/kzgs/test/kzgs_fsr1_replay_test.cmake")
    set_tests_properties(kzgs_fsr1_replay PROPERTIES
        LABELS "iso-free;renderer"
        ENVIRONMENT "${_kz_iso_free_environment}"
        RESOURCE_LOCK kzgs_gpu TIMEOUT 180)
    kz_add_iso_free_test(kzgs_palette_guard kzgs_palette_test)
    kz_add_iso_free_test(kzgs_xbrz_scaler kzgs_xbrz_test)
    set_tests_properties(
        kz_spu2_component
        kz_vu1_component
        kz_vu0_component
        kz_gs_component
        kzgs_fsr1_reference
        kzgs_temporal_contract
        kzgs_palette_guard
        kzgs_xbrz_scaler
        PROPERTIES LABELS "iso-free;component")
    if(TARGET kzgs_xbrz_probe)
        kz_add_iso_free_test(kzgs_xbrz_probe kzgs_xbrz_probe
            --self-test "${KZ_TEST_STATE_DIR}/kzgs/xbrz-probe")
        set_tests_properties(kzgs_xbrz_probe PROPERTIES LABELS "iso-free;component")
    endif()
    set_tests_properties(kz_gs_component PROPERTIES RESOURCE_LOCK kzgs_gpu)

    kz_add_iso_free_test(kzgs_d3d11_golden kzgs_test
        --renderer d3d11 --warp --golden --frames 2
        --out "${KZ_TEST_STATE_DIR}/kzgs/d3d11")
    kz_add_iso_free_test(kzgs_software_golden kzgs_test
        --renderer software --warp --golden --frames 2
        --out "${KZ_TEST_STATE_DIR}/kzgs/software")
    kz_add_iso_free_test(kzgs_d3d12_golden kzgs_test
        --renderer d3d12 --warp --golden --frames 2
        --out "${KZ_TEST_STATE_DIR}/kzgs/d3d12")
    kz_add_iso_free_test(kzgs_d3d12_gpu_timing kzgs_test
        --renderer d3d12 --warp --gpu-timing-validation
        --out "${KZ_TEST_STATE_DIR}/kzgs/d3d12-gpu-timing")
    kz_add_iso_free_test(kzgs_vulkan_golden kzgs_test
        --renderer vulkan --golden --frames 2
        --out "${KZ_TEST_STATE_DIR}/kzgs/vulkan")
    set_tests_properties(
        kzgs_d3d11_golden
        kzgs_software_golden
        kzgs_d3d12_golden
        kzgs_vulkan_golden
        PROPERTIES
            LABELS "iso-free;golden;renderer"
            RESOURCE_LOCK kzgs_gpu)
    set_tests_properties(kzgs_d3d12_gpu_timing PROPERTIES
        LABELS "iso-free;renderer"
        RESOURCE_LOCK kzgs_gpu)

    add_test(NAME kz_ipu_byod
        COMMAND "$<TARGET_FILE:kzipu_test>"
            --iso "${KZ_BYOD_ISO}"
            --out "${KZ_TEST_STATE_DIR}/kzipu"
            --videos 1
            --frames 2
            --es-mb 4)
    set_tests_properties(kz_ipu_byod PROPERTIES
        LABELS "byod;component"
        TIMEOUT 600)
    if(NOT KZ_BYOD_ISO OR NOT EXISTS "${KZ_BYOD_ISO}")
        set_tests_properties(kz_ipu_byod PROPERTIES DISABLED TRUE)
    endif()
endif()
