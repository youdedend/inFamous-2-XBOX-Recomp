// ui_model.h -- the 10-foot Liquid Glass shell's state, with no Windows or WinRT in it.
//
// Hyper-focused 3-tab console navigation architecture:
//   Tab::Play     -- Hero launch deck, live USB/LocalState storage probe summary,
//                    and instant access to the inline USB Folder Browser (Y / card / View).
//   Tab::Settings -- Unified settings hub for the ten real IF2 INI options,
//                    the live input deadzone, and storage/language preferences.
//                    No guest-only controls are exposed in Round 1.
//   Tab::System   -- Combined System Telemetry, Diagnostic Controls, Live if2_boot.log,
//                    and the 5-chapter Install & Controller Guide.
//
// Pure C++17: unit-tested on any host (xbox/ui/tests/test_ui_model.cpp).
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cmath>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "ui_guide.h"
#include "if2_ini.h"
#include "../if2_sfo.h"
#include "ui_l10n.h"

namespace xbox::ui {

/* ------------------------------------------------------------------ tabs */

enum class Tab : int { Play = 0, Settings = 1, System = 2, Home = 0 };
constexpr int kTabCount = 3;

inline const char* TabTitle(Tab t) {
    switch (t) {
    case Tab::Play:     return "Play";
    case Tab::Settings: return "Settings";
    case Tab::System:   return "System & Guide";
    }
    return "?";
}

/* "INFAMOUS 2 RECOMP \xE2\x80\x94 XBOX EDITION" (em dash, UTF-8). */
inline const char* AppTitle() { return "INFAMOUS 2 RECOMP \xE2\x80\x94 FOR XBOX SERIES X|S"; }

inline const char* HintBar() {
    return "LB/RB Tabs     A Select     X Rescan     Y Browse USB     B Back";
}
inline std::string TabTitle(Tab t, bool ar) { return Tr(TabTitle(t), ar); }
inline std::string HintBar(bool ar) { return Tr(HintBar(), ar); }

/* ------------------------------------------------------------ input */

enum : uint32_t {
    kBtnA     = 1u << 0,
    kBtnB     = 1u << 1,
    kBtnX     = 1u << 2,
    kBtnLB    = 1u << 3,
    kBtnRB    = 1u << 4,
    kBtnUp    = 1u << 5,
    kBtnDown  = 1u << 6,
    kBtnLeft  = 1u << 7,
    kBtnRight = 1u << 8,
    kBtnY     = 1u << 9,
    kBtnView  = 1u << 10,
    kBtnMenu  = 1u << 11,
};
constexpr int kBtnCount = 12;

enum class Action {
    None, TabPrev, TabNext, Up, Down, Left, Right,
    Select, Rescan, Back, SelectFolder, ExportLogs, OpenBrowser, OpenSettings
};

inline Action ActionForBit(uint32_t bit) {
    switch (bit) {
    case kBtnA:     return Action::Select;
    case kBtnB:     return Action::Back;
    case kBtnX:     return Action::Rescan;
    case kBtnLB:    return Action::TabPrev;
    case kBtnRB:    return Action::TabNext;
    case kBtnUp:    return Action::Up;
    case kBtnDown:  return Action::Down;
    case kBtnLeft:  return Action::Left;
    case kBtnRight: return Action::Right;
    case kBtnY:     return Action::SelectFolder;
    case kBtnView:  return Action::OpenBrowser;
    case kBtnMenu:  return Action::OpenSettings;
    default:        return Action::None;
    }
}

/* Turns held-button masks into presses: a press on the leading edge, then
 * auto-repeat for the four directions (first repeat after 400 ms, then every
 * 120 ms) so a held D-Pad or stick scrolls smoothly. Other buttons never repeat. */
class InputRouter {
public:
    void Reset(uint32_t held = 0) {
        prev_ = held;
        for (int i = 0; i < kBtnCount; i++) {
            const uint32_t bit = 1u << i;
            next_[i] = ((held & bit) && IsDirection(bit))
                ? ~uint64_t{0} : 0;
        }
    }

