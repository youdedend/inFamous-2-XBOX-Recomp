// One-way CoreWindow full-lift guest runner for Xbox UWP.
// Hands CoreWindow to the RSX D3D12 backend, publishes validated VFS/PRX roots,
// redirects stdout/stderr to LocalState\if2_runtime.log, and starts ps3_app_main
// on a dedicated guest worker thread.

#include "guest_runner.h"
#include "if2_boot_log.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include "ppu_recomp.h"

#include <cstdio>
#include <cstdlib>
#include <io.h>
#include <string>
#include <thread>
#include <vector>

extern "C" {
void rsx_d3d12_backend_set_core_window(void* core_window);
int ps3_app_main(int argc, char** argv);
}

bool if2_guest_is_full_lift() {
    return true;
}

uint64_t if2_guest_lifted_count() {
    return function_table_count;
}

static std::string JoinWinPath(std::string const& base, const char* leaf) {
    if (base.empty()) return leaf ? std::string(leaf) : std::string();
    if (base.back() == '\\' || base.back() == '/') return base + leaf;
    return base + "\\" + leaf;
}

static void SetEnvDefault(const char* name, const char* value) {
    const char* existing = std::getenv(name);
    if (!existing || !*existing) {
        _putenv_s(name, value);
    }
}

static void ApplyIf2Settings(std::map<std::string, std::string> const& settings) {
    auto get = [&](const char* key) -> std::string {
        auto it = settings.find(key);
        return (it != settings.end()) ? it->second : std::string();
    };
    const std::string fps = get("IF2_FPS");
    if (fps == "30") _putenv_s("FPS_CAP", "30");
    else if (fps == "60" || fps == "uncapped") {
        _putenv_s("FPS_CAP", "60");
        _putenv_s("FRAME_LIMIT", "off");
    }
    SetEnvDefault("FRAME_LIMIT", "off");

    const std::string vsync = get("IF2_VSYNC");
    if (vsync == "0") _putenv_s("PRESENT_SYNC", "0");
    else if (vsync == "1") _putenv_s("PRESENT_SYNC", "1");

    const std::string aniso = get("IF2_ANISO");
    if (aniso == "auto" || aniso == "1") _putenv_s("TEX_AF", "game");
    else if (aniso == "4" || aniso == "8" || aniso == "16") _putenv_s("TEX_AF", aniso.c_str());

    const std::string aa = get("IF2_AA");
    if (!aa.empty()) _putenv_s("GFX_AA", (aa == "fxaa") ? "fast" : "off");

    const std::string sharpen = get("IF2_SHARPEN");
    if (sharpen == "low") _putenv_s("GFX_SHARPEN", "20");
    else if (sharpen == "medium") _putenv_s("GFX_SHARPEN", "45");
    else if (sharpen == "high") _putenv_s("GFX_SHARPEN", "75");
    else if (!sharpen.empty()) _putenv_s("GFX_SHARPEN", "0");

    const std::string res = get("IF2_RES");
    if (res == "1440p") _putenv_s("RES_SCALE", "2");
    else if (res == "4k") _putenv_s("RES_SCALE", "3");
    /* Leave RES_SCALE unset for 720p/default to avoid RES_SCALE=0 warning. */

    const std::string ss = get("IF2_SAVE_STATES");
    if (ss == "0") _putenv_s("SAVESTATES", "0");
    else if (ss == "1") _putenv_s("SAVESTATES", "1");

    const std::string glight = get("IF2_GLIGHT");
    if (glight == "0" || glight == "1") _putenv_s("GLIGHT", glight.c_str());

    const std::string texPlaced = get("IF2_TEX_PLACED");
    if (texPlaced == "0" || texPlaced == "1") _putenv_s("TEX_PLACED", texPlaced.c_str());

    const std::string skipMovies = get("IF2_SKIP_MOVIES");
    if (skipMovies == "0" || skipMovies == "1") _putenv_s("IF2_SKIP_MOVIES", skipMovies.c_str());
    const char* curSkip = std::getenv("IF2_SKIP_MOVIES");
    if (!curSkip || std::strcmp(curSkip, "0") != 0) {
        SetEnvDefault("MOVIE_SKIP", "movies/cutscene/v_,movies/cutscene/splash_");
    }

    const std::string hud = get("IF2_HUD");
    if (hud == "0") _putenv_s("UWP_SHOW_FPS", "0");
    else if (hud == "1" || hud == "2") _putenv_s("UWP_SHOW_FPS", "1");

    const std::string lodQuality = get("IF2_LOD_QUALITY");
    if (lodQuality == "auto" || lodQuality == "low" || lodQuality == "med" || lodQuality == "high") {
        _putenv_s("IF2_LOD_QUALITY", lodQuality.c_str());
    }
}

