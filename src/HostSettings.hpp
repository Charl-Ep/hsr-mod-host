#pragma once
#include <filesystem>
#include <set>
#include <string>
#include <vector>

namespace hksr::modhost {

struct HostSettings {
    int schema = 1;
    bool auto_check_updates = true;
    bool show_login_badge = true;
    std::string channel = "stable";
    // Ordered list of manifest URLs (each tried in order with short timeout; Ed25519 signature required).
    std::vector<std::string> manifest_urls;
    // Optional hex-encoded 32-byte Ed25519 public key override (empty uses built-in release public key).
    std::string public_key_hex;
    // Mod IDs disabled by user in host UI (takes effect on next launch).
    std::set<std::string> disabled_mods;
    // Additional scan roots beyond default (.. and ./plugins).
    std::vector<std::string> extra_scan_dirs;
};

HostSettings DefaultHostSettings();
HostSettings LoadHostSettings(const std::filesystem::path& path, std::string* out_error = nullptr) noexcept;
bool SaveHostSettings(const std::filesystem::path& path, const HostSettings& settings, std::string* out_error = nullptr) noexcept;

} // namespace hksr::modhost
