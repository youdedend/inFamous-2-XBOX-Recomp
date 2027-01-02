cmake_minimum_required(VERSION 3.20)

# This file can be consumed by the root IF2_UWP_DRYRUN option or configured
# directly.  The public executable remains the guest-free shell and an empty
# ABI table.  The explicitly selected UWP adapter archive is built separately
# for compile coverage; it is not linked into that executable.  The separate
# video/source archive likewise does not add a full runtime or generated lift.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(if2_uwp_dryrun VERSION 0.1.0 LANGUAGES C CXX)
endif()
if(NOT WIN32)
    message(FATAL_ERROR "The IF2 UWP shell requires Windows and the Windows SDK")
endif()

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

set(IF2_VC_STORE_LIBDIR "" CACHE PATH
    "MSVC lib/x64/store directory (VCRUNTIME140_APP.dll import libraries)")
if(NOT IF2_VC_STORE_LIBDIR AND DEFINED VCToolsInstallDir)
    set(_if2_store "${VCToolsInstallDir}lib/x64/store")
    if(EXISTS "${_if2_store}")
        set(IF2_VC_STORE_LIBDIR "${_if2_store}")
    endif()
endif()
if(NOT IF2_VC_STORE_LIBDIR OR NOT EXISTS "${IF2_VC_STORE_LIBDIR}")
    message(FATAL_ERROR
        "Set IF2_VC_STORE_LIBDIR to the MSVC lib/x64/store directory. "
        "A desktop CRT import library is not valid for this AppContainer package.")
endif()

# Locate the C++/WinRT generator.  CI may instead unpack the pinned
# Microsoft.Windows.CppWinRT NuGet package and pass CPPWINRT_ROOT.
set(CPPWINRT_ROOT "" CACHE PATH "Unpacked Microsoft.Windows.CppWinRT package")
set(_if2_cppwinrt "")
if(CPPWINRT_ROOT)
    set(_if2_cppwinrt "${CPPWINRT_ROOT}/build/native/cppwinrt.exe")
else()
    find_program(_if2_cppwinrt NAMES cppwinrt.exe
        HINTS
        "C:/Program Files (x86)/Windows Kits/10/bin"
        "$ENV{WindowsSdkDir}bin"
        "$ENV{ProgramFiles(x86)}/Windows Kits/10/bin")
endif()
if(NOT _if2_cppwinrt OR NOT EXISTS "${_if2_cppwinrt}")
    message(FATAL_ERROR
        "cppwinrt.exe was not found. Pass CPPWINRT_ROOT (the unpacked NuGet "
        "package) or install a Windows SDK containing cppwinrt.exe.")
endif()

# Resolve the union Windows.winmd from the installed SDK. CI passes the
# already-validated root/version explicitly; standalone builds can use the
# environment or CMAKE_SYSTEM_VERSION instead.
set(IF2_WINDOWS_SDK_ROOT "" CACHE PATH "Windows SDK root containing UnionMetadata")
set(IF2_WINDOWS_SDK_VERSION "" CACHE STRING "Windows SDK version containing UnionMetadata")
if(IF2_WINDOWS_SDK_ROOT)
    set(_if2_sdk_root "${IF2_WINDOWS_SDK_ROOT}")
else()
    set(_if2_sdk_root "$ENV{WindowsSdkDir}")
    if(NOT _if2_sdk_root OR NOT EXISTS "${_if2_sdk_root}/UnionMetadata")
        set(_if2_sdk_root "C:/Program Files (x86)/Windows Kits/10")
    endif()
endif()
file(TO_CMAKE_PATH "${_if2_sdk_root}" _if2_sdk_root)
set(_if2_sdk_version "${IF2_WINDOWS_SDK_VERSION}")
if(NOT _if2_sdk_version AND CMAKE_SYSTEM_VERSION MATCHES "^10[.]" AND
   EXISTS "${_if2_sdk_root}/UnionMetadata/${CMAKE_SYSTEM_VERSION}/Windows.winmd")
    set(_if2_sdk_version "${CMAKE_SYSTEM_VERSION}")
