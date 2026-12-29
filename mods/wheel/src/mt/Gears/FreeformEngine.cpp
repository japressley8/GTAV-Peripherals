// ============================================================================
// FreeformEngine.cpp
// ============================================================================
// Core runtime engine for GTAV_Peripherals.asi (built atop Manual Transmission).
//
// Responsibilities:
//   1. Background DirectInput8 polling thread (D0..D15) with hot-reload of
//      `GTAV_Peripherals.ini` every 2 seconds.
//   2. Per-vehicle classification & capability checks (FreeformVehicleCapabilities.hpp).
//   3. Dual-backend HUD publishing (FreeformHud.hpp: OpenXR VR quad + Scaleform/THEFEED).
//   4. Pause Menu navigation, Hold-to-Exit safety timer, and GTAVXR VR Recenter /
//      1st<->3rd-person camera bridge events.
//   5. Per-category enable/disable handoff and VR/Xbox controller isolation.
//   6. Per-vehicle axis & button injection (Cars, Motorcycles, Bicycles, Planes,
//      Helicopters, Flying Hybrids, Boats, and Submarines/Sub-Cars).
// ============================================================================
#include "FreeformEngine.hpp"

#include "../../../../peripherals_core/FreeformCore.h"

#include "Input/CarControls.hpp"
#include "Memory/MemoryPatcher.hpp"
#include "Memory/VehicleExtensions.hpp"
#include "ScriptSettings.hpp"
#include "Util/Logger.hpp"
#include "Util/MiscEnums.h"
#include "Util/Paths.h"
#include "Util/UIUtils.h"
#include "VehicleData.hpp"
#include "script.h"

#include <inc/enums.h>
#include <inc/natives.h>
#include <inc/types.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <tlhelp32.h>

using VExt = VehicleExtensions;

extern CarControls g_controls;
extern ScriptSettings g_settings;
extern Player g_player;
extern Ped g_playerPed;
extern Vehicle g_playerVehicle;
extern VehicleData g_vehData;

namespace FreeformEngine {
namespace {

std::atomic<bool> g_active{false};
std::atomic<bool> g_runThread{false};
std::thread g_pollThread;

std::mutex g_cfgMtx;
gp::PeripheralsConfig g_cfg{};
std::string g_iniPath;
FILETIME g_iniStamp{};
bool g_haveIniStamp = false;

std::mutex g_snapMtx;
gp::DeviceSnapshot g_snaps[gp::kMaxDevices]{};
gp::FreeformDIManager g_di;
std::atomic<bool> g_diOwnedByThread{false};

// HUD shared memory + Scaleform banner + toast state
HANDLE g_hudMap = nullptr;
gp::PeripheralsHudState* g_hudView = nullptr;
uint32_t g_hudSeq = 1;
ULONGLONG g_toastUntilMs = 0;
uint32_t g_toastAccent = 0x38BDF8u;
char g_toastTitle[64] = {};
char g_toastValue[64] = {};
int g_hudScaleform = 0;
bool g_sfVisible = false;
bool g_sfAnimOutSent = false;
ULONGLONG g_sfFadeOutUntilMs = 0;
std::string g_sfLastTitle;
std::string g_sfLastSub;
int g_lastFeedNotifId = 0;
std::string g_lastExitPrintStr;
bool g_exitPrintActive = false;
ULONGLONG g_lastExitPrintMs = 0;

bool g_hoverHoldActive = false;
float g_hoverHoldZ = 0.f;
Vehicle g_hoverHoldVeh = 0;
bool g_curCategoryEnabled = true;
bool g_curBlockOtherControllers = true;
FreeformEngine::FreeformFfbProfile g_curFfbProfile{};
bool g_ffbInverted = false;

// Live action state & edge tracking
bool g_prevAct[gp::A_Count] = {};
ULONGLONG g_pulseUntil[gp::A_Count] = {};
bool g_prevPause[gp::PA_Count] = {};
bool g_pauseIgnoreUntilRel[gp::PA_Count] = {};
bool g_wasPaused = false;
ULONGLONG g_lastPauseToggleMs = 0;
ULONGLONG g_lastRecenterPulseMs = 0;
ULONGLONG g_recenterHoldUntilMs = 0;
ULONGLONG g_lastCamToggleMs = 0;

// Exit hold timer state (center-vision popup + stay-after-trigger)
bool g_exitHolding = false;
bool g_exitFired = false;
ULONGLONG g_exitPressStartMs = 0;
ULONGLONG g_exitTriggerMs = 0;
bool g_exitTaskSent = false;
ULONGLONG g_exitPulseUntilMs = 0;
ULONGLONG g_exitEarlyStayUntilMs = 0;
ULONGLONG g_exitCompleteStayUntilMs = 0;

// Virtual key hold states
bool g_fireKeyDown = false;
bool g_tabKeyDown = false;
bool g_counterKeyDown = false;
bool g_acceptKeyDown = false;
ULONGLONG g_acceptKeyUntilMs = 0;

// MT assist state snapshots
bool g_prevAbs = false, g_prevEsc = false, g_prevTcs = false;
int g_prevShiftMode = -1;

// Active per-tick evaluation cache
gp::VehicleKind g_curKind = gp::VehicleKind::Car;
gp::AxisStateMode g_curStateMode = gp::AxisStateMode::Ground;
gp::VehicleKind g_prevKind = gp::VehicleKind::Car;
gp::AxisStateMode g_prevStateMode = gp::AxisStateMode::Ground;
gp::DriveMode g_curDriveMode = gp::DriveMode::Automatic;
bool g_forceDriveOnLand = false;
gp::VehicleEval g_curEval{};
gp::BicyclePumpTracker g_bikePump{};
float g_curHwMaxDeg = 900.f;
float g_curVehLockDeg = 720.f;
bool g_actDown[gp::A_Count] = {};
bool g_actJust[gp::A_Count] = {};
bool g_actRel[gp::A_Count] = {};
ULONGLONG g_actHoldStart[gp::A_Count] = {};
bool g_hasControlVeh = false;

bool IsUtilityArmVehicle(Vehicle veh) {
    if (veh == 0 || !ENTITY::DOES_ENTITY_EXIST(veh)) return false;
    static bool s_utilInit = false;
    static std::vector<Hash> s_utilModels;
    if (!s_utilInit) {
        s_utilInit = true;
        const char* names[] = {
            "forklift", "bulldozer", "towtruck", "towtruck2", "handler", "cutter",
            "dump", "rubble", "tractor", "tractor2", "tractor3",
            "utillitruck", "utillitruck2", "utillitruck3", "tiptruck", "tiptruck2",
            "mixer", "mixer2"
        };
        for (const char* n : names) s_utilModels.push_back(MISC::GET_HASH_KEY(n));
    }
    Hash m = ENTITY::GET_ENTITY_MODEL(veh);
    for (Hash h : s_utilModels) {
        if (m == h) return true;
    }
    return false;
}

bool GetStamp(const std::string& path, FILETIME& out) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExA(path.c_str(), GetFileExInfoStandard, &fad)) return false;
    out = fad.ftLastWriteTime;
    return true;
}

void CopyCstr(char* dst, size_t dstSz, const char* src) {
    if (!dst || dstSz == 0) return;
    if (!src) { dst[0] = '\0'; return; }
    std::snprintf(dst, dstSz, "%s", src);
}

void SetVirtualKeyHeld(bool& flag, WORD vk, bool wantDown) {
    if (flag == wantDown) return;
    flag = wantDown;
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.wScan = static_cast<WORD>(MapVirtualKeyA(vk, MAPVK_VK_TO_VSC));
    in.ki.dwFlags = KEYEVENTF_SCANCODE | (wantDown ? 0u : KEYEVENTF_KEYUP);
    SendInput(1, &in, sizeof(in));
}

std::string FindIniPath() {
    std::string modFolder = Paths::GetModuleFolder(Paths::GetOurModuleHandle());
    std::string p1 = modFolder + "\\GTAV_Peripherals.ini";
    if (std::filesystem::exists(p1)) return p1;
    std::string p2 = Paths::GetModPath() + "\\GTAV_Peripherals.ini";
    if (std::filesystem::exists(p2)) return p2;
    return "";
}

void CheckReloadIni(bool force) {
    static ULONGLONG s_lastCheck = 0;
    ULONGLONG now = GetTickCount64();
    if (!force && (now - s_lastCheck < 2000)) return;
    s_lastCheck = now;

    if (g_iniPath.empty()) g_iniPath = FindIniPath();
    if (g_iniPath.empty()) return;

    FILETIME ft{};
    if (!GetStamp(g_iniPath, ft)) return;
    if (!force && g_haveIniStamp &&
        ft.dwLowDateTime == g_iniStamp.dwLowDateTime &&
        ft.dwHighDateTime == g_iniStamp.dwHighDateTime) {
        return;
    }

    gp::PeripheralsConfig loaded;
    if (gp::LoadPeripheralsConfig(g_iniPath, loaded)) {
        std::lock_guard<std::mutex> lk(g_cfgMtx);
        g_cfg = std::move(loaded);
        g_iniStamp = ft;
        g_haveIniStamp = true;
        g_active.store(true);
        if (!force) NotifyFeature("CONFIG RELOADED", "GTAV_Peripherals.ini", 0x10B981u);
    }
}

void PollThreadProc() {
    HINSTANCE hInst = static_cast<HINSTANCE>(Paths::GetOurModuleHandle());
    if (!g_di.Init(hInst)) {
        g_diOwnedByThread.store(false);
        return;
    }
    g_diOwnedByThread.store(true);
    ULONGLONG lastRescan = GetTickCount64();
    while (g_runThread.load()) {
        int pollMs = 4;
        int rescanSec = 3;
        gp::PeripheralsConfig cfgCopy;
        {
            std::lock_guard<std::mutex> lk(g_cfgMtx);
            cfgCopy = g_cfg;
            pollMs = cfgCopy.pollIntervalMs;
            rescanSec = cfgCopy.rescanSeconds;
        }
        ULONGLONG now = GetTickCount64();
        if (now - lastRescan >= static_cast<ULONGLONG>(rescanSec) * 1000ULL) {
            lastRescan = now;
            g_di.Rescan();
        }
        g_di.PollAll();
        gp::DeviceSnapshot localSnaps[gp::kMaxDevices]{};
        g_di.BuildSnapshots(cfgCopy, localSnaps);
        {
            std::lock_guard<std::mutex> lk(g_snapMtx);
            for (int i = 0; i < gp::kMaxDevices; ++i) g_snaps[i] = localSnaps[i];
        }
        Sleep(static_cast<DWORD>(pollMs));
    }
    g_di.Shutdown();
    g_diOwnedByThread.store(false);
}

void EnsureHudIpcOpen() {
    if (g_hudView) return;
    g_hudMap = CreateFileMappingA(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                  sizeof(gp::PeripheralsHudState), gp::kHudMapName);
    if (g_hudMap) {
        g_hudView = static_cast<gp::PeripheralsHudState*>(
            MapViewOfFile(g_hudMap, FILE_MAP_WRITE, 0, 0, sizeof(gp::PeripheralsHudState)));
    }
}

void TriggerVrRecenterPulse(const gp::PeripheralsConfig& cfg, ULONGLONG now) {
    if (!cfg.vrMode) return;
    if (now - g_lastRecenterPulseMs < 350) return;
    g_lastRecenterPulseMs = now;
    g_recenterHoldUntilMs = now + 90;

    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\GTAVXR_WheelRecenterEvent");
    if (!ev) ev = CreateEventW(nullptr, FALSE, FALSE, L"Local\\GTAVXR_WheelRecenterEvent");
    if (ev) {
        SetEvent(ev);
        CloseHandle(ev);
    }
    NotifyFeature("GTAVXR VIEW", "RECENTERED", 0x38BDF8u);
}

void TriggerVrCameraTogglePulse(const gp::PeripheralsConfig& cfg, ULONGLONG now) {
    if (!cfg.vrMode) return;
    if (now - g_lastCamToggleMs < 450) return;
    g_lastCamToggleMs = now;

    HANDLE ev = OpenEventW(EVENT_MODIFY_STATE, FALSE, L"Local\\GTAVXR_CameraToggleEvent");
    if (!ev) ev = CreateEventW(nullptr, FALSE, FALSE, L"Local\\GTAVXR_CameraToggleEvent");
    if (ev) {
        SetEvent(ev);
        CloseHandle(ev);
    }
    NotifyFeature("CAMERA VIEW", "1ST / 3RD PERSON", 0x38BDF8u);
}

// Vehicle classification, state-mode detection, and per-model capability tables
#include "FreeformVehicleCapabilities.hpp"

void SendMouseWheelDelta(int delta) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_WHEEL;
    in.mi.mouseData = static_cast<DWORD>(delta);
    SendInput(1, &in, sizeof(in));
}

// Dual-backend Center-Vision HUD (OpenXR shared memory + GTA V Scaleform / THEFEED)
#include "FreeformHud.hpp"