    uint32_t Update(uint32_t held, uint64_t nowMs) {
        uint32_t presses = 0;
        for (int i = 0; i < kBtnCount; i++) {
            const uint32_t bit = 1u << i;
            const bool down = (held & bit) != 0;
            if (down && !(prev_ & bit)) {
                presses |= bit;
                next_[i] = nowMs + 400;
            } else if (down && IsDirection(bit) && nowMs >= next_[i]) {
                presses |= bit;
                next_[i] = nowMs + 120;
            }
        }
        prev_ = held;
        return presses;
    }

private:
    static bool IsDirection(uint32_t bit) {
        return bit == kBtnUp || bit == kBtnDown || bit == kBtnLeft || bit == kBtnRight;
    }
    uint32_t prev_ = 0;
    uint64_t next_[kBtnCount] = {};
};

inline uint32_t StickToMask(float x, float y, float deadzonePercent = 24.0f) {
    if (!std::isfinite(x) || !std::isfinite(y)) return 0;
    const float t = std::max(0.0f, std::min(100.0f, deadzonePercent)) / 100.0f;
    // A radial gate prevents diagonal drift from producing a direction while
    // the stick is inside the selected circular deadzone.  Choose one dominant
    // axis so a single navigation press cannot move two rows at once.
    if (std::sqrt(x * x + y * y) <= t) return 0;
    if (std::fabs(x) >= std::fabs(y)) {
        if (x < 0.0f) return kBtnLeft;
        if (x > 0.0f) return kBtnRight;
    } else {
        if (y > 0.0f) return kBtnUp;
        if (y < 0.0f) return kBtnDown;
    }
    return 0;
}

/* ---------------------------------------------------- game-image scan */

enum class GameStatus { Ready, Encrypted, NotFound };
enum class RootVerdict { Accessible, NotFound, AccessDenied, Unknown };

inline RootVerdict RootVerdictFromError(uint32_t win32Error) {
    switch (win32Error) {
    case 0: return RootVerdict::Accessible;
    case 2:
    case 3: return RootVerdict::NotFound;
    case 5: return RootVerdict::AccessDenied;
    default: return RootVerdict::Unknown;
    }
}

enum class EbootVerdict { ValidElf, EncryptedSelf, Unknown, ValidSfo, ValidIso };

/* Only PS3 PPU ELF64, big-endian, EM_PPC64 images are launchable. */
inline EbootVerdict ClassifyMagic(const uint8_t* m, size_t size) {
    if (!m || size < 4) return EbootVerdict::Unknown;
    if (m[0] == 'S' && m[1] == 'C' && m[2] == 'E' && m[3] == 0x00)
        return EbootVerdict::EncryptedSelf;
    if (size >= 20 && m[0] == 0x7F && m[1] == 'E' && m[2] == 'L' && m[3] == 'F' &&
        m[4] == 2 && m[5] == 2 && ((uint16_t(m[18]) << 8) | m[19]) == 21)
        return EbootVerdict::ValidElf;
    return EbootVerdict::Unknown;
}

template<size_t N>
inline EbootVerdict ClassifyMagic(const uint8_t (&m)[N]) {
    return ClassifyMagic(m, N);
}

struct RootProbe {
    std::string label;
    std::string path;
    RootVerdict verdict = RootVerdict::Unknown;
    uint32_t    error   = 0;
};

struct EbootCandidate {
    std::string  path;
    /* Storage root probed for this candidate.  The disc root is derived from
     * path; keeping both explicit prevents a later candidate from being paired
     * with an earlier drive's durable storage. */
    std::string  storageRoot;
    uint64_t     size = 0;
    uint8_t      magic[20] = {};
    EbootVerdict verdict = EbootVerdict::Unknown;
    /* Disc-image backing for an ISO candidate. Empty for a plain folder EBOOT.
     * Round 1 only diagnoses the image; Round 2 owns any future mount. */
    std::string  isoPath;
    std::string  isoNote;
    std::string  titleId;
    std::string  note;
};

struct ScanResult {
    std::vector<RootProbe>      roots;
    std::vector<EbootCandidate> candidates;
    GameStatus  status = GameStatus::NotFound;
    std::string readyPath;
    std::string encryptedPath;
    std::string titleId;
    std::string storageRoot; /* durable root paired with the selected candidate */
    std::string discRoot;    /* folder containing the selected disc layout */
    std::string isoPath;    /* the image behind readyPath (or encryptedPath); empty for a folder EBOOT */
    std::string isoNote;
    std::string sfoPath;
    std::string updatePath;
    bool updatePresent = false;
    std::string updateVersion;
    std::vector<std::string> diagnostics;
};

/* Pure path helpers: shared by the UWP picker and host unit tests. */
inline std::string NormalizeFolderPath(std::string path) {
    for (char& c : path) if (c == '/') c = '\\';
    while (path.size() > 3 && !path.empty() && path.back() == '\\') path.pop_back();
    return path;
}
inline std::string ParentFolderPath(std::string path) {
    path = NormalizeFolderPath(std::move(path));
    if (path.size() <= 3) return std::string();
    const size_t at = path.find_last_of('\\');
    if (at == std::string::npos) return std::string();
    if (at == 2 && path.size() >= 3 && path[1] == ':') return path.substr(0, 3);
    return path.substr(0, at);
}
/* For folder candidates, remove only the known game layout suffix.  A custom
 * folder may itself be PS3_GAME, USRDIR, or a folder containing EBOOT.elf. */
inline std::string DiscRootForCandidate(std::string const& path) {
    std::string folder = ParentFolderPath(path);
    auto leaf = [](std::string const& value) {
        const size_t at = value.find_last_of("\\/");
        return at == std::string::npos ? value : value.substr(at + 1);
    };
    auto lower = [](std::string value) {
        for (char& c : value) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        return value;
    };
    std::string name = lower(leaf(folder));
    if (name == "usrdir") folder = ParentFolderPath(folder);
    name = lower(leaf(folder));
    if (name == "ps3_game") folder = ParentFolderPath(folder);
    return NormalizeFolderPath(folder);
}

inline std::vector<std::string> ResolveEbootPathsForFolder(std::string folder) {
    folder = NormalizeFolderPath(std::move(folder));
    while (!folder.empty() && folder.back() == '\\' && folder.size() > 3) folder.pop_back();
    std::vector<std::string> paths;
    auto add = [&paths, &folder](const char* rel) {
        const bool rootSlash = folder.size() == 3 && folder[1] == ':' && folder.back() == '\\';
        paths.push_back(folder + (rootSlash ? "" : "\\") + rel);
    };
    add("PS3_GAME\\USRDIR\\EBOOT.elf");
    add("PS3_GAME\\USRDIR\\EBOOT.BIN");
    add("USRDIR\\EBOOT.elf");
    add("USRDIR\\EBOOT.BIN");
    add("EBOOT.elf");
    add("EBOOT.BIN");
    return paths;
}
inline std::string SerializeSavedGamePath(std::string path) {
    path = NormalizeFolderPath(std::move(path));
    path.erase(std::remove(path.begin(), path.end(), '\r'), path.end());
    path.erase(std::remove(path.begin(), path.end(), '\n'), path.end());
    return path.empty() ? std::string() : path + "\n";
}
inline std::string ParseSavedGamePath(std::string text) {
    // The on-disk format is one line.  Ignore anything after the first line
    // ending instead of allowing a damaged file to inject another path.
    const size_t lineEnd = text.find_first_of("\r\n");
    if (lineEnd != std::string::npos) text.resize(lineEnd);
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) text.pop_back();
    size_t first = text.find_first_not_of(" \t");
    if (first == std::string::npos) return std::string();
    return NormalizeFolderPath(text.substr(first));
}

struct BrowserEntry {
    std::string name;
    std::string path;
    bool        directory = true;
    bool        accessible = true;
};
enum class FolderVerdict { ValidElf, EncryptedSelf, NotFound };
struct FolderStatus {
    FolderVerdict verdict = FolderVerdict::NotFound;
    std::string   imagePath;
};

/* Round 1 preferences: only values consumed or persisted by the shell. */
struct PortSettings {
    int  deadzone = 24;
    bool verboseLogging = false;
    bool arabicUi = false;
    std::string customGameFolder;
    // Display-only derived LocalState path; guest save data is not accessed.
    std::string saveDataPath;
};

enum class SettingCategory : int {
    Graphics = 0,  /* Resolution, frame rate, sync, filtering, HUD */
    Game     = 1,  /* Language editions and save-state preference */
    Controls    = 2,  /* Live input deadzone */
    BootStorage = 3,  /* Game Folder, Reset, Launcher Language */
};
constexpr int kSettingCategoryCount = 4;

inline const char* SettingCategoryTitle(SettingCategory c) {
    switch (c) {
    case SettingCategory::Graphics:    return "Graphics & Performance";
    case SettingCategory::Game: return "Game Preferences";
    case SettingCategory::Controls:    return "Controller";
    case SettingCategory::BootStorage: return "Storage & Startup";
    }
    return "?";
}

inline std::string SettingCategoryTitle(SettingCategory c, bool ar) {
    return Tr(SettingCategoryTitle(c), ar);
}

struct SettingRow {
    std::string     label;
    std::string     value;
    std::string     note;
    SettingCategory category = SettingCategory::Graphics;
    bool            isAction = false;
};

inline std::string SerializeSettings(PortSettings const& s) {
    return "deadzone=" + std::to_string(s.deadzone) +
        "\nverbose=" + std::to_string(s.verboseLogging ? 1 : 0) +
        "\nui_lang=" + (s.arabicUi ? "ar" : "en") + "\n";
}

