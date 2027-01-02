// XboxShell.cpp -- Round 1 AppContainer shell for inFAMOUS 2 Recomp.
//
// This translation unit is the complete UWP dry-run host.  It links host-only
// input/audio lifecycle adapters, but no ps3recomp runtime, lifted PPU/SPU
// translation unit, or game executable.  Round 2 will replace dryrun_guest.cpp
// with the real runtime; until then Launch runs only the explicitly named stub
// and reports that no guest was executed.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#if defined(_WIN32) && defined(PS3RECOMP_UWP) && !defined(WINAPI_FAMILY)
#define WINAPI_FAMILY WINAPI_FAMILY_APP
#endif

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.ApplicationModel.Core.h>
#include <winrt/Windows.ApplicationModel.h>
#include <winrt/Windows.Gaming.Input.h>
#include <winrt/Windows.Storage.h>
#include <winrt/Windows.System.h>
#include <winrt/Windows.System.Profile.h>
#include <winrt/Windows.UI.Core.h>
#include <winrt/Windows.UI.ViewManagement.h>

#include <windows.h>
#include <fileapifromapp.h>

#include "../ps3recomp/runtime/ppu/ppu_iso.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cctype>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "guest_runner.h"
#include "if2_boot_log.h"
#include "if2_graphics.h"
#include "if2_gamepad_bridge.h"
#include "if2_platform.h"
#include "../ps3recomp/libs/audio/cellAudio.h"
#include "if2_sfo.h"
#include "ui/ui_d3d12.h"
#include "ui/ui_model.h"
#include "uwp_vfs_paths.h"
#include "xbox_hardware_tier.h"

// Keep this declaration narrow: including uwp_fs.h here would install its
// POSIX route macros in the WinRT shell translation unit.
extern "C" void uwp_fs_probe_usb(const char* subdir, char* out_buf, size_t cap);

namespace {

using winrt::Windows::ApplicationModel::Core::CoreApplication;
using winrt::Windows::ApplicationModel::Core::CoreApplicationView;
using winrt::Windows::ApplicationModel::Core::IFrameworkView;
using winrt::Windows::ApplicationModel::Core::IFrameworkViewSource;
using winrt::Windows::ApplicationModel::SuspendingEventArgs;
using winrt::Windows::Foundation::IInspectable;
using winrt::Windows::UI::Core::CoreWindow;
using winrt::Windows::UI::Core::SystemNavigationManager;

std::wstring Widen(std::string const& text) {
    if (text.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), n);
    return out;
}

std::string Narrow(std::wstring const& text) {
    if (text.empty()) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out((size_t)n, '\0');
    WideCharToMultiByte(CP_UTF8, 0, text.data(), (int)text.size(), out.data(), n, nullptr, nullptr);
    return out;
}

std::wstring Join(std::wstring const& base, std::wstring const& leaf) {
    if (base.empty()) return leaf;
    if (base.back() == L'\\' || base.back() == L'/') return base + leaf;
    return base + L"\\" + leaf;
}

std::string Join(std::string const& base, std::string const& leaf) {
    if (base.empty()) return leaf;
    if (base.back() == '\\' || base.back() == '/') return base + leaf;
    return base + "\\" + leaf;
}

std::string Parent(std::string path) {
    path = xbox::ui::NormalizeFolderPath(std::move(path));
    return xbox::ui::ParentFolderPath(std::move(path));
}

bool PathInfo(std::wstring const& path, bool& directory, uint64_t* size = nullptr) {
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExFromAppW(path.c_str(), GetFileExInfoStandard, &data)) return false;
    directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if (size) *size = ((uint64_t)data.nFileSizeHigh << 32) | data.nFileSizeLow;
    return true;
}

bool ReadBytes(std::wstring const& path, std::vector<uint8_t>& output, size_t cap) {
    output.clear();
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof params;
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE file = CreateFile2FromAppW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &params);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER length{};
    bool ok = GetFileSizeEx(file, &length) != 0 && length.QuadPart >= 0 &&
              (uint64_t)length.QuadPart <= cap;
    if (ok) {
        output.resize((size_t)length.QuadPart);
        size_t at = 0;
        while (at < output.size()) {
            DWORD got = 0;
            const DWORD chunk = (DWORD)std::min<size_t>(output.size() - at, 0x40000000u);
            if (!ReadFile(file, output.data() + at, chunk, &got, nullptr) || got == 0) {
                ok = false;
                break;
            }
            at += got;
        }
    }
    CloseHandle(file);
    if (!ok) output.clear();
    return ok;
}

bool ReadPrefix(std::wstring const& path, std::vector<uint8_t>& output, size_t maxBytes) {
    output.clear();
    CREATEFILE2_EXTENDED_PARAMETERS params{};
    params.dwSize = sizeof params;
    params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
    HANDLE file = CreateFile2FromAppW(path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_EXISTING, &params);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER length{};
    bool ok = GetFileSizeEx(file, &length) != 0 && length.QuadPart >= 0;
    if (ok) {
        const size_t want = (size_t)std::min<uint64_t>((uint64_t)length.QuadPart, (uint64_t)maxBytes);
        output.resize(want);
        size_t at = 0;
        while (at < output.size()) {
            DWORD got = 0;
            const DWORD chunk = (DWORD)std::min<size_t>(output.size() - at, 0x40000000u);
            if (!ReadFile(file, output.data() + at, chunk, &got, nullptr) || got == 0) {
                ok = false;
                break;
            }
            at += got;
        }
    }
    CloseHandle(file);
    if (!ok) output.clear();
    return ok;
}