void UpdatePauseMenu(const gp::PeripheralsConfig& cfg, const gp::DeviceSnapshot* snaps,
                     bool pausedGlobal, ULONGLONG now) {
    if (!pausedGlobal) {
        SetVirtualKeyHeld(g_acceptKeyDown, VK_RETURN, false);
        g_acceptKeyUntilMs = 0;
        for (int p = 0; p < gp::PA_Count; ++p) {
            g_prevPause[p] = false;
            g_pauseIgnoreUntilRel[p] = false;
        }
        g_wasPaused = false;
        return;
    }

    bool justEntered = !g_wasPaused;
    g_wasPaused = true;

    bool rawDown[gp::PA_Count] = {};
    gp::EvaluateActionChords(snaps, gp::kMaxDevices, cfg.pauseButtons, rawDown, gp::PA_Count, cfg.povDiagonalsTriggerCardinals);

    auto activeEdge = [&](int p, bool hold) -> bool {
        bool down = rawDown[p];
        if (justEntered && down) g_pauseIgnoreUntilRel[p] = true;
        if (g_pauseIgnoreUntilRel[p]) {
            if (!down) g_pauseIgnoreUntilRel[p] = false;
            g_prevPause[p] = down;
            return false;
        }
        bool jp = down && !g_prevPause[p];
        g_prevPause[p] = down;
        return hold ? down : jp;
    };

    const int kPauseCtrls[gp::PA_Count] = {
        eControl::ControlFrontendAccept, eControl::ControlFrontendCancel,
        eControl::ControlFrontendX, eControl::ControlFrontendY,
        eControl::ControlFrontendLb, eControl::ControlFrontendRb,
        eControl::ControlFrontendLt, eControl::ControlFrontendRt,
        eControl::ControlFrontendUp, eControl::ControlFrontendDown,
        eControl::ControlFrontendLeft, eControl::ControlFrontendRight,
        eControl::ControlMapPointOfInterest, eControl::ControlFrontendDelete
    };

    bool acceptJust = false;
    for (int p = 0; p < gp::PA_LT; ++p) {
        if (activeEdge(p, false)) {
            PAD::SET_CONTROL_VALUE_NEXT_FRAME(2, kPauseCtrls[p], 1.0f);
            if (p == gp::PA_Accept) acceptJust = true;
        }
    }
    if (activeEdge(gp::PA_LT, true)) PAD::SET_CONTROL_VALUE_NEXT_FRAME(2, kPauseCtrls[gp::PA_LT], 1.0f);
    if (activeEdge(gp::PA_RT, true)) PAD::SET_CONTROL_VALUE_NEXT_FRAME(2, kPauseCtrls[gp::PA_RT], 1.0f);
    if (activeEdge(gp::PA_MapPOI, false)) PAD::SET_CONTROL_VALUE_NEXT_FRAME(2, kPauseCtrls[gp::PA_MapPOI], 1.0f);
    if (activeEdge(gp::PA_Delete, false)) PAD::SET_CONTROL_VALUE_NEXT_FRAME(2, kPauseCtrls[gp::PA_Delete], 1.0f);

    bool navUp = activeEdge(gp::PA_Up, true);
    bool navDn = activeEdge(gp::PA_Down, true);
    bool navLt = activeEdge(gp::PA_Left, true);
    bool navRt = activeEdge(gp::PA_Right, true);
    float axX = (navRt ? 1.f : 0.f) - (navLt ? 1.f : 0.f);
    float axY = (navDn ? 1.f : 0.f) - (navUp ? 1.f : 0.f);
    if (axX != 0.f) PAD::SET_CONTROL_VALUE_NEXT_FRAME(2, eControl::ControlFrontendAxisX, axX);
    if (axY != 0.f) PAD::SET_CONTROL_VALUE_NEXT_FRAME(2, eControl::ControlFrontendAxisY, axY);

    PAD::ENABLE_CONTROL_ACTION(2, eControl::ControlFrontendAccept, TRUE);
    if (PAD::IS_USING_KEYBOARD_AND_MOUSE(2) != FALSE && acceptJust) {
        g_acceptKeyUntilMs = now + 50;
    }
    SetVirtualKeyHeld(g_acceptKeyDown, VK_RETURN, now < g_acceptKeyUntilMs);
}

void InjectControl(int id, float val = 1.0f) {
    PAD::ENABLE_CONTROL_ACTION(0, id, TRUE);
    PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, id, val);
}

int WheelControlToAction(int wheelControlType) {
    using W = CarControls::WheelControlType;
    switch (static_cast<W>(wheelControlType)) {
        case W::ShiftUp: return gp::A_ShiftUp;
        case W::ShiftDown: return gp::A_ShiftDown;
        case W::Engine: return gp::A_Engine;
        case W::Handbrake: return gp::A_Handbrake;
        case W::Horn: return gp::A_Horn;
        case W::Lights: return gp::A_Headlights;
        case W::LightsHighFlash: return gp::A_HighBeamFlash;
        case W::IndicatorLeft: return gp::A_IndLeft;
        case W::IndicatorRight: return gp::A_IndRight;
        case W::IndicatorHazard: return gp::A_IndHazard;
        case W::APark: return gp::A_AutoP;
        case W::AReverse: return gp::A_AutoR;
        case W::ANeutral: return gp::A_AutoN;
        case W::ADrive: return gp::A_AutoD;
        case W::HR: return gp::A_HPattern0;
        case W::H1: return gp::A_HPattern1;
        case W::H2: return gp::A_HPattern2;
        case W::H3: return gp::A_HPattern3;
        case W::H4: return gp::A_HPattern4;
        case W::H5: return gp::A_HPattern5;
        case W::H6: return gp::A_HPattern6;
        case W::H7: return gp::A_HPattern7;
        case W::H8: return gp::A_HPattern8;
        case W::H9: return gp::A_HPattern9;
        case W::H10: return gp::A_HPattern10;
        case W::CycleAssists: return gp::A_CycleAssists;
        case W::ToggleABS: return gp::A_ToggleABS;
        case W::ToggleESC: return gp::A_ToggleESC;
        case W::ToggleTCS: return gp::A_ToggleTCS;
        case W::LookLeft: return gp::A_LookLeft;
        case W::LookRight: return gp::A_LookRight;
        case W::LookBack: return gp::A_LookBehind;
        case W::EnterExitVehicle: return gp::A_ExitVehicle;
        default: return -1;
    }
}


// ============================================================================
// Boat/Jet Ski armed-throttle write blockers
//
// GTAVXR drops the injected accelerate control while the driver is in the
// armed/aiming context. The game then runs two code paths that overwrite the
// vehicle's throttleP ([rbx+disp]) and throttle ([rbx+disp]) fields after our
// script tick. Instead of a spinning writer thread, we temporarily replace the
// two store instructions with a near jump to a small trampoline that:
//   * checks whether this write targets the player's current vehicle field
//     (effective address == our throttleP/throttle pointer) and the blocker is
//     armed; if so, skips only that store, so other vehicles keep writing
//   * otherwise executes the original instruction unchanged.
// The original bytes are restored whenever the condition ends (and on every
// exit path: leaving the boat, pause, shutdown/unload).
// Both sites are found by byte pattern with surrounding context and must be
// unique. If either is not found unambiguously, or if allocation fails, the
// hooks stay disabled and the velocity assist fallback remains active.
// ============================================================================
struct BoatHookTramp {
    uint8_t* page = nullptr;
    uint64_t* target = nullptr;  // effective address that must be blocked
    uint64_t* blocked = nullptr; // skipped-write counter
    uint8_t* active = nullptr;   // 1 while blocking is armed
};

constexpr size_t kBoatTrampDataOff = 0x100;
std::mutex g_boatHookMtx;
bool g_boatHookInitTried = false;
bool g_boatHookReady = false;
bool g_boatHookPatchApplied = false;
bool g_boatHookFailureLogged = false;
uintptr_t g_boatHookSiteThrP = 0;
uintptr_t g_boatHookSiteThr = 0;
uint8_t g_boatHookOrigThrP[8]{};
uint8_t g_boatHookOrigThr[5]{};
BoatHookTramp g_boatHookTrampThrP;
BoatHookTramp g_boatHookTrampThr;

std::vector<uintptr_t> BoatFindPatternInExecutableSections(const uint8_t* pat, const char* mask, size_t len) {
    std::vector<uintptr_t> out;
    if (!pat || !mask || len == 0 || std::strlen(mask) != len) return out;
    HMODULE mod = GetModuleHandle(nullptr);
    if (!mod) return out;
    const auto* base = reinterpret_cast<const uint8_t*>(mod);
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE) return out;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return out;

    const auto* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD s = 0; s < nt->FileHeader.NumberOfSections; ++s, ++sec) {
        if ((sec->Characteristics & IMAGE_SCN_MEM_EXECUTE) == 0) continue;
        if (sec->Characteristics & IMAGE_SCN_MEM_DISCARDABLE) continue;
        const size_t size = static_cast<size_t>(sec->Misc.VirtualSize);
        if (size < len) continue;
        const uint8_t* sbase = base + sec->VirtualAddress;
        const size_t last = size - len;
        for (size_t i = 0; i <= last; ++i) {
            if (mask[0] != '?' && sbase[i] != pat[0]) continue;
            size_t j = 1;
            for (; j < len; ++j) {
                if (mask[j] != '?' && sbase[i + j] != pat[j]) break;
            }
            if (j == len) {
                out.push_back(reinterpret_cast<uintptr_t>(sbase + i));
                if (out.size() > 8) return out;
            }
        }
    }
    return out;
}

uint8_t* BoatAllocTrampolineNear(uintptr_t target) {
    SYSTEM_INFO si{};
    GetSystemInfo(&si);
    const uintptr_t gran = si.dwAllocationGranularity ? si.dwAllocationGranularity : 0x10000ULL;
    const uintptr_t maxDelta = 0x70000000ULL; // safely inside rel32 range
    const uintptr_t baseCand = target & ~(gran - 1);
    const size_t maxSteps = static_cast<size_t>(maxDelta / gran);
    for (size_t step = 1; step <= maxSteps; ++step) {
        const uintptr_t delta = step * gran;
        for (int dir = 0; dir < 2; ++dir) {
            uintptr_t cand = 0;
            if (dir == 0) {
                if (baseCand > UINTPTR_MAX - delta) continue;
                cand = baseCand + delta;
            } else {
                if (baseCand <= delta) continue;
                cand = baseCand - delta;
            }
            if (cand < gran || cand > 0x7FFFFFFF0000ULL) continue;
            void* p = VirtualAlloc(reinterpret_cast<void*>(cand), 0x1000,
                                   MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
            if (!p) continue;
            const uintptr_t got = reinterpret_cast<uintptr_t>(p);
            const uint64_t dist = got > target ? static_cast<uint64_t>(got - target)
                                               : static_cast<uint64_t>(target - got);
            if (dist < 0x7E000000ULL) return static_cast<uint8_t*>(p);
            VirtualFree(p, 0, MEM_RELEASE);
        }
    }
    return nullptr;
}

bool BoatBuildTrampoline(BoatHookTramp& tr, uintptr_t instrAddr, size_t instrLen,
                         const uint8_t* origBytes, int32_t fieldDisp) {
    uint8_t* page = tr.page;
    if (!page || !origBytes || instrLen == 0 || instrLen > 8) return false;
    std::memset(page, 0, 0x1000);
    tr.target = reinterpret_cast<uint64_t*>(page + kBoatTrampDataOff);
    tr.blocked = reinterpret_cast<uint64_t*>(page + kBoatTrampDataOff + 8);
    tr.active = page + kBoatTrampDataOff + 16;
    *tr.target = 0;
    *tr.blocked = 0;
    *tr.active = 0;

    size_t p = 0;
    auto put = [&](uint8_t b) { page[p++] = b; };

    // pushfq; push rax
    put(0x9C);
    put(0x50);
    // cmp byte ptr [rip+active], 0
    put(0x80); put(0x3D);
    const size_t cmpActiveDispPos = p; p += 4;
    put(0x00);
    // je run_orig
    put(0x74);
    const size_t jeRelPos = p++;
    // lea rax, [rbx+disp32]
    put(0x48); put(0x8D); put(0x83);
    std::memcpy(page + p, &fieldDisp, 4); p += 4;
    // cmp rax, qword ptr [rip+target]
    put(0x48); put(0x3B); put(0x05);
    const size_t cmpTargetDispPos = p; p += 4;
    // jne run_orig
    put(0x75);
    const size_t jneRelPos = p++;
    // lock add qword ptr [rip+blocked], 1
    put(0xF0); put(0x48); put(0x83); put(0x05);
    const size_t incDispPos = p; p += 4;
    put(0x01);
    // pop rax; popfq
    put(0x58);
    put(0x9D);
    // jmp back
    put(0xE9);
    const size_t jmpBackOpPos = p - 1;
    p += 4;
    // run_orig: pop rax; popfq; original instruction; jmp back
    const size_t runOrigPos = p;
    put(0x58);
    put(0x9D);
    std::memcpy(page + p, origBytes, instrLen); p += instrLen;
    put(0xE9);
    const size_t jmpBack2OpPos = p - 1;
    p += 4;

    if (p >= kBoatTrampDataOff) return false;

    auto patchDisp32 = [&](size_t pos, size_t nextRipPos, int64_t targetOff) {
        const int32_t d = static_cast<int32_t>(targetOff - static_cast<int64_t>(nextRipPos));
        std::memcpy(page + pos, &d, 4);
    };
    // Both cmp/test-with-immediate and lock add-with-immediate have a trailing
    // imm8 byte after the disp32, so RIP-relative base is dispPos + 5.
    patchDisp32(cmpActiveDispPos, cmpActiveDispPos + 5, static_cast<int64_t>(kBoatTrampDataOff + 16));
    patchDisp32(cmpTargetDispPos, cmpTargetDispPos + 4, static_cast<int64_t>(kBoatTrampDataOff));
    patchDisp32(incDispPos, incDispPos + 5, static_cast<int64_t>(kBoatTrampDataOff + 8));

    const int64_t jeDelta = static_cast<int64_t>(runOrigPos) - static_cast<int64_t>(jeRelPos + 1);
    const int64_t jneDelta = static_cast<int64_t>(runOrigPos) - static_cast<int64_t>(jneRelPos + 1);
    if (jeDelta < INT8_MIN || jeDelta > INT8_MAX || jneDelta < INT8_MIN || jneDelta > INT8_MAX) return false;
    page[jeRelPos] = static_cast<uint8_t>(static_cast<int8_t>(jeDelta));
    page[jneRelPos] = static_cast<uint8_t>(static_cast<int8_t>(jneDelta));

    const uintptr_t trampBase = reinterpret_cast<uintptr_t>(page);
    const uintptr_t back = instrAddr + instrLen;
    auto patchRel32 = [&](size_t opPos, uintptr_t targetAddr) -> bool {
        const int64_t d = static_cast<int64_t>(targetAddr) -
                          static_cast<int64_t>(trampBase + opPos + 5);
        if (d < INT32_MIN || d > INT32_MAX) return false;
        const int32_t v = static_cast<int32_t>(d);
        std::memcpy(page + opPos + 1, &v, 4);
        return true;
    };
    if (!patchRel32(jmpBackOpPos, back)) return false;
    if (!patchRel32(jmpBack2OpPos, back)) return false;

    FlushInstructionCache(GetCurrentProcess(), page, p);
    return true;
}

class BoatThreadFreeze {
public:
    void SuspendOthers() {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        if (snap == INVALID_HANDLE_VALUE) return;
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        const DWORD pid = GetCurrentProcessId();
        const DWORD self = GetCurrentThreadId();
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID != pid || te.th32ThreadID == self) continue;
                HANDLE h = OpenThread(THREAD_SUSPEND_RESUME, FALSE, te.th32ThreadID);
                if (!h) continue;
                if (SuspendThread(h) != static_cast<DWORD>(-1)) {
                    mThreads.push_back(h);
                } else {
                    CloseHandle(h);
                }
            } while (Thread32Next(snap, &te));
        }
        CloseHandle(snap);
    }
    void ResumeAll() {
        for (HANDLE h : mThreads) {
            ResumeThread(h);
            CloseHandle(h);
        }
        mThreads.clear();
    }
    ~BoatThreadFreeze() { ResumeAll(); }
