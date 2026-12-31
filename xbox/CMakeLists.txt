cmake_minimum_required(VERSION 3.20)

# This file can be consumed by the root IF2_UWP_DRYRUN option or configured
# directly.  It never adds ps3recomp, generated/ppu, or src/ to the target.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    project(if2_uwp_dryrun VERSION 0.1.0 LANGUAGES C CXX)
endif()
if(NOT WIN32)
    message(FATAL_ERROR "The IF2 UWP shell requires Windows and the Windows SDK")
endif()

set(CMAKE_CXX_STANDARD 17)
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

# Resolve the union Windows.winmd from the installed SDK.  Do not trust an
# unexpanded CMAKE_SYSTEM_VERSION token; select an actual metadata directory.
set(_if2_sdk_root "$ENV{WindowsSdkDir}")
if(NOT _if2_sdk_root OR NOT EXISTS "${_if2_sdk_root}/UnionMetadata")
    set(_if2_sdk_root "C:/Program Files (x86)/Windows Kits/10")
endif()
set(_if2_sdk_version "")
if(CMAKE_SYSTEM_VERSION MATCHES "^10[.]" AND
   EXISTS "${_if2_sdk_root}/UnionMetadata/${CMAKE_SYSTEM_VERSION}/Windows.winmd")
    set(_if2_sdk_version "${CMAKE_SYSTEM_VERSION}")
else()
    file(GLOB _if2_sdk_versions LIST_DIRECTORIES true RELATIVE "${_if2_sdk_root}/UnionMetadata" "10.*")
    list(SORT _if2_sdk_versions COMPARE NATURAL ORDER DESCENDING)
    foreach(_if2_version IN LISTS _if2_sdk_versions)
        if(EXISTS "${_if2_sdk_root}/UnionMetadata/${_if2_version}/Windows.winmd")
            set(_if2_sdk_version "${_if2_version}")
            break()
        endif()
    endforeach()
endif()
if(NOT _if2_sdk_version)
    message(FATAL_ERROR "No Windows SDK UnionMetadata/<version>/Windows.winmd found")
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

add_executable(InFamous2Recomp WIN32
    XboxShell.cpp
    if2_graphics.cpp
    dryrun_guest.cpp
    ui/ui_d3d12.cpp)
add_dependencies(InFamous2Recomp if2_cppwinrt_headers)
target_include_directories(InFamous2Recomp PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}"
    "${_if2_cppwinrt_out}"
    "${_if2_sdk_root}/Include/${_if2_sdk_version}/cppwinrt"
    "${_if2_sdk_root}/Include/${_if2_sdk_version}/winrt")
target_compile_definitions(InFamous2Recomp PRIVATE
    UNICODE _UNICODE IF2_UWP_DRYRUN=1 _CRT_SECURE_NO_WARNINGS)
target_compile_options(InFamous2Recomp PRIVATE /W4 /EHsc /permissive-)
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