bool ReadText(std::wstring const& path, std::string& output, size_t cap = 4 * 1024 * 1024) {
    std::vector<uint8_t> bytes;
    if (!ReadBytes(path, bytes, cap)) return false;
    if (bytes.empty()) { output.clear(); return true; }
    output.assign(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    return true;
}

bool WriteText(std::wstring const& path, std::string const& text) {
    return xbox::if2::WriteFileAtomicUwp(path, text.data(), text.size());
}

std::string ReadTitleId(std::wstring const& path) {
    std::vector<uint8_t> bytes;
    if (!ReadBytes(path, bytes, 1024 * 1024)) return {};
    return xbox::if2::If2ParseTitleId(bytes.data(), bytes.size());
}

std::string ReadIsoTitleId(std::string const& isoPath) {
    ppu_iso iso;
    std::memset(&iso, 0, sizeof iso);
    std::string id;
    const int rc = ppu_iso_open_file(&iso, isoPath.c_str(), nullptr);
    if (rc == 0) {
        const ppu_iso_entry* e = ppu_iso_find(&iso, "/PS3_GAME/PARAM.SFO");
        if (e && e->size > 0 && e->size <= 1024 * 1024) {
            std::vector<uint8_t> buf((size_t)e->size);
            const int64_t n = ppu_iso_read(&iso, e, 0, buf.data(), (size_t)e->size);
            if (n > 0) id = xbox::if2::If2ParseTitleId(buf.data(), (size_t)n);
        }
    } else if (rc == PPU_ISO_ERR_NEED_KEY) {
        if2_boot_log_write(("ISO: NEED_KEY (encrypted ISO without matching .dkey): " + isoPath).c_str());
    }
    ppu_iso_close(&iso);
    return id;
}

bool HasValidPpu64ElfMagic(std::string const& path) {
    if (path.empty()) return false;
    std::vector<uint8_t> magic;
    if (!ReadPrefix(Widen(path), magic, 20)) return false;
    return xbox::ui::ClassifyMagic(magic.data(), magic.size()) == xbox::ui::EbootVerdict::ValidElf;
}

std::string DirnameOf(std::string const& path) {
    const size_t slash = path.find_last_of("\\/");
    if (slash == std::string::npos) return {};
    return xbox::ui::NormalizeFolderPath(path.substr(0, slash));
}

std::string ResolveLaunchEbootPath(xbox::ui::ScanResult const& scan,
                                   std::string const& discRoot,
                                   std::string const& hdd0Root,
                                   std::string const& localStateRoot,
                                   std::string const& installedLocation) {
    if (!installedLocation.empty()) {
        const std::string bundled = Join(installedLocation, "EBOOT.elf");
        if (HasValidPpu64ElfMagic(bundled)) return bundled;
    }
    std::vector<std::string> candidates;
    auto push = [&](std::string p) {
        if (!p.empty() && std::find(candidates.begin(), candidates.end(), p) == candidates.end())
            candidates.push_back(std::move(p));
    };
    if (!scan.readyPath.empty() && !xbox::ui::IsIsoFilename(scan.readyPath))
        push(scan.readyPath);
    if (!hdd0Root.empty()) {
        if (!scan.titleId.empty()) {
            push(Join(hdd0Root, "game\\" + scan.titleId + "\\USRDIR\\EBOOT.elf"));
            push(Join(hdd0Root, "game\\" + scan.titleId + "\\USRDIR\\EBOOT.ELF"));
        }
        for (const char* tid : {"BCUS98125", "BCES01143", "BCES01144"}) {
            push(Join(hdd0Root, std::string("game\\") + tid + "\\USRDIR\\EBOOT.elf"));
            push(Join(hdd0Root, std::string("game\\") + tid + "\\USRDIR\\EBOOT.ELF"));
        }
    }
    if (!discRoot.empty()) {
        push(Join(discRoot, "PS3_GAME\\USRDIR\\EBOOT.elf"));
        push(Join(discRoot, "PS3_GAME\\USRDIR\\EBOOT.ELF"));
    }
    if (!localStateRoot.empty()) {
        push(Join(localStateRoot, "EBOOT.elf"));
        push(Join(localStateRoot, "EBOOT.ELF"));
    }
    if (!scan.isoPath.empty()) {
        const std::string isoDir = DirnameOf(scan.isoPath);
        if (!isoDir.empty()) {
            push(Join(isoDir, "EBOOT.elf"));
            push(Join(isoDir, "EBOOT.ELF"));
        }
    }
    for (auto const& c : candidates) {
        if (HasValidPpu64ElfMagic(c)) return c;
    }
    for (auto const& c : candidates) {
        if2_boot_log_write(("Launch: EBOOT.elf candidate rejected: " + c).c_str());
    }
    return {};
}

struct BootLog {
    static BootLog& Instance() { static BootLog log; return log; }

    void Open(std::wstring const& root) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!root.empty()) path_ = Join(root, L"if2_boot.log");
        if (path_.empty()) return;
        // Preserve the previous generation without ever truncating it on a
        // failed rename.  FromAppW is required for the LocalState namespace.
        const std::wstring previous = Join(root, L"if2_boot_prev.log");
        if (!MoveFileFromAppW(path_.c_str(), previous.c_str())) {
            const DWORD error = GetLastError();
            if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS)
                ReplaceFileFromAppW(previous.c_str(), path_.c_str(), nullptr, 0, nullptr, nullptr);
        }
        handle_ = CreateFile2FromAppW(path_.c_str(), FILE_APPEND_DATA | FILE_GENERIC_WRITE,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, OPEN_ALWAYS, nullptr);
        if (handle_ != INVALID_HANDLE_VALUE) {
            WriteLocked(if2_guest_is_full_lift()
                ? "=== inFAMOUS 2 Xbox full-lift session ===\r\n"
                : "=== inFAMOUS 2 Xbox dry-run session ===\r\n");
            for (auto const& line : pending_) WriteLocked(line + "\r\n");
            pending_.clear();
        }
    }

    void Write(std::string const& line) {
        std::lock_guard<std::mutex> lock(mutex_);
        lines_.push_back(line);
        if (lines_.size() > 512) lines_.erase(lines_.begin(), lines_.begin() + (lines_.size() - 512));
        if (handle_ == INVALID_HANDLE_VALUE || handle_ == nullptr) {
            pending_.push_back(line);
            if (pending_.size() > 512) pending_.erase(pending_.begin(), pending_.begin() + (pending_.size() - 512));
            return;
        }
        WriteLocked(line + "\r\n");
    }

    std::vector<std::string> Tail(size_t count = 40) const {
        std::lock_guard<std::mutex> lock(mutex_);
        const size_t first = lines_.size() > count ? lines_.size() - count : 0;
        return std::vector<std::string>(lines_.begin() + (std::ptrdiff_t)first, lines_.end());
    }

    std::wstring Path() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return path_;
    }

    void Close() {
        std::lock_guard<std::mutex> lock(mutex_);
        if (handle_ && handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
        handle_ = INVALID_HANDLE_VALUE;
    }

private:
    void WriteLocked(std::string const& text) {
        if (!handle_ || handle_ == INVALID_HANDLE_VALUE) return;
        LARGE_INTEGER zero{};
        SetFilePointerEx(handle_, zero, nullptr, FILE_END);
        DWORD written = 0;
        WriteFile(handle_, text.data(), (DWORD)text.size(), &written, nullptr);
        FlushFileBuffers(handle_);
    }

    mutable std::mutex mutex_;
    HANDLE handle_ = INVALID_HANDLE_VALUE;
    std::wstring path_;
    std::vector<std::string> lines_;
    std::vector<std::string> pending_;
};

