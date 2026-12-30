#include "WheelInput.h"
#include "FreeformEngine.hpp"

#include "script.h"
#include "VehicleConfig.h"
#include "SteeringAnim.h"
#include "ScriptSettings.hpp"
#include "VehicleData.hpp"
#include "Input/CarControls.hpp"

#include "Util/ScriptUtils.h"
#include "Util/MathExt.h"
#include "Util/MiscEnums.h"
#include "Util/UIUtils.h"

#include "Memory/MemoryPatcher.hpp"
#include "Memory/VehicleExtensions.hpp"
#include "Memory/Offsets.hpp"
#include "Memory/VehicleBone.h"
#include "Memory/Versions.h"

#include <inc/enums.h>
#include <inc/natives.h>
#include <inc/types.h>

#include <MiniPID/MiniPID.h>
#include <fmt/format.h>
#include <algorithm>
#include <cmath>

using VExt = VehicleExtensions;

extern Vehicle g_playerVehicle;
extern Ped g_playerPed;
extern ScriptSettings g_settings;
extern VehicleConfig* g_activeConfig;
extern VehicleData g_vehData;
extern CarControls g_controls;

extern VehiclePeripherals g_peripherals;
extern VehicleGearboxStates g_gearStates;
extern WheelPatchStates g_wheelPatchStates;

namespace {
    MiniPID pid(1.0, 0.0, 0.0);

    // https://forums.gta5-mods.com/topic/14244/how-to-get-a-wheel-address-from-wheel-id
    std::unordered_map<uint8_t, uint8_t> wheelIdReverseLookupMap {
        { 11, 0 }, // 0 - wheel_lf / bike, plane or jet front
        { 12, 1 }, // 1 - wheel_rf
        { 15, 2 }, // 2 - wheel_lm / in 6 wheels trailer, plane or jet is first one on left
        { 16, 3 }, // 3 - wheel_rm / in 6 wheels trailer, plane or jet is first one on right
        { 13, 4 }, // 4 - wheel_lr / bike rear / in 6 wheels trailer, plane or jet is last one on left
        { 14, 5 }, // 5 - wheel_rr / in 6 wheels trailer, plane or jet is last one on right
        { 11, 6 }, // 45 - 6 wheels trailer mid wheel left
        { 13, 7 }, // 45 - 6 wheels trailer mid wheel right
    };

    float lastLongSlip = 0.0f;
}

namespace WheelInput {
    float lastConstantForce = 0.0f;

    // Use alternative throttle - brake - 
    void SetControlADZAlt(eControl control, float value, float adz, bool alt) {
        Controls::SetControlADZ(control, value, adz);
        if (alt) {
            eControl newControl;
            switch (control) {
                case ControlVehicleAccelerate:
                    newControl = (ControlVehicleSubThrottleUp);
                    break;
                case ControlVehicleBrake:
                    newControl = (ControlVehicleSubThrottleDown);
                    break;
                case ControlVehicleMoveLeftRight:
                    newControl = (ControlVehicleSubTurnLeftRight);
                    break;
                default:
                    newControl = (control);
                    break;
            }

            Controls::SetControlADZ(newControl, value, adz);
        }
    }

    float GetFFBConstantForce() {
        return lastConstantForce / 10000.0f;
    }

    void HandlePedalsGround(float wheelThrottleVal, float wheelBrakeVal);
    void HandlePedalsAlt(float wheelThrottleVal, float wheelBrakeVal);

    bool toggledLowBeamsForFlash = false;
}

// Check for "alternative" movement methods for cars.
// Applies to:
//   - Amphibious when wet
//   - Flying when in-air
bool hasAltInputs(Vehicle vehicle) {
    Hash vehicleModel = ENTITY::GET_ENTITY_MODEL(vehicle);

    bool allWheelsOnGround = VEHICLE::IS_VEHICLE_ON_ALL_WHEELS(vehicle);
    float submergeLevel = ENTITY::GET_ENTITY_SUBMERGED_LEVEL(vehicle);
    // 5: Stromberg
    // 6: Amphibious cars / APC
    // 7: Amphibious bike
    int modelType = VExt::GetModelType(vehicle);
    bool isFrog = modelType == 5 || modelType == 6 || modelType == 7;

    float hoverRatio = VExt::GetHoverTransformRatio(vehicle);

    bool altInput;

    // Wet amphibious vehicles
    if (isFrog && submergeLevel > 0.0f) {
        altInput = true;
    }
    // Hovering
    else if (hoverRatio > 0.0f) {
        altInput = true;
    }
    // Everything else
    else {
        altInput = false;
    }

    return altInput;
}

///////////////////////////////////////////////////////////////////////////////
//                   Mod functions: Reverse/Pedal handling
///////////////////////////////////////////////////////////////////////////////

// Forward gear: Throttle accelerates, Brake brakes (exclusive)
// Reverse gear: Throttle reverses, Brake brakes (exclusive)
void WheelInput::HandlePedals(float wheelThrottleVal, float wheelBrakeVal) {
    // No altInput, as only Stromberg needs custom assignments
    
    wheelThrottleVal = pow(wheelThrottleVal, g_settings.Wheel.Throttle.Gamma);
    wheelBrakeVal = pow(wheelBrakeVal, g_settings.Wheel.Brake.Gamma);

    if (VExt::GetModelType(g_playerVehicle) == 5) {
        HandlePedalsAlt(wheelThrottleVal, wheelBrakeVal);
    }
    else {
        HandlePedalsGround(wheelThrottleVal, wheelBrakeVal);
    }
}

void WheelInput::HandlePedalsAlt(float wheelThrottleVal, float wheelBrakeVal) {
    if (wheelThrottleVal > 0.01f) {
        SetControlADZAlt(ControlVehicleAccelerate, wheelThrottleVal, g_settings.Wheel.Throttle.AntiDeadZone, true);
    }
    if (wheelBrakeVal > 0.01f) {
        SetControlADZAlt(ControlVehicleBrake, wheelBrakeVal, g_settings.Wheel.Brake.AntiDeadZone, true);
    }
}

void WheelInput::HandlePedalsGround(float wheelThrottleVal, float wheelBrakeVal) {
    float speedThreshold = 0.5f;
    const float reverseThreshold = 2.0f;

    if (g_vehData.mGearCurr > 0) {
        // Going forward
        if (g_vehData.mVelocity.y >= speedThreshold) {
            //UI::ShowText(0.3, 0.0, 1.0, "We are going forward");
            // Throttle Pedal normal
            if (wheelThrottleVal > 0.01f) {
                Controls::SetControlADZ(ControlVehicleAccelerate, wheelThrottleVal, g_settings.Wheel.Throttle.AntiDeadZone);
            }
            // Brake Pedal normal
            if (wheelBrakeVal > 0.01f) {
                Controls::SetControlADZ(ControlVehicleBrake, wheelBrakeVal, g_settings.Wheel.Brake.AntiDeadZone);
            }
        }

        // Standing still
        if (abs(g_vehData.mVelocity.y) < speedThreshold) {
            //UI::ShowText(0.3, 0.0, 1.0, "We are stopped");
            // Throttle Pedal normal
            if (wheelThrottleVal > 0.01f) {
                Controls::SetControlADZ(ControlVehicleAccelerate, wheelThrottleVal, g_settings.Wheel.Throttle.AntiDeadZone);
            }
            // Brake Pedal conditional
            if (wheelBrakeVal > wheelThrottleVal) {
                //UI::ShowText(0.3, 0.0, 1.0, "We are stopped + just brake lights");
                
                if (wheelBrakeVal > 0.01f) {
                    //VExt::SetThrottleP(g_playerVehicle, 0.1f);
                    VExt::SetBrakeP(g_playerVehicle, 1.0f);
                    VEHICLE::SET_VEHICLE_BRAKE_LIGHTS(g_playerVehicle, true);
                }
            }
            else {
                //UI::ShowText(0.3, 0.0, 1.0, "We are stopped + burnout");
                // Brake Pedal normal
                if (wheelBrakeVal > 0.01f) {
                    Controls::SetControlADZ(ControlVehicleBrake, wheelBrakeVal, g_settings.Wheel.Brake.AntiDeadZone);
                }
            }
        }

        // Rolling back
        if (g_vehData.mVelocity.y <= -speedThreshold) {
            bool brakelights = false;
            // Just brake
            if (wheelThrottleVal <= 0.01f && wheelBrakeVal > 0.01f) {
                //UI::ShowText(0.3, 0.0, 1.0, "We should brake");
                //UI::ShowText(0.3, 0.05, 1.0, ("Brake pressure:" + std::to_string(wheelBrakeVal)));
                Controls::SetControlADZ(ControlVehicleAccelerate, wheelBrakeVal, g_settings.Wheel.Brake.AntiDeadZone);
                VExt::SetThrottleP(g_playerVehicle, 0.1f);
                VExt::SetBrakeP(g_playerVehicle, 1.0f);
                brakelights = true;
            }

            if (!g_gearStates.FakeNeutral && wheelThrottleVal > 0.01f && !g_controls.IsClutchPressed()) {
                //UI::ShowText(0.3, 0.0, 1.0, "We should burnout");
                if (g_controls.BrakeVal < 0.1f) {
                    VEHICLE::SET_VEHICLE_BRAKE_LIGHTS(g_playerVehicle, false);
                }
                for (int i = 0; i < g_vehData.mWheelCount; i++) {
                    if (VExt::IsWheelPowered(g_playerVehicle, i)) {
                        VExt::SetWheelBrakePressure(g_playerVehicle, i, 0.0f);
                        VExt::SetWheelPower(g_playerVehicle, i, 2.0f * VExt::GetDriveForce(g_playerVehicle));
                    }
                    else {
                        float handlingBrakeForce = *reinterpret_cast<float*>(g_vehData.mHandlingPtr + hOffsets.fBrakeForce);
                        float inpBrakeForce = handlingBrakeForce * g_controls.BrakeVal;
                        VExt::SetWheelPower(g_playerVehicle, i, 0.0f);
                        VExt::SetWheelBrakePressure(g_playerVehicle, i, inpBrakeForce);
                    }
                }
                fakeRev();
                VExt::SetThrottle(g_playerVehicle, g_controls.ThrottleVal);
                VExt::SetThrottleP(g_playerVehicle, g_controls.ThrottleVal);
                g_wheelPatchStates.InduceBurnout = true;
            }

            if (wheelThrottleVal > 0.01f && (g_controls.IsClutchPressed() || g_gearStates.FakeNeutral)) {
                if (wheelBrakeVal > 0.01f) {
                    //UI::ShowText(0.3, 0.0, 1.0, "We should rev and brake");
                    //UI::ShowText(0.3, 0.05, 1.0, ("Brake pressure:" + std::to_string(wheelBrakeVal)) );
                    Controls::SetControlADZ(ControlVehicleAccelerate, wheelBrakeVal, g_settings.Wheel.Brake.AntiDeadZone);
                    VExt::SetThrottleP(g_playerVehicle, 0.1f);
                    VExt::SetBrakeP(g_playerVehicle, 1.0f);
                    brakelights = true;
                    fakeRev(false, 0);
                }
                else if (g_controls.ClutchVal > 0.9 || g_gearStates.FakeNeutral) {
                    //UI::ShowText(0.3, 0.0, 1.0, "We should rev and do nothing");
                    VExt::SetThrottleP(g_playerVehicle, wheelThrottleVal);
                    fakeRev(false, 0);
                }
                else {
                    //UI::ShowText(0.3, 0.0, 1.0, "We should rev and apply throttle");
                    Controls::SetControlADZ(ControlVehicleAccelerate, wheelThrottleVal, g_settings.Wheel.Throttle.AntiDeadZone);
                    VExt::SetThrottleP(g_playerVehicle, wheelThrottleVal);
                    fakeRev(false, 0);
                }
            }
            VEHICLE::SET_VEHICLE_BRAKE_LIGHTS(g_playerVehicle, brakelights);
        }
        else {
            g_wheelPatchStates.InduceBurnout = false;
        }
    }

    if (g_vehData.mGearCurr == 0) {
        // Enables reverse lights
        VExt::SetThrottleP(g_playerVehicle, -0.1f);

        // We're reversing
        if (g_vehData.mVelocity.y < -speedThreshold) {
            //UI::ShowText(0.3, 0.0, 1.0, "We are reversing");
            // Throttle Pedal Reverse
            if (wheelThrottleVal > 0.01f) {
                Controls::SetControlADZ(ControlVehicleBrake, wheelThrottleVal, g_settings.Wheel.Throttle.AntiDeadZone);
            }
            // Brake Pedal Reverse
            if (wheelBrakeVal > 0.01f) {
                Controls::SetControlADZ(ControlVehicleAccelerate, wheelBrakeVal, g_settings.Wheel.Brake.AntiDeadZone);
                VExt::SetThrottleP(g_playerVehicle, -wheelBrakeVal);
                VExt::SetBrakeP(g_playerVehicle, wheelBrakeVal);
            }
        }

        // Standing still
        if (g_vehData.mVelocity.y < speedThreshold && g_vehData.mVelocity.y >= -speedThreshold) {
            //UI::ShowText(0.3, 0.0, 1.0, "We are stopped");

            if (wheelThrottleVal > 0.01f) {
                Controls::SetControlADZ(ControlVehicleBrake, wheelThrottleVal, g_settings.Wheel.Throttle.AntiDeadZone);
            }

            if (wheelBrakeVal > 0.01f) {
                VExt::SetThrottleP(g_playerVehicle, -wheelBrakeVal);
                VExt::SetBrakeP(g_playerVehicle, 1.0f);
                VEHICLE::SET_VEHICLE_BRAKE_LIGHTS(g_playerVehicle, true);
            }
        }

        // We're rolling forwards
        if (g_vehData.mVelocity.y > speedThreshold) {
            //UI::ShowText(0.3, 0.0, 1.0, "We are rolling forwards");
            //bool brakelights = false;

            if (g_vehData.mVelocity.y > reverseThreshold) {
                if (!g_controls.IsClutchPressed()) {
                    PAD::ENABLE_CONTROL_ACTION(0, ControlVehicleHandbrake, TRUE);
                    PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehicleHandbrake, 1.0f);
                }
                // Brake Pedal Reverse
                if (wheelBrakeVal > 0.01f) {
                    Controls::SetControlADZ(ControlVehicleBrake, wheelBrakeVal, g_settings.Wheel.Brake.AntiDeadZone);
                    VExt::SetThrottleP(g_playerVehicle, -wheelBrakeVal);
                    VExt::SetBrakeP(g_playerVehicle, wheelBrakeVal);
                }
            }

            //VEHICLE::SET_VEHICLE_BRAKE_LIGHTS(vehicle, brakelights);
        }
    }
}

