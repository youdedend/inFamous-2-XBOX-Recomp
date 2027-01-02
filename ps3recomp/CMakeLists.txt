cmake_minimum_required(VERSION 3.20)
# Keep in step with the changelog in README.md. This sat at 0.3.0 until August
# 2026 while the project shipped 0.6.x through 0.8.0, so every build printed
# "ps3recomp runtime v0.3.0" and was believed. v0.9.0 is the first TAGGED one.
project(ps3recomp_runtime
    VERSION 0.11.0
    LANGUAGES C CXX
    DESCRIPTION "ps3recomp - Static recompilation runtime for PS3 games"
)

# ---------------------------------------------------------------------------
# Standards
# ---------------------------------------------------------------------------
set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# ---------------------------------------------------------------------------
# Options
# ---------------------------------------------------------------------------
option(PS3RECOMP_BUILD_TESTS "Build unit tests" OFF)
option(PS3RECOMP_UWP "Build ps3recomp_runtime for Xbox UWP AppContainer" OFF)

# Host ISA the lifted SPU code is compiled for. spu_helpers.h executes every SPU
# instruction on the host; at x86-64-v3 (AVX2 + FMA3 + BMI2: every x86-64 CPU
# since Intel Haswell and AMD Excavator, 2013-15, and every Zen) the
# single-precision float, shuffle and quadword byte-rotate instructions are a
# few SIMD instructions each, ~10x faster than without (results are
# bit-identical either way). A port calls ps3recomp_apply_spu_isa(<its lifted
# SPU sources>) (templates/project/CMakeLists.txt), which adds the flags to those
# sources and tells the runtime what they need; the runtime then checks the CPU
# before running lifted code and exits with a message, instead of an
# illegal-instruction crash, on one that lacks it. A port that never calls it
# gets baseline lifted code and no check.
# x86-64-v4 (opt-in) adds AVX-512F/BW/CD/DQ/VL: the same helpers with 32
# vector registers -- register-cached lifted code holds far more SPU registers
# than 16 can -- and a few AVX-512 instructions (spu_helpers.h, SPU__AVX512).
# Same results bit for bit. On Zen 5, 11-34% less time than v3 in hot lifted
# regions on ordinary float data (standalone region benchmarks); code that
# often takes the helpers' out-of-line fallbacks gains less, or loses a few
# percent (the extra registers are caller-saved on Win64).
# CPUs: AMD Zen 4 and later; Intel Skylake-SP/X and later P-core Xeons and
# HEDT, Ice Lake, Tiger Lake, Rocket Lake -- but NOT Alder Lake and later
# client chips (AVX-512 disabled) or E-core Xeons, so a v4 build only suits
# machines known to have it; it exits with a message on the others.
set(PS3RECOMP_SPU_HOST_ISA "x86-64-v3" CACHE STRING
    "Host ISA for the lifted SPU code: x86-64-v4 (AVX-512), x86-64-v3 (AVX2/FMA3), x86-64-v2 (SSE4.2) or baseline")
set_property(CACHE PS3RECOMP_SPU_HOST_ISA PROPERTY STRINGS x86-64-v4 x86-64-v3 x86-64-v2 baseline)
if(NOT PS3RECOMP_SPU_HOST_ISA MATCHES "^(x86-64-v4|x86-64-v3|x86-64-v2|baseline)$")
    message(FATAL_ERROR "PS3RECOMP_SPU_HOST_ISA=${PS3RECOMP_SPU_HOST_ISA}: expected x86-64-v4, x86-64-v3, x86-64-v2 or baseline")
endif()
# SPU host threads run with MXCSR = round toward zero + DAZ + FTZ, and the
# lifted SPU code's float helpers are compiled for exactly that mode
# (SPU_HELPERS_FP_RZDAZ in spu_helpers.h): the host then does in hardware what
# the helpers otherwise test for on every operand (denormals read as zero,
# truncation), so the single-precision fast paths are about half the
# instructions. Results are the same bits as with the option off (and as the
# default SPU_FPMODE=rz); 20-65% less time in float-heavy lifted SPU code
# (standalone region benchmarks; less with many zero/special lanes).
option(PS3RECOMP_SPU_FP_RZDAZ "Lifted SPU float helpers for MXCSR RZ+DAZ+FTZ, forced on SPU host threads" ON)

