#include "UpdateManager.hpp"
#include "HttpClient.hpp"
#include "VersionCompare.hpp"
#include "ZipArchive.hpp"
#include <nlohmann/json.hpp>
#include <Windows.h>
#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>

namespace hksr::modhost {
namespace {

std::string NormalizeRelSlash(std::string s) {
    for (char& c : s) {
        if (c == '\\')
            c = '/';
        else
            c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    while (!s.empty() && s.front() == '/')
        s.erase(s.begin());
    while (!s.empty() && s.back() == '/')
        s.pop_back();
    return s;
}

bool IsPreservedRelativePath(const std::string& rel_file, const std::vector<std::string>& preserve_paths) {
    const std::string norm = NormalizeRelSlash(rel_file);
    for (const auto& raw_rule : preserve_paths) {
        const std::string rule = NormalizeRelSlash(raw_rule);
        if (rule.empty())
            continue;
        if (norm == rule)
            return true;
        if (norm.size() > rule.size() && norm.compare(0, rule.size(), rule) == 0 && norm[rule.size()] == '/')
            return true;
    }
    return false;
}

std::string MakeSigUrl(const std::string& manifest_url) {
    // Handles ".../manifest.json" -> ".../manifest.json.sig" AND SourceForge ".../manifest.json/download" -> ".../manifest.json.sig/download"
    const auto dl_pos = manifest_url.rfind("/download");
    if (dl_pos != std::string::npos && dl_pos + 9 == manifest_url.size()) {
        return manifest_url.substr(0, dl_pos) + ".sig/download";
    }
    return manifest_url + ".sig";
}

std::wstring MakeTimestampSuffix() {
    SYSTEMTIME st{};
    GetLocalTime(&st);
    wchar_t buf[32]{};
    std::swprintf(buf, 32, L"%04u%02u%02u-%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
    return buf;
}

bool HasOldBackupMarker(const std::wstring& filename) noexcept {
    return filename.find(L".old.") != std::wstring::npos ||
           (filename.size() >= 4 && filename.compare(filename.size() - 4, 4, L".old") == 0);
}

// If a ZIP contains a single top-level directory matching the target folder name (e.g. CharacterFramework/...),
// unwrap that single directory so files land directly inside target_dir.
std::filesystem::path ResolveStagingPayloadRoot(const std::filesystem::path& extracted_root,
                                                const std::filesystem::path& target_dir) {
    std::error_code ec;
    std::vector<std::filesystem::directory_entry> entries;
    for (const auto& e : std::filesystem::directory_iterator(extracted_root, ec)) {
        if (ec)
            return extracted_root;
        entries.push_back(e);
    }
    if (entries.size() == 1 && entries[0].is_directory(ec) && !ec) {
        std::string single = entries[0].path().filename().u8string();
        std::string target = target_dir.filename().u8string();
        auto lower = [](std::string s) {
            std::transform(s.begin(), s.end(), s.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return s;
        };
        if (lower(single) == lower(target) ||
            std::filesystem::is_regular_file(entries[0].path() / L"hksr-mod.json", ec) ||
            std::filesystem::is_regular_file(entries[0].path() / L"Hksr.Api.dll", ec) ||
            std::filesystem::is_regular_file(entries[0].path() / L"Hksr.ModHost.dll", ec)) {
            return entries[0].path();
        }
    }
    // If updating hksr-api from the full SDK release ZIP (which places runtime
    // Hksr.Api.dll + api-manifest.json under bin/), unwrap bin/ so dev headers
    // and static libs are never copied into the player's HksrModHost directory.
    if (std::filesystem::is_regular_file(extracted_root / L"bin" / L"Hksr.Api.dll", ec) && !ec)
        return extracted_root / L"bin";
    return extracted_root;
}

} // namespace

std::size_t CleanupOldBackupFiles(const std::filesystem::path& dir) noexcept {
    std::size_t removed = 0;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec) || ec)
        return 0;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec)
            break;
        std::error_code item_ec;
        if (!entry.is_regular_file(item_ec) || item_ec)
            continue;
        if (HasOldBackupMarker(entry.path().filename().wstring())) {
            if (std::filesystem::remove(entry.path(), item_ec) && !item_ec)
                ++removed;
        }
    }
    return removed;
}

