// gtavxr_wheel_recenter.cpp - Lightweight OpenXR API Layer for GTAV_Peripherals
// Bridges Local\GTAVXR_WheelRecenterEvent (from Gears.asi / GTAV_HOTAS.asi) and XInput R3+L3
// into GTAVXR's native R3+L3 recenter shortcut (simultaneous left + right stick_click pulse).
// Replaces the legacy multi-step VR Menu macro; never opens or touches the VR Menu.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h>
#include <Xinput.h>
#include <d3d11.h>

#include <algorithm>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

// Minimal self-contained OpenXR 1.0 ABI declarations (x64 Windows XRAPI_CALL = __stdcall)
#define XRAPI_CALL __stdcall
using XrResult = int32_t;
using XrBool32 = uint32_t;
using XrPath = uint64_t;
using XrTime = int64_t;
using XrFlags64 = uint64_t;
using XrInstance = struct XrInstance_T*;
using XrSession = struct XrSession_T*;
using XrActionSet = struct XrActionSet_T*;
using XrAction = struct XrAction_T*;
using XrSpace = struct XrSpace_T*;
using XrSwapchain = struct XrSwapchain_T*;
using PFN_xrVoidFunction = void(XRAPI_CALL*)();

constexpr XrBool32 XR_FALSE = 0;
constexpr XrBool32 XR_TRUE = 1;
constexpr XrPath XR_NULL_PATH = 0;
constexpr XrResult XR_SUCCESS = 0;
constexpr XrResult XR_ERROR_VALIDATION_FAILURE = -1;
constexpr XrResult XR_ERROR_FUNCTION_UNSUPPORTED = -7;
constexpr XrResult XR_ERROR_HANDLE_INVALID = -12;
constexpr XrResult XR_ERROR_LAYER_LIMIT_EXCEEDED = -17;
constexpr XrResult XR_ERROR_INITIALIZATION_FAILED = -38;
constexpr int64_t XR_INFINITE_DURATION = 0x7fffffffffffffffLL;
constexpr uint32_t kMaxSafeCompositionLayers = 16;

inline bool XR_SUCCEEDED(XrResult r) { return r >= 0; }
inline bool XR_FAILED(XrResult r) { return r < 0; }

struct XrVector2f { float x; float y; };
struct XrVector3f { float x; float y; float z; };
struct XrQuaternionf { float x; float y; float z; float w; };
struct XrPosef { XrQuaternionf orientation; XrVector3f position; };
struct XrExtent2Df { float width; float height; };
struct XrOffset2Di { int32_t x; int32_t y; };
struct XrExtent2Di { int32_t width; int32_t height; };
struct XrRect2Di { XrOffset2Di offset; XrExtent2Di extent; };
struct XrBaseInStructure { int32_t type; const void* next; };
struct XrGraphicsBindingD3D11KHR { int32_t type; const void* next; ID3D11Device* device; };
struct XrReferenceSpaceCreateInfo { int32_t type; const void* next; int32_t referenceSpaceType; XrPosef poseInReferenceSpace; };
struct XrSwapchainCreateInfo {
    int32_t type; const void* next; uint64_t createFlags; uint64_t usageFlags; int64_t format;
    uint32_t sampleCount; uint32_t width; uint32_t height; uint32_t faceCount; uint32_t arraySize; uint32_t mipCount;
};
struct XrSwapchainImageBaseHeader { int32_t type; void* next; };
struct XrSwapchainImageD3D11KHR { int32_t type; void* next; ID3D11Texture2D* texture; };
struct XrSwapchainImageAcquireInfo { int32_t type; const void* next; };
struct XrSwapchainImageWaitInfo { int32_t type; const void* next; int64_t timeout; };
struct XrSwapchainImageReleaseInfo { int32_t type; const void* next; };
struct XrSwapchainSubImage { XrSwapchain swapchain; XrRect2Di imageRect; uint32_t imageArrayIndex; };
struct XrCompositionLayerBaseHeader { int32_t type; const void* next; uint64_t layerFlags; XrSpace space; };
struct XrCompositionLayerQuad {
    int32_t type; const void* next; uint64_t layerFlags; XrSpace space;
    int32_t eyeVisibility; XrSwapchainSubImage subImage; XrPosef pose; XrExtent2Df size;
};
struct XrFrameEndInfo {
    int32_t type; const void* next; XrTime displayTime; int32_t environmentBlendMode;
    uint32_t layerCount; const XrCompositionLayerBaseHeader* const* layers;
};

constexpr int32_t XR_TYPE_SYSTEM_PROPERTIES = 5;
constexpr uint32_t XR_MAX_SYSTEM_NAME_SIZE = 256;
constexpr int32_t XR_TYPE_SWAPCHAIN_CREATE_INFO = 9;
constexpr int32_t XR_TYPE_FRAME_END_INFO = 13;
constexpr int32_t XR_TYPE_COMPOSITION_LAYER_QUAD = 36;
constexpr int32_t XR_TYPE_REFERENCE_SPACE_CREATE_INFO = 37;
constexpr int32_t XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO = 55;
constexpr int32_t XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO = 56;
constexpr int32_t XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO = 57;
constexpr int32_t XR_TYPE_GRAPHICS_BINDING_D3D11_KHR = 1000027000;
constexpr int32_t XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR = 1000027001;
constexpr uint64_t XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT = 0x1ULL;
constexpr uint64_t XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT = 0x10ULL;
constexpr uint64_t XR_SWAPCHAIN_USAGE_SAMPLED_BIT = 0x20ULL;
constexpr uint64_t XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT = 0x2ULL;

// Shared HUD IPC matching FreeformCore.h
struct SharedHudIpc {
    uint32_t magic;
    uint32_t version;
    uint32_t seq;
    uint32_t reserved;
    uint64_t tickMs;
    uint8_t  exitVisible;
    uint8_t  exitState;
    uint8_t  toastVisible;
    uint8_t  vrOverlayEnabled;
    float    exitProgress;
    float    exitHoldSec;
    float    hudVerticalPos;
    float    hudScale;
    uint32_t toastAccentRgb;
    char     exitTitle[64];
    char     exitSub[64];
    char     toastTitle[64];
    char     toastValue[64];
};
constexpr uint32_t kHudMagic = 0x47504855u;
constexpr const char* kHudMapName = "Local\\GTAV_Peripherals_Hud";

struct XrApplicationInfo {
    char applicationName[128];
    uint32_t applicationVersion;
    char engineName[128];
    uint32_t engineVersion;
    uint32_t apiVersion;
};

struct XrInstanceCreateInfo {
    int32_t type;
    const void* next;
    XrFlags64 createFlags;
    XrApplicationInfo applicationInfo;
    uint32_t enabledApiLayerCount;
    const char* const* enabledApiLayerNames;
    uint32_t enabledExtensionCount;
    const char* const* enabledExtensionNames;
};

struct XrActionSetCreateInfo {
    int32_t type;
    const void* next;
    char actionSetName[64];
    char localizedActionSetName[128];
    uint32_t priority;
};

struct XrActionCreateInfo {
    int32_t type;
    const void* next;
    char actionName[64];
    int32_t actionType;
    uint32_t countSubactionPaths;
    const XrPath* subactionPaths;
    char localizedActionName[128];
};

struct XrSystemGraphicsProperties {
    uint32_t maxSwapchainImageHeight;
    uint32_t maxSwapchainImageWidth;
    uint32_t maxLayerCount;
};
struct XrSystemTrackingProperties {
    XrBool32 orientationTracking;
    XrBool32 positionTracking;
};
struct XrSystemProperties {
    int32_t type;
    void* next;
    uint64_t systemId;
    uint32_t vendorId;
    char systemName[XR_MAX_SYSTEM_NAME_SIZE];
    XrSystemGraphicsProperties graphicsProperties;
    XrSystemTrackingProperties trackingProperties;
};

struct XrSessionCreateInfo {
    int32_t type;
    const void* next;
    XrFlags64 createFlags;
    uint64_t systemId;
};

