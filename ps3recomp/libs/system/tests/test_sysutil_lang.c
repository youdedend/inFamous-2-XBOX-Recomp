/*
 * ps3recomp - the system language (libs/system/cellSysutil.c): the PS3
 * language keys, the Windows UI language -> PS3 language map, the auto pick
 * against a title's offered list, and what GetSystemParamInt(LANG) returns for
 * a title's "language" row in the settings store (libs/system/options.c).
 *
 * From external/ps3recomp (Windows):
 *   clang-cl /nologo /W3 -D_CRT_SECURE_NO_WARNINGS -I include -I libs/system -I libs/video -I libs/input
 *     libs/system/tests/test_sysutil_lang.c libs/system/options.c /Fe:T/tsl.exe
 *   T/tsl.exe
 * The test includes cellSysutil.c itself (its other entry points are stubbed
 * below), and starts itself again with IF2_LANGUAGE-style env locks for the
 * cases that need a fresh store.
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- what cellSysutil.c needs from the rest of the runtime ---- */
uint8_t* vm_base;
static uint8_t s_mem[0x1000];
static uint32_t s_last_w32;
void vm_write8(uint64_t addr, uint8_t v) { s_mem[addr & 0xFFF] = v; }
void vm_write32(uint64_t addr, uint32_t v) { (void)addr; s_last_w32 = v; }
void cellMsgDialog_tick(void) {}
const char* cellGame_get_title_id(void) { return "TEST00000"; }
void cellPad_host_intercept(int on, int report_flag) { (void)on; (void)report_flag; }   /* options.c */
int  cellPad_host_intercepted(void) { return 0; }

#include "../cellSysutil.c"

static int g_fail, g_checks;
#define CHECK(c) do { g_checks++; if (!(c)) { g_fail++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)

static const opt_def kRow = {
    "language", "system_language|lang", "options", "system", "System", "Language", "Language", "test",
    OPT_ENUM, OPT_RESTART, "auto|english_us|french|spanish|portuguese",
    "Auto|English|French|Spanish|Portuguese", 0, 0, 0, "auto", "TSL_LANGUAGE", NULL,
    { NULL, NULL, NULL, NULL, NULL }, 0, "cellSysutil", NULL };

static int child(const char* mode)
{
    if (!strcmp(mode, "norow")) {
        CHECK(cellSysutil_system_language() == CELL_SYSUTIL_LANG_ENGLISH_US);
    } else if (!strcmp(mode, "spanish")) {           /* TSL_LANGUAGE=spanish */
        CHECK(opt_register(&kRow) >= 0);
        CHECK(cellSysutilGetSystemParamInt(CELL_SYSUTIL_SYSTEMPARAM_ID_LANG, 0x100) == CELL_OK);
        CHECK(s_last_w32 == CELL_SYSUTIL_LANG_SPANISH);
        /* resolved once: a later change of the row does not reach the title (a PS3 cannot change it mid-game) */
        CHECK(opt_set(opt_find("language"), "french") == OPT_SET_REFUSED);   /* env-locked anyway */
        CHECK(cellSysutil_system_language() == CELL_SYSUTIL_LANG_SPANISH);
    } else if (!strcmp(mode, "russian")) {           /* TSL_LANGUAGE=russian: not one of the row's values */
        CHECK(opt_register(&kRow) >= 0);
        CHECK(cellSysutil_system_language() == CELL_SYSUTIL_LANG_ENGLISH_US);
    } else if (!strcmp(mode, "auto")) {              /* no env: the default auto, this machine's UI language */
        CHECK(opt_register(&kRow) >= 0);
        const s32 got = cellSysutil_system_language();
        CHECK(got == cellSysutil_lang_auto(GetUserDefaultUILanguage(), kRow.values));
        CHECK(got == CELL_SYSUTIL_LANG_ENGLISH_US || got == CELL_SYSUTIL_LANG_FRENCH ||
              got == CELL_SYSUTIL_LANG_SPANISH || got == CELL_SYSUTIL_LANG_PORTUGUESE_PT);
    }
    printf("child %s: %d checks, %d failed\n", mode, g_checks, g_fail);
    return g_fail ? 1 : 0;
}

static int run_child(const char* self, const char* mode, const char* env)
{
    char cmd[2048];
    _putenv_s("TSL_LANGUAGE", env ? env : "");
    snprintf(cmd, sizeof cmd, "\"\"%s\" --child %s\"", self, mode);
    return system(cmd);
}

