#include "SrmiInputBridge.hpp"
#include "DxgiBus.hpp"
#include <Windows.h>
#include <Psapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <vector>

namespace hksr::modhost {
namespace {

using GetCursorInfoFn = BOOL(WINAPI*)(PCURSORINFO);
using GetCursorPosFn = BOOL(WINAPI*)(LPPOINT);
using GetAsyncKeyStateFn = SHORT(WINAPI*)(int);
using GetForegroundWindowFn = HWND(WINAPI*)();

struct SrmiBridgeState {
    std::atomic<bool> installed{false};
    std::atomic<bool> enabled{false};
    std::atomic<GetCursorInfoFn> orig_get_cursor_info{nullptr};
    std::atomic<GetCursorPosFn> orig_get_cursor_pos{nullptr};
    std::atomic<GetAsyncKeyStateFn> orig_get_async_key_state{nullptr};
    std::atomic<GetForegroundWindowFn> orig_get_foreground_window{nullptr};
};

// Process-resident (module is pinned via GET_MODULE_HANDLE_EX_FLAG_PIN in DllMain)
// so concurrent SRMI calls can never race teardown of state or saved originals.
SrmiBridgeState& BridgeState() noexcept {
    static auto* s = new SrmiBridgeState();
    return *s;
}

bool ComputeVirtualScreenPoint(HWND hwnd, float norm_u, float norm_v, POINT& out_pt) noexcept {
    if (!hwnd || !IsWindow(hwnd))
        return false;
    RECT rc{};
    if (!GetClientRect(hwnd, &rc))
        return false;
    const LONG w = rc.right - rc.left;
    const LONG h = rc.bottom - rc.top;
    if (w <= 0 || h <= 0)
        return false;
    const float u = std::isfinite(norm_u) ? std::clamp(norm_u, 0.0f, 1.0f) : 0.5f;
    const float v = std::isfinite(norm_v) ? std::clamp(norm_v, 0.0f, 1.0f) : 0.5f;
    LONG px = static_cast<LONG>(std::lround(u * static_cast<float>(std::max<LONG>(1, w - 1))));
    LONG py = static_cast<LONG>(std::lround(v * static_cast<float>(std::max<LONG>(1, h - 1))));
    // Keep cursor_x/cursor_y strictly non-zero when possible (3DMigoto menus check cursor_x != 0 && cursor_y != 0).
    if (w >= 2)
        px = std::clamp<LONG>(px, 1, w - 1);
    else
        px = 0;
    if (h >= 2)
        py = std::clamp<LONG>(py, 1, h - 1);
    else
        py = 0;
    POINT pt{px, py};
    if (!ClientToScreen(hwnd, &pt))
        return false;
    out_pt = pt;
    return true;
}

BOOL WINAPI DetourSrmiGetCursorInfo(PCURSORINFO pci) noexcept {
    auto& st = BridgeState();
    auto* orig = st.orig_get_cursor_info.load(std::memory_order_acquire);
    if (!orig)
        return FALSE;
    if (!pci || pci->cbSize < sizeof(CURSORINFO))
        return orig(pci);

    const BOOL ok = orig(pci);
    if (!ok || !st.enabled.load(std::memory_order_acquire))
        return ok;

    SrmiPointerSnapshot snap{};
    DxgiBus::Instance().ReadSrmiPointerSnapshot(snap);
    if (!snap.active)
        return ok;

    if (snap.overlay_captured) {
        // ImGui owns virtual pointer: keep SRMI cursor offscreen so physical mouse cannot leak in.
        pci->ptScreenPos = POINT{-10000, -10000};
        return ok;
    }

    POINT pt{};
    if (ComputeVirtualScreenPoint(DxgiBus::Instance().PrimaryWindow(), snap.norm_u, snap.norm_v, pt)) {
        pci->ptScreenPos = pt;
        pci->flags |= CURSOR_SHOWING;
    }
    return ok;
}

BOOL WINAPI DetourSrmiGetCursorPos(LPPOINT lpPoint) noexcept {
    auto& st = BridgeState();
    auto* orig = st.orig_get_cursor_pos.load(std::memory_order_acquire);
    if (!orig)
        return FALSE;
    if (!lpPoint)
        return orig(lpPoint);

    const BOOL ok = orig(lpPoint);
    if (!ok || !st.enabled.load(std::memory_order_acquire))
        return ok;

    SrmiPointerSnapshot snap{};
    DxgiBus::Instance().ReadSrmiPointerSnapshot(snap);
    if (!snap.active)
        return ok;

    if (snap.overlay_captured) {
        *lpPoint = POINT{-10000, -10000};
        return ok;
    }

    POINT pt{};
    if (ComputeVirtualScreenPoint(DxgiBus::Instance().PrimaryWindow(), snap.norm_u, snap.norm_v, pt))
        *lpPoint = pt;
    return ok;
}

SHORT WINAPI DetourSrmiGetAsyncKeyState(int vKey) noexcept {
    auto& st = BridgeState();
    auto* orig = st.orig_get_async_key_state.load(std::memory_order_acquire);
    if (!orig)
        return 0;
    if (!st.enabled.load(std::memory_order_acquire))
        return orig(vKey);

    SrmiPointerSnapshot snap{};
    DxgiBus::Instance().ReadSrmiPointerSnapshot(snap);
    if (!snap.active)
        return orig(vKey);

    if (vKey == VK_LBUTTON) {
        if (snap.overlay_captured)
            return 0;
        return (snap.buttons & HKSR_VP_BTN_LEFT) ? static_cast<SHORT>(0x8000) : static_cast<SHORT>(0);
    }
    if (vKey == VK_RBUTTON) {
        if (snap.overlay_captured)
            return 0;
        return (snap.buttons & HKSR_VP_BTN_RIGHT) ? static_cast<SHORT>(0x8000) : static_cast<SHORT>(0);
    }
    // Suppress physical middle/side mouse buttons while VR virtual pointer is active.
    if (vKey == VK_MBUTTON || vKey == VK_XBUTTON1 || vKey == VK_XBUTTON2)
        return 0;

    // For keyboard keys: if StarRail is unfocused, return 0 so desktop typing in other apps never
    // triggers SRMI hotkeys even while GetForegroundWindow is virtualized for VR mouse clicks.
    auto* orig_fg = st.orig_get_foreground_window.load(std::memory_order_acquire);
    HWND game_hwnd = DxgiBus::Instance().PrimaryWindow();
    if (orig_fg && game_hwnd && orig_fg() != game_hwnd)
        return 0;

    return orig(vKey);
}

HWND WINAPI DetourSrmiGetForegroundWindow() noexcept {
    auto& st = BridgeState();
    auto* orig = st.orig_get_foreground_window.load(std::memory_order_acquire);
    if (!orig)
        return nullptr;
    if (!st.enabled.load(std::memory_order_acquire))
        return orig();

    SrmiPointerSnapshot snap{};
    DxgiBus::Instance().ReadSrmiPointerSnapshot(snap);
    if (!snap.active || snap.overlay_captured)
        return orig();

    HWND game_hwnd = DxgiBus::Instance().PrimaryWindow();
    if (game_hwnd && IsWindow(game_hwnd))
        return game_hwnd;
    return orig();
}

std::wstring ToLowerW(std::wstring s) {
    for (auto& ch : s)
        ch = static_cast<wchar_t>(std::towlower(ch));
    return s;
}

bool IsSystemDirPath(const std::filesystem::path& dir) {
    wchar_t sys[MAX_PATH]{};
    const UINT slen = GetSystemDirectoryW(sys, MAX_PATH);
    if (slen > 0 && slen < MAX_PATH) {
        const auto a = ToLowerW(dir.lexically_normal().wstring());
        const auto b = ToLowerW(std::filesystem::path(sys).lexically_normal().wstring());
        if (a == b)
            return true;
    }
    wchar_t wow[MAX_PATH]{};
    const UINT wlen = GetSystemWow64DirectoryW(wow, MAX_PATH);
    if (wlen > 0 && wlen < MAX_PATH) {
        const auto a = ToLowerW(dir.lexically_normal().wstring());
        const auto b = ToLowerW(std::filesystem::path(wow).lexically_normal().wstring());
        if (a == b)
            return true;
    }
    return false;
}

struct IatSlot {
    void** slot = nullptr;
    void* current = nullptr;
};

struct SrmiIatSlots {
    IatSlot get_cursor_info;
    IatSlot get_cursor_pos;
    IatSlot get_async_key_state;
    IatSlot get_foreground_window;
};

bool LocateUser32IatSlotsSeh(HMODULE mod, SrmiIatSlots& out) noexcept {
    out = {};
    if (!mod)
        return false;
    __try {
        const auto* base = reinterpret_cast<const unsigned char*>(mod);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE)
            return false;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE)
            return false;
        const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
        if (!dir.VirtualAddress || !dir.Size)
            return false;

