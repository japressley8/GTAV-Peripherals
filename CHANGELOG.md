# Changelog

All notable changes to **GTAV Peripherals** are documented in this file.

## [1.0.3] - 2026-12-30

### Fixed
- **GTAVXR v1.1.0 / v1.1.1 Compatibility**:
  - Replaced hardcoded `GTAVXR_SourceBaseline.exe` PE `FileVersion` checks (`1.0.2.0` / `1.0.5.0`) with runtime-agnostic detection (`isGtavxrRuntime()`: detects `GTAVXRHost.dll` loaded or any `gtavxr*` executable prefix), fixing broken steering, pedals, handling, and FFB on GTAVXR `v1.1.0` (`1.1.0.0`), `v1.1.1` (`1.1.1.0`), and future GTAVXR releases.
  - Raised the supported build ceiling from `G_VER_1_0_3717_0` to `G_VER_1_0_3889_0` and replaced hardcoded version checks in `script.cpp` and `WheelInput.cpp` with runtime capability checks (`!MemoryPatcher::SteeringControlAvailable`).
  - Fixed missing `g_cameraEvent` handle cleanup in `gtavxr_wheel_recenter.dll` on `DLL_PROCESS_DETACH`.

### Changed (Future-Proofing)
- **Dynamic Machine-Code Replacement (`PatcherBytes::SetReplacementBuilder`)**:
  - Wildcarded both 4-byte `CVehicle` steering displacements in the `steeringControl` pattern and `abs` pattern so patches self-adapt even if future GTA V builds shift `CVehicle` field offsets.
- **Dynamic `CVehicle` Offset Scanning (`VehicleExtensions.cpp`)**:
  - Added unique wildcarded dynamic pattern fallbacks for `vehicleFlagsOffset`, `handlingOffset`, `steeringAngleInputOffset`/`steeringAngleOffset`, and `throttlePOffset`/`brakePOffset` ahead of numeric fallbacks.
- **Dynamic OpenXR Composition Layer Limit (`gtavxr_wheel_recenter.dll`)**:
  - Queries `xrGetSystemProperties` (`graphicsProperties.maxLayerCount`, clamped safely to `16..64`) and gracefully skips appending the HUD quad if the runtime reports `XR_ERROR_LAYER_LIMIT_EXCEEDED (-17)` alongside iFruit XR 3D hand layers.

## [1.0.2] - 2026-12-27

### Fixed
- **Logitech G920 & Single-Wheel (No-HOTAS) Stability & Detection Fix**:
  - Fixed a dangling stack-pointer bug (`DIEFFECT.rgdwAxes` / `rglDirection` in `WheelDirectInput`) triggered in `v1.0.1` when the universal FFB auto-resolver initialized `CreateEffect` / `SetParameters` on wheels whose USB instance GUID differed from the legacy `GUID0`.
  - Fixed DirectInput device enumeration so a single device failing `DISCL_EXCLUSIVE | DISCL_BACKGROUND` falls back gracefully to GTA V's `grcWindow` (`DISCL_EXCLUSIVE | DISCL_FOREGROUND`) or `DISCL_NONEXCLUSIVE | DISCL_BACKGROUND` instead of aborting wheel enumeration.
  - Updated `CarControls::WheelAvailable()` to recognize live `FreeformEngine` wheels and updated startup initialization order so `FreeformEngine::Init()` runs before `initWheel()`.
  - Added automatic wheel-slot fallback in `FreeformCore.h` so single-wheel setups automatically map any connected DirectInput FFB or Driving wheel (`DIDC_FORCEFEEDBACK` / `DI8DEVTYPE_DRIVING`) to the active steering slot even if USB GUIDs or Logitech G HUB device strings change.
  - Hardened `FirstTimeSetupWindow` and `HardwarePresetCatalog` for **Wheel-Only (no HOTAS)** setups: disabled HOTAS preset application in `Wheel Only` mode, preserved existing bindings on upgrades, stored portable device substrings (`G920` instead of G HUB-specific 50-char names), and bundled a clean default `GTAV_Peripherals.ini` in both `GTAV_Peripherals_Setup.exe` and `GTAV_Peripherals_v1.0.2.zip`.

## [1.0.1] - 2026-12-13

### Added
- **Universal DirectInput Force Feedback & FFB Hardware Wizard**:
  - Auto-detects DirectInput FFB capability (`DIDC_FORCEFEEDBACK`) and hardware `DIDFT_FFACTUATOR` axis across any wheel (Logitech, Thrustmaster, Fanatec, Moza, Simucube, OSW), automatically falling back to `GUID_Damper` / `GUID_Sine` when `GUID_Friction` / `GUID_Square` are unsupported, and disables OS auto-center spring (`DIPROPAUTOCENTER_OFF`).
  - Added an **FFB Hardware Wizard** sub-tab with **Send Test FFB Pulse (Left -> Right)** and **Invert Force Feedback Direction** toggle.