endif()
if(NOT _if2_sdk_version)
    file(GLOB _if2_sdk_versions LIST_DIRECTORIES true RELATIVE "${_if2_sdk_root}/UnionMetadata" "10.*")
    list(SORT _if2_sdk_versions COMPARE NATURAL ORDER DESCENDING)
    foreach(_if2_version IN LISTS _if2_sdk_versions)
        if(EXISTS "${_if2_sdk_root}/UnionMetadata/${_if2_version}/Windows.winmd")
            set(_if2_sdk_version "${_if2_version}")
            break()
        endif()
    endforeach()
endif()
if(NOT _if2_sdk_version OR
   NOT EXISTS "${_if2_sdk_root}/UnionMetadata/${_if2_sdk_version}/Windows.winmd")
    message(FATAL_ERROR
        "No Windows SDK UnionMetadata/<version>/Windows.winmd found; "
        "root=${_if2_sdk_root}, version=${_if2_sdk_version}, "
        "CMAKE_SYSTEM_VERSION=${CMAKE_SYSTEM_VERSION}")
endif()
set(_if2_winmd "${_if2_sdk_root}/UnionMetadata/${_if2_sdk_version}/Windows.winmd")
set(_if2_cppwinrt_out "${CMAKE_CURRENT_BINARY_DIR}/cppwinrt_headers")
set(_if2_cppwinrt_tmp "${CMAKE_CURRENT_BINARY_DIR}/cppwinrt_tmp")
file(MAKE_DIRECTORY "${_if2_cppwinrt_out}")
file(MAKE_DIRECTORY "${_if2_cppwinrt_tmp}")
set(_if2_cppwinrt_refs "")
if(EXISTS "${_if2_sdk_root}/References/${_if2_sdk_version}")
    list(APPEND _if2_cppwinrt_refs -ref "${_if2_sdk_root}/References/${_if2_sdk_version}")
endif()
add_custom_command(
    OUTPUT "${_if2_cppwinrt_out}/winrt/Windows.ApplicationModel.Core.h"
    COMMAND "${CMAKE_COMMAND}" -E env "TMP=${_if2_cppwinrt_tmp}" "TEMP=${_if2_cppwinrt_tmp}"
            "${_if2_cppwinrt}" -base -out "${_if2_cppwinrt_out}"
            -ref "${_if2_winmd}" ${_if2_cppwinrt_refs}
    DEPENDS "${_if2_winmd}" "${_if2_cppwinrt}"
    COMMENT "Generating C++/WinRT projections for the IF2 shell"
    VERBATIM)
add_custom_target(if2_cppwinrt_headers
    DEPENDS "${_if2_cppwinrt_out}/winrt/Windows.ApplicationModel.Core.h")

# The explicitly selected UWP adapter translation units.  This static archive
# is a compile-only AppContainer target: it is not linked into the dry-run
# executable, so no full runtime or lift is introduced into the public target.
set(_if2_ps3recomp "${CMAKE_CURRENT_SOURCE_DIR}/../ps3recomp")
if(PS3RECOMP_UWP)
    add_subdirectory("${_if2_ps3recomp}" "${CMAKE_CURRENT_BINARY_DIR}/ps3recomp")
endif()
add_library(if2_uwp_adapters STATIC
    "${_if2_ps3recomp}/libs/audio/cellAudio.c"
    "${_if2_ps3recomp}/libs/input/cellPad.c"
    "${_if2_ps3recomp}/libs/filesystem/cellFs.c"
    "${_if2_ps3recomp}/libs/system/cellGame.c"
    "${_if2_ps3recomp}/libs/system/cellSaveData.c"
    "${_if2_ps3recomp}/libs/system/options.c"
    "${_if2_ps3recomp}/runtime/ppu/ppu_fs.cpp"
    "${_if2_ps3recomp}/runtime/syscalls/sys_fs.c"
    "${_if2_ps3recomp}/runtime/savestate/ss_ui.c")
