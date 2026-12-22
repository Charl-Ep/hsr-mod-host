#include "PluginLoader.hpp"
#include "DxgiBus.hpp"
#include "VersionCompare.hpp"
#include <shellapi.h>
#include <cstdio>
#include <share.h>

namespace hksr::modhost {
namespace {

// Official HKSR release Ed25519 public key (private key stays offline in %USERPROFILE%\.hksr-release\).
constexpr char kDefaultReleasePubKeyHex[] = "66140e5ef51902545588c56cd3d567b59416606700f264cc5120024b1f06a973";

PluginLoader* g_active_loader = nullptr;

void HostLogBridge(const char* plugin_id, HksrLogLevel level, const char* message_utf8) {
    if (g_active_loader && message_utf8)
        g_active_loader->Log(plugin_id ? plugin_id : "plugin", level, message_utf8);
}

void HostReportStatusBridge(const char* plugin_id, HksrPluginState state, const char* detail_utf8) {
    if (g_active_loader && plugin_id)
        g_active_loader->ReportPluginStatus(plugin_id, state, detail_utf8 ? detail_utf8 : "");
}

HksrCallbackToken HostRegPresentBridge(std::int32_t priority, HksrPresentCallback on_present,
                                       HksrResizeCallback on_resize, void* user_data) {
    return DxgiBus::Instance().RegisterPresent(priority, on_present, on_resize, user_data);
}

void HostUnregPresentBridge(HksrCallbackToken token) {
    DxgiBus::Instance().UnregisterPresent(token);
}

HksrCallbackToken HostRegWndProcBridge(std::int32_t priority, HksrWndProcCallback on_wndproc, void* user_data) {
    return DxgiBus::Instance().RegisterWndProc(priority, on_wndproc, user_data);
}

void HostUnregWndProcBridge(HksrCallbackToken token) {
    DxgiBus::Instance().UnregisterWndProc(token);
}

int HostIsDxgiReadyBridge(void) {
    return DxgiBus::Instance().IsReady() ? 1 : 0;
}

HksrCallbackToken HostRegVpOwnerBridge(std::int32_t priority) {
    return DxgiBus::Instance().RegisterVirtualPointerOwner(priority);
}

void HostUnregVpOwnerBridge(HksrCallbackToken owner_token) {
    DxgiBus::Instance().UnregisterVirtualPointerOwner(owner_token);
}

void HostUpdateVpLayoutBridge(HksrCallbackToken owner_token,
                              int visible,
                              float display_w,
                              float display_h,
                              const HksrVirtualPointerRect* rects,
                              std::size_t rect_count,
                              int has_active_drag) {
    DxgiBus::Instance().UpdateVirtualPointerLayout(owner_token, visible != 0, display_w, display_h, rects, rect_count,
                                                   has_active_drag != 0);
}

int HostPublishVpBridge(const HksrVirtualPointerPublish* state) {
    if (!state || state->struct_size < sizeof(HksrVirtualPointerPublish))
        return 0;
    return DxgiBus::Instance().PublishVirtualPointer(*state) ? 1 : 0;
}

int HostConsumeVpBridge(HksrCallbackToken owner_token, HksrVirtualPointerFrame* out_frame) {
    if (!out_frame || out_frame->struct_size < sizeof(HksrVirtualPointerFrame))
        return 0;
    return DxgiBus::Instance().ConsumeVirtualPointer(owner_token, *out_frame) ? 1 : 0;
}

int HostIsVpActiveBridge(void) {
    return DxgiBus::Instance().IsVirtualPointerActive() ? 1 : 0;
}

const char* LevelTag(HksrLogLevel lvl) noexcept {
    switch (lvl) {
    case HKSR_LOG_DEBUG:
        return "DBG";
    case HKSR_LOG_INFO:
        return "INF";
    case HKSR_LOG_WARN:
        return "WRN";
    case HKSR_LOG_ERROR:
        return "ERR";
    }
    return "INF";
}

} // namespace

PluginLoader::PluginLoader(std::filesystem::path host_dir, std::filesystem::path game_dir)
    : host_dir_(std::move(host_dir)),
      game_dir_(std::move(game_dir)),
      settings_path_(host_dir_ / L"host-settings.json"),
      logs_dir_(host_dir_ / L"logs"),
      log_start_tick_(GetTickCount64()) {
    g_active_loader = this;
}

PluginLoader::~PluginLoader() {
    ShutdownAll();
    if (g_active_loader == this)
        g_active_loader = nullptr;
    std::lock_guard<std::mutex> lock(log_mutex_);
    if (log_file_) {
        std::fclose(log_file_);
        log_file_ = nullptr;
    }
}

void PluginLoader::OpenLog() {
    std::lock_guard<std::mutex> lock(log_mutex_);
    std::error_code ec;
    std::filesystem::create_directories(logs_dir_, ec);

    // Rotate up to 3 previous session logs so a crash + immediate restart never wipes diagnostic evidence.
    const auto latest = logs_dir_ / L"hksr-latest.log";
    const auto prev1 = logs_dir_ / L"hksr-prev-1.log";
    const auto prev2 = logs_dir_ / L"hksr-prev-2.log";
    const auto prev3 = logs_dir_ / L"hksr-prev-3.log";
    std::filesystem::remove(prev3, ec);
    if (std::filesystem::exists(prev2, ec) && !ec)
        std::filesystem::rename(prev2, prev3, ec);
    if (std::filesystem::exists(prev1, ec) && !ec)
        std::filesystem::rename(prev1, prev2, ec);
    if (std::filesystem::exists(latest, ec) && !ec)
        std::filesystem::rename(latest, prev1, ec);

    log_start_tick_ = GetTickCount64();
    log_bytes_written_ = 0;
    log_cap_notified_ = false;
    log_file_ = _wfsopen(latest.c_str(), L"w", _SH_DENYNO);
}

void PluginLoader::OpenLogsFolder() noexcept {
    std::error_code ec;
    std::filesystem::create_directories(logs_dir_, ec);
    ShellExecuteW(nullptr, L"open", logs_dir_.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

void PluginLoader::LogStartupSummary() {
    std::string summary;
    std::vector<std::string> mod_lines;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        summary = "=== HKSR Session Summary === ModHost=" HKSR_MODHOST_DISPLAY_VERSION
                  " | PID=" + std::to_string(GetCurrentProcessId()) +
                  " | Game=" + (installed_game_version_.empty() ? "(unknown)" : installed_game_version_) +
                  " | Hksr.Api=" + (api_desc_.display_version.empty() ? "(none)" : api_desc_.display_version) +
                  " (target=" + (api_desc_.game_version.empty() ? "(unspecified)" : api_desc_.game_version) + ")" +
                  " | Mods=" + std::to_string(plugins_.size());
        for (const auto& p : plugins_) {
            mod_lines.push_back(
                "  mod[" + p->desc.id + "] v" + p->desc.version +
                " enabled=" + (p->enabled ? "1" : "0") +
                " order=" + std::to_string(p->desc.load_order) +
                " update_urls=" + std::to_string(p->desc.update.manifest_urls.size()) +
                " signed=" + (p->desc.update.public_key_hex.empty() ? "0" : "1"));
        }
    }
    Log("host", HKSR_LOG_INFO, summary);
    for (const auto& line : mod_lines)
        Log("host", HKSR_LOG_INFO, line);
}

void PluginLoader::Log(const std::string& plugin_id, HksrLogLevel level, const std::string& message) noexcept {
    try {
        constexpr std::size_t kMaxLogBytes = 16u * 1024u * 1024u;
        std::lock_guard<std::mutex> lock(log_mutex_);
        const auto now_tick = GetTickCount64();
        const auto rel_ms = (now_tick >= log_start_tick_) ? (now_tick - log_start_tick_) : 0ull;
        const auto tid = GetCurrentThreadId();
        SYSTEMTIME st{};
        GetLocalTime(&st);
        if (log_file_) {
            if (log_bytes_written_ >= kMaxLogBytes) {
                if (!log_cap_notified_) {
                    log_cap_notified_ = true;
                    std::fprintf(log_file_,
                                 "[%04u-%02u-%02u %02u:%02u:%02u.%03u +%llums tid=%lu WRN host] "
                                 "Log file reached 16MB cap; further entries suppressed for this session.\n",
                                 st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                                 static_cast<unsigned long long>(rel_ms), tid);
                    std::fflush(log_file_);
                }
                return;
            }
            const int n = std::fprintf(log_file_, "[%04u-%02u-%02u %02u:%02u:%02u.%03u +%llums tid=%lu %s %s] %s\n",
                                       st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds,
                                       static_cast<unsigned long long>(rel_ms), tid, LevelTag(level),
                                       plugin_id.c_str(), message.c_str());
            if (n > 0)
                log_bytes_written_ += static_cast<std::size_t>(n);
            std::fflush(log_file_);
        } else {
            OutputDebugStringA(("[ModHost " + plugin_id + "] " + message + "\n").c_str());
        }
    } catch (...) {
    }
}

void PluginLoader::ReportPluginStatus(const std::string& plugin_id, HksrPluginState state,
                                      const std::string& detail) noexcept {
    try {
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            for (auto& p : plugins_) {
                if (p->desc.id == plugin_id) {
                    p->state = state;
                    p->detail = detail;
                    break;
                }
            }
        }
        PublishUiSnapshot();
    } catch (...) {
    }
}

std::vector<std::filesystem::path> PluginLoader::BuildScanRoots() const {
    std::vector<std::filesystem::path> roots;
    // 1. Sibling directories (e.g. SRMI/Mods/* when installed in SRMI/Mods/HksrModHost)
    if (host_dir_.has_parent_path())
        roots.push_back(host_dir_.parent_path());
    // 2. Nested plugins/ directory (standalone installs outside SRMI/Mods)
    roots.push_back(host_dir_ / L"plugins");
    // 3. Extra user-configured scan directories
    for (const auto& extra : settings_.extra_scan_dirs)
        roots.push_back(std::filesystem::u8path(extra));
    return roots;
}

void PluginLoader::DiscoverAll() {
    std::lock_guard<std::mutex> lock(state_mutex_);
    api_desc_ = ReadApiDescriptor(host_dir_);
    installed_game_version_ = ReadInstalledGameVersion(game_dir_);
    api_game_mismatch_ = api_desc_.present && !GameMajorMinorCompatible(installed_game_version_, api_desc_.game_version);

    const auto disc = DiscoverMods(BuildScanRoots());
    discovery_warnings_ = disc.warnings;
    plugins_.clear();
    for (const auto& desc : disc.mods) {
        auto item = std::make_unique<LoadedPlugin>();
        item->desc = desc;
        item->enabled = (settings_.disabled_mods.find(desc.id) == settings_.disabled_mods.end());
        item->enabled_at_startup = item->enabled;
        item->pending_restart = false;
        item->host_dir_w = host_dir_.wstring();
        item->plugin_dir_w = desc.mod_dir.wstring();
        item->state = HKSR_PLUGIN_STATE_WAITING;
        item->detail = item->enabled ? "Pending load" : "Disabled (host-settings.json)";
        plugins_.push_back(std::move(item));
    }

    // Clean up any unlocked historical .old.* backups from host_dir and discovered mod dirs
    std::size_t cleaned = CleanupOldBackupFiles(host_dir_);
    for (const auto& p : plugins_)
        cleaned += CleanupOldBackupFiles(p->desc.mod_dir);
    if (cleaned > 0)
        Log("host", HKSR_LOG_INFO, "Cleaned up " + std::to_string(cleaned) + " old backup file(s)");
}

bool PluginLoader::LoadApiAndPlugins(bool ignore_game_mismatch) {
    std::vector<LoadedPlugin*> to_load;
    std::filesystem::path api_dll;
    std::string api_version_str;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (plugins_loaded_)
            return true;
        if (api_game_mismatch_ && !ignore_game_mismatch) {
            Log("host", HKSR_LOG_WARN,
                "Game version (" + installed_game_version_ + ") != Hksr.Api target (" + api_desc_.game_version +
                    "); deferring SDK/plugin load until update or user override");
            return false;
        }
        api_dll = api_desc_.dll_path;
        api_version_str = api_desc_.version;
    }

