#include "DxgiBus.hpp"
#include "SrmiInputBridge.hpp"
#include <d3d11.h>
#include <dxgi1_2.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <mutex>
#include <vector>

namespace hksr::modhost {
namespace {

using Microsoft::WRL::ComPtr;
using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
using Present1Fn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain1*, UINT, UINT, const DXGI_PRESENT_PARAMETERS*);
using ResizeBuffersFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT);

struct PresentEntry {
    HksrCallbackToken token = 0;
    std::int32_t priority = 0;
    HksrPresentCallback on_present = nullptr;
    HksrResizeCallback on_resize = nullptr;
    void* user_data = nullptr;
};

struct WndProcEntry {
    HksrCallbackToken token = 0;
    std::int32_t priority = 0;
    HksrWndProcCallback on_wndproc = nullptr;
    void* user_data = nullptr;
};

struct BusState {
    std::mutex mutex;
    std::function<void(const std::string&)> log;
    std::vector<PresentEntry> present_cbs;
    std::vector<WndProcEntry> wndproc_cbs;
    std::atomic<HksrCallbackToken> next_token{1};
    std::atomic<PresentFn> orig_present{nullptr};
    std::atomic<Present1Fn> orig_present1{nullptr};
    std::atomic<ResizeBuffersFn> orig_resize{nullptr};
    std::atomic<std::uint64_t> frames{0};
    std::atomic<std::uint64_t> frames_present{0};
    std::atomic<std::uint64_t> frames_present1{0};
    std::atomic<std::uint64_t> frames_present1_partial{0};
    std::atomic<std::uint64_t> frames_rejected_chain{0};
    std::atomic<std::uint64_t> frames_rejected_desc{0};
    std::atomic<std::uint64_t> resize_count{0};
    std::atomic<std::uint64_t> wndproc_msgs{0};
    std::atomic<std::uint64_t> wndproc_f7{0};
    std::atomic<std::uint64_t> wndproc_alth{0};
    std::atomic<HWND> primary_hwnd{nullptr};
    IDXGISwapChain* primary_swapchain = nullptr;
    HWND primary_swapchain_hwnd = nullptr;
    std::uint64_t last_primary_ms = 0;
    std::atomic<WNDPROC> orig_wndproc{nullptr};
    HWND hooked_hwnd = nullptr;
    std::mutex wndproc_install_mutex;
    void** vtbl_present_slot = nullptr;
    void** vtbl_present1_slot = nullptr;
    bool started = false;
    bool stopped = false;
    bool logged_first_frame = false;
    bool logged_rejected_chain = false;
    VirtualPointerRouter vp_router;
};

BusState& State() noexcept {
    static auto* s = new BusState();
    return *s;
}

std::string WindowClassUtf8(HWND hwnd) noexcept {
    if (!hwnd)
        return "(null)";
    wchar_t wcls[64]{};
    const int n = GetClassNameW(hwnd, wcls, 64);
    if (n <= 0)
        return "(unknown)";
    std::string out;
    out.reserve(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i)
        out.push_back(wcls[i] < 128 ? static_cast<char>(wcls[i]) : '?');
    return out;
}

std::string ModuleNameForAddress(const void* addr) noexcept {
    if (!addr)
        return "(null)";
    HMODULE mod = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                            reinterpret_cast<LPCWSTR>(addr), &mod) ||
        !mod) {
        return "(unknown)";
    }
    wchar_t path[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(mod, path, MAX_PATH);
    if (!len || len >= MAX_PATH)
        return "(unknown)";
    const wchar_t* slash = std::wcsrchr(path, L'\\');
    const wchar_t* name = slash ? (slash + 1) : path;
    std::string out;
    for (const wchar_t* p = name; *p; ++p)
        out.push_back(*p < 128 ? static_cast<char>(*p) : '?');
    return out;
}