inline PortSettings ParseSettings(std::string const& text, PortSettings s = PortSettings()) {
    size_t at = 0;
    while (at < text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        const size_t eq = line.find('=');
        if (eq != std::string::npos) {
            const std::string key = line.substr(0, eq), val = line.substr(eq + 1);
            if (key == "deadzone") s.deadzone = std::atoi(val.c_str());
            else if (key == "verbose") s.verboseLogging = std::atoi(val.c_str()) != 0;
            else if (key == "ui_lang") s.arabicUi = val == "ar";
            // Legacy guest-only keys are intentionally ignored in Round 1.
        }
        at = end + 1;
    }
    return s;
}


/* True for a disc-image file name: ends in ".iso" (any case), with a non-empty stem. */
inline bool IsIsoFilename(std::string const& name) {
    if (name.size() <= 4) return false;
    const char* e = name.c_str() + name.size() - 4;
    return e[0] == '.' && (((unsigned char)e[1] | 0x20) == 'i') && (((unsigned char)e[2] | 0x20) == 's')
        && (((unsigned char)e[3] | 0x20) == 'o');
}

/* Where an extracted copy of an image would keep its game ELF: <dir>\<stem>\PS3_GAME\USRDIR\EBOOT.elf, then
 * EBOOT.BIN. A folder probe that finds one of these skips the image, so the folder copy is the one used.
 * Returns an empty list when isoPath is not an image. Either slash style is accepted. */
inline std::vector<std::string> CompanionEbootPathsForIso(std::string isoPath) {
    std::vector<std::string> out;
    if (!IsIsoFilename(isoPath)) return out;
    for (char& c : isoPath) if (c == '/') c = '\\';
    const std::string noExt = isoPath.substr(0, isoPath.size() - 4);
    const size_t sep = noExt.find_last_of('\\');
    const std::string dir = sep == std::string::npos ? std::string() : noExt.substr(0, sep + 1);
    const std::string stem = sep == std::string::npos ? noExt : noExt.substr(sep + 1);
    out.push_back(dir + stem + "\\PS3_GAME\\USRDIR\\EBOOT.elf");
    out.push_back(dir + stem + "\\PS3_GAME\\USRDIR\\EBOOT.BIN");
    return out;
}

inline bool If2TitleIdSupported(std::string const& id) {
    return id == "BCUS98125" || id == "BCES01143" || id == "BCES01144";
}

inline EbootCandidate If2SfoCandidate(std::string path, std::string titleId) {
    EbootCandidate c;
    c.path = std::move(path);
    c.titleId = std::move(titleId);
    c.verdict = If2TitleIdSupported(c.titleId) ? EbootVerdict::ValidSfo : EbootVerdict::Unknown;
    c.note = If2TitleIdSupported(c.titleId)
        ? "Supported inFAMOUS 2 PARAM.SFO title ID"
        : "Unsupported or missing title ID; expected BCUS98125, BCES01143, or BCES01144";
    return c;
}

inline EbootCandidate If2IsoCandidate(std::string path) {
    EbootCandidate c;
    c.path = path;
    c.isoPath = path;
    c.isoNote = "ISO candidate; title ID is checked again when Round 2 mounts it";
    c.verdict = IsIsoFilename(path) ? EbootVerdict::ValidIso : EbootVerdict::Unknown;
    for (const char* id : {"BCUS98125", "BCES01143", "BCES01144"}) {
        if (path.find(id) != std::string::npos) { c.titleId = id; break; }
    }
    // A file name is only a diagnostic hint, not proof of game identity.  Do
    // not turn an unknown or unsupported ISO into a supported dry-run target.
    if (c.verdict == EbootVerdict::ValidIso && !If2TitleIdSupported(c.titleId)) {
        c.verdict = EbootVerdict::Unknown;
    }
    c.note = c.verdict == EbootVerdict::ValidIso ? "Supported ISO candidate"
        : (!IsIsoFilename(path) ? "Not an .iso file"
                                : "ISO title ID is missing or unsupported; expected BCUS98125, BCES01143, or BCES01144");
    return c;
}

inline std::string If2UpdatePathFor(std::string root, std::string titleId = "BCUS98125") {
    root = NormalizeFolderPath(std::move(root));
    if (root.empty()) return std::string();
    if (titleId.empty()) titleId = "BCUS98125";
    const bool rootSlash = root.size() == 3 && root[1] == ':' && root.back() == '\\';
    return root + (rootSlash ? "" : "\\") + "hdd0\\game\\" + titleId;
}

inline void ClassifyScan(ScanResult& s) {
    s.status = GameStatus::NotFound;
    s.titleId.clear();
    s.readyPath.clear();
    s.encryptedPath.clear();
    s.sfoPath.clear();
    s.storageRoot.clear();
    s.discRoot.clear();
    s.isoPath.clear();
    s.isoNote.clear();
    for (auto const& c : s.candidates) {
        if (c.verdict == EbootVerdict::ValidSfo || c.verdict == EbootVerdict::ValidIso ||
            c.verdict == EbootVerdict::ValidElf) {
            s.readyPath = c.path;
            s.titleId = c.titleId;
            s.storageRoot = c.storageRoot;
            s.discRoot = c.verdict == EbootVerdict::ValidIso
                ? ParentFolderPath(c.isoPath.empty() ? c.path : c.isoPath)
                : DiscRootForCandidate(c.path);
            if (s.storageRoot.empty()) s.storageRoot = s.discRoot;
            if (c.verdict == EbootVerdict::ValidSfo) s.sfoPath = c.path;
            if (c.verdict == EbootVerdict::ValidIso) {
                s.isoPath = c.isoPath.empty() ? c.path : c.isoPath;
                s.isoNote = c.isoNote;
            }
            break;
        }
        if (!c.note.empty()) s.diagnostics.push_back(c.note);
    }
    if (!s.readyPath.empty()) { s.status = GameStatus::Ready; return; }
    for (auto const& c : s.candidates)
        if (c.verdict == EbootVerdict::EncryptedSelf) { s.encryptedPath = c.path; break; }
    if (!s.encryptedPath.empty()) s.status = GameStatus::Encrypted;
}

/* Copies the image backing of the chosen candidate (ready first, else encrypted) onto the scan. Call after
 * ClassifyScan. Leaves isoPath and isoNote empty when that candidate is a folder EBOOT. */
inline void AttachIsoToScan(ScanResult& s) {
    s.isoPath.clear();
    s.isoNote.clear();
    const std::string& chosen = !s.readyPath.empty() ? s.readyPath : s.encryptedPath;
    if (chosen.empty()) return;
    s.storageRoot.clear();
    s.discRoot.clear();
    for (auto const& c : s.candidates)
        if (c.path == chosen) {
            s.isoPath = c.isoPath;
            s.isoNote = c.isoNote;
            s.storageRoot = c.storageRoot;
            s.discRoot = c.verdict == EbootVerdict::ValidIso
                ? ParentFolderPath(c.isoPath.empty() ? c.path : c.isoPath)
                : DiscRootForCandidate(c.path);
            if (s.storageRoot.empty()) s.storageRoot = s.discRoot;
            return;
        }
}

