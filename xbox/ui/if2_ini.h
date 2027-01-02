// if2.ini (LocalState\if2.ini): platform-free settings and KEY=VALUE merge rules.
// The ten fields below are the Round 1 public settings contract.  The file is
// ASCII, without a BOM, with LF line endings; unknown lines are preserved.
#pragma once

#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace xbox {
namespace ui {

struct If2Option {
    std::string value;
    std::string label;
};

struct If2Field {
    std::string key;
    std::string label;
    std::string defaultValue;
    std::string note;
    bool live;
    std::vector<If2Option> options;
};

inline const std::vector<If2Field>& If2Fields() {
    static const std::vector<If2Field> fields = [] {
        std::vector<If2Field> f;
        f.push_back({"IF2_RES", "Internal Resolution", "1080p",
            "Render scale for the future UWP runtime. Round 1 records the preference without starting guest code.", true,
            {{"auto", "Auto"}, {"720p", "720p"}, {"1080p", "1080p (Default)"},
             {"1440p", "1440p"}, {"4k", "4K"}}});
        f.push_back({"IF2_FPS", "Frame Rate Target", "60",
            "Target frame rate for Round 2. The dry-run does not execute a game loop.", true,
            {{"30", "30 FPS"}, {"60", "60 FPS (Default)"}}});
        f.push_back({"IF2_VSYNC", "Vertical Sync", "1",
            "Present with vertical synchronization when the runtime is available.", true,
            {{"1", "ON (Default)"}, {"0", "OFF"}}});
        f.push_back({"IF2_ANISO", "Anisotropic Filtering", "auto",
            "Texture filtering preference for the future renderer.", true,
            {{"auto", "Auto (Default)"}, {"1", "1x"}, {"4", "4x"}, {"8", "8x"}, {"16", "16x"}}});
        f.push_back({"IF2_AA", "Anti-Aliasing", "off",
            "Anti-aliasing preference; no post-process is run by the dry-run.", true,
            {{"off", "Off (Default)"}, {"fxaa", "FXAA"}}});
        f.push_back({"IF2_SHARPEN", "Sharpening", "off",
            "Optional final-image sharpening preference for Round 2.", true,
            {{"off", "Off (Default)"}, {"low", "Low"}, {"medium", "Medium"}, {"high", "High"}}});
        f.push_back({"IF2_HUD", "Performance HUD", "1",
            "Controls the future runtime telemetry HUD. The launcher always keeps its own diagnostics.", true,
            {{"0", "OFF"}, {"1", "FPS Only (Default)"}, {"2", "Full Telemetry"}}});
        f.push_back({"IF2_LANGUAGE", "Game Language", "auto",
            "Requested game language. Auto keeps the disc default; it does not modify game files.", true,
            {{"auto", "Auto (Default)"}, {"en", "English"}, {"ar", "Arabic"},
             {"es", "Spanish"}, {"fr", "French"}, {"de", "German"}, {"it", "Italian"}, {"ja", "Japanese"}}});
        f.push_back({"IF2_LANGUAGE_EDITION", "Language Edition", "auto",
            "Preferred language edition for supported disc updates. Auto follows the disc metadata.", true,
            {{"auto", "Auto (Default)"}, {"europe", "Europe"}, {"us", "US"}}});
        f.push_back({"IF2_SAVE_STATES", "Save States", "1",
            "Allow save-state support in Round 2. Round 1 only persists this preference.", true,
            {{"1", "ON (Default)"}, {"0", "OFF"}}});
        f.push_back({"IF2_GLIGHT", "GPU Lighting", "1",
            "Run deferred lighting on the GPU (GLIGHT=1) or fall back to SPU lighting (GLIGHT=0).", true,
            {{"1", "ON (Default)"}, {"0", "OFF"}}});
        f.push_back({"IF2_TEX_PLACED", "Placed Textures", "1",
            "Use D3D12 placed texture resources (TEX_PLACED=1) or committed resources (TEX_PLACED=0).", true,
            {{"1", "ON (Default)"}, {"0", "OFF"}}});
        f.push_back({"IF2_SKIP_MOVIES", "Skip Intro/Cutscene Movies", "1",
            "Skip splash and cutscene BIK movies (movies/cutscene/v_*, splash_*).", true,
            {{"1", "ON (Default)"}, {"0", "OFF"}}});
        f.push_back({"IF2_LOD_QUALITY", "LOD Quality", "auto",
            "Level-of-detail quality tuning for Series S (auto/low/med/high).", true,
            {{"auto", "Auto (Default)"}, {"low", "Low"}, {"med", "Medium"}, {"high", "High"}}});
        return f;
    }();
    return fields;
}

inline std::map<std::string, std::string> If2IniDefaults() {
    std::map<std::string, std::string> values;
    for (const auto& field : If2Fields()) values[field.key] = field.defaultValue;
    return values;
}

inline std::string If2IniText() {
    std::string text = "# inFAMOUS 2 Recomp settings - LocalState\\if2.ini\n";
    for (const auto& field : If2Fields()) text += field.key + "=" + field.defaultValue + "\n";
    return text;
}

inline std::string If2Trim(std::string s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r')) a++;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r')) b--;
    return s.substr(a, b - a);
}

inline std::string If2LineKey(std::string const& line) {
    const std::string t = If2Trim(line);
    if (t.empty() || t[0] == '#' || t[0] == ';') return "";
    const size_t eq = t.find('=');
    if (eq == std::string::npos) return "";
    return If2Trim(t.substr(0, eq));
}

inline std::map<std::string, std::string> If2IniValues(std::string const& text) {
    std::map<std::string, std::string> out;
    size_t at = 0;
    while (at <= text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = text.substr(at, end - at);
        const std::string key = If2LineKey(line);
        if (!key.empty()) {
            const std::string t = If2Trim(line);
            out[key] = If2Trim(t.substr(t.find('=') + 1));
        }
        at = end + 1;
    }
    return out;
}

inline std::string If2IniMerge(std::string const& text,
                               std::map<std::string, std::string> const& updates) {
    std::string body = text;
    if (body.size() >= 3 && (unsigned char)body[0] == 0xEF &&
        (unsigned char)body[1] == 0xBB && (unsigned char)body[2] == 0xBF)
        body.erase(0, 3);
    std::string out;
    std::set<std::string> written;
    size_t at = 0;
    while (at < body.size()) {
        size_t end = body.find('\n', at);
        if (end == std::string::npos) end = body.size();
        std::string line = body.substr(at, end - at);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        const std::string key = If2LineKey(line);
        auto it = updates.find(key);
        if (!key.empty() && it != updates.end()) {
            out += key + "=" + it->second + "\n";
            written.insert(key);
        } else {
            out += line + "\n";
        }
        at = end + 1;
    }
    for (const auto& kv : updates)
        if (!written.count(kv.first)) out += kv.first + "=" + kv.second + "\n";
    return out;
}

inline int If2OptionIndex(If2Field const& f, std::string const& value) {
    for (size_t i = 0; i < f.options.size(); i++)
        if (f.options[i].value == value) return (int)i;
    return -1;
}

inline std::string If2OptionLabel(If2Field const& f, std::string const& value) {
    const int i = If2OptionIndex(f, value);
    return i >= 0 ? f.options[(size_t)i].label : value;
}

} // namespace ui
} // namespace xbox
