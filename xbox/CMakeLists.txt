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
    /W4 /EHsc /permissive- /arch:AVX2 /clang:-ffp-contract=off)
target_link_libraries(if2_uwp_adapters PRIVATE WindowsApp xaudio2.lib)

# Compile the requested UWP video and game-source translation units separately
# from the guest-free dry-run executable.  This archive is intentionally not
# linked into InFamous2Recomp: a real EBOOT/PRX lift and the full Xbox link are
# Round 3 work, not something the public dry-run package may claim to contain.
set(_if2_recomp_generated "${CMAKE_CURRENT_SOURCE_DIR}/../generated/ppu")
set(_if2_uwp_sources
    "${_if2_ps3recomp}/libs/video/rsx_d3d12_backend.c"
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
    /W4 /EHsc /permissive- /arch:AVX2 /clang:-ffp-contract=off)
target_link_libraries(if2_uwp_video_and_src PRIVATE WindowsApp)

# Public dry-run source set.  ppu_recomp_stub.c supplies only an empty function
# table; it does not provide a PS3 executor or any title-specific hook.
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

# The package is assembled by scripts/xbox_package.ps1.  No certificate or
# private key is present in this repository; signing is a separate Dev Mode
# operator action.