bool ParseManifestJson(const std::string& manifest_bytes,
                       RemoteManifest& out_manifest,
                       std::string& out_error) noexcept {
    out_manifest = {};
    out_error.clear();
    try {
        const auto j = nlohmann::json::parse(manifest_bytes);
        if (!j.is_object()) {
            out_error = "manifest root must be an object";
            return false;
        }
        out_manifest.schema = j.value("schema", 1);
        if (out_manifest.schema != 1) {
            out_error = "unsupported manifest schema";
            return false;
        }
        out_manifest.channel = j.value("channel", std::string("stable"));
        out_manifest.generated_at = j.value("generated_at", std::string());
        out_manifest.supported_game_version = j.value("supported_game_version", std::string());
        if (j.contains("mirrors") && j["mirrors"].is_array()) {
            for (const auto& m : j["mirrors"])
                if (m.is_string() && !m.get<std::string>().empty())
                    out_manifest.mirrors.push_back(m.get<std::string>());
        }
        if (j.contains("packages") && j["packages"].is_object()) {
            for (auto it = j["packages"].begin(); it != j["packages"].end(); ++it) {
                if (!it.value().is_object())
                    continue;
                RemotePackageInfo pkg{};
                pkg.id = it.key();
                pkg.version = it.value().value("version", std::string());
                pkg.game_version = it.value().value("game_version", out_manifest.supported_game_version);
                pkg.sha256_hex = it.value().value("sha256", std::string());
                pkg.size_bytes = it.value().value("size", static_cast<std::uint64_t>(0));
                pkg.relative_url = it.value().value("relative_url", std::string());
                pkg.changelog = it.value().value("changelog", std::string());
                if (it.value().contains("requires") && it.value()["requires"].is_object()) {
                    const auto& req = it.value()["requires"];
                    pkg.req_modhost = req.value("modhost", std::string());
                    pkg.req_hksr_api = req.value("hksr_api", std::string());
                }
                if (it.value().contains("urls") && it.value()["urls"].is_array()) {
                    for (const auto& u : it.value()["urls"])
                        if (u.is_string() && !u.get<std::string>().empty())
                            pkg.urls.push_back(u.get<std::string>());
                }
                if (!pkg.version.empty() && !pkg.sha256_hex.empty())
                    out_manifest.packages.emplace(pkg.id, std::move(pkg));
            }
        }
        return true;
    } catch (const std::exception& e) {
        out_error = std::string("manifest JSON parse error: ") + e.what();
        return false;
    } catch (...) {
        out_error = "unknown manifest parse error";
        return false;
    }
}

bool VerifyAndParseManifest(const std::string& manifest_bytes,
                            const std::string& sig_bytes_or_hex,
                            const Ed25519PublicKey& pubkey,
                            RemoteManifest& out_manifest,
                            std::string& out_error) noexcept {
    out_manifest = {};
    out_error.clear();

    Ed25519Signature sig{};
    if (!ParseEd25519Signature(sig_bytes_or_hex, sig)) {
        out_error = "invalid Ed25519 signature format";
        return false;
    }
    if (!Ed25519Verify(pubkey, reinterpret_cast<const std::uint8_t*>(manifest_bytes.data()), manifest_bytes.size(),
                       sig)) {
        out_error = "Ed25519 signature verification failed (manifest rejected)";
        return false;
    }
    return ParseManifestJson(manifest_bytes, out_manifest, out_error);
}

std::string ExtractUrlHost(const std::string& url) {
    const auto scheme = url.find("://");
    if (scheme == std::string::npos)
        return {};
    std::string proto = url.substr(0, scheme);
    for (char& c : proto)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (proto != "http" && proto != "https")
        return {};
    const std::size_t start = scheme + 3;
    std::size_t end = url.find_first_of("/?#", start);
    if (end == std::string::npos)
        end = url.size();
    std::string authority = url.substr(start, end - start);
    const auto at = authority.rfind('@');
    if (at != std::string::npos)
        authority = authority.substr(at + 1);
    const auto colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(']') == std::string::npos)
        authority = authority.substr(0, colon);
    for (char& c : authority)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return authority;
}