int if2_guest_launch(If2GuestLaunchConfig const& cfg, std::string& error_out) {
    if (!cfg.core_window) {
        error_out = "CoreWindow handle is null";
        return 1;
    }

    // Hand the shell's CoreWindow IUnknown* to the RSX D3D12 backend before
    // starting the guest thread.
    rsx_d3d12_backend_set_core_window(cfg.core_window);

    // Publish packaged PRX directory (<InstalledLocation>\prx).
    if (!cfg.installed_location.empty()) {
        const std::string prxDir = JoinWinPath(cfg.installed_location, "prx");
        _putenv_s("IF2_PRX_DIR", prxDir.c_str());
    }

    // Ensure validated storage roots are published in the process environment.
    if (!cfg.disc_root.empty()) _putenv_s("PS3_VFS_ROOT", cfg.disc_root.c_str());
    if (!cfg.hdd0_root.empty()) _putenv_s("PS3_HDD0_ROOT", cfg.hdd0_root.c_str());
    if (!cfg.hdd1_root.empty()) _putenv_s("PS3_HDD1_ROOT", cfg.hdd1_root.c_str());
    _putenv_s("PS3_ISO_PATH", cfg.iso_path.c_str());

    // Play-mode defaults (matches desktop play_mode_setup(), only when unset).
    SetEnvDefault("PS3_TITLE", "inFamous 2");
    SetEnvDefault("SPU_DMA_REPEAT_LIMIT", "100000000");
    SetEnvDefault("SPU_INTERP_UNLIFTED", "1");
    SetEnvDefault("PS3_VERBOSE", "0");
    SetEnvDefault("PS3_NULL_READ_MAX", "400");
    SetEnvDefault("PS3_NULL_READ_STACK", "40");
    SetEnvDefault("D3D12_DRED", "0");
    SetEnvDefault("FPS_LOG", "1");
    SetEnvDefault("GLIGHT", "1");
    SetEnvDefault("GLIGHT_AO", "1");
    SetEnvDefault("GLIGHT_GBUF_GPU", "1");
    SetEnvDefault("IF2_SKIP_MOVIES", "1");
    if (!cfg.local_state_root.empty()) {
        _putenv_s("IF2_LOCAL_STATE_ROOT", cfg.local_state_root.c_str());
        const std::string shaderCache = JoinWinPath(cfg.local_state_root, "shadercache");
        const std::string optionsIni = JoinWinPath(cfg.local_state_root, "options.ini");
        SetEnvDefault("SHADER_CACHE_DIR", shaderCache.c_str());
        SetEnvDefault("OPTIONS_CONFIG", optionsIni.c_str());

        const std::string runtimeLog = JoinWinPath(cfg.local_state_root, "if2_runtime.log");
        if (std::freopen(runtimeLog.c_str(), "w", stdout)) {
            std::setvbuf(stdout, nullptr, _IONBF, 0);
        }
        const std::string stderrLog = JoinWinPath(cfg.local_state_root, "if2_stderr.log");
        if (std::freopen(stderrLog.c_str(), "w", stderr)) {
            std::setvbuf(stderr, nullptr, _IOFBF, 8192);
        }
    }

    // Apply launcher if2.ini settings before ps3_app_main starts.
    ApplyIf2Settings(cfg.settings);

    {
        char msg[512];
        std::snprintf(msg, sizeof(msg),
                      "full_lift_guest: handing CoreWindow (%ux%u) to ps3_app_main (eboot=%s)",
                      cfg.width, cfg.height,
                      cfg.eboot_path.empty() ? "(default)" : cfg.eboot_path.c_str());
        if2_boot_log_write(msg);
    }

    const std::string ebootCopy = cfg.eboot_path;
    try {
        std::thread worker([ebootCopy]() {
            /* Keep PPU main at THREAD_PRIORITY_NORMAL (same as SPU workers) so
             * it never starves SPU lock holders on 4-core Xbox Series S. */
            std::string arg0 = "InFamous2Recomp";
            std::string arg1 = ebootCopy;
            std::vector<char*> argv;
            argv.push_back(arg0.data());
            if (!arg1.empty()) argv.push_back(arg1.data());
            argv.push_back(nullptr);
            const int rc = ps3_app_main((int)argv.size() - 1, argv.data());
            char msg[128];
            std::snprintf(msg, sizeof(msg), "full_lift_guest: ps3_app_main exited with code %d", rc);
            if2_boot_log_write(msg);
        });
        // One-way handoff: the guest owns CoreWindow until the user closes the
        // app via Xbox Guide.
        worker.detach();
    } catch (std::exception const& e) {
        error_out = std::string("failed to start guest worker thread: ") + e.what();
        return 2;
    } catch (...) {
        error_out = "failed to start guest worker thread";
        return 2;
    }

    return 0;
}
