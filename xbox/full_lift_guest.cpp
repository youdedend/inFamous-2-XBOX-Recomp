// One-way CoreWindow full-lift guest runner for Xbox UWP.
// Hands CoreWindow to the RSX D3D12 backend, publishes validated VFS/PRX roots,
// redirects stdout/stderr to LocalState\if2_runtime.log, and starts ps3_app_main
// on a dedicated guest worker thread.

#include "guest_runner.h"
#include "if2_boot_log.h"
#include "ppu_recomp.h"

#include <cstdio>
#include <cstdlib>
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
    if (!cfg.local_state_root.empty()) {
        _putenv_s("IF2_LOCAL_STATE_ROOT", cfg.local_state_root.c_str());
        const std::string runtimeLog = JoinWinPath(cfg.local_state_root, "if2_runtime.log");
        if (std::freopen(runtimeLog.c_str(), "w", stdout)) {
            std::setvbuf(stdout, nullptr, _IONBF, 0);
        }
        if (std::freopen(runtimeLog.c_str(), "a", stderr)) {
            std::setvbuf(stderr, nullptr, _IONBF, 0);
        }
    }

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
