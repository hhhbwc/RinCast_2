// Persistent headset settings (<files dir>/settings.json).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "desktop_layout_logic.h"
#include "keyboard/kb_config.h"
#include "nlohmann/json.hpp"
#include "../xr/thumbstick_deadzone.h"

namespace rv {

// Of the panel's pixels per eye (Headset::FullResolution). 150% reaches Virtual Desktop's highest.
inline constexpr float kMinVrScale = 0.4f, kMaxVrScale = 1.5f;

struct HeadsetSettings {
    // Environment
    std::string environment = "space-violet";
    float skyBrightness = 1.0f;
    bool passthroughHands = false;      // camera imagery over the tracked hand silhouettes
    bool passthroughArms = false;       // extend the mask using body tracking (approximate outline)

    // Interface
    std::string language = "auto";      // auto | en | zh-CN | de | es | fr | ja

    // Streaming (sent to the PC)
    float vrScale = 0.75f;              // pixels per eye against the panel's, kMinVrScale..kMaxVrScale
    bool vrScaleOfPanel = true;         // false: vrScale is still against the recommended size (before 1.2.0)
    bool matchSteamVr = false;          // stream at the resolution SteamVR renders at instead
    bool gazeFoveation = false;         // foveated encoding: full detail only where the eyes look
    bool foveaDebug = false;            // show fovea debug box & crosshair in headset
    float foveaSize = 0.0f;             // 0 = auto / follow PC, or [0.20, 0.80]
    float foveaPeriphery = 0.0f;        // 0 = auto / follow PC, or [0.25, 0.80]
    std::string vrQuality = "high";     // the preset nearest vrScale, for PCs before 1.1.0
    float refreshRate = 72;  // ROUND18 L4: conservative default; saved settings win on load
    std::string codec = "auto";         // auto | hevc | av1 | h264
    bool tenBit = false;
    int vrBitrateMbps = 0;              // 0 = PC default
    bool adaptiveBitrate = true;
    int desktopFps = 0;                 // 0 = match refresh rate
    // A86 (user, 2026-11-23): streamProfile was removed. The picture tier is the PC
    // tuner's own state now - this headset neither shows it nor sends it. An old
    // settings.json keeps the key; Load simply ignores it.
    bool upscaling = false;             // Snapdragon GSR on the VR picture
    float vrSharpen = 0.45f;            // 0..1 AMD CAS adaptive sharpening (0 = off)
    float vrVibrance = 0.0f;            // 0..0.5 color vibrance boost
    float vrDarkGamma = 0.0f;           // 0..0.35 shadow depth (deepens blacks via gamma > 1)
    bool frameGeneration = false;       // make a frame from motion when the next is late
    bool bodyTracking = false;          // send the body to SteamVR as trackers
    bool faceTracking = false;          // send the face (and eyes) to the PC, for VRCFaceTracking
    bool fixedPlaySpace = true;         // SteamVR's space on the stage, which recentering doesn't move
    bool handsInGames = false;          // play PC games with tracked hands
    bool fingersWithControllers = false;  // real fingers while holding controllers; not with bodyTracking

    // Desktop
    float curvature = 0.50f;            // 0 flat .. 1 strongly curved
    bool sharpLayers = true;            // monitors as compositor layers
    // Headset layout chosen on 2026-12-24: 1.51 m away, 1.53 m wide, 0.15 m above eye level.
    float screenDistance = 1.51f;
    float screenWidthM = 1.53f;
    float screenHeightM = 0.15f;
    bool screenDistanceVdMigrated = true;
    // Every streamed monitor's own window, as the user last left it, HEAD-RELATIVE: a yaw, a
    // distance and a height offset measured from the head that was wearing it - the exact triple
    // WindowManager::PlaceInFront takes - plus that screen's width, curve and tilt
    // (app/desktop_layout_logic.h holds the shape, the bounds and the round trip). No world position
    // and no quaternion is stored; that was the first version and it restored the picture wherever
    // the room happened to leave it rather than in front of the eyes.
    // The three values above are still the one global arrangement - App::SaveDesktopLayout writes
    // them, and they remain the fallback for a screen that has no entry here, so a settings.json
    // from before this key lays out exactly as it did. What was lost without it was everything
    // per-screen: a stack, a second row or a portrait screen turned sideways went back to the
    // default arc on the next connection.
    // Headset-local, like the keyboard pose below: never part of StreamSettingsJson(), so the PC
    // handshake wire is untouched.
    std::vector<DesktopWindowLayout> desktopLayouts;
    // Keyboard pose relative to the desktop window, kept across hide/show and restarts.
    bool keyboardPoseSaved = false;
    bool keyboardPoseMonitorAnchored = false;
    float keyboardLocalX = 0.f;
    float keyboardLocalY = 0.f;
    float keyboardLocalZ = 0.f;
    float keyboardLocalQx = 0.f;
    float keyboardLocalQy = 0.f;
    float keyboardLocalQz = 0.f;
    float keyboardLocalQw = 1.f;
    float keyboardRoll = 0.f;
    bool keyboardScaleTightened = true;  // V2.3: one-time shrink of the old oversized default keyboard
    bool desktopInput = true;           // send pointer and click events to PC monitors
    bool usePcKeyboard = false;         // prefer Windows touch keyboard over built-in 3D keyboard
    bool usePcKeyboardV22Migrated = true;  // V2.2: one-time migration from legacy default usePcKeyboard=true
    bool pinWindowsByDefault = false;    // newly opened desktop screens and panels follow the dock