struct XrFrameWaitInfo {
    int32_t type;
    const void* next;
};

struct XrFrameState {
    int32_t type;
    void* next;
    XrTime predictedDisplayTime;
    int64_t predictedDisplayPeriod;
    XrBool32 shouldRender;
};

struct XrActionStateGetInfo {
    int32_t type;
    const void* next;
    XrAction action;
    XrPath subactionPath;
};

struct XrActionStateBoolean {
    int32_t type;
    void* next;
    XrBool32 currentState;
    XrBool32 changedSinceLastSync;
    XrTime lastChangeTime;
    XrBool32 isActive;
};

struct XrActionStateVector2f {
    int32_t type;
    void* next;
    XrVector2f currentState;
    XrBool32 changedSinceLastSync;
    XrTime lastChangeTime;
    XrBool32 isActive;
};

// OpenXR loader negotiation structures
enum XrLoaderInterfaceStructs {
    XR_LOADER_INTERFACE_STRUCT_UNINTIALIZED = 0,
    XR_LOADER_INTERFACE_STRUCT_LOADER_INFO = 1,
    XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST = 2,
    XR_LOADER_INTERFACE_STRUCT_RUNTIME_REQUEST = 3,
    XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO = 4,
    XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO = 5,
};

constexpr uint32_t XR_API_LAYER_INFO_STRUCT_VERSION = 1;
constexpr uint32_t XR_API_LAYER_CREATE_INFO_STRUCT_VERSION = 1;
constexpr uint32_t XR_API_LAYER_NEXT_INFO_STRUCT_VERSION = 1;
constexpr uint64_t XR_CURRENT_API_VERSION = ((1ULL << 48) | (0ULL << 32) | 0ULL);

using PFN_xrGetInstanceProcAddr = XrResult(XRAPI_CALL*)(XrInstance, const char*, PFN_xrVoidFunction*);
struct XrApiLayerCreateInfo;
using PFN_xrCreateApiLayerInstance = XrResult(XRAPI_CALL*)(const XrInstanceCreateInfo*, const XrApiLayerCreateInfo*, XrInstance*);

struct XrNegotiateLoaderInfo {
    XrLoaderInterfaceStructs structType;
    uint32_t structVersion;
    size_t structSize;
    uint32_t minInterfaceVersion;
    uint32_t maxInterfaceVersion;
    uint64_t minApiVersion;
    uint64_t maxApiVersion;
};

struct XrNegotiateApiLayerRequest {
    XrLoaderInterfaceStructs structType;
    uint32_t structVersion;
    size_t structSize;
    uint32_t layerInterfaceVersion;
    uint64_t layerApiVersion;
    PFN_xrGetInstanceProcAddr getInstanceProcAddr;
    PFN_xrCreateApiLayerInstance createApiLayerInstance;
};

struct XrApiLayerNextInfo {
    XrLoaderInterfaceStructs structType;
    uint32_t structVersion;
    size_t structSize;
    char layerName[256];
    PFN_xrGetInstanceProcAddr nextGetInstanceProcAddr;
    PFN_xrCreateApiLayerInstance nextCreateApiLayerInstance;
    XrApiLayerNextInfo* next;
};

struct XrApiLayerCreateInfo {
    XrLoaderInterfaceStructs structType;
    uint32_t structVersion;
    size_t structSize;
    void* loaderInstance;
    char settings_file_location[512];
    XrApiLayerNextInfo* nextInfo;
};

using PFN_xrDestroyInstance = XrResult(XRAPI_CALL*)(XrInstance);
using PFN_xrStringToPath = XrResult(XRAPI_CALL*)(XrInstance, const char*, XrPath*);
using PFN_xrCreateActionSet = XrResult(XRAPI_CALL*)(XrInstance, const XrActionSetCreateInfo*, XrActionSet*);
using PFN_xrDestroyActionSet = XrResult(XRAPI_CALL*)(XrActionSet);
using PFN_xrCreateAction = XrResult(XRAPI_CALL*)(XrActionSet, const XrActionCreateInfo*, XrAction*);
using PFN_xrDestroyAction = XrResult(XRAPI_CALL*)(XrAction);
using PFN_xrGetSystemProperties = XrResult(XRAPI_CALL*)(XrInstance, uint64_t, XrSystemProperties*);
using PFN_xrCreateSession = XrResult(XRAPI_CALL*)(XrInstance, const XrSessionCreateInfo*, XrSession*);
using PFN_xrDestroySession = XrResult(XRAPI_CALL*)(XrSession);
using PFN_xrWaitFrame = XrResult(XRAPI_CALL*)(XrSession, const XrFrameWaitInfo*, XrFrameState*);
using PFN_xrGetActionStateBoolean = XrResult(XRAPI_CALL*)(XrSession, const XrActionStateGetInfo*, XrActionStateBoolean*);
using PFN_xrGetActionStateVector2f = XrResult(XRAPI_CALL*)(XrSession, const XrActionStateGetInfo*, XrActionStateVector2f*);
using PFN_xrCreateReferenceSpace = XrResult(XRAPI_CALL*)(XrSession, const XrReferenceSpaceCreateInfo*, XrSpace*);
using PFN_xrDestroySpace = XrResult(XRAPI_CALL*)(XrSpace);
using PFN_xrEnumerateSwapchainFormats = XrResult(XRAPI_CALL*)(XrSession, uint32_t, uint32_t*, int64_t*);
using PFN_xrCreateSwapchain = XrResult(XRAPI_CALL*)(XrSession, const XrSwapchainCreateInfo*, XrSwapchain*);
using PFN_xrDestroySwapchain = XrResult(XRAPI_CALL*)(XrSwapchain);
using PFN_xrEnumerateSwapchainImages = XrResult(XRAPI_CALL*)(XrSwapchain, uint32_t, uint32_t*, XrSwapchainImageBaseHeader*);
using PFN_xrAcquireSwapchainImage = XrResult(XRAPI_CALL*)(XrSwapchain, const XrSwapchainImageAcquireInfo*, uint32_t*);
using PFN_xrWaitSwapchainImage = XrResult(XRAPI_CALL*)(XrSwapchain, const XrSwapchainImageWaitInfo*);
using PFN_xrReleaseSwapchainImage = XrResult(XRAPI_CALL*)(XrSwapchain, const XrSwapchainImageReleaseInfo*);
using PFN_xrEndFrame = XrResult(XRAPI_CALL*)(XrSession, const XrFrameEndInfo*);

namespace {

void LayerLog(const char* fmt, ...) {
    static std::mutex s_logMutex;
    std::lock_guard<std::mutex> lock(s_logMutex);

    wchar_t localAppData[MAX_PATH]{};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", localAppData, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return;

    std::wstring dir = std::wstring(localAppData) + L"\\GTAVXR";
    CreateDirectoryW(dir.c_str(), nullptr);
    std::wstring logPath = dir + L"\\wheel_recenter_layer.log";

    FILE* fp = nullptr;
    if (_wfopen_s(&fp, logPath.c_str(), L"a") != 0 || !fp) return;

    SYSTEMTIME st{};
    GetLocalTime(&st);
    fprintf(fp, "[%02u:%02u:%02u.%03u pid=%lu] ",
            st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, GetCurrentProcessId());

    va_list args;
    va_start(args, fmt);
    vfprintf(fp, fmt, args);
    va_end(args);
    fputc('\n', fp);
    fclose(fp);
}

// Simultaneous R3+L3 recenter pulse OR right-hand R3 double-click camera toggle (1st <-> 3rd person)
struct R3L3PulseState {
    bool active = false;
    bool rightOnly = false;
    bool isDoubleClick = false;
    uint32_t stepFrame = 0;
    uint64_t cooldownUntilTick = 0;
    bool injectStickClick = false;
    bool changedStickClick = false;
};

struct HudQuadState {
    static constexpr uint32_t kTexW = 512;
    static constexpr uint32_t kTexH = 192;
    ID3D11Device* d3dDevice = nullptr;
    ID3D11DeviceContext* d3dCtx = nullptr;
    ID3D10Multithread* d3dMt = nullptr;
    XrSpace viewSpace = nullptr;
    XrSwapchain swapchain = nullptr;
    std::vector<ID3D11Texture2D*> swapTextures;
    int64_t swapFormat = 0;
    bool initAttempted = false;
    bool ready = false;
    uint32_t lastSeq = 0;
    uint32_t maxLayers = kMaxSafeCompositionLayers;