std::string JoinMirrorUrl(const std::string& mirror_base, const std::string& relative_url) {
    if (relative_url.empty())
        return mirror_base;
    if (mirror_base.empty())
        return relative_url;
    std::string full = mirror_base;
    if (full.back() != '/' && relative_url.front() != '/')
        full.push_back('/');
    else if (full.back() == '/' && relative_url.front() == '/')
        full.pop_back();
    full += relative_url;
    // SourceForge direct file URLs require a trailing "/download" suffix.
    const std::string host = ExtractUrlHost(full);
    if ((host == "sourceforge.net" || (host.size() > 16 && host.compare(host.size() - 16, 16, ".sourceforge.net") == 0)) &&
        (full.size() < 9 || full.compare(full.size() - 9, 9, "/download") != 0)) {
        full += "/download";
    }
    return full;
}

std::vector<std::string> OrderMirrorsByPreferredSource(const std::vector<std::string>& mirrors,
                                                       const std::string& preferred_source_url) {
    const std::string pref_host = ExtractUrlHost(preferred_source_url);
    if (pref_host.empty() || mirrors.size() <= 1)
        return mirrors;
    std::vector<std::string> preferred;
    std::vector<std::string> others;
    preferred.reserve(mirrors.size());
    others.reserve(mirrors.size());
    for (const auto& m : mirrors) {
        if (ExtractUrlHost(m) == pref_host)
            preferred.push_back(m);
        else
            others.push_back(m);
    }
    preferred.insert(preferred.end(), others.begin(), others.end());
    return preferred;
}

namespace {

bool FetchSingleManifest(const std::string& url,
                         const Ed25519PublicKey* optional_pubkey,
                         unsigned long timeout_ms,
                         const std::atomic<bool>* cancel_flag,
                         RemoteManifest& out_manifest,
                         std::string& out_error) noexcept {
    const auto m_res = HttpGetString(url, timeout_ms, 2u * 1024u * 1024u, cancel_flag);
    if (!m_res.ok) {
        out_error = url + ": " + m_res.error;
        return false;
    }
    if (optional_pubkey != nullptr) {
        const std::string sig_url = MakeSigUrl(url);
        const auto s_res = HttpGetString(sig_url, timeout_ms, 4096u, cancel_flag);
        if (!s_res.ok) {
            out_error = sig_url + ": " + s_res.error;
            return false;
        }
        std::string verr;
        if (!VerifyAndParseManifest(m_res.body, s_res.body, *optional_pubkey, out_manifest, verr)) {
            out_error = url + ": " + verr;
            return false;
        }
        return true;
    }
    std::string perr;
    if (!ParseManifestJson(m_res.body, out_manifest, perr)) {
        out_error = url + ": " + perr;
        return false;
    }
    return true;
}

std::string MakeFeedGroupKey(const ModUpdateSource& src) {
    std::string key;
    for (const auto& u : src.manifest_urls) {
        key += u;
        key.push_back('\n');
    }
    key.push_back('|');
    for (char c : src.public_key_hex)
        key.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return key;
}

} // namespace