inline std::string ParamSfoPathFor(std::string const& eboot) {
    size_t end = eboot.size();
    for (int up = 0; up < 2; up++) {
        size_t sep = eboot.find_last_of("\\/", end == 0 ? 0 : end - 1);
        if (sep == std::string::npos || sep == 0) return std::string();
        end = sep;
    }
    return eboot.substr(0, end) + "\\PARAM.SFO";
}

inline std::string ParseSfoTitleId(std::vector<uint8_t> const& b) {
    return xbox::if2::If2ParseTitleId(b.data(), b.size());
}

/* ------------------------------------------------------- hardware */

struct HardwareInfo {
    std::string tier     = "Xbox (unknown)";
    std::string adapter  = "not created yet";
    uint32_t    width    = 1920;
    uint32_t    height   = 1080;
    uint32_t    refreshHz = 0;
    uint32_t    ramBudgetMiB = 0;
    std::string logPath;
};

/* ----------------------------------------------------------- rows */

enum class Tone { Heading, Body, Muted, Good, Warn, Bad, Accent };

struct Row {
    Tone        tone = Tone::Body;
    std::string text;
};

inline std::string FormatSize(uint64_t bytes) {
    char buf[64];
    if (bytes >= 1024ull * 1024ull * 1024ull)
        std::snprintf(buf, sizeof buf, "%.2f GiB", bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024ull * 1024ull)
        std::snprintf(buf, sizeof buf, "%.1f MiB", bytes / (1024.0 * 1024.0));
    else
        std::snprintf(buf, sizeof buf, "%llu bytes", (unsigned long long)bytes);
    return buf;
}

inline std::vector<Row> BuildScannerRows(ScanResult const& s) {
    std::vector<Row> rows;
    rows.push_back({ Tone::Heading, "Storage roots" });
    for (auto const& r : s.roots) {
        switch (r.verdict) {
        case RootVerdict::Accessible:
            rows.push_back({ Tone::Good, "Accessible     " + r.label + "  " + r.path }); break;
        case RootVerdict::NotFound:
            rows.push_back({ Tone::Muted, "Not Found      " + r.label + "  " + r.path }); break;
        case RootVerdict::AccessDenied:
            rows.push_back({ Tone::Bad, "Access Denied (GetLastError=5)  " + r.label + "  " + r.path });
            rows.push_back({ Tone::Muted, "    Fix: grant ALL APPLICATION PACKAGES access to that folder." }); break;
        case RootVerdict::Unknown:
            rows.push_back({ Tone::Warn, "Unknown error " + std::to_string(r.error) + "  " + r.label + "  " + r.path }); break;
        }
    }
    rows.push_back({ Tone::Heading, "inFAMOUS 2 game images" });
    if (s.candidates.empty())
        rows.push_back({ Tone::Muted, "No PS3_GAME/PARAM.SFO or .iso candidate found in the reachable roots." });
    for (auto const& c : s.candidates) {
        rows.push_back({ Tone::Body, c.path + "   " + FormatSize(c.size) });
        switch (c.verdict) {
        case EbootVerdict::ValidSfo:
            rows.push_back({ Tone::Good, "    SUPPORTED PARAM.SFO  " + (c.titleId.empty() ? "title ID missing" : c.titleId) }); break;
        case EbootVerdict::ValidIso:
            rows.push_back({ Tone::Good, "    ISO CANDIDATE  " + (c.titleId.empty() ? "title ID checked in Round 2" : c.titleId) }); break;
        case EbootVerdict::ValidElf:
            rows.push_back({ Tone::Good, "    ELF CANDIDATE  Round 2 runtime input" }); break;
        case EbootVerdict::EncryptedSelf:
            rows.push_back({ Tone::Warn, "    ENCRYPTED SELF  decrypt your own EBOOT before Round 2" }); break;
        case EbootVerdict::Unknown:
            rows.push_back({ Tone::Muted, "    " + (c.note.empty() ? "No supported SFO title ID / ISO signature" : c.note) }); break;
        }
    }
    if (!s.titleId.empty()) rows.push_back({ Tone::Body, "Title ID       " + s.titleId });
    if (!s.updatePath.empty()) {
        rows.push_back({ s.updatePresent ? Tone::Good : Tone::Warn,
            std::string("Update 1.04    ") + (s.updatePresent ? "found  " : "missing  ") + s.updatePath });
        if (s.updatePresent && !s.updateVersion.empty())
            rows.push_back({ Tone::Body, "Update version " + s.updateVersion });
    } else {
        rows.push_back({ Tone::Muted, "Optional update path: hdd0\\game\\BCUS98125 (Round 2 requires 1.04)." });
    }
    for (auto const& d : s.diagnostics) rows.push_back({ Tone::Warn, d });
    return rows;
}

inline std::vector<Row> BuildSystemRows(HardwareInfo const& h) {
    char res[96], ram[64];
    std::snprintf(res, sizeof res, "%u x %u%s", (unsigned)h.width, (unsigned)h.height,
                  h.refreshHz ? "" : "  (refresh not reported)");
    if (h.ramBudgetMiB) std::snprintf(ram, sizeof ram, "%u MiB", (unsigned)h.ramBudgetMiB);
    else                std::snprintf(ram, sizeof ram, "not reported");
    std::vector<Row> rows = {
        { Tone::Body,  "Console        " + h.tier },
        { Tone::Body,  "D3D12 adapter  " + h.adapter },
        { Tone::Body,  std::string("Output         ") + res +
                       (h.refreshHz ? "  @ " + std::to_string(h.refreshHz) + " Hz" : std::string()) },
        { Tone::Body,  std::string("RAM budget     ") + ram },
        { Tone::Body,  "Boot log       " + h.logPath },
    };
    return rows;
}

/* ------------------------------------------------------------ System & Guide sections */

enum class SystemSection : int {
    Diagnostics = 0,  /* Live Telemetry + Debug Actions + if2_boot.log */
    Guide1      = 1,  /* 1. Game Files */
    Guide2      = 2,  /* 2. Update & Runtime */
    Guide3      = 3,  /* 3. USB Drive */
    Guide4      = 4,  /* 4. Dev Mode */
    Guide5      = 5,  /* 5. Controller Map */
};
constexpr int kSystemSectionCount = 6;

inline const char* SystemSectionTitle(int idx) {
    switch (idx) {
    case 0: return "Diagnostics & Logs";
    case 1: return "1. Game Files";
    case 2: return "2. Update & Runtime";
    case 3: return "3. USB & Storage";
    case 4: return "4. Dev Mode & Dry-Run";
    case 5: return "5. Controller Map";
    }
    return "?";
}

/* ------------------------------------------------------------ model */