    // Cached GDI resources (created once, zero per-frame allocations inside xrEndFrame)
    HDC memDc = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    void* dibBits = nullptr;
    HFONT titleFont = nullptr;
    HFONT subFont = nullptr;
    std::vector<uint8_t> pixelBuf;
};

struct SessionState {
    XrInstance instance = nullptr;
    uint64_t frameCount = 0;
    bool prevXInputR3L3 = false;
    R3L3PulseState pulse;
    HudQuadState hud;
};

struct InstanceState {
    bool active = false;
    XrInstance instance = nullptr;
    XrPath leftHandPath = XR_NULL_PATH;
    XrPath rightHandPath = XR_NULL_PATH;
    XrAction stickClickAction = nullptr;
    XrAction stickAction = nullptr;
    XrAction primaryAction = nullptr;
    XrAction secondaryAction = nullptr;

    PFN_xrGetInstanceProcAddr nextGetInstanceProcAddr = nullptr;
    PFN_xrDestroyInstance nextDestroyInstance = nullptr;
    PFN_xrStringToPath nextStringToPath = nullptr;
    PFN_xrCreateActionSet nextCreateActionSet = nullptr;
    PFN_xrDestroyActionSet nextDestroyActionSet = nullptr;
    PFN_xrCreateAction nextCreateAction = nullptr;
    PFN_xrDestroyAction nextDestroyAction = nullptr;
    PFN_xrGetSystemProperties nextGetSystemProperties = nullptr;
    PFN_xrCreateSession nextCreateSession = nullptr;
    PFN_xrDestroySession nextDestroySession = nullptr;
    PFN_xrWaitFrame nextWaitFrame = nullptr;
    PFN_xrGetActionStateBoolean nextGetActionStateBoolean = nullptr;
    PFN_xrGetActionStateVector2f nextGetActionStateVector2f = nullptr;
    PFN_xrCreateReferenceSpace nextCreateReferenceSpace = nullptr;
    PFN_xrDestroySpace nextDestroySpace = nullptr;
    PFN_xrEnumerateSwapchainFormats nextEnumerateSwapchainFormats = nullptr;
    PFN_xrCreateSwapchain nextCreateSwapchain = nullptr;
    PFN_xrDestroySwapchain nextDestroySwapchain = nullptr;
    PFN_xrEnumerateSwapchainImages nextEnumerateSwapchainImages = nullptr;
    PFN_xrAcquireSwapchainImage nextAcquireSwapchainImage = nullptr;
    PFN_xrWaitSwapchainImage nextWaitSwapchainImage = nullptr;
    PFN_xrReleaseSwapchainImage nextReleaseSwapchainImage = nullptr;
    PFN_xrEndFrame nextEndFrame = nullptr;
};

std::mutex g_mutex;
std::unordered_map<XrInstance, InstanceState> g_instances;
std::unordered_map<XrSession, SessionState> g_sessions;
std::unordered_map<XrActionSet, XrInstance> g_actionSetToInstance;
HANDLE g_recenterEvent = nullptr;
HANDLE g_cameraEvent = nullptr;

HANDLE GetRecenterEvent() {
    if (!g_recenterEvent) {
        g_recenterEvent = CreateEventW(nullptr, FALSE, FALSE, L"Local\\GTAVXR_WheelRecenterEvent");
    }
    return g_recenterEvent;
}

HANDLE GetCameraEvent() {
    if (!g_cameraEvent) {
        g_cameraEvent = CreateEventW(nullptr, FALSE, FALSE, L"Local\\GTAVXR_CameraToggleEvent");
    }
    return g_cameraEvent;
}

bool IsTargetExecutable() {
    if (GetModuleHandleW(L"GTAVXRHost.dll") != nullptr) return true;
    wchar_t path[MAX_PATH]{};
    DWORD len = GetModuleFileNameW(nullptr, path, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return false;
    const wchar_t* base = wcsrchr(path, L'\\');
    base = base ? (base + 1) : path;
    return _wcsicmp(base, L"GTAVXR_SourceBaseline.exe") == 0 ||
           _wcsicmp(base, L"GTA5.exe") == 0 ||
           _wcsnicmp(base, L"GTAVXR", 6) == 0;
}

InstanceState* FindInstanceLocked(XrInstance instance) {
    auto it = g_instances.find(instance);
    if (it != g_instances.end()) return &it->second;
    if (g_instances.size() == 1) return &g_instances.begin()->second;
    return nullptr;
}

InstanceState* FindInstanceForSessionLocked(XrSession session, SessionState** outSess = nullptr) {
    auto sit = g_sessions.find(session);
    if (sit == g_sessions.end()) return nullptr;
    if (outSess) *outSess = &sit->second;
    return FindInstanceLocked(sit->second.instance);
}

bool IsXInputR3L3Down() {
    using PFN_XInputGetState = DWORD(WINAPI*)(DWORD, XINPUT_STATE*);
    static PFN_XInputGetState s_xinputGetState = nullptr;
    static std::once_flag s_initOnce;
    std::call_once(s_initOnce, []() {
        const wchar_t* dlls[] = {L"xinput1_4.dll", L"xinput9_1_0.dll", L"xinput1_3.dll"};
        for (const wchar_t* dll : dlls) {
            HMODULE mod = GetModuleHandleW(dll);
            if (!mod) mod = LoadLibraryW(dll);
            if (mod) {
                s_xinputGetState = reinterpret_cast<PFN_XInputGetState>(GetProcAddress(mod, "XInputGetState"));
                if (s_xinputGetState) break;
            }
        }
    });
    if (!s_xinputGetState) return false;

    constexpr WORD kR3L3Mask = XINPUT_GAMEPAD_LEFT_THUMB | XINPUT_GAMEPAD_RIGHT_THUMB;
    for (DWORD i = 0; i < XUSER_MAX_COUNT; ++i) {
        XINPUT_STATE st{};
        if (s_xinputGetState(i, &st) == ERROR_SUCCESS) {
            if ((st.Gamepad.wButtons & kR3L3Mask) == kR3L3Mask) return true;
        }
    }
    return false;
}

void ProcessR3L3PulseFrame(XrSession session) {
    const bool xinputR3L3 = IsXInputR3L3Down();
    const uint64_t nowTick = GetTickCount64();

    bool logStarted = false;
    bool logDone = false;
    bool logCamStarted = false;
    bool fromEvent = false;
    bool fromXInput = false;

    {
        std::lock_guard<std::mutex> lock(g_mutex);
        SessionState* sess = nullptr;
        auto* inst = FindInstanceForSessionLocked(session, &sess);
        if (!inst || !sess || !inst->active) return;

        const bool risingXInput = xinputR3L3 && !sess->prevXInputR3L3;
        sess->prevXInputR3L3 = xinputR3L3;

        HANDLE ev = GetRecenterEvent();
        const bool eventSignaled = ev && (WaitForSingleObject(ev, 0) == WAIT_OBJECT_0);
        HANDLE camEv = GetCameraEvent();
        const bool camSignaled = camEv && (WaitForSingleObject(camEv, 0) == WAIT_OBJECT_0);

        R3L3PulseState& p = sess->pulse;
        if (!p.active && nowTick >= p.cooldownUntilTick && sess->frameCount >= 10) {
            if (eventSignaled || risingXInput) {
                if (!inst->stickClickAction) {
                    LayerLog("R3+L3 recenter ignored: stick_click action not yet captured");
                    p.cooldownUntilTick = nowTick + 300;
                    return;
                }
                p.active = true;
                p.rightOnly = false;
                p.isDoubleClick = false;
                p.stepFrame = 0;
                p.cooldownUntilTick = nowTick + 450;
                p.injectStickClick = false;
                p.changedStickClick = false;
                fromEvent = eventSignaled;
                fromXInput = risingXInput;
                logStarted = true;
            } else if (camSignaled) {
                if (!inst->stickClickAction) {
                    LayerLog("R3 camera toggle ignored: stick_click action not yet captured");
                    p.cooldownUntilTick = nowTick + 300;
                    return;
                }
                p.active = true;
                p.rightOnly = true;
                p.isDoubleClick = true;
                p.stepFrame = 0;
                p.cooldownUntilTick = nowTick + 500;
                p.injectStickClick = false;
                p.changedStickClick = false;
                logCamStarted = true;
            }
        }

        if (p.active) {
            const bool prevClick = p.injectStickClick;
            if (p.isDoubleClick) {
                // GTAVXR 1st <-> 3rd person driving camera: double-click R3 within 0.3s
                if (p.stepFrame < 4) {
                    p.injectStickClick = true;
                    p.changedStickClick = (p.injectStickClick != prevClick);
                    p.stepFrame++;
                } else if (p.stepFrame < 9) {
                    p.injectStickClick = false;
                    p.changedStickClick = (p.injectStickClick != prevClick);
                    p.stepFrame++;
                } else if (p.stepFrame < 13) {
                    p.injectStickClick = true;
                    p.changedStickClick = (p.injectStickClick != prevClick);
                    p.stepFrame++;
                } else {
                    p.injectStickClick = false;
                    p.changedStickClick = prevClick;
                    p.active = false;
                    p.stepFrame = 0;
                    logDone = true;
                }
            } else {
                // Hold simultaneous left+right stick_click for 6 frames (~66-80ms), release on frame 6
                if (p.stepFrame < 6) {
                    p.injectStickClick = true;
                    p.changedStickClick = (p.injectStickClick != prevClick);
                    p.stepFrame++;
                } else {
                    p.injectStickClick = false;
                    p.changedStickClick = prevClick;
                    p.active = false;
                    p.stepFrame = 0;
                    logDone = true;
                }
            }
        } else {
            p.injectStickClick = false;
            p.changedStickClick = false;
        }
    }

    if (logStarted) {
        LayerLog("Native R3+L3 recenter pulse started (event=%d xinput=%d)", fromEvent ? 1 : 0, fromXInput ? 1 : 0);
    }
    if (logCamStarted) {
        LayerLog("Native R3 double-click camera toggle started");
    }
    if (logDone) {
        LayerLog("Native OpenXR pulse completed");
    }
}

XrResult XRAPI_CALL Layer_xrDestroyInstance(XrInstance instance) {
    PFN_xrDestroyInstance nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_instances.find(instance);
        if (it != g_instances.end()) {
            nextFn = it->second.nextDestroyInstance;
            g_instances.erase(it);
        }
        for (auto sit = g_actionSetToInstance.begin(); sit != g_actionSetToInstance.end();) {
            if (sit->second == instance) sit = g_actionSetToInstance.erase(sit);
            else ++sit;
        }
    }
    return nextFn ? nextFn(instance) : XR_ERROR_HANDLE_INVALID;
}

XrResult XRAPI_CALL Layer_xrCreateActionSet(XrInstance instance, const XrActionSetCreateInfo* createInfo, XrActionSet* actionSet) {
    PFN_xrCreateActionSet nextFn = nullptr;
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto* inst = FindInstanceLocked(instance);
        if (!inst) return XR_ERROR_HANDLE_INVALID;
        nextFn = inst->nextCreateActionSet;
        active = inst->active;
    }
    if (!nextFn) return XR_ERROR_FUNCTION_UNSUPPORTED;
    const XrResult res = nextFn(instance, createInfo, actionSet);
    if (XR_SUCCEEDED(res) && active && actionSet && *actionSet) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_actionSetToInstance[*actionSet] = instance;
    }
    return res;
}