    // 1. Load the single shared Hksr.Api.dll FIRST so all plugins bind to it automatically.
    if (!api_loaded_ && std::filesystem::is_regular_file(api_dll)) {
        HMODULE mod = LoadLibraryExW(api_dll.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod) {
            const DWORD err = GetLastError();
            Log("host", HKSR_LOG_ERROR, "Failed loading shared Hksr.Api.dll (err=" + std::to_string(err) + ")");
        } else {
            api_module_ = mod;
            api_loaded_ = true;
            Log("host", HKSR_LOG_INFO,
                "Loaded shared Hksr.Api.dll (" + (api_version_str.empty() ? "unknown" : api_version_str) + ")");
        }
    }

    // 2. Load enabled plugins in deterministic load_order.
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        plugins_loaded_ = true;
        for (auto& p : plugins_) {
            if (p->enabled)
                to_load.push_back(p.get());
        }
    }

    for (auto* p : to_load) {
        if (!SatisfiesVersionRequirement(HKSR_MODHOST_VERSION, p->desc.req_modhost)) {
            ReportPluginStatus(p->desc.id, HKSR_PLUGIN_STATE_INCOMPATIBLE,
                               "Requires ModHost " + p->desc.req_modhost);
            Log("host", HKSR_LOG_WARN, "Skipped " + p->desc.id + ": requires ModHost " + p->desc.req_modhost);
            continue;
        }
        if (!p->desc.req_hksr_api.empty() && !api_loaded_) {
            ReportPluginStatus(p->desc.id, HKSR_PLUGIN_STATE_INCOMPATIBLE, "Hksr.Api.dll not loaded");
            Log("host", HKSR_LOG_WARN, "Skipped " + p->desc.id + ": requires Hksr.Api " + p->desc.req_hksr_api);
            continue;
        }
        if (!p->desc.req_hksr_api.empty() && !api_version_str.empty() &&
            !SatisfiesVersionRequirement(api_version_str, p->desc.req_hksr_api)) {
            ReportPluginStatus(p->desc.id, HKSR_PLUGIN_STATE_INCOMPATIBLE,
                               "Requires Hksr.Api " + p->desc.req_hksr_api + " (installed: " + api_version_str + ")");
            Log("host", HKSR_LOG_WARN,
                "Skipped " + p->desc.id + ": requires Hksr.Api " + p->desc.req_hksr_api + " (installed: " +
                    api_version_str + ")");
            continue;
        }

        const auto dll_path = p->desc.mod_dir / std::filesystem::u8path(p->desc.entry_dll);
        ReportPluginStatus(p->desc.id, HKSR_PLUGIN_STATE_LOADING, "Loading DLL...");
        HMODULE mod = LoadLibraryExW(dll_path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
        if (!mod) {
            const DWORD err = GetLastError();
            const bool abi_mismatch = (err == ERROR_PROC_NOT_FOUND || err == ERROR_MOD_NOT_FOUND);
            ReportPluginStatus(p->desc.id,
                               abi_mismatch ? HKSR_PLUGIN_STATE_INCOMPATIBLE : HKSR_PLUGIN_STATE_ERROR,
                               abi_mismatch ? "Incompatible with current Hksr.Api (update plugin)"
                                            : ("LoadLibrary failed err=" + std::to_string(err)));
            Log("host", HKSR_LOG_ERROR,
                "Failed loading " + p->desc.id + " (" + dll_path.u8string() + ") err=" + std::to_string(err));
            continue;
        }

        auto* init_fn = reinterpret_cast<HksrPluginInitFn>(GetProcAddress(mod, "HksrPlugin_Init"));
        auto* shutdown_fn = reinterpret_cast<HksrPluginShutdownFn>(GetProcAddress(mod, "HksrPlugin_Shutdown"));
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            p->module = mod;
            p->shutdown_fn = shutdown_fn;
        }

        if (init_fn) {
            p->api_table = {};
            p->api_table.struct_size = sizeof(HksrHostApi);
            p->api_table.abi_version = HKSR_MOD_HOST_ABI_VERSION;
            p->api_table.host_version = HKSR_MODHOST_VERSION;
            p->api_table.hksr_api_version = api_desc_.version.c_str();
            p->api_table.host_dir = p->host_dir_w.c_str();
            p->api_table.plugin_dir = p->plugin_dir_w.c_str();
            p->api_table.plugin_id = p->desc.id.c_str();
            p->api_table.log = &HostLogBridge;
            p->api_table.report_status = &HostReportStatusBridge;
            p->api_table.register_present = &HostRegPresentBridge;
            p->api_table.unregister_present = &HostUnregPresentBridge;
            p->api_table.register_wndproc = &HostRegWndProcBridge;
            p->api_table.unregister_wndproc = &HostUnregWndProcBridge;
            p->api_table.is_dxgi_ready = &HostIsDxgiReadyBridge;
            p->api_table.register_virtual_pointer_owner = &HostRegVpOwnerBridge;
            p->api_table.unregister_virtual_pointer_owner = &HostUnregVpOwnerBridge;
            p->api_table.update_virtual_pointer_layout = &HostUpdateVpLayoutBridge;
            p->api_table.publish_virtual_pointer = &HostPublishVpBridge;
            p->api_table.consume_virtual_pointer = &HostConsumeVpBridge;
            p->api_table.is_virtual_pointer_active = &HostIsVpActiveBridge;

            void* ctx = nullptr;
            const int rc = init_fn(&p->api_table, &ctx);
            if (rc != 0) {
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    p->shutdown_fn = nullptr;
                }
                ReportPluginStatus(p->desc.id, HKSR_PLUGIN_STATE_ERROR,
                                   "HksrPlugin_Init returned " + std::to_string(rc));
                Log("host", HKSR_LOG_ERROR, p->desc.id + ": HksrPlugin_Init failed rc=" + std::to_string(rc));
                continue;
            }
            {
                std::lock_guard<std::mutex> lock(state_mutex_);
                p->plugin_ctx = ctx;
            }
            ReportPluginStatus(p->desc.id, HKSR_PLUGIN_STATE_READY, "Managed by ModHost");
            Log("host", HKSR_LOG_INFO, "Initialized managed plugin " + p->desc.id + " v" + p->desc.version);
        } else {
            ReportPluginStatus(p->desc.id, HKSR_PLUGIN_STATE_READY, "Loaded (legacy DllMain)");
            Log("host", HKSR_LOG_INFO, "Loaded legacy plugin " + p->desc.id + " v" + p->desc.version);
        }
    }

    PublishUiSnapshot();
    return true;
}