target_include_directories(if2_uwp_adapters PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/uwp_include"
    "${_if2_ps3recomp}/include"
    "${_if2_ps3recomp}/libs/audio"
    "${_if2_ps3recomp}/libs/input"
    "${_if2_ps3recomp}/libs/filesystem"
    "${_if2_ps3recomp}/libs/system"
    "${_if2_ps3recomp}/runtime/ppu"
    "${_if2_ps3recomp}/runtime/syscalls"
    "${_if2_ps3recomp}/runtime/savestate"
    "${_if2_ps3recomp}/runtime/memory"
    "${_if2_ps3recomp}/runtime/platform"
    "${_if2_ps3recomp}/runtime/spu")
target_compile_definitions(if2_uwp_adapters PRIVATE
    PS3RECOMP_UWP UNICODE _UNICODE
    _CRT_SECURE_NO_WARNINGS _CRT_SECURE_NO_DEPRECATE)
target_compile_options(if2_uwp_adapters PRIVATE
    /W4 /EHsc /permissive- /arch:AVX2 /clang:-O3 /clang:-mtune=znver2 /clang:-fno-math-errno /clang:-ffp-contract=off /GS- /Zc:tlsGuards-)
target_link_libraries(if2_uwp_adapters PRIVATE WindowsApp xaudio2.lib)

# Compile the requested UWP video and game-source translation units separately
# from the guest-free dry-run executable.  This archive is intentionally not
# linked into InFamous2Recomp: a real EBOOT/PRX lift and the full Xbox link are
# Round 3 work, not something the public dry-run package may claim to contain.
set(_if2_recomp_generated "${CMAKE_CURRENT_SOURCE_DIR}/../generated/ppu")
set(_if2_uwp_sources
    "${_if2_ps3recomp}/libs/video/rsx_d3d12_backend.c"
    "${_if2_ps3recomp}/libs/video/ovl_menu.c"
    "${_if2_ps3recomp}/libs/video/rsx_vp_decompiler.c"
    "${_if2_ps3recomp}/libs/video/rsx_fp_decompiler.c"
    "${_if2_ps3recomp}/libs/video/rsx_commands.c"
    "${_if2_ps3recomp}/libs/video/rsx_dispatch.c"
    "${_if2_ps3recomp}/libs/video/rsx_draw_engine.c"
    "${_if2_ps3recomp}/libs/video/rsx_live_draw.c"
    "${_if2_ps3recomp}/libs/video/rsx_live_draw_config.c"
    "${_if2_ps3recomp}/libs/video/rsx_texture_layout.c"
    "${_if2_ps3recomp}/libs/video/rsx_vertex_fetch.c"
    "${_if2_ps3recomp}/libs/video/rsx_vertex_compact.c"
    "${_if2_ps3recomp}/libs/video/cellGcmSys.c"
    "${_if2_ps3recomp}/libs/video/cellVideoOut.c"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/if2_checkpoint.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/if2_menu.cpp"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src/main.cpp")
add_library(if2_uwp_video_and_src STATIC ${_if2_uwp_sources})
target_include_directories(if2_uwp_video_and_src PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/uwp_include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../src"
    "${_if2_ps3recomp}/include"
    "${_if2_ps3recomp}/libs/video"
    "${_if2_ps3recomp}/libs/audio"
    "${_if2_ps3recomp}/libs/input"
    "${_if2_ps3recomp}/libs/filesystem"
    "${_if2_ps3recomp}/libs/system"
    "${_if2_ps3recomp}/runtime/ppu"
    "${_if2_ps3recomp}/runtime/syscalls"
    "${_if2_ps3recomp}/runtime/savestate"
    "${_if2_ps3recomp}/runtime/memory"
    "${_if2_ps3recomp}/runtime/platform"
    "${_if2_ps3recomp}/runtime/spu"
    "${_if2_ps3recomp}/runtime/prx")