XrResult XRAPI_CALL Layer_xrDestroyActionSet(XrActionSet actionSet) {
    PFN_xrDestroyActionSet nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_actionSetToInstance.find(actionSet);
        if (it != g_actionSetToInstance.end()) {
            if (auto* inst = FindInstanceLocked(it->second)) nextFn = inst->nextDestroyActionSet;
            g_actionSetToInstance.erase(it);
        } else if (!g_instances.empty()) {
            nextFn = g_instances.begin()->second.nextDestroyActionSet;
        }
    }
    return nextFn ? nextFn(actionSet) : XR_ERROR_HANDLE_INVALID;
}

XrResult XRAPI_CALL Layer_xrCreateAction(XrActionSet actionSet, const XrActionCreateInfo* createInfo, XrAction* action) {
    PFN_xrCreateAction nextFn = nullptr;
    XrInstance ownerInst = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto it = g_actionSetToInstance.find(actionSet);
        if (it != g_actionSetToInstance.end()) {
            ownerInst = it->second;
            if (auto* inst = FindInstanceLocked(ownerInst)) nextFn = inst->nextCreateAction;
        } else if (!g_instances.empty()) {
            ownerInst = g_instances.begin()->first;
            nextFn = g_instances.begin()->second.nextCreateAction;
        }
    }
    if (!nextFn) return XR_ERROR_FUNCTION_UNSUPPORTED;
    const XrResult res = nextFn(actionSet, createInfo, action);
    if (XR_SUCCEEDED(res) && createInfo && action && *action) {
        const char* capturedRole = nullptr;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            if (auto* inst = FindInstanceLocked(ownerInst); inst && inst->active) {
                if (std::strcmp(createInfo->actionName, "stick_click") == 0) {
                    inst->stickClickAction = *action;
                    capturedRole = "stick_click";
                } else if (std::strcmp(createInfo->actionName, "stick") == 0) {
                    inst->stickAction = *action;
                    capturedRole = "stick";
                } else if (std::strcmp(createInfo->actionName, "primary") == 0) {
                    inst->primaryAction = *action;
                    capturedRole = "primary";
                } else if (std::strcmp(createInfo->actionName, "secondary") == 0) {
                    inst->secondaryAction = *action;
                    capturedRole = "secondary";
                }
            }
        }
        if (capturedRole) LayerLog("Captured OpenXR action %s=%p", capturedRole, *action);
    }
    return res;
}

XrResult XRAPI_CALL Layer_xrDestroyAction(XrAction action) {
    PFN_xrDestroyAction nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        for (auto& kv : g_instances) {
            InstanceState& inst = kv.second;
            if (inst.nextDestroyAction) nextFn = inst.nextDestroyAction;
            if (inst.stickClickAction == action) inst.stickClickAction = nullptr;
            if (inst.stickAction == action) inst.stickAction = nullptr;
            if (inst.primaryAction == action) inst.primaryAction = nullptr;
            if (inst.secondaryAction == action) inst.secondaryAction = nullptr;
        }
    }
    return nextFn ? nextFn(action) : XR_ERROR_HANDLE_INVALID;
}