# ---------------------------------------------------------------------------
# Collect source files
# ---------------------------------------------------------------------------

# HLE library sources
file(GLOB_RECURSE HLE_SOURCES
    "libs/system/*.c"
    "libs/filesystem/*.c"
    "libs/input/*.c"
    "libs/audio/*.c"
    "libs/video/*.c"
    "libs/network/*.c"
    "libs/spurs/*.c"
    "libs/sync/*.c"
    "libs/codec/*.c"
    "libs/font/*.c"
    "libs/misc/*.c"
    "libs/hardware/*.c"
    "runtime/diag/*.c"      # yz_frontier_trace, used by the live draw engine
)
# Exclude test harnesses (e.g. libs/video/tests/*): they define their own main().
list(FILTER HLE_SOURCES EXCLUDE REGEX "/tests/")

# The Metal backend is Objective-C and Apple-only, so it is added explicitly
# rather than globbed. It needs no platform #ifdef of its own as a result.
if(APPLE)
    enable_language(OBJC)
    list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_metal_backend.m")
endif()
# The HLSL -> MSL translator is C++ (it drives glslang's C++ API) and compiles
# to a stub wherever the shader tools are absent, so it is part of the
# library everywhere. See the "Guest shaders on Metal" section below.
list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_shader_msl.cpp")
# The options overlay's DirectComposition attachment is C++ (dcomp.h has no C
# binding); dcomp.dll is loaded at run time, nothing is linked.
if(WIN32 AND NOT PS3RECOMP_UWP)
    list(APPEND HLE_SOURCES "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/ovl_dcomp.cpp")
endif()
if(PS3RECOMP_UWP)
    list(FILTER HLE_SOURCES EXCLUDE REGEX
        "/libs/video/(ovl|rsx_winmenu)\\.c$|/libs/input/(pad_hid_generic|pad_hid_sony|pad_hid_switch|pad_host_win)\\.c$")
endif()
# cellAtrac decodes with FFmpeg's ATRAC3plus decoder as extracted by PPSSPP
# (LGPL-2.1, kept separate in third_party/at3_standalone -- see its README).
file(GLOB AT3_SOURCES "third_party/at3_standalone/*.cpp")
set_source_files_properties(${AT3_SOURCES} PROPERTIES COMPILE_OPTIONS "-w")  # upstream code
list(APPEND HLE_SOURCES ${AT3_SOURCES})

# Runtime core (syscalls, PPU, SPU, memory)
file(GLOB_RECURSE RUNTIME_SOURCES
    "runtime/*.c"
    "runtime/*.cpp"
)
# Exclude:
#  - test harnesses (runtime/*/tests/*): they have their own main() and #include
#    per-game generated headers (spu_recomp.h) that a plain library build lacks.
#  - the PPU boot scaffold (runtime/ppu/, runtime/host/): these are compiled
#    per-game against the lifter-generated ppu_recomp.h (and the game's RSX/D3D12
#    backend), not as part of the game-agnostic runtime library. See
#    docs/PPU_RECOMP.md.
#  - spu_dispatch_mt.c: the musttail SPU indirect-branch fast path. It uses
#    __attribute__((musttail)), which MSVC cannot parse, and it must be compiled
#    *inside the game build* by clang so the tail call is guaranteed -- a plain
#    call leaks one resolver frame per guest loop iteration. A port adds it to
#    its own target; see templates/project/CMakeLists.txt.
list(FILTER RUNTIME_SOURCES EXCLUDE REGEX "/tests/|/runtime/ppu/|/runtime/host/|/spu_dispatch_mt\.c$")

# ---------------------------------------------------------------------------
# Static library
# ---------------------------------------------------------------------------
add_library(ps3recomp_runtime STATIC
    ${HLE_SOURCES}
    ${RUNTIME_SOURCES}
)

