#pragma once
#include "VirtualPointerRouter.hpp"
#include "hksr_mod_host.h"
#include <Windows.h>
#include <functional>
#include <string>

namespace hksr::modhost {

// Process-wide singleton DXGI Present/Present1/ResizeBuffers + WndProc + VirtualPointer bus.
// Installed once in Stage 0; shared across ModHost overlay and all hosted plugins.
class DxgiBus {
  public:
    static DxgiBus& Instance() noexcept;

    bool Start(std::function<void(const std::string&)> log) noexcept;
    void Stop() noexcept;

    HksrCallbackToken RegisterPresent(std::int32_t priority,
                                      HksrPresentCallback on_present,
                                      HksrResizeCallback on_resize,
                                      void* user_data) noexcept;
    void UnregisterPresent(HksrCallbackToken token) noexcept;

    HksrCallbackToken RegisterWndProc(std::int32_t priority,
                                      HksrWndProcCallback on_wndproc,
                                      void* user_data) noexcept;
    void UnregisterWndProc(HksrCallbackToken token) noexcept;

    HksrCallbackToken RegisterVirtualPointerOwner(std::int32_t priority) noexcept;
    void UnregisterVirtualPointerOwner(HksrCallbackToken owner_token) noexcept;
    void UpdateVirtualPointerLayout(HksrCallbackToken owner_token,
                                    bool visible,
                                    float display_w,
                                    float display_h,
                                    const HksrVirtualPointerRect* rects,
                                    std::size_t rect_count,
                                    bool has_active_drag) noexcept;
    bool PublishVirtualPointer(const HksrVirtualPointerPublish& state) noexcept;
    bool ConsumeVirtualPointer(HksrCallbackToken owner_token, HksrVirtualPointerFrame& out_frame) noexcept;
    void ReadSrmiPointerSnapshot(SrmiPointerSnapshot& out) const noexcept;
    bool IsVirtualPointerActive() const noexcept;

    bool IsReady() const noexcept;
    std::uint64_t FrameCount() const noexcept;
    HWND PrimaryWindow() const noexcept;
    std::string DiagnosticSummary() const;
    bool DetectPresentHookTamper(std::string* out_detail) const;

  private:
    DxgiBus() = default;
};

// Finds the main visible game window belonging to the current process (width >= 320, height >= 240).
HWND FindProcessMainGameWindow() noexcept;

} // namespace hksr::modhost
