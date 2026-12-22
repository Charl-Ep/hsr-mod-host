#pragma once
#include "hksr_mod_host.h"
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <vector>

namespace hksr::modhost {

struct SrmiPointerSnapshot {
    bool active = false;
    bool overlay_captured = false;
    float norm_u = 0.5f;
    float norm_v = 0.5f;
    std::uint32_t buttons = 0; // Effective bit0=Left, bit1=Right for SRMI (release-to-rearm protected)
};

// Host-owned, deterministic virtual pointer router shared across VR producer,
// ModHost F7 overlay, CharacterFramework overlay, and any future ModHost UI plugins.
// Priority: descending owner priority (e.g. HostOverlay=300 > CharacterFramework=200 > Unity=0).
class VirtualPointerRouter {
  public:
    HksrCallbackToken RegisterOwner(std::int32_t priority) noexcept;
    void UnregisterOwner(HksrCallbackToken owner_token) noexcept;

    void UpdateOwnerLayout(HksrCallbackToken owner_token,
                           bool visible,
                           float display_w,
                           float display_h,
                           const HksrVirtualPointerRect* rects,
                           std::size_t rect_count,
                           bool has_active_drag) noexcept;

    // Called by pointer producer (e.g. Hksr.Vr) once per Unity frame before Unity Input.* reads.
    // Returns true if an overlay owns the pointer (Unity should suppress clicks/hover/scroll).
    bool Publish(const HksrVirtualPointerPublish& state, float fallback_w = 0.0f, float fallback_h = 0.0f) noexcept;

    // Called by each overlay inside its Draw/Render pass after ImGui_ImplWin32_NewFrame().
    bool Consume(HksrCallbackToken owner_token, HksrVirtualPointerFrame& out_frame) noexcept;

    // Coherent snapshot for SRMI / 3DMigoto IAT bridge (active, capture state, norm UV, effective buttons).
    void ReadSrmiSnapshot(SrmiPointerSnapshot& out) const noexcept;

    bool IsActive() const noexcept {
        return active_atomic_.load(std::memory_order_acquire);
    }

    void Reset() noexcept;

  private:
    struct OwnerState {
        HksrCallbackToken token = 0;
        std::int32_t priority = 0;
        bool visible = false;
        bool has_active_drag = false;
        std::vector<HksrVirtualPointerRect> rects;
        std::uint32_t held_mask = 0;
        std::int32_t pending_scroll = 0;
        HksrVirtualPointerButtonEvent events[HKSR_VP_MAX_EVENTS]{};
        std::uint32_t event_count = 0;
    };

    OwnerState* FindOwnerLocked(HksrCallbackToken token) noexcept;
    static void PushEventLocked(OwnerState& owner, std::uint8_t button, std::uint8_t down) noexcept;
    static void ReleaseOwnerButtonsLocked(OwnerState& owner) noexcept;
    static bool HitTestOwnerLocked(const OwnerState& owner, float x, float y) noexcept;

    mutable std::mutex mutex_;
    std::atomic<bool> active_atomic_{false};
    std::atomic<HksrCallbackToken> next_token_{1};
    std::vector<OwnerState> owners_; // Kept sorted by descending priority

    bool active_ = false;
    float display_w_ = 1920.0f;
    float display_h_ = 1080.0f;
    float norm_u_ = 0.5f;
    float norm_v_ = 0.5f;
    float client_x_ = 0.0f;
    float client_y_ = 0.0f;
    std::uint32_t rearm_mask_ = 0;
    std::uint32_t prev_raw_buttons_ = 0;
    std::uint32_t game_buttons_ = 0;
    std::int32_t last_scroll_step_ = 0;
    HksrCallbackToken current_owner_ = 0;
    HksrCallbackToken latched_owner_ = 0;
};

} // namespace hksr::modhost