# A real lift supplies its own ppu_recomp.h.  Public dry-run CI has no lift,
# so put the checked-in ABI stub on the include path instead.
if(EXISTS "${_if2_recomp_generated}/ppu_recomp.h")
    target_include_directories(if2_uwp_video_and_src BEFORE PRIVATE "${_if2_recomp_generated}")
endif()
target_compile_definitions(if2_uwp_video_and_src PRIVATE
    PS3RECOMP_UWP UNICODE _UNICODE
    _CRT_SECURE_NO_WARNINGS _CRT_SECURE_NO_DEPRECATE)
target_compile_options(if2_uwp_video_and_src PRIVATE
    /W4 /EHsc /permissive- /arch:AVX2 /clang:-O3 /clang:-mtune=znver2 /clang:-fno-math-errno /clang:-ffp-contract=off /GS- /Zc:tlsGuards-)
target_link_libraries(if2_uwp_video_and_src PRIVATE WindowsApp)

# Public dry-run source set.  ppu_recomp_stub.c supplies only an empty function
# table; it does not provide a PS3 executor or any title-specific hook.
if(NOT IF2_UWP_FULL_LIFT)
add_executable(InFamous2Recomp WIN32
    XboxShell.cpp
    if2_graphics.cpp
    if2_gamepad_bridge.cpp
    pad_uwp.c
    if2_dryrun_audio_stub.c
    dryrun_guest.cpp
    ui/ui_d3d12.cpp
    uwp_fs.c
    boot_log.c
    ppu_recomp_stub.c)
add_dependencies(InFamous2Recomp if2_cppwinrt_headers)
target_include_directories(InFamous2Recomp PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${CMAKE_CURRENT_SOURCE_DIR}/uwp_include"
    "${CMAKE_CURRENT_SOURCE_DIR}/../ps3recomp/include"
    "${_if2_cppwinrt_out}"
    "${_if2_sdk_root}/Include/${_if2_sdk_version}/cppwinrt"
    "${_if2_sdk_root}/Include/${_if2_sdk_version}/winrt")
target_compile_definitions(InFamous2Recomp PRIVATE
    PS3RECOMP_UWP UNICODE _UNICODE IF2_UWP_DRYRUN=1
    _CRT_SECURE_NO_WARNINGS _CRT_SECURE_NO_DEPRECATE)
target_compile_options(InFamous2Recomp PRIVATE
    /W4 /EHsc /permissive- /arch:AVX2 /clang:-ffp-contract=off)
target_link_directories(InFamous2Recomp BEFORE PRIVATE "${IF2_VC_STORE_LIBDIR}")
target_link_libraries(InFamous2Recomp PRIVATE
    WindowsApp OneCore d3d12 dxgi d3d11 d2d1 dwrite windowscodecs)
target_link_options(InFamous2Recomp PRIVATE "/NODEFAULTLIB:kernel32.lib")
set_target_properties(InFamous2Recomp PROPERTIES
    OUTPUT_NAME "InFamous2Recomp"
    WIN32_EXECUTABLE TRUE)

