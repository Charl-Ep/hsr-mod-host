#pragma once
#include "hksr_mod_host.h"
#include "UpdateManager.hpp"
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <vector>

namespace hksr::modhost {

struct PluginStatusView {
    std::string id;
    std::string name;
    std::string version;
    bool enabled = true;
    bool loaded = false;
    bool pending_restart = false;
    HksrPluginState state = HKSR_PLUGIN_STATE_LOADING;
    std::string detail;
};

struct HostUiSnapshot {
    std::string host_version;
    std::string game_version;
    std::string api_version;
    std::string api_game_version;
    bool api_loaded = false;
    bool api_game_mismatch = false;

    bool update_checking = false;
    bool update_downloading = false;
    float update_progress = 0.0f;
    std::string update_status;
    bool restart_required = false;
    std::vector<UpdateCandidate> updates;

    std::vector<PluginStatusView> plugins;
    std::vector<std::string> warnings;
};

struct HostUiActions {
    std::function<void()> check_updates;
    std::function<void()> apply_all_updates;
    std::function<void()> force_load_mismatched_api;
    std::function<void()> open_logs_folder;
    std::function<void(const std::string& plugin_id, bool enabled)> toggle_plugin;
};

// Stage 0 private-ImGuiContext overlay driven by DxgiBus (priority 300).
// Toggle hotkey: F7 (never uses F1-F6).
class HostOverlay {
  public:
    HostOverlay() = default;
    ~HostOverlay();

    void Attach(HostUiActions actions, bool show_login_badge);
    void Detach() noexcept;
    void UpdateSnapshot(HostUiSnapshot snapshot);

  private:
    static void OnPresentStatic(struct IDXGISwapChain* chain, void* user_data);
    static void OnResizeStatic(struct IDXGISwapChain* chain, void* user_data);
    static int OnWndProcStatic(void* hwnd, std::uint32_t msg, std::uintptr_t wp, std::intptr_t lp, void* user_data);

    void Render(struct IDXGISwapChain* chain);
    void ResetGraphics() noexcept;
    int HandleWndProc(void* hwnd, std::uint32_t msg, std::uintptr_t wp, std::intptr_t lp);

    struct Impl;
    Impl* impl_ = nullptr;
};

} // namespace hksr::modhost