void Log(const char* format, ...) {
    char text[2048];
    va_list args;
    va_start(args, format);
    std::vsnprintf(text, sizeof text, format, args);
    va_end(args);
    BootLog::Instance().Write(std::string(text));
}

void LogLine(const char* text) { BootLog::Instance().Write(std::string(text)); }

struct DirectoryEntry {
    std::wstring path;
    std::wstring name;
    bool directory = false;
    bool accessible = true;
};

std::vector<DirectoryEntry> ListDirectory(std::wstring const& path, bool& accessible,
                                          uint32_t* error = nullptr) {
    std::vector<DirectoryEntry> result;
    accessible = false;
    if (error) *error = ERROR_SUCCESS;
    if (path.empty()) {
        if (error) *error = ERROR_PATH_NOT_FOUND;
        return result;
    }
    const std::wstring pattern = Join(path, L"*");
    WIN32_FIND_DATAW data{};
    HANDLE find = FindFirstFileExFromAppW(pattern.c_str(), FindExInfoBasic, &data,
                                          FindExSearchNameMatch, nullptr, 0);
    if (find == INVALID_HANDLE_VALUE) {
        if (error) *error = GetLastError();
        return result;
    }
    accessible = true;
    for (;;) {
        if (data.cFileName[0] != L'.') {
            DirectoryEntry entry;
            entry.path = Join(path, data.cFileName);
            entry.name = data.cFileName;
            entry.directory = (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
            result.push_back(std::move(entry));
        }
        if (result.size() >= 512) break;
        if (!FindNextFileW(find, &data)) {
            const DWORD nextError = GetLastError();
            if (nextError != ERROR_NO_MORE_FILES && error) *error = nextError;
            break;
        }
    }
    FindClose(find);
    std::sort(result.begin(), result.end(), [](auto const& a, auto const& b) {
        if (a.directory != b.directory) return a.directory > b.directory;
        return a.name < b.name;
    });
    return result;
}



} // namespace

// C runtime diagnostics use the same durable, bounded log as the shell.  The
// logger is intentionally a thin sink: formatting stays in boot_log.c and all
// file access remains in BootLog's existing FromAppW path.
extern "C" void if2_boot_log_write(const char* text) {
    if (text) BootLog::Instance().Write(text);
}

struct XboxShell : winrt::implements<XboxShell, IFrameworkViewSource, IFrameworkView> {
    IFrameworkView CreateView() { return *this; }
    ~XboxShell() {
        // CoreApplication normally calls Uninitialize; this also covers an
        // exceptional Run() exit without leaving a joinable thread behind.
        try { Uninitialize(); } catch (...) { StopTelemetry(); }
    }

    void Initialize(CoreApplicationView const&) {
        LogLine("XboxShell: Initialize");
        try {
            m_localRoot = winrt::Windows::Storage::ApplicationData::Current().LocalFolder().Path();
            BootLog::Instance().Open(m_localRoot);
            const std::string localRoot = Narrow(m_localRoot);
            if (!localRoot.empty() && _putenv_s("IF2_LOCAL_STATE_ROOT", localRoot.c_str()) != 0)
                LogLine("XboxShell: could not publish LocalState VFS root");
        } catch (winrt::hresult_error const& e) {
            Log("XboxShell: LocalState unavailable 0x%08X", (unsigned)e.code().value);
        }

        if2_uwp_init_gamepad_bridge();

        const auto tier = xbox::hw::DetectConsoleTier();
        const char* tierName = tier == xbox::hw::ConsoleTier::SeriesX ? "Xbox Series X" :
                               tier == xbox::hw::ConsoleTier::SeriesS ? "Xbox Series S" :
                               tier == xbox::hw::ConsoleTier::XboxOne ? "Xbox One / unknown" :
                               "Desktop or unknown";
        Log("XboxShell: hardware tier=%s", tierName);

        try {
            m_suspendingToken = CoreApplication::Suspending(
                [this](IInspectable const&, SuspendingEventArgs const& args) { OnSuspending(args); });
            m_resumingToken = CoreApplication::Resuming(
                [this](IInspectable const&, IInspectable const&) { OnResuming(); });
        } catch (...) { LogLine("XboxShell: PLM handlers unavailable"); }
        StartTelemetry();
    }

    void SetWindow(CoreWindow const& window) {
        m_window = window;
        LogLine("XboxShell: SetWindow");
        try {
            m_backRequestedToken = SystemNavigationManager::GetForCurrentView().BackRequested(
                [this](IInspectable const&, winrt::Windows::UI::Core::BackRequestedEventArgs const& args) {
                    args.Handled(true);
                    // Use the same navigation path as the controller B button.
                    // Merely marking the system event handled would make the
                    // Xbox Back button appear to do nothing.
                    const auto effect = m_ui.Apply(xbox::ui::Action::Back);
                    HandleEffect(effect);
                    m_input.Reset(ReadInput());
                });
            m_closedToken = window.Closed([this](IInspectable const&, winrt::Windows::UI::Core::CoreWindowEventArgs const&) {
                m_quit.store(true);
            });
        } catch (...) { LogLine("XboxShell: window event registration failed"); }
        try {
            winrt::Windows::UI::ViewManagement::ApplicationViewScaling::TrySetDisableLayoutScaling(true);
            window.Activate();
        } catch (...) { LogLine("XboxShell: Activate failed"); }
        m_input.Reset(ReadInput());
    }

    void Load(winrt::hstring const&) {}