// Pedals behave like RT/LT
void WheelInput::HandlePedalsArcade(float wheelThrottleVal, float wheelBrakeVal) {
    bool altInput = hasAltInputs(g_playerVehicle);
    wheelThrottleVal = pow(wheelThrottleVal, g_settings.Wheel.Throttle.Gamma);
    wheelBrakeVal = pow(wheelBrakeVal, g_settings.Wheel.Brake.Gamma);

    if (wheelThrottleVal > 0.01f) {
        SetControlADZAlt(ControlVehicleAccelerate, wheelThrottleVal, g_settings.Wheel.Throttle.AntiDeadZone, altInput);
    }
    if (wheelBrakeVal > 0.01f) {
        SetControlADZAlt(ControlVehicleBrake, wheelBrakeVal, g_settings.Wheel.Brake.AntiDeadZone, altInput);
    }
}

void WheelInput::HandlePedalsBicycle(float wheelThrottleVal, float wheelBrakeVal) {
    wheelThrottleVal = pow(wheelThrottleVal, g_settings.Wheel.Throttle.Gamma);
    wheelBrakeVal = pow(wheelBrakeVal, g_settings.Wheel.Brake.Gamma);

    if (wheelThrottleVal > 0.05f) {
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehiclePushbikePedal, wheelThrottleVal);
        if (wheelThrottleVal > 0.85f) {
            PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehiclePushbikeSprint, 1.0f);
        }
    }
    if (wheelBrakeVal > 0.05f) {
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehiclePushbikeFrontBrake, wheelBrakeVal);
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehiclePushbikeRearBrake, wheelBrakeVal);
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehicleBrake, wheelBrakeVal);
    }
    if (g_controls.ButtonIn(CarControls::WheelControlType::Handbrake)) {
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehicleJump, 1.0f);
    }
}

void WheelInput::HandlePedalsSubmarine(float wheelThrottleVal, float wheelBrakeVal) {
    wheelThrottleVal = pow(wheelThrottleVal, g_settings.Wheel.Throttle.Gamma);
    wheelBrakeVal = pow(wheelBrakeVal, g_settings.Wheel.Brake.Gamma);

    if (wheelThrottleVal > 0.01f) {
        Controls::SetControlADZ(ControlVehicleSubThrottleUp, wheelThrottleVal, g_settings.Wheel.Throttle.AntiDeadZone);
    }
    if (wheelBrakeVal > 0.01f) {
        Controls::SetControlADZ(ControlVehicleSubThrottleDown, wheelBrakeVal, g_settings.Wheel.Brake.AntiDeadZone);
    }
}


///////////////////////////////////////////////////////////////////////////////
//                       Mod functions: Buttons
///////////////////////////////////////////////////////////////////////////////

// Set state, and activate them if hazards are off.
void setBlinkers(bool left, bool right) {
    g_peripherals.BlinkerLeft = left;
    g_peripherals.BlinkerRight = right;

    if (!g_peripherals.BlinkerHazard) {
        VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(g_playerVehicle, 0, right);
        VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(g_playerVehicle, 1, left);
    }
}

void checkIndicatorActions() {
    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::IndicatorHazard)) {
        if (!g_peripherals.BlinkerHazard) {
            VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(g_playerVehicle, 0, true);
            VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(g_playerVehicle, 1, true);
            g_peripherals.BlinkerHazard = true;
        }
        else {
            VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(g_playerVehicle, 0, g_peripherals.BlinkerRight);
            VEHICLE::SET_VEHICLE_INDICATOR_LIGHTS(g_playerVehicle, 1, g_peripherals.BlinkerLeft);
            g_peripherals.BlinkerHazard = false;
        }
    }

    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::IndicatorLeft)) {
        if (!g_peripherals.BlinkerLeft) {
            g_peripherals.BlinkerTicks = 1;
            setBlinkers(true, false);
        }
        else {
            g_peripherals.BlinkerTicks = 0;
            setBlinkers(false, false);
        }
    }
    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::IndicatorRight)) {
        if (!g_peripherals.BlinkerRight) {
            g_peripherals.BlinkerTicks = 1;
            setBlinkers(false, true);
        }
        else {
            g_peripherals.BlinkerTicks = 0;
            setBlinkers(false, false);
        }
    }

    float wheelCenterDeviation = (g_controls.SteerVal - 0.5f) / 0.5f;

    if (g_peripherals.BlinkerTicks == 1 && abs(wheelCenterDeviation) > 0.2f) {
        g_peripherals.BlinkerTicks = 2;
    }

    if (g_peripherals.BlinkerTicks == 2 && abs(wheelCenterDeviation) < 0.1f) {
        g_peripherals.BlinkerTicks = 0;
        setBlinkers(false, false);
    }
}

void checkRadioButtons() {
    if (g_controls.ButtonHeld(CarControls::WheelControlType::RadioPrev, 1000) ||
        g_controls.ButtonHeld(CarControls::WheelControlType::RadioNext, 1000)) {
        if (AUDIO::GET_PLAYER_RADIO_STATION_INDEX() != RadioOff) {
            g_peripherals.RadioStationIndex = AUDIO::GET_PLAYER_RADIO_STATION_INDEX();
        }
        AUDIO::SET_VEH_RADIO_STATION(g_playerVehicle, "OFF");
        return;
    }
    if (g_controls.ButtonReleased(CarControls::WheelControlType::RadioNext)) {
        if (AUDIO::GET_PLAYER_RADIO_STATION_INDEX() == RadioOff) {
            AUDIO::SET_RADIO_TO_STATION_INDEX(g_peripherals.RadioStationIndex);
            return;
        }
        AUDIO::SET_RADIO_RETUNE_UP(); // Next radio station
    }
    if (g_controls.ButtonReleased(CarControls::WheelControlType::RadioPrev)) {
        if (AUDIO::GET_PLAYER_RADIO_STATION_INDEX() == RadioOff) {
            AUDIO::SET_RADIO_TO_STATION_INDEX(g_peripherals.RadioStationIndex);
            return;
        }
        AUDIO::SET_RADIO_RETUNE_DOWN(); // Prev radio station
    }
}