XrResult XRAPI_CALL Layer_xrCreateSession(XrInstance instance, const XrSessionCreateInfo* createInfo, XrSession* session) {
    PFN_xrCreateSession nextCreate = nullptr;
    PFN_xrGetSystemProperties nextGetSysProps = nullptr;
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto* inst = FindInstanceLocked(instance);
        if (!inst) return XR_ERROR_HANDLE_INVALID;
        nextCreate = inst->nextCreateSession;
        nextGetSysProps = inst->nextGetSystemProperties;
        active = inst->active;
    }
    const XrResult res = nextCreate(instance, createInfo, session);
    if (XR_FAILED(res) || !active || !session) return res;

    uint32_t detectedMaxLayers = kMaxSafeCompositionLayers;
    if (nextGetSysProps && createInfo && createInfo->systemId != 0) {
        XrSystemProperties sysProps{};
        sysProps.type = XR_TYPE_SYSTEM_PROPERTIES;
        if (XR_SUCCEEDED(nextGetSysProps(instance, createInfo->systemId, &sysProps)) &&
            sysProps.graphicsProperties.maxLayerCount >= kMaxSafeCompositionLayers) {
            detectedMaxLayers = (std::min)(sysProps.graphicsProperties.maxLayerCount, 64u);
        }
    }

    HANDLE ev = GetRecenterEvent();
    ID3D11Device* d3dDev = nullptr;
    if (createInfo) {
        const auto* cur = reinterpret_cast<const XrBaseInStructure*>(createInfo->next);
        while (cur) {
            if (cur->type == XR_TYPE_GRAPHICS_BINDING_D3D11_KHR) {
                d3dDev = reinterpret_cast<const XrGraphicsBindingD3D11KHR*>(cur)->device;
                break;
            }
            cur = reinterpret_cast<const XrBaseInStructure*>(cur->next);
        }
    }
    LayerLog("xrCreateSession ready (R3+L3 recenter + HUD quad, ev=%p, d3d11=%p, maxLayers=%u)", ev, d3dDev, detectedMaxLayers);

    std::lock_guard<std::mutex> lock(g_mutex);
    SessionState state;
    state.instance = instance;
    state.hud.maxLayers = detectedMaxLayers;
    if (d3dDev) {
        d3dDev->AddRef();
        d3dDev->GetImmediateContext(&state.hud.d3dCtx);
        state.hud.d3dDevice = d3dDev;
        if (SUCCEEDED(d3dDev->QueryInterface(__uuidof(ID3D10Multithread),
                                             reinterpret_cast<void**>(&state.hud.d3dMt))) && state.hud.d3dMt) {
            state.hud.d3dMt->SetMultithreadProtected(TRUE);
        }
    }
    g_sessions[*session] = state;
    return res;
}

void DestroySessionHud(InstanceState* inst, SessionState& sess) {
    HudQuadState& h = sess.hud;
    if (h.swapchain && inst && inst->nextDestroySwapchain) {
        inst->nextDestroySwapchain(h.swapchain);
        h.swapchain = nullptr;
    }
    if (h.viewSpace && inst && inst->nextDestroySpace) {
        inst->nextDestroySpace(h.viewSpace);
        h.viewSpace = nullptr;
    }
    h.swapTextures.clear();
    if (h.memDc && h.oldBmp) { SelectObject(h.memDc, h.oldBmp); h.oldBmp = nullptr; }
    if (h.bmp) { DeleteObject(h.bmp); h.bmp = nullptr; }
    if (h.titleFont) { DeleteObject(h.titleFont); h.titleFont = nullptr; }
    if (h.subFont) { DeleteObject(h.subFont); h.subFont = nullptr; }
    if (h.memDc) { DeleteDC(h.memDc); h.memDc = nullptr; }
    h.dibBits = nullptr;
    h.pixelBuf.clear();
    if (h.d3dMt) { h.d3dMt->Release(); h.d3dMt = nullptr; }
    if (h.d3dCtx) { h.d3dCtx->Release(); h.d3dCtx = nullptr; }
    if (h.d3dDevice) { h.d3dDevice->Release(); h.d3dDevice = nullptr; }
    h.ready = false;
}

XrResult XRAPI_CALL Layer_xrDestroySession(XrSession session) {
    PFN_xrDestroySession nextDestroy = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        SessionState* sess = nullptr;
        auto* inst = FindInstanceForSessionLocked(session, &sess);
        if (inst) nextDestroy = inst->nextDestroySession;
        if (sess) DestroySessionHud(inst, *sess);
        g_sessions.erase(session);
    }
    return nextDestroy ? nextDestroy(session) : XR_ERROR_HANDLE_INVALID;
}

XrResult XRAPI_CALL Layer_xrWaitFrame(XrSession session, const XrFrameWaitInfo* frameWaitInfo, XrFrameState* frameState) {
    PFN_xrWaitFrame nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto* inst = FindInstanceForSessionLocked(session);
        if (!inst) return XR_ERROR_HANDLE_INVALID;
        nextFn = inst->nextWaitFrame;
    }
    const XrResult res = nextFn(session, frameWaitInfo, frameState);
    if (XR_SUCCEEDED(res) && frameState) {
        bool shouldProcess = false;
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            SessionState* sess = nullptr;
            auto* inst = FindInstanceForSessionLocked(session, &sess);
            if (inst && sess && inst->active) {
                sess->frameCount++;
                shouldProcess = true;
            }
        }
        if (shouldProcess) ProcessR3L3PulseFrame(session);
    }
    return res;
}

XrResult XRAPI_CALL Layer_xrGetActionStateBoolean(XrSession session, const XrActionStateGetInfo* getInfo, XrActionStateBoolean* state) {
    PFN_xrGetActionStateBoolean nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto* inst = FindInstanceForSessionLocked(session);
        if (!inst) return XR_ERROR_HANDLE_INVALID;
        nextFn = inst->nextGetActionStateBoolean;
    }
    if (!nextFn) return XR_ERROR_FUNCTION_UNSUPPORTED;

    const XrResult res = nextFn(session, getInfo, state);
    if (XR_SUCCEEDED(res) && getInfo && state) {
        std::lock_guard<std::mutex> lock(g_mutex);
        SessionState* sess = nullptr;
        auto* inst = FindInstanceForSessionLocked(session, &sess);
        if (inst && sess && inst->active && (sess->pulse.active || sess->pulse.changedStickClick)) {
            const R3L3PulseState& p = sess->pulse;
            const bool matchHand = p.rightOnly
                ? (getInfo->subactionPath == inst->rightHandPath)
                : (getInfo->subactionPath == XR_NULL_PATH ||
                   getInfo->subactionPath == inst->leftHandPath ||
                   getInfo->subactionPath == inst->rightHandPath);
            if (getInfo->action == inst->stickClickAction && matchHand) {
                state->isActive = XR_TRUE;
                state->currentState = p.injectStickClick ? XR_TRUE : XR_FALSE;
                state->changedSinceLastSync = p.changedStickClick ? XR_TRUE : XR_FALSE;
            } else if ((getInfo->action == inst->primaryAction || getInfo->action == inst->secondaryAction) && p.active) {
                // Keep face buttons unpressed during the pulse so GTAVXR accepts it cleanly
                state->isActive = XR_TRUE;
                state->currentState = XR_FALSE;
                state->changedSinceLastSync = XR_FALSE;
            }
        }
    }
    return res;
}

XrResult XRAPI_CALL Layer_xrGetActionStateVector2f(XrSession session, const XrActionStateGetInfo* getInfo, XrActionStateVector2f* state) {
    PFN_xrGetActionStateVector2f nextFn = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        auto* inst = FindInstanceForSessionLocked(session);
        if (!inst) return XR_ERROR_HANDLE_INVALID;
        nextFn = inst->nextGetActionStateVector2f;
    }
    if (!nextFn) return XR_ERROR_FUNCTION_UNSUPPORTED;

    const XrResult res = nextFn(session, getInfo, state);
    if (XR_SUCCEEDED(res) && getInfo && state) {
        std::lock_guard<std::mutex> lock(g_mutex);
        SessionState* sess = nullptr;
        auto* inst = FindInstanceForSessionLocked(session, &sess);
        if (inst && sess && inst->active && sess->pulse.active && getInfo->action == inst->stickAction) {
            // Ensure both hands report active & centered sticks during the R3+L3 pulse
            state->isActive = XR_TRUE;
            state->currentState = XrVector2f{0.0f, 0.0f};
            state->changedSinceLastSync = XR_FALSE;
        }
    }
    return res;
}

// ============================================================================
// OpenXR Head-Locked HUD Quad Renderer (GTAVXR Center-Vision Exit & Toasts)
// ============================================================================
HANDLE g_hudMap = nullptr;
const SharedHudIpc* g_hudView = nullptr;
uint64_t g_lastHudOpenTry = 0;