bool PatchVtableSlotAtomic(void** slot, void* expected_orig, void* detour) noexcept {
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

void RestoreVtableSlotAtomic(void** slot, void* detour, void* orig) noexcept {
    if (!slot || !detour || !orig)
        return;
    DWORD old_prot = 0;
    if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &old_prot))
        return;
    (void)InterlockedCompareExchangePointer(slot, orig, detour);
    DWORD dummy_prot = 0;
    (void)VirtualProtect(slot, sizeof(void*), old_prot, &dummy_prot);
}

thread_local unsigned g_depth = 0;
struct DepthGuard {
    DepthGuard() { ++g_depth; }
    ~DepthGuard() { --g_depth; }
};

struct ScopedNamedMutex {
    HANDLE handle = nullptr;
    bool locked = false;
    explicit ScopedNamedMutex(DWORD pid) {
        wchar_t name[96]{};
        std::swprintf(name, 96, L"Local\\HksrDxgiPresentHookInit_%lu", static_cast<unsigned long>(pid));
        handle = CreateMutexW(nullptr, FALSE, name);
        if (handle) {
            const DWORD w = WaitForSingleObject(handle, 5000);
            locked = (w == WAIT_OBJECT_0 || w == WAIT_ABANDONED);
        }
    }
    ~ScopedNamedMutex() {
        if (handle) {
            if (locked)
                ReleaseMutex(handle);
            CloseHandle(handle);
        }
    }
};

LRESULT CALLBACK HostWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto& st = State();
    st.wndproc_msgs.fetch_add(1, std::memory_order_relaxed);
    if (msg == WM_KEYDOWN && wp == VK_F7 && ((lp & (1ll << 30)) == 0))
        st.wndproc_f7.fetch_add(1, std::memory_order_relaxed);
    if ((msg == WM_SYSKEYDOWN || msg == WM_KEYDOWN) && wp == 'H' && (lp & (1ll << 29)))
        st.wndproc_alth.fetch_add(1, std::memory_order_relaxed);

    std::vector<WndProcEntry> snapshot;
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        if (!st.stopped)
            snapshot = st.wndproc_cbs;
    }
    // Dispatch highest-priority first so topmost overlay consumes input before lower layers.
    for (const auto& entry : snapshot) {
        if (!entry.on_wndproc)
            continue;
        try {
            if (entry.on_wndproc(hwnd, msg, wp, lp, entry.user_data) != 0)
                return 0;
        } catch (...) {
        }
    }
    if (WNDPROC orig = st.orig_wndproc.load(std::memory_order_acquire))
        return CallWindowProcW(orig, hwnd, msg, wp, lp);
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void EnsureWndProcHooked(HWND hwnd, const std::function<void(const std::string&)>& log_fn) noexcept {
    if (!hwnd || !IsWindow(hwnd))
        return;
    auto& st = State();
    // Serialize WndProc installation independently of st.mutex so HostWndProc on the UI
    // thread can never deadlock against SetWindowLongPtrW on the render thread.
    std::lock_guard<std::mutex> install_lock(st.wndproc_install_mutex);
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        if (st.stopped || st.hooked_hwnd == hwnd)
            return;
    }

    if (st.hooked_hwnd) {
        if (WNDPROC old_orig = st.orig_wndproc.load(std::memory_order_acquire)) {
            if (IsWindow(st.hooked_hwnd) &&
                GetWindowLongPtrW(st.hooked_hwnd, GWLP_WNDPROC) == reinterpret_cast<LONG_PTR>(&HostWndProc)) {
                SetWindowLongPtrW(st.hooked_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(old_orig));
            }
        }
        st.hooked_hwnd = nullptr;
        st.orig_wndproc.store(nullptr, std::memory_order_release);
    }

    // Pre-populate orig_wndproc before SetWindowLongPtrW so any UI-thread message arriving
    // before SetWindowLongPtrW returns still forwards to the real game WndProc.
    const LONG_PTR current_proc = GetWindowLongPtrW(hwnd, GWLP_WNDPROC);
    if (current_proc == reinterpret_cast<LONG_PTR>(&HostWndProc)) {
        st.hooked_hwnd = hwnd;
        st.primary_hwnd.store(hwnd, std::memory_order_release);
        return;
    }
    st.orig_wndproc.store(reinterpret_cast<WNDPROC>(current_proc), std::memory_order_release);

    SetLastError(0);
    const LONG_PTR prev = SetWindowLongPtrW(hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&HostWndProc));
    const DWORD err = GetLastError();
    if (prev != 0 || err == 0) {
        if (prev != reinterpret_cast<LONG_PTR>(&HostWndProc))
            st.orig_wndproc.store(reinterpret_cast<WNDPROC>(prev), std::memory_order_release);
        st.hooked_hwnd = hwnd;
        st.primary_hwnd.store(hwnd, std::memory_order_release);
        if (log_fn) {
            try {
                char buf[256]{};
                std::snprintf(buf, sizeof(buf),
                              "DxgiBus: HostWndProc attached hwnd=0x%p class=%s prev=0x%p",
                              static_cast<void*>(hwnd), WindowClassUtf8(hwnd).c_str(),
                              reinterpret_cast<void*>(prev));
                log_fn(buf);
            } catch (...) {
            }
        }
    } else if (log_fn) {
        try {
            char buf[256]{};
            std::snprintf(buf, sizeof(buf),
                          "DxgiBus: SetWindowLongPtrW(GWLP_WNDPROC) FAILED hwnd=0x%p class=%s err=%lu",
                          static_cast<void*>(hwnd), WindowClassUtf8(hwnd).c_str(), static_cast<unsigned long>(err));
            log_fn(buf);
        } catch (...) {
        }
    }
}