void checkCameraButtons() {
    if (g_controls.ButtonIn(CarControls::WheelControlType::LookBack)) {
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehicleLookBehind, 1.0f);
    }

    // who was first?
    if (g_controls.ButtonIn(CarControls::WheelControlType::LookRight) &&
        g_controls.ButtonJustPressed(CarControls::WheelControlType::LookLeft)) {
        g_peripherals.LookBackRShoulder = true;
    }

    if (g_controls.ButtonIn(CarControls::WheelControlType::LookLeft) &&
        g_controls.ButtonIn(CarControls::WheelControlType::LookRight)) {
        CAM::SET_GAMEPLAY_CAM_RELATIVE_HEADING(g_peripherals.LookBackRShoulder ? -180.0f : 180.0f);
    }
    else if (g_controls.ButtonIn(CarControls::WheelControlType::LookLeft)) {
        CAM::SET_GAMEPLAY_CAM_RELATIVE_PITCH(0.0f, 1.0f);
        CAM::SET_GAMEPLAY_CAM_RELATIVE_HEADING(90.0f);
    }
    else if (g_controls.ButtonIn(CarControls::WheelControlType::LookRight)) {
        CAM::SET_GAMEPLAY_CAM_RELATIVE_PITCH(0.0f, 1.0f);
        CAM::SET_GAMEPLAY_CAM_RELATIVE_HEADING(-90.0f);
    }
    if (g_controls.ButtonReleased(CarControls::WheelControlType::LookLeft) && !g_controls.ButtonIn(CarControls::WheelControlType::LookRight) ||
        g_controls.ButtonReleased(CarControls::WheelControlType::LookRight) && !g_controls.ButtonIn(CarControls::WheelControlType::LookLeft)) {
        CAM::SET_GAMEPLAY_CAM_RELATIVE_HEADING(0.0f);
    }
    if (g_controls.ButtonReleased(CarControls::WheelControlType::LookLeft) ||
        g_controls.ButtonReleased(CarControls::WheelControlType::LookRight)) {
        g_peripherals.LookBackRShoulder = false;
    }

    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::Camera)) {
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlNextCamera, 1.0f);
    }
}

void checkVehicleInputButtons() {
    if (g_controls.ButtonIn(CarControls::WheelControlType::Handbrake)) {
        PAD::ENABLE_CONTROL_ACTION(0, ControlVehicleHandbrake, TRUE);
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehicleHandbrake, 1.0f);
    }
    if (g_controls.ButtonIn(CarControls::WheelControlType::Horn)) {
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehicleHorn, 1.0f);
    }
    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::Lights)) {
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehicleHeadlight, 1.0f);
    }

    BOOL areLowBeamsOn = FALSE;
    BOOL areHighBeamsOn = FALSE;
    VEHICLE::GET_VEHICLE_LIGHTS_STATE(g_playerVehicle, &areLowBeamsOn, &areHighBeamsOn);
    bool areLowBeamsOn_ = areLowBeamsOn == TRUE;
    bool areHighBeamsOn_ = areHighBeamsOn == TRUE;

    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::LightsLow)) {
        VEHICLE::SET_VEHICLE_LIGHTS(g_playerVehicle, !areLowBeamsOn_ ? 3 : 4);
    }
    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::LightsHigh)) {
        if (areLowBeamsOn_)
            VEHICLE::SET_VEHICLE_FULLBEAM(g_playerVehicle, !areHighBeamsOn_);
    }

    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::LightsHighFlash)) {
        if (!areLowBeamsOn_) {
            VEHICLE::SET_VEHICLE_LIGHTS(g_playerVehicle, 3);
            WheelInput::toggledLowBeamsForFlash = true;
            auto brokenLights = VExt::GetLightsBroken(g_playerVehicle);
            VExt::SetLightsBroken(g_playerVehicle, (uint32_t)(brokenLights | LeftTailLight | RightTailLight));
        }
        VEHICLE::SET_VEHICLE_FULLBEAM(g_playerVehicle, true);
    }
    if (g_controls.ButtonReleased(CarControls::WheelControlType::LightsHighFlash)) {
        if (WheelInput::toggledLowBeamsForFlash) {
            VEHICLE::SET_VEHICLE_LIGHTS(g_playerVehicle, 4);
            WheelInput::toggledLowBeamsForFlash = false;

            auto brokenLights = VExt::GetLightsBroken(g_playerVehicle);
            VExt::SetLightsBroken(g_playerVehicle, VExt::GetLightsBrokenVisual(g_playerVehicle));
        }
        VEHICLE::SET_VEHICLE_FULLBEAM(g_playerVehicle, false);
    }
}

void WheelInput::CheckButtons() {
    if (FreeformEngine::IsActive()) {
        return;
    }
    if (g_controls.PrevInput != CarControls::Wheel) {
        return;
    }

    checkVehicleInputButtons();
    checkCameraButtons();
    checkRadioButtons();
    checkIndicatorActions();
}

void WheelInput::CheckExtraVehicleButtons() {
    if (FreeformEngine::IsActive()) {
        return;
    }
    if (!g_settings.Wheel.Options.Enable || !g_controls.WheelAvailable()) {
        return;
    }

    const uint64_t now = GetTickCount64();
    auto pulseControl = [&](CarControls::WheelControlType wt, uint64_t& untilTick, const std::initializer_list<int>& ctrls) {
        if (g_controls.ButtonJustPressed(wt)) {
            untilTick = now + 80;
        }
        if (now < untilTick || g_controls.ButtonIn(wt)) {
            for (int c : ctrls) {
                PAD::ENABLE_CONTROL_ACTION(0, static_cast<eControl>(c), TRUE);
                PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, static_cast<eControl>(c), 1.0f);
            }
        }
    };
    auto holdControl = [&](CarControls::WheelControlType wt, const std::initializer_list<int>& ctrls) {
        if (g_controls.ButtonIn(wt)) {
            for (int c : ctrls) {
                PAD::ENABLE_CONTROL_ACTION(0, static_cast<eControl>(c), TRUE);
                PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, static_cast<eControl>(c), 1.0f);
            }
        }
    };

    // Works both on foot and in vehicles (Phone / Interaction / Character Wheel / Expand Radar / Context)
    static uint64_t s_phoneUntil = 0, s_interUntil = 0, s_radarUntil = 0;
    pulseControl(CarControls::WheelControlType::OpenPhone,       s_phoneUntil, { 27 });
    pulseControl(CarControls::WheelControlType::InteractionMenu, s_interUntil, { 244 });
    pulseControl(CarControls::WheelControlType::ExpandRadar,     s_radarUntil, { 20, 48 });
    holdControl(CarControls::WheelControlType::CharacterWheel,   { 19 });
    holdControl(CarControls::WheelControlType::ContextAction,    { 51 });

    if (!Util::VehicleAvailable(g_playerVehicle, g_playerPed)) {
        return;
    }

    // Convertible roof toggle (instant native raise/lower + ControlVehicleRoof fallback)
    static uint64_t s_roofUntil = 0;
    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::VehicleRoof)) {
        if (VEHICLE::IS_VEHICLE_A_CONVERTIBLE(g_playerVehicle, FALSE)) {
            int roofState = VEHICLE::GET_CONVERTIBLE_ROOF_STATE(g_playerVehicle);
            if (roofState == 0) {
                VEHICLE::LOWER_CONVERTIBLE_ROOF(g_playerVehicle, FALSE);
            }
            else if (roofState == 2) {
                VEHICLE::RAISE_CONVERTIBLE_ROOF(g_playerVehicle, FALSE);
            }
        }
        s_roofUntil = now + 80;
    }
    if (now < s_roofUntil || g_controls.ButtonIn(CarControls::WheelControlType::VehicleRoof)) {
        PAD::ENABLE_CONTROL_ACTION(0, ControlVehicleRoof, TRUE);
        PAD::SET_CONTROL_VALUE_NEXT_FRAME(0, ControlVehicleRoof, 1.0f);
    }

    // Emergency siren / lights toggle
    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::VehicleSiren)) {
        VEHICLE::SET_VEHICLE_SIREN(g_playerVehicle, !VEHICLE::IS_VEHICLE_SIREN_ON(g_playerVehicle));
    }

    // Detach trailer
    if (g_controls.ButtonJustPressed(CarControls::WheelControlType::VehicleTrailerDetach)) {
        if (VEHICLE::IS_VEHICLE_ATTACHED_TO_TRAILER(g_playerVehicle)) {
            VEHICLE::DETACH_VEHICLE_FROM_TRAILER(g_playerVehicle);
        }
    }

    // One-shot pulsed vehicle controls (80ms for reliable GTA V frame pickup)
    static uint64_t s_shuffleUntil = 0, s_cinCamUntil = 0, s_nextTrkUntil = 0, s_prevTrkUntil = 0;
    static uint64_t s_paraUntil = 0, s_transUntil = 0, s_wepNextUntil = 0, s_wepPrevUntil = 0, s_mineUntil = 0;
    pulseControl(CarControls::WheelControlType::VehicleShuffleSeat, s_shuffleUntil, { 104 });
    pulseControl(CarControls::WheelControlType::CinematicCamera,    s_cinCamUntil,  { 80 });
    pulseControl(CarControls::WheelControlType::RadioNextTrack,     s_nextTrkUntil, { 83 });
    pulseControl(CarControls::WheelControlType::RadioPrevTrack,     s_prevTrkUntil, { 84 });
    pulseControl(CarControls::WheelControlType::VehicleParachute,   s_paraUntil,    { 353 });
    pulseControl(CarControls::WheelControlType::VehicleTransform,   s_transUntil,   { 357, 354 });
    pulseControl(CarControls::WheelControlType::VehicleWeaponNext,  s_wepNextUntil, { 99 });
    pulseControl(CarControls::WheelControlType::VehicleWeaponPrev,  s_wepPrevUntil, { 100 });
    pulseControl(CarControls::WheelControlType::VehicleDropMine,    s_mineUntil,    { 105, 356 });

    // Hold / continuous vehicle controls
    holdControl(CarControls::WheelControlType::VehicleDuck,           { 73 });
    holdControl(CarControls::WheelControlType::RadioWheel,            { 85 });
    holdControl(CarControls::WheelControlType::VehicleSpecialAbility, { 93, 65, 171 });
    holdControl(CarControls::WheelControlType::VehicleRocketBoost,    { 351, 352 });
    holdControl(CarControls::WheelControlType::VehicleJump,           { 350, 102 });
    holdControl(CarControls::WheelControlType::VehicleHydraulics,     { 337 });
    holdControl(CarControls::WheelControlType::VehiclePitchUp,        { 61, 111, 127 });
    holdControl(CarControls::WheelControlType::VehiclePitchDown,      { 62, 112, 128 });
    holdControl(CarControls::WheelControlType::SubAscend,             { 131 });
    holdControl(CarControls::WheelControlType::SubDescend,            { 132 });
    holdControl(CarControls::WheelControlType::VehicleFire,           { 69, 70 });
    holdControl(CarControls::WheelControlType::VehicleAim,            { 68 });
    holdControl(CarControls::WheelControlType::VehicleMeleeLeft,      { 345, 346 });
    holdControl(CarControls::WheelControlType::VehicleMeleeRight,     { 345, 347 });
}

