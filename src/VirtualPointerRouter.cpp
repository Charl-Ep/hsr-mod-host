#include "VirtualPointerRouter.hpp"
#include <algorithm>
#include <cmath>

namespace hksr::modhost {

VirtualPointerRouter::OwnerState* VirtualPointerRouter::FindOwnerLocked(HksrCallbackToken token) noexcept {
    for (auto& o : owners_) {
        if (o.token == token)
            return &o;
    }
    return nullptr;
}

void VirtualPointerRouter::PushEventLocked(OwnerState& owner, std::uint8_t button, std::uint8_t down) noexcept {
    if (owner.event_count < HKSR_VP_MAX_EVENTS) {
        owner.events[owner.event_count++] = HksrVirtualPointerButtonEvent{button, down, 0u};
        return;
    }
    // Queue full: drop oldest event while preserving newest state transition.
    for (std::uint32_t i = 1; i < HKSR_VP_MAX_EVENTS; ++i)
        owner.events[i - 1] = owner.events[i];
    owner.events[HKSR_VP_MAX_EVENTS - 1] = HksrVirtualPointerButtonEvent{button, down, 0u};
}

void VirtualPointerRouter::ReleaseOwnerButtonsLocked(OwnerState& owner) noexcept {
    for (std::uint8_t b = 0; b < 2; ++b) {
        const std::uint32_t bit = (1u << b);
        if (owner.held_mask & bit) {
            PushEventLocked(owner, b, 0u);
            owner.held_mask &= ~bit;
        }
    }
}

bool VirtualPointerRouter::HitTestOwnerLocked(const OwnerState& owner, float x, float y) noexcept {
    if (!owner.visible)
        return false;
    for (const auto& r : owner.rects) {
        if (x >= r.min_x && x <= r.max_x && y >= r.min_y && y <= r.max_y)
            return true;
    }
    return false;
}

HksrCallbackToken VirtualPointerRouter::RegisterOwner(std::int32_t priority) noexcept {
    const auto tok = next_token_.fetch_add(1, std::memory_order_relaxed);
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        OwnerState st{};
        st.token = tok;
        st.priority = priority;
        owners_.push_back(std::move(st));
        // Higher priority wins overlapping hit-tests (e.g. HostOverlay=300 > Framework=200).
        std::stable_sort(owners_.begin(), owners_.end(),
                         [](const OwnerState& a, const OwnerState& b) { return a.priority > b.priority; });
        return tok;
    } catch (...) {
        return 0;
    }
}

void VirtualPointerRouter::UnregisterOwner(HksrCallbackToken owner_token) noexcept {
    if (!owner_token)
        return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (current_owner_ == owner_token) {
        current_owner_ = 0;
        rearm_mask_ |= prev_raw_buttons_;
    }
    if (latched_owner_ == owner_token)
        latched_owner_ = 0;
    owners_.erase(std::remove_if(owners_.begin(), owners_.end(),
                                 [owner_token](const OwnerState& o) { return o.token == owner_token; }),
                  owners_.end());
}

void VirtualPointerRouter::UpdateOwnerLayout(HksrCallbackToken owner_token,
                                             bool visible,
                                             float display_w,
                                             float display_h,
                                             const HksrVirtualPointerRect* rects,
                                             std::size_t rect_count,
                                             bool has_active_drag) noexcept {
    if (!owner_token)
        return;
    try {
        std::lock_guard<std::mutex> lock(mutex_);
        if (std::isfinite(display_w) && display_w >= 64.0f && std::isfinite(display_h) && display_h >= 64.0f) {
            display_w_ = display_w;
            display_h_ = display_h;
        }
        auto* owner = FindOwnerLocked(owner_token);
        if (!owner)
            return;
        owner->visible = visible;
        owner->has_active_drag = visible && has_active_drag;
        owner->rects.clear();
        if (visible && rects && rect_count > 0) {
            const std::size_t capped = std::min<std::size_t>(rect_count, 64u);
            owner->rects.assign(rects, rects + capped);
        }
        if (!visible) {
            ReleaseOwnerButtonsLocked(*owner);
            owner->pending_scroll = 0;
            if (latched_owner_ == owner_token)
                latched_owner_ = 0;
            if (current_owner_ == owner_token) {
                current_owner_ = 0;
                rearm_mask_ |= prev_raw_buttons_;
            }
        } else if (!owner->has_active_drag && owner->held_mask == 0 && latched_owner_ == owner_token) {
            latched_owner_ = 0;
        }
    } catch (...) {
    }
}