target_include_directories(ps3recomp_runtime PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# HLE modules include their own headers
target_include_directories(ps3recomp_runtime PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/system"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/filesystem"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/input"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/audio"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/network"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/spurs"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/sync"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/codec"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/font"
    "${CMAKE_CURRENT_SOURCE_DIR}/libs/misc"
    "${CMAKE_CURRENT_SOURCE_DIR}/runtime/spu"
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

# Platform-specific link libraries
if(PS3RECOMP_UWP)
    target_compile_definitions(ps3recomp_runtime PUBLIC PS3RECOMP_UWP PPU_VM_INLINE_LIFTED=1)
    target_include_directories(ps3recomp_runtime PRIVATE
        "${CMAKE_SOURCE_DIR}/xbox/uwp_include"
        "${CMAKE_SOURCE_DIR}/xbox"
    )
    target_link_libraries(ps3recomp_runtime PRIVATE
        WindowsApp
        d3d12
        dxgi
        d3dcompiler
        xaudio2
    )
elseif(WIN32)
    target_link_libraries(ps3recomp_runtime PRIVATE
        ws2_32      # Winsock for network modules
        xinput      # XInput for gamepad
        ole32       # COM for WASAPI audio
        bcrypt      # BCryptGenRandom for SSL RNG
    )
else()
    # cellPad and cellAudio select their SDL2 backends unconditionally off
    # Windows (see PAD_BACKEND_SDL2 / AUDIO_BACKEND_SDL2), so SDL2 is required
    # here -- docs/BUILDING.md already lists it as the Linux/macOS dependency.
    find_package(SDL2 QUIET)
    if(SDL2_FOUND)
        if(TARGET SDL2::SDL2)
            target_link_libraries(ps3recomp_runtime PRIVATE SDL2::SDL2)
        else()
            target_include_directories(ps3recomp_runtime PRIVATE ${SDL2_INCLUDE_DIRS})
            target_link_libraries(ps3recomp_runtime PRIVATE ${SDL2_LIBRARIES})
        endif()
        message(STATUS "  SDL2:         found (input + audio backends enabled)")
    else()
        message(FATAL_ERROR
            "SDL2 not found. It provides the cellPad and cellAudio backends on "
            "non-Windows hosts.\n"
            "  macOS:  brew install sdl2\n"
            "  Debian: apt install libsdl2-dev\n"
            "If SDL2 is installed in a non-standard prefix, pass "
            "-DCMAKE_PREFIX_PATH=<prefix>.")
    endif()

    find_package(Threads REQUIRED)
    target_link_libraries(ps3recomp_runtime PRIVATE Threads::Threads)
endif()

if(APPLE)
    target_link_libraries(ps3recomp_runtime PUBLIC
        "-framework Metal"
        "-framework QuartzCore"
        "-framework Foundation"
        "-framework AppKit"
    )
    set_source_files_properties(
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video/rsx_metal_backend.m"
        PROPERTIES COMPILE_OPTIONS "-fobjc-arc")
    message(STATUS "  Metal:        RSX backend enabled (rsx_metal_backend.m)")
endif()

# ---------------------------------------------------------------------------
# Guest shaders on Metal: HLSL -> SPIR-V -> MSL
# ---------------------------------------------------------------------------
# The RSX decompilers emit HLSL for the D3D12 backend. Metal cannot compile
# that, so libs/video/rsx_shader_msl.cpp lowers it with glslang (HLSL ->
# SPIR-V) and spirv-cross (SPIR-V -> MSL). Both are optional: without them the
# module compiles to a stub, rsx_hlsl_to_msl_available() says so, and the
# Metal backend stays on its fixed-function path. The translation has no GPU
# in it, so it is built and tested on Linux as well -- that is where the
# decompilers' HLSL meets glslang's front end on every push.
#
#   macOS:  brew install glslang spirv-cross
#   Debian: apt install glslang-dev glslang-tools spirv-tools \
#                       libspirv-cross-c-shared-dev
#           (glslang-tools only because the packaged CMake config declares
#           the standalone binary as an imported target and fails to load
#           without it)
set(PS3RECOMP_MSL_TRANSLATION OFF)
if(UNIX)
    find_package(glslang CONFIG QUIET)

    # spirv-cross's C API. Debian ships it as a shared library and Homebrew as
    # a static one, under different pkg-config names -- and pkg-config itself
    # is not a given on a Mac, so fall back to a plain header + library search.
    set(SPVC_OK OFF)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(SPVC QUIET spirv-cross-c-shared)
        if(NOT SPVC_FOUND)
            pkg_check_modules(SPVC QUIET spirv-cross-c)
        endif()
        if(SPVC_FOUND)
            set(SPVC_INC     ${SPVC_INCLUDE_DIRS})
            set(SPVC_LIBS    ${SPVC_LINK_LIBRARIES})
            set(SPVC_LIBDIRS ${SPVC_LIBRARY_DIRS})
            set(SPVC_OK ON)
        endif()
    endif()
    if(NOT SPVC_OK)
        find_path(SPVC_INC_DIR spirv_cross_c.h PATH_SUFFIXES spirv_cross)
        find_library(SPVC_LIB NAMES spirv-cross-c-shared spirv-cross-c)
        if(SPVC_INC_DIR AND SPVC_LIB)
            set(SPVC_INC  ${SPVC_INC_DIR})
            set(SPVC_LIBS ${SPVC_LIB})
            get_filename_component(SPVC_LIBDIRS "${SPVC_LIB}" DIRECTORY)
            set(SPVC_OK ON)
        endif()
    endif()

    if(glslang_FOUND AND SPVC_OK
       AND TARGET glslang::glslang AND TARGET glslang::SPIRV)
        add_library(ps3recomp_msl_translation INTERFACE)
        target_compile_definitions(ps3recomp_msl_translation INTERFACE
            PS3RECOMP_HAVE_MSL_TRANSLATION=1)
        target_include_directories(ps3recomp_msl_translation INTERFACE ${SPVC_INC})
        target_link_libraries(ps3recomp_msl_translation INTERFACE
            glslang::glslang glslang::SPIRV ${SPVC_LIBS})
        if(TARGET glslang::glslang-default-resource-limits)
            target_link_libraries(ps3recomp_msl_translation INTERFACE
                glslang::glslang-default-resource-limits)
        endif()
        # A static spirv-cross C API (Homebrew's) needs the backends it was
        # built from, and neither pkg-config nor the library name says so:
        # pick up the static siblings next to it. The shared one carries
        # its own.
        if(SPVC_LIBS MATCHES "\\.a$")
            foreach(part msl glsl hlsl cpp reflect util core)
                find_library(SPVC_PART_${part} NAMES spirv-cross-${part}
                    HINTS ${SPVC_LIBDIRS} NO_DEFAULT_PATH)
                if(SPVC_PART_${part})
                    target_link_libraries(ps3recomp_msl_translation INTERFACE
                        ${SPVC_PART_${part}})
                endif()
            endforeach()
        endif()
        target_link_libraries(ps3recomp_runtime PRIVATE ps3recomp_msl_translation)
        set(PS3RECOMP_MSL_TRANSLATION ON)
        message(STATUS "  Shaders:      guest programs translated to MSL (glslang ${glslang_VERSION}, ${SPVC_LIBS})")
    else()
        message(STATUS "  Shaders:      glslang/spirv-cross not found; Metal backend stays fixed-function")
    endif()
endif()

# ---------------------------------------------------------------------------
# Compiler flags
# ---------------------------------------------------------------------------
if(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    target_compile_options(ps3recomp_runtime PRIVATE
        -Wall -Wextra -Wno-unused-parameter
        -fno-strict-aliasing
        # No spontaneous fused multiply-add. MSVC never contracts, and x86-64
        # without -mfma has nothing to contract into, so every validated
        # result came from separate multiplies and adds; arm64 has FMA in
        # the base ISA and Clang fuses by default there. A PPC fmadd is
        # spelt as one where the lifter means one.
        -ffp-contract=off
        # Explicit, because the per-config defaults cannot be trusted: this
        # tree's caches carry CMAKE_C_FLAGS_RELEASE="" and CMAKE_CXX_FLAGS_RELEASE="",
        # and clang-cl with no /O flag compiles at /Od -- a "Release" runtime
        # was unoptimised without a word. Duplicating a default -O2 is harmless.
        $<$<CONFIG:Release,RelWithDebInfo>:-O2>
        # SSE4.1 (any x86-64 since ~2008): pshufb/blendv for spu_shufb, the
        # hottest SPU op in lifted audio code.
        -msse4.1
    )
    if(PS3RECOMP_UWP AND MSVC)
        # clang-cl on Xbox Series S (Zen 2): use /arch:AVX2 and /clang:-O3
        # -mtune=znver2 -fno-math-errno -ffp-contract=off (no -ffast-math).
        target_compile_options(ps3recomp_runtime PRIVATE
            /arch:AVX2
            /clang:-O3
            /clang:-mtune=znver2
            /clang:-fno-math-errno
            /clang:-ffp-contract=off
        )
    endif()
elseif(MSVC)
    # Real cl.exe -- clang-cl reports its id as Clang and is handled above.
    #
    # This does not currently build. The runtime and the lifted output use GCC/
    # Clang builtins that cl has no equivalent for, and the failure lands as a
    # wall of errors in whichever file the build happens to reach first rather
    # than as anything that names the cause. Say it here instead.
    message(WARNING
        "Building with cl.exe (MSVC). This is not currently supported.\n"
        "  The runtime uses __atomic_* builtins, __int128 and __builtin_bswap*, "
        "and the lifted output uses __int128 for the PPC 64x64 multiplies. "
        "cl has none of them.\n"
        "  Use clang-cl instead -- it consumes the MSVC headers and libraries, "
        "so nothing else about a Visual Studio build changes:\n"
        "    cmake -S . -B build -G Ninja "
        "-DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl\n"
        "  See docs/BUILDING.md. Porting the intrinsics to cl is a welcome "
        "contribution; nothing else stands in the way.")
    target_compile_options(ps3recomp_runtime PRIVATE
        /W3 /wd4100 /wd4244 /wd4267 /wd4996
        /Zc:__cplusplus
        /experimental:c11atomics   # Enable C11 <stdatomic.h> support
    )
    target_compile_definitions(ps3recomp_runtime PRIVATE
        _CRT_SECURE_NO_WARNINGS
    )
endif()

if(NOT MSVC AND NOT WIN32)
    # dladdr/Dl_info (runtime/platform/win32_backtrace.h) are GNU extensions
    # that glibc hides unless _GNU_SOURCE is set. g++ defines it implicitly,
    # so the C++ boot scaffold never noticed; a C file including the same
    # shim does not get it for free.
    target_compile_definitions(ps3recomp_runtime PRIVATE _GNU_SOURCE)
endif()

# Flags for the lifted SPU sources (PS3RECOMP_SPU_HOST_ISA above). Also: no
# floating-point contraction there -- with FMA enabled clang fuses `a*b + c` by
# default, and clang-cl silently ignores -ffp-contract=off; it has to be spelt
# /clang:-ffp-contract=off. (spu_helpers.h turns contraction off for its own
# code as well.)
set(PS3RECOMP_SPU_LIFTED_FLAGS "")
set(_ps3recomp_spu_isa_level 0)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|x64)$" AND CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    if(PS3RECOMP_SPU_HOST_ISA STREQUAL "x86-64-v4")
        # 256-bit vectors for the compiler's own code (copies, loops): clang-cl's
        # /arch:AVX512 otherwise widens them to zmm, which costs clock speed on
        # Intel's AVX-512 parts and gains nothing here (-march=x86-64-v4 prefers
        # 256 already; said explicitly for both). The helpers' own zmm use is
        # explicit (spu_helpers.h: frest/frsqest).
        set(_ps3recomp_spu_isa_level 4)
        if(MSVC)                                  # clang-cl
            list(APPEND PS3RECOMP_SPU_LIFTED_FLAGS /arch:AVX512 /clang:-mprefer-vector-width=256)
        else()
            list(APPEND PS3RECOMP_SPU_LIFTED_FLAGS -march=x86-64-v4 -mprefer-vector-width=256)
        endif()
    elseif(PS3RECOMP_SPU_HOST_ISA STREQUAL "x86-64-v3")
        set(_ps3recomp_spu_isa_level 3)
        if(MSVC)                                  # clang-cl
            list(APPEND PS3RECOMP_SPU_LIFTED_FLAGS /arch:AVX2)
        else()
            list(APPEND PS3RECOMP_SPU_LIFTED_FLAGS -march=x86-64-v3)
        endif()
    elseif(PS3RECOMP_SPU_HOST_ISA STREQUAL "x86-64-v2")
        set(_ps3recomp_spu_isa_level 2)
        list(APPEND PS3RECOMP_SPU_LIFTED_FLAGS -msse4.2 -mpopcnt)
    endif()
endif()
if(MSVC AND CMAKE_C_COMPILER_ID MATCHES "Clang")
    list(APPEND PS3RECOMP_SPU_LIFTED_FLAGS /clang:-ffp-contract=off)
elseif(CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    list(APPEND PS3RECOMP_SPU_LIFTED_FLAGS -ffp-contract=off)
endif()
# Generated code: no /GS stack cookies (a check on every call of a lifted
# function with an addressed local aggregate -- e.g. a u128 passed by value
# to spu_wrch) and no /Zc:tlsGuards on-demand TLS-initialization test on
# every g_spu_trampoline_fn access (C has no dynamic TLS initializers).
if(MSVC)
    list(APPEND PS3RECOMP_SPU_LIFTED_FLAGS /GS- /Zc:tlsGuards-)
endif()
set(_ps3recomp_spu_fp_rzdaz 0)
# Clang/GCC only: spu_helpers.h keeps the compiler from folding the RZDAZ fast
# paths' operands and results with IEEE-denormal assumptions through empty asm
# statements, which MSVC (cl) does not have.
if(PS3RECOMP_SPU_FP_RZDAZ AND CMAKE_SYSTEM_PROCESSOR MATCHES "^(AMD64|amd64|x86_64|x64)$"
   AND CMAKE_C_COMPILER_ID MATCHES "Clang|GNU")
    set(_ps3recomp_spu_fp_rzdaz 1)
    list(APPEND PS3RECOMP_SPU_LIFTED_FLAGS -DSPU_HELPERS_FP_RZDAZ)
endif()
# ps3recomp_apply_spu_isa(<sources>): compile those lifted SPU sources with
# PS3RECOMP_SPU_LIFTED_FLAGS AND tell the runtime what they need -- the CPU
# check's ISA level and the RZ+DAZ+FTZ host mode -- on spu_drain.c alone (a
# target-wide definition would rebuild the whole runtime whenever the option
# changes). The two travel together: lifted code built for the RZDAZ mode run
# without it, or a CPU check for AVX2/AVX-512 code that was never compiled (or
# none for code that was), are both wrong, and a port that adds the flags by
# hand gets neither.
set(PS3RECOMP_SPU_ISA_LEVEL "${_ps3recomp_spu_isa_level}" CACHE INTERNAL "")
set(PS3RECOMP_SPU_FP_RZDAZ_ON "${_ps3recomp_spu_fp_rzdaz}" CACHE INTERNAL "")
set(PS3RECOMP_SPU_DRAIN_C "${CMAKE_CURRENT_SOURCE_DIR}/runtime/spu/spu_drain.c" CACHE INTERNAL "")
function(ps3recomp_apply_spu_isa)
    if(ARGN)
        set_property(SOURCE ${ARGN} APPEND PROPERTY COMPILE_OPTIONS ${PS3RECOMP_SPU_LIFTED_FLAGS})
    endif()
    get_property(_done GLOBAL PROPERTY PS3RECOMP_SPU_ISA_DEFS_SET)
    if(NOT _done)
        set_property(GLOBAL PROPERTY PS3RECOMP_SPU_ISA_DEFS_SET 1)
        set_property(SOURCE "${PS3RECOMP_SPU_DRAIN_C}" TARGET_DIRECTORY ps3recomp_runtime APPEND PROPERTY
            COMPILE_DEFINITIONS PS3RECOMP_SPU_HOST_ISA_LEVEL=${PS3RECOMP_SPU_ISA_LEVEL}
                                PS3RECOMP_SPU_FP_RZDAZ=${PS3RECOMP_SPU_FP_RZDAZ_ON})
    endif()
endfunction()
get_directory_property(_ps3recomp_parent PARENT_DIRECTORY)
if(_ps3recomp_parent)
    set(PS3RECOMP_SPU_LIFTED_FLAGS "${PS3RECOMP_SPU_LIFTED_FLAGS}" PARENT_SCOPE)
endif()
message(STATUS "Lifted SPU ISA:  ${PS3RECOMP_SPU_HOST_ISA} (${PS3RECOMP_SPU_LIFTED_FLAGS})")

# ---------------------------------------------------------------------------
# Tests
# ---------------------------------------------------------------------------
if(PS3RECOMP_BUILD_TESTS)
    include(CTest)
    # sync_stress is written directly against the Win32 threading API
    # (WaitForMultipleObjects, joinable HANDLEs, Interlocked*, CRITICAL_SECTION).
    # Off Windows all of that comes from runtime/platform/win32_compat.h, so
    # the suite runs everywhere -- and is the arm64 memory-model regression
    # net for the lv2 sync primitives.
    add_subdirectory(tests/sync_stress)
    # cellFiber switches contexts with Windows fibers on Windows and ucontext
    # everywhere else. Apple deprecated the ucontext routines and gates both
    # them and the shape of ucontext_t on _XOPEN_SOURCE, so whether that path
    # works on arm64 is a question to answer rather than assume.
    add_subdirectory(tests/fiber_switch)
endif()

# ---------------------------------------------------------------------------
# POSIX host harness
# ---------------------------------------------------------------------------
# Drives the cellGcm -> RSX -> backend bridge with no lifted game, so a backend
# can be brought up and regression-tested without a game binary or a recompiler
# run. Builds on any POSIX host: it picks Metal on Apple and the null backend's
# headless software path everywhere else, so Linux -- which has no real backend
# yet -- can still run the whole guest command stream end to end in CI.
if(UNIX)
    add_executable(ps3recomp_host
        runtime/host/host_posix.c
        runtime/host/host_stubs.c
    )
    target_link_libraries(ps3recomp_host PRIVATE ps3recomp_runtime)
    if(NOT WIN32)
        # glibc keeps the math functions in a separate library; MSVC does not.
        target_link_libraries(ps3recomp_host PRIVATE m)
    endif()
    target_include_directories(ps3recomp_host PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    )
    # The runtime carries C++ (and, with translation on, spirv-cross), so the
    # C++ driver must do the final link or the standard library goes missing.
    set_target_properties(ps3recomp_host PROPERTIES LINKER_LANGUAGE CXX)

    # Guest shader translation, decompilers -> HLSL -> MSL, with no GPU: the
    # regression net for the Metal backend's shader path on every platform.
    if(PS3RECOMP_MSL_TRANSLATION)
        add_executable(test_shader_msl
            libs/video/tests/test_shader_msl.c
            libs/video/rsx_shader_msl.cpp
            libs/video/rsx_vp_decompiler.c
            libs/video/rsx_fp_decompiler.c
        )
        target_include_directories(test_shader_msl PRIVATE
            "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
        )
        target_link_libraries(test_shader_msl PRIVATE ps3recomp_msl_translation)
    endif()
endif()

# ---------------------------------------------------------------------------
# PPU boot smoke title
# ---------------------------------------------------------------------------
# The one target that LINKS AND RUNS the PPU boot scaffold. runtime/ppu/ is the
# game-agnostic boot path every port is built on, and nothing here has ever
# built it: it #includes the lifter's per-game ppu_recomp.h, so
# tools/check_ppu_scaffold.py compiles it against a stub header and stops
# there. Compiling is not running, and on POSIX the loader, the NID bridge, the
# lv2 syscalls, guest threads, the frame clock and the RSX backend had never
# once run together.
#
# runtime/ppu/tests/smoke/ supplies what was missing: a hand-written program in
# the lifter's ABI, and tools/make_smoke_elf.py writes both the PPU ELF it is
# loaded from and the ppu_recomp.h it compiles against -- the header from
# ppu_lifter.py's own HEADER_PREAMBLE, so the synthetic title cannot drift away
# from the ABI a real one gets.
#
# The HLE NID table is generated exactly as a port generates it, so the smoke
# title's firmware imports resolve through the same bridge a game's do.
if(UNIX)
    find_package(Python3 COMPONENTS Interpreter QUIET)
    if(NOT Python3_Interpreter_FOUND)
        message(STATUS "  Boot smoke:   no python3; ps3recomp_boot_smoke not built")
    else()
        set(SMOKE_GEN "${CMAKE_CURRENT_BINARY_DIR}/smoke")

        add_custom_command(
            OUTPUT "${SMOKE_GEN}/smoke.elf" "${SMOKE_GEN}/ppu_recomp.h"
            COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_smoke_elf.py"
                    --out    "${SMOKE_GEN}/smoke.elf"
                    --header "${SMOKE_GEN}/ppu_recomp.h"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_smoke_elf.py"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/ppu_lifter.py"
            COMMENT "Generating the smoke title's image and ppu_recomp.h")

        add_custom_command(
            OUTPUT "${SMOKE_GEN}/ppu_hle_nids.cpp"
            COMMAND "${Python3_EXECUTABLE}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_hle_nids.py"
                    --out "${SMOKE_GEN}/ppu_hle_nids.cpp" --all
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_hle_nids.py"
                    "${CMAKE_CURRENT_SOURCE_DIR}/tools/nid_database.py"
            COMMENT "Generating the HLE NID -> handler table")

        add_executable(ps3recomp_boot_smoke
            runtime/ppu/tests/boot_main.cpp
            runtime/ppu/tests/smoke/smoke_recomp.c
            runtime/ppu/ppu_loader.cpp
            runtime/ppu/ppu_hle.cpp
            runtime/ppu/ppu_fs.cpp
            runtime/ppu/ppu_sysprx.cpp
            "${SMOKE_GEN}/ppu_hle_nids.cpp"
            "${SMOKE_GEN}/ppu_recomp.h"
        )
        target_include_directories(ps3recomp_boot_smoke PRIVATE
            "${SMOKE_GEN}"                                  # the generated ppu_recomp.h
            "${CMAKE_CURRENT_SOURCE_DIR}/include"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/ppu"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/spu"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/memory"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/syscalls"
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/platform"
            "${CMAKE_CURRENT_SOURCE_DIR}/libs/video"
        )
        target_link_libraries(ps3recomp_boot_smoke PRIVATE ps3recomp_runtime)
        set_target_properties(ps3recomp_boot_smoke PROPERTIES LINKER_LANGUAGE CXX)

        # Where the runnable image lands, so CI and a developer both say
        #   ./build/ps3recomp_boot_smoke build/smoke/smoke.elf
        message(STATUS "  Boot smoke:   ps3recomp_boot_smoke + smoke/smoke.elf")

        # The same lift again, arranged the way a port's own tree arranges one:
        # the generated ppu_recomp.h and the lifted source in one directory,
        # which is what templates/project wants for -DRECOMP_DIR. The header is
        # generated into the build tree and the source lives in the repository,
        # so a directory holding both has to be made rather than pointed at.
        #
        # This is what lets CI build the project template against a real lift
        # and run it -- the check that a port started from templates/project
        # still boots, on a platform where it can be run.
        set(SMOKE_LIFT "${SMOKE_GEN}/lift")
        set(SMOKE_LIFT_SRC
            "${CMAKE_CURRENT_SOURCE_DIR}/runtime/ppu/tests/smoke/smoke_recomp.c")
        add_custom_command(
            OUTPUT "${SMOKE_LIFT}/ppu_recomp.h" "${SMOKE_LIFT}/smoke_recomp.c"
            COMMAND "${CMAKE_COMMAND}" -E make_directory "${SMOKE_LIFT}"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${SMOKE_GEN}/ppu_recomp.h" "${SMOKE_LIFT}/ppu_recomp.h"
            COMMAND "${CMAKE_COMMAND}" -E copy_if_different
                    "${SMOKE_LIFT_SRC}" "${SMOKE_LIFT}/smoke_recomp.c"
            DEPENDS "${SMOKE_GEN}/ppu_recomp.h" "${SMOKE_LIFT_SRC}"
            COMMENT "Staging the smoke title's lift as a RECOMP_DIR")
        add_custom_target(ps3recomp_smoke_lift ALL
            DEPENDS "${SMOKE_LIFT}/ppu_recomp.h" "${SMOKE_LIFT}/smoke_recomp.c")
        message(STATUS "  Smoke lift:   smoke/lift (a RECOMP_DIR for templates/project)")
    endif()
endif()

# ---------------------------------------------------------------------------
# Install
# ---------------------------------------------------------------------------
install(TARGETS ps3recomp_runtime
    ARCHIVE DESTINATION lib
    LIBRARY DESTINATION lib
)

install(DIRECTORY include/ps3emu
    DESTINATION include
    FILES_MATCHING PATTERN "*.h"
)

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------
message(STATUS "")
message(STATUS "ps3recomp runtime v${PROJECT_VERSION}")
message(STATUS "  C compiler:   ${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")
message(STATUS "  C++ compiler: ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")
message(STATUS "  Build type:   ${CMAKE_BUILD_TYPE}")
message(STATUS "")
