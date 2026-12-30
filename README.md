# GTAV Peripherals Suite

**Unified Freeform DirectInput Steering Wheel, Pedals, HOTAS, Force Feedback, and OpenXR VR HUD Suite for Grand Theft Auto V (VR via GTAVXR & Flat-Screen).**

`GTAV-Peripherals` combines a single unified GTA V ScriptHookV mod (`GTAV_Peripherals.asi`), a lightweight OpenXR API layer (`gtavxr_wheel_recenter.dll`) for GTAVXR VR HUD & view recentering, and a standalone WPF configuration & live-visualizer app (`GTAV_Peripherals_Setup.exe`).

---

## Key Features

- **Unlimited Freeform DirectInput (`D0..D15`)** — Bind any axis, button, POV hat, or multi-button chord from any combination of steering wheels, pedals, shifters, flight sticks, and throttles (multi-axis and multi-button bindings supported per action).
- **8 Dedicated Vehicle Categories** with independent enable/disable toggles and live graphical visualizers:
  - **Cars & Trucks** — Arcade / Automatic / Manual transmission, soft-lock steering stops, utility arm control (forklift, bulldozer, tow truck), convertible roof, sirens, turn signals, boost, hydraulics, parachute, trailer detach.
  - **Motorcycles & Quads** — 180° steering lock with physical FFB endstops, wheel paddle front/rear brakes, stick lean/wheelie.
  - **Bicycles & BMX** — 180° steering lock with FFB endstops, optional 2-pedal alternating pump-to-accelerate cadence, paddle brakes, BMX bunny hop.
  - **Planes & Jets** — Full Pitch/Roll/Yaw + split Thrust/Airbrake curves, foot-pedal rudder blending, VTOL hover curves, landing gear, bomb bay, countermeasures, stealth, weapon cycling.
  - **Helicopters & Blimps** — Cyclic pitch/roll, collective altitude throttle, yaw pedals, grappling hook, countermeasures.
  - **Flying Cars & Bikes (Deluxo, Oppressor Mk I & II)** — Car visualizer in ground mode, hover visualizer in flight mode; Deluxo native flight transform, steering wheel + gas/brake pedals + stick pitch + HOTAS throttle ascend/descend + jet aerodynamic FFB.
  - **Boats & Jet Skis** — 360° helm, marine throttle, bow trim.
  - **Submarines & Amphibious Sub-Cars (Stromberg, Toreador, Kosatka, Avisa)** — Native submarine transformation, underwater buoyancy, Toreador sub boost, breach-and-collision-only underwater FFB.
- **Force Feedback Enhancements**
  - Physical soft-lock endstop resistance past each vehicle's configured steering angle (e.g. 180° on bikes, 720° on cars).
  - Automatic wheel recentering when entering a vehicle.
  - Per-vehicle FFB tuning (Road, Bicycle, Boat, Submarine breach/collision, Jet/Plane aero, Helicopter rotor).
- **VR (GTAVXR) First-Class Support**
  - **OpenXR Head-Locked HUD Layer** — Displays center-vision Hold-to-Exit progress and vehicle-capability-aware feature toasts directly in VR without frame-pacing hitches (`ID3D10Multithread` + cached GDI).
  - **Per-Category VR / Xbox Controller Isolation** — Blocks VR/Xbox controllers from accidentally steering, braking, or cancelling throttle while driving, while keeping **Exit Vehicle**, **VR drive-by aiming/shooting**, **Pause Menu**, and **Phone** working.
  - **One-Button VR Recenter & 1st↔3rd Person Toggle** via OpenXR action-state bridge.
  - **In-App Special Vehicles Reference Sheet** — Quick lookup of which GTA V vehicles support VTOL, Hover, Sub, Boost, Parachute, Hydraulics, Stealth, Countermeasures, Bomb Bays, and Utility Lifts.

---

## Quick Start (Users)

Download the latest release from [**Releases**](https://github.com/japressley8/GTAV-Peripherals/releases):

1. **Recommended:** Run **`GTAV_Peripherals_Setup.exe`** (standalone single-file app — no .NET install required).
   - Connect your wheel / HOTAS, verify inputs on the **Devices & HUD** tab and vehicle visualizers, customize bindings (or keep the default T.Flight HOTAS One + Logitech G920 layout), and click **Package & Deploy ZIP** (or **Install Directly to GTA V Folder**).
   - The app also installs and registers the OpenXR HUD & Recenter layer automatically when VR mode is enabled.
2. **Manual Install:** Extract **`GTAV_Peripherals_v1.0.3.zip`** into your GTA V root folder (requires [ScriptHookV](http://www.dev-c.com/gtav/scripthookv/)).

---

## Building from Source (Modders & Contributors)

### Prerequisites
- Windows 10/11 (x64)
- **Visual Studio 2022** with the **Desktop development with C++** workload (MSVC v143 + Windows 10/11 SDK)
- **.NET 9 SDK** (`dotnet` CLI)

### One-Command Full Build
```bat
build_all.bat
```
This compiles all 5 targets in order:
1. `PeripheralsDI.dll` + `HOTAS_InputTester.exe` (DirectInput bridge for the WPF app)
2. `GTAV_Peripherals.asi` (`Gears.asi`) + `StopWheelFFB.exe` (unified GTA V mod)
3. `gtavxr_wheel_recenter.dll` (OpenXR API layer for VR HUD + recenter + camera toggle)
4. `GTAVPeripheralsManager` (WPF .NET 9 desktop manager)
5. `dist\GTAV_Peripherals_Setup.exe` (self-contained single-file release executable)

---

## Documentation for Modders

- [**ARCHITECTURE.md**](ARCHITECTURE.md) — System architecture, data flow diagram, file map, and step-by-step guide to adding new vehicles, capabilities, or actions.
- [**CONTRIBUTING.md**](CONTRIBUTING.md) — Dev environment setup, coding conventions, and PR workflow.
- [**CHANGELOG.md**](CHANGELOG.md) — Version history and `v1.0.0` release notes.
- [**THIRD_PARTY_NOTICES.md**](THIRD_PARTY_NOTICES.md) — Upstream attributions and licenses.

---

## License

Released under the [MIT License](LICENSE). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for upstream component licenses.