    // Audio
    bool streamAudio = true;
    bool micPassthrough = true;
    int micNoiseSuppression = 1;        // 0 = off, 1 = light, 2 = strong (legacy compat)
    float micNoiseStrength = 0.50f;     // 0 .. 1 smooth noise suppression strength
    float volume = 1.0f;                // 0 .. 1.5
    float micVolume = 1.0f;             // 0 .. 3
    bool micAutoGain = false;           // opt-in for quiet microphones; 100% mic volume stays 1x by default
    bool micMonitor = false;            // local sidetone of processed microphone audio
    bool music = true;                  // while no PC is connected

    // Controls
    bool haptics = true;
    float scrollSpeed = 1.0f;
    float leftStickDeadzone = 0.0f;
    float rightStickDeadzone = 0.0f;
    bool linkStickDeadzone = true;
    float StickDeadzone(int hand) const { return hand == 0 ? leftStickDeadzone : rightStickDeadzone; }
    bool showStats = false;
    float uiScale = 1.0f;               // window size: 1, 1.25 or 1.5
    bool highContrast = false;
    bool uiSounds = true;
    bool readAloud = false;             // speak what the pointer is on
    int vrMenuHints = 0;                // times the "how to open the menu" hint was shown
    // Times the desktop's own hint was shown. The notice it counts is strings.cpp
    // "notice.desktopHint", whose en text is "Hold the right stick to recenter the picture on your
    // view. Hold the left menu button for the quick bar." - two long presses, the quick bar's being
    // the 0.6 s hold of the LEFT menu button App::UpdateInput watches, not a double-press. The
    // desktop needs its counter because vrMenuHints is the VR-mode one, posted from
    // EnterMode(Mode::Vr) and already capped there. Headset-local, like vrMenuHints: not in
    // StreamSettingsJson().
    int desktopHints = 0;
    kb::Config keyboard;                // the keyboard's own settings

    // Account
    std::string cloudServer = "https://rincast.com";
    std::string cloudRefreshToken;
    std::string cloudUserName;
    std::string lastPc;
    std::string lastPcAddress;          // where it answered, for networks that drop broadcasts
    bool autoConnect = false;           // connect to lastPc as soon as it's found
    bool autoSendScreenshots = true;    // headset screenshots land on the PC automatically
    bool autoLaunchSteamVr = false;     // start SteamVR on the PC on connecting
    bool usbCable = false;              // use a USB cable to the PC when one is plugged in
    bool compatPlainOpenXr = false;     // pure standard OpenXR simulation (bypasses vendor extensions)
    std::string manualPc;               // for networks that block discovery
    std::string deviceSecret;           // identity seed (hex), made on first start
    std::string settingsSyncPcId;
    std::map<std::string, uint64_t> appliedPcRevisions;
    std::map<std::string, uint64_t> localEditPcRevisions;

    nlohmann::json ToJson() const;
    void FromJson(const nlohmann::json& j);
    nlohmann::json StreamSettingsJson() const;  // what the PC needs
    void SetVrScale(float scale) {              // and vrQuality to match
        vrScale = std::clamp(std::round(scale * 20.f) / 20.f, kMinVrScale, kMaxVrScale);  // 5% steps
        static const char* presets[] = {"low", "medium", "high", "ultra", "godlike"};
        static const float scales[] = {0.6f, 0.75f, 0.9f, 1.f, 1.2f};
        int nearest = 0;
        for (int i = 1; i < 5; i++)
            if (std::fabs(scales[i] - vrScale) < std::fabs(scales[nearest] - vrScale)) nearest = i;
        vrQuality = presets[nearest];
    }

    static HeadsetSettings Load(const std::string& path);
    bool Save(const std::string& path) const;
};

}  // namespace rv
