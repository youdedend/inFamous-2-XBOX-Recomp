// if2_platform.h -- small AppContainer-only helpers shared by the shell.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fileapifromapp.h>

namespace xbox::if2 {

// Write a complete file, flush it, then replace atomically through the
// AppContainer file API family.  No desktop MoveFileExW/ReplaceFileW path is
// used.  The destination is never deleted as a fallback, so a failed update
// leaves the previous settings intact.
inline bool WriteFileAtomicUwp(const std::wstring& destination,
                               const void* data, size_t size) {
    if (destination.empty() || (!data && size != 0)) return false;
    const std::wstring temporary = destination + L".tmp";
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof(params);
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    params.dwFileFlags = FILE_FLAG_WRITE_THROUGH;
    HANDLE file = CreateFile2FromAppW(temporary.c_str(), GENERIC_WRITE, 0,
                                      CREATE_ALWAYS, &params);
    if (file == INVALID_HANDLE_VALUE) return false;
    const auto* bytes = static_cast<const uint8_t*>(data);
    size_t remaining = size;
    bool ok = true;
    while (remaining != 0) {
        const DWORD chunk = remaining > 0x40000000u ? 0x40000000u : (DWORD)remaining;
        DWORD written = 0;
        if (!WriteFile(file, bytes, chunk, &written, nullptr) || written == 0) {
            ok = false;
            break;
        }
        bytes += written;
        remaining -= written;
    }
    if (ok && !FlushFileBuffers(file)) ok = false;
    CloseHandle(file);
    if (!ok) {
        DeleteFileFromAppW(temporary.c_str());
        return false;
    }

    const ULONGLONG deadline = GetTickCount64() + 2000;
    for (;;) {
        WIN32_FILE_ATTRIBUTE_DATA info{};
        const bool exists = GetFileAttributesExFromAppW(
            destination.c_str(), GetFileExInfoStandard, &info) != 0;
        const BOOL replaced = exists
            ? ReplaceFileFromAppW(destination.c_str(), temporary.c_str(),
                                  nullptr, 0, nullptr, nullptr)
            : MoveFileFromAppW(temporary.c_str(), destination.c_str());
        if (replaced) return true;
        const DWORD error = GetLastError();
        if ((error != ERROR_SHARING_VIOLATION && error != ERROR_ACCESS_DENIED) ||
            GetTickCount64() >= deadline) {
            DeleteFileFromAppW(temporary.c_str());
            return false;
        }
        Sleep(25);
    }
}

} // namespace xbox::if2
#endif
