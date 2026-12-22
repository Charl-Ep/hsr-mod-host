#include "HostOverlay.hpp"
#include "DxgiBus.hpp"
#include <Windows.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <imgui.h>
#include <imgui_internal.h>
#include <backends/imgui_impl_dx11.h>
#include <backends/imgui_impl_win32.h>
#include <algorithm>
#include <atomic>
#include <cfloat>
#include <vector>

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND, UINT, WPARAM, LPARAM);

namespace hksr::modhost {
namespace {

using Microsoft::WRL::ComPtr;

struct ImGuiContextGuard {
    ImGuiContext* prev = ImGui::GetCurrentContext();
    explicit ImGuiContextGuard(ImGuiContext* ctx) { ImGui::SetCurrentContext(ctx); }
    void OnContextDestroyed(ImGuiContext* destroyed) noexcept {
        if (prev == destroyed)
            prev = nullptr;
    }
    ~ImGuiContextGuard() { ImGui::SetCurrentContext(prev); }
};

struct D3dStateGuard {
    ID3D11DeviceContext1* ctx = nullptr;
    ComPtr<ID3DDeviceContextState> prev;
    D3dStateGuard(ID3D11DeviceContext1* c, ID3DDeviceContextState* own) : ctx(c) {
        if (ctx && own)
            ctx->SwapDeviceContextState(own, &prev);
    }
    ~D3dStateGuard() {
        if (ctx && prev) {
            ctx->ClearState();
            ctx->SwapDeviceContextState(prev.Get(), nullptr);
        }
    }
};

const char* StateLabel(HksrPluginState st) noexcept {
    switch (st) {
    case HKSR_PLUGIN_STATE_LOADING:
        return "Loading";
    case HKSR_PLUGIN_STATE_WAITING:
        return "Waiting";
    case HKSR_PLUGIN_STATE_READY:
        return "Ready";
    case HKSR_PLUGIN_STATE_ERROR:
        return "Error";
    case HKSR_PLUGIN_STATE_INCOMPATIBLE:
        return "Incompatible";
    }
    return "Unknown";
}

} // namespace

struct HostOverlay::Impl {
    std::mutex mutex;
    HostUiSnapshot snapshot;
    HostUiActions actions;
    HksrCallbackToken present_token = 0;
    HksrCallbackToken wndproc_token = 0;
    HksrCallbackToken vp_owner_token = 0;
    bool vp_was_active = false;
    std::uint32_t vp_held_mask = 0;
    bool show_badge = true;
    std::atomic<bool> drawer_open{false};
    std::atomic<bool> want_capture_mouse{false};
    std::atomic<bool> want_capture_keyboard{false};
    bool auto_opened_for_mismatch = false;

    HWND hwnd = nullptr;
    ImGuiContext* imgui = nullptr;
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11DeviceContext1> context;
    ComPtr<ID3DDeviceContextState> render_state;
    bool dx11_ready = false;
    bool win32_ready = false;
};

HostOverlay::~HostOverlay() {
    Detach();
    delete impl_;
    impl_ = nullptr;
}

void HostOverlay::Attach(HostUiActions actions, bool show_login_badge) {
    if (!impl_)
        impl_ = new Impl();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->actions = std::move(actions);
        impl_->show_badge = show_login_badge;
    }
    auto& bus = DxgiBus::Instance();
    if (!impl_->present_token)
        impl_->present_token = bus.RegisterPresent(300, &OnPresentStatic, &OnResizeStatic, this);
    if (!impl_->wndproc_token)
        impl_->wndproc_token = bus.RegisterWndProc(300, &OnWndProcStatic, this);
    if (!impl_->vp_owner_token)
        impl_->vp_owner_token = bus.RegisterVirtualPointerOwner(300);
}

void HostOverlay::Detach() noexcept {
    if (!impl_)
        return;
    auto& bus = DxgiBus::Instance();
    if (impl_->vp_owner_token) {
        bus.UnregisterVirtualPointerOwner(impl_->vp_owner_token);
        impl_->vp_owner_token = 0;
    }
    if (impl_->present_token) {
        bus.UnregisterPresent(impl_->present_token);
        impl_->present_token = 0;
    }
    if (impl_->wndproc_token) {
        bus.UnregisterWndProc(impl_->wndproc_token);
        impl_->wndproc_token = 0;
    }
    ResetGraphics();
}