private:
    std::vector<HANDLE> mThreads;
};

bool BoatHookInitLocked() {
    if (g_boatHookReady) return true;
    if (g_boatHookInitTried) return false;
    g_boatHookInitTried = true;

    // Site 1: throttleP writer
    //   mov rdx,rdi; mov rcx,rbx; movss [rbx+0x9BC],xmm6; movaps xmm8,r9; call ...
    //   Original instruction at pattern offset +6, 8 bytes.
    static const uint8_t kPatThrP[] = {
        0x48, 0x8B, 0xD7, 0x48, 0x8B, 0xCB,
        0xF3, 0x0F, 0x11, 0xB3, 0xBC, 0x09, 0x00, 0x00,
        0x45, 0x0F, 0x28, 0xC1,
        0xE8, 0x00, 0x00, 0x00, 0x00,
        0x84, 0xC0, 0x74, 0x09
    };
    const std::string maskThrP = std::string(19, 'x') + std::string(4, '?') + std::string(4, 'x');

    // Site 2: throttle writer
    //   movaps xmm7,xmm0; xor edi,edi; movss [rbx+0x50],xmm7;
    //   test byte ptr [rsi+0x94A],0x10; jne ...; mov [rbx+0x40],edi; ...
    //   Original instruction at pattern offset +5, 5 bytes.
    static const uint8_t kPatThr[] = {
        0x0F, 0x28, 0xF8, 0x33, 0xFF,
        0xF3, 0x0F, 0x11, 0x7B, 0x50,
        0xF6, 0x86, 0x4A, 0x09, 0x00, 0x00, 0x10, 0x75, 0x12, 0x89, 0x7B, 0x40
    };
    const std::string maskThr = std::string(sizeof(kPatThr), 'x');

    const auto hitsThrP = BoatFindPatternInExecutableSections(kPatThrP, maskThrP.c_str(), sizeof(kPatThrP));
    const auto hitsThr = BoatFindPatternInExecutableSections(kPatThr, maskThr.c_str(), sizeof(kPatThr));
    if (hitsThrP.size() != 1 || hitsThr.size() != 1) {
        logger.Write(ERROR,
            "[Boat] write-block pattern not unique or missing (thrP hits=%zu, thr hits=%zu); "
            "hooks disabled, keeping velocity-assist fallback",
            hitsThrP.size(), hitsThr.size());
        return false;
    }

    const uintptr_t matchThrP = hitsThrP[0];
    const uintptr_t matchThr = hitsThr[0];
    const uintptr_t siteThrP = matchThrP + 6;
    const uintptr_t siteThr = matchThr + 5;
    memcpy(g_boatHookOrigThrP, reinterpret_cast<const void*>(siteThrP), sizeof(g_boatHookOrigThrP));
    memcpy(g_boatHookOrigThr, reinterpret_cast<const void*>(siteThr), sizeof(g_boatHookOrigThr));

    int32_t fieldThrP = 0;
    memcpy(&fieldThrP, reinterpret_cast<const void*>(siteThrP + 4), 4);
    const int8_t fieldThr = static_cast<int8_t>(*reinterpret_cast<const uint8_t*>(siteThr + 4));

    g_boatHookTrampThrP.page = BoatAllocTrampolineNear(siteThrP);
    g_boatHookTrampThr.page = BoatAllocTrampolineNear(siteThr);
    const bool okP = g_boatHookTrampThrP.page &&
        BoatBuildTrampoline(g_boatHookTrampThrP, siteThrP, sizeof(g_boatHookOrigThrP),
                            g_boatHookOrigThrP, fieldThrP);
    const bool okT = g_boatHookTrampThr.page &&
        BoatBuildTrampoline(g_boatHookTrampThr, siteThr, sizeof(g_boatHookOrigThr),
                            g_boatHookOrigThr, fieldThr);
    if (!okP || !okT) {
        logger.Write(ERROR, "[Boat] write-block trampoline setup failed (thrP=%d thr=%d); hooks disabled, keeping fallback",
                     okP ? 1 : 0, okT ? 1 : 0);
        if (g_boatHookTrampThrP.page) { VirtualFree(g_boatHookTrampThrP.page, 0, MEM_RELEASE); g_boatHookTrampThrP = {}; }
        if (g_boatHookTrampThr.page) { VirtualFree(g_boatHookTrampThr.page, 0, MEM_RELEASE); g_boatHookTrampThr = {}; }
        return false;
    }

    g_boatHookSiteThrP = siteThrP;
    g_boatHookSiteThr = siteThr;
    g_boatHookReady = true;
    const uintptr_t modBase = reinterpret_cast<uintptr_t>(GetModuleHandle(nullptr));
    logger.Write(INFO,
        "[Boat] write-block hooks ready: thrP=+0x%llX (movss [rbx+0x%X]) thr=+0x%llX (movss [rbx+0x%X]); "
        "both patterns unique, scoped to player's vehicle",
        static_cast<unsigned long long>(siteThrP - modBase), static_cast<unsigned>(fieldThrP),
        static_cast<unsigned long long>(siteThr - modBase), static_cast<unsigned>(static_cast<uint8_t>(fieldThr)));
    return true;
}

bool BoatHookApplyPatchLocked(bool wantPatch) {
    if (!g_boatHookReady) return false;
    if (g_boatHookPatchApplied == wantPatch) return true;

    if (wantPatch) {
        uint8_t patchThrP[8] = { 0xE9, 0, 0, 0, 0, 0x90, 0x90, 0x90 };
        uint8_t patchThr[5] = { 0xE9, 0, 0, 0, 0 };
        const int64_t dP = static_cast<int64_t>(reinterpret_cast<uintptr_t>(g_boatHookTrampThrP.page)) -
                           static_cast<int64_t>(g_boatHookSiteThrP + 5);
        const int64_t dT = static_cast<int64_t>(reinterpret_cast<uintptr_t>(g_boatHookTrampThr.page)) -
                           static_cast<int64_t>(g_boatHookSiteThr + 5);
        if (dP < INT32_MIN || dP > INT32_MAX || dT < INT32_MIN || dT > INT32_MAX) {
            logger.Write(ERROR, "[Boat] write-block jump out of range; hooks disabled, keeping fallback");
            return false;
        }
        const int32_t dP32 = static_cast<int32_t>(dP);
        const int32_t dT32 = static_cast<int32_t>(dT);
        memcpy(patchThrP + 1, &dP32, 4);
        memcpy(patchThr + 1, &dT32, 4);

        BoatThreadFreeze freeze;
        freeze.SuspendOthers();
        bool ok = MemoryPatcher::WriteProtectedMemory(g_boatHookSiteThrP, patchThrP, sizeof(patchThrP));
        if (ok) ok = MemoryPatcher::WriteProtectedMemory(g_boatHookSiteThr, patchThr, sizeof(patchThr));
        if (!ok) {
            MemoryPatcher::WriteProtectedMemory(g_boatHookSiteThrP, g_boatHookOrigThrP, sizeof(g_boatHookOrigThrP));
            MemoryPatcher::WriteProtectedMemory(g_boatHookSiteThr, g_boatHookOrigThr, sizeof(g_boatHookOrigThr));
        }
        freeze.ResumeAll();
        g_boatHookPatchApplied = ok;
        if (!ok && !g_boatHookFailureLogged) {
            g_boatHookFailureLogged = true;
            logger.Write(ERROR, "[Boat] write-block hook install FAILED; keeping velocity-assist fallback");
        }
        return ok;
    }

    BoatThreadFreeze freeze;
    freeze.SuspendOthers();
    const bool okP = MemoryPatcher::WriteProtectedMemory(g_boatHookSiteThrP, g_boatHookOrigThrP, sizeof(g_boatHookOrigThrP));
    const bool okT = MemoryPatcher::WriteProtectedMemory(g_boatHookSiteThr, g_boatHookOrigThr, sizeof(g_boatHookOrigThr));
    freeze.ResumeAll();
    if (!okP || !okT) {
        logger.Write(ERROR, "[Boat] write-block restore FAILED (thrP=%d thr=%d)", okP ? 1 : 0, okT ? 1 : 0);
        return false;
    }
    g_boatHookPatchApplied = false;
    return true;
}

void SetBoatThrottleWriteBlock(bool want, float* thrPPtr, float* thrPtr) {
    std::lock_guard<std::mutex> lk(g_boatHookMtx);
    if (!want) {
        if (g_boatHookTrampThrP.active) *g_boatHookTrampThrP.active = 0;
        if (g_boatHookTrampThr.active) *g_boatHookTrampThr.active = 0;
        if (g_boatHookPatchApplied) BoatHookApplyPatchLocked(false);
        return;
    }
    if (!thrPPtr || !thrPtr) {
        if (g_boatHookTrampThrP.active) *g_boatHookTrampThrP.active = 0;
        if (g_boatHookTrampThr.active) *g_boatHookTrampThr.active = 0;
        if (g_boatHookPatchApplied) BoatHookApplyPatchLocked(false);
        return;
    }
    if (!BoatHookInitLocked()) return;
    *g_boatHookTrampThrP.target = reinterpret_cast<uint64_t>(thrPPtr);
    *g_boatHookTrampThr.target = reinterpret_cast<uint64_t>(thrPtr);
    *g_boatHookTrampThrP.active = 1;
    *g_boatHookTrampThr.active = 1;
    if (!BoatHookApplyPatchLocked(true)) {
        *g_boatHookTrampThrP.active = 0;
        *g_boatHookTrampThr.active = 0;
    }
}

void BoatHookShutdown() {
    std::lock_guard<std::mutex> lk(g_boatHookMtx);
    if (g_boatHookTrampThrP.active) *g_boatHookTrampThrP.active = 0;
    if (g_boatHookTrampThr.active) *g_boatHookTrampThr.active = 0;
    if (g_boatHookPatchApplied) BoatHookApplyPatchLocked(false);
}

bool BoatHookCurrentlyApplied() {
    return g_boatHookPatchApplied;
}

uint64_t BoatHookBlockedThrP() {
    return g_boatHookTrampThrP.blocked ? *reinterpret_cast<volatile uint64_t*>(g_boatHookTrampThrP.blocked) : 0;
}

uint64_t BoatHookBlockedThr() {
    return g_boatHookTrampThr.blocked ? *reinterpret_cast<volatile uint64_t*>(g_boatHookTrampThr.blocked) : 0;
}

}  // namespace

void NotifyFeature(const char* title, const char* value, uint32_t accentRgb) {
    gp::PeripheralsConfig cfgCopy;
    {
        std::lock_guard<std::mutex> lk(g_cfgMtx);
        cfgCopy = g_cfg;
    }
    if (!cfgCopy.showFeatureNotifications) return;
    ULONGLONG now = GetTickCount64();
    CopyCstr(g_toastTitle, sizeof(g_toastTitle), title);
    CopyCstr(g_toastValue, sizeof(g_toastValue), value);
    g_toastAccent = accentRgb;
    g_toastUntilMs = now + static_cast<ULONGLONG>(cfgCopy.featureNotifySeconds * 1000.f);
    PostNativeFeedToast(g_toastTitle, g_toastValue, g_toastAccent);
    if (cfgCopy.useNativeSubtitleFallback || cfgCopy.vrMode) {
        std::string sub = std::string(AccentToGtaColorTag(g_toastAccent)) + g_toastTitle + "~w~: " + g_toastValue;
        UI::ShowSubtitle(sub, static_cast<int>(cfgCopy.featureNotifySeconds * 1000.f));
        HUD::BEGIN_TEXT_COMMAND_DISPLAY_HELP("STRING");
        HUD::ADD_TEXT_COMPONENT_SUBSTRING_PLAYER_NAME(sub.c_str());
        HUD::END_TEXT_COMMAND_DISPLAY_HELP(0, FALSE, FALSE, -1);
    }
}