/* MemoryManager::AppMemoryUsageLimit() below 2 GiB means the title runs in
 * App Mode with a reduced budget. 0 (unknown) is not a warning. Limit is in MiB. */
inline bool IsAppModeMemoryLimit(uint64_t limitMiB) { return limitMiB > 0 && limitMiB < 2048; }

class UiModel {
public:
    enum class Effect {
        None, Launch, Rescan, BrowserOpen, BrowserEnter, BrowserUp, ChooseFolder,
        ClearSavedPath, ExportLogs, HardwareDryRun, SettingsChanged, SaveIf2Ini
    };

    /* Unified Settings rows: ten IF2 INI options, one live deadzone,
     * then folder/reset/language. Every index derives from these counts. */
    static constexpr int kGraphicsRowCount = 6;
    static constexpr int kGameRowCount = 8;
    static constexpr int kEngineRowCount = kGraphicsRowCount + kGameRowCount;   /* fourteen if2.ini rows */
    static constexpr int kControlsRowCount = 1;
    static constexpr int kBootStorageRowCount = 3;
    static constexpr int kTotalSettingsRows = kEngineRowCount + kControlsRowCount + kBootStorageRowCount;
    /* System > Diagnostic Controls: verbose, export logs, hardware dry run. */
    static constexpr int kDebugActionCount = 3;
    /* Runtime rows follow the if2.ini rows. */
    static constexpr int kRowDeadzone = kEngineRowCount;
    static constexpr int kRowGameFolder = kRowDeadzone + 1;
    static constexpr int kRowResetFolder = kRowDeadzone + 2;
    static constexpr int kRowLauncherLang = kRowDeadzone + 3;
    /* The options slab (kSetListSlab, 784 px) fits 8 rows at the 82 px pitch; longer lists scroll. */
    static constexpr int kSettingsVisibleRows = 8;

    Tab tab() const { return tab_; }
    bool arabicUi() const { return settings_.arabicUi; }
    int focus() const {
        if (browserMode_) return browserFocus_;
        if (tab_ == Tab::Play) return playFocus_;
        if (tab_ == Tab::Settings) return settingsFocus_;
        if (tab_ == Tab::System) return systemColumn_ == 0 ? systemSection_ : debugFocus_;
        return 0;
    }

    int playFocus() const { return playFocus_; }
    int settingsFocus() const { return settingsFocus_; }
    int settingsColumn() const { return settingsColumn_; }
    SettingCategory settingsCategory() const { return CategoryOfRow(settingsFocus_); }

    int systemSection() const { return systemSection_; }
    int systemColumn() const { return systemColumn_; }
    int chapter() const { return systemSection_ > 0 ? systemSection_ - 1 : 0; }
    int debugFocus() const { return debugFocus_; }

    int browserFocus() const { return browserFocus_; }
    int scroll(Tab t) const { return scroll_[(int)t]; }
    int guideScroll() const { return guideScroll_; }
    int logScroll() const { return scroll_[(int)Tab::System]; }

    uint32_t focusRevision() const { return focusRev_; }
    uint32_t screenRevision() const { return screenRev_; }
    bool browserMode() const { return browserMode_; }
    std::string const& browserPath() const { return browserPath_; }
    std::vector<BrowserEntry> const& browserEntries() const { return browserEntries_; }
    FolderStatus const& folderStatus() const { return folderStatus_; }
    PortSettings const& settings() const { return settings_; }
    bool verboseLogging() const { return settings_.verboseLogging; }

    int ringIndex() const {
        if (browserMode_) return browserFocus_;
        if (tab_ == Tab::Play) return playFocus_;
        if (tab_ == Tab::Settings) return settingsColumn_ == 0 ? (int)settingsCategory() : settingsFocus_;
        if (tab_ == Tab::System) {
            if (systemColumn_ == 0) return systemSection_;
            if (systemSection_ == 0 && systemColumn_ == 1) return debugFocus_;
        }
        return -1;
    }

    ScanResult const& scan() const { return scan_; }
    HardwareInfo const& hardware() const { return hw_; }
    std::vector<std::string> const& logTail() const { return log_; }
    GameStatus status() const { return scan_.status; }

    void SetDryRunMode(bool enabled) { dryRunMode_ = enabled; }
    void SetDryRunResult(bool passed) {
        launchError_ = passed ? "Shell Dry-Run PASSED - guest runtime not linked"
            : "Hardware Dry-Run FAILED - See if2_boot.log for the exact check.";
        dryRunPassed_ = passed;
        dryRunResult_ = true;
    }
    void SetLaunchError(std::string message) { launchError_ = std::move(message); dryRunResult_ = false; }
    std::string const& launchError() const { return launchError_; }

    void SetScan(ScanResult s) {
        scan_ = std::move(s);
        playFocus_ = 0;
        dryRunResult_ = false;
        dryRunPassed_ = false;
        launchError_.clear();
        ClampAll();
    }
    void SetHardware(HardwareInfo h) { hw_ = std::move(h); }
    /* set once at startup from MemoryManager::AppMemoryUsageLimit() >> 20. */
    void SetAppMemoryLimitMiB(uint64_t mib) {
        memoryLimitMiB_ = mib;
        appModeWarning_ = IsAppModeMemoryLimit(mib);
        focusRev_++;
    }
    bool appModeWarning() const { return appModeWarning_; }
    uint64_t memoryLimitMiB() const { return memoryLimitMiB_; }
    void SetSettings(PortSettings s) {
        settings_ = std::move(s);
        if (settings_.deadzone < 0) settings_.deadzone = 0;
        if (settings_.deadzone > 30) settings_.deadzone = 30;
    }
    void SetCustomGameFolder(std::string path) { settings_.customGameFolder = NormalizeFolderPath(std::move(path)); }
    void SetBrowserState(std::string path, std::vector<BrowserEntry> entries, FolderStatus status) {
        browserPath_ = NormalizeFolderPath(std::move(path));
        browserEntries_ = std::move(entries);
        folderStatus_ = std::move(status);
        if (browserFocus_ >= (int)browserEntries_.size()) browserFocus_ = (int)browserEntries_.size() - 1;
        if (browserFocus_ < 0) browserFocus_ = 0;
        focusRev_++;
    }
    std::string BrowserSelectionPath() const {
        if (browserPath_.empty())
            return browserEntries_.empty() ? std::string() : browserEntries_[(size_t)browserFocus_].path;
        return browserPath_;
    }
    std::string BrowserEntryPath() const {
        if (browserFocus_ < 0 || browserFocus_ >= (int)browserEntries_.size()) return {};
        return browserEntries_[(size_t)browserFocus_].path;
    }
    void CompleteBrowserSelection() { CloseBrowser(); }
    void SetLogTail(std::vector<std::string> lines) {
        const size_t cap = 40;
        if (lines.size() > cap) lines.erase(lines.begin(), lines.begin() + (long)(lines.size() - cap));
        log_ = std::move(lines);
        scroll_[(int)Tab::System] = MaxLogScroll();
    }
    void SetViewport(Tab t, int visibleRows) {
        viewport_[(int)t] = visibleRows < 1 ? 1 : visibleRows;
        ClampAll();
    }
    void SetGuideViewport(int visibleRows) {
        guideViewport_ = visibleRows < 1 ? 1 : visibleRows;
        ClampAll();
    }