///////////////////////////////////////////////////////////////////////////////
//                    Wheel input and force feedback
///////////////////////////////////////////////////////////////////////////////

void WheelInput::DoSteering() {
    if (g_controls.PrevInput != CarControls::Wheel)
        return;

    float angleMax = g_settings.Wheel.Steering.AngleMax;
    float steerMult;
    float ffHw, ffVeh;
    if (FreeformEngine::GetActiveSteerLock(ffHw, ffVeh)) {
        angleMax = ffHw;
        steerMult = ffHw / ffVeh;
    }
    else if (g_settings.ConfigActive())
        steerMult = g_settings.Wheel.Steering.AngleMax / g_settings().Steering.Wheel.SoftLock;
    else if (g_vehData.mClass == VehicleClass::Bike || g_vehData.mClass == VehicleClass::Quad ||
             g_vehData.mClass == VehicleClass::Bicycle)
        steerMult = g_settings.Wheel.Steering.AngleMax / g_settings.Wheel.Steering.AngleBike;
    else if (g_vehData.mClass == VehicleClass::Car)
        steerMult = g_settings.Wheel.Steering.AngleMax / g_settings.Wheel.Steering.AngleCar;
    else {
        steerMult = g_settings.Wheel.Steering.AngleMax / g_settings.Wheel.Steering.AngleBoat;
    }

    float steerClamp = deg2rad(angleMax) / steerMult;

    float steerValL = map(g_controls.SteerVal, 0.0f, 0.5f, 1.0f, 0.0f);
    float steerValR = map(g_controls.SteerVal, 0.5f, 1.0f, 0.0f, 1.0f);
    float steerValGammaL = pow(steerValL, g_settings.Wheel.Steering.Gamma);
    float steerValGammaR = pow(steerValR, g_settings.Wheel.Steering.Gamma);
    float steerValGamma = g_controls.SteerVal < 0.5f ? -steerValGammaL : steerValGammaR;
    float effSteer = steerMult * steerValGamma;

    bool altInputs = hasAltInputs(g_playerVehicle);
    bool latestUnsupportedBuild = !MemoryPatcher::SteeringControlAvailable;

    if (latestUnsupportedBuild && g_vehData.mClass == VehicleClass::Car) {
        SetControlADZAlt(ControlVehicleMoveLeftRight,
            std::clamp(effSteer, -1.0f, 1.0f),
            g_settings.Wheel.Steering.AntiDeadZone,
            false);
        return;
    }

    if (g_vehData.mClass == VehicleClass::Car) {
        VExt::SetSteeringInputAngle(g_playerVehicle, -std::clamp(effSteer, -1.0f, 1.0f));

        if (!VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(g_playerVehicle)) {
            float angleOff = -std::clamp(effSteer, -1.0f, 1.0f) * VExt::GetMaxSteeringAngle(g_playerVehicle);
            VExt::SetSteeringAngle(g_playerVehicle, angleOff);
        }

        auto boneIdx = ENTITY::GET_ENTITY_BONE_INDEX_BY_NAME(g_playerVehicle, "steeringwheel");
        if (boneIdx != -1) {
            Vector3 rotAxis{};
            rotAxis.y = 1.0f;
            float rotRad = deg2rad(angleMax) / 2.0f * steerValGamma;

            // clamp
            if (abs(rotRad) > steerClamp / 2.0f) {
                rotRad = std::clamp(rotRad, -steerClamp / 2.0f, steerClamp / 2.0f);
            }

            Vector3 scale { 1.0f, 1.0f, 1.0f };
            if (g_settings.Misc.HideWheelInFPV && CAM::GET_FOLLOW_PED_CAM_VIEW_MODE() == 4) {
                scale.x = 0.0f;
                scale.y = 0.0f;
                scale.z = 0.0f;
            }

            VehicleBones::RotateAxisAbsolute(g_playerVehicle, boneIdx, rotAxis, rotRad);
            VehicleBones::Scale(g_playerVehicle, boneIdx, scale);
            SteeringAnimation::SetRotation(rotRad);
        }
    }
    if (g_vehData.mClass == VehicleClass::Submarine) {
        Controls::SetControlADZ(ControlVehicleSubTurnLeftRight, std::clamp(effSteer, -1.0f, 1.0f),
            g_settings.Wheel.Steering.AntiDeadZone);
    }
    else if (g_vehData.mClass != VehicleClass::Car || altInputs) {
        SetControlADZAlt(ControlVehicleMoveLeftRight, effSteer, g_settings.Wheel.Steering.AntiDeadZone, altInputs);
    }
}

int calculateDamper(float gain, float wheelsOffGroundRatio) {
    // Just to use floats everywhere here
    float damperMax = static_cast<float>(g_settings.Wheel.FFB.DamperMax);
    float damperMin = static_cast<float>(g_settings.Wheel.FFB.DamperMin);
    float damperMinSpeed = static_cast<float>(g_settings.Wheel.FFB.DamperMinSpeed);

    float absVehicleSpeed = abs(ENTITY::GET_ENTITY_SPEED_VECTOR(g_playerVehicle, true).y);
    float damperFactorSpeed = map(absVehicleSpeed, 0.0f, damperMinSpeed, damperMax, damperMin);
    damperFactorSpeed = fmaxf(damperFactorSpeed, damperMin);
    // already clamped on the upper bound by abs(vel) in map()

    float damperForce = damperFactorSpeed;

    damperForce = damperForce * (1.0f - wheelsOffGroundRatio);

    auto tyreGrips = VExt::GetTyreGrips(g_playerVehicle);
    auto wetGrips = VExt::GetWetGrips(g_playerVehicle);

    for (uint32_t i = 0; i < VExt::GetNumWheels(g_playerVehicle); ++i) {
        if (VExt::IsWheelSteered(g_playerVehicle, i)) {
            auto wheelIdMem = VExt::GetWheelIdMem(g_playerVehicle, i);
            auto wheelId = wheelIdReverseLookupMap.find(wheelIdMem);
            if (wheelId != wheelIdReverseLookupMap.end()) {
                bool deflated = VEHICLE::IS_VEHICLE_TYRE_BURST(g_playerVehicle, wheelId->second, false);
                bool completely = VEHICLE::IS_VEHICLE_TYRE_BURST(g_playerVehicle, wheelId->second, true);

                if (deflated) {
                    damperForce *= 0.75f;
                }
                else if (completely) {
                    damperForce *= 0.50f;
                }
            }

            damperForce *= tyreGrips[i];
            damperForce *= wetGrips[i];
        }
    }

    damperForce = std::clamp(damperForce, damperMin, damperMax * 2.0f);

    if (!VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(g_playerVehicle)) {
        damperForce *= 2.0f;
    }

    damperForce *= gain;
    return static_cast<int>(damperForce);
}

int calculateDetail() {
    // Detail feel / suspension compression based
    float compSpeedTotal = 0.0f;
    auto compSpeed = g_vehData.mSuspensionTravelSpeeds;

    // More than 2 wheels! Trikes should be ok, etc.
    if (compSpeed.size() > 2) {
        // left should pull left, right should pull right
        compSpeedTotal = -compSpeed[0] + compSpeed[1];
    }

    return static_cast<int>(1000.0f * g_settings.Wheel.FFB.DetailMult * compSpeedTotal);
}

void calculateSoftLock(int& totalForce, int& damperForce) {
    float steerMult;
    float vehLockDeg;

    float ffHw, ffVeh;
    if (FreeformEngine::GetActiveSteerLock(ffHw, ffVeh) && ffVeh > 1.0f) {
        steerMult = ffHw / ffVeh;
        vehLockDeg = ffVeh;
    }
    else if (g_settings.ConfigActive()) {
        vehLockDeg = g_settings().Steering.Wheel.SoftLock;
        steerMult = g_settings.Wheel.Steering.AngleMax / vehLockDeg;
    }
    else if (g_vehData.mClass == VehicleClass::Bike || g_vehData.mClass == VehicleClass::Quad ||
             g_vehData.mClass == VehicleClass::Bicycle) {
        vehLockDeg = g_settings.Wheel.Steering.AngleBike;
        steerMult = g_settings.Wheel.Steering.AngleMax / vehLockDeg;
    }
    else if (g_vehData.mClass == VehicleClass::Car) {
        vehLockDeg = g_settings.Wheel.Steering.AngleCar;
        steerMult = g_settings.Wheel.Steering.AngleMax / vehLockDeg;
    }
    else {
        vehLockDeg = g_settings.Wheel.Steering.AngleBoat;
        steerMult = g_settings.Wheel.Steering.AngleMax / vehLockDeg;
    }

    if (steerMult <= 1.01f) return;

    float effSteer = steerMult * 2.0f * (g_controls.SteerVal - 0.5f);
    float steerSpeed = g_controls.GetAxisSpeed(CarControls::WheelAxisType::Steer);
    // Ramp to full 100% endstop torque within 8 degrees past the vehicle's max steering angle
    if (effSteer > 1.0f) {
        float overDeg = (effSteer - 1.0f) * (vehLockDeg * 0.5f);
        float ramp = std::clamp(overDeg / 8.0f, 0.0f, 1.0f);
        int wallForce = 4500 + static_cast<int>(5500.0f * ramp);
        totalForce = (std::max)(totalForce, wallForce);
        damperForce = (steerSpeed > 0.0f) ? 10000 : 4000;
    }
    else if (effSteer < -1.0f) {
        float overDeg = (-effSteer - 1.0f) * (vehLockDeg * 0.5f);
        float ramp = std::clamp(overDeg / 8.0f, 0.0f, 1.0f);
        int wallForce = -(4500 + static_cast<int>(5500.0f * ramp));
        totalForce = (std::min)(totalForce, wallForce);
        damperForce = (steerSpeed < 0.0f) ? 10000 : 4000;
    }
}

// Smoothly recenter the physical steering wheel whenever the player enters a vehicle
bool applyEntryWheelRecenter(int& totalForce, int& damperForce) {
    static Vehicle s_lastRecenterVeh = 0;
    static ULONGLONG s_recenterUntilMs = 0;

    ULONGLONG now = GetTickCount64();
    if (g_playerVehicle != s_lastRecenterVeh) {
        s_lastRecenterVeh = g_playerVehicle;
        s_recenterUntilMs = (g_playerVehicle != 0) ? (now + 950ULL) : 0ULL;
    }
    if (s_recenterUntilMs == 0 || now >= s_recenterUntilMs) {
        return false;
    }
    if (ENTITY::GET_ENTITY_SPEED(g_playerVehicle) > 3.0f) {
        s_recenterUntilMs = 0;
        return false;
    }

    float err = (g_controls.SteerVal - 0.5f) * 2.0f;  // -1 (left) .. +1 (right)
    if (std::fabs(err) < 0.025f) {
        s_recenterUntilMs = 0;
        return false;
    }

    totalForce = std::clamp(static_cast<int>(err * 15000.0f), -8000, 8000);
    damperForce = 3500;
    return true;
}