        const auto* desc = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
        for (; desc->Name != 0; ++desc) {
            const char* dll_name = reinterpret_cast<const char*>(base + desc->Name);
            if (!dll_name || _stricmp(dll_name, "USER32.dll") != 0)
                continue;
            const auto* ilt = reinterpret_cast<const IMAGE_THUNK_DATA64*>(
                base + (desc->OriginalFirstThunk ? desc->OriginalFirstThunk : desc->FirstThunk));
            auto* iat = reinterpret_cast<IMAGE_THUNK_DATA64*>(const_cast<unsigned char*>(base) + desc->FirstThunk);
            for (; ilt->u1.AddressOfData != 0; ++ilt, ++iat) {
                if (IMAGE_SNAP_BY_ORDINAL64(ilt->u1.Ordinal))
                    continue;
                const auto* imp = reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + ilt->u1.AddressOfData);
                const char* fn = reinterpret_cast<const char*>(imp->Name);
                void** slot = reinterpret_cast<void**>(&iat->u1.Function);
                void* cur = *slot;
                if (std::strcmp(fn, "GetCursorInfo") == 0)
                    out.get_cursor_info = {slot, cur};
                else if (std::strcmp(fn, "GetCursorPos") == 0)
                    out.get_cursor_pos = {slot, cur};
                else if (std::strcmp(fn, "GetAsyncKeyState") == 0)
                    out.get_async_key_state = {slot, cur};
                else if (std::strcmp(fn, "GetForegroundWindow") == 0)
                    out.get_foreground_window = {slot, cur};
            }
        }
        return (out.get_cursor_info.slot != nullptr && out.get_async_key_state.slot != nullptr &&
                out.get_foreground_window.slot != nullptr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = {};
        return false;
    }
}