void DispatchPresent(IDXGISwapChain* chain, UINT flags, const char* via) noexcept {
    if (!chain || g_depth != 1 || (flags & (DXGI_PRESENT_TEST | DXGI_PRESENT_DO_NOT_SEQUENCE)))
        return;
    auto& st = State();
    std::vector<PresentEntry> snapshot;
    HWND output_hwnd = nullptr;
    bool first_frame = false;
    std::string first_detail;
    std::string rejected_detail;
    std::function<void(const std::string&)> log_fn;
    {
        std::unique_lock<std::mutex> lock(st.mutex, std::try_to_lock);
        if (!lock.owns_lock() || st.stopped)
            return;
        const std::uint64_t now_ms = GetTickCount64();
        const bool need_select =
            !st.primary_swapchain || (chain != st.primary_swapchain && (now_ms - st.last_primary_ms) > 2000u);
        bool promote_to_main = false;
        DXGI_SWAP_CHAIN_DESC desc{};
        bool have_desc = false;

        if (!need_select && chain != st.primary_swapchain) {
            // If we locked onto an auxiliary window early, immediately promote once the real
            // main game window (UnityWndClass) presents.
            const HWND main_hwnd = FindProcessMainGameWindow();
            if (main_hwnd && st.primary_swapchain_hwnd != main_hwnd && SUCCEEDED(chain->GetDesc(&desc))) {
                have_desc = true;
                if (desc.OutputWindow == main_hwnd && desc.BufferDesc.Width >= 320 && desc.BufferDesc.Height >= 240)
                    promote_to_main = true;
            }
            if (!promote_to_main) {
                st.frames_rejected_chain.fetch_add(1, std::memory_order_relaxed);
                if (!st.logged_rejected_chain && st.log) {
                    st.logged_rejected_chain = true;
                    log_fn = st.log;
                    if (!have_desc)
                        have_desc = SUCCEEDED(chain->GetDesc(&desc));
                    char buf[256]{};
                    std::snprintf(buf, sizeof(buf),
                                  "DxgiBus: ignored secondary swapchain via=%s chain=0x%p hwnd=0x%p (%ux%u) primary=0x%p primary_hwnd=0x%p",
                                  via ? via : "?", static_cast<void*>(chain),
                                  have_desc ? static_cast<void*>(desc.OutputWindow) : nullptr,
                                  have_desc ? desc.BufferDesc.Width : 0u, have_desc ? desc.BufferDesc.Height : 0u,
                                  static_cast<void*>(st.primary_swapchain), static_cast<void*>(st.primary_swapchain_hwnd));
                    rejected_detail = buf;
                }
                lock.unlock();
                if (!rejected_detail.empty() && log_fn) {
                    try {
                        log_fn(rejected_detail);
                    } catch (...) {
                    }
                }
                return;
            }
        }

        if (need_select || promote_to_main) {
            if (!have_desc && FAILED(chain->GetDesc(&desc))) {
                st.frames_rejected_desc.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            if (!desc.OutputWindow || !IsWindow(desc.OutputWindow) || desc.BufferDesc.Width < 320 ||
                desc.BufferDesc.Height < 240) {
                st.frames_rejected_desc.fetch_add(1, std::memory_order_relaxed);
                return;
            }
            st.primary_swapchain = chain;
            st.primary_swapchain_hwnd = desc.OutputWindow;
            output_hwnd = desc.OutputWindow;
            log_fn = st.log;
            if (!st.logged_first_frame || promote_to_main) {
                st.logged_first_frame = true;
                first_frame = true;
                char buf[320]{};
                std::snprintf(buf, sizeof(buf),
                              "DxgiBus: %s system DXGI Present via=%s chain=0x%p hwnd=0x%p class=%s size=%ux%u swap_effect=%u flags=0x%x",
                              promote_to_main ? "promoted main" : "first", via ? via : "?",
                              static_cast<void*>(chain), static_cast<void*>(desc.OutputWindow),
                              WindowClassUtf8(desc.OutputWindow).c_str(), desc.BufferDesc.Width,
                              desc.BufferDesc.Height, static_cast<unsigned>(desc.SwapEffect), flags);
                first_detail = buf;
            }
        }
        st.last_primary_ms = now_ms;
        snapshot = st.present_cbs;
    }
    if (output_hwnd)
        EnsureWndProcHooked(output_hwnd, log_fn);
    st.frames.fetch_add(1, std::memory_order_relaxed);
    if (first_frame && log_fn && !first_detail.empty()) {
        try {
            log_fn(first_detail);
        } catch (...) {
        }
    }
    for (const auto& entry : snapshot) {
        if (!entry.on_present)
            continue;
        try {
            entry.on_present(chain, entry.user_data);
        } catch (...) {
        }
    }
}

HRESULT STDMETHODCALLTYPE DetourPresent(IDXGISwapChain* chain, UINT interval, UINT flags) {
    DepthGuard guard;
    State().frames_present.fetch_add(1, std::memory_order_relaxed);
    DispatchPresent(chain, flags, "Present");
    if (auto* orig = State().orig_present.load(std::memory_order_acquire))
        return orig(chain, interval, flags);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DetourPresent1(IDXGISwapChain1* chain, UINT interval, UINT flags,
                                         const DXGI_PRESENT_PARAMETERS* params) {
    DepthGuard guard;
    State().frames_present1.fetch_add(1, std::memory_order_relaxed);
    const bool partial = params && (params->DirtyRectsCount != 0 || params->pScrollRect || params->pScrollOffset);
    if (partial)
        State().frames_present1_partial.fetch_add(1, std::memory_order_relaxed);
    else
        DispatchPresent(chain, flags, "Present1");
    if (auto* orig = State().orig_present1.load(std::memory_order_acquire))
        return orig(chain, interval, flags, params);
    return S_OK;
}

HRESULT STDMETHODCALLTYPE DetourResizeBuffers(IDXGISwapChain* chain, UINT buffer_count, UINT width, UINT height,
                                              DXGI_FORMAT new_format, UINT swapchain_flags) {
    std::vector<PresentEntry> snapshot;
    std::function<void(const std::string&)> log_fn;
    {
        auto& st = State();
        st.resize_count.fetch_add(1, std::memory_order_relaxed);
        std::lock_guard<std::mutex> lock(st.mutex);
        if (st.primary_swapchain == chain) {
            st.primary_swapchain = nullptr;
            st.primary_swapchain_hwnd = nullptr;
        }
        if (!st.stopped) {
            snapshot = st.present_cbs;
            log_fn = st.log;
        }
    }
    if (log_fn) {
        try {
            char buf[192]{};
            std::snprintf(buf, sizeof(buf), "DxgiBus: ResizeBuffers chain=0x%p size=%ux%u count=%u",
                          static_cast<void*>(chain), width, height, buffer_count);
            log_fn(buf);
        } catch (...) {
        }
    }
    for (const auto& entry : snapshot) {
        if (!entry.on_resize)
            continue;
        try {
            entry.on_resize(chain, entry.user_data);
        } catch (...) {
        }
    }
    if (auto* orig = State().orig_resize.load(std::memory_order_acquire))
        return orig(chain, buffer_count, width, height, new_format, swapchain_flags);
    return S_OK;
}

struct DummyWindow {
    HWND hwnd = nullptr;
    DummyWindow() {
        hwnd = CreateWindowExW(0, L"STATIC", L"HksrModHostDxgiProbe", WS_OVERLAPPED, 0, 0, 8, 8, nullptr, nullptr,
                               GetModuleHandleW(nullptr), nullptr);
    }
    ~DummyWindow() {
        if (hwnd)
            DestroyWindow(hwnd);
    }
};

} // namespace

DxgiBus& DxgiBus::Instance() noexcept {
    static DxgiBus bus;
    return bus;
}

bool DxgiBus::Start(std::function<void(const std::string&)> log) noexcept {
    auto& st = State();
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        if (st.started || st.stopped)
            return st.started;
        st.started = true;
        st.log = std::move(log);
    }

    auto emit = [&](const std::string& msg) {
        if (st.log) {
            try {
                st.log(msg);
            } catch (...) {
            }
        }
    };

    ScopedNamedMutex proc_lock(GetCurrentProcessId());
    if (!proc_lock.locked) {
        emit("DxgiBus: timed out acquiring DXGI hook-init mutex");
        return false;
    }

    wchar_t sysdir[MAX_PATH]{};
    const UINT len = GetSystemDirectoryW(sysdir, MAX_PATH);
    if (!len || len >= MAX_PATH) {
        emit("DxgiBus: GetSystemDirectoryW failed");
        return false;
    }
    const std::wstring d3d_path = std::wstring(sysdir) + L"\\d3d11.dll";
    HMODULE mod = LoadLibraryExW(d3d_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!mod) {
        emit("DxgiBus: LoadLibraryExW(system32\\d3d11.dll) failed");
        return false;
    }
    auto* create_fn = reinterpret_cast<decltype(&D3D11CreateDeviceAndSwapChain)>(
        GetProcAddress(mod, "D3D11CreateDeviceAndSwapChain"));
    if (!create_fn) {
        emit("DxgiBus: D3D11CreateDeviceAndSwapChain missing");
        return false;
    }

    DummyWindow probe;
    if (!probe.hwnd) {
        emit("DxgiBus: probe window failed");
        return false;
    }
    DXGI_SWAP_CHAIN_DESC desc{};
    desc.BufferDesc.Width = 8;
    desc.BufferDesc.Height = 8;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 1;
    desc.OutputWindow = probe.hwnd;
    desc.Windowed = TRUE;

    ComPtr<IDXGISwapChain> chain;
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(create_fn(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &desc, &chain, &dev,
                         nullptr, &ctx))) {
        emit("DxgiBus: WARP swapchain creation failed");
        return false;
    }
    ComPtr<IDXGISwapChain1> chain1;
    if (FAILED(chain.As(&chain1))) {
        emit("DxgiBus: QueryInterface IDXGISwapChain1 failed");
        return false;
    }

    void** vtbl = *reinterpret_cast<void***>(chain.Get());
    void** vtbl1 = *reinterpret_cast<void***>(chain1.Get());
    if (!vtbl || !vtbl1 || !vtbl[8] || !vtbl[13] || !vtbl1[22] || vtbl[8] == vtbl1[22]) {
        emit("DxgiBus: invalid DXGI swapchain vtable");
        return false;
    }

    // Keep dxgi.dll pinned for the lifetime of the process alongside system d3d11.dll.
    const std::wstring dxgi_path = std::wstring(sysdir) + L"\\dxgi.dll";
    (void)LoadLibraryExW(dxgi_path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);

    // Patch the COM vtable slots instead of inline-patching dxgi.dll code prologues.
    // Third-party overlays (e.g. NVIDIA Overlay / Discord) install and re-install inline
    // "mov rax, imm64; jmp rax" detours on CDXGISwapChain::Present after ResizeBuffers,
    // which wipes out inline MinHook jumps; COM vtable hooks sit cleanly upstream of
    // dxgi.dll prologues and never collide with inline hookers.
    void* orig_p_raw = vtbl[8];
    void* orig_r_raw = vtbl[13];
    void* orig_p1_raw = vtbl1[22];

    st.orig_present.store(reinterpret_cast<PresentFn>(orig_p_raw), std::memory_order_release);
    st.orig_resize.store(reinterpret_cast<ResizeBuffersFn>(orig_r_raw), std::memory_order_release);
    st.orig_present1.store(reinterpret_cast<Present1Fn>(orig_p1_raw), std::memory_order_release);

    const bool ok_p = PatchVtableSlotAtomic(&vtbl[8], orig_p_raw, reinterpret_cast<void*>(&DetourPresent));
    const bool ok_r = ok_p && PatchVtableSlotAtomic(&vtbl[13], orig_r_raw, reinterpret_cast<void*>(&DetourResizeBuffers));
    const bool ok_p1 = ok_r && PatchVtableSlotAtomic(&vtbl1[22], orig_p1_raw, reinterpret_cast<void*>(&DetourPresent1));

    if (!ok_p || !ok_r || !ok_p1) {
        if (ok_p1)
            RestoreVtableSlotAtomic(&vtbl1[22], reinterpret_cast<void*>(&DetourPresent1), orig_p1_raw);
        if (ok_r)
            RestoreVtableSlotAtomic(&vtbl[13], reinterpret_cast<void*>(&DetourResizeBuffers), orig_r_raw);
        if (ok_p)
            RestoreVtableSlotAtomic(&vtbl[8], reinterpret_cast<void*>(&DetourPresent), orig_p_raw);
        st.orig_present.store(nullptr, std::memory_order_release);
        st.orig_resize.store(nullptr, std::memory_order_release);
        st.orig_present1.store(nullptr, std::memory_order_release);
        emit("DxgiBus: COM vtable slot patch failed");
        return false;
    }

    st.vtbl_present_slot = &vtbl[8];
    st.vtbl_present1_slot = &vtbl1[22];

    char msg_buf[256]{};
    std::snprintf(msg_buf, sizeof(msg_buf),
                  "DxgiBus: shared DXGI Present/Present1/ResizeBuffers COM vtable hooks installed (vtbl=0x%p orig_p=0x%p[%s])",
                  static_cast<void*>(vtbl), orig_p_raw, ModuleNameForAddress(orig_p_raw).c_str());
    emit(msg_buf);
    (void)SrmiInputBridge::Install(emit);
    return true;
}