// TODO: Probably move this to some less-wheel related place.
std::vector<WheelInput::SSlipInfo> WheelInput::CalculateSlipInfo() {
    auto loads = VExt::GetWheelLoads(g_playerVehicle);
    auto boneVels = VExt::GetWheelBoneVelocity(g_playerVehicle);
    auto tracVels = VExt::GetWheelTractionVector(g_playerVehicle);

    auto velWorld = ENTITY::GET_ENTITY_VELOCITY(g_playerVehicle);
    auto posWorld = ENTITY::GET_ENTITY_COORDS(g_playerVehicle, 0);

    std::vector<SSlipInfo> slipAngles;

    auto numWheels = VExt::GetNumWheels(g_playerVehicle);

    auto wheelCoords = Util::GetWheelCoords(g_playerVehicle);
    auto wheelOffs = VExt::GetWheelOffsets(g_playerVehicle);

    // Only used for when locked up
    auto wheelAngles = VExt::GetWheelSteeringAngles(g_playerVehicle);
    auto worldVelAbs = ENTITY::GET_ENTITY_SPEED_VECTOR(g_playerVehicle, false);
    auto vehForwardVec = ENTITY::GET_ENTITY_FORWARD_VECTOR(g_playerVehicle);
    float slideAngle = GetAngleBetween(vehForwardVec, worldVelAbs);

    for (uint32_t i = 0; i < numWheels; ++i) {
        Vector3 boneVel = boneVels[i];
        Vector3 tracVel = tracVels[i] * -1.0f;

        // Translate absolute bone velocity to relative velocity
        auto boneVelProjection = posWorld + boneVel;
        auto boneVelRel = ENTITY::GET_OFFSET_FROM_ENTITY_GIVEN_WORLD_COORDS(
            g_playerVehicle, boneVelProjection);

        auto tracVelProjection = posWorld + tracVel;
        auto tracVelRel = ENTITY::GET_OFFSET_FROM_ENTITY_GIVEN_WORLD_COORDS(
            g_playerVehicle, tracVelProjection);

        auto tracVelRelIgnoreZ = tracVelRel;
        tracVelRelIgnoreZ.z = boneVelRel.z;

        float angle;
        if (Length(tracVel) == 0.0f && Length(boneVelRel) > 0.0f) {
            // Locked up: Angle becomes difference between steering and velocity vector
            angle = slideAngle - wheelAngles[i];
            if (g_settings.Debug.DisplayInfo) {
                UI::ShowText(0.35f + 0.1f * (float)i, 0.15f, 0.4f,
                    fmt::format("[{}]Locked up\nAngle: {:.2f}\nSlideAngle: {:.2f}\nWheelAngle: {:.2f}",
                        i,
                        rad2deg(angle),
                        rad2deg(slideAngle),
                        rad2deg(wheelAngles[i])));
            }
        }
        else {
            angle = GetAngleBetween(tracVelRelIgnoreZ, boneVelRel);
            if (g_settings.Debug.DisplayInfo) {
                UI::ShowText(0.35f + 0.1f * (float)i, 0.15f, 0.4f,
                    fmt::format("[{}]Grip\nAngle: {:.2f}",
                        i,
                        rad2deg(angle)));
            }
        }

        if (std::isnan(angle) || Length(velWorld) == 0.0f) {
            boneVel = Vector3();
            boneVelRel = Vector3();
            tracVel = Vector3();
            angle = 0.0f;
        }

        slipAngles.push_back({ angle, loads[i], Length(boneVelRel)});

        if (g_settings.Debug.DisplayInfo) {
            int alpha = 255;
            if (!VExt::IsWheelSteered(g_playerVehicle, i)) {
                alpha = 63;
            }

            Vector3 boneVelProjection2 = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(g_playerVehicle,
                { wheelOffs[i].x + boneVelRel.x, wheelOffs[i].y + boneVelRel.y, wheelOffs[i].z + boneVelRel.z });
            UI::DrawSphere(boneVelProjection2, 0.05f, Util::ColorI{ 255, 255, 255, alpha });
            GRAPHICS::DRAW_LINE(wheelCoords[i],
                boneVelProjection2, 255, 255, 255, alpha);

            Vector3 tracVelProjection2 = ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(g_playerVehicle,
                { wheelOffs[i].x + tracVelRelIgnoreZ.x, wheelOffs[i].y + tracVelRelIgnoreZ.y, wheelOffs[i].z + tracVelRelIgnoreZ.z });
            UI::DrawSphere(tracVelProjection2, 0.05f, Util::ColorI{ 255, 0, 0, alpha });
            GRAPHICS::DRAW_LINE(wheelCoords[i],
                tracVelProjection2, 255, 0, 0, alpha);
        }
    }

    return slipAngles;
}

// The downside of this method based on slip angle, is that high-slip-ratio
// handlings are very weak and need a low FFB.Gamma to ramp up the "early" force with
// "low" steering angles.
float calcSlipRatio(float slip, float slipOpt,
                    float postSlipOptRatio, float postOptSlipMin) {
    float slipRatio = 0.0f;

    // Normalize slip to ratio
    if (abs(slip) <= slipOpt) {
        slipRatio = map(abs(slip), 0.0f, slipOpt, 0.0f, 1.0f);
    }
    else {
        if (abs(slip) <= postSlipOptRatio * slipOpt) {
            slipRatio = map(abs(slip), slipOpt, postSlipOptRatio * slipOpt, 1.0f, postOptSlipMin);
        }
        else {
            slipRatio = postOptSlipMin;
        }
    }   

    float x = slipRatio;

    // rNorm normalizes the response curve for different fTractionCurveLateral values
    // Tested from 5 degrees to 30 degrees
    // Results in similar force at a similar lock (< fTractionCurveLateral).
    float normVal = map(rad2deg(slipOpt),
        g_settings.Wheel.FFB.SlipOptMin, g_settings.Wheel.FFB.SlipOptMax,
        g_settings.Wheel.FFB.SlipOptMinMult, g_settings.Wheel.FFB.SlipOptMaxMult);
    normVal = std::clamp(normVal, g_settings.Wheel.FFB.SlipOptMinMult, g_settings.Wheel.FFB.SlipOptMaxMult);

    float rNorm = g_settings.Wheel.FFB.ResponseCurve * normVal;

    slipRatio = WheelInput::GetProfiledFFBValue(x, rNorm, g_settings.Wheel.FFB.FFBProfile);

    return slipRatio * sgn(slip);
}

int calculateSat() {
    auto numWheels = VExt::GetNumWheels(g_playerVehicle);
    if (numWheels < 1)
        return 0;

    const float postOptSlipRatio = 2.5f;
    const float postOptSlipMin = 0.0f;

    // in radians
    const float latSlipOpt = *(float*)(VExt::GetHandlingPtr(g_playerVehicle) + hOffsets.fTractionCurveLateral);
    const auto comOffset = *(V3F*)(VExt::GetHandlingPtr(g_playerVehicle) + hOffsets.vecCentreOfMass.X);
    // in kg
    const float mass = *(float*)(VExt::GetHandlingPtr(g_playerVehicle) + hOffsets.fMass);

    auto wheelOffsets = VExt::GetWheelOffsets(g_playerVehicle);
    auto wheelVels = VExt::GetTyreSpeeds(g_playerVehicle);
    auto wheelSteeringMults = VExt::GetWheelSteeringMultipliers(g_playerVehicle);

    auto satValues = WheelInput::CalculateSlipInfo();
    const float weightWheelAvg = mass / (float)satValues.size();

    uint32_t numSteeredWheelsTotal = 0;
    for (uint32_t i = 0; i < satValues.size(); ++i) {
        if (VExt::IsWheelSteered(g_playerVehicle, i)) {
            numSteeredWheelsTotal++;
        }
    }

    float longSlip = 0.0f;
    float slipRatio = 0.0f;
    float steeredWheelsDiv = 0.0f;
    float steeredAxleWeight = 0.0f;
    float maxSteeredWheelWeight = 0.0f;

    auto tyreGrips = VExt::GetTyreGrips(g_playerVehicle);
    auto wetGrips = VExt::GetWetGrips(g_playerVehicle);

    auto calculateSlip = [&](uint32_t i) {
        float thisSlipRatio = calcSlipRatio(satValues[i].Angle, latSlipOpt, postOptSlipRatio, postOptSlipMin);

        auto wheelIdMem = VExt::GetWheelIdMem(g_playerVehicle, i);
        auto wheelId = wheelIdReverseLookupMap.find(wheelIdMem);
        if (wheelId != wheelIdReverseLookupMap.end()) {
            bool deflated = VEHICLE::IS_VEHICLE_TYRE_BURST(g_playerVehicle, wheelId->second, false);
            bool completely = VEHICLE::IS_VEHICLE_TYRE_BURST(g_playerVehicle, wheelId->second, true);

            if (deflated) {
                thisSlipRatio *= 0.25f;
            }
            else if (completely) {
                thisSlipRatio *= 0.10f;
            }
        }

        thisSlipRatio *= tyreGrips[i];
        thisSlipRatio *= wetGrips[i];

        slipRatio += thisSlipRatio;

        // std::max to keep thisLongSlip >= 1
        float thisLongSlip;
        if (wheelVels[i] >= satValues[i].VelocityAmplitude) {
            thisLongSlip = wheelVels[i] / std::max(1.0f, satValues[i].VelocityAmplitude);
        }
        else {
            thisLongSlip = satValues[i].VelocityAmplitude / std::max(1.0f, wheelVels[i]);
        }
        longSlip += thisLongSlip;
        steeredAxleWeight += satValues[i].Weight;

        if (satValues[i].Weight > maxSteeredWheelWeight)
            maxSteeredWheelWeight = satValues[i].Weight;

        steeredWheelsDiv += 1.0f;
        if (g_settings.Debug.DisplayInfo) {
            UI::ShowText(0.0f + static_cast<float>(i) * 0.075f, 0.75f, 0.3f,
                fmt::format("[{}]Angle: {:.2f}\nSlipRatio:{:.2f}\nLongSlip: {:.2f}\n{}/{}",
                    i, rad2deg(satValues[i].Angle),
                    thisSlipRatio,
                    thisLongSlip,
                    wheelIdMem, wheelId != wheelIdReverseLookupMap.end() ?
                                    fmt::format("{}", wheelId->second) : "N/A"));
        }
    };

    // Bikes have the front wheel index 1 instead of 0
    if (numWheels == 2) {
        calculateSlip(1);
    }
    // E.g. Chimera has 1 steered wheel (and is a quad)
    else if (numSteeredWheelsTotal == 1) {
        calculateSlip(0);
    }
    // Assume 2 front steered wheels for all other vehicles
    // Even 4+-wheel or rear-wheel steered vehicles
    else {
        calculateSlip(0);
        calculateSlip(1);
    }

    slipRatio /= steeredWheelsDiv;
    longSlip /= steeredWheelsDiv;
    longSlip = std::clamp(longSlip, 1.0f, 10.0f);

    // Don't allow force to decrease too fast.
    if (longSlip > lastLongSlip) {
        // Drop rate 1.0 responds quickly but smoothens GTA's ABS jerks
        // 10.0 is too fast
        // 0.1 is too slow, feel nearly nothing and takes too long to respond to lockups.
        longSlip = lerp(lastLongSlip, longSlip, 1.0f * MISC::GET_FRAME_TIME());
    }

    lastLongSlip = longSlip;

    float longSlipMult = map(longSlip, 1.0f, 2.0f, 1.0f, 0.0f);
    longSlipMult = std::clamp(longSlipMult, 0.2f, 1.0f);

    // longSlip gets unstable under ~5 km/h, so dampen it.
    float mappedSpeed = map(ENTITY::GET_ENTITY_SPEED(g_playerVehicle), 0.5f, 2.0f, 0.0f, 1.0f);
    float velFac = std::clamp(mappedSpeed, 0.0f, 1.0f);

    // Heavier under braking, lighter under no braking, zero when airborne. 1 when stopped, but this defaults to 0 which is also fine.

    float frontAxleOffset = -1.0f;
    float rearAxleOffset = 1.0f;

    // Bikes
    if (numWheels == 2) {
        frontAxleOffset = wheelOffsets[1].y;
        rearAxleOffset = wheelOffsets[0].y;
    }
    // The rest
    else {
        frontAxleOffset = wheelOffsets[0].y;
        rearAxleOffset = wheelOffsets[numWheels-1].y;
    }
    float wheelbase = frontAxleOffset - rearAxleOffset;

    // front bias - except for bikes but we stealthily swapped it anyway.
    float comBiasFront = map(comOffset.y, rearAxleOffset, frontAxleOffset, 0.0f, 1.0f);

    float frontAxleDesignWeight = mass * comBiasFront;
    float frontWheelDesignWeight = frontAxleDesignWeight * 0.5f;
    float weightTransferFactor = maxSteeredWheelWeight / frontWheelDesignWeight;
    
    if (weightTransferFactor < 1.0f) {
        weightTransferFactor = pow(weightTransferFactor, 2.5f);
    }

    float satForce = 
        g_settings.Wheel.FFB.SATAmpMult *
        g_settings().Steering.Wheel.SATMult * 
        10000.0f * slipRatio * velFac * weightTransferFactor * longSlipMult;

    if (g_settings.Wheel.FFB.LUTFile.empty()) {
        float adf = static_cast<float>(g_settings.Wheel.FFB.AntiDeadForce);
        if (satForce > 0.0f) {
            satForce = map(satForce, 0.0f, 10000.0f, adf, 10000.0f);
        }
        if (satForce < 0.0f) {
            satForce = map(satForce, -10000.0f, -0.0f, -10000.0f, -adf);
        }
    }

    return static_cast<int>(satForce);
}