bool Init() {
    g_iniPath = FindIniPath();
    CheckReloadIni(true);
    EnsureHudIpcOpen();

    // If GTAV_Peripherals.ini was missing (e.g. manual install), still activate with safe
    // universal steering-wheel defaults on D1 so a plugged-in G920 / wheel works out of the box.
    if (!g_active.load()) {
        std::lock_guard<std::mutex> lk(g_cfgMtx);
        g_cfg = gp::PeripheralsConfig{};
        g_cfg.devices[1].name = "G920";
        auto bindAx = [](gp::VehicleProfileCfg& vp, int slot, int dev, gp::Axis ax, int mn, int mx) {
            gp::AxisBinding b{};
            b.slotKey = gp::AxisSlotKey(slot);
            b.devSlot = dev;
            b.axis = ax;
            b.minRaw = mn;
            b.maxRaw = mx;
            b.stateMode = gp::AxisStateMode::Always;
            vp.axes[slot].push_back(b);
        };
        auto bindBtn = [](gp::VehicleProfileCfg& vp, int actId, const char* expr) {
            vp.buttons[actId] = gp::ParseChordList(expr);
        };
        for (int k : { static_cast<int>(gp::VehicleKind::Car),
                       static_cast<int>(gp::VehicleKind::Motorcycle),
                       static_cast<int>(gp::VehicleKind::Bicycle),
                       static_cast<int>(gp::VehicleKind::FlyingHybrid),
                       static_cast<int>(gp::VehicleKind::Boat),
                       static_cast<int>(gp::VehicleKind::Submarine) }) {
            auto& vp = g_cfg.vehicles[k];
            vp.ffb = gp::DefaultVehicleFfb(static_cast<gp::VehicleKind>(k));
            vp.steerLockDeg = gp::DefaultSteerLockDeg(static_cast<gp::VehicleKind>(k));
            vp.driveMode = gp::DefaultDriveMode(static_cast<gp::VehicleKind>(k));
            bindAx(vp, gp::AS_Steer, 1, gp::Axis::X, 0, 65535);
            bindAx(vp, gp::AS_Throttle, 1, gp::Axis::Y, 65535, 0);
            bindAx(vp, gp::AS_Brake, 1, gp::Axis::RZ, 65535, 49672);
            bindAx(vp, gp::AS_Handbrake, 1, gp::Axis::Slider0, 65535, 0);
            bindBtn(vp, gp::A_Horn, "D1:1");
            bindBtn(vp, gp::A_Fire, "D1:2");
            bindBtn(vp, gp::A_RocketBoost, "D1:3");
            bindBtn(vp, gp::A_ExitVehicle, "D1:4");
            bindBtn(vp, gp::A_ShiftUp, "D1:5");
            bindBtn(vp, gp::A_ShiftDown, "D1:6");
            bindBtn(vp, gp::A_PauseMenu, "D1:7");
            bindBtn(vp, gp::A_VRRecenter, "D1:8");
            bindBtn(vp, gp::A_IndRight, "D1:9");
            bindBtn(vp, gp::A_IndLeft, "D1:10");
            bindBtn(vp, gp::A_CycleCamera, "D1:11");
            if (k == static_cast<int>(gp::VehicleKind::Motorcycle) ||
                k == static_cast<int>(gp::VehicleKind::Bicycle)) {
                bindBtn(vp, gp::A_FrontBrake, "D1:6");
                bindBtn(vp, gp::A_RearBrake, "D1:5");
            }
        }
        g_active.store(true);
        logger.Write(WARN, "[Freeform] GTAV_Peripherals.ini not found; activated built-in wheel defaults on D1");
    }

    if (!g_runThread.exchange(true)) {
        g_pollThread = std::thread(PollThreadProc);
        if (!g_iniPath.empty())
            logger.Write(INFO, "[Freeform] Unified GTAV_Peripherals.asi active (%s)", g_iniPath.c_str());
    }
    return g_active.load();
}

void Shutdown() {
    SetVirtualKeyHeld(g_fireKeyDown, VK_SPACE, false);
    SetVirtualKeyHeld(g_tabKeyDown, VK_TAB, false);
    SetVirtualKeyHeld(g_counterKeyDown, 'E', false);
    SetVirtualKeyHeld(g_acceptKeyDown, VK_RETURN, false);
    BoatHookShutdown();
    g_runThread.store(false);
    if (g_pollThread.joinable()) g_pollThread.join();
    if (g_hudScaleform != 0) {
        GRAPHICS::SET_SCALEFORM_MOVIE_AS_NO_LONGER_NEEDED(&g_hudScaleform);
        g_hudScaleform = 0;
    }
    g_sfVisible = false;
    g_sfAnimOutSent = false;
    if (g_hudView) { UnmapViewOfFile(g_hudView); g_hudView = nullptr; }
    if (g_hudMap) { CloseHandle(g_hudMap); g_hudMap = nullptr; }
    g_active.store(false);
}

bool IsActive() { return g_active.load(); }

bool HasConnectedWheel() {
    if (!IsActive()) return false;
    std::lock_guard<std::mutex> lk(g_snapMtx);
    for (int i = 0; i < gp::kMaxDevices; ++i) {
        if (g_snaps[i].valid) return true;
    }
    return false;
}

bool ShouldSkipLegacyWheelInput() {
    if (!IsActive()) return false;
    return !g_hasControlVeh ||
           !g_curCategoryEnabled ||
           g_curKind == gp::VehicleKind::Plane ||
           g_curKind == gp::VehicleKind::Helicopter ||
           g_curKind == gp::VehicleKind::Bicycle ||
           (g_curKind == gp::VehicleKind::FlyingHybrid && g_curStateMode == gp::AxisStateMode::Air) ||
           (g_curKind == gp::VehicleKind::Submarine && g_curStateMode == gp::AxisStateMode::Underwater);
}

bool IsActiveCategoryDisabled() {
    return IsActive() && g_hasControlVeh && !g_curCategoryEnabled;
}

bool IsBlockingOtherControllers() {
    return IsActive() && g_hasControlVeh && g_curCategoryEnabled && g_curBlockOtherControllers;
}

bool GetActiveSteerLock(float& outHwMaxDeg, float& outVehLockDeg) {
    if (!IsActive() || !g_hasControlVeh) return false;
    outHwMaxDeg = g_curHwMaxDeg;
    outVehLockDeg = (std::max)(30.f, g_curVehLockDeg);
    return true;
}

int GetActiveDriveMode() {
    if (!IsActive() || !g_hasControlVeh) return -1;
    if (g_curKind == gp::VehicleKind::Car || g_curKind == gp::VehicleKind::Motorcycle ||
        ((g_curKind == gp::VehicleKind::FlyingHybrid || g_curKind == gp::VehicleKind::Submarine) &&
         g_curStateMode == gp::AxisStateMode::Ground)) {
        return static_cast<int>(g_curDriveMode);
    }
    return -1;
}

bool ConsumeForceDriveOnLand() {
    bool v = g_forceDriveOnLand;
    g_forceDriveOnLand = false;
    return v;
}

bool GetActiveFfbProfile(FreeformFfbProfile& out) {
    if (!IsActive() || !g_hasControlVeh) return false;
    out = g_curFfbProfile;
    return true;
}

bool GetPreferredFfbTarget(std::string& outGuid, std::string& outName, std::string& outAxis, bool& outInvert) {
    if (!IsActive()) return false;
    std::lock_guard<std::mutex> lk(g_cfgMtx);
    outGuid = g_cfg.ffbDeviceGuid;
    outName = g_cfg.ffbDeviceName;
    outAxis = g_cfg.ffbAxis.empty() ? "lX" : g_cfg.ffbAxis;
    outInvert = g_cfg.ffbInvert;
    // If no explicit FFB device override is set, prefer the device slot bound to Car Steering (e.g. D1)
    if (outGuid.empty() && outName.empty()) {
        const auto& carSteer = g_cfg.vehicles[static_cast<int>(gp::VehicleKind::Car)].axes[gp::AS_Steer];
        if (!carSteer.empty() && carSteer[0].devSlot >= 0 && carSteer[0].devSlot < gp::kMaxDevices) {
            outGuid = g_cfg.devices[carSteer[0].devSlot].guid;
            outName = g_cfg.devices[carSteer[0].devSlot].name;
        }
    }
    return true;
}

bool IsFfbInverted() {
    return IsActive() && g_ffbInverted;
}

void SyncToCarControls() {
    if (!IsActive()) return;
    CheckReloadIni(false);

    gp::PeripheralsConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfgMtx);
        cfg = g_cfg;
    }
    gp::DeviceSnapshot snaps[gp::kMaxDevices]{};
    {
        std::lock_guard<std::mutex> lk(g_snapMtx);
        for (int i = 0; i < gp::kMaxDevices; ++i) snaps[i] = g_snaps[i];
    }

    Ped ped = PLAYER::PLAYER_PED_ID();
    Vehicle veh = (ENTITY::DOES_ENTITY_EXIST(ped) && !ENTITY::IS_ENTITY_DEAD(ped, FALSE) && PED::IS_PED_IN_ANY_VEHICLE(ped, FALSE))
        ? PED::GET_VEHICLE_PED_IS_IN(ped, FALSE) : 0;
    g_hasControlVeh = (veh != 0 && ENTITY::DOES_ENTITY_EXIST(veh));

    if (g_hasControlVeh) {
        g_curKind = DetectVehicleKind(cfg, ped, veh);
        g_curStateMode = DetectStateMode(g_curKind, veh);
        if (g_curKind == gp::VehicleKind::FlyingHybrid &&
            g_prevKind == gp::VehicleKind::FlyingHybrid &&
            g_prevStateMode == gp::AxisStateMode::Air &&
            g_curStateMode == gp::AxisStateMode::Ground) {
            g_forceDriveOnLand = true;
        }
        g_prevKind = g_curKind;
        g_prevStateMode = g_curStateMode;
    } else {
        g_curKind = gp::VehicleKind::Car;
        g_curStateMode = gp::AxisStateMode::Ground;
        g_prevKind = gp::VehicleKind::Car;
        g_prevStateMode = gp::AxisStateMode::Ground;
        g_forceDriveOnLand = false;
    }

    float nozzle = (g_curKind == gp::VehicleKind::Plane && g_hasControlVeh)
        ? VEHICLE::GET_VEHICLE_FLIGHT_NOZZLE_POSITION(veh) : 0.f;
    const auto& vp = cfg.vehicles[static_cast<int>(g_curKind)];
    g_curCategoryEnabled = vp.enabled;
    g_curBlockOtherControllers = vp.blockOtherControllers;
    g_curDriveMode = vp.driveMode;
    g_ffbInverted = cfg.ffbInvert;

    // Hover cars & Sub-cars automatically inherit Cars & Trucks FFB settings while driving in Ground / Car mode
    const bool inheritCarFfb =
        (g_curKind == gp::VehicleKind::FlyingHybrid || g_curKind == gp::VehicleKind::Submarine) &&
        g_curStateMode == gp::AxisStateMode::Ground;
    const auto& srcFfb = inheritCarFfb
        ? cfg.vehicles[static_cast<int>(gp::VehicleKind::Car)].ffb
        : vp.ffb;
    g_curFfbProfile.enabled   = srcFfb.enabled;
    g_curFfbProfile.intensity = srcFfb.intensity;
    g_curFfbProfile.grip      = srcFfb.grip;
    g_curFfbProfile.skid      = srcFfb.skid;
    g_curFfbProfile.idle      = srcFfb.idle;
    g_curFfbProfile.rev       = srcFfb.rev;
    g_curFfbProfile.shiftKick = srcFfb.shiftKick;
    g_curFfbProfile.detail    = srcFfb.detail;
    g_curFfbProfile.crash     = srcFfb.crash;
    g_curFfbProfile.damper    = srcFfb.damper;
    bool vtolHover = (g_curKind == gp::VehicleKind::Plane) && std::isfinite(nozzle) &&
                     nozzle >= vp.vtolNozzleThreshold && nozzle <= 1.05f;

    g_curHwMaxDeg = cfg.hardwareWheelLockDeg;
    g_curVehLockDeg = vp.steerLockDeg;

    ULONGLONG now = GetTickCount64();
    bool rawAct[gp::A_Count] = {};
    gp::EvaluateActionChords(snaps, gp::kMaxDevices, vp.buttons, rawAct, gp::A_Count, cfg.povDiagonalsTriggerCardinals);
    for (int a = 0; a < gp::A_Count; ++a) {
        bool down = rawAct[a];
        g_actJust[a] = down && !g_prevAct[a];
        g_actRel[a] = !down && g_prevAct[a];
        if (g_actJust[a]) g_actHoldStart[a] = now;
        g_actDown[a] = down;
        g_prevAct[a] = down;
    }

    float extraBrk = (g_actDown[gp::A_FrontBrake] || g_actDown[gp::A_RearBrake]) ? 1.f : 0.f;
    gp::EvaluateVehicle(cfg, g_curKind, g_curStateMode, vtolHover, snaps, gp::kMaxDevices, g_curEval,
                        (g_curKind == gp::VehicleKind::Bicycle) ? &g_bikePump : nullptr, now, extraBrk);

    // Feed Ground road/water vehicles into g_controls so built-in Manual Transmission & FFB work cleanly
    bool feedMt = g_hasControlVeh && g_curCategoryEnabled && !ShouldSkipLegacyWheelInput();
    if (feedMt && cfg.enabled) {
        if (g_curEval.hasSteer || g_curEval.hasThrottle || g_curEval.hasBrake) {
            g_controls.PrevInput = CarControls::Wheel;
        }
        if (g_curEval.hasSteer) {
            g_controls.SteerValRaw = g_curEval.steerRaw * 0.5f + 0.5f;
            g_controls.SteerVal = std::clamp(g_curEval.steerRaw * 0.5f + 0.5f, 0.0f, 1.0f);
        }
        if (g_curEval.hasThrottle) {
            g_controls.ThrottleVal = g_curEval.throttle;
        }
        if (g_curEval.hasBrake) {
            g_controls.BrakeVal = g_curEval.brake;
        }
        if (g_curEval.hasClutch) g_controls.ClutchVal = g_curEval.clutch;
        if (g_curEval.hasHandbrake) {
            g_controls.UseAnalogHandbrake = true;
            g_controls.HandbrakeVal = g_curEval.handbrake;
        } else if (g_actDown[gp::A_Handbrake]) {
            g_controls.HandbrakeVal = 1.0f;
        } else {
            g_controls.HandbrakeVal = 0.0f;
        }
        if (g_actDown[gp::A_FrontBrake]) {
            g_controls.BrakeVal = (std::max)(g_controls.BrakeVal, 1.0f);
            g_controls.PrevInput = CarControls::Wheel;
        }
        if (g_actDown[gp::A_RearBrake]) {
            if (g_curKind == gp::VehicleKind::Motorcycle) {
                g_controls.BrakeVal = (std::max)(g_controls.BrakeVal, 0.85f);
                g_controls.HandbrakeVal = (std::max)(g_controls.HandbrakeVal, 1.0f);
            } else {
                g_controls.BrakeVal = (std::max)(g_controls.BrakeVal, 1.0f);
            }
            g_controls.PrevInput = CarControls::Wheel;
        }
    }
}

