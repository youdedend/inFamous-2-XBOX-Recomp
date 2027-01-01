#include "ui/ui_model.h"
#include "if2_sfo.h"

#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

namespace {
int failures = 0;
void Check(bool condition, const char* message) {
    if (!condition) { std::cerr << "FAIL: " << message << '\n'; ++failures; }
}
}

int main() {
    using namespace xbox::ui;
    Check(std::string(AppTitle()).find("INFAMOUS 2") != std::string::npos, "IF2 title");
    Check(If2TitleIdSupported("BCUS98125"), "US title ID");
    Check(If2TitleIdSupported("BCES01143"), "EU title ID");
    Check(If2TitleIdSupported("BCES01144"), "EU title ID 2");
    Check(!If2TitleIdSupported("BCUS98126"), "other game rejected");
    Check(If2Fields().size() == 13, "thirteen IF2 settings");
    Check(If2IniDefaults().size() == 13, "thirteen defaults");

    const std::string original = "# keep me\nIF2_FPS=30\nCUSTOM=value\n";
    const std::string merged = If2IniMerge(original, {{"IF2_FPS", "60"}, {"IF2_AA", "fxaa"}});
    Check(merged.find("# keep me\n") == 0, "comments preserved");
    Check(merged.find("CUSTOM=value\n") != std::string::npos, "unknown keys preserved");
    Check(merged.find("IF2_FPS=60\n") != std::string::npos, "existing key replaced");
    Check(merged.find("IF2_AA=fxaa\n") != std::string::npos, "missing key appended");
    Check(If2IniValues(merged).at("IF2_FPS") == "60", "merged value parsed");

    auto sfo = If2SfoCandidate("E:\\game\\PARAM.SFO", "BCUS98125");
    Check(sfo.verdict == EbootVerdict::ValidSfo, "supported SFO accepted");
    auto iso = If2IsoCandidate("E:\\BCUS98125.iso");
    Check(iso.verdict == EbootVerdict::ValidIso && iso.titleId == "BCUS98125", "ISO candidate");
    const auto unsupportedIso = If2IsoCandidate("E:\\BCUS98126.iso");
    Check(unsupportedIso.verdict == EbootVerdict::Unknown, "unsupported ISO is not a dry-run candidate");
    const auto unknownIso = If2IsoCandidate("E:\\game.iso");
    Check(unknownIso.verdict == EbootVerdict::Unknown, "unknown ISO title is not accepted");

    ScanResult scan;
    scan.candidates.push_back(sfo);
    ClassifyScan(scan);
    Check(scan.status == GameStatus::Ready && scan.titleId == "BCUS98125", "scan classification");
    sfo.storageRoot = "E:\\game";
    sfo.path = "E:\\game\\PS3_GAME\\PARAM.SFO";
    scan.candidates.clear();
    scan.candidates.push_back(sfo);
    ClassifyScan(scan);
    Check(scan.storageRoot == "E:\\game" && scan.discRoot == "E:\\game", "selected candidate keeps its storage root");
    Check(If2UpdatePathFor("E:\\game", "BCES01143") == "E:\\game\\hdd0\\game\\BCES01143", "title-specific update path");
    scan.candidates.clear();
    ClassifyScan(scan);
    Check(scan.status == GameStatus::NotFound && scan.titleId.empty(), "reclassification clears stale title");

    const uint8_t elf[20] = {0x7f, 'E', 'L', 'F', 2, 2, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 21};
    Check(ClassifyMagic(elf, sizeof elf) == EbootVerdict::ValidElf, "big-endian PPC64 ELF");
    const uint8_t self[4] = {'S', 'C', 'E', 0};
    Check(ClassifyMagic(self, sizeof self) == EbootVerdict::EncryptedSelf, "encrypted SELF");

    Check(NormalizeFolderPath("E:/game/") == "E:\\game", "path normalization");
    Check(ParentFolderPath("E:\\game\\PS3_GAME") == "E:\\game", "parent path");
    Check(DiscRootForCandidate("E:\\game\\PS3_GAME\\USRDIR\\EBOOT.elf") == "E:\\game", "disc layout root");
    Check(DiscRootForCandidate("E:\\game\\USRDIR\\EBOOT.elf") == "E:\\game", "flattened layout root");
    Check(DiscRootForCandidate("E:\\game\\PARAM.SFO") == "E:\\game", "SFO layout root");
    Check(ParseSavedGamePath("  E:\\game\r\n") == "E:\\game", "saved path parse");
    Check(ParseSavedGamePath("E:\\game\nBAD") == "E:\\game", "saved path ignores extra lines");
    const std::string saved = SerializeSavedGamePath("E:\\game\nBAD");
    Check(saved == "E:\\gameBAD\n", "saved path is one line");

    UiModel model;
    model.SetIf2File(If2IniDefaults());
    Check(model.Apply(Action::OpenSettings) == UiModel::Effect::None, "open settings navigation");
    Check(model.tab() == Tab::Settings && model.settingsColumn() == 1, "settings initial column");
    Check(model.Apply(Action::Back) == UiModel::Effect::None, "Back leaves value column");
    Check(model.settingsColumn() == 0, "Back reaches category column");
    model.Apply(Action::Back);
    Check(model.tab() == Tab::Play, "Back returns to Play");
    model.Apply(Action::OpenBrowser);
    Check(model.browserMode(), "browser opens");
    model.Apply(Action::Back);
    Check(!model.browserMode(), "Back closes browser");
    Check(model.SettingsRows().size() == (size_t)UiModel::kTotalSettingsRows, "settings row counts");
    Check(UiModel::kTotalSettingsRows == 17, "no unsupported settings rows");
    Check(GuideChapters().size() == 5, "five guide chapters");
    Check(HasArabicUtf8("مرحبا"), "Arabic UTF-8 detection");
    Check(IsRtlText("مرحبا") && !IsRtlText("inFAMOUS"), "RTL detection");
    Check(std::string(TextDirection(true)) == "rtl", "RTL direction");
    Check(StickToMask(0.10f, 0.10f, 24.0f) == 0, "radial deadzone rejects diagonal drift");
    Check(StickToMask(0.30f, 0.0f, 24.0f) == kBtnRight, "deadzone permits right direction");
    Check(StickToMask(0.20f, 0.20f, 30.0f) == 0, "radial deadzone uses distance");
    Check(StickToMask(0.30f, 0.30f, 30.0f) == kBtnRight, "dominant axis selects one direction");

    // Build a minimal SFO with one TITLE_ID index entry.
    std::vector<uint8_t> sfoBytes(0x80, 0);
    auto put32 = [&](size_t at, uint32_t value) {
        for (int i = 0; i < 4; ++i) sfoBytes[at + (size_t)i] = (uint8_t)(value >> (i * 8));
    };
    sfoBytes[0] = 0x00; sfoBytes[1] = 'P'; sfoBytes[2] = 'S'; sfoBytes[3] = 'F';
    put32(0x08, 0x40); put32(0x0c, 0x60); put32(0x10, 1);
    sfoBytes[0x14] = 0; sfoBytes[0x15] = 0;             // key offset
    put32(0x18, 9); put32(0x1c, 9); put32(0x20, 0); // length and value offset
    std::memcpy(sfoBytes.data() + 0x40, "TITLE_ID", 9);
    std::memcpy(sfoBytes.data() + 0x60, "BCUS98125", 10);
    Check(xbox::if2::If2ParseTitleId(sfoBytes.data(), sfoBytes.size()) == "BCUS98125", "SFO TITLE_ID parser");
    Check(ParseSfoTitleId(sfoBytes) == "BCUS98125", "shared UI SFO parser");
    auto badMagic = sfoBytes;
    badMagic[0] = 'F'; badMagic[1] = 'S'; badMagic[2] = 'P'; badMagic[3] = 0;
    Check(xbox::if2::If2ParseTitleId(badMagic.data(), badMagic.size()).empty(), "non-PSF magic rejected");
    put32(0x20, 0xFFFFFFF0u);
    Check(xbox::if2::If2ParseTitleId(sfoBytes.data(), sfoBytes.size()).empty(), "SFO malformed offset rejected");

    if (failures) { std::cerr << failures << " test(s) failed\n"; return EXIT_FAILURE; }
    std::cout << "IF2 UI model tests passed\n";
    return EXIT_SUCCESS;
}