bool PatchIatSlotAtomic(void** slot, void* expected_orig, void* detour) noexcept {
    if (!slot || !expected_orig || !detour || expected_orig == detour)
        return false;
    DWORD old_prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot))
        return false;
    void* prev = InterlockedCompareExchangePointer(slot, detour, expected_orig);
    DWORD dummy_prot = 0;
    (void)VirtualProtect(slot, sizeof(void*), old_prot, &dummy_prot);
    return (prev == expected_orig);
}

void RestoreIatSlotAtomic(void** slot, void* detour, void* orig) noexcept {
    if (!slot || !detour || !orig)
        return;
    DWORD old_prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot))
        return;
    (void)InterlockedCompareExchangePointer(slot, orig, detour);
    DWORD dummy_prot = 0;
    (void)VirtualProtect(slot, sizeof(void*), old_prot, &dummy_prot);
}

HMODULE FindSrmiProxyModule(SrmiIatSlots& out_slots, std::filesystem::path& out_path) {
    DWORD needed = 0;
    std::vector<HMODULE> mods(256);
    if (!EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)),
                            &needed)) {
        return nullptr;
    }
    const std::size_t count = needed / sizeof(HMODULE);
    if (count > mods.size()) {
        mods.resize(count);
        if (!EnumProcessModules(GetCurrentProcess(), mods.data(), static_cast<DWORD>(mods.size() * sizeof(HMODULE)),
                                &needed)) {
            return nullptr;
        }
    } else {
        mods.resize(count);
    }

    for (HMODULE m : mods) {
        if (!m)
            continue;
        wchar_t path_buf[MAX_PATH]{};
        const DWORD len = GetModuleFileNameW(m, path_buf, MAX_PATH);
        if (!len || len >= MAX_PATH)
            continue;
        const std::filesystem::path p(path_buf);
        if (ToLowerW(p.filename().wstring()) != L"d3d11.dll")
            continue;
        const auto dir = p.parent_path();
        if (IsSystemDirPath(dir))
            continue;
        std::error_code ec;
        if (!std::filesystem::is_regular_file(dir / L"d3dx.ini", ec) || ec)
            continue;
        SrmiIatSlots slots{};
        if (!LocateUser32IatSlotsSeh(m, slots))
            continue;
        out_slots = slots;
        out_path = p;
        return m;
    }
    return nullptr;
}

} // namespace