bool VirtualPointerRouter::Publish(const HksrVirtualPointerPublish& state,
                                   float fallback_w,
                                   float fallback_h) noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (std::isfinite(fallback_w) && fallback_w >= 64.0f && std::isfinite(fallback_h) && fallback_h >= 64.0f) {
        display_w_ = fallback_w;
        display_h_ = fallback_h;
    }

    const bool want_active = (state.active != 0u);
    if (!want_active) {
        for (auto& owner : owners_) {
            ReleaseOwnerButtonsLocked(owner);
            owner.pending_scroll = 0;
        }
        active_ = false;
        active_atomic_.store(false, std::memory_order_release);
        current_owner_ = 0;
        latched_owner_ = 0;
        rearm_mask_ = 0;
        prev_raw_buttons_ = 0;
        game_buttons_ = 0;
        return false;
    }

    const std::uint32_t raw_buttons = state.buttons & (HKSR_VP_BTN_LEFT | HKSR_VP_BTN_RIGHT);
    const std::uint32_t prev_raw = prev_raw_buttons_;
    prev_raw_buttons_ = raw_buttons;
    if (!active_) {
        active_ = true;
        active_atomic_.store(true, std::memory_order_release);
        last_scroll_step_ = state.scroll_step;
        rearm_mask_ = raw_buttons; // Release-to-rearm on OFF -> ON
        current_owner_ = 0;
        latched_owner_ = 0;
    }
    // Clear rearm bits once physically released
    rearm_mask_ &= raw_buttons;
    std::uint32_t eff_buttons = raw_buttons & ~rearm_mask_;

    // Wrap-safe signed wheel delta
    const std::uint32_t udelta =
        static_cast<std::uint32_t>(state.scroll_step) - static_cast<std::uint32_t>(last_scroll_step_);
    const std::int32_t sdelta = std::clamp(static_cast<std::int32_t>(udelta), -4, 4);
    last_scroll_step_ = state.scroll_step;

    const float u = std::isfinite(state.norm_u) ? std::clamp(state.norm_u, 0.0f, 1.0f) : 0.5f;
    const float v = std::isfinite(state.norm_v) ? std::clamp(state.norm_v, 0.0f, 1.0f) : 0.5f;
    norm_u_ = u;
    norm_v_ = v;
    client_x_ = u * std::max(1.0f, display_w_ - 1.0f);
    client_y_ = v * std::max(1.0f, display_h_ - 1.0f);

    // Resolve winning owner (descending priority: HostOverlay > CharacterFramework > Unity=0)
    HksrCallbackToken winner = 0;
    if (latched_owner_ != 0) {
        if (auto* latched = FindOwnerLocked(latched_owner_);
            latched && latched->visible && (eff_buttons != 0u || latched->has_active_drag)) {
            winner = latched_owner_;
        } else {
            latched_owner_ = 0;
        }
    }
    if (winner == 0) {
        for (const auto& o : owners_) {
            if (HitTestOwnerLocked(o, client_x_, client_y_)) {
                winner = o.token;
                break;
            }
        }
    }

    if (winner != current_owner_) {
        if (current_owner_ != 0) {
            if (auto* prev = FindOwnerLocked(current_owner_)) {
                ReleaseOwnerButtonsLocked(*prev);
                prev->pending_scroll = 0;
            }
        }
        // Moving into a different owner (including returning from overlay -> game/SRMI) while ALREADY holding
        // a button from the previous frame requires release-to-rearm; a fresh press on the same frame clicks normally.
        const std::uint32_t carried_buttons = eff_buttons & prev_raw;
        if (carried_buttons != 0u) {
            rearm_mask_ |= carried_buttons;
            eff_buttons &= ~carried_buttons;
        }
        current_owner_ = winner;
    }

    if (winner != 0) {
        game_buttons_ = 0u;
        if (auto* owner = FindOwnerLocked(winner)) {
            for (std::uint8_t b = 0; b < 2; ++b) {
                const std::uint32_t bit = (1u << b);
                const bool cur = (eff_buttons & bit) != 0u;
                const bool prev = (owner->held_mask & bit) != 0u;
                if (cur != prev) {
                    PushEventLocked(*owner, b, cur ? 1u : 0u);
                    if (cur)
                        owner->held_mask |= bit;
                    else
                        owner->held_mask &= ~bit;
                }
            }
            if (owner->held_mask != 0u)
                latched_owner_ = winner;
            else if (!owner->has_active_drag && latched_owner_ == winner)
                latched_owner_ = 0;

            if (sdelta != 0)
                owner->pending_scroll = std::clamp(owner->pending_scroll + sdelta, -16, 16);
        }
        return true;
    }

    game_buttons_ = eff_buttons;
    return false;
}

void VirtualPointerRouter::ReadSrmiSnapshot(SrmiPointerSnapshot& out) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    out.active = active_;
    out.overlay_captured = (active_ && current_owner_ != 0);
    out.norm_u = norm_u_;
    out.norm_v = norm_v_;
    out.buttons = (active_ && current_owner_ == 0) ? game_buttons_ : 0u;
}

bool VirtualPointerRouter::Consume(HksrCallbackToken owner_token, HksrVirtualPointerFrame& out_frame) noexcept {
    out_frame = {};
    out_frame.struct_size = sizeof(HksrVirtualPointerFrame);
    if (!owner_token)
        return false;
    std::lock_guard<std::mutex> lock(mutex_);
    auto* owner = FindOwnerLocked(owner_token);
    if (!owner)
        return false;

    out_frame.active = active_ ? 1u : 0u;
    out_frame.is_owner = (active_ && current_owner_ == owner_token) ? 1u : 0u;
    out_frame.client_x = client_x_;
    out_frame.client_y = client_y_;
    out_frame.buttons_held = owner->held_mask;
    out_frame.scroll_delta = owner->pending_scroll;
    owner->pending_scroll = 0;
    out_frame.event_count = owner->event_count;
    for (std::uint32_t i = 0; i < owner->event_count; ++i)
        out_frame.events[i] = owner->events[i];
    owner->event_count = 0;
    return true;
}

void VirtualPointerRouter::Reset() noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    owners_.clear();
    active_ = false;
    active_atomic_.store(false, std::memory_order_release);
    current_owner_ = 0;
    latched_owner_ = 0;
    rearm_mask_ = 0;
    prev_raw_buttons_ = 0;
    game_buttons_ = 0;
    last_scroll_step_ = 0;
}

} // namespace hksr::modhost