bool FetchManifest(const std::vector<std::string>& manifest_urls,
                   const Ed25519PublicKey* optional_pubkey,
                   unsigned long timeout_ms,
                   RemoteManifest& out_manifest,
                   std::string& out_source_used,
                   std::string& out_error,
                   const std::atomic<bool>* cancel_flag) noexcept {
    out_source_used.clear();
    out_error.clear();
    if (manifest_urls.empty()) {
        out_error = "no manifest URLs configured";
        return false;
    }

    if (manifest_urls.size() == 1u) {
        if (FetchSingleManifest(manifest_urls[0], optional_pubkey, timeout_ms, cancel_flag, out_manifest, out_error)) {
            out_source_used = manifest_urls[0];
            return true;
        }
        return false;
    }

    struct ProbeSuccess {
        RemoteManifest manifest;
        std::string url;
        std::uint64_t elapsed_ms = 0;
        std::size_t index = 0;
    };
    struct RaceState {
        std::mutex mutex;
        std::condition_variable cv;
        std::atomic<bool> local_cancel{false};
        std::size_t total = 0;
        std::size_t done = 0;
        bool has_first_success = false;
        std::chrono::steady_clock::time_point first_success_at{};
        std::vector<ProbeSuccess> successes;
        std::string last_error;
    };

    try {
        const std::size_t count = std::min<std::size_t>(manifest_urls.size(), 6u);
        auto state = std::make_shared<RaceState>();
        state->total = count;
        const bool has_pubkey = (optional_pubkey != nullptr);
        const Ed25519PublicKey pubkey_copy = has_pubkey ? *optional_pubkey : Ed25519PublicKey{};

        for (std::size_t i = 0; i < count; ++i) {
            const std::string url = manifest_urls[i];
            std::thread([state, url, has_pubkey, pubkey_copy, timeout_ms, i]() noexcept {
                const auto t0 = std::chrono::steady_clock::now();
                RemoteManifest m{};
                std::string err;
                const bool ok = FetchSingleManifest(url, has_pubkey ? &pubkey_copy : nullptr, timeout_ms,
                                                    &state->local_cancel, m, err);
                const auto elapsed = static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
                        .count());
                {
                    std::lock_guard<std::mutex> lock(state->mutex);
                    if (ok) {
                        if (!state->has_first_success) {
                            state->has_first_success = true;
                            state->first_success_at = std::chrono::steady_clock::now();
                        }
                        state->successes.push_back({std::move(m), url, elapsed, i});
                    } else if (!err.empty()) {
                        state->last_error = std::move(err);
                    }
                    ++state->done;
                }
                state->cv.notify_all();
            }).detach();
        }

        // Wait for all probes, or up to a short 600ms merge window after the first success
        // so that if the primary source just published a newer manifest while a mirror is syncing,
        // the newer manifest wins without stalling on blocked mirrors.
        constexpr auto kMergeWindow = std::chrono::milliseconds(600);
        const auto hard_deadline =
            std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms * 2u + 1000u);

        std::unique_lock<std::mutex> lock(state->mutex);
        while (state->done < state->total) {
            if (cancel_flag && cancel_flag->load(std::memory_order_acquire))
                break;
            const auto now = std::chrono::steady_clock::now();
            if (now >= hard_deadline)
                break;
            if (state->has_first_success) {
                const auto merge_deadline = state->first_success_at + kMergeWindow;
                if (now >= merge_deadline)
                    break;
                state->cv.wait_until(lock, std::min(merge_deadline, hard_deadline));
            } else {
                const auto step = std::min(now + std::chrono::milliseconds(100), hard_deadline);
                state->cv.wait_until(lock, step);
            }
        }
        state->local_cancel.store(true, std::memory_order_release);

        if (state->successes.empty()) {
            if (cancel_flag && cancel_flag->load(std::memory_order_acquire))
                out_error = "cancelled";
            else
                out_error = state->last_error.empty() ? "all update mirrors failed" : state->last_error;
            return false;
        }

        // Prefer newest generated_at (ISO-8601 UTC); tie-break by fastest response time.
        const auto best = std::min_element(state->successes.begin(), state->successes.end(),
                                           [](const ProbeSuccess& a, const ProbeSuccess& b) {
                                               if (a.manifest.generated_at != b.manifest.generated_at)
                                                   return a.manifest.generated_at > b.manifest.generated_at;
                                               if (a.elapsed_ms != b.elapsed_ms)
                                                   return a.elapsed_ms < b.elapsed_ms;
                                               return a.index < b.index;
                                           });
        out_manifest = best->manifest;
        out_source_used = best->url;
        return true;
    } catch (const std::exception& e) {
        out_error = e.what();
        return false;
    } catch (...) {
        out_error = "unknown manifest fetch error";
        return false;
    }
}

bool FetchSignedManifest(const std::vector<std::string>& manifest_urls,
                         const Ed25519PublicKey& pubkey,
                         unsigned long timeout_ms,
                         RemoteManifest& out_manifest,
                         std::string& out_source_used,
                         std::string& out_error,
                         const std::atomic<bool>* cancel_flag) noexcept {
    return FetchManifest(manifest_urls, &pubkey, timeout_ms, out_manifest, out_source_used, out_error, cancel_flag);
}