    std::string StatusHeadline() const {
        const bool ar = arabicUi();
        switch (scan_.status) {
        case GameStatus::Ready:     return Tr("DRY-RUN READY", ar);
        case GameStatus::Encrypted: return Tr("DECRYPTION REQUIRED", ar);
        case GameStatus::NotFound:  return Tr("GAME / ISO REQUIRED", ar);
        }
        return "";
    }
    std::string PrimaryLabel() const {
        const bool ar = arabicUi();
        if (scan_.status == GameStatus::Ready)
            return Tr(dryRunMode_ ? "Run Hardware Dry-Run" : "Launch inFAMOUS 2", ar);
        if (scan_.status == GameStatus::Encrypted)
            return Tr("View Game File Guide", ar);
        return Tr("Browse USB & Select Game Folder", ar);
    }
    std::vector<Row> HomeDetail() const {
        const bool ar = arabicUi();
        if (dryRunResult_) return { { dryRunPassed_ ? Tone::Good : Tone::Bad, Tr(launchError_, ar) },
            { Tone::Body, Tr("Loader / I-O / device readiness only. No guest code executed. Run again or return to storage diagnostics.", ar) } };
        if (!launchError_.empty()) return { { Tone::Bad, Tr("Launch blocked", ar) }, { Tone::Warn, Tr(launchError_, ar) } };
        std::vector<Row> rows;
        if (scan_.status == GameStatus::Ready) {
            rows.push_back({ Tone::Good, Tr("ROUND 1 HARDWARE DRY-RUN  •  no guest code", ar) });
            rows.push_back({ Tone::Body, Tr("Path      ", ar) + scan_.readyPath });
            if (!scan_.isoPath.empty()) rows.push_back({ Tone::Body, Tr("Image     [ISO] ", ar) + scan_.isoNote });
            rows.push_back({ Tone::Body, Tr("Edition   ", ar) +
                (scan_.titleId.empty() ? std::string("ISO / title ID checked in Round 2") : scan_.titleId) });
            rows.push_back({ Tone::Body, Tr("Update 1.04 ", ar) +
                (scan_.updatePresent ? "found" : "optional for dry-run; required for Round 2") });
        } else if (scan_.status == GameStatus::Encrypted) {
            rows.push_back({ Tone::Accent, Tr("Path      ", ar) + scan_.encryptedPath });
            rows.push_back({ Tone::Warn, Tr("Encrypted input detected; use your own decrypted update EBOOT in Round 2.", ar) });
        } else {
            rows.push_back({ Tone::Bad, Tr("No supported PS3_GAME/PARAM.SFO or .iso candidate detected.", ar) });
            rows.push_back({ Tone::Body, Tr("Expected BCUS98125, BCES01143, or BCES01144.", ar) });
            rows.push_back({ Tone::Muted, Tr("Choose a folder on USB (E:\\), D:\\DevelopmentFiles, or LocalState.", ar) });
        }
        return rows;
    }

    std::vector<Row> ScannerRows() const { return BuildScannerRows(scan_); }
    std::vector<Row> SystemRows() const { return BuildSystemRows(hw_); }

    /* Unified if2.ini + runtime Settings rows. Zero read-only bloat, zero hidden pages. */
    std::map<std::string, std::string> const& If2Dirty() const { return if2Dirty_; }
    void SetIf2File(std::map<std::string, std::string> values) {
        if2File_ = std::move(values);
        if2Dirty_.clear();
        focusRev_++;
        screenRev_++;
    }
    void MarkIf2Saved() {
        for (auto const& kv : if2Dirty_) if2File_[kv.first] = kv.second;
        if2Dirty_.clear();
        focusRev_++;
    }
    std::string If2ValueOf(If2Field const& f) const {
        auto d = if2Dirty_.find(f.key);
        if (d != if2Dirty_.end() && If2OptionIndex(f, d->second) >= 0) return d->second;
        auto v = if2File_.find(f.key);
        if (v != if2File_.end() && If2OptionIndex(f, v->second) >= 0) return v->second;
        return f.defaultValue;
    }

    static SettingCategory CategoryOfRow(int row) {
        if (row < kGraphicsRowCount)                     return SettingCategory::Graphics;
        if (row < kEngineRowCount)                       return SettingCategory::Game;
        if (row < kEngineRowCount + kControlsRowCount)   return SettingCategory::Controls;
        return SettingCategory::BootStorage;
    }
    static std::pair<int, int> RowRangeOfCategory(SettingCategory c) {
        const int ctl = kEngineRowCount, boot = kEngineRowCount + kControlsRowCount;
        switch (c) {
        case SettingCategory::Graphics:    return { 0, kGraphicsRowCount };
        case SettingCategory::Game: return { kGraphicsRowCount, kEngineRowCount };
        case SettingCategory::Controls:    return { ctl, boot };
        case SettingCategory::BootStorage: return { boot, kTotalSettingsRows };
        }
        return { 0, kGraphicsRowCount };
    }
    static int FirstRowOfCategory(SettingCategory c) {
        return RowRangeOfCategory(c).first;
    }
    /* First visible local row of a scrolling list. Stateless: the window follows focusLocal, centred
     * where possible and clamped to the list, so it never drifts and the focused row is always shown. */
    static int ScrollWindowFirst(int focusLocal, int count, int visible) {
        if (visible <= 0 || count <= visible) return 0;
        int first = focusLocal - visible / 2;
        if (first > count - visible) first = count - visible;
        if (first < 0) first = 0;
        return first;
    }

