#include "PluginLoader.hpp"
#include <Windows.h>
#include <atomic>
#include <filesystem>

namespace {

struct HostRuntime {
    HMODULE self_module = nullptr;
    std::atomic<bool> stop{false};
    std::unique_ptr<hksr::modhost::PluginLoader> loader;
};

HostRuntime* g_runtime = nullptr;

DWORD WINAPI WorkerProc(LPVOID param) {
    auto* rt = static_cast<HostRuntime*>(param);
    if (!rt)
        return 0;
    try {
        wchar_t dll_path[32768]{};
        const DWORD len = GetModuleFileNameW(rt->self_module, dll_path, 32768);
        wchar_t exe_path[32768]{};
        const DWORD exe_len = GetModuleFileNameW(nullptr, exe_path, 32768);
        if (len > 0 && len < 32768 && exe_len > 0 && exe_len < 32768) {
            const auto host_dir = std::filesystem::path(dll_path).parent_path();
            const auto game_dir = std::filesystem::path(exe_path).parent_path();
            rt->loader = std::make_unique<hksr::modhost::PluginLoader>(host_dir, game_dir);
            rt->loader->Run(rt->stop);
        }
    } catch (...) {
    }
    return 0;
}

} // namespace

// Exported probe so plugins can check (outside DllMain or safely) whether ModHost manages this process.
extern "C" __declspec(dllexport) unsigned __cdecl HksrModHost_AbiVersion() {
    return HKSR_MOD_HOST_ABI_VERSION;
}

BOOL WINAPI DllMain(HINSTANCE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        HMODULE pinned = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&DllMain), &pinned);
        g_runtime = new HostRuntime();
        g_runtime->self_module = module;
        HANDLE th = CreateThread(nullptr, 0, &WorkerProc, g_runtime, 0, nullptr);
        if (th)
            CloseHandle(th);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_runtime)
            g_runtime->stop.store(true, std::memory_order_release);
    }
    return TRUE;
}