std::vector<ResolvedFeedGroup> GroupUpdateFeeds(const ModUpdateSource& host_source,
                                                const ApiDescriptor& api,
                                                const std::vector<ModDescriptor>& mods) {
    std::vector<ResolvedFeedGroup> groups;
    std::map<std::string, std::size_t> key_to_index;

    auto add_target = [&](const std::string& pkg_id, const ModUpdateSource& src) {
        if (src.manifest_urls.empty())
            return;
        const std::string key = MakeFeedGroupKey(src);
        const auto it = key_to_index.find(key);
        if (it != key_to_index.end()) {
            groups[it->second].allowed_package_ids.insert(pkg_id);
        } else {
            ResolvedFeedGroup g{};
            g.key = key;
            g.source = src;
            g.source.has_update_config = true;
            g.allowed_package_ids.insert(pkg_id);
            key_to_index.emplace(key, groups.size());
            groups.push_back(std::move(g));
        }
    };

    if (!host_source.manifest_urls.empty())
        add_target("hksr-modhost", host_source);

    const ModUpdateSource& api_src = api.update.has_update_config ? api.update : host_source;
    if (!api_src.manifest_urls.empty())
        add_target("hksr-api", api_src);

    for (const auto& mod : mods) {
        if (mod.update.has_update_config && !mod.update.manifest_urls.empty())
            add_target(mod.id, mod.update);
    }

    return groups;
}

std::vector<UpdateCandidate> PlanUpdatesMultiSource(const ApiDescriptor& api,
                                                    const std::vector<ModDescriptor>& mods,
                                                    const std::map<std::string, PackageFeedResult>& per_package_feeds,
                                                    const std::string& host_version,
                                                    const std::string& installed_game_version) {
    std::vector<UpdateCandidate> out;

    auto attach_feed_meta = [](UpdateCandidate& c, const PackageFeedResult& feed) {
        c.download_mirrors = OrderMirrorsByPreferredSource(feed.manifest.mirrors, feed.source_used);
        c.source_host = ExtractUrlHost(feed.source_used);
        c.signature_verified = feed.signature_verified;
    };

    // 0. Check Hksr.ModHost self-update (strictly from hksr-modhost's own feed)
    if (const auto fit = per_package_feeds.find("hksr-modhost"); fit != per_package_feeds.end()) {
        const auto& feed = fit->second;
        if (const auto it = feed.manifest.packages.find("hksr-modhost"); it != feed.manifest.packages.end()) {
            const auto& rpkg = it->second;
            const auto cmp = CompareVersionStrings(rpkg.version, host_version);
            if (cmp && *cmp > 0) {
                UpdateCandidate c{};
                c.id = "hksr-modhost";
                c.display_name = "Hksr.ModHost";
                c.current_version = host_version;
                c.target_version = rpkg.version;
                c.changelog = rpkg.changelog;
                c.target_dir = api.dll_path.parent_path();
                c.preserve_paths = {"host-settings.json", "Hksr.Api.dll", "api-manifest.json", "hksr-modhost.log",
                                    "logs"};
                c.remote = rpkg;
                attach_feed_meta(c, feed);
                out.push_back(std::move(c));
            }
        }
    }

    // 1. Check Hksr.Api update next (strictly from hksr-api's own feed)
    std::string effective_api_version = api.version;
    if (const auto fit = per_package_feeds.find("hksr-api"); fit != per_package_feeds.end()) {
        const auto& feed = fit->second;
        if (const auto it = feed.manifest.packages.find("hksr-api"); it != feed.manifest.packages.end()) {
            const auto& rpkg = it->second;
            const bool host_ok = SatisfiesVersionRequirement(host_version, rpkg.req_modhost);
            const bool game_ok = GameMajorMinorCompatible(installed_game_version, rpkg.game_version);
            const auto cmp = CompareVersionStrings(rpkg.version, api.version);
            const bool newer = !api.present || api.version.empty() || (cmp && *cmp > 0);
            if (host_ok && game_ok && newer) {
                UpdateCandidate c{};
                c.id = "hksr-api";
                c.display_name = "Hksr.Api SDK";
                c.current_version = api.version.empty() ? "(missing)" : api.version;
                c.target_version = rpkg.version;
                c.changelog = rpkg.changelog;
                c.target_dir = api.dll_path.parent_path();
                c.preserve_paths = {"host-settings.json", "Hksr.ModHost.dll", "hksr-modhost.log", "logs"};
                c.remote = rpkg;
                attach_feed_meta(c, feed);
                out.push_back(std::move(c));
                effective_api_version = rpkg.version;
            }
        }
    }

    // 2. Check installed mods (each strictly from its own declared feed; cross-feed effective_api_version applies)
    for (const auto& mod : mods) {
        const auto fit = per_package_feeds.find(mod.id);
        if (fit == per_package_feeds.end())
            continue;
        const auto& feed = fit->second;
        const auto it = feed.manifest.packages.find(mod.id);
        if (it == feed.manifest.packages.end())
            continue;
        const auto& rpkg = it->second;
        if (!SatisfiesVersionRequirement(host_version, rpkg.req_modhost))
            continue;
        if (!effective_api_version.empty() && !SatisfiesVersionRequirement(effective_api_version, rpkg.req_hksr_api))
            continue;
        const auto cmp = CompareVersionStrings(rpkg.version, mod.version);
        if (!cmp || *cmp <= 0)
            continue;

        UpdateCandidate c{};
        c.id = mod.id;
        c.display_name = mod.name;
        c.current_version = mod.version;
        c.target_version = rpkg.version;
        c.changelog = rpkg.changelog;
        c.target_dir = mod.mod_dir;
        c.preserve_paths = mod.preserve_paths;
        c.remote = rpkg;
        attach_feed_meta(c, feed);
        out.push_back(std::move(c));
    }

    return out;
}

