// ui_guide.h -- inFAMOUS 2 Recomp install and dry-run guide, as UI data.
// No game artwork, disc bytes, firmware, keys, or third-party game text are stored here.
#pragma once

#include <cstddef>
#include <vector>

namespace xbox::ui {

enum class LineKind { Heading, Body, Code, Bullet, Muted, Gap };

struct GuideLine {
    LineKind kind;
    const char* text;
};

struct GuideChapter {
    const char* title;
    std::vector<GuideLine> lines;
};

inline const std::vector<GuideChapter>& GuideChapters() {
    static const std::vector<GuideChapter> chapters = {
        { "1. Game Files", {
            { LineKind::Body, "Supply your own legal inFAMOUS 2 PS3 copy. No game files are bundled." },
            { LineKind::Bullet, "BCUS98125  US" },
            { LineKind::Bullet, "BCES01143  EU beta" },
            { LineKind::Bullet, "BCES01144  UK beta" },
            { LineKind::Gap, "" },
            { LineKind::Heading, "Folder layout" },
            { LineKind::Code, "PS3_GAME\\PARAM.SFO" },
            { LineKind::Code, "PS3_GAME\\USRDIR\\ (Round 2 input)" },
            { LineKind::Muted, "A .iso image is also accepted as a dry-run candidate." },
            { LineKind::Muted, "Round 1 recognizes the layout; it does not execute guest code." },
        } },
        { "2. Update & Runtime", {
            { LineKind::Body, "Round 2 will separately adapt the UWP runtime and validate its own inputs." },
            { LineKind::Code, "hdd0\\game\\<title-id>\\" },
            { LineKind::Muted, "No firmware, PRX, EBOOT, key, or game payload is included in Round 1." },
            { LineKind::Gap, "" },
            { LineKind::Heading, "Dry-run status" },
            { LineKind::Body, "The update is optional for Round 1 diagnostics and required for Round 2." },
        } },
        { "3. USB & Storage", {
            { LineKind::Body, "Put the game on USB, DevelopmentFiles, or in LocalState." },
            { LineKind::Code, "E:\\  USB / removable storage" },
            { LineKind::Code, "D:\\DevelopmentFiles\\  Development storage" },
            { LineKind::Code, "LocalState\\if2.ini  settings" },
            { LineKind::Code, "LocalState\\if2_boot.log  diagnostics" },
            { LineKind::Gap, "" },
            { LineKind::Heading, "Permissions" },
            { LineKind::Bullet, "Grant ALL APPLICATION PACKAGES access to the game folder." },
            { LineKind::Bullet, "The scanner uses AppContainer FromAppW file APIs, not desktop pickers." },
            { LineKind::Muted, "Press X to rescan after changing the folder or permissions." },
        } },
        { "4. Dev Mode & Dry-Run", {
            { LineKind::Body, "Install the package as a Game in Xbox Dev Home." },
            { LineKind::Bullet, "Open View Details -> App Type -> Game instructions." },
            { LineKind::Bullet, "Arabic: عرض التفاصيل <- نوع التطبيق <- تعليمات اللعبة." },
            { LineKind::Gap, "" },
            { LineKind::Heading, "Round 1" },
            { LineKind::Code, "IF2_UWP_DRYRUN=1" },
            { LineKind::Body, "The target sets IF2_UWP_DRYRUN=1 by default. The guest stub logs diagnostics and exits cleanly. No PPU or SPU runs." },
            { LineKind::Muted, "App Mode below 2048 MiB shows an amber memory warning." },
        } },
        { "5. Controller Map", {
            { LineKind::Body, "Xbox Series X|S controller mapping for the launcher." },
            { LineKind::Code, "LB / RB          Previous / next tab" },
            { LineKind::Code, "A                Select" },
            { LineKind::Code, "B                Back" },
            { LineKind::Code, "X                Rescan" },
            { LineKind::Code, "Y                Browse folder" },
            { LineKind::Code, "View / Menu      Browser / Settings" },
            { LineKind::Code, "D-Pad / sticks   Navigate" },
            { LineKind::Muted, "The radial deadzone is applied by the launcher input layer." },
        } },
    };
    return chapters;
}

} // namespace xbox::ui