int calculateSatNonWheel(int defaultGain, float steeringAngle) {
    float speed = ENTITY::GET_ENTITY_SPEED(g_playerVehicle);

    const float maxSpeed = g_settings.Wheel.FFB.MaxSpeed;
    // gamma: should be < 1 for tapering off force when reaching maxSpeed
    //float spdMap = pow(std::min(speed, maxSpeed) / maxSpeed, g_settings.Wheel.FFB.Gamma) * maxSpeed / 2.0f;
    float spdMap = pow(std::min(speed, maxSpeed * 2.0f) / (maxSpeed * 2.0f), g_settings.Wheel.FFB.Gamma) * maxSpeed;
    float spdRatio = spdMap / speed;

    if (speed == 0.0f)
        spdRatio = 1.0f;

    Vector3 speedVector = ENTITY::GET_ENTITY_SPEED_VECTOR(g_playerVehicle, true);
    Vector3 speedVectorMapped = speedVector;
    speedVectorMapped.x = speedVector.x * (spdRatio);
    Vector3 rotVector = ENTITY::GET_ENTITY_ROTATION_VELOCITY(g_playerVehicle);
    Vector3 rotRelative{
        speed * -sin(rotVector.z),
        speed * cos(rotVector.z),
        0,
    };

    Vector3 expectedVectorMapped{
        spdMap * -sin(steeringAngle / g_settings().Steering.Wheel.SteeringMult),
        spdMap * cos(steeringAngle / g_settings().Steering.Wheel.SteeringMult),
        0,
    };

    Vector3 expectedVector{
        speed * -sin(steeringAngle / g_settings().Steering.Wheel.SteeringMult),
        speed * cos(steeringAngle / g_settings().Steering.Wheel.SteeringMult),
        0,
    };

    float error = static_cast<float>(pid.getOutput(
        expectedVectorMapped.x,
        static_cast<double>(speedVectorMapped.x) * g_settings.Wheel.FFB.SATFactor));

    float satForce = g_settings.Wheel.FFB.SATAmpMult * static_cast<float>(defaultGain) * -error;

    if (g_settings.Wheel.FFB.LUTFile.empty()) {
        float adf = static_cast<float>(g_settings.Wheel.FFB.AntiDeadForce);
        if (satForce > 0.0f) {
            satForce = map(satForce, 0.0f, 10000.0f, adf, 10000.0f);
        }
        if (satForce < 0.0f) {
            satForce = map(satForce, -10000.0f, -0.0f, -10000.0f, -adf);
        }
    }

    if (Math::Near(speed, 0.0f, 0.1f)) {
        satForce *= speed;
    }
    return static_cast<int>(satForce);
}

float getFloatingSteeredWheelsRatio(Vehicle v) {
    auto suspensionStates = g_vehData.mWheelsOnGround;

    float wheelsOffGroundRatio = 0.0f;
    float wheelsInAir = 0.0f;
    float wheelsSteered = 0.0f;

    for (int i = 0; i < g_vehData.mWheelCount; i++) {
        if (VExt::IsWheelSteered(v, i)) {
            wheelsSteered += 1.0f;
            if (suspensionStates[i] == false) {
                wheelsInAir += 1.0f;
            }
        }
    }
    if (wheelsSteered != 0.0f) {
        wheelsOffGroundRatio = wheelsInAir / wheelsSteered;
    }
    return wheelsOffGroundRatio;
}

void GetVehicleFFBConfig(VehicleClass cls, bool& enabled, float& intensity) {
    const auto& v = g_settings.Wheel.FFB.Vehicles;
    switch (cls) {
        case VehicleClass::Car:
            enabled = v.Car.Enable;
            intensity = v.Car.Intensity;
            break;
        case VehicleClass::Bike:
            enabled = v.Motorcycle.Enable;
            intensity = v.Motorcycle.Intensity;
            break;
        case VehicleClass::Quad:
            enabled = v.Quad.Enable;
            intensity = v.Quad.Intensity;
            break;
        case VehicleClass::Boat:
            enabled = v.Boat.Enable;
            intensity = v.Boat.Intensity;
            break;
        case VehicleClass::Bicycle:
            enabled = v.Bicycle.Enable;
            intensity = v.Bicycle.Intensity;
            break;
        case VehicleClass::Plane:
            enabled = v.Plane.Enable;
            intensity = v.Plane.Intensity;
            break;
        case VehicleClass::Heli:
            enabled = v.Helicopter.Enable;
            intensity = v.Helicopter.Intensity;
            break;
        default:
            enabled = false;
            intensity = 0.0f;
            break;
    }
    intensity = std::clamp(intensity, 0.0f, 2.0f);
}

FreeformEngine::FreeformFfbProfile ResolveActiveFfbProfile(VehicleClass fallbackCls) {
    FreeformEngine::FreeformFfbProfile prof{};
    if (FreeformEngine::GetActiveFfbProfile(prof)) {
        return prof;
    }
    GetVehicleFFBConfig(fallbackCls, prof.enabled, prof.intensity);
    return prof;
}

void WheelInput::StopFFB() {
    lastConstantForce = 0.0f;
    g_controls.PlayFFBDynamics(0, 0);
    g_controls.PlayFFBCollision(0);
}

