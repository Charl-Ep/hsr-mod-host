#pragma once
#include "CryptoVerify.hpp"
#include "ModDiscovery.hpp"
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace hksr::modhost {

struct RemotePackageInfo {
    std::string id;
    std::string version;
    std::string game_version;
    std::string req_modhost;
    std::string req_hksr_api;
    std::string sha256_hex;
    std::uint64_t size_bytes = 0;
    std::string relative_url;
    std::vector<std::string> urls;
    std::string changelog;
};

struct RemoteManifest {
    int schema = 1;
    std::string channel;
    std::string generated_at;
    std::string supported_game_version;
    std::vector<std::string> mirrors;
    std::map<std::string, RemotePackageInfo> packages;
};

struct UpdateCandidate {
    std::string id;
    std::string display_name;
    std::string current_version;
    std::string target_version;
    std::string changelog;
    std::filesystem::path target_dir;
    std::vector<std::string> preserve_paths;
    RemotePackageInfo remote;
    std::vector<std::string> download_mirrors; // Preferred-order mirrors from this package's own feed
    std::string source_host;                   // Winning mirror host for UI/log display
    bool signature_verified = true;            // true = Ed25519 verified; false = unsigned feed
};

// Deduplicated update feed group shared by all packages declaring identical (manifest_urls, public_key_hex).
struct ResolvedFeedGroup {
    std::string key;
    ModUpdateSource source;
    std::set<std::string> allowed_package_ids;
};

// Verified/fetched feed bound strictly to one package_id (prevents cross-feed spoofing).
struct PackageFeedResult {
    RemoteManifest manifest;
    std::string source_used;
    bool signature_verified = false;
};

// Deletes unlocked *.old.* files from dir (non-recursive). Returns count removed.
std::size_t CleanupOldBackupFiles(const std::filesystem::path& dir) noexcept;

// Parses a manifest JSON document without signature verification.
bool ParseManifestJson(const std::string& manifest_bytes,
                       RemoteManifest& out_manifest,
                       std::string& out_error) noexcept;

// Parses and verifies a signed manifest (manifest_bytes must pass Ed25519 verification against pubkey).
bool VerifyAndParseManifest(const std::string& manifest_bytes,
                            const std::string& sig_bytes_or_hex,
                            const Ed25519PublicKey& pubkey,
                            RemoteManifest& out_manifest,
                            std::string& out_error) noexcept;

// Extracts lowercase host from http(s)://host[:port]/... (empty for local file:/// URLs).
std::string ExtractUrlHost(const std::string& url);

// Joins mirror base URL and relative filename (appends /download for SourceForge file URLs).
std::string JoinMirrorUrl(const std::string& mirror_base, const std::string& relative_url);

// Reorders mirrors so those matching preferred_source_url's host come first, preserving fallback order.
std::vector<std::string> OrderMirrorsByPreferredSource(const std::vector<std::string>& mirrors,
                                                       const std::string& preferred_source_url);

// Fetches manifest.json (and manifest.json.sig when optional_pubkey != nullptr) concurrently across mirrors.
// Races mirrors with a short merge window so a newly-published manifest wins over a lagging mirror, while
// otherwise preferring whichever source responds fastest.
bool FetchManifest(const std::vector<std::string>& manifest_urls,
                   const Ed25519PublicKey* optional_pubkey,
                   unsigned long timeout_ms,
                   RemoteManifest& out_manifest,
                   std::string& out_source_used,
                   std::string& out_error,
                   const std::atomic<bool>* cancel_flag = nullptr) noexcept;

// Signed-only convenience wrapper over FetchManifest.
bool FetchSignedManifest(const std::vector<std::string>& manifest_urls,
                         const Ed25519PublicKey& pubkey,
                         unsigned long timeout_ms,
                         RemoteManifest& out_manifest,
                         std::string& out_source_used,
                         std::string& out_error,
                         const std::atomic<bool>* cancel_flag = nullptr) noexcept;

// Groups hksr-modhost, hksr-api, and discovered mods into deduplicated feeds.
// Mods without an explicit `update` block in hksr-mod.json are excluded from auto-update.
std::vector<ResolvedFeedGroup> GroupUpdateFeeds(const ModUpdateSource& host_source,
                                                const ApiDescriptor& api,
                                                const std::vector<ModDescriptor>& mods);

// Computes updates with strict per-package feed isolation (each package ID is only resolved from its own feed)
// while still propagating effective_api_version across feeds for dependency checks.
std::vector<UpdateCandidate> PlanUpdatesMultiSource(const ApiDescriptor& api,
                                                    const std::vector<ModDescriptor>& mods,
                                                    const std::map<std::string, PackageFeedResult>& per_package_feeds,
                                                    const std::string& host_version,
                                                    const std::string& installed_game_version);

// Single-manifest convenience overload (all installed packages evaluated against one manifest).
std::vector<UpdateCandidate> PlanUpdates(const ApiDescriptor& api,
                                         const std::vector<ModDescriptor>& mods,
                                         const RemoteManifest& manifest,
                                         const std::string& host_version,
                                         const std::string& installed_game_version);

// Applies an extracted staging directory onto target_dir while skipping preserve_paths.
// Renames locked/existing files to *.old.<ts> and rolls back atomically on any failure.
bool ApplyStagedDirectory(const std::filesystem::path& staging_dir,
                          const std::filesystem::path& target_dir,
                          const std::vector<std::string>& preserve_paths,
                          bool& out_used_rename,
                          std::string& out_error) noexcept;

// Full end-to-end download -> SHA-256 verify -> ZIP extract to staging -> atomic apply for one candidate.
bool DownloadAndApplyCandidate(const UpdateCandidate& candidate,
                               const std::vector<std::string>& fallback_mirrors,
                               const std::filesystem::path& staging_root,
                               unsigned long timeout_ms,
                               const std::function<void(std::uint64_t, std::uint64_t)>& progress,
                               const std::atomic<bool>* cancel_flag,
                               bool& out_restart_required,
                               std::string& out_error) noexcept;

} // namespace hksr::modhost