void PluginLoader::CheckUpdatesAsync() {
    ModUpdateSource host_source{};
    ApiDescriptor api;
    std::vector<ModDescriptor> mods;
    std::string game_ver;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (update_checking_ || update_downloading_)
            return;
        update_checking_ = true;
        update_status_ = "Checking update sources...";
        host_source.manifest_urls = settings_.manifest_urls;
        host_source.public_key_hex =
            settings_.public_key_hex.empty() ? std::string(kDefaultReleasePubKeyHex) : settings_.public_key_hex;
        host_source.has_update_config = !host_source.manifest_urls.empty();
        api = api_desc_;
        game_ver = installed_game_version_;
        for (const auto& p : plugins_)
            mods.push_back(p->desc);
    }
    PublishUiSnapshot();

    const auto groups = GroupUpdateFeeds(host_source, api, mods);
    if (groups.empty()) {
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            update_checking_ = false;
            update_status_ = "Update check skipped (no update sources configured)";
        }
        PublishUiSnapshot();
        return;
    }

    std::map<std::string, PackageFeedResult> per_package_feeds;
    std::vector<std::string> ok_hosts;
    std::size_t failed_groups = 0;
    std::string last_err;

    for (const auto& group : groups) {
        if (cancel_downloads_.load(std::memory_order_acquire))
            break;

        Ed25519PublicKey pubkey{};
        const Ed25519PublicKey* pubkey_ptr = nullptr;
        if (!group.source.public_key_hex.empty()) {
            // Non-empty key means author opted into signature verification: fail closed on invalid hex.
            if (!HexToBytes(group.source.public_key_hex, pubkey.data(), pubkey.size())) {
                ++failed_groups;
                last_err = "invalid public_key_hex for feed";
                Log("updater", HKSR_LOG_ERROR, "Feed skipped due to malformed public_key_hex");
                continue;
            }
            pubkey_ptr = &pubkey;
        }

        RemoteManifest manifest{};
        std::string source_used, err;
        const bool ok = FetchManifest(group.source.manifest_urls, pubkey_ptr, 4500u, manifest, source_used, err,
                                      &cancel_downloads_);
        if (!ok) {
            ++failed_groups;
            last_err = err;
            Log("updater", HKSR_LOG_WARN, "Manifest check failed: " + err);
            continue;
        }

        const std::string host = ExtractUrlHost(source_used);
        if (!host.empty() && std::find(ok_hosts.begin(), ok_hosts.end(), host) == ok_hosts.end())
            ok_hosts.push_back(host);

        const bool sig_verified = (pubkey_ptr != nullptr);
        Log("updater", HKSR_LOG_INFO,
            std::string("Manifest fetched from ") + source_used + (sig_verified ? " [signed]" : " [unsigned]") +
                "; bound_packages=" + std::to_string(group.allowed_package_ids.size()));

        for (const auto& pkg_id : group.allowed_package_ids) {
            per_package_feeds[pkg_id] = PackageFeedResult{manifest, source_used, sig_verified};
        }
    }

    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        update_checking_ = false;
        if (per_package_feeds.empty()) {
            update_status_ = "Check failed: " + (last_err.empty() ? std::string("all feeds failed") : last_err);
        } else {
            update_candidates_ =
                PlanUpdatesMultiSource(api, mods, per_package_feeds, HKSR_MODHOST_VERSION, game_ver);
            std::string via;
            if (!ok_hosts.empty()) {
                via = " (";
                for (std::size_t i = 0; i < ok_hosts.size(); ++i) {
                    if (i > 0)
                        via += ", ";
                    via += ok_hosts[i];
                }
                via += ")";
            }
            std::string partial = (failed_groups > 0)
                                      ? (" [" + std::to_string(failed_groups) + " source(s) failed]")
                                      : std::string();
            if (update_candidates_.empty()) {
                update_status_ = "Up to date" + via + partial;
            } else {
                update_status_ = std::to_string(update_candidates_.size()) + " update(s) available" + via + partial;
            }
            Log("updater", HKSR_LOG_INFO,
                "Multi-source check done; feeds=" + std::to_string(groups.size()) +
                    " failed=" + std::to_string(failed_groups) +
                    " candidates=" + std::to_string(update_candidates_.size()));
        }
    }
    PublishUiSnapshot();
}