void WheelInput::PlayFFBGround() {
    if (!g_settings.Wheel.FFB.Enable ||
        g_controls.PrevInput != CarControls::Wheel) {
        return;
    }

    const auto ffb = ResolveActiveFfbProfile(g_vehData.mClass);
    const float vehInt = ffb.intensity;
    if (!ffb.enabled || vehInt <= 0.001f) {
        int recTotal = 0, recDamper = 0;
        if (!applyEntryWheelRecenter(recTotal, recDamper)) {
            calculateSoftLock(recTotal, recDamper);
        }
        g_controls.PlayFFBDynamics(std::clamp(recTotal, -10000, 10000), std::clamp(recDamper, -10000, 10000));
        return;
    }

    if (g_settings.Wheel.Options.LogiLEDs) {
        g_controls.PlayLEDs(g_vehData.mRPM, 0.45f, 0.95f);
    }

    const float tSec = static_cast<float>(GetTickCount64() % 1000000ULL) * 0.001f;
    const float speed = ENTITY::GET_ENTITY_SPEED(g_playerVehicle);
    const bool engineOn = VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(g_playerVehicle) != 0;
    float wheelsOffGroundRatio = getFloatingSteeredWheelsRatio(g_playerVehicle);

    int detailForce = static_cast<int>(
        std::clamp(calculateDetail(), -g_settings.Wheel.FFB.DetailLim, g_settings.Wheel.FFB.DetailLim) * ffb.detail);
    int satForce = static_cast<int>(calculateSat() * ffb.grip);
    int damperForce = static_cast<int>(calculateDamper(50.0f, wheelsOffGroundRatio) * ffb.damper);

    if (hasAltInputs(g_playerVehicle)) {
        detailForce /= 10;
        satForce /= 5;
        damperForce = static_cast<int>(g_settings.Wheel.FFB.DamperMin * ffb.damper);
    }

    // 1. Tire Skidding & Loss-of-Traction Vibration (lateral slide + wheelspin + brake lockup)
    float skidRatio = 0.0f;
    if (wheelsOffGroundRatio < 0.95f) {
        float latSlip = (speed > 2.2f) ? std::clamp((std::abs(g_vehData.mVelocity.x) - 0.8f) / (std::max)(3.0f, std::abs(g_vehData.mVelocity.y)), 0.0f, 1.0f) : 0.0f;
        float spinSlip = 0.0f;
        for (size_t i = 0; i < g_vehData.mWheelTyreSpeeds.size(); ++i) {
            if (i < g_vehData.mWheelsOnGround.size() && !g_vehData.mWheelsOnGround[i]) continue;
            float diff = std::abs(g_vehData.mWheelTyreSpeeds[i]) - speed;
            if (diff > 3.5f) spinSlip = (std::max)(spinSlip, std::clamp((diff - 3.5f) / 14.0f, 0.0f, 1.0f));
            if (i < g_vehData.mWheelsLockedUp.size() && g_vehData.mWheelsLockedUp[i] && speed > 2.0f) {
                spinSlip = (std::max)(spinSlip, 0.85f);
            }
        }
        skidRatio = (std::max)(latSlip, spinSlip);
    }
    int skidVib = (skidRatio > 0.02f && ffb.skid > 0.001f)
        ? static_cast<int>(std::sin(tSec * 165.0f) * 1650.0f * skidRatio * ffb.skid)
        : 0;

    // 2. Engine Idling Thrum (strongest when stationary, fades out smoothly by 5 m/s)
    float idleFade = engineOn ? std::clamp(1.0f - (speed / 5.0f), 0.0f, 1.0f) : 0.0f;
    int idleVib = (idleFade > 0.01f && ffb.idle > 0.001f)
        ? static_cast<int>(std::sin(tSec * 102.0f) * 340.0f * idleFade * ffb.idle)
        : 0;

    // 3. Engine Revving Harmonic (scales with RPM^2)
    float rpm = std::clamp(g_vehData.mRPM, 0.0f, 1.0f);
    int revVib = (engineOn && rpm > 0.22f && ffb.rev > 0.001f)
        ? static_cast<int>(std::sin(tSec * (210.0f + rpm * 210.0f)) * 520.0f * (rpm * rpm) * ffb.rev)
        : 0;

    // 4. Gear-Shift Torque Kick & Rev-Limiter Bounce
    static Vehicle s_prevShiftVeh = 0;
    static uint8_t s_prevGear = 1;
    int limiterVib = 0;
    if (engineOn && ffb.shiftKick > 0.001f) {
        if (s_prevShiftVeh == g_playerVehicle && g_vehData.mGearCurr != s_prevGear && speed > 1.8f) {
            int kick = static_cast<int>((1800.0f + 2400.0f * g_controls.ThrottleVal) * ffb.shiftKick * vehInt);
            g_controls.PlayFFBCollision(std::clamp(kick, 0, 10000));
        }
        if (rpm >= 0.98f && g_controls.ThrottleVal > 0.35f) {
            limiterVib = static_cast<int>(std::sin(tSec * 330.0f) * 1200.0f * ffb.shiftKick);
        }
    }
    s_prevShiftVeh = g_playerVehicle;
    s_prevGear = g_vehData.mGearCurr;

    int totalForce = static_cast<int>(
        static_cast<float>(satForce + detailForce + skidVib + idleVib + revVib + limiterVib) * vehInt);
    damperForce = static_cast<int>(static_cast<float>(damperForce) * vehInt);
    // Apply entry recenter or physical soft-lock endstop AFTER intensity scaling
    if (!applyEntryWheelRecenter(totalForce, damperForce)) {
        calculateSoftLock(totalForce, damperForce);
    }

    lastConstantForce = static_cast<float>(totalForce);
    g_controls.PlayFFBDynamics(std::clamp(totalForce, -10000, 10000), std::clamp(damperForce, -10000, 10000));

    const float minGforce = 4.5f;
    const float maxGforce = 45.0f;
    const float minForce = 500.0f;
    const float maxForce = 10000.0f;
    float gX = std::abs(g_vehData.mAcceleration.x) / 9.81f;
    float gY = std::abs(g_vehData.mAcceleration.y) / 9.81f;
    float gForce = (std::max)(gX, gY);
    bool collision = gForce > minGforce && ffb.crash > 0.001f;
    int res = static_cast<int>(map(gForce, minGforce, maxGforce, minForce, maxForce) *
                               g_settings.Wheel.FFB.CollisionMult * ffb.crash * vehInt);
    if (collision) {
        g_controls.PlayFFBCollision(std::clamp(res, -10000, 10000));
    }

    if (g_settings.Debug.DisplayInfo) {
        UI::ShowText(0.85, 0.250, 0.4, "Ground FFB");
        UI::ShowText(0.85, 0.275, 0.4, fmt::format("{}FFBSat:\t\t{}~w~", abs(satForce) > 10000 ? "~r~" : "~w~", satForce), 4);
        UI::ShowText(0.85, 0.300, 0.4, fmt::format("{}FFBFin:\t\t{}~w~", abs(totalForce) > 10000 ? "~r~" : "~w~", totalForce), 4);
        UI::ShowText(0.85, 0.325, 0.4, fmt::format("Damper:\t\t{}", damperForce), 4);
        UI::ShowText(0.85, 0.350, 0.4, fmt::format("Detail:\t\t{}", detailForce), 4);
    }
}

void WheelInput::PlayFFBWater() {
    if (!g_settings.Wheel.FFB.Enable || !g_controls.WheelAvailable()) {
        return;
    }

    const bool isSub = (g_vehData.mClass == VehicleClass::Submarine) ||
                       (VEHICLE::IS_VEHICLE_IN_SUBMARINE_MODE(g_playerVehicle) != FALSE);
    const auto ffb = ResolveActiveFfbProfile(isSub ? VehicleClass::Submarine : VehicleClass::Boat);
    const float vehInt = ffb.intensity;
    const float tSec = static_cast<float>(GetTickCount64() % 1000000ULL) * 0.001f;

    // Underwater vehicles (Submarines + Stromberg/Toreador in submarine mode):
    // Default FFB is water breaching + hull impacts + subtle thruster rumble (optional drag via ffb.grip).
    if (isSub) {
        static Vehicle s_prevSubVeh = 0;
        static float s_prevSubLvl = 0.0f;
        static ULONGLONG s_lastBreachMs = 0;

        float subLvl = ENTITY::GET_ENTITY_SUBMERGED_LEVEL(g_playerVehicle);
        ULONGLONG now = GetTickCount64();
        Vector3 vel = ENTITY::GET_ENTITY_VELOCITY(g_playerVehicle);
        Vector3 rotVel = ENTITY::GET_ENTITY_ROTATION_VELOCITY(g_playerVehicle);
        float speed = ENTITY::GET_ENTITY_SPEED(g_playerVehicle);

        int subForce = 0;
        int subDamper = 0;
        if (ffb.enabled && vehInt > 0.001f) {
            if (ffb.grip > 0.001f && subLvl > 0.15f) {
                subForce += static_cast<int>(calculateSatNonWheel(550, rotVel.z) * ffb.grip * vehInt);
            }
            if (ffb.rev > 0.001f && speed > 1.5f) {
                float thrustFactor = std::clamp(speed / 18.0f, 0.0f, 1.0f);
                subForce += static_cast<int>(std::sin(tSec * 145.0f) * 320.0f * thrustFactor * ffb.rev * vehInt);
            }
            if (ffb.damper > 0.001f) {
                subDamper = static_cast<int>(calculateDamper(35.0f, 0.35f) * ffb.damper * vehInt);
            }
        }

        applyEntryWheelRecenter(subForce, subDamper);
        lastConstantForce = static_cast<float>(subForce);
        g_controls.PlayFFBDynamics(std::clamp(subForce, -10000, 10000), std::clamp(subDamper, -10000, 10000));

        if (ffb.enabled && vehInt > 0.001f) {
            if (ffb.detail > 0.001f && s_prevSubVeh == g_playerVehicle && (now - s_lastBreachMs > 450ULL)) {
                bool crossedSurface = (s_prevSubLvl >= 0.45f && subLvl < 0.45f) ||
                                      (s_prevSubLvl <= 0.45f && subLvl > 0.45f);
                if (crossedSurface && (std::fabs(vel.z) > 1.2f || std::fabs(subLvl - s_prevSubLvl) > 0.18f)) {
                    s_lastBreachMs = now;
                    int splash = static_cast<int>(std::clamp(2800.0f + speed * 320.0f, 2800.0f, 9500.0f) * ffb.detail * vehInt);
                    g_controls.PlayFFBCollision(std::clamp(splash, -10000, 10000));
                }
            }
            if (ffb.crash > 0.001f) {
                float gX = std::abs(g_vehData.mAcceleration.x) / 9.81f;
                float gY = std::abs(g_vehData.mAcceleration.y) / 9.81f;
                float gZ = std::abs(g_vehData.mAcceleration.z) / 9.81f;
                float gImpact = (std::max)(gX, (std::max)(gY, gZ));
                if (gImpact > 3.5f) {
                    int col = static_cast<int>(map(gImpact, 3.5f, 35.0f, 600.0f, 10000.0f) *
                                               g_settings.Wheel.FFB.CollisionMult * ffb.crash * vehInt);
                    g_controls.PlayFFBCollision(std::clamp(col, -10000, 10000));
                }
            }
        }
        s_prevSubVeh = g_playerVehicle;
        s_prevSubLvl = subLvl;
        return;
    }

    if (g_controls.PrevInput != CarControls::Wheel) {
        return;
    }

    if (!ffb.enabled || vehInt <= 0.001f) {
        int recTotal = 0, recDamper = 0;
        if (!applyEntryWheelRecenter(recTotal, recDamper)) {
            calculateSoftLock(recTotal, recDamper);
        }
        g_controls.PlayFFBDynamics(std::clamp(recTotal, -10000, 10000), std::clamp(recDamper, -10000, 10000));
        return;
    }

    if (g_settings.Wheel.Options.LogiLEDs) {
        g_controls.PlayLEDs(g_vehData.mRPM, 0.45f, 0.95f);
    }

    float subLevel = ENTITY::GET_ENTITY_SUBMERGED_LEVEL(g_playerVehicle);
    bool isInWater = subLevel > 0.06f;
    float speed = ENTITY::GET_ENTITY_SPEED(g_playerVehicle);
    Vector3 rotVel = ENTITY::GET_ENTITY_ROTATION_VELOCITY(g_playerVehicle);
    bool engineOn = VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(g_playerVehicle) != 0;

    int damperForce = static_cast<int>(calculateDamper(50.0f, isInWater ? 0.25f : 1.0f) * ffb.damper);
    int satForce = isInWater
        ? static_cast<int>(calculateSatNonWheel(750, rotVel.z) * ffb.grip)
        : 0;

    // Waves Lapping & Hull Chop (gentle water swell at rest + speed-modulated wave chop when skimming)
    int waveForce = 0;
    if (isInWater && ffb.detail > 0.001f) {
        float swell = std::sin(tSec * 8.2f) * 380.0f + std::sin(tSec * 13.5f) * 210.0f;
        float chopFactor = std::clamp(speed / 16.0f, 0.0f, 1.4f);
        float hullChop = (std::sin(tSec * (32.0f + speed * 1.4f)) * 780.0f * chopFactor) +
                         (-rotVel.y * 950.0f + rotVel.x * 520.0f);
        waveForce = static_cast<int>((swell + hullChop) * ffb.detail);
    }

    // Marine Engine Idle & Throttle Rumble
    float rpm = std::clamp(g_vehData.mRPM, 0.0f, 1.0f);
    int idleVib = (engineOn && ffb.idle > 0.001f)
        ? static_cast<int>(std::sin(tSec * 96.0f) * 310.0f * std::clamp(1.0f - speed / 6.0f, 0.15f, 1.0f) * ffb.idle)
        : 0;
    int revVib = (engineOn && ffb.rev > 0.001f)
        ? static_cast<int>(std::sin(tSec * (185.0f + rpm * 165.0f)) * 480.0f * (rpm * rpm) * ffb.rev)
        : 0;

    int totalForce = static_cast<int>(static_cast<float>(satForce + waveForce + idleVib + revVib) * vehInt);
    damperForce = static_cast<int>(static_cast<float>(damperForce) * vehInt);
    if (!applyEntryWheelRecenter(totalForce, damperForce)) {
        calculateSoftLock(totalForce, damperForce);
    }
    lastConstantForce = static_cast<float>(totalForce);
    g_controls.PlayFFBDynamics(std::clamp(totalForce, -10000, 10000), std::clamp(damperForce, -10000, 10000));

    // Wake slam (jumping waves and slamming back onto water) & crash impacts
    if (ffb.crash > 0.001f) {
        float gY = std::abs(g_vehData.mAcceleration.y) / 9.81f;
        float gZ = std::abs(g_vehData.mAcceleration.z) / 9.81f;
        float gImpact = (std::max)(gY, gZ * 0.85f);
        if (gImpact > 3.2f) {
            int col = static_cast<int>(map(gImpact, 3.2f, 32.0f, 550.0f, 10000.0f) *
                                       g_settings.Wheel.FFB.CollisionMult * ffb.crash * vehInt);
            g_controls.PlayFFBCollision(std::clamp(col, -10000, 10000));
        }
    }
}