    void Run() {
        LogLine("XboxShell: Run");
        try {
            InitializeGraphics();
            LoadPreferences();
            RefreshScan();
            StartTelemetryIfNeeded();
            bool firstFrame = true;
            while (!m_quit.load()) {
                if (m_window) m_window.Dispatcher().ProcessEvents(
                    winrt::Windows::UI::Core::CoreProcessEventsOption::ProcessAllIfPresent);
                if (m_suspended.load()) { Sleep(50); continue; }
                if (m_guestRunning.load()) {
                    // One-way handoff: guest owns CoreWindow swapchain. Keep
                    // pumping CoreWindow events and feeding Windows::Gaming::Input
                    // into pad_uwp until the user closes the app via Xbox Guide.
                    (void)if2_uwp_poll_gamepads((float)m_ui.settings().deadzone);
                    Sleep(4);
                    continue;
                }
                ApplyMemoryLimit();

                if (!m_graphicsReady.load() || !m_overlay.Ready()) {
                    if (firstFrame) {
                        LogLine("XboxShell: graphics unavailable; see if2_boot.log for the failing step");
                        firstFrame = false;
                    }
                    Sleep(16);
                    continue;
                }

                if (firstFrame) {
                    std::string error;
                    if (!m_overlay.DrawFrame(m_ui, GetTickCount64(), error)) {
                        Log("XboxShell: bootstrap frame failed: %s", error.c_str());
                    } else {
                        // The renderer presents its text-free first frame before
                        // loading packaged fonts and artwork.
                        firstFrame = false;
                        LogLine("XboxShell: first frame presented; FromApp assets loaded");
                    }
                    continue;
                }

                const uint64_t now = GetTickCount64();
                const uint32_t held = ReadInput();
                const uint32_t presses = m_input.Update(held, now);
                for (int i = 0; i < xbox::ui::kBtnCount; ++i) {
                    const uint32_t bit = 1u << i;
                    if (!(presses & bit)) continue;
                    const uint32_t before = m_ui.screenRevision();
                    const auto effect = m_ui.Apply(xbox::ui::ActionForBit(bit));
                    HandleEffect(effect);
                    if (m_ui.screenRevision() != before) {
                        m_input.Reset(held);
                        break;
                    }
                }
                if (now - m_lastLogMs >= 1000) {
                    m_ui.SetLogTail(BootLog::Instance().Tail());
                    m_lastLogMs = now;
                }
                if (m_guestRunning.load()) continue;
                std::string error;
                if (!m_overlay.DrawFrame(m_ui, now, error)) {
                    if (!m_guestRunning.load()) {
                        Log("XboxShell: frame failed: %s", error.c_str());
                        m_ui.SetLaunchError(error);
                    }
                    Sleep(16);
                }
            }
        } catch (winrt::hresult_error const& e) {
            Log("XboxShell: dispatcher exception 0x%08X", (unsigned)e.code().value);
        } catch (std::exception const& e) {
            Log("XboxShell: exception: %s", e.what());
        } catch (...) { LogLine("XboxShell: unknown exception"); }
        LogLine("XboxShell: Run leaving");
    }

    void Uninitialize() {
        LogLine("XboxShell: Uninitialize");
        m_quit.store(true);
        StopTelemetry();
        if2_uwp_shutdown_gamepad_bridge();
        try {
            if (m_suspendingToken) { CoreApplication::Suspending(m_suspendingToken); m_suspendingToken = {}; }
            if (m_resumingToken) { CoreApplication::Resuming(m_resumingToken); m_resumingToken = {}; }
            if (m_backRequestedToken) {
                SystemNavigationManager::GetForCurrentView().BackRequested(m_backRequestedToken);
                m_backRequestedToken = {};
            }
            if (m_window && m_closedToken) { m_window.Closed(m_closedToken); m_closedToken = {}; }
        } catch (...) {}
        m_overlay.Shutdown();
        m_graphics.Shutdown();
        m_window = nullptr;
        BootLog::Instance().Close();
    }

private:
    void InitializeGraphics() {
        if (!m_window) return;
        const auto bounds = m_window.Bounds();
        const uint32_t width = std::max(1u, (uint32_t)std::lround(bounds.Width));
        const uint32_t height = std::max(1u, (uint32_t)std::lround(bounds.Height));
        std::string error;
        if (!m_graphics.Initialize(winrt::get_abi(m_window), width, height, error)) {
            Log("XboxShell: UI graphics initialization failed: %s", error.c_str());
            m_graphicsReady = false;
            return;
        }
        void* device = nullptr;
        void* queue = nullptr;
        void* swap = nullptr;
        m_graphics.Handles(&device, &queue, &swap);
        std::wstring assets;
        if (!m_localRoot.empty()) assets = Join(m_localRoot, L"Assets");
        // InstalledLocation is the package root; LocalState is not used for
        // packaged artwork.  Prefer the package path when it is available.
        try {
            assets = winrt::Windows::ApplicationModel::Package::Current().InstalledLocation().Path() + L"\\Assets";
        } catch (...) {}
        if (!m_overlay.Init(device, queue, swap, assets, error,
                            [](const char* message) { LogLine(message); })) {
            Log("XboxShell: UI renderer initialization failed: %s", error.c_str());
            m_graphics.Shutdown();
            m_graphicsReady = false;
            return;
        }
        m_graphicsReady = true;
        xbox::ui::HardwareInfo hardware = m_ui.hardware();
        hardware.tier = xbox::hw::DetectConsoleTier() == xbox::hw::ConsoleTier::SeriesS ? "Xbox Series S" : "Xbox Series X|S";
        hardware.adapter = m_overlay.AdapterName();
        hardware.width = width;
        hardware.height = height;
        hardware.logPath = Narrow(BootLog::Instance().Path());
        m_ui.SetHardware(hardware);
        Log("XboxShell: UI graphics ready %ux%u adapter=%s", width, height, hardware.adapter.c_str());
    }

