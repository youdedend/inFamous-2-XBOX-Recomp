// ui_l10n.h -- small, auditable EN/AR launcher catalog.
// Arabic is rendered with Amiri (or the bundled Noto fallback), RTL reading
// direction, and extra line headroom by ui_d3d12.cpp. Paths and logs stay LTR.
#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace xbox {
namespace ui {
namespace detail {

inline const std::map<std::string, std::string>& ArabicTable() {
    static const std::map<std::string, std::string> table = {
        {"INFAMOUS 2 RECOMP", "إينفيموس 2 إعادة الترجمة"},
        {"INFAMOUS 2 RECOMP — FOR XBOX SERIES X|S", "إينفيموس 2 إعادة الترجمة — لأجهزة Xbox Series X|S"},
        {"For Xbox Series X|S", "لأجهزة Xbox Series X|S"},
        {"Play", "اللعب"},
        {"Settings", "الإعدادات"},
        {"System & Guide", "النظام والدليل"},
        {"View Game File Guide", "عرض دليل ملفات اللعبة"},
        {"Run Hardware Dry-Run", "تشغيل فحص الخادم المبدئي"},
        {"Launch inFAMOUS 2", "تشغيل إينفيموس 2"},
        {"DRY-RUN READY", "الفحص المبدئي جاهز"},
        {"GAME / ISO REQUIRED", "المجلد أو صورة ISO مطلوب"},
        {"Browse USB & Select Game Folder", "تصفح USB واختر مجلد اللعبة"},
        {"Storage Discovery", "اكتشاف التخزين"},
        {"Rescan", "إعادة الفحص"},
        {"IF2 Preference Snapshot", "ملخص تفضيلات IF2"},
        {"Categories", "التصنيفات"},
        {"Inspector", "المفتش"},
        {"Graphics & Performance", "الرسومات والأداء"},
        {"Storage & Startup", "التخزين والبدء"},
        {"Internal Resolution", "الدقة الداخلية"},
        {"Frame Rate Target", "معدل الإطارات المستهدف"},
        {"Vertical Sync", "المزامنة الرأسية"},
        {"Anisotropic Filtering", "التصفية غير متجانسة الاتجاه"},
        {"Anti-Aliasing", "مضاد للتسنن"},
        {"Sharpening", "الحدة"},
        {"Performance HUD", "واجهة أداء"},
        {"Game Preferences", "تفضيلات اللعبة"},
        {"Controller", "المتحكم"},
        {"Game Language", "لغة اللعبة"},
        {"Language Edition", "إصدار اللغة"},
        {"Save States", "حالات الحفظ"},
        {"Stick Deadzone", "المنطقة الميتة للعصا"},
        {"Game Folder", "مجلد اللعبة"},
        {"Reset Saved Folder", "إعادة تعيين المجلد"},
        {"Launcher Language", "لغة الواجهة"},
        {"Diagnostics & Logs", "التشخيص وسجلات"},
        {"1. Game Files", "1. ملفات اللعبة"},
        {"2. Update & Runtime", "2. التحديث والتشغيل"},
        {"3. USB & Storage", "3. USB والتخزين"},
        {"4. Dev Mode & Dry-Run", "4. وضع المطور والفحص المبدئي"},
        {"5. Controller Map", "5. خريطة المتحكم"},
        {"Hardware Telemetry", "قياسات العتاد"},
        {"Diagnostic Controls", "أدوات التشخيص"},
        {"Live Boot Log (if2_boot.log)", "سجل الإطلاق المباشر (if2_boot.log)"},
        {"OPEN", "فتح"},
        {"UNAVAILABLE", "غير متاح"},
        {"Auto", "تلقائي"},
        {"ON", "مفعّل"},
        {"OFF", "متوقف"},
        {"English", "الإنجليزية"},
        {"العربية", "العربية"},
    };
    return table;
}

} // namespace detail

inline bool HasTranslation(std::string const& en) {
    return detail::ArabicTable().find(en) != detail::ArabicTable().end();
}

inline std::string Tr(std::string const& en, bool ar) {
    if (!ar) return en;
    const auto& table = detail::ArabicTable();
    const auto it = table.find(en);
    return it == table.end() ? en : it->second;
}

// Decode enough UTF-8 to identify Arabic presentation and base blocks. This is
// intentionally local and allocation-free; invalid bytes are ignored.
inline bool HasArabicUtf8(std::string const& text) {
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = (unsigned char)text[i];
        uint32_t cp = 0;
        size_t n = 1;
        if (c < 0x80) { ++i; continue; }
        if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
        else { ++i; continue; }
        if (i + n > text.size()) break;
        for (size_t j = 1; j < n; ++j) cp = (cp << 6) | ((unsigned char)text[i + j] & 0x3F);
        const bool arabic = (cp >= 0x0600 && cp <= 0x06FF) || (cp >= 0x0750 && cp <= 0x077F) ||
                            (cp >= 0x08A0 && cp <= 0x08FF) || (cp >= 0xFB50 && cp <= 0xFDFF) ||
                            (cp >= 0xFE70 && cp <= 0xFEFF);
        if (arabic) return true;
        i += n;
    }
    return false;
}

inline bool IsRtlText(std::string const& text) { return HasArabicUtf8(text); }
inline const char* TextDirection(bool arabic) { return arabic ? "rtl" : "ltr"; }

inline std::string AppModeBannerDetail(uint64_t limitMiB, bool ar) {
    const std::string n = std::to_string((unsigned long long)limitMiB);
    if (ar) {
        return "وضع التطبيق: حد الذاكرة " + n + " ميجا بايت (أقل من 2048). " +
               "View Details → App Type → Game instructions / عرض التفاصيل ← نوع التطبيق ← تعليمات اللعبة.";
    }
    return "App Mode memory limit " + n + " MiB (< 2048 MiB). View Details → App Type → Game instructions.";
}

} // namespace ui
} // namespace xbox
