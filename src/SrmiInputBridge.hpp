#pragma once
#include <functional>
#include <string>

namespace hksr::modhost {

// SRMI / 3DMigoto proxy d3d11.dll-local IAT bridge for VR virtual pointer support.
// Scope:
//   - Positively identifies ONLY the SRMI/3DMigoto proxy d3d11.dll (non-System32, co-located with
//     d3dx.ini, importing USER32!GetCursorInfo + GetAsyncKeyState + GetForegroundWindow).
//   - Never touches global USER32.dll exports (zero impact on Unity, ImGui, or other modules).
//   - Process-resident detours inside pinned Hksr.ModHost.dll; Disable() turns them into pure pass-throughs.
class SrmiInputBridge {
  public:
    static bool Install(const std::function<void(const std::string&)>& log) noexcept;
    static void Disable() noexcept;
};

} // namespace hksr::modhost