    std::vector<SettingRow> SettingsRows() const {
        std::vector<SettingRow> rows;
        const auto& fields = If2Fields();
        for (size_t i = 0; i < fields.size(); ++i) {
            const SettingCategory cat = (int)i < kGraphicsRowCount ? SettingCategory::Graphics : SettingCategory::Game;
            rows.push_back({ fields[i].label, If2OptionLabel(fields[i], If2ValueOf(fields[i])), fields[i].note, cat, false });
        }
        /* The only controller preference consumed by the Round 1 shell. */
        rows.push_back({ "Stick Deadzone", std::to_string(settings_.deadzone) + "%",
            "Radial circular deadzone applied to Xbox controller thumbsticks (0% to 30%, 24% recommended).",
            SettingCategory::Controls, false });

        /* Storage & Startup (rows kRowGameFolder..kRowLauncherLang) */
        rows.push_back({ "Game Folder",
            settings_.customGameFolder.empty() ? "Auto-Scan USB & Storage" : settings_.customGameFolder,
            "Select a custom game folder on USB (E:\\), D:\\DevelopmentFiles, or LocalState.",
            SettingCategory::BootStorage, true });
        rows.push_back({ "Reset Saved Folder", "Restore Auto-Scan",
            "Clears the custom folder override and restores automatic USB / LocalState discovery.",
            SettingCategory::BootStorage, true });
        rows.push_back({ "Launcher Language", settings_.arabicUi ? "\xD8\xA7\xD9\x84\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A\xD8\xA9" : "English",
            "Launcher screen language. English is the default, and \xD8\xA7\xD9\x84\xD8\xB9\xD8\xB1\xD8\xA8\xD9\x8A\xD8\xA9 shows the launcher in Arabic, right to left. Paths and boot logs stay left to right.",
            SettingCategory::BootStorage, false });
        if (settings_.arabicUi) {
            /* the whole Settings page follows the Launcher Language. English stays byte-identical. */
            for (auto& r : rows) {
                r.label = Tr(r.label, true);
                r.value = Tr(r.value, true);
                r.note = Tr(r.note, true);
            }
        }
        return rows;
    }

    std::vector<SettingRow> ActiveCategoryRows() const {
        const auto all = SettingsRows();
        const auto range = RowRangeOfCategory(settingsCategory());
        std::vector<SettingRow> out;
        for (int i = range.first; i < range.second && i < (int)all.size(); ++i)
            out.push_back(all[(size_t)i]);
        return out;
    }


    int MaxLogScroll() const {
        const int m = (int)log_.size() - viewport_[(int)Tab::System];
        return m > 0 ? m : 0;
    }
    int MaxGuideScroll() const {
        const int ch = chapter();
        const int lines = (int)GuideChapters()[(size_t)ch].lines.size();
        const int m = lines - guideViewport_;
        return m > 0 ? m : 0;
    }

    Effect Apply(Action a) {
        if (browserMode_) {
            switch (a) {
            case Action::Back:
                if (browserPath_.empty()) CloseBrowser();
                else return Effect::BrowserUp;
                return Effect::None;
            case Action::Up:   MoveBrowser(-1); return Effect::None;
            case Action::Down: MoveBrowser(+1); return Effect::None;
            case Action::Select: return Effect::BrowserEnter;
            case Action::SelectFolder: return Effect::ChooseFolder;
            case Action::Rescan: return Effect::Rescan;
            case Action::TabPrev:
                CloseBrowserForTabSwitch();
                SetTab(Tab(((int)tab_ + kTabCount - 1) % kTabCount));
                return FlushDirtyIf2();
            case Action::TabNext:
                CloseBrowserForTabSwitch();
                SetTab(Tab(((int)tab_ + 1) % kTabCount));
                return FlushDirtyIf2();
            case Action::OpenSettings:
                CloseBrowserForTabSwitch();
                SetTab(Tab::Settings);
                return Effect::None;
            default:
                return Effect::None;
            }
        }

        switch (a) {
        case Action::TabPrev: {
            const Effect e = FlushDirtyIf2();
            SetTab(Tab(((int)tab_ + kTabCount - 1) % kTabCount));
            return e;
        }
        case Action::TabNext: {
            const Effect e = FlushDirtyIf2();
            SetTab(Tab(((int)tab_ + 1) % kTabCount));
            return e;
        }
        case Action::Back:
            if (tab_ == Tab::Settings && settingsColumn_ == 1) {
                settingsColumn_ = 0;
                focusRev_++;
                return FlushDirtyIf2();
            }
            if (tab_ == Tab::System && systemColumn_ > 0) {
                systemColumn_ = 0;
                focusRev_++;
                return Effect::None;
            }
            if (tab_ != Tab::Play) {
                const Effect e = FlushDirtyIf2();
                SetTab(Tab::Play);
                return e;
            }
            break;
        case Action::Rescan:
            return Effect::Rescan;
        case Action::SelectFolder:
        case Action::OpenBrowser:
            if (tab_ == Tab::System && systemSection_ == 0 && a == Action::SelectFolder)
                return Effect::ExportLogs;
            return OpenBrowser();
        case Action::ExportLogs:
            return Effect::ExportLogs;
        case Action::OpenSettings: {
            const Effect e = FlushDirtyIf2();
            SetTab(Tab::Settings);
            return e;
        }
        case Action::Up:   Move(-1); break;
        case Action::Down: Move(+1); break;
        case Action::Left:
            if (tab_ == Tab::Play) Move(-1);
            else if (tab_ == Tab::Settings) {
                if (settingsColumn_ == 1) return AdjustSetting(-1);
            } else if (tab_ == Tab::System) {
                if (systemColumn_ > 0) { systemColumn_--; focusRev_++; }
            }
            break;
        case Action::Right:
            if (tab_ == Tab::Play) Move(+1);
            else if (tab_ == Tab::Settings) {
                if (settingsColumn_ == 0) { settingsColumn_ = 1; focusRev_++; }
                else return AdjustSetting(+1);
            } else if (tab_ == Tab::System) {
                const int maxCol = systemSection_ == 0 ? 2 : 1;
                if (systemColumn_ < maxCol) { systemColumn_++; focusRev_++; }
            }
            break;
        case Action::Select:
            return Select();
        case Action::None:
            break;
        }
        return Effect::None;
    }