void HostOverlay::UpdateSnapshot(HostUiSnapshot snapshot) {
    if (!impl_)
        return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (snapshot.api_game_mismatch && !impl_->auto_opened_for_mismatch) {
        impl_->auto_opened_for_mismatch = true;
        impl_->drawer_open.store(true, std::memory_order_release);
    }
    impl_->snapshot = std::move(snapshot);
}

void HostOverlay::OnPresentStatic(struct IDXGISwapChain* chain, void* user_data) {
    if (auto* self = static_cast<HostOverlay*>(user_data))
        self->Render(chain);
}

void HostOverlay::OnResizeStatic(struct IDXGISwapChain*, void* user_data) {
    if (auto* self = static_cast<HostOverlay*>(user_data))
        self->ResetGraphics();
}

int HostOverlay::OnWndProcStatic(void* hwnd, std::uint32_t msg, std::uintptr_t wp, std::intptr_t lp, void* user_data) {
    if (auto* self = static_cast<HostOverlay*>(user_data))
        return self->HandleWndProc(hwnd, msg, wp, lp);
    return 0;
}

void HostOverlay::ResetGraphics() noexcept {
    if (!impl_)
        return;
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->vp_owner_token)
        DxgiBus::Instance().UpdateVirtualPointerLayout(impl_->vp_owner_token, false, 0.0f, 0.0f, nullptr, 0, false);
    impl_->vp_was_active = false;
    impl_->vp_held_mask = 0;
    if (impl_->imgui) {
        ImGuiContextGuard ctx_guard(impl_->imgui);
        if (impl_->dx11_ready) {
            ImGui_ImplDX11_Shutdown();
            impl_->dx11_ready = false;
        }
        if (impl_->win32_ready) {
            ImGui_ImplWin32_Shutdown();
            impl_->win32_ready = false;
        }
        ctx_guard.OnContextDestroyed(impl_->imgui);
        ImGui::DestroyContext(impl_->imgui);
        impl_->imgui = nullptr;
    }
    impl_->render_state.Reset();
    impl_->context.Reset();
    impl_->device.Reset();
    impl_->hwnd = nullptr;
}

int HostOverlay::HandleWndProc(void* hwnd, std::uint32_t msg, std::uintptr_t wp, std::intptr_t lp) {
    if (!impl_)
        return 0;
    // F7 toggles ModHost drawer (F1-F6 intentionally never touched).
    if (msg == WM_KEYDOWN && wp == VK_F7 && ((lp & (1ll << 30)) == 0)) {
        const bool next = !impl_->drawer_open.load(std::memory_order_acquire);
        impl_->drawer_open.store(next, std::memory_order_release);
        return 1;
    }

    const bool visible = impl_->drawer_open.load(std::memory_order_acquire) || impl_->show_badge;
    if (!visible)
        return 0;

    const bool is_mouse = (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST) || msg == WM_SETCURSOR;
    if (is_mouse && DxgiBus::Instance().IsVirtualPointerActive())
        return 0;

    std::unique_lock<std::mutex> lock(impl_->mutex, std::try_to_lock);
    if (!lock.owns_lock() || !impl_->imgui || !impl_->win32_ready)
        return 0;

    ImGuiContextGuard ctx_guard(impl_->imgui);
    ImGui_ImplWin32_WndProcHandler(static_cast<HWND>(hwnd), msg, wp, lp);

    const bool is_key = (msg >= WM_KEYFIRST && msg <= WM_KEYLAST);
    if (is_mouse && impl_->want_capture_mouse.load(std::memory_order_acquire))
        return 1;
    if (is_key && impl_->want_capture_keyboard.load(std::memory_order_acquire))
        return 1;
    return 0;
}