void PluginLoader::ApplyUpdatesAsync() {
    std::vector<UpdateCandidate> candidates;
    bool pre_load_mode = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        if (update_downloading_ || update_candidates_.empty())
            return;
        update_downloading_ = true;
        update_progress_ = 0.0f;
        update_status_ = "Downloading updates...";
        candidates = update_candidates_;
        pre_load_mode = !plugins_loaded_ && !api_loaded_;
    }
    PublishUiSnapshot();

    const auto staging_root = host_dir_ / L".update-staging";
    bool any_restart = false;
    bool all_ok = true;
    std::string err_msg;

    for (std::size_t i = 0; i < candidates.size(); ++i) {
        const auto& c = candidates[i];
        {
            std::lock_guard<std::mutex> lock(state_mutex_);
            update_status_ = "Updating " + c.display_name + " (" + c.current_version + " -> " + c.target_version + ")...";
        }
        PublishUiSnapshot();

        bool used_rename = false;
        std::string err;
        const bool ok = DownloadAndApplyCandidate(
            c, c.download_mirrors, staging_root, 15000u,
            [this, i, total = candidates.size()](std::uint64_t dl, std::uint64_t tot) {
                const float frac = (tot > 0) ? (static_cast<float>(dl) / static_cast<float>(tot)) : 0.0f;
                const float overall = (static_cast<float>(i) + frac) / static_cast<float>(total);
                {
                    std::lock_guard<std::mutex> lock(state_mutex_);
                    update_progress_ = overall;
                }
                PublishUiSnapshot();
            },
            &cancel_downloads_, used_rename, err);

        if (!ok) {
            all_ok = false;
            err_msg = c.display_name + ": " + err;
            Log("updater", HKSR_LOG_ERROR, "Update failed for " + c.id + ": " + err);
            break;
        }
        any_restart = any_restart || used_rename;
        Log("updater", HKSR_LOG_INFO,
            "Applied update " + c.id + " -> " + c.target_version + " (rename=" + (used_rename ? "1" : "0") + ")");
    }

    bool trigger_preload = false;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        update_downloading_ = false;
        if (all_ok) {
            update_progress_ = 1.0f;
            update_candidates_.clear();
            if (pre_load_mode && !any_restart) {
                update_status_ = "Updated before load! Launching new version now...";
                trigger_preload = true;
            } else {
                restart_required_ = true;
                update_status_ = "Update complete. Restart StarRail.exe to apply.";
            }
        } else {
            update_status_ = "Update failed: " + err_msg;
        }
    }
    PublishUiSnapshot();

    // Zero-restart hot-load when updated in Stage 0 before Hksr.Api.dll / plugins were mapped!
    if (trigger_preload) {
        DiscoverAll();
        (void)LoadApiAndPlugins(/*ignore_game_mismatch=*/false);
    }
}