    void ScrollGuide(int delta) {
        int v = guideScroll_ + delta;
        if (v < 0) v = 0;
        if (v > MaxGuideScroll()) v = MaxGuideScroll();
        guideScroll_ = v;
    }
    void ScrollLogs(int delta) {
        int v = scroll_[(int)Tab::System] + delta;
        if (v < 0) v = 0;
        if (v > MaxLogScroll()) v = MaxLogScroll();
        scroll_[(int)Tab::System] = v;
    }

private:
    Effect FlushDirtyIf2() const {
        return if2Dirty_.empty() ? Effect::None : Effect::SaveIf2Ini;
    }
    void SetTab(Tab t) {
        if (t == tab_) return;
        tab_ = t;
        focusRev_++;
        screenRev_++;
    }
    Effect OpenBrowser() {
        if (!browserMode_) {
            browserReturnTab_ = tab_;
            browserMode_ = true;
            browserPath_.clear();
            browserFocus_ = 0;
            focusRev_++;
            screenRev_++;
        }
        return Effect::BrowserOpen;
    }
    void CloseBrowser() {
        if (browserMode_) {
            browserMode_ = false;
            browserPath_.clear();
            browserEntries_.clear();
            tab_ = browserReturnTab_;
            focusRev_++;
            screenRev_++;
        }
    }
    void CloseBrowserForTabSwitch() {
        if (browserMode_) {
            browserMode_ = false;
            browserPath_.clear();
            browserEntries_.clear();
            screenRev_++;
        }
    }
    void MoveBrowser(int d) {
        const int max = browserEntries_.empty() ? 0 : (int)browserEntries_.size() - 1;
        const int v = std::max(0, std::min(max, browserFocus_ + d));
        if (v != browserFocus_) { browserFocus_ = v; focusRev_++; }
    }
    void Move(int d) {
        if (tab_ == Tab::Play) {
            /* Play has 3 interactive actions: 0 = Primary Launch/Action, 1 = Browse USB Folder, 2 = Quick Settings */
            const int v = std::max(0, std::min(2, playFocus_ + d));
            if (v != playFocus_) { playFocus_ = v; focusRev_++; }
        } else if (tab_ == Tab::Settings) {
            if (settingsColumn_ == 0) {
                const int curCat = (int)settingsCategory();
                const int nextCat = std::max(0, std::min(kSettingCategoryCount - 1, curCat + d));
                if (nextCat != curCat) {
                    settingsFocus_ = FirstRowOfCategory((SettingCategory)nextCat);
                    focusRev_++;
                }
            } else {
                const auto range = RowRangeOfCategory(settingsCategory());
                const int v = std::max(range.first, std::min(range.second - 1, settingsFocus_ + d));
                if (v != settingsFocus_) { settingsFocus_ = v; focusRev_++; }
            }
        } else if (tab_ == Tab::System) {
            if (systemColumn_ == 0) {
                const int v = std::max(0, std::min(kSystemSectionCount - 1, systemSection_ + d));
                if (v != systemSection_) {
                    systemSection_ = v;
                    guideScroll_ = 0;
                    focusRev_++;
                }
            } else if (systemSection_ == 0 && systemColumn_ == 1) {
                const int v = std::max(0, std::min(kDebugActionCount - 1, debugFocus_ + d));
                if (v != debugFocus_) { debugFocus_ = v; focusRev_++; }
            } else if (systemSection_ == 0 && systemColumn_ == 2) {
                ScrollLogs(d);
            } else {
                ScrollGuide(d);
            }
        }
    }

    Effect AdjustIf2(int fieldIdx, int d, bool wrap = false) {
        const auto& fields = If2Fields();
        if (fieldIdx < 0 || fieldIdx >= (int)fields.size()) return Effect::None;
        const If2Field& f = fields[(size_t)fieldIdx];
        const int cur = If2OptionIndex(f, If2ValueOf(f));
        const int n = (int)f.options.size();
        if (n <= 0) return Effect::None;
        int next = cur < 0 ? 0 : cur;
        if (wrap) next = (next + d + n) % n;
        else next = std::max(0, std::min(n - 1, next + d));
        if (next == cur) return Effect::None;
        if2Dirty_[f.key] = f.options[(size_t)next].value;
        focusRev_++;
        return Effect::SaveIf2Ini;
    }

    Effect AdjustSetting(int d, bool fromSelect = false) {
        if (settingsFocus_ < kEngineRowCount) {
            return AdjustIf2(settingsFocus_, d, fromSelect);
        }
        bool changed = true;
        switch (settingsFocus_) {
        case kRowDeadzone:    settings_.deadzone = std::max(0, std::min(30, settings_.deadzone + d)); break;
        case kRowGameFolder:  return OpenBrowser();
        case kRowResetFolder: return fromSelect ? Effect::ClearSavedPath : Effect::None;
        case kRowLauncherLang: settings_.arabicUi = !settings_.arabicUi; break;
        default: changed = false; break;
        }
        if (changed) focusRev_++;
        return changed ? Effect::SettingsChanged : Effect::None;
    }

    Effect Select() {
        if (tab_ == Tab::Play) {
            if (playFocus_ == 0) {
                if (scan_.status == GameStatus::Ready) return Effect::Launch;
                if (scan_.status == GameStatus::Encrypted) {
                    SetTab(Tab::System);
                    systemSection_ = (int)SystemSection::Guide1;
                    systemColumn_ = 0;
                    guideScroll_ = 0;
                    focusRev_++;
                    return Effect::None;
                }
                return OpenBrowser();
            }
            if (playFocus_ == 1) return OpenBrowser();
            if (playFocus_ == 2) { SetTab(Tab::Settings); return Effect::None; }
        } else if (tab_ == Tab::Settings) {
            if (settingsColumn_ == 0) {
                settingsColumn_ = 1;
                focusRev_++;
                return Effect::None;
            }
            return AdjustSetting(+1, true);
        } else if (tab_ == Tab::System) {
            if (systemColumn_ == 0) {
                systemColumn_ = 1;
                focusRev_++;
                return Effect::None;
            }
            if (systemSection_ == 0 && systemColumn_ == 1) {
                if (debugFocus_ == 0) {
                    settings_.verboseLogging = !settings_.verboseLogging;
                    focusRev_++;
                    return Effect::SettingsChanged;
                }
                if (debugFocus_ == 1) return Effect::ExportLogs;
                if (debugFocus_ == 2) return scan_.status == GameStatus::Ready ? Effect::HardwareDryRun : Effect::None;
            }
        }
        return Effect::None;
    }

    void ClampAll() {
        if (scroll_[(int)Tab::System] > MaxLogScroll()) scroll_[(int)Tab::System] = MaxLogScroll();
        if (scroll_[(int)Tab::System] < 0) scroll_[(int)Tab::System] = 0;
        if (guideScroll_ > MaxGuideScroll()) guideScroll_ = MaxGuideScroll();
        if (guideScroll_ < 0) guideScroll_ = 0;
    }

    bool dryRunMode_ = true, dryRunResult_ = false, dryRunPassed_ = false;
    std::string launchError_;
    bool appModeWarning_ = false;
    uint64_t memoryLimitMiB_ = 0;
    Tab tab_ = Tab::Play;
    Tab browserReturnTab_ = Tab::Play;
    int playFocus_ = 0;

    int settingsFocus_ = 0;
    int settingsColumn_ = 1;  /* starts ready on Graphics rows so Left/Right or Up/Down works immediately; B goes to category rail */
    std::map<std::string, std::string> if2File_;
    std::map<std::string, std::string> if2Dirty_;

    int systemSection_ = 0;   /* 0 = Diagnostics & Logs, 1..5 = Guide chapters 1..5 */
    int systemColumn_ = 0;    /* 0 = left section rail, 1 = debug controls / guide reader, 2 = log reader */
    int debugFocus_ = 0;
    int guideScroll_ = 0;
    int guideViewport_ = 18;

    int browserFocus_ = 0;
    int scroll_[kTabCount] = {};
    int viewport_[kTabCount] = { 1, 1, 20 };
    uint32_t focusRev_ = 0;
    uint32_t screenRev_ = 0;
    bool browserMode_ = false;
    std::string browserPath_;
    std::vector<BrowserEntry> browserEntries_;
    FolderStatus folderStatus_;
    ScanResult scan_;
    HardwareInfo hw_;
    PortSettings settings_;
    std::vector<std::string> log_;
};

} // namespace xbox::ui