void HostOverlay::Render(struct IDXGISwapChain* chain) {
    if (!impl_ || !chain)
        return;

    HostUiSnapshot snap;
    HostUiActions acts;
    ComPtr<ID3D11Device> device;
    bool draw_anything = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        snap = impl_->snapshot;
        acts = impl_->actions;
        const bool has_notice = snap.api_game_mismatch || !snap.updates.empty() || snap.restart_required ||
                                snap.update_downloading || !snap.warnings.empty();
        draw_anything = impl_->drawer_open.load(std::memory_order_acquire) || (impl_->show_badge && has_notice);
        if (!draw_anything) {
            if (impl_->vp_owner_token)
                DxgiBus::Instance().UpdateVirtualPointerLayout(impl_->vp_owner_token, false, 0.0f, 0.0f, nullptr, 0,
                                                               false);
            impl_->vp_was_active = false;
            impl_->vp_held_mask = 0;
            impl_->want_capture_mouse.store(false, std::memory_order_release);
            impl_->want_capture_keyboard.store(false, std::memory_order_release);
            return;
        }

        DXGI_SWAP_CHAIN_DESC desc{};
        if (FAILED(chain->GetDesc(&desc)) || !desc.OutputWindow)
            return;

        if (!impl_->imgui) {
            ComPtr<ID3D11Device> dev;
            if (FAILED(chain->GetDevice(IID_PPV_ARGS(&dev))))
                return;
            ComPtr<ID3D11DeviceContext> base_ctx;
            dev->GetImmediateContext(&base_ctx);
            ComPtr<ID3D11DeviceContext1> ctx1;
            if (FAILED(base_ctx.As(&ctx1)))
                return;
            ComPtr<ID3D11Device1> dev1;
            if (FAILED(dev.As(&dev1)))
                return;
            ComPtr<ID3DDeviceContextState> state;
            const D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
            const UINT state_flags = (dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
                                         ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
                                         : 0u;
            if (FAILED(dev1->CreateDeviceContextState(state_flags, &fl, 1, D3D11_SDK_VERSION,
                                                      __uuidof(ID3D11Device1), nullptr, &state))) {
                return;
            }
            impl_->device = dev;
            impl_->context = ctx1;
            impl_->render_state = state;
            impl_->hwnd = desc.OutputWindow;
            impl_->imgui = ImGui::CreateContext();
            ImGuiContextGuard ctx_guard(impl_->imgui);
            ImGuiIO& io = ImGui::GetIO();
            io.IniFilename = nullptr;
            io.LogFilename = nullptr;
            io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;
            ImGui::StyleColorsDark();
            impl_->win32_ready = ImGui_ImplWin32_Init(impl_->hwnd);
            impl_->dx11_ready = impl_->win32_ready && ImGui_ImplDX11_Init(impl_->device.Get(), impl_->context.Get());
            if (!impl_->dx11_ready) {
                if (impl_->win32_ready)
                    ImGui_ImplWin32_Shutdown();
                ctx_guard.OnContextDestroyed(impl_->imgui);
                ImGui::DestroyContext(impl_->imgui);
                impl_->imgui = nullptr;
                impl_->win32_ready = false;
                return;
            }
        }
        device = impl_->device;
    }

    if (!device)
        return;
    ComPtr<ID3D11Texture2D> backbuffer;
    if (FAILED(chain->GetBuffer(0, IID_PPV_ARGS(&backbuffer))))
        return;
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(device->CreateRenderTargetView(backbuffer.Get(), nullptr, &rtv)))
        return;

    bool call_check = false;
    bool call_apply = false;
    bool call_force = false;
    bool call_open_logs = false;
    std::vector<std::pair<std::string, bool>> pending_toggles;

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->imgui || !impl_->dx11_ready)
            return;

        ImGuiContextGuard ctx_guard(impl_->imgui);
        D3dStateGuard d3d_guard(impl_->context.Get(), impl_->render_state.Get());

        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        if (impl_->vp_owner_token) {
            HksrVirtualPointerFrame vp{};
            vp.struct_size = sizeof(vp);
            if (DxgiBus::Instance().ConsumeVirtualPointer(impl_->vp_owner_token, vp)) {
                ImGuiIO& io = ImGui::GetIO();
                const bool vp_active = (vp.active != 0u);
                if (vp_active) {
                    if (!impl_->vp_was_active) {
                        io.AddFocusEvent(true);
                        impl_->vp_was_active = true;
                    }
                    if (vp.is_owner != 0u)
                        io.AddMousePosEvent(vp.client_x, vp.client_y);
                    else
                        io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
                    for (std::uint32_t i = 0; i < vp.event_count; ++i) {
                        const auto& ev = vp.events[i];
                        if (ev.button < 2u) {
                            io.AddMouseButtonEvent(ev.button, ev.down != 0u);
                            if (ev.down)
                                impl_->vp_held_mask |= (1u << ev.button);
                            else
                                impl_->vp_held_mask &= ~(1u << ev.button);
                        }
                    }
                    if (vp.is_owner != 0u && vp.scroll_delta != 0)
                        io.AddMouseWheelEvent(0.0f, static_cast<float>(vp.scroll_delta));
                } else if (impl_->vp_was_active) {
                    for (std::uint32_t i = 0; i < vp.event_count; ++i) {
                        const auto& ev = vp.events[i];
                        if (ev.button < 2u)
                            io.AddMouseButtonEvent(ev.button, ev.down != 0u);
                    }
                    for (int b = 0; b < 2; ++b) {
                        if (impl_->vp_held_mask & (1u << b))
                            io.AddMouseButtonEvent(b, false);
                    }
                    impl_->vp_held_mask = 0;
                    impl_->vp_was_active = false;
                    io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
                    io.AddFocusEvent(impl_->hwnd && GetForegroundWindow() == impl_->hwnd);
                }
            }
        }
        ImGui::NewFrame();

        const bool is_open = impl_->drawer_open.load(std::memory_order_acquire);
        if (!is_open) {
            // Non-intrusive top-right badge for update/compatibility notice
            const ImGuiIO& io = ImGui::GetIO();
            ImGui::SetNextWindowPos(ImVec2(std::max(16.0f, io.DisplaySize.x - 320.0f), 16.0f), ImGuiCond_Always);
            ImGui::SetNextWindowBgAlpha(0.82f);
            const ImGuiWindowFlags flags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                           ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing;
            if (ImGui::Begin("##HksrModHostBadge", nullptr, flags)) {
                if (snap.api_game_mismatch) {
                    ImGui::TextColored(ImVec4(1.0f, 0.55f, 0.25f, 1.0f), "HKSR ModHost: Game updated (%s)",
                                       snap.game_version.c_str());
                } else if (snap.restart_required) {
                    ImGui::TextColored(ImVec4(0.4f, 0.95f, 0.5f, 1.0f), "HKSR ModHost: Update ready (restart game)");
                } else if (!snap.updates.empty()) {
                    ImGui::TextColored(ImVec4(0.4f, 0.85f, 1.0f, 1.0f), "HKSR ModHost: %zu update(s) available",
                                       snap.updates.size());
                } else {
                    ImGui::Text("HKSR ModHost [F7]");
                }
                ImGui::SameLine();
                if (ImGui::SmallButton("Open [F7]"))
                    impl_->drawer_open.store(true, std::memory_order_release);
            }
            ImGui::End();
        } else {
            bool open_flag = true;
            ImGui::SetNextWindowPos(ImVec2(24.0f, 24.0f), ImGuiCond_FirstUseEver);
            ImGui::SetNextWindowSize(ImVec2(560.0f, 440.0f), ImGuiCond_FirstUseEver);
            if (ImGui::Begin("HKSR ModHost [F7]", &open_flag)) {
                ImGui::Text("Host: %s | Game: %s | Hksr.Api: %s%s", snap.host_version.c_str(),
                            snap.game_version.empty() ? "unknown" : snap.game_version.c_str(),
                            snap.api_version.empty() ? "(not found)" : snap.api_version.c_str(),
                            snap.api_loaded ? " [Loaded]" : " [Not Loaded]");

                if (snap.api_game_mismatch) {
                    ImGui::Separator();
                    ImGui::TextColored(ImVec4(1.0f, 0.5f, 0.2f, 1.0f),
                                       "Game version (%s) differs from local Hksr.Api target (%s).",
                                       snap.game_version.c_str(), snap.api_game_version.c_str());
                    ImGui::TextWrapped("Mods are paused in Stage 0 to avoid crashing. Check for an updated release, or "
                                       "force-load if this was a minor hotfix.");
                    if (ImGui::Button("Force Load Anyway"))
                        call_force = true;
                }

                ImGui::Separator();
                ImGui::Text("Updates: %s", snap.update_status.empty() ? "Idle" : snap.update_status.c_str());
                if (snap.update_downloading)
                    ImGui::ProgressBar(snap.update_progress, ImVec2(-1.0f, 0.0f));
                if (!snap.update_checking && !snap.update_downloading) {
                    if (ImGui::Button("Check Updates"))
                        call_check = true;
                    if (!snap.updates.empty()) {
                        ImGui::SameLine();
                        if (ImGui::Button("Download & Apply All"))
                            call_apply = true;
                    }
                    ImGui::SameLine();
                    if (ImGui::Button("Open Logs"))
                        call_open_logs = true;
                } else {
                    if (ImGui::Button("Open Logs"))
                        call_open_logs = true;
                }
                for (const auto& u : snap.updates) {
                    const std::string host_tag = u.source_host.empty() ? std::string() : (" [" + u.source_host + "]");
                    const char* sig_tag = u.signature_verified ? "" : " [unsigned]";
                    ImGui::BulletText("%s: %s -> %s%s%s", u.display_name.c_str(), u.current_version.c_str(),
                                      u.target_version.c_str(), host_tag.c_str(), sig_tag);
                    if (!u.changelog.empty()) {
                        ImGui::Indent();
                        ImGui::TextWrapped("%s", u.changelog.c_str());
                        ImGui::Unindent();
                    }
                }
                if (snap.restart_required) {
                    ImGui::TextColored(ImVec4(0.4f, 0.95f, 0.5f, 1.0f),
                                       "Update staged cleanly. Restart StarRail.exe to activate updated DLLs.");
                }

                ImGui::Separator();
                ImGui::Text("Discovered Mods (%zu):", snap.plugins.size());
                bool any_pending_toggle = false;
                for (const auto& p : snap.plugins) {
                    bool en = p.enabled;
                    if (ImGui::Checkbox(("##en_" + p.id).c_str(), &en)) {
                        pending_toggles.emplace_back(p.id, en);
                    }
                    ImGui::SameLine();
                    ImGui::Text("%s (%s) [%s]", p.name.c_str(), p.version.c_str(), StateLabel(p.state));
                    if (p.pending_restart) {
                        any_pending_toggle = true;
                        ImGui::SameLine();
                        ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.25f, 1.0f),
                                           p.enabled ? "[Restart to load]" : "[Restart to unload]");
                    }
                    if (!p.detail.empty()) {
                        ImGui::SameLine();
                        ImGui::TextDisabled("- %s", p.detail.c_str());
                    }
                }
                if (any_pending_toggle) {
                    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.25f, 1.0f),
                                       "Mod toggle saved to host-settings.json. Restart StarRail.exe to take effect.");
                }

                if (!snap.warnings.empty()) {
                    ImGui::Separator();
                    ImGui::TextColored(ImVec4(1.0f, 0.8f, 0.3f, 1.0f), "Warnings:");
                    for (const auto& w : snap.warnings)
                        ImGui::BulletText("%s", w.c_str());
                }
            }
            ImGui::End();
            if (!open_flag)
                impl_->drawer_open.store(false, std::memory_order_release);
        }

        if (impl_->vp_owner_token) {
            std::vector<HksrVirtualPointerRect> rects;
            if (ImGuiContext* g = ImGui::GetCurrentContext()) {
                for (ImGuiWindow* w : g->Windows) {
                    if (!w || !w->WasActive || w->Hidden || (w->Flags & ImGuiWindowFlags_NoInputs))
                        continue;
                    constexpr float kPad = 6.0f;
                    rects.push_back({w->Pos.x - kPad, w->Pos.y - kPad, w->Pos.x + w->Size.x + kPad,
                                     w->Pos.y + w->Size.y + kPad});
                }
                const bool active_drag = (g->ActiveId != 0 || g->MovingWindow != nullptr);
                const ImGuiIO& cur_io = ImGui::GetIO();
                DxgiBus::Instance().UpdateVirtualPointerLayout(
                    impl_->vp_owner_token, !rects.empty(), cur_io.DisplaySize.x, cur_io.DisplaySize.y,
                    rects.empty() ? nullptr : rects.data(), rects.size(), active_drag);
            }
        }

        ImGui::Render();
        ID3D11RenderTargetView* rtvs[1] = {rtv.Get()};
        impl_->context->OMSetRenderTargets(1, rtvs, nullptr);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        const ImGuiIO& io = ImGui::GetIO();
        impl_->want_capture_mouse.store(io.WantCaptureMouse, std::memory_order_release);
        impl_->want_capture_keyboard.store(io.WantCaptureKeyboard, std::memory_order_release);
    }

    // Dispatch UI actions AFTER releasing impl_->mutex so callbacks can safely call UpdateSnapshot()!
    if (call_force && acts.force_load_mismatched_api)
        acts.force_load_mismatched_api();
    if (call_check && acts.check_updates)
        acts.check_updates();
    if (call_apply && acts.apply_all_updates)
        acts.apply_all_updates();
    if (call_open_logs && acts.open_logs_folder)
        acts.open_logs_folder();
    if (acts.toggle_plugin) {
        for (const auto& [id, enabled] : pending_toggles)
            acts.toggle_plugin(id, enabled);
    }
}

} // namespace hksr::modhost