void WheelInput::PlayFFBAir() {
    if (!g_settings.Wheel.FFB.Enable || !g_controls.WheelAvailable()) {
        return;
    }

    const bool isHoverCar = (VExt::GetHoverTransformRatio(g_playerVehicle) >= 0.5f);
    const auto ffb = ResolveActiveFfbProfile(isHoverCar ? VehicleClass::Plane : g_vehData.mClass);
    const float vehInt = ffb.intensity;
    if (!ffb.enabled || vehInt <= 0.001f) {
        int recTotal = 0, recDamper = 0;
        applyEntryWheelRecenter(recTotal, recDamper);
        g_controls.PlayFFBDynamics(std::clamp(recTotal, -10000, 10000), std::clamp(recDamper, -10000, 10000));
        return;
    }

    const float tSec = static_cast<float>(GetTickCount64() % 1000000ULL) * 0.001f;
    float speed = ENTITY::GET_ENTITY_SPEED(g_playerVehicle);
    Vector3 rotVel = ENTITY::GET_ENTITY_ROTATION_VELOCITY(g_playerVehicle);
    bool engineOn = VEHICLE::GET_IS_VEHICLE_ENGINE_RUNNING(g_playerVehicle) != 0;
    float rpm = std::clamp(g_vehData.mRPM, 0.0f, 1.0f);

    float forceF = 0.0f;
    float damperF = 0.0f;

    // Flying cars (Deluxo / Oppressor Mk II) and Planes use Jet aerodynamic FFB
    if (g_vehData.mClass == VehicleClass::Plane || isHoverCar) {
        float aeroForce = (-rotVel.y * 2200.0f - rotVel.z * 1200.0f) * g_settings.Wheel.FFB.SATAmpMult * ffb.grip;
        int runwayDetail = 0;
        if (!isHoverCar && g_vehData.mSuspensionTravelSpeeds.size() > 2 && VEHICLE::IS_VEHICLE_ON_ALL_WHEELS(g_playerVehicle)) {
            runwayDetail = static_cast<int>(
                std::clamp(calculateDetail(), -g_settings.Wheel.FFB.DetailLim, g_settings.Wheel.FFB.DetailLim) * ffb.detail);
        }
        // High-G / turbulence airframe buffeting (ffb.skid) + jet turbine hum (ffb.rev)
        float turnRate = std::abs(rotVel.x) + std::abs(rotVel.y);
        float buffet = (speed > 18.0f && ffb.skid > 0.001f)
            ? std::sin(tSec * 128.0f) * std::clamp(turnRate * 420.0f + (speed - 18.0f) * 6.5f, 0.0f, 1400.0f) * ffb.skid
            : 0.0f;
        float jetHum = (engineOn && ffb.rev > 0.001f)
            ? std::sin(tSec * (240.0f + rpm * 140.0f)) * (220.0f + rpm * 380.0f) * ffb.rev
            : 0.0f;
        forceF = aeroForce + static_cast<float>(runwayDetail) + buffet + jetHum;
        damperF = (static_cast<float>(g_settings.Wheel.FFB.DamperMin) + (std::min)(speed, 80.0f) * 0.5f) * 35.0f * ffb.damper;
    }
    else {
        float rotorVib = (engineOn && ffb.rev > 0.001f)
            ? std::sin(static_cast<float>(MISC::GET_GAME_TIMER()) * 0.045f) * (650.0f + rpm * 1100.0f) * ffb.rev
            : 0.0f;
        float cyclicForce = (-rotVel.y * 1600.0f - rotVel.z * 900.0f) * g_settings.Wheel.FFB.SATAmpMult * ffb.grip;
        float windBuffet = (speed > 12.0f && ffb.skid > 0.001f)
            ? std::sin(tSec * 78.0f) * std::clamp((speed - 12.0f) * 14.0f, 0.0f, 750.0f) * ffb.skid
            : 0.0f;
        forceF = rotorVib + cyclicForce + windBuffet;
        damperF = static_cast<float>(g_settings.Wheel.FFB.DamperMin) * 40.0f * ffb.damper;
    }

    int totalForce = std::clamp(static_cast<int>(forceF * vehInt), -10000, 10000);
    int damperForce = std::clamp(static_cast<int>(damperF * vehInt), -10000, 10000);
    applyEntryWheelRecenter(totalForce, damperForce);
    lastConstantForce = static_cast<float>(totalForce);
    g_controls.PlayFFBDynamics(std::clamp(totalForce, -10000, 10000), std::clamp(damperForce, -10000, 10000));

    if (ffb.crash > 0.001f) {
        float gY = std::abs(g_vehData.mAcceleration.y) / 9.81f;
        float gZ = std::abs(g_vehData.mAcceleration.z) / 9.81f;
        float gImpact = (std::max)(gY, gZ);
        if (gImpact > 4.0f) {
            int col = static_cast<int>(map(gImpact, 4.0f, 35.0f, 500.0f, 10000.0f) *
                                       g_settings.Wheel.FFB.CollisionMult * ffb.crash * vehInt);
            g_controls.PlayFFBCollision(std::clamp(col, -10000, 10000));
        }
    }
}

void WheelInput::PlayFFBBicycle() {
    if (!g_settings.Wheel.FFB.Enable || !g_controls.WheelAvailable()) {
        return;
    }

    const auto ffb = ResolveActiveFfbProfile(VehicleClass::Bicycle);
    const float vehInt = ffb.intensity;
    const float tSec = static_cast<float>(GetTickCount64() % 1000000ULL) * 0.001f;

    int total = 0;
    int damper = 0;
    if (ffb.enabled && vehInt > 0.001f) {
        float speed = ENTITY::GET_ENTITY_SPEED(g_playerVehicle);
        int detail = static_cast<int>(
            std::clamp(calculateDetail(), -g_settings.Wheel.FFB.DetailLim, g_settings.Wheel.FFB.DetailLim) * ffb.detail);
        int skidVib = (speed > 2.0f && g_controls.BrakeVal > 0.55f && ffb.skid > 0.001f)
            ? static_cast<int>(std::sin(tSec * 150.0f) * 950.0f * g_controls.BrakeVal * ffb.skid)
            : 0;
        damper = static_cast<int>((static_cast<float>(g_settings.Wheel.FFB.DamperMin) + (std::min)(speed, 25.0f) * 1.2f) *
                                  30.0f * ffb.damper * vehInt);
        total = static_cast<int>(static_cast<float>(detail + skidVib) * vehInt);

        if (ffb.crash > 0.001f) {
            float gImpact = (std::max)(std::abs(g_vehData.mAcceleration.y), std::abs(g_vehData.mAcceleration.z)) / 9.81f;
            if (gImpact > 4.2f) {
                int col = static_cast<int>(map(gImpact, 4.2f, 30.0f, 500.0f, 8500.0f) * ffb.crash * vehInt);
                g_controls.PlayFFBCollision(std::clamp(col, -10000, 10000));
            }
        }
    }

    // Always enforce entry recenter and physical soft-lock steering stop (e.g. 180 deg on bicycles)
    if (!applyEntryWheelRecenter(total, damper)) {
        calculateSoftLock(total, damper);
    }
    lastConstantForce = static_cast<float>(total);
    g_controls.PlayFFBDynamics(std::clamp(total, -10000, 10000), std::clamp(damper, -10000, 10000));
}

float WheelInput::GetProfiledFFBValue(float x, float gamma, int profileMode) {
    if (profileMode == 0) {
        // Increase the force quick, then rise towards 1.
        // x + (1 - x) * (the rest): Make the initial part steeper than linear y=x
        // x^rNorm * ((rNorm+1)-rNorm*x): Gently ramp up, then rise, then gently ramp off
        // Put together: Linear ramp up, rise, quickly ramp off towards 1.0
        return x + (1.0f - x) * (pow(x, gamma) * ((gamma + 1.0f) - gamma * x));
    }
    else {
        // Simple gamma
        return pow(x, gamma);
    }
}