std::vector<UpdateCandidate> PlanUpdates(const ApiDescriptor& api,
                                         const std::vector<ModDescriptor>& mods,
                                         const RemoteManifest& manifest,
                                         const std::string& host_version,
                                         const std::string& installed_game_version) {
    PackageFeedResult shared{manifest, {}, true};
    std::map<std::string, PackageFeedResult> feeds;
    feeds.emplace("hksr-modhost", shared);
    feeds.emplace("hksr-api", shared);
    for (const auto& m : mods)
        feeds.emplace(m.id, shared);
    return PlanUpdatesMultiSource(api, mods, feeds, host_version, installed_game_version);
}

bool ApplyStagedDirectory(const std::filesystem::path& staging_dir,
                          const std::filesystem::path& target_dir,
                          const std::vector<std::string>& preserve_paths,
                          bool& out_used_rename,
                          std::string& out_error) noexcept {
    out_used_rename = false;
    out_error.clear();

    struct AppliedFile {
        std::filesystem::path target;
        std::filesystem::path backup; // empty if target was newly created
    };
    std::vector<AppliedFile> applied;

    auto rollback = [&]() noexcept {
        std::error_code rec;
        for (auto it = applied.rbegin(); it != applied.rend(); ++it) {
            std::filesystem::remove(it->target, rec);
            if (!it->backup.empty())
                MoveFileExW(it->backup.c_str(), it->target.c_str(), MOVEFILE_REPLACE_EXISTING);
        }
    };

    try {
        std::error_code ec;
        std::filesystem::create_directories(target_dir, ec);
        if (ec) {
            out_error = "cannot create target directory";
            return false;
        }

        const std::wstring ts = MakeTimestampSuffix();
        for (const auto& entry : std::filesystem::recursive_directory_iterator(staging_dir, ec)) {
            if (ec) {
                rollback();
                out_error = "failed iterating staged directory";
                return false;
            }
            if (!entry.is_regular_file(ec) || ec)
                continue;

            const auto rel_path = std::filesystem::relative(entry.path(), staging_dir, ec);
            if (ec) {
                rollback();
                out_error = "failed computing relative path";
                return false;
            }
            const std::string rel_str = rel_path.u8string();
            if (IsPreservedRelativePath(rel_str, preserve_paths))
                continue;

            const auto dst = target_dir / rel_path;
            std::filesystem::create_directories(dst.parent_path(), ec);
            if (ec) {
                rollback();
                out_error = "cannot create subdirectory for " + rel_str;
                return false;
            }

            std::filesystem::path backup_path;
            if (std::filesystem::exists(dst, ec) && !ec) {
                // First try direct overwrite via temp-rename; if target is locked (loaded DLL/EXE),
                // rename existing file in-place (same volume) to *.old.<ts> first, then move new file into place!
                if (!MoveFileExW(entry.path().c_str(), dst.c_str(),
                                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
                    backup_path = std::filesystem::path(dst.wstring() + L".old." + ts);
                    if (!MoveFileExW(dst.c_str(), backup_path.c_str(), MOVEFILE_REPLACE_EXISTING)) {
                        rollback();
                        out_error = "cannot rename locked file " + rel_str + " (err=" + std::to_string(GetLastError()) + ")";
                        return false;
                    }
                    out_used_rename = true;
                    if (!MoveFileExW(entry.path().c_str(), dst.c_str(),
                                     MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
                        // Restore this single renamed file before rolling back previous entries
                        MoveFileExW(backup_path.c_str(), dst.c_str(), MOVEFILE_REPLACE_EXISTING);
                        rollback();
                        out_error = "cannot place updated file " + rel_str + " (err=" + std::to_string(GetLastError()) + ")";
                        return false;
                    }
                }
            } else {
                if (!MoveFileExW(entry.path().c_str(), dst.c_str(),
                                 MOVEFILE_REPLACE_EXISTING | MOVEFILE_COPY_ALLOWED)) {
                    rollback();
                    out_error = "cannot move new file " + rel_str + " (err=" + std::to_string(GetLastError()) + ")";
                    return false;
                }
            }
            applied.push_back({dst, backup_path});
        }
        return true;
    } catch (const std::exception& e) {
        rollback();
        out_error = e.what();
        return false;
    } catch (...) {
        rollback();
        out_error = "unknown apply error";
        return false;
    }
}

bool DownloadAndApplyCandidate(const UpdateCandidate& candidate,
                               const std::vector<std::string>& fallback_mirrors,
                               const std::filesystem::path& staging_root,
                               unsigned long timeout_ms,
                               const std::function<void(std::uint64_t, std::uint64_t)>& progress,
                               const std::atomic<bool>* cancel_flag,
                               bool& out_restart_required,
                               std::string& out_error) noexcept {
    out_restart_required = false;
    out_error.clear();

    try {
        Sha256Digest expected_sha{};
        if (!HexToBytes(candidate.remote.sha256_hex, expected_sha.data(), expected_sha.size())) {
            out_error = "invalid expected sha256 in manifest";
            return false;
        }

        std::vector<std::string> urls = candidate.remote.urls;
        if (!candidate.remote.relative_url.empty()) {
            const auto& mirrors_to_use = !fallback_mirrors.empty() ? fallback_mirrors : candidate.download_mirrors;
            for (const auto& base : mirrors_to_use) {
                const std::string joined = JoinMirrorUrl(base, candidate.remote.relative_url);
                if (std::find(urls.begin(), urls.end(), joined) == urls.end())
                    urls.push_back(joined);
            }
        }
        if (urls.empty()) {
            out_error = "no download URLs for package " + candidate.id;
            return false;
        }

        std::error_code ec;
        const auto pkg_stage = staging_root / std::filesystem::u8path(candidate.id);
        std::filesystem::remove_all(pkg_stage, ec);
        std::filesystem::create_directories(pkg_stage, ec);
        const auto zip_path = pkg_stage / L"package.zip";
        const auto extract_dir = pkg_stage / L"extracted";

        bool downloaded = false;
        std::string last_dl_err;
        for (const auto& u : urls) {
            if (HttpDownloadFile(u, zip_path, timeout_ms, progress, cancel_flag, last_dl_err)) {
                downloaded = true;
                break;
            }
            if (cancel_flag && cancel_flag->load(std::memory_order_acquire)) {
                out_error = "cancelled";
                std::filesystem::remove_all(pkg_stage, ec);
                return false;
            }
        }
        if (!downloaded) {
            out_error = "download failed: " + last_dl_err;
            std::filesystem::remove_all(pkg_stage, ec);
            return false;
        }

        Sha256Digest actual_sha{};
        if (!ComputeFileSha256(zip_path, actual_sha, &out_error)) {
            std::filesystem::remove_all(pkg_stage, ec);
            return false;
        }
        if (actual_sha != expected_sha) {
            out_error = "SHA-256 mismatch (expected " + candidate.remote.sha256_hex + ", got " +
                        BytesToHex(actual_sha.data(), actual_sha.size()) + ")";
            std::filesystem::remove_all(pkg_stage, ec);
            return false;
        }

        if (!ExtractZipArchive(zip_path, extract_dir, out_error)) {
            std::filesystem::remove_all(pkg_stage, ec);
            return false;
        }

        const auto payload_root = ResolveStagingPayloadRoot(extract_dir, candidate.target_dir);
        const bool ok = ApplyStagedDirectory(payload_root, candidate.target_dir, candidate.preserve_paths,
                                             out_restart_required, out_error);
        std::filesystem::remove_all(pkg_stage, ec);
        return ok;
    } catch (const std::exception& e) {
        out_error = e.what();
        return false;
    } catch (...) {
        out_error = "unknown update error";
        return false;
    }
}

} // namespace hksr::modhost