HostUiSnapshot PluginLoader::BuildUiSnapshot() {
    HostUiSnapshot snap{};
    std::lock_guard<std::mutex> lock(state_mutex_);
    snap.host_version = HKSR_MODHOST_DISPLAY_VERSION;
    snap.game_version = installed_game_version_;
    snap.api_version = api_desc_.display_version;
    snap.api_game_version = api_desc_.game_version;
    snap.api_loaded = api_loaded_;
    snap.api_game_mismatch = api_game_mismatch_;
    snap.update_checking = update_checking_;
    snap.update_downloading = update_downloading_;
    snap.update_progress = update_progress_;
    snap.update_status = update_status_;
    snap.restart_required = restart_required_;
    snap.updates = update_candidates_;
    snap.warnings = discovery_warnings_;
    for (const auto& p : plugins_) {
        snap.plugins.push_back({p->desc.id, p->desc.name, p->desc.version, p->enabled, p->module != nullptr,
                                p->pending_restart, p->state, p->detail});
    }
    return snap;
}

void PluginLoader::PublishUiSnapshot() {
    overlay_.UpdateSnapshot(BuildUiSnapshot());
}

bool PluginLoader::TogglePluginEnabled(const std::string& id, bool enabled) {
    bool saved = false;
    std::string save_err;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        const auto prev_disabled = settings_.disabled_mods;
        if (enabled)
            settings_.disabled_mods.erase(id);
        else
            settings_.disabled_mods.insert(id);

        saved = SaveHostSettings(settings_path_, settings_, &save_err);
        if (!saved) {
            settings_.disabled_mods = prev_disabled;
            for (auto& p : plugins_) {
                if (p->desc.id == id)
                    p->detail = "Failed saving host-settings.json";
            }
        } else {
            for (auto& p : plugins_) {
                if (p->desc.id == id) {
                    p->enabled = enabled;
                    p->pending_restart = (p->enabled != p->enabled_at_startup);
                    if (p->pending_restart) {
                        p->detail = enabled ? "Enabled (takes effect on restart)"
                                            : "Disabled (takes effect on restart)";
                    } else {
                        p->detail = p->module ? "Managed by ModHost"
                                              : (enabled ? "Pending load" : "Disabled (host-settings.json)");
                    }
                }
            }
        }
    }
    if (!saved)
        Log("host", HKSR_LOG_ERROR, "Failed saving host-settings.json while toggling " + id + ": " + save_err);
    PublishUiSnapshot();
    return saved;
}

