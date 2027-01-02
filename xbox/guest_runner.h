#pragma once
#include <cstdint>
#include <map>
#include <string>

struct If2GuestLaunchConfig {
    void* core_window = nullptr;        // IUnknown* from winrt::get_unknown(CoreWindow)
    uint32_t width = 1920;
    uint32_t height = 1080;
    std::string eboot_path;
    std::string disc_root;
    std::string storage_root;
    std::string hdd0_root;
    std::string hdd1_root;
    std::string iso_path;
    std::string local_state_root;
    std::string installed_location;
    std::map<std::string, std::string> settings;
};

// Returns true for full-lift / runtime-link builds, false for the public dry-run shell.
bool if2_guest_is_full_lift();

// Launches the guest (or runs the dry-run check in dry-run builds).
// Returns 0 on success; on failure writes a diagnostic to error_out.
int if2_guest_launch(If2GuestLaunchConfig const& cfg, std::string& error_out);

// Returns the number of lifted PPU functions linked into this binary.
uint64_t if2_guest_lifted_count();