# Real full-runtime UWP link & PE audit gate (NOT packaged into dry-run MSIX).
if(PS3RECOMP_UWP)
    add_executable(if2_uwp_runtime_link_check WIN32
        XboxShell.cpp
        if2_graphics.cpp
        if2_gamepad_bridge.cpp
        pad_uwp.c
        ui/ui_d3d12.cpp
        uwp_fs.c
        boot_log.c
        full_lift_guest.cpp
        uwp_runtime_stubs.c
        ppu_recomp_stub.c
        link_check_main_stub.c)
    add_dependencies(if2_uwp_runtime_link_check if2_cppwinrt_headers)
    target_include_directories(if2_uwp_runtime_link_check PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/uwp_include"
        "${_if2_ps3recomp}/include"
        "${_if2_cppwinrt_out}"
        "${_if2_sdk_root}/Include/${_if2_sdk_version}/cppwinrt"
        "${_if2_sdk_root}/Include/${_if2_sdk_version}/winrt")
    target_compile_definitions(if2_uwp_runtime_link_check PRIVATE
        PS3RECOMP_UWP UNICODE _UNICODE
        _CRT_SECURE_NO_WARNINGS _CRT_SECURE_NO_DEPRECATE)
    target_compile_options(if2_uwp_runtime_link_check PRIVATE
        /W4 /EHsc /permissive- /arch:AVX2 /clang:-ffp-contract=off)
    target_link_directories(if2_uwp_runtime_link_check BEFORE PRIVATE "${IF2_VC_STORE_LIBDIR}")
    target_link_libraries(if2_uwp_runtime_link_check PRIVATE
        ps3recomp_runtime
        WindowsApp OneCore d3d12 dxgi d3d11 d2d1 dwrite windowscodecs d3dcompiler xaudio2 dxguid)
    target_link_options(if2_uwp_runtime_link_check PRIVATE "/NODEFAULTLIB:kernel32.lib")
    set_target_properties(if2_uwp_runtime_link_check PROPERTIES
        OUTPUT_NAME "if2_uwp_runtime_link_check"
        WIN32_EXECUTABLE TRUE)