void DxgiBus::Stop() noexcept {
    SrmiInputBridge::Disable();
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.stopped = true;
    // Keep HostWndProc as a pass-through forwarder (module is pinned) so we
    // never unhook any third-party WNDPROC chained after us.
    st.present_cbs.clear();
    st.wndproc_cbs.clear();
    st.primary_swapchain = nullptr;
    st.primary_swapchain_hwnd = nullptr;
    st.vp_router.Reset();
}

HksrCallbackToken DxgiBus::RegisterPresent(std::int32_t priority,
                                           HksrPresentCallback on_present,
                                           HksrResizeCallback on_resize,
                                           void* user_data) noexcept {
    if (!on_present && !on_resize)
        return 0;
    auto& st = State();
    const auto token = st.next_token.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(st.mutex);
    st.present_cbs.push_back({token, priority, on_present, on_resize, user_data});
    std::stable_sort(st.present_cbs.begin(), st.present_cbs.end(),
                     [](const PresentEntry& a, const PresentEntry& b) { return a.priority < b.priority; });
    return token;
}

void DxgiBus::UnregisterPresent(HksrCallbackToken token) noexcept {
    if (!token)
        return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.present_cbs.erase(
        std::remove_if(st.present_cbs.begin(), st.present_cbs.end(),
                       [token](const PresentEntry& e) { return e.token == token; }),
        st.present_cbs.end());
}

