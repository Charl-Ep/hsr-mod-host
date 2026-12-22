#pragma once
#include "HostOverlay.hpp"
#include "HostSettings.hpp"
#include "ModDiscovery.hpp"
#include "UpdateManager.hpp"
#include <Windows.h>
#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace hksr::modhost {

class PluginLoader {
  public:
    PluginLoader(std::filesystem::path host_dir, std::filesystem::path game_dir);
    ~PluginLoader();

    // Full Stage 0 lifecycle executed on ModHost's background worker thread.
    void Run(const std::atomic<bool>& stop_flag);
    void ShutdownAll() noexcept;

    void Log(const std::string& plugin_id, HksrLogLevel level, const std::string& message) noexcept;
    void ReportPluginStatus(const std::string& plugin_id, HksrPluginState state, const std::string& detail) noexcept;
    void CheckUpdatesAsync();
    bool TogglePluginEnabled(const std::string& plugin_id, bool enabled);
    HostUiSnapshot BuildUiSnapshot();

  private:
    struct LoadedPlugin {
        ModDescriptor desc;
        bool enabled = true;
        bool enabled_at_startup = true;
        bool pending_restart = false;
        HMODULE module = nullptr;
        HksrPluginShutdownFn shutdown_fn = nullptr;
        void* plugin_ctx = nullptr;
        HksrHostApi api_table{};
        std::wstring host_dir_w;
        std::wstring plugin_dir_w;
        HksrPluginState state = HKSR_PLUGIN_STATE_LOADING;
        std::string detail;
    };

    void OpenLog();
    void LogStartupSummary();
    void OpenLogsFolder() noexcept;
    void DiscoverAll();
    bool LoadApiAndPlugins(bool ignore_game_mismatch);
    void ApplyUpdatesAsync();
    void PublishUiSnapshot();
    std::vector<std::filesystem::path> BuildScanRoots() const;

    friend struct PluginLoaderTestAccess;

    std::filesystem::path host_dir_;
    std::filesystem::path game_dir_;
    std::filesystem::path settings_path_;
    std::filesystem::path logs_dir_;
    std::mutex log_mutex_;
    FILE* log_file_ = nullptr;
    std::uint64_t log_start_tick_ = 0;
    std::size_t log_bytes_written_ = 0;
    bool log_cap_notified_ = false;

    std::mutex state_mutex_;
    HostSettings settings_;
    std::string installed_game_version_;
    ApiDescriptor api_desc_;
    HMODULE api_module_ = nullptr;
    bool api_loaded_ = false;
    bool api_game_mismatch_ = false;
    bool plugins_loaded_ = false;
    std::vector<std::unique_ptr<LoadedPlugin>> plugins_;
    std::vector<std::string> discovery_warnings_;

    bool update_checking_ = false;
    bool update_downloading_ = false;
    float update_progress_ = 0.0f;
    std::string update_status_;
    bool restart_required_ = false;
    std::vector<UpdateCandidate> update_candidates_;
    std::atomic<bool> cancel_downloads_{false};
    std::atomic<bool> force_load_requested_{false};
    std::atomic<bool> check_updates_requested_{false};
    std::atomic<bool> apply_updates_requested_{false};

    HostOverlay overlay_;
};

} // namespace hksr::modhost