- **Per-Category Force Feedback + Advanced Action Sliders & Car-Mode Inheritance**:
  - Every vehicle category now has its own **Force Feedback** sub-tab with an **Overall Intensity** slider (`0%–200%`) and an expandable **Advanced FFB Action Tuning** toggle (cornering grip, tire skidding, engine idling, engine revving, **gear-shift torque kick & rev-limiter bounce**, **waves lapping & hull chop**, water breaching, turbulence buffeting, road detail, crashing, and dampers).
  - **Car-Mode Inheritance**: **Flying Cars** and **Sub-Cars** automatically inherit your **Cars & Trucks** Force Feedback profile when driving on land in Ground Mode.
- **First-Time & Hardware Rig Setup Popup**:
  - Auto-opens on first launch, when connected DirectInput hardware changes, or after resetting settings to defaults (also accessible anytime via **Setup Wizard** in the header).
  - Lets users pick `Wheel + HOTAS`, `Wheel Only` (auto-disables Plane/Heli), or `HOTAS Only` (auto-disables Road/Bike/Bicycle) and apply hardware starter presets.
- **Bundled Hardware Starter Presets**:
  - Mix-and-match Wheel & HOTAS presets including **Logitech Driving Force GT (DFGT)**, **Logitech G920 / G29 / G923**, **Thrustmaster T300RS / TX / T248 / T150 / TMX**, **Fanatec CSL DD / GT DD Pro**, **Moza R3 / R5 / R9 / R12**, **Thrustmaster T.Flight**, **T.16000M + TWCS**, **Logitech X52 / X56**, **Extreme 3D Pro**, and **VKB Gladiator NXT EVO**.

### Changed
- **Refined Visual Language & Windows System Theme Sync**:
  - Automatically follows your Windows Light/Dark app theme in real time (`AppsUseLightTheme` + `SystemEvents.UserPreferenceChanged`) with rounded corners, consistent margins, pill sub-tabs, and Google-primary accents while preserving full live vehicle visualizers on every vehicle page.
- **Connected-Only Header Chips**:
  - Replaced disconnected red `D0`/`D1` chips in the top header bar with clean green pills shown **only** for connected controllers.

## [1.0.0] - 2026-12-08

### Added
- **Unified Freeform DirectInput Engine (`GTAV_Peripherals.asi` + `FreeformCore.h`)** supporting up to 16 simultaneous controllers (`D0..D15`), multi-axis and multi-button bindings per action, POV hats, and multi-button chords.
- **8 Vehicle Categories** with independent per-category **Enable/Disable** and **Block VR/Xbox Controllers** toggles:
  - Cars & Trucks, Motorcycles & Quads, Bicycles & BMX, Planes & Jets, Helicopters & Blimps, Flying Cars & Bikes, Boats & Jet Skis, Submarines & Sub-Cars.
- **Standalone WPF Configuration & Live Visualizer App (`GTAV_Peripherals_Setup.exe`)**:
  - Live per-vehicle graphical visualizers (including live visual transformation for Flying Cars and Sub-Cars, reusing the Car visual in ground mode).
  - Guided Setup Wizard, preset Export/Import, Reset to Defaults, Raw INI Editor, and in-app Special Vehicles Reference Sheet.
  - One-click **Package & Deploy ZIP** (defaults to Desktop with popup + Open File Location) and direct GTA V folder installation.
- **Force Feedback Suite**:
  - Physical soft-lock endstop resistance for reduced steering angles (e.g. 180° bikes/bicycles, 360° boats, 720° cars).
  - Automatic wheel recentering on vehicle entry.
  - Underwater breach & collision-only FFB for submarines/sub-cars; Jet aerodynamic FFB for flying cars.
- **GTAVXR OpenXR API Layer (`gtavxr_wheel_recenter.dll`)**:
  - Thread-safe (`ID3D10Multithread`), non-blocking head-locked VR HUD quad for Hold-to-Exit progress and vehicle-capability-aware feature toasts.
  - Native VR view recenter (`R3+L3`) and 1st↔3rd person camera toggle (`Wheel Xbox` / `D1:11`).
- **Special Vehicle Support**:
  - Deluxo native flight transformation (`SET_SPECIAL_FLIGHT_MODE_TARGET_RATIO`), Stromberg/Toreador native submarine transformation, Toreador underwater boost, Forklift/Bulldozer/Tow Truck full-range hydraulic arms, BMX 2-pedal pump cadence + bunny hop, and toggleable turn signals.