bool ReadHudIpcState(SharedHudIpc& out) {
    const uint64_t now = GetTickCount64();
    if (!g_hudView && (now - g_lastHudOpenTry >= 1500)) {
        g_lastHudOpenTry = now;
        g_hudMap = OpenFileMappingA(FILE_MAP_READ, FALSE, kHudMapName);
        if (g_hudMap) {
            g_hudView = static_cast<const SharedHudIpc*>(
                MapViewOfFile(g_hudMap, FILE_MAP_READ, 0, 0, sizeof(SharedHudIpc)));
            if (!g_hudView) {
                CloseHandle(g_hudMap);
                g_hudMap = nullptr;
            }
        }
    }
    if (!g_hudView) return false;
    out = *g_hudView;
    if (out.magic != kHudMagic || out.version != 1) return false;
    if (now > out.tickMs && (now - out.tickMs) > 1500) return false;
    return true;
}

void DrawGdiTextCentered(HDC hdc, HFONT font, const char* utf8Text, RECT rc, COLORREF color) {
    if (!utf8Text || !utf8Text[0]) return;
    wchar_t wbuf[128]{};
    MultiByteToWideChar(CP_UTF8, 0, utf8Text, -1, wbuf, 128);
    SelectObject(hdc, font);
    SetTextColor(hdc, color);
    SetBkMode(hdc, TRANSPARENT);
    DrawTextW(hdc, wbuf, -1, &rc, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_END_ELLIPSIS);
}