int main(int argc, char** argv)
{
    vm_base = s_mem;
    _putenv_s("OPTIONS_CONFIG", "none");
    if (argc > 2 && !strcmp(argv[1], "--child")) return child(argv[2]);

    /* keys: index = CELL_SYSUTIL_LANG_*, round trip, out of range */
    for (s32 i = 0; i < CELL_SYSUTIL_LANG_COUNT; i++) CHECK(cellSysutil_lang_from_key(cellSysutil_lang_key(i)) == i);
    CHECK(!strcmp(cellSysutil_lang_key(CELL_SYSUTIL_LANG_RUSSIAN), "russian"));
    CHECK(!strcmp(cellSysutil_lang_key(CELL_SYSUTIL_LANG_ENGLISH_GB), "english_uk"));
    CHECK(!strcmp(cellSysutil_lang_key(CELL_SYSUTIL_LANG_PORTUGUESE_BR), "portuguese_br"));
    CHECK(cellSysutil_lang_key(-1) == NULL && cellSysutil_lang_key(CELL_SYSUTIL_LANG_COUNT) == NULL);
    CHECK(cellSysutil_lang_from_key("klingon") == -1 && cellSysutil_lang_from_key(NULL) == -1);

    /* Windows LANGIDs */
    CHECK(cellSysutil_lang_from_windows(0x0409) == CELL_SYSUTIL_LANG_ENGLISH_US);
    CHECK(cellSysutil_lang_from_windows(0x1009) == CELL_SYSUTIL_LANG_ENGLISH_US);   /* en-CA */
    CHECK(cellSysutil_lang_from_windows(0x0809) == CELL_SYSUTIL_LANG_ENGLISH_GB);
    CHECK(cellSysutil_lang_from_windows(0x0C09) == CELL_SYSUTIL_LANG_ENGLISH_GB);   /* en-AU */
    CHECK(cellSysutil_lang_from_windows(0x0419) == CELL_SYSUTIL_LANG_RUSSIAN);
    CHECK(cellSysutil_lang_from_windows(0x040C) == CELL_SYSUTIL_LANG_FRENCH);
    CHECK(cellSysutil_lang_from_windows(0x0C0C) == CELL_SYSUTIL_LANG_FRENCH);       /* fr-CA */
    CHECK(cellSysutil_lang_from_windows(0x080A) == CELL_SYSUTIL_LANG_SPANISH);      /* es-MX */
    CHECK(cellSysutil_lang_from_windows(0x0C0A) == CELL_SYSUTIL_LANG_SPANISH);
    CHECK(cellSysutil_lang_from_windows(0x0416) == CELL_SYSUTIL_LANG_PORTUGUESE_BR);
    CHECK(cellSysutil_lang_from_windows(0x0816) == CELL_SYSUTIL_LANG_PORTUGUESE_PT);
    CHECK(cellSysutil_lang_from_windows(0x0411) == CELL_SYSUTIL_LANG_JAPANESE);
    CHECK(cellSysutil_lang_from_windows(0x0412) == CELL_SYSUTIL_LANG_KOREAN);
    CHECK(cellSysutil_lang_from_windows(0x0404) == CELL_SYSUTIL_LANG_CHINESE_T);
    CHECK(cellSysutil_lang_from_windows(0x0C04) == CELL_SYSUTIL_LANG_CHINESE_T);    /* zh-HK */
    CHECK(cellSysutil_lang_from_windows(0x0804) == CELL_SYSUTIL_LANG_CHINESE_S);
    CHECK(cellSysutil_lang_from_windows(0x0407) == CELL_SYSUTIL_LANG_GERMAN);
    CHECK(cellSysutil_lang_from_windows(0x0410) == CELL_SYSUTIL_LANG_ITALIAN);
    CHECK(cellSysutil_lang_from_windows(0x0413) == CELL_SYSUTIL_LANG_DUTCH);
    CHECK(cellSysutil_lang_from_windows(0x0415) == CELL_SYSUTIL_LANG_POLISH);
    CHECK(cellSysutil_lang_from_windows(0x041F) == CELL_SYSUTIL_LANG_TURKISH);
    CHECK(cellSysutil_lang_from_windows(0x041D) == CELL_SYSUTIL_LANG_SWEDISH);
    CHECK(cellSysutil_lang_from_windows(0x0414) == CELL_SYSUTIL_LANG_NORWEGIAN);    /* nb-NO */
    CHECK(cellSysutil_lang_from_windows(0x0814) == CELL_SYSUTIL_LANG_NORWEGIAN);    /* nn-NO */
    CHECK(cellSysutil_lang_from_windows(0x0406) == CELL_SYSUTIL_LANG_DANISH);
    CHECK(cellSysutil_lang_from_windows(0x040B) == CELL_SYSUTIL_LANG_FINNISH);
    CHECK(cellSysutil_lang_from_windows(0x0422) == -1);                             /* Ukrainian: no PS3 language */
    CHECK(cellSysutil_lang_from_windows(0) == -1);

    /* auto against inFamous 2's list */
    const char* const v = kRow.values;
    CHECK(cellSysutil_lang_auto(0x0409, v) == CELL_SYSUTIL_LANG_ENGLISH_US);
    CHECK(cellSysutil_lang_auto(0x0809, v) == CELL_SYSUTIL_LANG_ENGLISH_US);   /* UK -> the US sibling */
    CHECK(cellSysutil_lang_auto(0x040C, v) == CELL_SYSUTIL_LANG_FRENCH);
    CHECK(cellSysutil_lang_auto(0x080A, v) == CELL_SYSUTIL_LANG_SPANISH);
    CHECK(cellSysutil_lang_auto(0x0416, v) == CELL_SYSUTIL_LANG_PORTUGUESE_PT); /* pt-BR -> Portuguese (the game: brazilian) */
    CHECK(cellSysutil_lang_auto(0x0816, v) == CELL_SYSUTIL_LANG_PORTUGUESE_PT);
    CHECK(cellSysutil_lang_auto(0x0419, v) == CELL_SYSUTIL_LANG_ENGLISH_US);   /* not offered */
    CHECK(cellSysutil_lang_auto(0x0411, v) == CELL_SYSUTIL_LANG_ENGLISH_US);
    CHECK(cellSysutil_lang_auto(0x0422, v) == CELL_SYSUTIL_LANG_ENGLISH_US);   /* no PS3 language */
    CHECK(cellSysutil_lang_auto(0x0409, NULL) == CELL_SYSUTIL_LANG_ENGLISH_US);
    /* inFamous 2 with language_edition = europe (src/infamous2_hooks.cpp kLanguageEU) */
    const char* const eu = "auto|english_uk|french|italian|german|spanish|dutch|polish|portuguese|russian";
    CHECK(cellSysutil_lang_auto(0x0419, eu) == CELL_SYSUTIL_LANG_RUSSIAN);
    CHECK(cellSysutil_lang_auto(0x0409, eu) == CELL_SYSUTIL_LANG_ENGLISH_GB);   /* US English -> the UK sibling */
    CHECK(cellSysutil_lang_auto(0x0809, eu) == CELL_SYSUTIL_LANG_ENGLISH_GB);
    CHECK(cellSysutil_lang_auto(0x0407, eu) == CELL_SYSUTIL_LANG_GERMAN);
    CHECK(cellSysutil_lang_auto(0x0410, eu) == CELL_SYSUTIL_LANG_ITALIAN);
    CHECK(cellSysutil_lang_auto(0x0415, eu) == CELL_SYSUTIL_LANG_POLISH);
    CHECK(cellSysutil_lang_auto(0x0413, eu) == CELL_SYSUTIL_LANG_DUTCH);
    CHECK(cellSysutil_lang_auto(0x0C0A, eu) == CELL_SYSUTIL_LANG_SPANISH);
    CHECK(cellSysutil_lang_auto(0x0416, eu) == CELL_SYSUTIL_LANG_PORTUGUESE_PT); /* pt-BR -> Portuguese */
    CHECK(cellSysutil_lang_auto(0x041F, eu) == CELL_SYSUTIL_LANG_ENGLISH_US);   /* Turkish: not in the list */
    CHECK(cellSysutil_lang_auto(0x0411, eu) == CELL_SYSUTIL_LANG_ENGLISH_US);
    /* a title that offers every language takes them as they are; one offering only Chinese S gets it for T */
    CHECK(cellSysutil_lang_auto(0x0419, "auto|russian|english_us") == CELL_SYSUTIL_LANG_RUSSIAN);
    CHECK(cellSysutil_lang_auto(0x0809, "auto|english_uk|english_us") == CELL_SYSUTIL_LANG_ENGLISH_GB);
    CHECK(cellSysutil_lang_auto(0x0404, "auto|chinese_s") == CELL_SYSUTIL_LANG_CHINESE_S);
    CHECK(cellSysutil_lang_auto(0x0816, "auto|portuguese_br") == CELL_SYSUTIL_LANG_PORTUGUESE_BR);
    /* whole words only: "portuguese" is not "portuguese_br" */
    CHECK(cellSysutil_lang_auto(0x0416, "auto|portuguese_brx") == CELL_SYSUTIL_LANG_ENGLISH_US);

    /* the store row, each in a fresh process */
    CHECK(run_child(argv[0], "norow", NULL) == 0);
    CHECK(run_child(argv[0], "spanish", "spanish") == 0);
    CHECK(run_child(argv[0], "russian", "russian") == 0);
    CHECK(run_child(argv[0], "auto", NULL) == 0);

    printf("test_sysutil_lang: %d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