HksrCallbackToken DxgiBus::RegisterWndProc(std::int32_t priority,
                                           HksrWndProcCallback on_wndproc,
                                           void* user_data) noexcept {
    if (!on_wndproc)
        return 0;
    auto& st = State();
    const auto token = st.next_token.fetch_add(1, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lock(st.mutex);
    st.wndproc_cbs.push_back({token, priority, on_wndproc, user_data});
    // Higher priority runs first (topmost overlay consumes input first).
    std::stable_sort(st.wndproc_cbs.begin(), st.wndproc_cbs.end(),
                     [](const WndProcEntry& a, const WndProcEntry& b) { return a.priority > b.priority; });
    return token;
}

void DxgiBus::UnregisterWndProc(HksrCallbackToken token) noexcept {
    if (!token)
        return;
    auto& st = State();
    std::lock_guard<std::mutex> lock(st.mutex);
    st.wndproc_cbs.erase(
        std::remove_if(st.wndproc_cbs.begin(), st.wndproc_cbs.end(),
                       [token](const WndProcEntry& e) { return e.token == token; }),
        st.wndproc_cbs.end());
}

HksrCallbackToken DxgiBus::RegisterVirtualPointerOwner(std::int32_t priority) noexcept {
    return State().vp_router.RegisterOwner(priority);
}

void DxgiBus::UnregisterVirtualPointerOwner(HksrCallbackToken owner_token) noexcept {
    State().vp_router.UnregisterOwner(owner_token);
}

void DxgiBus::UpdateVirtualPointerLayout(HksrCallbackToken owner_token,
                                         bool visible,
                                         float display_w,
                                         float display_h,
                                         const HksrVirtualPointerRect* rects,
                                         std::size_t rect_count,
                                         bool has_active_drag) noexcept {
    State().vp_router.UpdateOwnerLayout(owner_token, visible, display_w, display_h, rects, rect_count, has_active_drag);
}

bool DxgiBus::PublishVirtualPointer(const HksrVirtualPointerPublish& state) noexcept {
    float fw = 0.0f, fh = 0.0f;
    if (HWND hwnd = State().primary_hwnd.load(std::memory_order_acquire)) {
        RECT rc{};
        if (GetClientRect(hwnd, &rc) && (rc.right - rc.left) >= 64 && (rc.bottom - rc.top) >= 64) {
            fw = static_cast<float>(rc.right - rc.left);
            fh = static_cast<float>(rc.bottom - rc.top);
        }
    }
    return State().vp_router.Publish(state, fw, fh);
}

bool DxgiBus::ConsumeVirtualPointer(HksrCallbackToken owner_token, HksrVirtualPointerFrame& out_frame) noexcept {
    return State().vp_router.Consume(owner_token, out_frame);
}

void DxgiBus::ReadSrmiPointerSnapshot(SrmiPointerSnapshot& out) const noexcept {
    State().vp_router.ReadSrmiSnapshot(out);
}

bool DxgiBus::IsVirtualPointerActive() const noexcept {
    return State().vp_router.IsActive();
}

bool DxgiBus::IsReady() const noexcept {
    return State().frames.load(std::memory_order_acquire) > 0;
}

std::uint64_t DxgiBus::FrameCount() const noexcept {
    return State().frames.load(std::memory_order_acquire);
}

HWND DxgiBus::PrimaryWindow() const noexcept {
    return State().primary_hwnd.load(std::memory_order_acquire);
}

std::string DxgiBus::DiagnosticSummary() const {
    auto& st = State();
    const HWND hwnd = st.primary_hwnd.load(std::memory_order_acquire);
    const LONG_PTR cur_wp = (hwnd && IsWindow(hwnd)) ? GetWindowLongPtrW(hwnd, GWLP_WNDPROC) : 0;
    const bool wp_is_host = (cur_wp == reinterpret_cast<LONG_PTR>(&HostWndProc));
    std::size_t present_cnt = 0;
    std::size_t wndproc_cnt = 0;
    {
        std::lock_guard<std::mutex> lock(st.mutex);
        present_cnt = st.present_cbs.size();
        wndproc_cnt = st.wndproc_cbs.size();
    }
    char buf[512]{};
    std::snprintf(buf, sizeof(buf),
                  "frames=%llu (p=%llu p1=%llu partial=%llu rej_chain=%llu rej_desc=%llu resize=%llu) "
                  "wndproc_msgs=%llu (f7=%llu alth=%llu) hwnd=0x%p (%s) gwlp_is_host=%d gwlp=0x%p cbs=(p=%zu w=%zu)",
                  static_cast<unsigned long long>(st.frames.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(st.frames_present.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(st.frames_present1.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(st.frames_present1_partial.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(st.frames_rejected_chain.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(st.frames_rejected_desc.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(st.resize_count.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(st.wndproc_msgs.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(st.wndproc_f7.load(std::memory_order_relaxed)),
                  static_cast<unsigned long long>(st.wndproc_alth.load(std::memory_order_relaxed)),
                  static_cast<void*>(hwnd), WindowClassUtf8(hwnd).c_str(), wp_is_host ? 1 : 0,
                  reinterpret_cast<void*>(cur_wp), present_cnt, wndproc_cnt);
    return buf;
}

bool DxgiBus::DetectPresentHookTamper(std::string* out_detail) const {
    auto& st = State();
    if (!st.vtbl_present_slot || !st.vtbl_present1_slot)
        return false;
    void* cur_p = *st.vtbl_present_slot;
    void* cur_p1 = *st.vtbl_present1_slot;
    const bool p_changed = (cur_p != reinterpret_cast<void*>(&DetourPresent));
    const bool p1_changed = (cur_p1 != reinterpret_cast<void*>(&DetourPresent1));
    if (!p_changed && !p1_changed)
        return false;
    if (out_detail) {
        char buf[256]{};
        std::snprintf(buf, sizeof(buf), "vtbl[8]=0x%p(%s) vtbl[22]=0x%p(%s)", cur_p,
                      ModuleNameForAddress(cur_p).c_str(), cur_p1, ModuleNameForAddress(cur_p1).c_str());
        *out_detail = buf;
    }
    return true;
}

HWND FindProcessMainGameWindow() noexcept {
    struct Search {
        DWORD pid;
        HWND found = nullptr;
    } ctx{GetCurrentProcessId(), nullptr};

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            auto* s = reinterpret_cast<Search*>(lp);
            DWORD wpid = 0;
            GetWindowThreadProcessId(hwnd, &wpid);
            if (wpid != s->pid || !IsWindowVisible(hwnd))
                return TRUE;
            RECT rc{};
            if (!GetClientRect(hwnd, &rc) || (rc.right - rc.left) < 320 || (rc.bottom - rc.top) < 240)
                return TRUE;
            wchar_t cls[64]{};
            GetClassNameW(hwnd, cls, 64);
            // Prefer UnityWndClass if present; otherwise accept first large visible window of this process.
            if (wcscmp(cls, L"UnityWndClass") == 0) {
                s->found = hwnd;
                return FALSE;
            }
            if (!s->found)
                s->found = hwnd;
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&ctx));
    return ctx.found;
}

} // namespace hksr::modhost