bool SrmiInputBridge::Install(const std::function<void(const std::string&)>& log) noexcept {
    auto& st = BridgeState();
    if (st.installed.load(std::memory_order_acquire)) {
        st.enabled.store(true, std::memory_order_release);
        return true;
    }

    try {
        SrmiIatSlots slots{};
        std::filesystem::path srmi_path;
        HMODULE srmi_mod = FindSrmiProxyModule(slots, srmi_path);
        if (!srmi_mod) {
            if (log)
                log("SrmiInputBridge: no SRMI/3DMigoto proxy d3d11.dll detected (skipped)");
            return false;
        }

        // Prevent reinstalling a detour over itself.
        if (slots.get_cursor_info.current == reinterpret_cast<void*>(&DetourSrmiGetCursorInfo) ||
            slots.get_async_key_state.current == reinterpret_cast<void*>(&DetourSrmiGetAsyncKeyState) ||
            slots.get_foreground_window.current == reinterpret_cast<void*>(&DetourSrmiGetForegroundWindow)) {
            st.installed.store(true, std::memory_order_release);
            st.enabled.store(true, std::memory_order_release);
            return true;
        }

        // Save originals BEFORE publishing any detour (release semantics so detours never see null).
        st.orig_get_cursor_info.store(reinterpret_cast<GetCursorInfoFn>(slots.get_cursor_info.current),
                                      std::memory_order_release);
        if (slots.get_cursor_pos.slot && slots.get_cursor_pos.current) {
            st.orig_get_cursor_pos.store(reinterpret_cast<GetCursorPosFn>(slots.get_cursor_pos.current),
                                         std::memory_order_release);
        }
        st.orig_get_async_key_state.store(reinterpret_cast<GetAsyncKeyStateFn>(slots.get_async_key_state.current),
                                          std::memory_order_release);
        st.orig_get_foreground_window.store(
            reinterpret_cast<GetForegroundWindowFn>(slots.get_foreground_window.current), std::memory_order_release);

        const bool ok_ci = PatchIatSlotAtomic(slots.get_cursor_info.slot, slots.get_cursor_info.current,
                                              reinterpret_cast<void*>(&DetourSrmiGetCursorInfo));
        const bool ok_aks = PatchIatSlotAtomic(slots.get_async_key_state.slot, slots.get_async_key_state.current,
                                               reinterpret_cast<void*>(&DetourSrmiGetAsyncKeyState));
        const bool ok_fg = PatchIatSlotAtomic(slots.get_foreground_window.slot, slots.get_foreground_window.current,
                                              reinterpret_cast<void*>(&DetourSrmiGetForegroundWindow));
        bool ok_cp = false;
        if (ok_ci && ok_aks && ok_fg && slots.get_cursor_pos.slot && slots.get_cursor_pos.current) {
            ok_cp = PatchIatSlotAtomic(slots.get_cursor_pos.slot, slots.get_cursor_pos.current,
                                       reinterpret_cast<void*>(&DetourSrmiGetCursorPos));
        }

        if (!ok_ci || !ok_aks || !ok_fg) {
            if (ok_ci)
                RestoreIatSlotAtomic(slots.get_cursor_info.slot, reinterpret_cast<void*>(&DetourSrmiGetCursorInfo),
                                     slots.get_cursor_info.current);
            if (ok_aks)
                RestoreIatSlotAtomic(slots.get_async_key_state.slot,
                                     reinterpret_cast<void*>(&DetourSrmiGetAsyncKeyState),
                                     slots.get_async_key_state.current);
            if (ok_fg)
                RestoreIatSlotAtomic(slots.get_foreground_window.slot,
                                     reinterpret_cast<void*>(&DetourSrmiGetForegroundWindow),
                                     slots.get_foreground_window.current);
            if (log)
                log("SrmiInputBridge: partial IAT patch rolled back cleanly");
            return false;
        }

        st.installed.store(true, std::memory_order_release);
        st.enabled.store(true, std::memory_order_release);
        if (log) {
            log("SrmiInputBridge: SRMI proxy IAT virtual pointer bridge active (" + srmi_path.u8string() +
                ", cursor_pos=" + std::to_string(ok_cp ? 1 : 0) + ")");
        }
        return true;
    } catch (...) {
        return false;
    }
}

void SrmiInputBridge::Disable() noexcept {
    // Keep saved originals valid permanently (module is pinned); detours immediately become pure pass-throughs.
    BridgeState().enabled.store(false, std::memory_order_release);
}

} // namespace hksr::modhost
