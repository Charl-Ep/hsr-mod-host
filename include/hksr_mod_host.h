#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define HKSR_MOD_HOST_ABI_VERSION 1u

typedef enum HksrLogLevel {
    HKSR_LOG_DEBUG = 0,
    HKSR_LOG_INFO = 1,
    HKSR_LOG_WARN = 2,
    HKSR_LOG_ERROR = 3
} HksrLogLevel;

typedef enum HksrPluginState {
    HKSR_PLUGIN_STATE_LOADING = 0,
    HKSR_PLUGIN_STATE_WAITING = 1,
    HKSR_PLUGIN_STATE_READY = 2,
    HKSR_PLUGIN_STATE_ERROR = 3,
    HKSR_PLUGIN_STATE_INCOMPATIBLE = 4
} HksrPluginState;

/* Forward declaration so plugins do not need <d3d11.h> / <dxgi.h> just to include this header. */
struct IDXGISwapChain;

typedef void (*HksrPresentCallback)(struct IDXGISwapChain* swap_chain, void* user_data);
typedef void (*HksrResizeCallback)(struct IDXGISwapChain* swap_chain, void* user_data);

/* Returns non-zero if the message was consumed and must not propagate to lower-priority plugins or the game. */
typedef int (*HksrWndProcCallback)(void* hwnd, uint32_t msg, uintptr_t wparam, intptr_t lparam, void* user_data);

typedef uint64_t HksrCallbackToken;

#define HKSR_VP_BTN_LEFT (1u << 0)
#define HKSR_VP_BTN_RIGHT (1u << 1)
#define HKSR_VP_MAX_EVENTS 16u

typedef struct HksrVirtualPointerRect {
    float min_x;
    float min_y;
    float max_x;
    float max_y;
} HksrVirtualPointerRect;

typedef struct HksrVirtualPointerPublish {
    uint32_t struct_size;
    uint32_t active;      /* 1 = VR virtual pointer active; 0 = inactive */
    float norm_u;         /* [0, 1] left -> right */
    float norm_v;         /* [0, 1] top -> bottom */
    uint32_t buttons;     /* HKSR_VP_BTN_LEFT | HKSR_VP_BTN_RIGHT */
    int32_t scroll_step;  /* cumulative signed wheel notch counter */
    uint32_t seq;         /* monotonic sequence counter */
} HksrVirtualPointerPublish;

typedef struct HksrVirtualPointerButtonEvent {
    uint8_t button; /* 0 = Left, 1 = Right */
    uint8_t down;   /* 1 = pressed, 0 = released */
    uint16_t reserved;
} HksrVirtualPointerButtonEvent;

typedef struct HksrVirtualPointerFrame {
    uint32_t struct_size;
    uint32_t active;       /* 1 = VR virtual pointer active globally */
    uint32_t is_owner;     /* 1 = THIS overlay owns hover/buttons/wheel */
    float client_x;        /* client-area pixels [0, display_w) */
    float client_y;        /* client-area pixels [0, display_h) */
    uint32_t buttons_held; /* effective held button bitmask for THIS owner */
    int32_t scroll_delta;  /* consumed single-shot wheel delta for THIS owner */
    uint32_t event_count;  /* number of queued button transitions in events[] */
    HksrVirtualPointerButtonEvent events[HKSR_VP_MAX_EVENTS];
} HksrVirtualPointerFrame;

typedef struct HksrHostApi {
    uint32_t struct_size;
    uint32_t abi_version;
    const char* host_version;        /* UTF-8 e.g. "1.0.0" */
    const char* hksr_api_version;    /* UTF-8 e.g. "4.7.2", or "" if Hksr.Api.dll not loaded */
    const wchar_t* host_dir;         /* Absolute path to HksrModHost directory */
    const wchar_t* plugin_dir;       /* Absolute path to this plugin's directory */
    const char* plugin_id;           /* UTF-8 plugin id from hksr-mod.json */

    void (*log)(const char* plugin_id, HksrLogLevel level, const char* message_utf8);
    void (*report_status)(const char* plugin_id, HksrPluginState state, const char* detail_utf8);

    /* Shared DXGI Present/Resize bus. Lower priority runs first (e.g. VR early=100, Framework=200, ModHost=300, VR late=1000). */
    HksrCallbackToken (*register_present)(int32_t priority,
                                          HksrPresentCallback on_present,
                                          HksrResizeCallback on_resize,
                                          void* user_data);
    void (*unregister_present)(HksrCallbackToken token);

    /* Shared WndProc bus. Higher priority runs first (topmost overlay consumes input first). */
    HksrCallbackToken (*register_wndproc)(int32_t priority,
                                          HksrWndProcCallback on_wndproc,
                                          void* user_data);
    void (*unregister_wndproc)(HksrCallbackToken token);

    /* Returns 1 if the host's DXGI Present hook is installed and has observed at least one frame. */
    int (*is_dxgi_ready)(void);

    /* --- Optional v1.1 Virtual Pointer Bus (check struct_size >= HKSR_HOST_API_VP_MIN_SIZE and non-null fn pointers) --- */
    /* Register an interactive overlay owner (higher priority wins overlaps, e.g. HostOverlay=300, Framework=200). */
    HksrCallbackToken (*register_virtual_pointer_owner)(int32_t priority);
    void (*unregister_virtual_pointer_owner)(HksrCallbackToken owner_token);
    /* Publish current visible window/popup hit rectangles after each ImGui layout pass. */
    void (*update_virtual_pointer_layout)(HksrCallbackToken owner_token,
                                          int visible,
                                          float display_w,
                                          float display_h,
                                          const HksrVirtualPointerRect* rects,
                                          size_t rect_count,
                                          int has_active_drag);
    /* Publish VR virtual pointer state (from game thread before Unity Input.* reads).
     * Returns 1 if an overlay owns the pointer (Unity should suppress clicks/hover/scroll), 0 if Unity owns it. */
    int (*publish_virtual_pointer)(const HksrVirtualPointerPublish* state);
    /* Consume routed virtual pointer state & queued button/wheel transitions for a registered overlay. */
    int (*consume_virtual_pointer)(HksrCallbackToken owner_token, HksrVirtualPointerFrame* out_frame);
    /* Returns 1 if VR virtual pointer is currently active globally (overlays should ignore physical Win32 mouse msgs). */
    int (*is_virtual_pointer_active)(void);
} HksrHostApi;

#define HKSR_HOST_API_V1_MIN_SIZE offsetof(HksrHostApi, register_virtual_pointer_owner)
#define HKSR_HOST_API_VP_MIN_SIZE (offsetof(HksrHostApi, is_virtual_pointer_active) + sizeof(int (*)(void)))

/* Optional standard plugin entry points (exported via extern "C" __declspec(dllexport)):
 *   int  HksrPlugin_Init(const HksrHostApi* host, void** out_plugin_ctx);
 *   void HksrPlugin_Shutdown(void* plugin_ctx);
 * Return 0 on success, non-zero on failure.
 */
typedef int (*HksrPluginInitFn)(const HksrHostApi* host, void** out_plugin_ctx);
typedef void (*HksrPluginShutdownFn)(void* plugin_ctx);

#ifdef __cplusplus
}
#endif