bool QueryWheelControl(int wheelControlType, bool& outDown, bool& outJustPressed, bool& outReleased) {
    if (!IsActive() || (g_hasControlVeh && !g_curCategoryEnabled)) return false;
    int a = WheelControlToAction(wheelControlType);
    if (a < 0) return false;
    outDown = g_actDown[a];
    outJustPressed = g_actJust[a];
    outReleased = g_actRel[a];
    return true;
}

bool QueryWheelControlHeld(int wheelControlType, int delayMs, bool& outHeld) {
    if (!IsActive() || (g_hasControlVeh && !g_curCategoryEnabled)) return false;
    int a = WheelControlToAction(wheelControlType);
    if (a < 0) return false;
    outHeld = g_actDown[a] && ((GetTickCount64() - g_actHoldStart[a]) >= static_cast<ULONGLONG>(delayMs));
    return true;
}

void Tick() {
    if (!IsActive()) return;

    gp::PeripheralsConfig cfg;
    {
        std::lock_guard<std::mutex> lk(g_cfgMtx);
        cfg = g_cfg;
    }
    gp::DeviceSnapshot snaps[gp::kMaxDevices]{};
    {
        std::lock_guard<std::mutex> lk(g_snapMtx);
        for (int i = 0; i < gp::kMaxDevices; ++i) snaps[i] = g_snaps[i];
    }

    const ULONGLONG now = GetTickCount64();
    const bool paused = (HUD::IS_PAUSE_MENU_ACTIVE() != FALSE);
    const Ped ped = PLAYER::PLAYER_PED_ID();
    const Vehicle veh = g_hasControlVeh ? g_playerVehicle : 0;
    const bool driverOk = g_hasControlVeh &&
                          (!cfg.requireDriverSeat || VEHICLE::GET_PED_IN_VEHICLE_SEAT(veh, -1, FALSE) == ped);
    const bool controlOn = g_hasControlVeh && g_curCategoryEnabled && driverOk && !paused && PLAYER::IS_PLAYER_CONTROL_ON(g_player);

    // 1. VR R3+L3 Recenter (VR mode only)
    if (cfg.enabled && cfg.vrMode && g_actJust[gp::A_VRRecenter]) {
        TriggerVrRecenterPulse(cfg, now);
    }
    if (cfg.vrMode && now < g_recenterHoldUntilMs) {
        PAD::ENABLE_CONTROL_ACTION(0, eControl::ControlFrontendLs, TRUE);
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, eControl::ControlFrontendLs, 1.0f);
        PAD::ENABLE_CONTROL_ACTION(0, eControl::ControlFrontendRs, TRUE);
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, eControl::ControlFrontendRs, 1.0f);
    }

    // 2. Pause Menu Toggle + Freeform Pause Menu Navigation
    if (cfg.enabled && g_actJust[gp::A_PauseMenu] && (now - g_lastPauseToggleMs >= 450)) {
        g_lastPauseToggleMs = now;
        if (!paused) HUD::ACTIVATE_FRONTEND_MENU(MISC::GET_HASH_KEY("FE_MENU_VERSION_SP_PAUSE"), TRUE, -1);
        else HUD::SET_FRONTEND_ACTIVE(FALSE);
    }
    if (cfg.enabled) {
        UpdatePauseMenu(cfg, snaps, paused, now);
    }

    // 3. Exit / Enter Vehicle Hold Timer + Stay-Visible Center-Vision HUD
    bool enterExitJust = false;
    bool exitDown = cfg.enabled && g_actDown[gp::A_ExitVehicle];
    if (cfg.enabled && !paused) {
        if (!g_hasControlVeh) {
            if (g_actJust[gp::A_ExitVehicle]) enterExitJust = true;
            g_exitHolding = false;
            g_exitFired = false;
        } else if (controlOn) {
            if (exitDown) {
                if (!g_exitHolding && !g_exitFired) {
                    g_exitHolding = true;
                    g_exitPressStartMs = now;
                    g_exitEarlyStayUntilMs = 0;
                }
                ULONGLONG holdMs = static_cast<ULONGLONG>(cfg.exitHoldSeconds * 1000.f);
                ULONGLONG elapsed = now - g_exitPressStartMs;
                if (!g_exitFired && (holdMs == 0 || elapsed >= holdMs)) {
                    g_exitHolding = false;
                    g_exitFired = true;
                    g_exitTriggerMs = now;
                    g_exitTaskSent = false;
                    g_exitPulseUntilMs = now + static_cast<ULONGLONG>(cfg.exitPulseSeconds * 1000.f);
                    g_exitCompleteStayUntilMs = now + static_cast<ULONGLONG>(cfg.exitHudStaySeconds * 1000.f);
                }
            } else {
                if (g_exitHolding && !g_exitFired && cfg.exitHoldSeconds > 0.01f) {
                    g_exitEarlyStayUntilMs = now + static_cast<ULONGLONG>(cfg.exitHudStaySeconds * 1000.f);
                }
                g_exitHolding = false;
                g_exitFired = false;
            }
        }
    }

    if (enterExitJust || now < g_exitPulseUntilMs) {
        InjectControl(eControl::ControlVehicleExit, 1.0f);
    }
    if (g_exitTriggerMs != 0 && !g_exitTaskSent && (now - g_exitTriggerMs >= 120)) {
        if (veh != 0 && ENTITY::DOES_ENTITY_EXIST(veh) && !TASK::GET_IS_TASK_ACTIVE(ped, 167)) {
            int flags = (ENTITY::GET_ENTITY_HEIGHT_ABOVE_GROUND(veh) > 3.0f) ? 4096 : 0;
            TASK::TASK_LEAVE_VEHICLE(ped, veh, flags);
        }
        g_exitTaskSent = true;
    }

    uint8_t exitState = 0;
    float exitProg = 0.f;
    char exitTitle[64] = {};
    char exitSub[64] = {};
    if (now < g_exitCompleteStayUntilMs) {
        exitState = 3;
        exitProg = 1.0f;
        std::snprintf(exitTitle, sizeof(exitTitle), "EXITING VEHICLE...");
        std::snprintf(exitSub, sizeof(exitSub), "Hold confirmed");
    } else if (g_exitHolding && cfg.exitHoldSeconds > 0.01f) {
        exitState = 1;
        exitProg = gp::Clamp(static_cast<float>(now - g_exitPressStartMs) / (cfg.exitHoldSeconds * 1000.f), 0.f, 1.f);
        std::snprintf(exitTitle, sizeof(exitTitle), "HOLD TO EXIT VEHICLE (%.1fs)", cfg.exitHoldSeconds);
        std::snprintf(exitSub, sizeof(exitSub), "%d%%", static_cast<int>(exitProg * 100.f));
    } else if (now < g_exitEarlyStayUntilMs) {
        exitState = 2;
        exitProg = 0.14f;
        std::snprintf(exitTitle, sizeof(exitTitle), "HOLD TO EXIT (%.1fs)", cfg.exitHoldSeconds);
        std::snprintf(exitSub, sizeof(exitSub), "Release cancelled — keep holding to exit");
    }

    // Track MT assist/shift-mode changes to display nice unified toasts automatically
    if (controlOn && g_curKind != gp::VehicleKind::Plane && g_curKind != gp::VehicleKind::Helicopter) {
        bool curAbs = g_settings().DriveAssists.ABS.Enable;
        bool curEsc = g_settings().DriveAssists.ESP.Enable;
        bool curTcs = g_settings().DriveAssists.TCS.Enable;
        int curSm = static_cast<int>(g_settings().MTOptions.ShiftMode);
        if (g_prevShiftMode >= 0 && curSm != g_prevShiftMode) {
            const char* smName = (curSm == 0) ? "SEQUENTIAL" : (curSm == 1 ? "H-PATTERN" : "AUTOMATIC");
            NotifyFeature("SHIFT MODE", smName, 0x3B82F6u);
        }
        if (curAbs != g_prevAbs && g_actJust[gp::A_ToggleABS]) NotifyFeature("ABS", curAbs ? "ON" : "OFF", 0xF59E0Bu);
        if (curEsc != g_prevEsc && g_actJust[gp::A_ToggleESC]) NotifyFeature("ESC", curEsc ? "ON" : "OFF", 0xF59E0Bu);
        if (curTcs != g_prevTcs && g_actJust[gp::A_ToggleTCS]) NotifyFeature("TCS", curTcs ? "ON" : "OFF", 0xF59E0Bu);
        g_prevAbs = curAbs; g_prevEsc = curEsc; g_prevTcs = curTcs; g_prevShiftMode = curSm;
    }

    if (!cfg.enabled || !controlOn) {
        SetBoatThrottleWriteBlock(false, nullptr, nullptr);
        g_hoverHoldActive = false;
        g_hoverHoldVeh = 0;
        SetVirtualKeyHeld(g_fireKeyDown, VK_SPACE, false);
        SetVirtualKeyHeld(g_tabKeyDown, VK_TAB, false);
        SetVirtualKeyHeld(g_counterKeyDown, 'E', false);
        PublishAndRenderHud(cfg, now, exitState != 0, exitState, exitProg, exitTitle, exitSub);
        return;
    }

    if (g_curKind != gp::VehicleKind::Boat) {
        SetBoatThrottleWriteBlock(false, nullptr, nullptr);
    }

    // 4. Inject Freeform Non-MT / Auxiliary Axes (first isolate vehicle driving from VR controller grip/trigger!)
    const gp::VehicleEval& ev = g_curEval;
    if (!(g_curKind == gp::VehicleKind::FlyingHybrid && g_curStateMode == gp::AxisStateMode::Air)) {
        g_hoverHoldActive = false;
        g_hoverHoldVeh = 0;
    }

    // Isolate vehicle driving & vehicle features from VR/Xbox controllers when enabled for this category.
    // Explicitly keeps Exit Vehicle (75), Drive-by Aim/Shoot (VR hand guns), Pause Menu, and Phone allowed!
    if (g_curBlockOtherControllers) {
        static const int kBlockedNativeVehCtrls[] = {
            // Driving, flight, submarine, and bicycle movement
            eControl::ControlVehicleMoveLeftRight,
            eControl::ControlVehicleMoveUpDown,
            eControl::ControlVehicleMoveUpOnly,
            eControl::ControlVehicleMoveDownOnly,
            eControl::ControlVehicleMoveLeftOnly,
            eControl::ControlVehicleMoveRightOnly,
            eControl::ControlVehicleMoveLeft,
            eControl::ControlVehicleMoveRight,
            eControl::ControlVehicleMoveUp,
            eControl::ControlVehicleMoveDown,
            eControl::ControlVehicleSpecial,
            eControl::ControlVehicleStuntUpDown,
            eControl::ControlVehicleAccelerate,
            eControl::ControlVehicleBrake,
            eControl::ControlVehicleDuck,
            eControl::ControlVehicleHandbrake,
            eControl::ControlVehicleFlyThrottleUp,
            eControl::ControlVehicleFlyThrottleDown,
            eControl::ControlVehicleFlyYawLeft,
            eControl::ControlVehicleFlyYawRight,
            eControl::ControlVehicleFlyRollLeftRight,
            eControl::ControlVehicleFlyRollLeftOnly,
            eControl::ControlVehicleFlyRollRightOnly,
            eControl::ControlVehicleFlyPitchUpDown,
            eControl::ControlVehicleFlyPitchUpOnly,
            eControl::ControlVehicleFlyPitchDownOnly,
            eControl::ControlVehicleFlyDuck,
            eControl::ControlVehicleSubThrottleUp,
            eControl::ControlVehicleSubThrottleDown,
            eControl::ControlVehicleSubAscend,
            eControl::ControlVehicleSubDescend,
            eControl::ControlVehicleSubTurnLeftRight,
            eControl::ControlVehicleSubTurnLeftOnly,
            eControl::ControlVehicleSubTurnRightOnly,
            eControl::ControlVehicleSubTurnHardLeft,
            eControl::ControlVehicleSubTurnHardRight,
            eControl::ControlVehicleSubPitchUpDown,
            eControl::ControlVehicleSubPitchUpOnly,
            eControl::ControlVehicleSubPitchDownOnly,
            eControl::ControlVehiclePushbikePedal,
            eControl::ControlVehiclePushbikeSprint,
            eControl::ControlVehiclePushbikeFrontBrake,
            eControl::ControlVehiclePushbikeRearBrake,
            // Vehicle features, bike melee, radio, camera, and aircraft weapons (DirectInput re-enables via InjectControl)
            eControl::ControlVehicleHorn,
            eControl::ControlVehicleHeadlight,
            eControl::ControlVehicleLookBehind,
            eControl::ControlVehicleRoof,
            eControl::ControlVehicleFlyUnderCarriage,
            eControl::ControlVehicleFlyVerticalFlightMode,
            eControl::ControlVehicleFlyAttack,
            eControl::ControlVehicleFlyAttack2,
            eControl::ControlVehicleFlyAttackCamera,
            eControl::ControlVehicleFlySelectNextWeapon,
            eControl::ControlVehicleFlySelectPrevWeapon,
            eControl::ControlVehicleFlySelectTargetLeft,
            eControl::ControlVehicleFlySelectTargetRight,
            eControl::ControlVehicleSelectNextWeapon,
            eControl::ControlVehicleSelectPrevWeapon,
            eControl::ControlVehicleGrapplingHook,
            eControl::ControlVehicleDropProjectile,
            eControl::ControlVehicleJump,
            eControl::ControlVehicleNextRadio,
            eControl::ControlVehiclePrevRadio,
            eControl::ControlVehicleNextRadioTrack,
            eControl::ControlVehiclePrevRadioTrack,
            eControl::ControlVehicleRadioWheel,
            eControl::ControlVehicleCinCam,
            eControl::ControlVehicleShuffle,
            337,  // Hydraulics
            345,  // Bike Melee Hold (prevents VR grip from cancelling motorcycle gas pedal!)
            346,  // Bike Melee Left
            347,  // Bike Melee Right
            350,  // Car Jump
            351,  // Rocket Boost
            352,  // Rocket Boost / Parachute
            353,  // Parachute
            354,  // Transform
            355,  // Bomb Bay
            356,  // Countermeasures / Mines
            357,  // Transform
        };
        for (int cid : kBlockedNativeVehCtrls) {
            PAD::DISABLE_CONTROL_ACTION(0, cid, TRUE);
        }
    }

    if (g_curKind == gp::VehicleKind::FlyingHybrid && g_curStateMode == gp::AxisStateMode::Air) {
        if (IsHoverFlightVehicle(veh)) {
            // Hover Car / Hoverbike (Deluxo, Oppressor Mk II):
            // - Steering Wheel = Steer left/right
            // - Gas & Brake pedals = Go forward / Stop & Reverse
            // - HOTAS Right Stick Y = Pitch nose up/down
            // - HOTAS Left Throttle Z = Vertical Ascend / Descend (neutral = altitude hold unless pitching)
            if (ev.hasThrottle && ev.throttle > 0.01f) {
                InjectControl(eControl::ControlVehicleAccelerate, gp::Clamp(ev.throttle, 0.f, 1.f));
            }
            if (ev.hasBrake && ev.brake > 0.01f) {
                InjectControl(eControl::ControlVehicleBrake, gp::Clamp(ev.brake, 0.f, 1.f));
            }
            if (g_actDown[gp::A_Handbrake]) InjectControl(eControl::ControlVehicleHandbrake, 1.0f);

            // Pitch nose up/down via HOTAS right stick Y
            if (ev.hasPitch && std::fabs(ev.pitch) > 0.01f) {
                InjectControl(eControl::ControlVehicleMoveUpDown, ev.pitch);
            }

            // Steer left/right via Steering Wheel (with optional HOTAS stick X/twist assist if bound)
            float hoverSteer = gp::Clamp((ev.hasSteer ? ev.steer : 0.f) +
                                         (ev.hasRoll ? ev.roll : 0.f) +
                                         (ev.hasYaw ? ev.yaw : 0.f), -1.f, 1.f);
            if (std::fabs(hoverSteer) > 0.01f) {
                InjectControl(eControl::ControlVehicleMoveLeftRight, hoverSteer);
            }

            // HOTAS Left Throttle Z = Ascend / Descend
            if (ev.hasFlightThrottle) {
                float collective = ev.thrustUp - ev.brakeDown;
                if (g_actDown[gp::A_Handbrake]) {
                    collective = (std::min)(collective, -0.65f);
                }
                Vector3 vel = ENTITY::GET_ENTITY_VELOCITY(veh);
                float dt = gp::Clamp(MISC::GET_FRAME_TIME(), 0.001f, 0.05f);
                float height = ENTITY::GET_ENTITY_HEIGHT_ABOVE_GROUND(veh);
                if (std::fabs(collective) > 0.02f) {
                    g_hoverHoldActive = false;
                    float maxClimb = 13.5f;
                    float maxDesc = (height < 2.2f) ? 4.0f : 12.0f;
                    float targetVz = (collective >= 0.f) ? (collective * maxClimb) : (collective * maxDesc);
                    vel.z += (targetVz - vel.z) * gp::Clamp(dt * 6.0f, 0.02f, 0.35f);
                    ENTITY::SET_ENTITY_VELOCITY(veh, vel);
                } else if (!ev.hasPitch || std::fabs(ev.pitch) < 0.12f) {
                    // Neutral throttle & neutral pitch: steady altitude hold without slow sinking
                    Vector3 pos = ENTITY::GET_ENTITY_COORDS(veh, TRUE);
                    if (!g_hoverHoldActive || g_hoverHoldVeh != veh) {
                        vel.z += (0.16f - vel.z) * gp::Clamp(dt * 8.0f, 0.05f, 0.45f);
                        if (std::fabs(vel.z) < 0.7f) {
                            g_hoverHoldZ = pos.z;
                            g_hoverHoldActive = true;
                            g_hoverHoldVeh = veh;
                        }
                    } else {
                        float errZ = g_hoverHoldZ - pos.z;
                        if (std::fabs(errZ) > 2.5f) {
                            g_hoverHoldZ = pos.z;
                            errZ = 0.f;
                        }
                        vel.z = gp::Clamp(errZ * 4.0f + 0.16f, -3.0f, 3.0f);
                    }
                    ENTITY::SET_ENTITY_VELOCITY(veh, vel);
                } else {
                    g_hoverHoldActive = false;
                }
            }
        } else {
            // Glider Hybrid (Oppressor Mk I): Plane-style aerodynamic flight controls
            if (ev.hasPitch) InjectControl(eControl::ControlVehicleFlyPitchUpDown, ev.pitch);
            if (ev.hasRoll) InjectControl(eControl::ControlVehicleFlyRollLeftRight, ev.roll);
            if (ev.hasYaw) {
                InjectControl(eControl::ControlVehicleFlyYawLeft, ev.yaw < 0.f ? -ev.yaw : 0.f);
                InjectControl(eControl::ControlVehicleFlyYawRight, ev.yaw > 0.f ? ev.yaw : 0.f);
            }
            if (ev.hasFlightThrottle) {
                InjectControl(eControl::ControlVehicleFlyThrottleUp, ev.thrustUp);
                InjectControl(eControl::ControlVehicleFlyThrottleDown, ev.brakeDown);
            } else {
                if (ev.hasThrottle && ev.throttle > 0.01f) InjectControl(eControl::ControlVehicleFlyThrottleUp, ev.throttle);
                if (ev.hasBrake && ev.brake > 0.01f) InjectControl(eControl::ControlVehicleFlyThrottleDown, ev.brake);
            }
            if (ev.hasPitch && std::fabs(ev.pitch) > 0.01f) InjectControl(eControl::ControlVehicleMoveUpDown, ev.pitch);
            float airTurn = gp::Clamp((ev.hasRoll ? ev.roll : 0.f) + (ev.hasYaw ? ev.yaw : 0.f), -1.f, 1.f);
            if (std::fabs(airTurn) > 0.01f) InjectControl(eControl::ControlVehicleMoveLeftRight, airTurn);
            float airGas = ev.hasFlightThrottle ? ev.thrustUp : (ev.hasThrottle ? ev.throttle : 0.f);
            float airBrk = ev.hasFlightThrottle ? ev.brakeDown : (ev.hasBrake ? ev.brake : 0.f);
            if (airGas > 0.01f) InjectControl(eControl::ControlVehicleAccelerate, airGas);
            if (airBrk > 0.01f) InjectControl(eControl::ControlVehicleBrake, airBrk);
            if (g_actDown[gp::A_Handbrake]) InjectControl(eControl::ControlVehicleHandbrake, 1.0f);
        }
    } else if (g_curKind == gp::VehicleKind::Plane || g_curKind == gp::VehicleKind::Helicopter) {
        if (ev.hasPitch) InjectControl(eControl::ControlVehicleFlyPitchUpDown, ev.pitch);
        if (ev.hasRoll) InjectControl(eControl::ControlVehicleFlyRollLeftRight, ev.roll);
        if (ev.hasYaw) {
            InjectControl(eControl::ControlVehicleFlyYawLeft, ev.yaw < 0.f ? -ev.yaw : 0.f);
            InjectControl(eControl::ControlVehicleFlyYawRight, ev.yaw > 0.f ? ev.yaw : 0.f);
        }
        if (ev.hasFlightThrottle) {
            InjectControl(eControl::ControlVehicleFlyThrottleUp, ev.thrustUp);
            InjectControl(eControl::ControlVehicleFlyThrottleDown, ev.brakeDown);
        }
    } else if (g_curKind == gp::VehicleKind::Submarine && g_curStateMode == gp::AxisStateMode::Underwater) {
        if (ev.hasPitch) InjectControl(eControl::ControlVehicleSubPitchUpDown, ev.pitch);
        if (ev.hasRoll) InjectControl(eControl::ControlVehicleSubTurnLeftRight, ev.roll);
        else if (ev.hasSteer) InjectControl(eControl::ControlVehicleSubTurnLeftRight, ev.steer);
        if (ev.hasFlightThrottle) {
            InjectControl(eControl::ControlVehicleSubThrottleUp, ev.thrustUp);
            InjectControl(eControl::ControlVehicleSubThrottleDown, ev.brakeDown);
        } else {
            if (ev.hasThrottle && ev.throttle > 0.01f) InjectControl(eControl::ControlVehicleSubThrottleUp, ev.throttle);
            if (ev.hasBrake && ev.brake > 0.01f) InjectControl(eControl::ControlVehicleSubThrottleDown, ev.brake);
        }
        float netDepth = gp::Clamp(
            (ev.hasDepth ? (ev.subAscend - ev.subDescend) : 0.f) +
            (ev.hasYaw ? ev.yaw : 0.f) +
            (g_actDown[gp::A_SubAscend] ? 1.f : 0.f) -
            (g_actDown[gp::A_SubDescend] ? 1.f : 0.f),
            -1.f, 1.f);
        if (netDepth > 0.02f) InjectControl(eControl::ControlVehicleSubAscend, netDepth);
        else if (netDepth < -0.02f) InjectControl(eControl::ControlVehicleSubDescend, -netDepth);

        float subLvl = ENTITY::GET_ENTITY_SUBMERGED_LEVEL(veh);
        if (subLvl >= 0.12f && std::fabs(netDepth) > 0.02f) {
            Vector3 vel = ENTITY::GET_ENTITY_VELOCITY(veh);
            float dt = gp::Clamp(MISC::GET_FRAME_TIME(), 0.001f, 0.05f);
            float targetVz = netDepth * 6.5f;
            if (netDepth > 0.f) {
                float surfScale = gp::Clamp((subLvl - 0.25f) / 0.35f, 0.f, 1.f);
                targetVz *= surfScale;
            }
            vel.z += (targetVz - vel.z) * gp::Clamp(dt * 5.0f, 0.02f, 0.30f);
            ENTITY::SET_ENTITY_VELOCITY(veh, vel);
        }
    } else if (g_curKind == gp::VehicleKind::Bicycle) {
        if (ev.hasSteer) {
            InjectControl(eControl::ControlVehicleMoveLeftRight, ev.steer);
        }
        const auto& bikeVp = cfg.vehicles[static_cast<int>(gp::VehicleKind::Bicycle)];
        const bool sprintPulse = ((now % 180ULL) < 90ULL);
        float frontBrk = (std::max)(ev.hasBrake ? ev.brake : 0.f, g_actDown[gp::A_FrontBrake] ? 1.f : 0.f);
        float rearBrk = (std::max)(ev.hasBrake ? ev.brake : 0.f, g_actDown[gp::A_RearBrake] ? 1.f : 0.f);
        if (frontBrk > 0.05f || rearBrk > 0.05f) {
            g_bikePump.Reset();
            if (frontBrk > 0.05f) InjectControl(eControl::ControlVehiclePushbikeFrontBrake, frontBrk);
            if (rearBrk > 0.05f) {
                InjectControl(eControl::ControlVehiclePushbikeRearBrake, rearBrk);
                InjectControl(eControl::ControlVehicleHandbrake, rearBrk);
            }
            InjectControl(eControl::ControlVehicleBrake, (std::max)(frontBrk, rearBrk));
        } else if (bikeVp.bicyclePumpMode) {
            if (ev.pumpPedalOut > 0.05f) {
                InjectControl(eControl::ControlVehiclePushbikePedal, ev.pumpPedalOut);
                if (ev.pumpSprint && sprintPulse)
                    InjectControl(eControl::ControlVehiclePushbikeSprint, 1.0f);
            }
        } else if (ev.hasThrottle && ev.throttle > 0.05f) {
            InjectControl(eControl::ControlVehiclePushbikePedal, ev.throttle);
            if (ev.throttle > 0.85f && sprintPulse)
                InjectControl(eControl::ControlVehiclePushbikeSprint, 1.0f);
        }
        if (ev.hasLean && std::fabs(ev.leanPitch) > 0.01f) {
            InjectControl(eControl::ControlVehicleMoveUpDown, ev.leanPitch);
        }
        if ((ev.hasHandbrake && ev.handbrake > 0.5f) || g_actDown[gp::A_Handbrake] || g_actDown[gp::A_Jump]) {
            InjectControl(eControl::ControlVehicleJump, 1.0f);
        }
    } else {
        // Road / Boat / Surface: inject simultaneous Hybrid axes ONLY when non-zero (> 0.01)
        if ((ev.hasHandbrake && ev.handbrake > 0.5f) || g_actDown[gp::A_Handbrake]) {
            InjectControl(eControl::ControlVehicleHandbrake, 1.0f);
        }
        if (g_curKind == gp::VehicleKind::Motorcycle) {
            if (ev.hasLean && std::fabs(ev.leanPitch) > 0.01f) {
                InjectControl(eControl::ControlVehicleMoveUpDown, ev.leanPitch);
            }
            if (g_actDown[gp::A_FrontBrake]) {
                InjectControl(eControl::ControlVehicleBrake, 1.0f);
            }
            if (g_actDown[gp::A_RearBrake]) {
                InjectControl(eControl::ControlVehicleBrake, 1.0f);
                InjectControl(eControl::ControlVehicleHandbrake, 1.0f);
            }
        }
        if (g_curKind == gp::VehicleKind::Car) {
            if (g_curStateMode == gp::AxisStateMode::Air) {
                if (ev.hasPitch && std::fabs(ev.pitch) > 0.01f) InjectControl(eControl::ControlVehicleMoveUpDown, ev.pitch);
                if (ev.hasRoll && std::fabs(ev.roll) > 0.01f) InjectControl(eControl::ControlVehicleMoveLeftRight, ev.roll);
            } else if (ev.hasUtilityPitch && IsUtilityArmVehicle(veh)) {
                if (!ApplyUtilityArmPosition(veh, ev.utilityPitch) && std::fabs(ev.utilityPitch) > 0.01f) {
                    InjectControl(eControl::ControlVehicleMoveUpDown, ev.utilityPitch);
                }
            }
        }
        if (g_curKind == gp::VehicleKind::Boat) {
            if (ev.hasBowTrim && std::fabs(ev.bowTrim) > 0.01f) InjectControl(eControl::ControlVehicleMoveUpDown, ev.bowTrim);

            // Boat / Jet Ski: inject pedal throttle directly here (do not rely solely on the
            // legacy wheel path, which is skipped when PrevInput is not Wheel), plus optional
            // HOTAS single-axis throttle lever.
            float gas = ev.hasThrottle ? ev.throttle : 0.0f;
            float brk = ev.hasBrake ? ev.brake : 0.0f;
            if (ev.hasFlightThrottle) {
                gas = (std::max)(gas, ev.thrustUp);
                brk = (std::max)(brk, ev.brakeDown);
            }
            gas = gp::Clamp(gas, 0.0f, 1.0f);
            brk = gp::Clamp(brk, 0.0f, 1.0f);
            if (gas > 0.01f) InjectControl(eControl::ControlVehicleAccelerate, gas);
            if (brk > 0.01f) InjectControl(eControl::ControlVehicleBrake, brk);

            // GTAVXR overwrites ControlVehicleAccelerate/Brake while drive-by aiming from the driver
            // seat (right grip aim with a hand gun), so the engine receives no throttle. While that
            // aim context is active on a Boat/Jet Ski: temporarily NOP the game's throttleP write
            // (existing MemoryPatcher used by Manual Transmission wheel pedals) and write the
            // throttle/throttleP fields directly every tick. Falls back to a small velocity assist
            // only while the engine is NOT actually being driven, so the two never stack.
            static ULONGLONG s_boatLastLogMs = 0;
            static int s_boatLastLogKey = -1;
            const Player pid = PLAYER::GET_PLAYER_INDEX();
            const bool armed = WEAPON::IS_PED_ARMED(g_playerPed, 7) != FALSE;
            const bool driveBy = PED::IS_PED_DOING_DRIVEBY(g_playerPed) != FALSE;
            const bool freeAim = PLAYER::IS_PLAYER_FREE_AIMING(pid) != FALSE;
            const bool aimCtrl = PAD::IS_CONTROL_PRESSED(0, eControl::ControlVehicleAim) != FALSE;
            const bool atkCtrl = PAD::IS_CONTROL_PRESSED(0, eControl::ControlVehicleAttack) != FALSE;
            const bool aimSignals = driveBy || freeAim || aimCtrl || atkCtrl;
            const bool engineOn = VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(veh) != FALSE;
            const bool anchored = VEHICLE::IS_BOAT_ANCHORED(veh) != FALSE;
            const float preThrP = VExt::GetThrottleP(veh);
            const float preThr = VExt::GetThrottle(veh);
            const float rpmBefore = VExt::GetCurrentRPM(veh);
            const bool padSuppressed = gas > 0.01f && preThrP < gas * 0.25f && preThr < gas * 0.25f;
            const bool aimContext = aimSignals || (armed && padSuppressed);
            const bool driveWanted = gas > 0.01f && aimContext && engineOn && !anchored;

            float* thrPPtr = VExt::GetThrottlePPtr(veh);
            float* thrPtr = VExt::GetThrottlePtr(veh);
            SetBoatThrottleWriteBlock(driveWanted && thrPPtr && thrPtr, thrPPtr, thrPtr);
            float postThrP = preThrP;
            float postThr = preThr;
            if (driveWanted) {
                VExt::SetThrottleP(veh, gas);
                VExt::SetThrottle(veh, gas);
                postThrP = VExt::GetThrottleP(veh);
                postThr = VExt::GetThrottle(veh);
            }

            const bool engineDriven = driveWanted &&
                (preThrP >= gas * 0.25f || preThr >= gas * 0.25f || rpmBefore > 0.35f);
            float assistDv = 0.0f;
            float vFwd = 0.0f;
            if (driveWanted && !engineDriven) {
                Vector3 vel = ENTITY::GET_ENTITY_VELOCITY(veh);
                Vector3 fwd = ENTITY::GET_ENTITY_FORWARD_VECTOR(veh);
                const float fl = std::sqrt(fwd.x * fwd.x + fwd.y * fwd.y);
                if (fl > 0.001f) {
                    const float fx = fwd.x / fl;
                    const float fy = fwd.y / fl;
                    vFwd = vel.x * fx + vel.y * fy;
                    constexpr float kAssistAccel = 4.0f;    // m/s^2 at full throttle
                    constexpr float kAssistMaxSpeed = 24.0f; // m/s (about 54 mph) at full throttle
                    const float target = gas * kAssistMaxSpeed;
                    if (vFwd < target) {
                        const float dt = gp::Clamp(MISC::GET_FRAME_TIME(), 0.001f, 0.05f);
                        assistDv = (std::min)(gas * kAssistAccel * dt, target - vFwd);
                        vel.x += fx * assistDv;
                        vel.y += fy * assistDv;
                        ENTITY::SET_ENTITY_VELOCITY(veh, vel);
                    }
                }
            }
            const ULONGLONG logNow = GetTickCount64();
            const bool hookOn = BoatHookCurrentlyApplied();
            const bool hookReady = g_boatHookReady;
            const int logKey = (armed ? 1 : 0) | (driveBy ? 2 : 0) | (freeAim ? 4 : 0) |
                               (aimCtrl ? 8 : 0) | (atkCtrl ? 16 : 0) | (assistDv > 0.0f ? 32 : 0) |
                               (gas > 0.01f ? 64 : 0) | (engineOn ? 128 : 0) | (anchored ? 256 : 0) |
                               (padSuppressed ? 512 : 0) | (engineDriven ? 1024 : 0) |
                               (hookOn ? 2048 : 0) | (hookReady ? 4096 : 0);
            if ((gas > 0.01f || armed || aimSignals) && (logNow - s_boatLastLogMs >= 500 || logKey != s_boatLastLogKey)) {
                s_boatLastLogMs = logNow;
                s_boatLastLogKey = logKey;
                logger.Write(INFO,
                    "[Boat] armed=%d driveBy=%d freeAim=%d aimCtrl=%d atkCtrl=%d padSuppressed=%d hookOn=%d hookReady=%d "
                    "gas=%.2f brk=%.2f injectedPadAccel=%.2f preThrP=%.2f preThr=%.2f postThrP=%.2f postThr=%.2f rpm=%.2f "
                    "engineDriven=%d assistDv=%.4f vFwd=%.2f speed=%.1f engine=%d anchor=%d prevIn=%d blockOther=%d "
                    "skipThrP=%llu skipThr=%llu",
                    armed ? 1 : 0, driveBy ? 1 : 0, freeAim ? 1 : 0, aimCtrl ? 1 : 0, atkCtrl ? 1 : 0,
                    padSuppressed ? 1 : 0, hookOn ? 1 : 0, hookReady ? 1 : 0,
                    gas, brk, (gas > 0.01f) ? gas : 0.0f, preThrP, preThr, postThrP, postThr, rpmBefore,
                    engineDriven ? 1 : 0, assistDv, vFwd,
                    ENTITY::GET_ENTITY_SPEED(veh), engineOn ? 1 : 0, anchored ? 1 : 0,
                    static_cast<int>(g_controls.PrevInput), g_curBlockOtherControllers ? 1 : 0,
                    static_cast<unsigned long long>(BoatHookBlockedThrP()),
                    static_cast<unsigned long long>(BoatHookBlockedThr()));
            }
        }
    }

    // 5. Vehicle Buttons + Comprehensive All-Feature Toggle Notifications
    auto pulseAction = [&](int a, int ms, int c1, int c2 = -1, int c3 = -1) {
        if (g_actJust[a]) g_pulseUntil[a] = now + static_cast<ULONGLONG>(ms);
        if (now < g_pulseUntil[a] || g_actDown[a]) {
            if (c1 >= 0) InjectControl(c1, 1.0f);
            if (c2 >= 0) InjectControl(c2, 1.0f);
            if (c3 >= 0) InjectControl(c3, 1.0f);
        }
    };

    // Headlights (read real state on next frame after pulse)
    if (g_actJust[gp::A_Headlights]) {
        g_pulseUntil[gp::A_Headlights] = now + 80;
        BOOL lo = FALSE, hi = FALSE;
        VEHICLE::GET_VEHICLE_LIGHTS_STATE(veh, &lo, &hi);
        const char* nextStr = (!lo && !hi) ? "LOW BEAMS" : ((lo && !hi) ? "HIGH BEAMS" : "OFF");
        NotifyFeature("HEADLIGHTS", nextStr, 0xFBBF24u);
    }
    if (now < g_pulseUntil[gp::A_Headlights]) InjectControl(eControl::ControlVehicleHeadlight, 1.0f);

    if (g_actDown[gp::A_HighBeamFlash]) {
        VEHICLE::SET_VEHICLE_LIGHTS(veh, 3);
        VEHICLE::SET_VEHICLE_FULLBEAM(veh, TRUE);
        if (g_actJust[gp::A_HighBeamFlash]) NotifyFeature("HIGH BEAMS", "FLASH", 0xFDE047u);
    } else if (g_actRel[gp::A_HighBeamFlash]) {
        VEHICLE::SET_VEHICLE_FULLBEAM(veh, FALSE);
    }

    // Convertible Roof (vehicle-aware: checks convertible status, damage, and speed)
    if (g_actJust[gp::A_Roof]) {
        if (!VEHICLE::IS_VEHICLE_A_CONVERTIBLE(veh, FALSE)) {
            NotifyFeature("CONVERTIBLE ROOF", "NOT AVAILABLE", 0xEF4444u);
        } else {
            int rs = VEHICLE::GET_CONVERTIBLE_ROOF_STATE(veh);
            if (rs == 5 || rs == 6) {
                NotifyFeature("CONVERTIBLE ROOF", "ROOF DAMAGED", 0xEF4444u);
            } else if (ENTITY::GET_ENTITY_SPEED(veh) > 7.5f) {
                NotifyFeature("CONVERTIBLE ROOF", "SLOW DOWN TO OPERATE", 0xF59E0Bu);
            } else if (rs == 0 || rs == 3) {
                VEHICLE::LOWER_CONVERTIBLE_ROOF(veh, FALSE);
                NotifyFeature("CONVERTIBLE ROOF", "OPENING", 0x22D3EEu);
            } else {
                VEHICLE::RAISE_CONVERTIBLE_ROOF(veh, FALSE);
                NotifyFeature("CONVERTIBLE ROOF", "CLOSING", 0x22D3EEu);
            }
        }
    }

    // Emergency Siren
    if (g_actJust[gp::A_Siren]) {
        if (VEHICLE::GET_VEHICLE_CLASS(veh) != 18) {
            NotifyFeature("EMERGENCY SIREN", "NOT AVAILABLE", 0xEF4444u);
        } else {
            bool nextOn = !VEHICLE::IS_VEHICLE_SIREN_ON(veh);
            VEHICLE::SET_VEHICLE_SIREN(veh, nextOn);
            NotifyFeature("EMERGENCY SIREN", nextOn ? "ON" : "OFF", nextOn ? 0xEF4444u : 0x64748Bu);
        }
    }

    // Turn Signals & Hazards
    if (g_actJust[gp::A_IndLeft]) {
        uint32_t ls = VExt::GetLightStates(veh);
        bool leftOn = (ls & EVehicleLightState::LightStateIndicatorLeft) != 0;
        bool rightOn = (ls & EVehicleLightState::LightStateIndicatorRight) != 0;
        bool nextLeft = !(leftOn && !rightOn);
        VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(veh, 1, nextLeft);
        VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(veh, 0, false);
        NotifyFeature("LEFT SIGNAL", nextLeft ? "ON" : "OFF", 0xF59E0Bu);
    }
    if (g_actJust[gp::A_IndRight]) {
        uint32_t ls = VExt::GetLightStates(veh);
        bool leftOn = (ls & EVehicleLightState::LightStateIndicatorLeft) != 0;
        bool rightOn = (ls & EVehicleLightState::LightStateIndicatorRight) != 0;
        bool nextRight = !(rightOn && !leftOn);
        VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(veh, 0, nextRight);
        VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(veh, 1, false);
        NotifyFeature("RIGHT SIGNAL", nextRight ? "ON" : "OFF", 0xF59E0Bu);
    }
    if (g_actJust[gp::A_IndHazard]) {
        uint32_t ls = VExt::GetLightStates(veh);
        bool leftOn = (ls & EVehicleLightState::LightStateIndicatorLeft) != 0;
        bool rightOn = (ls & EVehicleLightState::LightStateIndicatorRight) != 0;
        bool hazOn = leftOn && rightOn;
        VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(veh, 0, !hazOn);
        VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(veh, 1, !hazOn);
        NotifyFeature("HAZARD LIGHTS", !hazOn ? "ON" : "OFF", 0xEF4444u);
    }

    // Landing Gear, VTOL, Bomb Bay, Stealth, Grappling Hook (vehicle capability-aware)
    if (g_actJust[gp::A_LandingGear]) {
        if (!HasRetractableGear(veh)) {
            NotifyFeature("LANDING GEAR", "NOT AVAILABLE", 0xEF4444u);
        } else {
            int gs = VEHICLE::GET_LANDING_GEAR_STATE(veh);
            bool retracting = (gs == 0 || gs == 2 || gs == 3);
            NotifyFeature("LANDING GEAR", retracting ? "RETRACTING" : "DEPLOYING", retracting ? 0x38BDF8u : 0x10B981u);
            g_pulseUntil[gp::A_LandingGear] = now + 80;
        }
    }
    if (now < g_pulseUntil[gp::A_LandingGear]) InjectControl(eControl::ControlVehicleFlyUnderCarriage);

    if (g_actJust[gp::A_VtolToggle]) {
        if (!HasVtolCapability(veh)) {
            NotifyFeature("VTOL MODE", "NOT AVAILABLE", 0xEF4444u);
        } else {
            float n = VEHICLE::GET_VEHICLE_FLIGHT_NOZZLE_POSITION(veh);
            NotifyFeature("VTOL MODE", (n >= 0.5f) ? "FORWARD FLIGHT" : "HOVER", 0x22D3EEu);
            g_pulseUntil[gp::A_VtolToggle] = now + 80;
        }
    }
    if (now < g_pulseUntil[gp::A_VtolToggle]) InjectControl(eControl::ControlVehicleFlyVerticalFlightMode);

    if (g_actJust[gp::A_BombBay]) {
        if (!HasBombBayCapability(veh)) {
            NotifyFeature("BOMB BAY DOORS", "NOT AVAILABLE", 0xEF4444u);
        } else {
            NotifyFeature("BOMB BAY DOORS", "TOGGLED", 0xF59E0Bu);
            g_pulseUntil[gp::A_BombBay] = now + 80;
        }
    }
    if (now < g_pulseUntil[gp::A_BombBay]) InjectControl(355);

    if (g_actJust[gp::A_StealthMode]) {
        if (!HasStealthCapability(veh)) {
            NotifyFeature("STEALTH MODE", "NOT AVAILABLE", 0xEF4444u);
        } else {
            NotifyFeature("STEALTH MODE", "TOGGLED", 0xA855F7u);
            g_pulseUntil[gp::A_StealthMode] = now + 80;
        }
    }
    if (now < g_pulseUntil[gp::A_StealthMode]) {
        InjectControl(eControl::ControlVehicleRoof);
        InjectControl(eControl::ControlContext);
    }

    if (g_actJust[gp::A_GrapplingHook]) {
        if (!HasGrapplingHookCapability(veh)) {
            NotifyFeature("GRAPPLING HOOK", "NOT AVAILABLE", 0xEF4444u);
        } else {
            NotifyFeature("GRAPPLING HOOK", "TOGGLED", 0xF59E0Bu);
            g_pulseUntil[gp::A_GrapplingHook] = now + 80;
        }
    }
    if (now < g_pulseUntil[gp::A_GrapplingHook]) InjectControl(eControl::ControlVehicleGrapplingHook);

    bool hasCM = HasCountermeasuresCapability(veh);
    if (g_actJust[gp::A_Countermeasures]) {
        if (!hasCM) {
            NotifyFeature("COUNTERMEASURES", "NOT AVAILABLE", 0xEF4444u);
        } else {
            NotifyFeature("COUNTERMEASURES", "DEPLOYED", 0xF59E0Bu);
            g_pulseUntil[gp::A_Countermeasures] = now + 80;
        }
    }
    if (now < g_pulseUntil[gp::A_Countermeasures]) {
        InjectControl(356); InjectControl(355); InjectControl(eControl::ControlVehicleGrapplingHook);
    }
    SetVirtualKeyHeld(g_counterKeyDown, 'E',
                      hasCM && (g_curKind == gp::VehicleKind::Helicopter || g_curKind == gp::VehicleKind::FlyingHybrid) &&
                      (g_actDown[gp::A_Countermeasures] || now < g_pulseUntil[gp::A_Countermeasures]));

    if (g_actJust[gp::A_DropBomb]) {
        if (!HasDropMineOrBombCapability(veh)) {
            NotifyFeature("BOMB / MINE", "NOT AVAILABLE", 0xEF4444u);
        } else {
            NotifyFeature("BOMB / PROXIMITY MINE", "DROPPED", 0xEF4444u);
            g_pulseUntil[gp::A_DropBomb] = now + 80;
        }
    }
    if (now < g_pulseUntil[gp::A_DropBomb]) {
        InjectControl(eControl::ControlVehicleDropProjectile);
        InjectControl(356);
    }

    if (IsAmphibiousSubCar(veh)) {
        if (g_actJust[gp::A_VehicleTransform]) {
            if (VEHICLE::IS_VEHICLE_IN_SUBMARINE_MODE(veh) != FALSE) {
                VEHICLE::TRANSFORM_TO_CAR(veh, FALSE);
                NotifyFeature("SUBMERSIBLE", "CAR MODE", 0xFBBF24u);
            } else {
                VEHICLE::TRANSFORM_TO_SUBMARINE(veh, FALSE);
                NotifyFeature("SUBMERSIBLE", "SUBMARINE MODE", 0x22D3EEu);
            }
        }
    } else if (g_curKind == gp::VehicleKind::FlyingHybrid) {
        if (IsHoverFlightVehicle(veh)) {
            if (g_actJust[gp::A_VehicleTransform]) {
                bool currentlyHover = (VExt::GetHoverTransformRatio(veh) >= 0.45f);
                VEHICLE::SET_SPECIAL_FLIGHT_MODE_ALLOWED(veh, TRUE);
                VEHICLE::SET_SPECIAL_FLIGHT_MODE_TARGET_RATIO(veh, currentlyHover ? 0.0f : 1.0f);
                NotifyFeature("VEHICLE MODE", currentlyHover ? "ROAD MODE" : "HOVER / FLIGHT", 0x22D3EEu);
            }
        } else {
            // Oppressor Mk I wings
            if (g_actJust[gp::A_VehicleTransform]) {
                NotifyFeature("WINGS", "TOGGLED", 0x22D3EEu);
                g_pulseUntil[gp::A_VehicleTransform] = now + 80;
            }
            if (now < g_pulseUntil[gp::A_VehicleTransform]) { InjectControl(354); InjectControl(357); }
        }
    } else {
        if (g_actJust[gp::A_VehicleTransform]) {
            NotifyFeature("TRANSFORM", "NOT AVAILABLE", 0xEF4444u);
        }
    }

    if (g_actJust[gp::A_Parachute]) {
        if (!HasParachuteCapability(veh)) {
            NotifyFeature("PARACHUTE", "NOT AVAILABLE", 0xEF4444u);
        } else {
            NotifyFeature("PARACHUTE", "DEPLOYED", 0xEF4444u);
            g_pulseUntil[gp::A_Parachute] = now + 80;
        }
    }
    if (now < g_pulseUntil[gp::A_Parachute]) { InjectControl(353); InjectControl(352); }

    if (g_actJust[gp::A_TrailerDetach]) {
        if (VEHICLE::IS_VEHICLE_ATTACHED_TO_TRAILER(veh)) {
            VEHICLE::DETACH_VEHICLE_FROM_TRAILER(veh);
            NotifyFeature("TRAILER", "DETACHED", 0xF97316u);
        } else {
            NotifyFeature("TRAILER", "NONE ATTACHED", 0xEF4444u);
        }
    }

    bool hasBoost = HasRocketBoostCapability(veh);
    if (g_actJust[gp::A_RocketBoost]) {
        if (!hasBoost) NotifyFeature("ROCKET BOOST", "NOT AVAILABLE", 0xEF4444u);
        else NotifyFeature("ROCKET BOOST", "ENGAGED", 0x38BDF8u);
    }
    if (hasBoost && g_actDown[gp::A_RocketBoost]) {
        InjectControl(351);
        InjectControl(352);
        // Toreador (especially in submarine mode), Vigilante, Scramjet & Rocket Voltic read ControlVehicleHorn (86) for boost
        InjectControl(eControl::ControlVehicleHorn);
    }

    bool hasHyd = HasHydraulicsCapability(veh);
    if (g_actJust[gp::A_Hydraulics]) {
        if (!hasHyd) NotifyFeature("HYDRAULICS", "NOT AVAILABLE", 0xEF4444u);
        else NotifyFeature("HYDRAULICS", "TOGGLED", 0xD946EFu);
    }
    if (hasHyd && g_actDown[gp::A_Hydraulics]) InjectControl(337);

    if (g_actDown[gp::A_Jump]) { InjectControl(350); InjectControl(eControl::ControlVehicleJump); }
    if (g_actDown[gp::A_Horn]) InjectControl(eControl::ControlVehicleHorn);
    if (g_actDown[gp::A_Duck]) { InjectControl(eControl::ControlVehicleDuck); InjectControl(eControl::ControlVehicleFlyDuck); }
    if (g_actDown[gp::A_LookBehind]) InjectControl(eControl::ControlVehicleLookBehind);
    if (g_actDown[gp::A_LookLeft]) InjectControl(eControl::ControlLookLeftOnly);
    if (g_actDown[gp::A_LookRight]) InjectControl(eControl::ControlLookRightOnly);
    if (g_actDown[gp::A_LookUp]) InjectControl(eControl::ControlLookUpOnly);
    if (g_actDown[gp::A_LookDown]) InjectControl(eControl::ControlLookDownOnly);
    if (g_actDown[gp::A_PitchUp]) { InjectControl(eControl::ControlVehicleMoveUp); InjectControl(eControl::ControlVehicleFlyPitchUpOnly); InjectControl(eControl::ControlVehicleSubPitchUpOnly); }
    if (g_actDown[gp::A_PitchDown]) { InjectControl(eControl::ControlVehicleMoveDown); InjectControl(eControl::ControlVehicleFlyPitchDownOnly); InjectControl(eControl::ControlVehicleSubPitchDownOnly); }
    if (g_actDown[gp::A_SubAscend]) InjectControl(eControl::ControlVehicleSubAscend);
    if (g_actDown[gp::A_SubDescend]) InjectControl(eControl::ControlVehicleSubDescend);
    if (g_actDown[gp::A_MeleeLeft]) { InjectControl(345); InjectControl(346); }
    if (g_actDown[gp::A_MeleeRight]) { InjectControl(345); InjectControl(347); }

    // Weapons
    bool hasWep = VEHICLE::DOES_VEHICLE_HAVE_WEAPONS(veh) != FALSE;
    bool wantFire = g_actDown[gp::A_Fire] && (!cfg.fireOnlyIfArmed || hasWep);
    bool isAir = (g_curKind == gp::VehicleKind::Plane || g_curKind == gp::VehicleKind::Helicopter ||
                  g_curKind == gp::VehicleKind::FlyingHybrid);
    SetVirtualKeyHeld(g_fireKeyDown, VK_SPACE, isAir && wantFire);
    if (wantFire) {
        InjectControl(eControl::ControlVehicleFlyAttack);
        InjectControl(eControl::ControlVehicleFlyAttack2);
        InjectControl(eControl::ControlVehicleAttack);
        InjectControl(eControl::ControlVehicleAttack2);
    }
    if (g_actDown[gp::A_Aim]) InjectControl(eControl::ControlVehicleAim);

    if (g_actJust[gp::A_WeaponNext]) {
        if (!hasWep) {
            NotifyFeature("WEAPONS", "NOT ARMED", 0xEF4444u);
        } else {
            NotifyFeature("WEAPON", "NEXT", 0xF59E0Bu);
            g_pulseUntil[gp::A_WeaponNext] = now + 55;
        }
    }
    if (g_actJust[gp::A_WeaponPrev]) {
        if (!hasWep) {
            NotifyFeature("WEAPONS", "NOT ARMED", 0xEF4444u);
        } else {
            NotifyFeature("WEAPON", "PREVIOUS", 0xF59E0Bu);
            g_pulseUntil[gp::A_WeaponPrev] = now + 55;
            SendMouseWheelDelta(-120);
        }
    }
    // Clean VK_TAB tap (matches VK_SPACE aircraft fire path; no latching fallback)
    SetVirtualKeyHeld(g_tabKeyDown, VK_TAB, now < g_pulseUntil[gp::A_WeaponNext]);
    if (!isAir && now < g_pulseUntil[gp::A_WeaponPrev]) {
        InjectControl(eControl::ControlVehicleSelectPrevWeapon);
    }

    // Cameras, Radio, UI
    pulseAction(gp::A_RadioNext, 80, eControl::ControlVehicleNextRadio);
    pulseAction(gp::A_RadioPrev, 80, eControl::ControlVehiclePrevRadio);
    pulseAction(gp::A_RadioNextTrack, 80, eControl::ControlVehicleNextRadioTrack);
    pulseAction(gp::A_RadioPrevTrack, 80, eControl::ControlVehiclePrevRadioTrack);
    if (g_actDown[gp::A_RadioWheel]) InjectControl(eControl::ControlVehicleRadioWheel);
    if (g_actDown[gp::A_TargetCamera]) InjectControl(eControl::ControlVehicleFlyAttackCamera);
    pulseAction(gp::A_CinematicCamera, 80, eControl::ControlVehicleCinCam);
    if (g_actJust[gp::A_CycleCamera] && cfg.vrMode) {
        TriggerVrCameraTogglePulse(cfg, now);
    }
    pulseAction(gp::A_CycleCamera, 80, eControl::ControlNextCamera);
    pulseAction(gp::A_TargetLeft, 80, eControl::ControlVehicleFlySelectTargetLeft);
    pulseAction(gp::A_TargetRight, 80, eControl::ControlVehicleFlySelectTargetRight);
    if (g_actDown[gp::A_ContextAction]) InjectControl(eControl::ControlContext);
    pulseAction(gp::A_SpecialAbility, 80, eControl::ControlSpecialAbility, eControl::ControlSpecialAbilitySecondary);
    pulseAction(gp::A_ExpandRadar, 80, eControl::ControlMultiplayerInfo, eControl::ControlHUDSpecial);
    pulseAction(gp::A_ShuffleSeat, 80, eControl::ControlVehicleShuffle);
    pulseAction(gp::A_OpenPhone, 80, eControl::ControlPhone);
    pulseAction(gp::A_InteractionMenu, 80, eControl::ControlInteractionMenu);
    if (g_actDown[gp::A_CharWheel]) InjectControl(eControl::ControlCharacterWheel);

    // Engine notification on toggle
    if (g_actJust[gp::A_Engine]) {
        bool running = VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(veh) != FALSE;
        NotifyFeature("ENGINE", running ? "STOPPED" : "STARTED", running ? 0xEF4444u : 0x10B981u);
    }

    // Custom Actions
    for (int ci = 0; ci < 2; ++ci) {
        int actId = gp::A_Custom1 + ci;
        if (!g_actDown[actId]) continue;
        // Inject via default slot config if present
        const auto& chs = cfg.vehicles[static_cast<int>(g_curKind)];
        (void)chs;
    }

    PublishAndRenderHud(cfg, now, exitState != 0, exitState, exitProg, exitTitle, exitSub);
}

}  // namespace FreeformEngine