bool EnsureHudGdiReady(HudQuadState& h) {
    if (h.memDc && h.bmp && h.dibBits && h.titleFont && h.subFont) return true;
    constexpr int W = static_cast<int>(HudQuadState::kTexW);
    constexpr int H = static_cast<int>(HudQuadState::kTexH);

    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = W;
    bmi.bmiHeader.biHeight = -H;
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;

    HDC screenDc = GetDC(nullptr);
    if (!h.memDc) h.memDc = CreateCompatibleDC(screenDc);
    if (h.memDc && !h.bmp) {
        h.bmp = CreateDIBSection(h.memDc, &bmi, DIB_RGB_COLORS, &h.dibBits, nullptr, 0);
        if (h.bmp) h.oldBmp = SelectObject(h.memDc, h.bmp);
    }
    ReleaseDC(nullptr, screenDc);

    if (!h.titleFont) {
        h.titleFont = CreateFontW(25, 0, 0, 0, FW_BOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                  OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                  DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    if (!h.subFont) {
        h.subFont = CreateFontW(21, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                                OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                                DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    }
    h.pixelBuf.resize(static_cast<size_t>(W) * static_cast<size_t>(H) * 4u);
    return h.memDc && h.bmp && h.dibBits && h.titleFont && h.subFont;
}

void RenderHudPixels(HudQuadState& h, const SharedHudIpc& st, bool swapRB) {
    if (!EnsureHudGdiReady(h)) return;
    constexpr int W = static_cast<int>(HudQuadState::kTexW);
    constexpr int H = static_cast<int>(HudQuadState::kTexH);

    HDC memDc = h.memDc;
    HBRUSH clearBr = CreateSolidBrush(RGB(1, 2, 3));
    RECT fullRc{0, 0, W, H};
    FillRect(memDc, &fullRc, clearBr);
    DeleteObject(clearBr);

    auto drawCard = [&](int x, int y, int w, int ch, COLORREF borderCol, COLORREF fillCol) {
        HBRUSH br = CreateSolidBrush(fillCol);
        HPEN pen = CreatePen(PS_SOLID, 2, borderCol);
        SelectObject(memDc, br);
        SelectObject(memDc, pen);
        RoundRect(memDc, x, y, x + w, y + ch, 14, 14);
        DeleteObject(br);
        DeleteObject(pen);
    };

    if (st.toastVisible) {
        uint8_t ar = static_cast<uint8_t>((st.toastAccentRgb >> 16) & 0xFF);
        uint8_t ag = static_cast<uint8_t>((st.toastAccentRgb >> 8) & 0xFF);
        uint8_t ab = static_cast<uint8_t>(st.toastAccentRgb & 0xFF);
        COLORREF accent = RGB(ar, ag, ab);
        const int ty = st.exitVisible ? 8 : 54;
        drawCard(24, ty, W - 48, 74, accent, RGB(15, 23, 42));
        RECT accentRc{28, ty + 8, 36, ty + 66};
        HBRUSH accBr = CreateSolidBrush(accent);
        FillRect(memDc, &accentRc, accBr);
        DeleteObject(accBr);

        DrawGdiTextCentered(memDc, h.subFont, st.toastTitle, RECT{42, ty + 6, W - 36, ty + 34}, RGB(148, 163, 184));
        DrawGdiTextCentered(memDc, h.titleFont, st.toastValue, RECT{42, ty + 32, W - 36, ty + 68}, RGB(248, 250, 252));
    }

    if (st.exitVisible) {
        const int ey = st.toastVisible ? 92 : 46;
        COLORREF border = (st.exitState == 3) ? RGB(16, 185, 129) : RGB(245, 158, 11);
        drawCard(16, ey, W - 32, 92, border, RGB(12, 18, 30));

        DrawGdiTextCentered(memDc, h.titleFont, st.exitTitle, RECT{26, ey + 8, W - 26, ey + 38},
                            (st.exitState == 3) ? RGB(110, 231, 183) : RGB(253, 230, 138));
        DrawGdiTextCentered(memDc, h.subFont, st.exitSub, RECT{26, ey + 36, W - 26, ey + 60}, RGB(203, 213, 225));

        const int barX = 44, barY = ey + 65, barW = W - 88, barH = 16;
        HBRUSH trackBr = CreateSolidBrush(RGB(45, 55, 72));
        RECT trackRc{barX, barY, barX + barW, barY + barH};
        FillRect(memDc, &trackRc, trackBr);
        DeleteObject(trackBr);

        float p = std::clamp(st.exitProgress, 0.0f, 1.0f);
        if (st.exitState == 3) p = 1.0f;
        else if (st.exitState == 2) p = 0.14f;
        int fillW = static_cast<int>(static_cast<float>(barW) * p);
        if (fillW > 2) {
            COLORREF fillCol = (st.exitState == 3)
                ? RGB(16, 185, 129)
                : RGB(245, static_cast<int>(158.0f * (1.0f - p * 0.65f)), 30);
            HBRUSH fillBr = CreateSolidBrush(fillCol);
            RECT fillRc{barX, barY, barX + fillW, barY + barH};
            FillRect(memDc, &fillRc, fillBr);
            DeleteObject(fillBr);
        }
    }

    GdiFlush();

    const uint8_t* src = static_cast<const uint8_t*>(h.dibBits);
    uint8_t* dst = h.pixelBuf.data();
    for (int i = 0; i < W * H; ++i) {
        uint8_t b = src[i * 4 + 0];
        uint8_t g = src[i * 4 + 1];
        uint8_t r = src[i * 4 + 2];
        uint8_t a = (r == 1 && g == 2 && b == 3) ? 0 : 232;
        if (a > 0 && (r > 55 || g > 55 || b > 55)) a = 255;

        uint8_t pr = static_cast<uint8_t>((static_cast<uint32_t>(r) * a) / 255u);
        uint8_t pg = static_cast<uint8_t>((static_cast<uint32_t>(g) * a) / 255u);
        uint8_t pb = static_cast<uint8_t>((static_cast<uint32_t>(b) * a) / 255u);

        if (swapRB) {
            dst[static_cast<size_t>(i) * 4 + 0] = pr;
            dst[static_cast<size_t>(i) * 4 + 1] = pg;
            dst[static_cast<size_t>(i) * 4 + 2] = pb;
        } else {
            dst[static_cast<size_t>(i) * 4 + 0] = pb;
            dst[static_cast<size_t>(i) * 4 + 1] = pg;
            dst[static_cast<size_t>(i) * 4 + 2] = pr;
        }
        dst[static_cast<size_t>(i) * 4 + 3] = a;
    }
}

bool EnsureHudQuadInitialized(InstanceState* inst, XrSession session, SessionState* sess) {
    HudQuadState& h = sess->hud;
    if (h.ready) return true;
    if (h.initAttempted || !h.d3dDevice || !h.d3dCtx ||
        !inst->nextCreateReferenceSpace || !inst->nextEnumerateSwapchainFormats ||
        !inst->nextCreateSwapchain || !inst->nextEnumerateSwapchainImages) {
        return false;
    }
    h.initAttempted = true;

    XrReferenceSpaceCreateInfo rsci{};
    rsci.type = XR_TYPE_REFERENCE_SPACE_CREATE_INFO;
    rsci.referenceSpaceType = 1;
    rsci.poseInReferenceSpace.orientation = {0.f, 0.f, 0.f, 1.f};
    if (XR_FAILED(inst->nextCreateReferenceSpace(session, &rsci, &h.viewSpace)) || !h.viewSpace) {
        LayerLog("HUD Quad: xrCreateReferenceSpace(VIEW) failed");
        return false;
    }

    uint32_t fmtCount = 0;
    inst->nextEnumerateSwapchainFormats(session, 0, &fmtCount, nullptr);
    std::vector<int64_t> fmts(fmtCount);
    if (fmtCount > 0) inst->nextEnumerateSwapchainFormats(session, fmtCount, &fmtCount, fmts.data());

    int64_t chosen = 87;
    const int64_t candidates[] = {87, 91, 28, 29};
    for (int64_t c : candidates) {
        if (std::find(fmts.begin(), fmts.end(), c) != fmts.end()) {
            chosen = c;
            break;
        }
    }
    h.swapFormat = chosen;

    XrSwapchainCreateInfo sci{};
    sci.type = XR_TYPE_SWAPCHAIN_CREATE_INFO;
    sci.usageFlags = XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT | XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT;
    sci.format = chosen;
    sci.sampleCount = 1;
    sci.width = HudQuadState::kTexW;
    sci.height = HudQuadState::kTexH;
    sci.faceCount = 1;
    sci.arraySize = 1;
    sci.mipCount = 1;
    if (XR_FAILED(inst->nextCreateSwapchain(session, &sci, &h.swapchain)) || !h.swapchain) {
        LayerLog("HUD Quad: xrCreateSwapchain failed (fmt=%lld)", static_cast<long long>(chosen));
        return false;
    }

    uint32_t imgCount = 0;
    inst->nextEnumerateSwapchainImages(h.swapchain, 0, &imgCount, nullptr);
    if (imgCount == 0) return false;
    std::vector<XrSwapchainImageD3D11KHR> imgs(imgCount);
    for (auto& im : imgs) im.type = XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR;
    if (XR_FAILED(inst->nextEnumerateSwapchainImages(
            h.swapchain, imgCount, &imgCount, reinterpret_cast<XrSwapchainImageBaseHeader*>(imgs.data())))) {
        return false;
    }
    h.swapTextures.clear();
    for (uint32_t i = 0; i < imgCount; ++i) h.swapTextures.push_back(imgs[i].texture);
    h.ready = !h.swapTextures.empty();
    LayerLog("HUD Quad initialized (fmt=%lld, images=%u)", static_cast<long long>(chosen), imgCount);
    return h.ready;
}

XrResult XRAPI_CALL Layer_xrEndFrame(XrSession session, const XrFrameEndInfo* frameEndInfo) {
    PFN_xrEndFrame nextFn = nullptr;
    InstanceState* inst = nullptr;
    SessionState* sess = nullptr;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        inst = FindInstanceForSessionLocked(session, &sess);
        if (inst) nextFn = inst->nextEndFrame;
    }
    if (!nextFn) return XR_ERROR_HANDLE_INVALID;
    if (!frameEndInfo || !inst || !sess || !inst->active) return nextFn(session, frameEndInfo);

    SharedHudIpc hudSt{};
    if (!ReadHudIpcState(hudSt) || !hudSt.vrOverlayEnabled || (!hudSt.exitVisible && !hudSt.toastVisible)) {
        return nextFn(session, frameEndInfo);
    }

    if (!EnsureHudQuadInitialized(inst, session, sess)) {
        return nextFn(session, frameEndInfo);
    }

    HudQuadState& h = sess->hud;
    if (hudSt.seq != h.lastSeq && inst->nextAcquireSwapchainImage &&
        inst->nextWaitSwapchainImage && inst->nextReleaseSwapchainImage) {
        uint32_t imgIdx = 0;
        XrSwapchainImageAcquireInfo ai{};
        ai.type = XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO;
        if (XR_SUCCEEDED(inst->nextAcquireSwapchainImage(h.swapchain, &ai, &imgIdx)) &&
            imgIdx < h.swapTextures.size()) {
            XrSwapchainImageWaitInfo wi{};
            wi.type = XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO;
            wi.timeout = 0;  // Non-blocking: never stall VR AER frame pacing
            if (XR_SUCCEEDED(inst->nextWaitSwapchainImage(h.swapchain, &wi))) {
                const bool swapRB = (h.swapFormat == 28 || h.swapFormat == 29);
                RenderHudPixels(h, hudSt, swapRB);
                if (!h.pixelBuf.empty() && h.swapTextures[imgIdx]) {
                    if (h.d3dMt) h.d3dMt->Enter();
                    h.d3dCtx->UpdateSubresource(h.swapTextures[imgIdx], 0, nullptr, h.pixelBuf.data(),
                                                HudQuadState::kTexW * 4u, 0);
                    if (h.d3dMt) h.d3dMt->Leave();
                }
                h.lastSeq = hudSt.seq;
            }
            XrSwapchainImageReleaseInfo ri{};
            ri.type = XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO;
            inst->nextReleaseSwapchainImage(h.swapchain, &ri);
        }
    }

    if (h.lastSeq == 0) {
        return nextFn(session, frameEndInfo);
    }

    const float scale = std::clamp(hudSt.hudScale, 0.5f, 2.0f);
    const float vOffset = (0.50f - std::clamp(hudSt.hudVerticalPos, 0.15f, 0.85f)) * 0.85f;

    XrCompositionLayerQuad quad{};
    quad.type = XR_TYPE_COMPOSITION_LAYER_QUAD;
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
    quad.space = h.viewSpace;
    quad.eyeVisibility = 0;
    quad.subImage.swapchain = h.swapchain;
    quad.subImage.imageRect = {{0, 0}, {static_cast<int32_t>(HudQuadState::kTexW), static_cast<int32_t>(HudQuadState::kTexH)}};
    quad.subImage.imageArrayIndex = 0;
    quad.pose.orientation = {0.f, 0.f, 0.f, 1.f};
    quad.pose.position = {0.f, vOffset, -2.0f};
    quad.size = {0.60f * scale, 0.225f * scale};

    if (frameEndInfo->layerCount >= sess->hud.maxLayers) {
        return nextFn(session, frameEndInfo);
    }

    std::vector<const XrCompositionLayerBaseHeader*> layers;
    if (frameEndInfo->layerCount > 0 && frameEndInfo->layers) {
        layers.assign(frameEndInfo->layers, frameEndInfo->layers + frameEndInfo->layerCount);
    }
    layers.push_back(reinterpret_cast<const XrCompositionLayerBaseHeader*>(&quad));

    XrFrameEndInfo modified = *frameEndInfo;
    modified.layerCount = static_cast<uint32_t>(layers.size());
    modified.layers = layers.data();
    XrResult endRes = nextFn(session, &modified);
    if (endRes == XR_ERROR_LAYER_LIMIT_EXCEEDED) {
        return nextFn(session, frameEndInfo);
    }
    return endRes;
}

XrResult XRAPI_CALL Layer_xrGetInstanceProcAddr(XrInstance instance, const char* name, PFN_xrVoidFunction* function) {
    if (!name || !function) return XR_ERROR_VALIDATION_FAILURE;

    PFN_xrGetInstanceProcAddr nextGipa = nullptr;
    bool active = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        if (auto* inst = FindInstanceLocked(instance)) {
            nextGipa = inst->nextGetInstanceProcAddr;
            active = inst->active;
        }
    }
    if (!active || !nextGipa) return nextGipa ? nextGipa(instance, name, function) : XR_ERROR_HANDLE_INVALID;

    if (std::strcmp(name, "xrGetInstanceProcAddr") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrGetInstanceProcAddr); return XR_SUCCESS; }
    if (std::strcmp(name, "xrDestroyInstance") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrDestroyInstance); return XR_SUCCESS; }
    if (std::strcmp(name, "xrCreateActionSet") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrCreateActionSet); return XR_SUCCESS; }
    if (std::strcmp(name, "xrDestroyActionSet") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrDestroyActionSet); return XR_SUCCESS; }
    if (std::strcmp(name, "xrCreateAction") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrCreateAction); return XR_SUCCESS; }
    if (std::strcmp(name, "xrDestroyAction") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrDestroyAction); return XR_SUCCESS; }
    if (std::strcmp(name, "xrCreateSession") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrCreateSession); return XR_SUCCESS; }
    if (std::strcmp(name, "xrDestroySession") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrDestroySession); return XR_SUCCESS; }
    if (std::strcmp(name, "xrWaitFrame") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrWaitFrame); return XR_SUCCESS; }
    if (std::strcmp(name, "xrGetActionStateBoolean") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrGetActionStateBoolean); return XR_SUCCESS; }
    if (std::strcmp(name, "xrGetActionStateVector2f") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrGetActionStateVector2f); return XR_SUCCESS; }
    if (std::strcmp(name, "xrEndFrame") == 0) { *function = reinterpret_cast<PFN_xrVoidFunction>(Layer_xrEndFrame); return XR_SUCCESS; }

    return nextGipa(instance, name, function);
}