endif()
else()
    # Full-lift Xbox UWP AppContainer executable (IF2_UWP_FULL_LIFT=ON).
    set(_if2_root "${CMAKE_CURRENT_SOURCE_DIR}/..")
    set(_if2_recomp_dir "${_if2_root}/generated/ppu")
    if(NOT EXISTS "${_if2_recomp_dir}/ppu_recomp.h")
        message(FATAL_ERROR "IF2_UWP_FULL_LIFT=ON requires ${_if2_recomp_dir}/ppu_recomp.h")
    endif()
    file(GLOB _if2_ppu_sources CONFIGURE_DEPENDS
        "${_if2_recomp_dir}/*.c"
        "${_if2_recomp_dir}/*.cpp")
    if(NOT _if2_ppu_sources)
        message(FATAL_ERROR "IF2_UWP_FULL_LIFT=ON requires lifted sources in ${_if2_recomp_dir}")
    endif()

    # HLE NID -> handler table
    if(EXISTS "${_if2_recomp_dir}/ppu_hle_nids.cpp")
        set(_if2_hle_nids "${_if2_recomp_dir}/ppu_hle_nids.cpp")
    else()
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
        set(_if2_hle_nids "${CMAKE_CURRENT_BINARY_DIR}/ppu_hle_nids.cpp")
        add_custom_command(
            OUTPUT "${_if2_hle_nids}"
            COMMAND "${Python3_EXECUTABLE}"
                    "${_if2_ps3recomp}/tools/gen_hle_nids.py"
                    --out "${_if2_hle_nids}" --all
            DEPENDS "${_if2_ps3recomp}/tools/gen_hle_nids.py"
                    "${_if2_ps3recomp}/tools/nid_database.py"
            COMMENT "Generating HLE NID -> handler table for UWP full-lift")
    endif()

    # PPU boot scaffold
    set(_if2_scaffold
        "${_if2_ps3recomp}/runtime/ppu/ppu_loader.cpp"
        "${_if2_ps3recomp}/runtime/ppu/ppu_hle.cpp"
        "${_if2_ps3recomp}/runtime/ppu/ppu_fs.cpp"
        "${_if2_ps3recomp}/runtime/ppu/ppu_sysprx.cpp"
        "${_if2_ps3recomp}/runtime/ppu/ppu_resume.cpp"
        "${_if2_ps3recomp}/runtime/ppu/ppu_selfresume.cpp")

    # Title sources (excluding app.rc and if2_pgo.cpp)
    file(GLOB _if2_game_sources CONFIGURE_DEPENDS
        "${_if2_root}/src/*.cpp"
        "${_if2_root}/src/*.c")
    list(FILTER _if2_game_sources EXCLUDE REGEX "/(app\\.rc|if2_pgo\\.cpp)$")

    # Lifted SPU images + SPURS jobs + JobChain + policy modules + libsre PRX
    set(_if2_spu_all "")
    file(GLOB _if2_spu_game CONFIGURE_DEPENDS
        "${_if2_root}/generated/spu/*/spu_recomp.c"
        "${_if2_root}/generated/spu/spu_workloads.c"
        "${_if2_root}/generated/spu/jobmods_register.c"
        "${_if2_root}/generated/spu/taskset_policy_bytes.c"
        "${_if2_root}/generated/prx/spu_lifted/*/spu_recomp.c"
        "${_if2_root}/generated/prx/spu_lifted/spu_workloads.c"
        "${_if2_root}/generated/spu_pm/*/spu_recomp.c"
        "${_if2_root}/generated/spu_pm/spu_pm_register.c"
        "${_if2_root}/generated/spu_jobs/*/spu_recomp.c"
        "${_if2_root}/generated/spu_jobs/jobmods_register.c"
        "${_if2_root}/generated/spu_jobchain/*/spu_recomp.c"
        "${_if2_root}/generated/spu_jobchain/jobchain_register.c")
    if(_if2_spu_game)
        list(APPEND _if2_spu_all ${_if2_spu_game} "${_if2_ps3recomp}/runtime/spu/spu_dispatch_mt.c")
    endif()

    set(_if2_prx_dir "${_if2_root}/generated/prx")
    set(_if2_prx_sources "")
    set(_if2_libsre_lifted "")
    if(EXISTS "${_if2_prx_dir}/libsre_ns/libsre_exports.c" AND EXISTS "${_if2_prx_dir}/libsre.linked.bin")
        file(GLOB _if2_libsre_lifted CONFIGURE_DEPENDS "${_if2_prx_dir}/libsre_ns/ppu_recomp_*.cpp")
        list(APPEND _if2_prx_sources ${_if2_libsre_lifted}
            "${_if2_prx_dir}/libsre_ns/libsre_exports.c"
            "${_if2_ps3recomp}/runtime/prx/prx_loader.c")
    endif()

    add_executable(InFamous2Recomp WIN32
        XboxShell.cpp
        if2_graphics.cpp
        if2_gamepad_bridge.cpp
        pad_uwp.c
        ui/ui_d3d12.cpp
        uwp_fs.c
        boot_log.c
        full_lift_guest.cpp
        uwp_runtime_stubs.c
        ${_if2_game_sources}
        ${_if2_scaffold}
        ${_if2_hle_nids}
        ${_if2_ppu_sources}
        ${_if2_spu_all}
        ${_if2_prx_sources})
    add_dependencies(InFamous2Recomp if2_cppwinrt_headers)
    target_include_directories(InFamous2Recomp PRIVATE
        "${_if2_recomp_dir}"
        "${_if2_root}/generated"
        "${_if2_root}/src"
        "${CMAKE_CURRENT_SOURCE_DIR}"
        "${CMAKE_CURRENT_SOURCE_DIR}/uwp_include"
        "${_if2_ps3recomp}/include"
        "${_if2_ps3recomp}/runtime/ppu"
        "${_if2_ps3recomp}/runtime/spu"
        "${_if2_ps3recomp}/runtime/memory"
        "${_if2_ps3recomp}/runtime/syscalls"
        "${_if2_ps3recomp}/runtime/platform"
        "${_if2_ps3recomp}/runtime/prx"
        "${_if2_ps3recomp}/libs/video"
        "${_if2_cppwinrt_out}"
        "${_if2_sdk_root}/Include/${_if2_sdk_version}/cppwinrt"
        "${_if2_sdk_root}/Include/${_if2_sdk_version}/winrt")
    target_compile_definitions(InFamous2Recomp PRIVATE
        PS3RECOMP_UWP UNICODE _UNICODE
        _CRT_SECURE_NO_WARNINGS _CRT_SECURE_NO_DEPRECATE)
    if(_if2_prx_sources)
        target_compile_definitions(InFamous2Recomp PRIVATE IF2_HAVE_LIBSRE=1)
    endif()
    target_compile_options(InFamous2Recomp PRIVATE
        /EHsc /arch:AVX2 /clang:-O3 /clang:-mtune=znver2 /clang:-fno-math-errno /clang:-ffp-contract=off /GS- /Zc:tlsGuards-)
    set_source_files_properties(${_if2_ppu_sources} ${_if2_libsre_lifted} PROPERTIES
        COMPILE_DEFINITIONS "PPU_VM_INLINE=1;PPU_VM_INLINE_WRITES=0"
        COMPILE_OPTIONS "/w;/bigobj;/clang:-O3;/arch:AVX2;/clang:-mtune=znver2;/clang:-fno-math-errno;/clang:-ffp-contract=off;/clang:-foptimize-sibling-calls;/FI${_if2_ps3recomp}/runtime/ppu/ppu_vm_inline.h;/GS-;/Zc:tlsGuards-")
    set(_if2_native_spu_accels
        "${_if2_root}/src/if2_bsp_native.c"
        "${_if2_root}/src/if2_cull_native.c"
        "${_if2_root}/src/if2_edge_native.c"
        "${_if2_root}/src/if2_rlist_native.c"
        "${_if2_root}/src/if2_scene_native.c"
        "${_if2_root}/src/if2_j217_native.c"
        "${_if2_root}/src/if2_anim_native.c"
        "${_if2_root}/src/if2_j201_native.c"
        "${_if2_root}/src/if2_j216_fans_native.c")
    set_source_files_properties(${_if2_native_spu_accels} PROPERTIES
        COMPILE_OPTIONS "/w;/clang:-O3;/arch:AVX2;/clang:-mtune=znver2;/clang:-fno-math-errno;/clang:-ffp-contract=off;/GS-;/Zc:tlsGuards-")
    ps3recomp_apply_spu_isa(${_if2_native_spu_accels})
    if(_if2_spu_all)
        set_source_files_properties(${_if2_spu_all} PROPERTIES
            INCLUDE_DIRECTORIES "${_if2_ps3recomp}/runtime/spu"
            COMPILE_DEFINITIONS SPU_USE_DISPATCH_MT
            COMPILE_OPTIONS "/w;/bigobj;/clang:-O3;/arch:AVX2;/clang:-mtune=znver2;/clang:-fno-math-errno;/clang:-ffp-contract=off;/GS-;/Zc:tlsGuards-")
        ps3recomp_apply_spu_isa(${_if2_spu_all})
    endif()
    target_link_directories(InFamous2Recomp BEFORE PRIVATE "${IF2_VC_STORE_LIBDIR}")
    target_link_libraries(InFamous2Recomp PRIVATE
        ps3recomp_runtime
        WindowsApp OneCore d3d12 dxgi d3d11 d2d1 dwrite windowscodecs d3dcompiler xaudio2 dxguid)
    target_link_options(InFamous2Recomp PRIVATE "/NODEFAULTLIB:kernel32.lib")
    set_target_properties(InFamous2Recomp PROPERTIES
        OUTPUT_NAME "InFamous2Recomp"
        WIN32_EXECUTABLE TRUE
        LINKER_LANGUAGE CXX)
endif()

# The package is assembled by scripts/xbox_package.ps1.  No certificate or
# private key is present in this repository; signing is a separate Dev Mode
# operator action.
