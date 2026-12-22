#pragma once
#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace hksr::modhost {

struct ModUpdateSource {
    std::vector<std::string> manifest_urls;
    std::string public_key_hex; // Optional 64-char hex Ed25519 pubkey; empty => unsigned HTTPS mode
    bool has_update_config = false;
};

struct ModDescriptor {
    int schema = 1;
    std::string id;
    std::string name;
    std::string version;
    std::string entry_dll;
    int load_order = 100;
    std::string req_modhost;
    std::string req_hksr_api;
    std::vector<std::string> preserve_paths;
    ModUpdateSource update;
    std::filesystem::path mod_dir;
    std::filesystem::path manifest_path;
};

struct ApiDescriptor {
    std::string version;
    std::string display_version;
    std::string game_version;
    ModUpdateSource update;
    std::filesystem::path dll_path;
    bool present = false;
};

struct DiscoveryResult {
    std::vector<ModDescriptor> mods; // sorted by (load_order, id), deduplicated by id (newer version kept)
    std::vector<std::string> warnings;
};

// Reads api-manifest.json (or sdk-package.json fallback) beside Hksr.Api.dll in host_dir.
ApiDescriptor ReadApiDescriptor(const std::filesystem::path& host_dir) noexcept;

// Reads game_version from <game_dir>/config.ini (empty string if missing/unreadable).
std::string ReadInstalledGameVersion(const std::filesystem::path& game_dir) noexcept;

// Shallow 1-level scan of immediate child directories of each scan root for "hksr-mod.json".
// Skips directories whose name starts with "DISABLED" (case-insensitive) and deduplicates by id.
DiscoveryResult DiscoverMods(const std::vector<std::filesystem::path>& scan_roots) noexcept;

// Parses a single hksr-mod.json file. Returns false and sets error on invalid schema/fields.
bool ParseModDescriptorFile(const std::filesystem::path& manifest_path, ModDescriptor& out, std::string& error) noexcept;

} // namespace hksr::modhost