XrResult XRAPI_CALL Layer_xrCreateApiLayerInstance(const XrInstanceCreateInfo* info, const XrApiLayerCreateInfo* apiLayerInfo, XrInstance* instance) {
    if (!apiLayerInfo ||
        apiLayerInfo->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_CREATE_INFO ||
        apiLayerInfo->structVersion != XR_API_LAYER_CREATE_INFO_STRUCT_VERSION ||
        apiLayerInfo->structSize != sizeof(XrApiLayerCreateInfo) ||
        !apiLayerInfo->nextInfo ||
        apiLayerInfo->nextInfo->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_NEXT_INFO ||
        apiLayerInfo->nextInfo->structVersion != XR_API_LAYER_NEXT_INFO_STRUCT_VERSION ||
        apiLayerInfo->nextInfo->structSize != sizeof(XrApiLayerNextInfo)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    XrApiLayerNextInfo* thisInfo = apiLayerInfo->nextInfo;
    PFN_xrGetInstanceProcAddr nextGipa = thisInfo->nextGetInstanceProcAddr;
    PFN_xrCreateApiLayerInstance nextCali = thisInfo->nextCreateApiLayerInstance;

    XrApiLayerCreateInfo nextLayerInfo = *apiLayerInfo;
    nextLayerInfo.nextInfo = thisInfo->next;

    XrResult res = nextCali(info, &nextLayerInfo, instance);
    if (XR_FAILED(res)) return res;

    InstanceState st;
    st.active = IsTargetExecutable();
    st.instance = *instance;
    st.nextGetInstanceProcAddr = nextGipa;
    LayerLog("xrCreateApiLayerInstance active=%d (R3+L3 shortcut bridge)", st.active ? 1 : 0);
    if (st.active) {
        nextGipa(*instance, "xrDestroyInstance", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextDestroyInstance));
        nextGipa(*instance, "xrStringToPath", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextStringToPath));
        nextGipa(*instance, "xrCreateActionSet", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextCreateActionSet));
        nextGipa(*instance, "xrDestroyActionSet", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextDestroyActionSet));
        nextGipa(*instance, "xrCreateAction", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextCreateAction));
        nextGipa(*instance, "xrDestroyAction", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextDestroyAction));
        nextGipa(*instance, "xrGetSystemProperties", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextGetSystemProperties));
        nextGipa(*instance, "xrCreateSession", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextCreateSession));
        nextGipa(*instance, "xrDestroySession", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextDestroySession));
        nextGipa(*instance, "xrWaitFrame", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextWaitFrame));
        nextGipa(*instance, "xrGetActionStateBoolean", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextGetActionStateBoolean));
        nextGipa(*instance, "xrGetActionStateVector2f", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextGetActionStateVector2f));
        nextGipa(*instance, "xrCreateReferenceSpace", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextCreateReferenceSpace));
        nextGipa(*instance, "xrDestroySpace", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextDestroySpace));
        nextGipa(*instance, "xrEnumerateSwapchainFormats", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextEnumerateSwapchainFormats));
        nextGipa(*instance, "xrCreateSwapchain", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextCreateSwapchain));
        nextGipa(*instance, "xrDestroySwapchain", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextDestroySwapchain));
        nextGipa(*instance, "xrEnumerateSwapchainImages", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextEnumerateSwapchainImages));
        nextGipa(*instance, "xrAcquireSwapchainImage", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextAcquireSwapchainImage));
        nextGipa(*instance, "xrWaitSwapchainImage", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextWaitSwapchainImage));
        nextGipa(*instance, "xrReleaseSwapchainImage", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextReleaseSwapchainImage));
        nextGipa(*instance, "xrEndFrame", reinterpret_cast<PFN_xrVoidFunction*>(&st.nextEndFrame));
        if (st.nextStringToPath) {
            st.nextStringToPath(*instance, "/user/hand/left", &st.leftHandPath);
            st.nextStringToPath(*instance, "/user/hand/right", &st.rightHandPath);
        }
    }

    std::lock_guard<std::mutex> lock(g_mutex);
    g_instances[*instance] = st;
    return XR_SUCCESS;
}

}  // namespace

extern "C" __declspec(dllexport) XrResult XRAPI_CALL xrNegotiateLoaderApiLayerInterface(
    const XrNegotiateLoaderInfo* loaderInfo,
    const char* /*apiLayerName*/,
    XrNegotiateApiLayerRequest* apiLayerRequest) {
    if (!loaderInfo || !apiLayerRequest ||
        loaderInfo->structType != XR_LOADER_INTERFACE_STRUCT_LOADER_INFO ||
        loaderInfo->structSize != sizeof(XrNegotiateLoaderInfo) ||
        apiLayerRequest->structType != XR_LOADER_INTERFACE_STRUCT_API_LAYER_REQUEST ||
        apiLayerRequest->structSize != sizeof(XrNegotiateApiLayerRequest)) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }
    if (loaderInfo->minInterfaceVersion > XR_API_LAYER_INFO_STRUCT_VERSION ||
        loaderInfo->maxInterfaceVersion < XR_API_LAYER_INFO_STRUCT_VERSION) {
        return XR_ERROR_INITIALIZATION_FAILED;
    }

    apiLayerRequest->layerInterfaceVersion = XR_API_LAYER_INFO_STRUCT_VERSION;
    apiLayerRequest->layerApiVersion = XR_CURRENT_API_VERSION;
    apiLayerRequest->getInstanceProcAddr = Layer_xrGetInstanceProcAddr;
    apiLayerRequest->createApiLayerInstance = Layer_xrCreateApiLayerInstance;
    return XR_SUCCESS;
}

BOOL APIENTRY DllMain(HMODULE hModule, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(hModule);
    } else if (reason == DLL_PROCESS_DETACH) {
        if (g_hudView) { UnmapViewOfFile(g_hudView); g_hudView = nullptr; }
        if (g_hudMap) { CloseHandle(g_hudMap); g_hudMap = nullptr; }
        if (g_recenterEvent) {
            CloseHandle(g_recenterEvent);
            g_recenterEvent = nullptr;
        }
        if (g_cameraEvent) {
            CloseHandle(g_cameraEvent);
            g_cameraEvent = nullptr;
        }
    }
    return TRUE;
}