    void StartTelemetry() {
        if (m_telemetry.joinable()) return;
        m_telemetryStop.store(false);
        try {
        m_telemetry = std::thread([this] {
            try {
                winrt::init_apartment(winrt::apartment_type::multi_threaded);
            } catch (...) { return; }
            while (!m_telemetryStop.load()) {
                try {
                    const uint64_t usage = winrt::Windows::System::MemoryManager::AppMemoryUsage();
                    const uint64_t limit = winrt::Windows::System::MemoryManager::AppMemoryUsageLimit();
                    m_memoryUsageMiB.store((uint32_t)(usage >> 20));
                    m_memoryLimitMiB.store(limit >> 20);
                    if ((m_samples++ % 10) == 0) {
                        if (if2_guest_is_full_lift()) {
                            Log("Telemetry: commit=%u MiB limit=%llu MiB; full-lift (%llu lifted functions)",
                                m_memoryUsageMiB.load(), (unsigned long long)(limit >> 20),
                                (unsigned long long)if2_guest_lifted_count());
                        } else {
                            Log("Telemetry: commit=%u MiB limit=%llu MiB; no guest runtime linked",
                                m_memoryUsageMiB.load(), (unsigned long long)(limit >> 20));
                        }
                    }
                } catch (winrt::hresult_error const& e) {
                    Log("Telemetry: memory query failed 0x%08X", (unsigned)e.code().value);
                    break;
                } catch (...) { break; }
                for (int i = 0; i < 20 && !m_telemetryStop.load(); ++i)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));
            }
            winrt::uninit_apartment();
        });
        } catch (std::exception const& e) {
            Log("Telemetry: worker start failed: %s", e.what());
        } catch (...) { LogLine("Telemetry: worker start failed"); }
    }

    void StartTelemetryIfNeeded() { StartTelemetry(); }

    void StopTelemetry() {
        m_telemetryStop.store(true);
        if (m_telemetry.joinable()) m_telemetry.join();
    }

    void ApplyMemoryLimit() {
        const uint64_t limit = m_memoryLimitMiB.load();
        if (limit != m_appliedMemoryLimit) {
            m_appliedMemoryLimit = limit;
            m_ui.SetAppMemoryLimitMiB(limit);
            if (xbox::ui::IsAppModeMemoryLimit(limit))
                Log("Telemetry: App Mode limit %llu MiB is below 2048 MiB", (unsigned long long)limit);
        }
        xbox::ui::HardwareInfo hardware = m_ui.hardware();
        hardware.ramBudgetMiB = (uint32_t)std::min<uint64_t>(limit, 0xFFFFFFFFu);
        m_ui.SetHardware(hardware);
    }

    uint32_t ReadInput() {
        uint32_t mask = if2_uwp_poll_gamepads((float)m_ui.settings().deadzone);
        try {
            using winrt::Windows::System::VirtualKey;
            using winrt::Windows::UI::Core::CoreVirtualKeyStates;
            auto down = [&](VirtualKey key) {
                return ((uint32_t)m_window.GetKeyState(key) & (uint32_t)CoreVirtualKeyStates::Down) != 0;
            };
            if (down(VirtualKey::Enter) || down(VirtualKey::Space)) mask |= xbox::ui::kBtnA;
            if (down(VirtualKey::Escape) || down(VirtualKey::Back)) mask |= xbox::ui::kBtnB;
            if (down(VirtualKey::X) || down(VirtualKey::F5)) mask |= xbox::ui::kBtnX;
            if (down(VirtualKey::Y)) mask |= xbox::ui::kBtnY;
            if (down(VirtualKey::V)) mask |= xbox::ui::kBtnView;
            if (down(VirtualKey::M)) mask |= xbox::ui::kBtnMenu;
            if (down(VirtualKey::PageUp) || down(VirtualKey::Q)) mask |= xbox::ui::kBtnLB;
            if (down(VirtualKey::PageDown) || down(VirtualKey::E)) mask |= xbox::ui::kBtnRB;
            if (down(VirtualKey::Up)) mask |= xbox::ui::kBtnUp;
            if (down(VirtualKey::Down)) mask |= xbox::ui::kBtnDown;
            if (down(VirtualKey::Left)) mask |= xbox::ui::kBtnLeft;
            if (down(VirtualKey::Right)) mask |= xbox::ui::kBtnRight;
        } catch (...) {}
        return mask;
    }

    void LoadPreferences() {
        xbox::ui::PortSettings settings;
        settings.saveDataPath = Narrow(m_localRoot);
        std::string text;
        if (!m_localRoot.empty()) {
            if (ReadText(Join(m_localRoot, L"settings.ini"), text)) settings = xbox::ui::ParseSettings(text, settings);
            if (ReadText(Join(m_localRoot, L"game_path.txt"), text)) settings.customGameFolder = xbox::ui::ParseSavedGamePath(text);
        } else {
            LogLine("Preferences: LocalState unavailable; using defaults");
        }
        m_ui.SetSettings(settings);
        m_if2Text = xbox::ui::If2IniText();
        if (!m_localRoot.empty() && ReadText(Join(m_localRoot, L"if2.ini"), text)) m_if2Text = text;
        auto values = xbox::ui::If2IniDefaults();
        const auto stored = xbox::ui::If2IniValues(m_if2Text);
        for (auto const& kv : stored) values[kv.first] = kv.second;
        m_ui.SetIf2File(values);
        LogLine("Preferences: LocalState settings and if2.ini loaded through FromAppW");
    }

    bool PersistPreferences() {
        if (m_localRoot.empty()) { LogLine("Preferences: LocalState unavailable; write skipped"); return false; }
        bool ok = WriteText(Join(m_localRoot, L"settings.ini"), xbox::ui::SerializeSettings(m_ui.settings()));
        const std::string path = xbox::ui::SerializeSavedGamePath(m_ui.settings().customGameFolder);
        ok = WriteText(Join(m_localRoot, L"game_path.txt"), path) && ok;
        return ok;
    }

    bool SaveIf2Ini() {
        if (m_ui.If2Dirty().empty()) return true;
        if (m_localRoot.empty()) { LogLine("Preferences: LocalState unavailable; if2.ini write skipped"); return false; }
        const std::string merged = xbox::ui::If2IniMerge(m_if2Text, m_ui.If2Dirty());
        if (!WriteText(Join(m_localRoot, L"if2.ini"), merged)) {
            LogLine("Preferences: if2.ini write failed; dirty values retained");
            return false;
        }
        m_if2Text = merged;
        auto values = xbox::ui::If2IniValues(merged);
        m_ui.SetIf2File(values);
        m_ui.MarkIf2Saved();
        LogLine("Preferences: if2.ini saved atomically");
        return true;
    }

    void ProbeRoot(std::string const& root, xbox::ui::ScanResult& scan) {
        if (root.empty()) return;
        bool directory = false;
        uint32_t error = 0;
        if (!PathInfo(Widen(root), directory)) error = GetLastError();
        xbox::ui::RootProbe probe{root, root, xbox::ui::RootVerdictFromError(error), error};
        if (!directory && error == 0) { probe.verdict = xbox::ui::RootVerdict::NotFound; probe.error = 3; }
        scan.roots.push_back(std::move(probe));
        if (!directory || error != 0) return;

        for (auto const& path : xbox::ui::ResolveEbootPathsForFolder(root)) {
            std::vector<uint8_t> magic;
            if (!ReadPrefix(Widen(path), magic, 20)) continue;
            xbox::ui::EbootCandidate candidate;
            candidate.path = path;
            candidate.storageRoot = xbox::ui::NormalizeFolderPath(root);
            candidate.verdict = xbox::ui::ClassifyMagic(magic.data(), magic.size());
            std::copy(magic.begin(), magic.end(), candidate.magic);
            if (candidate.verdict == xbox::ui::EbootVerdict::EncryptedSelf)
                candidate.note = "Encrypted SELF; decrypt with your own tooling before Round 2";
            else if (candidate.verdict == xbox::ui::EbootVerdict::ValidElf)
                candidate.note = "PS3 PPU64 ELF candidate; Round 1 does not execute it";
            else continue;
            scan.candidates.push_back(std::move(candidate));
        }

        for (auto const& relative : {std::string("PARAM.SFO"), std::string("PS3_GAME\\PARAM.SFO")}) {
            const std::string path = Join(root, relative);
            const std::string id = ReadTitleId(Widen(path));
            if (id.empty()) continue;
            auto candidate = xbox::ui::If2SfoCandidate(path, id);
            candidate.storageRoot = xbox::ui::NormalizeFolderPath(root);
            if (!xbox::ui::If2TitleIdSupported(id)) scan.diagnostics.push_back(candidate.note);
            else scan.candidates.push_back(std::move(candidate));
        }

        bool accessible = false;
        uint32_t listError = ERROR_SUCCESS;
        const auto entries = ListDirectory(Widen(root), accessible, &listError);
        if (!accessible || listError != ERROR_SUCCESS) {
            scan.diagnostics.push_back("Access denied or unavailable: " + root +
                " (win32=" + std::to_string(listError) + ")");
        }
        if (!accessible) return;
        for (auto const& entry : entries) {
            if (entry.directory) continue;
            if (!xbox::ui::IsIsoFilename(Narrow(entry.name))) continue;
            const std::string isoPath = Narrow(entry.path);
            auto candidate = xbox::ui::If2IsoCandidate(isoPath);
            if (candidate.verdict != xbox::ui::EbootVerdict::ValidIso) {
                const std::string isoId = ReadIsoTitleId(isoPath);
                if (xbox::ui::If2TitleIdSupported(isoId)) {
                    candidate.titleId = isoId;
                    candidate.verdict = xbox::ui::EbootVerdict::ValidIso;
                    candidate.note = "Supported ISO candidate (PARAM.SFO verified)";
                }
            }
            candidate.storageRoot = xbox::ui::NormalizeFolderPath(root);
            scan.candidates.push_back(std::move(candidate));
        }
    }

    void CheckUpdate(xbox::ui::ScanResult& scan, std::string const& root) {
        if (scan.titleId.empty()) return;
        const std::string game = Join(root, "hdd0\\game\\" + scan.titleId);
        const std::string update = Join(game, "PS3_UPDAT.TXT");
        bool directory = false;
        if (!PathInfo(Widen(update), directory) || directory) return;
        scan.updatePresent = true;
        scan.updatePath = update;
        std::string text;
        if (ReadText(Widen(update), text, 64 * 1024)) {
            const size_t end = text.find_first_of("\r\n");
            scan.updateVersion = xbox::ui::If2Trim(text.substr(0, end));
            if (scan.updateVersion.find("1.04") == std::string::npos)
                scan.diagnostics.push_back("Update present but version is not 1.04: " + scan.updateVersion);
        }
    }

    void RefreshScan() {
        xbox::ui::ScanResult scan;
        std::vector<std::string> roots;
        if (!m_ui.settings().customGameFolder.empty()) roots.push_back(m_ui.settings().customGameFolder);
        else {
            // Known removable-game locations are bounded probes, not a recursive
            // walk over an entire USB drive.
            for (const char* root : {"E:\\", "D:\\DevelopmentFiles", "D:\\Games", "E:\\Games"})
                roots.push_back(root);
            if (!m_localRoot.empty()) {
                roots.push_back(Narrow(Join(m_localRoot, L"game")));
                roots.push_back(Narrow(Join(m_localRoot, L"PS3_GAME")));
            }
            // FromApp probing is the only reachability test that is valid for
            // removable media in AppContainer.  These are bounded, explicit
            // candidates; no recursive walk or automatic launch is performed.
            for (const char* subdir : {"BCUS98125", "PS3_GAME"}) {
                char usb_root[512] = {};
                uwp_fs_probe_usb(subdir, usb_root, sizeof usb_root);
                if (!usb_root[0]) continue;
                const std::string candidate = xbox::ui::NormalizeFolderPath(usb_root);
                if (std::find(roots.begin(), roots.end(), candidate) == roots.end())
                    roots.push_back(candidate);
            }
        }
        for (auto const& root : roots) ProbeRoot(root, scan);
        xbox::ui::ClassifyScan(scan);
        xbox::ui::AttachIsoToScan(scan);
        const std::string selectedStorage = !scan.storageRoot.empty() ? scan.storageRoot : scan.discRoot;
        if (!selectedStorage.empty()) CheckUpdate(scan, selectedStorage);
        if (!scan.updatePresent && !scan.titleId.empty())
            scan.updatePath = xbox::ui::If2UpdatePathFor(selectedStorage, scan.titleId);
        m_ui.SetScan(scan);
        Log("Scanner: roots=%zu candidates=%zu status=%d title=%s",
            scan.roots.size(), scan.candidates.size(), (int)scan.status, scan.titleId.c_str());
        for (auto const& diagnostic : scan.diagnostics) Log("Scanner: %s", diagnostic.c_str());
    }

    void RefreshBrowser(std::string path) {
        if (path.empty()) {
            path = m_ui.settings().customGameFolder;
            if (path.empty()) {
                bool directory = false;
                if (PathInfo(L"E:\\", directory) && directory) path = "E:\\";
                else if (!m_localRoot.empty()) path = Narrow(m_localRoot);
            }
        }
        path = xbox::ui::NormalizeFolderPath(path);
        bool accessible = false;
        uint32_t listError = ERROR_SUCCESS;
        const auto entries = ListDirectory(Widen(path), accessible, &listError);
        std::vector<xbox::ui::BrowserEntry> modelEntries;
        for (auto const& entry : entries) {
            const std::string name = Narrow(entry.name);
            if (!entry.directory && !xbox::ui::IsIsoFilename(name)) continue;
            xbox::ui::BrowserEntry item;
            item.name = name;
            item.path = Narrow(entry.path);
            item.directory = entry.directory;
            item.accessible = accessible;
            modelEntries.push_back(std::move(item));
        }
        xbox::ui::FolderStatus status;
        for (auto const& candidate : xbox::ui::ResolveEbootPathsForFolder(path)) {
            std::vector<uint8_t> magic;
            if (!ReadPrefix(Widen(candidate), magic, 20)) continue;
            const auto verdict = xbox::ui::ClassifyMagic(magic.data(), magic.size());
            if (verdict == xbox::ui::EbootVerdict::ValidElf) { status.verdict = xbox::ui::FolderVerdict::ValidElf; status.imagePath = candidate; break; }
            if (verdict == xbox::ui::EbootVerdict::EncryptedSelf) { status.verdict = xbox::ui::FolderVerdict::EncryptedSelf; status.imagePath = candidate; break; }
        }
        m_ui.SetBrowserState(path, modelEntries, status);
        if (!accessible || listError != ERROR_SUCCESS)
            Log("Browser: cannot list %s (win32=%lu)", path.c_str(), (unsigned long)listError);
    }

    void HandleEffect(xbox::ui::UiModel::Effect effect) {
        using Effect = xbox::ui::UiModel::Effect;
        switch (effect) {
        case Effect::None: break;
        case Effect::Launch:
        case Effect::HardwareDryRun: RunDryRun(); break;
        case Effect::Rescan: RefreshScan(); break;
        case Effect::BrowserOpen: RefreshBrowser(m_ui.browserPath()); break;
        case Effect::BrowserEnter: {
            const std::string selected = m_ui.BrowserEntryPath();
            if (selected.empty()) break;
            bool directory = false;
            if (PathInfo(Widen(selected), directory) && directory) RefreshBrowser(selected);
            else if (xbox::ui::IsIsoFilename(selected)) {
                m_ui.SetCustomGameFolder(Parent(selected));
                PersistPreferences();
                m_ui.CompleteBrowserSelection();
                RefreshScan();
            } else LogLine("Browser: selected file is not a folder or ISO candidate");
            break;
        }
        case Effect::BrowserUp: {
            const std::string parent = Parent(m_ui.browserPath());
            if (parent.empty()) m_ui.CompleteBrowserSelection();
            else RefreshBrowser(parent);
            break;
        }
        case Effect::ChooseFolder: {
            const std::string selected = m_ui.BrowserSelectionPath();
            if (!selected.empty()) {
                m_ui.SetCustomGameFolder(selected);
                if (PersistPreferences()) {
                    m_ui.CompleteBrowserSelection();
                    RefreshScan();
                    Log("Browser: selected game folder %s", selected.c_str());
                } else LogLine("Browser: could not save selected folder");
            }
            break;
        }
        case Effect::ClearSavedPath:
            m_ui.SetCustomGameFolder({});
            PersistPreferences();
            RefreshScan();
            break;
        case Effect::ExportLogs: {
            if (m_localRoot.empty()) { LogLine("Diagnostics: LocalState unavailable; export skipped"); break; }
            const std::string text = [&] {
                std::string result;
                for (auto const& line : BootLog::Instance().Tail(512)) result += line + "\n";
                return result;
            }();
            if (WriteText(Join(m_localRoot, L"if2_boot_export.log"), text)) LogLine("Diagnostics: if2_boot_export.log saved");
            else LogLine("Diagnostics: export failed");
            break;
        }
        case Effect::SettingsChanged:
            if (!PersistPreferences()) LogLine("Preferences: settings write failed");
            break;
        case Effect::SaveIf2Ini:
            SaveIf2Ini();
            if (!PersistPreferences()) LogLine("Preferences: settings write failed");
            break;
        }
    }

    bool PublishVfsRoots() {
        xbox::ui::ScanResult const& scan = m_ui.scan();
        if (scan.status != xbox::ui::GameStatus::Ready || scan.readyPath.empty()) return false;
        const std::string disc = xbox::ui::NormalizeFolderPath(scan.discRoot);
        const std::string storage = xbox::ui::NormalizeFolderPath(
            scan.storageRoot.empty() ? scan.discRoot : scan.storageRoot);
        auto isDirectory = [](std::string const& path) {
            bool directory = false;
            return !path.empty() && PathInfo(Widen(path), directory) && directory;
        };
        if (!if2_uwp_host_root_ok(disc.c_str()) || !if2_uwp_host_root_ok(storage.c_str())) {
            LogLine("VFS: selected storage roots must be absolute");
            return false;
        }
        if (!isDirectory(disc)) {
            Log("VFS: selected disc root is unavailable: %s", disc.c_str());
            return false;
        }
        if (!isDirectory(storage)) {
            Log("VFS: selected storage root is unavailable: %s", storage.c_str());
            return false;
        }
        if (!m_localRoot.empty() && _putenv_s("IF2_LOCAL_STATE_ROOT", Narrow(m_localRoot).c_str()) != 0) {
            LogLine("VFS: could not publish LocalState root");
            return false;
        }

        const std::string writableRoot = !m_localRoot.empty()
            ? xbox::ui::NormalizeFolderPath(Narrow(m_localRoot))
            : storage;
        const std::string hdd0 = Join(writableRoot, "hdd0");
        const std::string hdd1 = Join(writableRoot, "hdd1");
        const std::string shadercache = Join(writableRoot, "shadercache");
        CreateDirectoryFromAppW(Widen(hdd0).c_str(), nullptr);
        CreateDirectoryFromAppW(Widen(hdd1).c_str(), nullptr);
        CreateDirectoryFromAppW(Widen(shadercache).c_str(), nullptr);
        const std::string iso = scan.isoPath;
        struct Publication { const char* name; const char* value; };
        const Publication values[] = {
            {"PS3_VFS_ROOT", disc.c_str()},
            {"PS3_HDD0_ROOT", hdd0.c_str()},
            {"PS3_HDD1_ROOT", hdd1.c_str()},
            // Always replace this value: an ISO from an earlier selection must
            // not silently become the disc for a folder launch.
            {"PS3_ISO_PATH", iso.c_str()},
        };
        for (auto const& value : values) {
            if (_putenv_s(value.name, value.value) != 0) {
                Log("VFS: could not publish %s", value.name);
                return false;
            }
        }
        Log("VFS: disc=%s storage=%s hdd0=%s hdd1=%s iso=%s",
            disc.c_str(), storage.c_str(), hdd0.c_str(), hdd1.c_str(),
            iso.empty() ? "(folder launch)" : iso.c_str());
        // Firmware and removable-device paths are deliberately not inferred
        // from a game folder.  An operator can supply PS3_DEV_FLASH and
        // PS3_USB_ROOT explicitly; otherwise those guest devices stay closed.
        if (!std::getenv("PS3_DEV_FLASH") || !*std::getenv("PS3_DEV_FLASH"))
            LogLine("VFS: PS3_DEV_FLASH is not configured; /dev_flash is unavailable");
        if (!std::getenv("PS3_USB_ROOT") || !*std::getenv("PS3_USB_ROOT"))
            LogLine("VFS: PS3_USB_ROOT is not configured; /dev_usb* is unavailable");
        return true;
    }

    void RunDryRun() {
        if (m_ui.status() != xbox::ui::GameStatus::Ready) {
            m_ui.SetLaunchError("Launch requires a supported SFO, ELF, or ISO candidate");
            LogLine("Launch: refused without a supported game candidate");
            return;
        }
        if (!if2_guest_is_full_lift()) {
            // Round 1 is a host/dry-run, not a game launch.  The environment switch
            // makes the intended mode explicit and prevents an accidental real boot.
            const char* mode = std::getenv("IF2_UWP_DRYRUN");
            if (!mode || std::strcmp(mode, "1") != 0) {
                m_ui.SetLaunchError("Dry-run requires IF2_UWP_DRYRUN=1; guest runtime is not linked in Round 1");
                LogLine("Dry-run: refused without IF2_UWP_DRYRUN=1");
                return;
            }
            if (!PublishVfsRoots()) {
                m_ui.SetLaunchError("Dry-run could not validate and publish the selected VFS/HDD roots");
                LogLine("Dry-run: refused because storage roots were not published");
                return;
            }
            LogLine("Dry-run: checking AppContainer shell; no PS3 guest code is linked");
            If2GuestLaunchConfig cfg{};
            std::string error;
            const int result = if2_guest_launch(cfg, error);
            const uint64_t lifted = if2_guest_lifted_count();
            if (result == 0 && lifted == 0) {
                m_ui.SetDryRunResult(true);
                LogLine("Dry-run: PASS (shell only; guest not executed; lifted functions=0)");
            } else {
                m_ui.SetLaunchError(error.empty() ? "Dry-run stub failed; see if2_boot.log" : error);
                Log("Dry-run: FAIL result=%d lifted=%llu", result, (unsigned long long)lifted);
            }
            return;
        }

        // Full-lift one-way CoreWindow handoff.
        if (!PublishVfsRoots()) {
            m_ui.SetLaunchError("Launch could not validate and publish the selected VFS/HDD roots");
            LogLine("Launch: refused because storage roots were not published");
            return;
        }

        If2GuestLaunchConfig cfg{};
        cfg.core_window = winrt::get_abi(m_window);
        if (m_window) {
            const auto bounds = m_window.Bounds();
            cfg.width = std::max(1u, (uint32_t)std::lround(bounds.Width));
            cfg.height = std::max(1u, (uint32_t)std::lround(bounds.Height));
        }
        xbox::ui::ScanResult const& scan = m_ui.scan();
        cfg.disc_root = xbox::ui::NormalizeFolderPath(scan.discRoot);
        cfg.storage_root = xbox::ui::NormalizeFolderPath(
            scan.storageRoot.empty() ? scan.discRoot : scan.storageRoot);
        cfg.local_state_root = Narrow(m_localRoot);
        const std::string writableRoot = !cfg.local_state_root.empty()
            ? xbox::ui::NormalizeFolderPath(cfg.local_state_root)
            : cfg.storage_root;
        cfg.hdd0_root = Join(writableRoot, "hdd0");
        cfg.hdd1_root = Join(writableRoot, "hdd1");
        cfg.iso_path = scan.isoPath;
        SaveIf2Ini();
        cfg.settings = xbox::ui::If2IniValues(m_if2Text);
        try {
            cfg.installed_location = Narrow(
                winrt::Windows::ApplicationModel::Package::Current().InstalledLocation().Path().c_str());
        } catch (...) {}
        cfg.eboot_path = ResolveLaunchEbootPath(
            scan, cfg.disc_root, cfg.hdd0_root, cfg.local_state_root, cfg.installed_location);
        if (cfg.eboot_path.empty()) {
            m_ui.SetLaunchError("Decrypted EBOOT.elf not found. Copy EBOOT.elf to PS3_GAME\\USRDIR\\ or LocalState\\EBOOT.elf.");
            LogLine("Launch: refused because no valid decrypted PPU64 EBOOT.elf was found");
            return;
        }
        Log("Launch: resolved decrypted EBOOT.elf = %s", cfg.eboot_path.c_str());

        LogLine("Launch: releasing launcher D3D12 swapchain for one-way guest handoff");
        m_graphicsReady.store(false);
        m_overlay.Shutdown();
        m_graphics.Shutdown();
        m_guestRunning.store(true);

        std::string error;
        const int result = if2_guest_launch(cfg, error);
        if (result != 0) {
            Log("Launch: guest handoff failed (%d): %s", result, error.c_str());
            m_guestRunning.store(false);
            InitializeGraphics();
            m_ui.SetLaunchError(error.empty() ? "Guest launch failed; see if2_boot.log" : error);
        }
    }

    void OnSuspending(SuspendingEventArgs const& args) {
        auto deferral = args.SuspendingOperation().GetDeferral();
        try {
            LogLine("PLM: suspending; releasing presentation within the deferral");
            m_suspended.store(true);
            cellAudio_host_suspend();
            if (!m_guestRunning.load()) {
                m_graphicsReady.store(false);
                m_overlay.Shutdown();
                m_graphics.Shutdown();
            }
            StopTelemetry();
        } catch (...) {
            LogLine("PLM: cleanup failed during suspension");
        }
        deferral.Complete();
    }

    void OnResuming() {
        LogLine("PLM: resuming");
        if (!m_guestRunning.load()) {
            try { InitializeGraphics(); }
            catch (std::exception const& e) { Log("PLM: graphics resume failed: %s", e.what()); }
            catch (...) { LogLine("PLM: graphics resume failed"); }
        }
        StartTelemetry();
        m_suspended.store(false);
        cellAudio_host_resume();
    }

    CoreWindow m_window{nullptr};
    xbox::ui::UiModel m_ui;
    xbox::ui::D3D12Overlay m_overlay;
    xbox::if2::Graphics m_graphics;
    xbox::ui::InputRouter m_input;
    std::wstring m_localRoot;
    std::string m_if2Text;
    std::atomic<bool> m_quit{false};
    std::atomic<bool> m_guestRunning{false};
    std::atomic<bool> m_graphicsReady{false};
    std::atomic<bool> m_suspended{false};
    std::atomic<bool> m_telemetryStop{false};
    std::atomic<uint32_t> m_memoryUsageMiB{0};
    std::atomic<uint64_t> m_memoryLimitMiB{0};
    uint64_t m_appliedMemoryLimit = 0;
    uint64_t m_lastLogMs = 0;
    unsigned m_samples = 0;
    std::thread m_telemetry;
    winrt::event_token m_suspendingToken{};
    winrt::event_token m_resumingToken{};
    winrt::event_token m_backRequestedToken{};
    winrt::event_token m_closedToken{};
};

int WINAPI wWinMain(HINSTANCE, HINSTANCE, LPWSTR, int) {
    // This executable is exclusively the Round 1 dry-run target.  Default the
    // mode for packaged deployment; an explicit IF2_UWP_DRYRUN=0 still refuses.
    if (!std::getenv("IF2_UWP_DRYRUN")) _putenv_s("IF2_UWP_DRYRUN", "1");
    LogLine("wWinMain: Round 1 IF2 UWP shell");
    int result = 0;
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
        try {
            CoreApplication::Run(winrt::make<XboxShell>());
        } catch (...) {
            winrt::uninit_apartment();
            throw;
        }
        winrt::uninit_apartment();
    } catch (winrt::hresult_error const& e) {
        Log("wWinMain: fatal HRESULT 0x%08X", (unsigned)e.code().value);
        result = 1;
    } catch (std::exception const& e) {
        Log("wWinMain: fatal exception: %s", e.what());
        result = 1;
    } catch (...) { result = 1; }
    BootLog::Instance().Close();
    return result;
}