void PluginLoader::Run(const std::atomic<bool>& stop_flag) {
    OpenLog();
    Log("host", HKSR_LOG_INFO,
        "Hksr.ModHost " HKSR_MODHOST_DISPLAY_VERSION " started; pid=" + std::to_string(GetCurrentProcessId()));

    std::string cfg_err;
    settings_ = LoadHostSettings(settings_path_, &cfg_err);
    if (!cfg_err.empty())
        Log("host", HKSR_LOG_WARN, "host-settings.json warning: " + cfg_err);

    DiscoverAll();
    LogStartupSummary();

    // Wait for game's main visible window + dxgi.dll so we never race Unity D3D11 init or XXMI late check.
    while (!stop_flag.load(std::memory_order_acquire)) {
        if (GetModuleHandleW(L"dxgi.dll") && FindProcessMainGameWindow() != nullptr)
            break;
        Sleep(150);
    }
    if (stop_flag.load(std::memory_order_acquire))
        return;

    // Brief settle window after visible Unity window appears (keeps clear of XXMI's d3d11 late check).
    Sleep(1200);
    if (stop_flag.load(std::memory_order_acquire))
        return;

    // Install shared Stage 0 DXGI bus + HostOverlay (game-version-independent!).
    (void)DxgiBus::Instance().Start([this](const std::string& m) { Log("dxgi", HKSR_LOG_INFO, m); });
    HostUiActions acts{};
    acts.check_updates = [this]() { check_updates_requested_.store(true, std::memory_order_release); };
    acts.apply_all_updates = [this]() { apply_updates_requested_.store(true, std::memory_order_release); };
    acts.force_load_mismatched_api = [this]() { force_load_requested_.store(true, std::memory_order_release); };
    acts.open_logs_folder = [this]() { OpenLogsFolder(); };
    acts.toggle_plugin = [this](const std::string& id, bool enabled) { (void)TogglePluginEnabled(id, enabled); };
    overlay_.Attach(std::move(acts), settings_.show_login_badge);
    PublishUiSnapshot();

    // Load Hksr.Api.dll + plugins immediately if game version is compatible (or unknown).
    (void)LoadApiAndPlugins(/*ignore_game_mismatch=*/false);

    // Kick off non-blocking background update check if enabled.
    if (settings_.auto_check_updates)
        CheckUpdatesAsync();

    // Service UI actions on worker thread until process shutdown.
    const std::uint64_t bus_started_ms = GetTickCount64();
    bool logged_health_8s = false;
    bool logged_tamper = false;
    bool logged_stall = false;
    std::uint64_t last_seen_frames = 0;
    std::uint64_t last_frame_advance_ms = bus_started_ms;
    while (!stop_flag.load(std::memory_order_acquire)) {
        if (force_load_requested_.exchange(false, std::memory_order_acq_rel))
            (void)LoadApiAndPlugins(/*ignore_game_mismatch=*/true);
        if (check_updates_requested_.exchange(false, std::memory_order_acq_rel))
            CheckUpdatesAsync();
        if (apply_updates_requested_.exchange(false, std::memory_order_acq_rel))
            ApplyUpdatesAsync();
        const std::uint64_t now_ms = GetTickCount64();
        const std::uint64_t cur_frames = DxgiBus::Instance().FrameCount();
        if (cur_frames != last_seen_frames) {
            last_seen_frames = cur_frames;
            last_frame_advance_ms = now_ms;
        } else if (!logged_stall && cur_frames > 0 && (now_ms - last_frame_advance_ms) >= 5000u) {
            logged_stall = true;
            Log("dxgi", HKSR_LOG_WARN,
                "DxgiBus Present stalled >=5s: " + DxgiBus::Instance().DiagnosticSummary());
        }
        if (!logged_health_8s && (now_ms - bus_started_ms) >= 8000u) {
            logged_health_8s = true;
            Log("dxgi", HKSR_LOG_INFO, "DxgiBus health(8s): " + DxgiBus::Instance().DiagnosticSummary());
        }
        if (!logged_tamper) {
            std::string tamper;
            if (DxgiBus::Instance().DetectPresentHookTamper(&tamper)) {
                logged_tamper = true;
                Log("dxgi", HKSR_LOG_WARN,
                    "DxgiBus hook tamper detected: " + tamper + " | " + DxgiBus::Instance().DiagnosticSummary());
            }
        }
        Sleep(150);
    }

    ShutdownAll();
}

void PluginLoader::ShutdownAll() noexcept {
    cancel_downloads_.store(true, std::memory_order_release);
    std::vector<std::pair<HksrPluginShutdownFn, void*>> to_shutdown;
    {
        std::lock_guard<std::mutex> lock(state_mutex_);
        for (auto it = plugins_.rbegin(); it != plugins_.rend(); ++it) {
            if ((*it)->shutdown_fn) {
                to_shutdown.emplace_back((*it)->shutdown_fn, (*it)->plugin_ctx);
                (*it)->shutdown_fn = nullptr;
            }
        }
    }
    for (const auto& [fn, ctx] : to_shutdown) {
        try {
            fn(ctx);
        } catch (...) {
        }
    }
    overlay_.Detach();
    DxgiBus::Instance().Stop();
}

} // namespace hksr::modhost
