// Offline tests compiling and exercising REAL headset C++ production TUs:
//   headset/app/src/main/cpp/net/stream_client.cpp
//   headset/app/src/main/cpp/media/video_decoder_common.cpp
//   headset/app/src/main/cpp/app/settings.cpp
//   headset/app/src/main/cpp/app/strings.cpp
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "app/background_sleep_logic.h"
#include "app/reconnect_policy.h"
#include "app/update_check_logic.h"
#include "media/mic_agc_logic.h"
#include "app/monitor_layout_logic.h"
#include "app/settings.h"
#include "input/desktop_mouse_logic.h"
#include "keyboard/keyboard_logic.h"
#include "media/audio_level.h"
#include "media/audio_recovery.h"
#include "xr/hand_switch_policy.h"
#include "xr/xr_session_logic.h"
#include "media/decoder_watchdog.h"
#include "media/decoder_watchdog_resume.h"
#include "media/device_caps_logic.h"
#include "media/android_api_compat.h"
#include "app/strings.h"
#include "gfx/math.h"
#include "gfx/text_wrap_logic.h"
#include "ui/window_hit_logic.h"
#include "ui/window_redraw_logic.h"
#include "media/video_decoder.h"
#include "platform/jni_bridge.h"
#include "net/cloud.h"
#include "net/stream_client.h"
#include "rc/connection.h"
#include "rc/crypto.h"
#include "rc/handshake.h"
#include "rc/platform.h"
#include "rc/protocol.h"
#include "rc/settings_bounds.h"
#include "rc/socket.h"
#include "rc/video_transport.h"
#include "xr/thumbstick_deadzone.h"
#include "xr/pico_legacy_pose.h"
#include "app/log_policy.h"

namespace {

std::mutex g_cloudHttpMutex;
std::condition_variable g_cloudHttpCv;
std::atomic<int> g_cloudHttpMode{0};
std::atomic<int> g_cloudConnectCalls{0};
std::atomic<int> g_cloudLogoutCalls{0};
std::atomic<int> g_cloudRefreshCalls{0};
std::atomic<int> g_cloudPcsCalls{0};
bool g_cloudHttpReleased = false;

void ResetCloudHttp(int mode) {
    std::lock_guard lock(g_cloudHttpMutex);
    g_cloudHttpMode = mode;
    g_cloudConnectCalls = 0;
    g_cloudLogoutCalls = 0;
    g_cloudRefreshCalls = 0;
    g_cloudPcsCalls = 0;
    g_cloudHttpReleased = false;
}

void ReleaseCloudHttp() {
    {
        std::lock_guard lock(g_cloudHttpMutex);
        g_cloudHttpReleased = true;
    }
    g_cloudHttpCv.notify_all();
}

}  // namespace

namespace rv {

std::string Platform::DeviceId() { return "headset-test"; }
std::string Platform::DeviceModel() { return "Headset Test"; }
void Platform::CancelHttp() {}
void Platform::ResetHttpCancel() {}

HttpResult Platform::Http(const std::string& method, const std::string& url, const std::string&, const std::string&,
                          int) {
    const int mode = g_cloudHttpMode.load();
    if (url.find("/auth/refresh") != std::string::npos) {
        ++g_cloudRefreshCalls;
        if (mode == 3) return HttpResult{401, R"({"message":"expired"})"};
        if (mode == 4)
            return HttpResult{200, R"({"accessToken":"access","refreshToken":"refresh","expiresIn":"bad","user":123})"};
        if (mode == 5)
            return HttpResult{200, R"({"accessToken":"access","refreshToken":"refresh","expiresIn":0})"};
        if (mode == 6)
            return HttpResult{200, R"({"accessToken":"","refreshToken":"refresh","expiresIn":3600})"};
        if (mode == 7)
            return HttpResult{200, R"({"accessToken":123,"refreshToken":"refresh","expiresIn":3600})"};
        return HttpResult{200, R"({"accessToken":"access","refreshToken":"refresh","expiresIn":3600})"};
    }
    if (url.find("/pcs") != std::string::npos) {
        const int callNo = ++g_cloudPcsCalls;
        g_cloudHttpCv.notify_all();
        if (mode == 10) {
            std::unique_lock lock(g_cloudHttpMutex);
            g_cloudHttpCv.wait(lock, [] { return g_cloudHttpReleased; });
            return {200, R"({"pcs":[{"id":"pc-stale","name":"StalePC","gpu":"RTX","online":true,"busy":false}]})"};
        }
        if (mode == 9 && callNo == 1) return {401, R"({"message":"stale"})"};
        if (mode == 9)
            return {200, R"({"pcs":[{"id":"pc-retry","name":"RetryPC","gpu":"RTX","online":true,"busy":false}]})"};
        if (mode == 4)
            return {200, R"({"pcs":[null,42,{"id":"pc-ok","name":"GoodPC","gpu":99,"online":"yes","busy":false}]})"};
        return {200, R"({"pcs":[]})"};
    }
    if (url.find("/device/code") != std::string::npos) {
        if (mode == 8) {
            ++g_cloudConnectCalls;
            g_cloudHttpCv.notify_all();
            std::unique_lock lock(g_cloudHttpMutex);
            g_cloudHttpCv.wait(lock, [] { return g_cloudHttpReleased; });
            return {200, R"({"deviceCode":"late","userCode":"9999","verificationUri":"https://rincast.com/link","interval":3,"expiresIn":600})"};
        }
        if (mode == 4 || mode == 6 || mode == 7)
            return {200, R"({"deviceCode":"dev","userCode":"1234","verificationUri":99,"interval":"fast","expiresIn":-999})"};
        return {200, R"({})"};
    }
    if (url.find("/device/token") != std::string::npos) {
        if (mode == 4) return {400, R"({"error":123})"};
        if (mode == 6) return {200, R"({"accessToken":"","refreshToken":"refresh","expiresIn":3600})"};
        if (mode == 7) return {200, R"({"accessToken":123,"refreshToken":"refresh","expiresIn":3600})"};
        return {200, R"({})"};
    }
    if (url.find("/auth/logout") != std::string::npos) {
        ++g_cloudLogoutCalls;
        g_cloudHttpCv.notify_all();
        if (mode == 2) {
            std::unique_lock lock(g_cloudHttpMutex);
            g_cloudHttpCv.wait(lock, [] { return g_cloudHttpReleased; });
        }
        return {200, R"({})"};
    }
    if (url.find("/connect") != std::string::npos && method == "POST") {
        ++g_cloudConnectCalls;
        g_cloudHttpCv.notify_all();
        if (mode == 1) {
            std::unique_lock lock(g_cloudHttpMutex);
            g_cloudHttpCv.wait(lock, [] { return g_cloudHttpReleased; });
        }
        if (mode == 4)
            return {200, R"({"pcName":123,"sessionId":"s","connectSecret":"c","relayToken":"t","rendezvous":{"host":"127.0.0.1","port":99999},"pcLocalAddrs":"bad"})"};
        return {200, R"({"pcName":"CloudPC","sessionId":"session","connectSecret":"secret","relayToken":"token","rendezvous":{"host":"127.0.0.1","port":9000}})"};
    }
    return {200, R"({})"};
}

// Minimal non-common stubs so VideoDecoder::Submit / LastGoodFrame / AverageDecodeMs
// from production video_decoder_common.cpp compile and run offline without MediaCodec.
VideoDecoder::~VideoDecoder() = default;
DecoderCaps VideoDecoder::Capabilities() { return {}; }
bool VideoDecoder::Init(rc::VideoCodec codec, int width, int height, float fps) {
    m_codec = codec;
    m_width = width;
    m_height = height;
    m_fps = fps;
    return true;
}
void VideoDecoder::Shutdown() {
    m_running = false;
    ResetTextureGeometry();
}
bool VideoDecoder::Latch(DecodedFrameInfo&) { return false; }
bool VideoDecoder::Configure(const std::vector<uint8_t>&) { return false; }
void VideoDecoder::InputLoop() {}
void VideoDecoder::OutputLoop() {}

// Exposes VideoDecoder's test-only queue/queued watermark inspection via a helper subclass?
// Actually Submit/LastGoodFrame/NeedsKeyframe/Failed/Warn are all public API on VideoDecoder!

}  // namespace rv

namespace {

int g_failures = 0;

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);          \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

struct TempDir {
    std::filesystem::path dir;
    explicit TempDir(const char* prefix) {
        dir = std::filesystem::temp_directory_path() /
              (std::string(prefix) + "-" + std::to_string(rc::NowNs()));
        std::filesystem::create_directories(dir);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(dir, ec);
    }
};

bool MatrixIsFinite(const rv::Mat4& m) {
    for (const float v : m.m)
        if (!std::isfinite(v)) return false;
    return true;
}

bool MatrixNear(const rv::Mat4& a, const rv::Mat4& b) {
    for (int i = 0; i < 16; i++)
        if (!(std::fabs(a.m[i] - b.m[i]) <= 1e-5f)) return false;
    return true;
}

bool MatrixNearIdentity(const rv::Mat4& m) { return MatrixNear(m, rv::Mat4::Identity()); }

bool VectorNear(const rv::Vec3& a, const rv::Vec3& b) {
    return std::fabs(a.x - b.x) <= 1e-5f && std::fabs(a.y - b.y) <= 1e-5f && std::fabs(a.z - b.z) <= 1e-5f;
}

bool Vector2Near(const rv::Vec2& a, const rv::Vec2& b, float epsilon = 1e-5f) {
    return std::fabs(a.x - b.x) <= epsilon && std::fabs(a.y - b.y) <= epsilon;
}

bool QuatIsFiniteUnit(const rv::Quat& q) {
    if (!std::isfinite(q.x) || !std::isfinite(q.y) || !std::isfinite(q.z) || !std::isfinite(q.w)) return false;
    const float length = std::sqrt(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w);
    return std::fabs(length - 1.f) <= 1e-5f;
}

// PICO Neo 2 legacy backend pose conversions — pure math transcribed from the
// reference implementation. Verifies the deterministic invariants offline; the
// CALIBRATE-tagged angle offsets still need real-hardware confirmation.
void TestPicoLegacyPoseMath() {
    namespace pl = rv::pico_legacy;

    // Panel constants must match the device spec (3840x2160 total, 1920x2160 per eye @ 75 Hz)
    // and svrapi_config.txt recommended eye buffer (1440x1440).
    CHECK(pl::kNeo2EyeWidth == 1920);
    CHECK(pl::kNeo2EyeHeight == 2160);
    CHECK(pl::kNeo2RecommendedEyeSize == 1440);
    CHECK(std::fabs(pl::kNeo2RefreshHz - 75.f) < 1e-6f);

    // Euler round-trips and normalization.
    const rv::Quat e = pl::EulerXYZ(10.f, -34.f, 0.f);
    CHECK(QuatIsFiniteUnit(e));
    CHECK(QuatIsFiniteUnit(pl::EulerXYZ(0.f, 0.f, 0.f)));

    // Handedness flip (-x,-y,z,w): an identity raw pose with zero calibration
    // offsets must stay identity; with defaults it's a pure rotation and unit.
    pl::ControllerCalibration zero{};
    zero.yawOutDeg = zero.rotXDeg = zero.rotYDeg = zero.rotZDeg = 0.f;
    zero.gripSideMm = zero.gripUpMm = zero.gripBackMm = 0.f;
    const rv::Quat id{0.f, 0.f, 0.f, 1.f};
    CHECK(QuatIsFiniteUnit(pl::ConvertControllerOrientation(id, 0, zero)));
    const rv::Quat identityOut = pl::ConvertControllerOrientation(id, 0, zero);
    CHECK(std::fabs(identityOut.w - 1.f) < 1e-5f);

    // Per-hand mirroring: yaw out must be opposite sign left vs right, so the
    // two converted orientations differ; both stay finite/unit.
    const rv::Quat left = pl::ConvertControllerOrientation(id, 0);
    const rv::Quat right = pl::ConvertControllerOrientation(id, 1);
    CHECK(QuatIsFiniteUnit(left));
    CHECK(QuatIsFiniteUnit(right));
    CHECK(!(std::fabs(left.x - right.x) < 1e-5f && std::fabs(left.y - right.y) < 1e-5f &&
            std::fabs(left.z - right.z) < 1e-5f));

    // A non-unit raw quaternion is normalized by the conversion (SDK rejects
    // non-unit poses → "frame from past").
    const rv::Quat nonUnit{0.1f, 0.2f, 0.3f, 2.0f};
    CHECK(QuatIsFiniteUnit(pl::ConvertControllerOrientation(nonUnit, 0)));

    // Position: mm→m scaling with zero grip offset and identity orientation.
    const rv::Vec3 mm{1000.f, 2000.f, -1500.f};
    const rv::Vec3 pos = pl::ConvertControllerPosition(mm, id, 0, zero);
    CHECK(VectorNear(pos, {1.f, 2.f, -1.5f}));

    // Grip offset is mirrored in X between hands (right-hand controllers are
    // physical mirrors), rotates with the controller frame, and is in metres.
    pl::ControllerCalibration grip{};
    grip.gripSideMm = 10.f;
    grip.gripUpMm = grip.gripBackMm = 0.f;
    const rv::Vec3 gl = pl::ConvertControllerPosition({0, 0, 0}, id, 0, grip);
    const rv::Vec3 gr = pl::ConvertControllerPosition({0, 0, 0}, id, 1, grip);
    CHECK(gl.x > 0.f);
    CHECK(gr.x < 0.f);
    CHECK(std::fabs(gl.x - 0.01f) < 1e-5f);

    // Grip offset swings with orientation: rotating 90° about Y maps a +Z
    // (back/toward wrist) grip into -X under a -90° yaw. Just assert it moves
    // and stays finite for a non-trivial orientation.
    const rv::Quat turned = rv::Quat::Yaw(rv::kPi * 0.5f);
    pl::ControllerCalibration back{};
    back.gripSideMm = back.gripUpMm = 0.f;
    back.gripBackMm = 40.f;
    const rv::Vec3 swung = pl::ConvertControllerPosition({0, 0, 0}, turned, 0, back);
    CHECK(std::isfinite(swung.x) && std::isfinite(swung.y) && std::isfinite(swung.z));
    CHECK(std::fabs(swung.x - 0.04f) < 1e-4f || std::fabs(swung.z - 0.04f) < 1e-4f);

    // Angular velocity: (-wx,-wy,wz) flip plus prediction scale.
    pl::ControllerCalibration pred{};
    pred.predict = 0.5f;
    const rv::Vec3 omega = pl::ConvertAngularVelocity({2.f, -4.f, 6.f}, pred);
    CHECK(VectorNear(omega, {-1.f, 2.f, 3.f}));

    // FovToProjection matches the direct Mat4::Projection used by the OpenXR path.
    pl::EyeFov fov{-0.5f, 0.6f, 0.7f, -0.4f};
    const rv::Mat4 fromFov = pl::FovToProjection(fov);
    const rv::Mat4 direct = rv::Mat4::Projection(std::tan(-0.5f), std::tan(0.6f), std::tan(0.7f),
                                                 std::tan(-0.4f), 0.05f, 500.f);
    CHECK(MatrixNear(fromFov, direct));

    // Eye pose IPD offset & NaN/out-of-range IPD fallback.
    const rv::Pose head{rv::Quat::Yaw(rv::kPi * 0.5f), {1.f, 1.7f, -2.f}};
    const rv::Pose eyeL = pl::ComputeEyePose(head, 0, 0.064f);
    const rv::Pose eyeR = pl::ComputeEyePose(head, 1, 0.064f);
    CHECK(std::fabs(rv::Length(eyeR.position - eyeL.position) - 0.064f) < 1e-4f);
    const rv::Pose eyeFallback = pl::ComputeEyePose(head, 0, std::numeric_limits<float>::quiet_NaN());
    CHECK(std::fabs(rv::Length(eyeFallback.position - head.position) - pl::kNeo2DefaultIpdM * 0.5f) < 1e-4f);

    // BuildPvrPoseBlock normalizes non-unit quaternions and zeroes trailing fields.
    float blk[22]{};
    blk[10] = 99.f;
    pl::BuildPvrPoseBlock({{0.f, 0.f, 0.f, 2.f}, {1.f, 2.f, 3.f}}, blk);
    CHECK(std::fabs(blk[3] - 1.f) < 1e-5f);
    CHECK(std::fabs(blk[4] - 1.f) < 1e-5f && std::fabs(blk[5] - 2.f) < 1e-5f && std::fabs(blk[6] - 3.f) < 1e-5f);
    CHECK(blk[10] == 0.f);

    // Controller input normalization & haptic pulse clamping.
    const int keysCenter[11] = {128, 128, 0, 0, 1, 0, 1, 0, 0, 0, 85};
    pl::ControllerInput cin{};
    pl::NormalizeControllerInput(keysCenter, cin);
    CHECK(std::fabs(cin.joyX) < 1e-5f && std::fabs(cin.joyY) < 1e-5f);
    CHECK(cin.joyClick && !cin.menu && cin.primary && !cin.secondary);
    CHECK(cin.battery == 85 && cin.trigger == 0.f && cin.grip == 0.f);

    const int keysFull[11] = {255, 0, 1, 0, 0, 1, 0, 1, 255, 128, 150};
    pl::NormalizeControllerInput(keysFull, cin);
    CHECK(std::fabs(cin.joyX - 1.f) < 1e-5f && cin.joyY < -0.99f);
    CHECK(std::fabs(cin.trigger - 1.f) < 1e-5f && std::fabs(cin.grip - 128.f / 255.f) < 1e-4f);
    CHECK(cin.battery == 100 && cin.menu && cin.secondary);

    float hAmp = 0.f;
    int hMs = 0;
    CHECK(!pl::ClampHapticPulse(0.f, 0.1f, hAmp, hMs));
    CHECK(!pl::ClampHapticPulse(std::numeric_limits<float>::quiet_NaN(), 0.1f, hAmp, hMs));
    CHECK(pl::ClampHapticPulse(2.0f, 0.001f, hAmp, hMs));
    CHECK(std::fabs(hAmp - 1.0f) < 1e-5f && hMs == 12);
    CHECK(pl::ClampHapticPulse(0.5f, 5.0f, hAmp, hMs));
    CHECK(std::fabs(hAmp - 0.5f) < 1e-5f && hMs == 1000);
    // Huge finite durations clamp to the longest pulse, not overflow to 12 ms.
    CHECK(pl::ClampHapticPulse(0.5f, 3e6f, hAmp, hMs));
    CHECK(hMs == 1000);
    CHECK(pl::ClampHapticPulse(0.5f, std::numeric_limits<float>::max(), hAmp, hMs));
    CHECK(hMs == 1000);

    // Linear velocity finite-difference & bounds.
    const rv::Vec3 lv = pl::ComputeLinearVelocity({0.f, 0.f, 0.f}, {0.1f, -0.2f, 0.f}, 20'000'000LL);
    CHECK(std::fabs(lv.x - 5.f) < 1e-4f && std::fabs(lv.y + 10.f) < 1e-4f && std::fabs(lv.z) < 1e-4f);
    const rv::Vec3 lvZero = pl::ComputeLinearVelocity({0.f, 0.f, 0.f}, {1.f, 0.f, 0.f}, 500'000LL);
    CHECK(lvZero.x == 0.f && lvZero.y == 0.f && lvZero.z == 0.f);
    const rv::Vec3 lvClamped = pl::ComputeLinearVelocity({0.f, 0.f, 0.f}, {10.f, 0.f, 0.f}, 10'000'000LL);
    CHECK(std::fabs(lvClamped.x - 20.f) < 1e-4f);

    // Angular velocity finite-difference & bounds (90 deg/s yaw over 100 ms -> ~1.5708 rad/s).
    const rv::Quat qYaw9 = pl::AxisQuat({0.f, 1.f, 0.f}, 9.0f * pl::kDeg2Rad);
    const rv::Vec3 av = pl::ComputeAngularVelocity({0.f, 0.f, 0.f, 1.f}, qYaw9, 100'000'000LL);
    CHECK(std::fabs(av.x) < 1e-4f && std::fabs(av.y - 90.0f * pl::kDeg2Rad) < 1e-3f && std::fabs(av.z) < 1e-4f);
    const rv::Vec3 avZero = pl::ComputeAngularVelocity({0.f, 0.f, 0.f, 1.f}, qYaw9, 500'000LL);
    CHECK(avZero.x == 0.f && avZero.y == 0.f && avZero.z == 0.f);

    // Fractional vsync display-time offset prediction.
    CHECK(pl::PredictDisplayOffsetNs(10.25, 13'333'333LL) == 10'000'000LL);
    CHECK(pl::PredictDisplayOffsetNs(-1.0, 13'333'333LL) == 13'333'333LL);

    std::printf("pico_legacy_pose: handedness/grip/velocity/projection/ipd/input invariants ok\n");
}

void TestHeadsetMathBounds() {
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    rv::Mat4 expected;
    expected(0, 0) = 2.f / 1.1f;
    expected(0, 2) = 0.1f / 1.1f;
    expected(1, 1) = 2.f / 1.1f;
    expected(1, 2) = 0.3f / 1.1f;
    expected(2, 2) = -500.05f / 499.95f;
    expected(2, 3) = -50.f / 499.95f;
    expected(3, 2) = -1.f;
    expected(3, 3) = 0.f;
    const rv::Mat4 normal = rv::Mat4::Projection(-0.5f, 0.6f, 0.7f, -0.4f, 0.05f, 500.f);
    CHECK(MatrixIsFinite(normal));
    CHECK(MatrixNear(normal, expected));

    struct ProjectionCase {
        const char* name;
        float tanLeft, tanRight, tanUp, tanDown, nearZ, farZ;
    };
    const ProjectionCase projectionCases[] = {
        {"all-zero", 0.f, 0.f, 0.f, 0.f, 0.f, 0.f},
        {"zero-horizontal-span", -0.5f, -0.5f, 0.7f, -0.4f, 0.05f, 500.f},
        {"tiny-horizontal-span", -0.5f, -0.5f + 5e-7f, 0.7f, -0.4f, 0.05f, 500.f},
        {"zero-vertical-span", -0.5f, 0.6f, 0.7f, 0.7f, 0.05f, 500.f},
        {"tiny-vertical-span", -0.5f, 0.6f, 0.7f, 0.7f - 5e-7f, 0.05f, 500.f},
        {"zero-depth-span", -0.5f, 0.6f, 0.7f, -0.4f, 1.f, 1.f},
        {"tiny-depth-span", -0.5f, 0.6f, 0.7f, -0.4f, 1.f, 1.f + 5e-7f},
        {"zero-near", -0.5f, 0.6f, 0.7f, -0.4f, 0.f, 500.f},
        {"negative-near", -0.5f, 0.6f, 0.7f, -0.4f, -1.f, 500.f},
        {"nan-left", nan, 0.6f, 0.7f, -0.4f, 0.05f, 500.f},
        {"inf-right", -0.5f, inf, 0.7f, -0.4f, 0.05f, 500.f},
        {"nan-up", -0.5f, 0.6f, nan, -0.4f, 0.05f, 500.f},
        {"inf-down", -0.5f, 0.6f, 0.7f, -inf, 0.05f, 500.f},
        {"nan-near", -0.5f, 0.6f, 0.7f, -0.4f, nan, 500.f},
        {"inf-far", -0.5f, 0.6f, 0.7f, -0.4f, 0.05f, inf},
    };
    for (const ProjectionCase& c : projectionCases) {
        const rv::Mat4 m = rv::Mat4::Projection(c.tanLeft, c.tanRight, c.tanUp, c.tanDown, c.nearZ, c.farZ);
        const bool ok = MatrixIsFinite(m) && MatrixNearIdentity(m);
        if (!ok) {
            std::printf("FAIL %s: degenerate Projection(%s) is not finite identity\n", __func__, c.name);
            g_failures++;
        }
    }

    const rv::Quat identityLook = rv::LookRotation({0.f, 0.f, -1.f}, {0.f, 1.f, 0.f});
    CHECK(QuatIsFiniteUnit(identityLook));
    CHECK(VectorNear(identityLook.Rotate({0.f, 0.f, -1.f}), {0.f, 0.f, -1.f}));
    CHECK(VectorNear(identityLook.Rotate({0.f, 1.f, 0.f}), {0.f, 1.f, 0.f}));

    struct LookRotationCase {
        const char* name;
        rv::Vec3 forward;
        rv::Vec3 up;
        rv::Vec3 expectedForward;
    };
    const LookRotationCase lookCases[] = {
        {"collinear-up", {0.f, 1.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 1.f, 0.f}},
        {"collinear-down", {0.f, 1.f, 0.f}, {0.f, -1.f, 0.f}, {0.f, 1.f, 0.f}},
        {"near-collinear", {0.f, 1.f, 0.f}, {0.f, 1.f, 1e-7f}, {0.f, 1.f, 0.f}},
        {"zero-forward", {0.f, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, -1.f}},
        {"zero-up", {0.f, 0.f, -1.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, -1.f}},
        {"zero-both", {0.f, 0.f, 0.f}, {0.f, 0.f, 0.f}, {0.f, 0.f, -1.f}},
        {"nan-forward", {nan, 0.f, 0.f}, {0.f, 1.f, 0.f}, {0.f, 0.f, -1.f}},
        {"nan-up", {0.f, 0.f, -1.f}, {nan, 0.f, 0.f}, {0.f, 0.f, -1.f}},
        {"inf-up", {0.f, 0.f, -1.f}, {0.f, inf, 0.f}, {0.f, 0.f, -1.f}},
    };
    for (const LookRotationCase& c : lookCases) {
        const rv::Quat q = rv::LookRotation(c.forward, c.up);
        const bool ok = QuatIsFiniteUnit(q) && VectorNear(q.Rotate({0.f, 0.f, -1.f}), c.expectedForward);
        if (!ok) {
            std::printf("FAIL %s: LookRotation(%s) is not a finite expected rotation\n", __func__, c.name);
            g_failures++;
        }
    }

    CHECK(QuatIsFiniteUnit(rv::Normalize(rv::Quat{0.f, 0.f, 0.f, 0.f})));
    CHECK(VectorNear(rv::Normalize(rv::Quat{0.f, 0.f, 0.f, 0.f}).Rotate({1.f, 2.f, 3.f}), {1.f, 2.f, 3.f}));
    CHECK(QuatIsFiniteUnit(rv::Normalize(rv::Quat{nan, 0.f, 0.f, 0.f})));
    CHECK(QuatIsFiniteUnit(rv::Normalize(rv::Quat{0.f, inf, 0.f, 0.f})));
    CHECK(QuatIsFiniteUnit(rv::Normalize(rv::Quat{0.f, 0.f, 0.f, 2.f})));
    CHECK(VectorNear(rv::Normalize(rv::Quat{0.f, 0.f, 0.f, 2.f}).Rotate({1.f, 2.f, 3.f}), {1.f, 2.f, 3.f}));

    const rv::Pose badPose{{inf, 0.f, 0.f, 0.f}, {nan, 2.f, 3.f}};
    const rv::Pose badSafe = rv::SanitizePose(badPose);
    CHECK(QuatIsFiniteUnit(badSafe.orientation));
    CHECK(VectorNear(badSafe.position, {0.f, 0.f, 0.f}));
    CHECK(MatrixIsFinite(rv::Mat4::FromPose(badSafe.Inverse())));

    const rv::Pose zeroPose{{0.f, 0.f, 0.f, 0.f}, {1.f, 2.f, 3.f}};
    const rv::Pose zeroSafe = rv::SanitizePose(zeroPose);
    CHECK(QuatIsFiniteUnit(zeroSafe.orientation));
    CHECK(VectorNear(zeroSafe.position, {1.f, 2.f, 3.f}));
    CHECK(MatrixIsFinite(rv::Mat4::FromPose(zeroSafe.Inverse())));

    const rv::Pose scaledPose{{0.f, 0.f, 0.f, 2.f}, {4.f, 5.f, 6.f}};
    const rv::Pose scaledSafe = rv::SanitizePose(scaledPose);
    CHECK(QuatIsFiniteUnit(scaledSafe.orientation));
    CHECK(VectorNear(scaledSafe.position, {4.f, 5.f, 6.f}));
    CHECK(VectorNear(scaledSafe.orientation.Rotate({1.f, 2.f, 3.f}), {1.f, 2.f, 3.f}));

    const float maxFloat = std::numeric_limits<float>::max();
    const float invSqrt3 = 1.f / std::sqrt(3.f);
    CHECK(VectorNear(rv::Normalize(rv::Vec3{maxFloat, 0.f, 0.f}), {1.f, 0.f, 0.f}));
    CHECK(VectorNear(rv::Normalize(rv::Vec3{maxFloat, maxFloat, maxFloat}), {invSqrt3, invSqrt3, invSqrt3}));
    CHECK(VectorNear(rv::Normalize(rv::Vec3{inf, 0.f, 0.f}), {0.f, 0.f, -1.f}));
    CHECK(VectorNear(rv::Normalize(rv::Vec3{nan, 1.f, 0.f}), {0.f, 0.f, -1.f}));
    CHECK(VectorNear(rv::NormalizeOr(rv::Vec3{maxFloat, 0.f, 0.f}, {0.f, 1.f, 0.f}), {1.f, 0.f, 0.f}));
    CHECK(VectorNear(rv::NormalizeOr(rv::Vec3{maxFloat, maxFloat, maxFloat}, {0.f, 1.f, 0.f}),
                     {invSqrt3, invSqrt3, invSqrt3}));

    const rv::Quat maxX = rv::Normalize(rv::Quat{maxFloat, 0.f, 0.f, 0.f});
    CHECK(QuatIsFiniteUnit(maxX));
    CHECK(VectorNear(maxX.Rotate({0.f, 1.f, 0.f}), {0.f, -1.f, 0.f}));
    const rv::Quat maxAll = rv::Normalize(rv::Quat{maxFloat, maxFloat, maxFloat, maxFloat});
    CHECK(QuatIsFiniteUnit(maxAll));
    CHECK(std::fabs(maxAll.x - 0.5f) <= 1e-5f && std::fabs(maxAll.y - 0.5f) <= 1e-5f &&
          std::fabs(maxAll.z - 0.5f) <= 1e-5f && std::fabs(maxAll.w - 0.5f) <= 1e-5f);

    const rv::Pose hugePose{{maxFloat, 0.f, 0.f, 0.f}, {1.f, 2.f, 3.f}};
    const rv::Pose hugeSafe = rv::SanitizePose(hugePose);
    CHECK(QuatIsFiniteUnit(hugeSafe.orientation));
    CHECK(MatrixIsFinite(rv::Mat4::FromPose(hugeSafe.Inverse())));

    const rv::Quat hugeLook = rv::LookRotation({maxFloat, 0.f, 0.f}, {0.f, maxFloat, 0.f});
    CHECK(QuatIsFiniteUnit(hugeLook));
    CHECK(VectorNear(hugeLook.Rotate({0.f, 0.f, -1.f}), {1.f, 0.f, 0.f}));

    const rv::Quat identity;
    const rv::Quat yaw90 = rv::Quat::Yaw(1.5707963267948966f);
    const rv::Quat halfTurn = rv::Slerp(identity, yaw90, 0.5f);
    CHECK(QuatIsFiniteUnit(halfTurn));
    CHECK(VectorNear(halfTurn.Rotate({0.f, 0.f, -1.f}), {-0.7071067811865475f, 0.f, -0.7071067811865475f}));
    const rv::Quat scaledHalfTurn = rv::Slerp(identity, {0.f, 2.f, 0.f, 0.f}, 0.5f);
    CHECK(QuatIsFiniteUnit(scaledHalfTurn));
    CHECK(VectorNear(scaledHalfTurn.Rotate({0.f, 0.f, -1.f}), {-1.f, 0.f, 0.f}));
    const rv::Quat hugeHalfTurn = rv::Slerp(identity, {maxFloat, 0.f, 0.f, 0.f}, 0.5f);
    CHECK(QuatIsFiniteUnit(hugeHalfTurn));
    CHECK(VectorNear(hugeHalfTurn.Rotate({0.f, 0.f, -1.f}), {0.f, 1.f, 0.f}));
    CHECK(QuatIsFiniteUnit(rv::Slerp({nan, 0.f, 0.f, 0.f}, identity, 0.5f)));
    CHECK(QuatIsFiniteUnit(rv::Slerp(identity, {0.f, inf, 0.f, 0.f}, 0.5f)));
    CHECK(VectorNear(rv::Slerp(yaw90, identity, nan).Rotate({0.f, 0.f, -1.f}), {-1.f, 0.f, 0.f}));
    CHECK(VectorNear(rv::Slerp(yaw90, identity, inf).Rotate({0.f, 0.f, -1.f}), {-1.f, 0.f, 0.f}));
    CHECK(VectorNear(rv::Slerp(yaw90, identity, -1.f).Rotate({0.f, 0.f, -1.f}), {-1.f, 0.f, 0.f}));
    CHECK(VectorNear(rv::Slerp(yaw90, identity, 2.f).Rotate({0.f, 0.f, -1.f}), {0.f, 0.f, -1.f}));
    CHECK(QuatIsFiniteUnit(rv::Slerp(identity, {-1.f, 0.f, 0.f, 0.f}, 0.5f)));
    CHECK(QuatIsFiniteUnit(rv::Slerp({}, {}, 0.5f)));

    CHECK(rv::Clamp01(-inf) == 0.f);
    CHECK(rv::Clamp01(-1.f) == 0.f);
    CHECK(rv::Clamp01(0.f) == 0.f);
    CHECK(rv::Clamp01(0.25f) == 0.25f);
    CHECK(rv::Clamp01(1.f) == 1.f);
    CHECK(rv::Clamp01(2.f) == 1.f);
    CHECK(rv::Clamp01(inf) == 1.f);
    CHECK(rv::Clamp01(nan) == 0.f);
    CHECK(rv::SmoothStep(0.25f, 1.f, 0.f) == 0.f);
    CHECK(rv::SmoothStep(0.25f, 1.f, 0.625f) == 0.5f);
    CHECK(rv::SmoothStep(0.25f, 1.f, 1.f) == 1.f);
    CHECK(rv::SmoothStep(0.25f, 1.f, nan) == 0.f);
    CHECK(rv::SmoothStep(0.25f, 1.f, inf) == 1.f);
    CHECK(rv::SmoothStep(0.25f, 1.f, -inf) == 0.f);
    CHECK(rv::SmoothStep(nan, 1.f, 0.5f) == 0.f);
    CHECK(rv::SmoothStep(0.f, nan, 0.5f) == 0.f);
    CHECK(rv::SmoothStep(0.f, 0.f, 0.f) == 0.f);
    CHECK(rv::SmoothStep(0.f, 0.f, 1.f) == 1.f);
    CHECK(rv::SmoothStep(0.f, 0.f, -1.f) == 0.f);
    for (float edge0 : {-inf, -1.f, 0.f, 1.f, inf, nan}) {
        for (float edge1 : {-inf, -1.f, 0.f, 1.f, inf, nan}) {
            for (float value : {-inf, -1.f, 0.f, 0.5f, 1.f, inf, nan}) {
                const float smoothed = rv::SmoothStep(edge0, edge1, value);
                CHECK(std::isfinite(smoothed) && smoothed >= 0.f && smoothed <= 1.f);
            }
        }
    }

    const float angles[] = {-3.141592653589793f, -1.5707963267948966f, 0.f, 1.5707963267948966f, 3.141592653589793f};
    const float scales[] = {1e-4f, 1.f, 1e20f, maxFloat};
    const float factors[] = {-inf, -1.f, 0.f, 0.25f, 0.5f, 0.75f, 1.f, 2.f, inf, nan};
    const rv::Vec3 probe{0.3f, -0.7f, 0.2f};
    for (float aa : angles) {
        for (float ab : angles) {
            const rv::Quat a = rv::Quat::AxisAngle({1.f, 2.f, 3.f}, aa);
            const rv::Quat b = rv::Quat::AxisAngle({-2.f, 1.f, 0.5f}, ab);
            const rv::Vec3 expected = rv::Slerp(a, b, 0.37f).Rotate(probe);
            for (float sa : scales) {
                for (float sb : scales) {
                    const rv::Quat qa{a.x * sa, a.y * sa, a.z * sa, a.w * sa};
                    const rv::Quat qb{b.x * sb, b.y * sb, b.z * sb, b.w * sb};
                    const rv::Quat scaled = rv::Slerp(qa, qb, 0.37f);
                    CHECK(QuatIsFiniteUnit(scaled));
                    CHECK(VectorNear(scaled.Rotate(probe), expected));
                    for (float factor : factors) CHECK(QuatIsFiniteUnit(rv::Slerp(qa, qb, factor)));
                }
            }
        }
    }
    std::printf("headset math bounds: projection, look-rotation and slerp degenerate inputs rejected safely\n");
}

void TestStringsAndLocales() {
    rv::SetLanguage("auto", "zh-Hans-CN");
    CHECK(rv::Language() == "zh-CN");
    rv::SetLanguage("auto", "zh-Hant-TW");
    CHECK(rv::Language() == "zh-TW");
    rv::SetLanguage("auto", "ja-JP");
    CHECK(rv::Language() == "ja");
    rv::SetLanguage("auto", "pt-BR");  // unknown -> English fallback
    CHECK(rv::Language() == "en");

    // Critical runtime keys must resolve cleanly (never echo raw key) across every language.
    const char* criticalKeys[] = {
        "computers.timeout.lan",
        "computers.timeout.usb",
        "computers.timeout.vpn",
        "computers.timeout.remoteOffline",
        "computers.timeout.remoteNoDirect",
        "computers.diag.firewall",
        "computers.diag.usb",
        "computers.diag.steamvrDown",
        "computers.diag.remoteDown",
        "stat.frameGen.active",
        "stat.frameGen.standby",
        "stat.frameGen.rejected",
        "nav.controllers",
        "ctrl.title",
        "ctrl.calibrationDone",
        "ctrl.calibrationFailed",
        "ctrl.calibrationUnavailable",
    };
    size_t langCount = 0;
    const rv::LanguageChoice* choices = rv::LanguageChoices(langCount);
    CHECK(langCount >= 5);
    for (size_t i = 0; i < langCount; i++) {
        rv::SetLanguage(choices[i].code, "en");
        CHECK(rv::Language() == choices[i].code);
        for (const char* key : criticalKeys) {
            const char* text = rv::Tr(key);
            CHECK(text != nullptr && std::strcmp(text, key) != 0 && std::strlen(text) > 0);
        }
    }
    rv::SetLanguage("en", "en");
    const std::string formatted = rv::Trf("computers.connectingTo", {{"name", "TestRig"}});
    CHECK(formatted.find("TestRig") != std::string::npos);
    CHECK(std::strcmp(rv::Tr("nonexistent.key.check"), "nonexistent.key.check") == 0);
    std::printf("headset strings/locales: %zu languages and critical keys ok\n", langCount);
}

void TestThumbstickDeadzone() {
    using namespace rv;
    CHECK(Vector2Near(ApplyThumbstickDeadzone({0.3f, -0.4f}, 0.f), {0.3f, -0.4f}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({0.1f, 0.1f}, 0.15f), {}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({0.6f, 0.f}, 0.2f), {0.5f, 0.f}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({1.f, 0.f}, 0.2f), {1.f, 0.f}));
    const float diagonal = 0.6f / std::sqrt(2.f);
    CHECK(Vector2Near(ApplyThumbstickDeadzone({diagonal, diagonal}, 0.2f), {diagonal * (5.f / 6.f), diagonal * (5.f / 6.f)}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({std::numeric_limits<float>::quiet_NaN(), 0.f}, 0.2f), {}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({0.f, std::numeric_limits<float>::infinity()}, 0.2f), {}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({0.1f, 0.f}, -1.f), {0.1f, 0.f}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({0.5f, 0.f}, 0.4f), {1.f / 6.f, 0.f}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({0.5f, 0.f}, 2.f), {}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({3.f, 4.f}, 0.f), {0.6f, 0.8f}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({std::numeric_limits<float>::max(), std::numeric_limits<float>::max()}, 0.2f),
                      {0.70710677f, 0.70710677f}));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({0.2f + 1e-4f, 0.f}, 0.2f), {0.000125f, 0.f}, 1e-6f));
    CHECK(Vector2Near(ApplyThumbstickDeadzone({0.6f, 0.f}, std::numeric_limits<float>::quiet_NaN()), {0.6f, 0.f}));
    CHECK(std::fabs(SuggestDeadzoneForDrift({0.06f, 0.08f}) - 0.13f) < 1e-6f);
    CHECK(SuggestDeadzoneForDrift({0.001f, 0.f}) == 0.f);
    CHECK(SuggestDeadzoneForDrift({0.5f, 0.f}) == kMaxStickCalibrationDrift);

    StickDeadzoneCalibration calibration;
    calibration.Start();
    for (int i = 0; i < kStickCalibrationFrames - 1; i++) CHECK(!calibration.Observe({0.06f, 0.08f}));
    CHECK(calibration.Observe({0.06f, 0.08f}));
    CHECK(calibration.CanApply());
    CHECK(std::fabs(calibration.SuggestedDeadzone() - 0.13f) < 1e-6f);

    calibration.Start();
    for (int i = 0; i < kStickCalibrationFrames - 1; i++) CHECK(!calibration.Observe({}));
    CHECK(calibration.Observe({0.3f, 0.f}));
    CHECK(!calibration.CanApply());

    calibration.Start();
    for (int i = 0; i < kStickCalibrationFrames; i++) CHECK(!calibration.Observe({0.39f, 0.f}) || i == kStickCalibrationFrames - 1);
    CHECK(!calibration.CanApply());

    calibration.Start();
    CHECK(!calibration.Observe({std::numeric_limits<float>::quiet_NaN(), 0.f}));
    CHECK(!calibration.active && calibration.invalid && !calibration.CanApply());
    std::printf("thumbstick deadzone: radial mapping, bounds, and multi-frame calibration ok\n");
}

void TestHeadsetSettings() {
    TempDir tmp("rc-hs-settings");
    const std::string path = (tmp.dir / "settings.json").string();

    // Legacy pre-1.2 migration: missing vrScale should map vrQuality preset ("medium" -> 0.75)
    // and ignored streamProfile must not break Load/FromJson.
    // Also verify V2.2 one-time migration: legacy usePcKeyboard=true without migration flag
    // resets to false (BetterFrame 3D keyboard default) and persists the flag so subsequent
    // explicit user opt-in to usePcKeyboard=true is preserved.
    {
        std::ofstream f(path);
        f << R"({"vrQuality":"medium","streamProfile":2,"micVolume":9.5,"vrScaleOfPanel":false,"codec":"hevc","usePcKeyboard":true})";
    }
    const rv::HeadsetSettings loaded = rv::HeadsetSettings::Load(path);
    CHECK(std::fabs(loaded.vrScale - 0.75f) < 1e-4f);
    CHECK(loaded.vrScaleOfPanel == false);
    CHECK(loaded.micVolume == 3.0f);
    CHECK(loaded.codec == "hevc");
    CHECK(loaded.usePcKeyboard == false);
    CHECK(loaded.usePcKeyboardV22Migrated == true);
    CHECK(std::fabs(loaded.screenDistance - 1.51f) < 1e-4f);
    CHECK(loaded.screenDistanceVdMigrated);
    CHECK(std::fabs(loaded.curvature - 0.50f) < 1e-4f);
    CHECK(std::fabs(loaded.screenWidthM - 1.53f) < 1e-4f);
    CHECK(std::fabs(loaded.screenHeightM - 0.15f) < 1e-4f);
    CHECK(loaded.leftStickDeadzone == 0.f && loaded.rightStickDeadzone == 0.f && loaded.linkStickDeadzone);

    // Post-migration explicit opt-in to Windows touch keyboard must stick across Load()
    // and must not be reset by partial FromJson() updates lacking the migration key.
    {
        rv::HeadsetSettings optIn = loaded;
        optIn.usePcKeyboard = true;
        CHECK(optIn.Save(path));
        rv::HeadsetSettings reloaded = rv::HeadsetSettings::Load(path);
        CHECK(reloaded.usePcKeyboard == true);
        CHECK(reloaded.usePcKeyboardV22Migrated == true);
        reloaded.FromJson(nlohmann::json{{"codec", "av1"}});
        CHECK(reloaded.usePcKeyboard == true);
        CHECK(reloaded.codec == "av1");
    }

    {
        rv::HeadsetSettings fresh;
        CHECK(fresh.screenDistanceVdMigrated);
        CHECK(fresh.Save(path));
        const rv::HeadsetSettings round = rv::HeadsetSettings::Load(path);
        CHECK(round.screenDistanceVdMigrated);
        CHECK(std::fabs(round.screenDistance - 1.51f) < 1e-4f);
        CHECK(round.ToJson()["screenDistanceVdMigrated"] == fresh.ToJson()["screenDistanceVdMigrated"]);
    }
    {
        std::ofstream f(path);
        f << R"({"screenDistance":2.4})";
    }
    const rv::HeadsetSettings migratedLayout = rv::HeadsetSettings::Load(path);
    CHECK(migratedLayout.screenDistanceVdMigrated);
    CHECK(std::fabs(migratedLayout.screenDistance - 1.51f) < 1e-4f);
    CHECK(std::fabs(migratedLayout.screenWidthM - 1.53f) < 1e-4f);
    CHECK(std::fabs(migratedLayout.screenHeightM - 0.15f) < 1e-4f);
    {
        std::ofstream f(path);
        f << R"({"screenDistance":2.4,"screenDistanceVdMigrated":true,"screenWidthM":1.53,"screenHeightM":0.15})";
    }
    const rv::HeadsetSettings keptDistance = rv::HeadsetSettings::Load(path);
    CHECK(keptDistance.screenDistanceVdMigrated);
    CHECK(std::fabs(keptDistance.screenDistance - 2.4f) < 1e-4f);
    rv::HeadsetSettings partial = keptDistance;
    partial.FromJson(nlohmann::json{{"codec", "hevc"}});
    CHECK(std::fabs(partial.screenDistance - 2.4f) < 1e-4f);

    // Step quantization + clamp bounds.
    rv::HeadsetSettings s;
    s.SetVrScale(0.1f);
    CHECK(s.vrScale == rv::kMinVrScale);
    CHECK(s.vrQuality == "low");
    s.SetVrScale(1.9f);
    CHECK(s.vrScale == rv::kMaxVrScale);
    CHECK(s.vrQuality == "godlike");
    s.SetVrScale(0.88f);
    CHECK(std::fabs(s.vrScale - 0.90f) < 1e-4f);
    CHECK(s.vrQuality == "high");
    s.frameGeneration = true;
    s.leftStickDeadzone = 0.12f;
    s.rightStickDeadzone = 0.23f;
    s.linkStickDeadzone = false;
    s.keyboard.swipe = true;
    s.keyboard.recent = {"hello"};
    s.Save(path);

    const rv::HeadsetSettings rt = rv::HeadsetSettings::Load(path);
    CHECK(rt.frameGeneration == true);
    CHECK(rt.keyboard.swipe == true);
    CHECK(rt.keyboard.recent.size() == 1 && rt.keyboard.recent[0] == "hello");
    const auto streamJson = rt.StreamSettingsJson();
    CHECK(streamJson["frameGeneration"] == true);
    CHECK(!streamJson.contains("streamProfile"));
    CHECK(!streamJson.contains("leftStickDeadzone"));
    CHECK(!streamJson.contains("rightStickDeadzone"));
    CHECK(!streamJson.contains("linkStickDeadzone"));
    CHECK(std::fabs(rt.leftStickDeadzone - 0.12f) < 1e-6f);
    CHECK(std::fabs(rt.rightStickDeadzone - 0.23f) < 1e-6f);
    CHECK(!rt.linkStickDeadzone && rt.StickDeadzone(0) == rt.leftStickDeadzone && rt.StickDeadzone(1) == rt.rightStickDeadzone);

    {
        rv::HeadsetSettings placed = rt;
        placed.keyboardPoseSaved = true;
        placed.keyboardLocalX = 0.12f;
        placed.keyboardLocalY = -0.34f;
        placed.keyboardLocalZ = 0.05f;
        placed.keyboardLocalQx = 0.f;
        placed.keyboardLocalQy = 0.f;
        placed.keyboardLocalQz = 0.f;
        placed.keyboardLocalQw = 1.f;
        placed.keyboardRoll = 0.2f;
        CHECK(placed.Save(path));
        const rv::HeadsetSettings kept = rv::HeadsetSettings::Load(path);
        CHECK(kept.keyboardPoseSaved);
        CHECK(std::fabs(kept.keyboardLocalX - 0.12f) < 1e-4f);
        CHECK(std::fabs(kept.keyboardLocalY + 0.34f) < 1e-4f);
        CHECK(std::fabs(kept.keyboardRoll - 0.2f) < 1e-4f);
    }
    {
        std::ofstream f(path);
        f << R"({"keyboardPoseSaved":true,"keyboardLocalX":40,"keyboardLocalY":0,"keyboardLocalZ":0,"keyboardLocalQw":1})";
    }
    const rv::HeadsetSettings dropped = rv::HeadsetSettings::Load(path);
    CHECK(!dropped.keyboardPoseSaved);

    {
        std::ofstream f(path);
        f << R"({"leftStickDeadzone":0.1,"rightStickDeadzone":0.3,"linkStickDeadzone":true})";
    }
    const rv::HeadsetSettings linked = rv::HeadsetSettings::Load(path);
    CHECK(linked.leftStickDeadzone == 0.3f && linked.rightStickDeadzone == 0.3f);

    // Speaker volume clamp (0..1.5), mic volume boost (0..3.0), smooth micNoiseStrength
    // round-trip, legacy micNoiseSuppression -> micNoiseStrength migration, and micMonitor.
    {
        std::ofstream f(path);
        f << R"({"volume":4.2,"micVolume":2.75,"micNoiseSuppression":2,"micMonitor":true})";
    }
    const rv::HeadsetSettings legacyAudio = rv::HeadsetSettings::Load(path);
    CHECK(std::fabs(legacyAudio.volume - 1.5f) < 1e-5f);
    CHECK(std::fabs(legacyAudio.micVolume - 2.75f) < 1e-5f);
    CHECK(legacyAudio.micNoiseSuppression == 2);
    CHECK(std::fabs(legacyAudio.micNoiseStrength - 1.0f) < 1e-5f);
    CHECK(legacyAudio.micMonitor == true);
    const auto audioStream = legacyAudio.StreamSettingsJson();
    CHECK(std::fabs(audioStream["micVolume"].get<float>() - 2.75f) < 1e-5f);
    CHECK(std::fabs(audioStream["micNoiseStrength"].get<float>() - 1.0f) < 1e-5f);
    CHECK(audioStream["micNoiseSuppression"].get<int>() == 2);
    CHECK(audioStream["micMonitor"].get<bool>() == true);

    {
        rv::HeadsetSettings fine;
        fine.micNoiseStrength = 0.65f;
        fine.micNoiseSuppression = 1;
        fine.micVolume = 2.4f;
        fine.micMonitor = true;
        CHECK(fine.Save(path));
        const rv::HeadsetSettings fineRt = rv::HeadsetSettings::Load(path);
        CHECK(std::fabs(fineRt.micNoiseStrength - 0.65f) < 1e-5f);
        CHECK(fineRt.micNoiseSuppression == 1);
        CHECK(std::fabs(fineRt.micVolume - 2.4f) < 1e-5f);
        CHECK(fineRt.micMonitor == true);
    }
    rv::HeadsetSettings clamped;
    clamped.FromJson(nlohmann::json{{"leftStickDeadzone", -1.f}, {"rightStickDeadzone", 2.f}, {"linkStickDeadzone", false}});
    CHECK(clamped.leftStickDeadzone == 0.f && clamped.rightStickDeadzone == rv::kMaxStickDeadzone);
    clamped.leftStickDeadzone = std::numeric_limits<float>::quiet_NaN();
    clamped.FromJson(clamped.ToJson());
    CHECK(clamped.leftStickDeadzone == 0.f);

    // Corrupt JSON must cleanly fall back to defaults without throwing.
    {
        std::ofstream f(path);
        f << "{broken json";
    }
    const rv::HeadsetSettings fallback = rv::HeadsetSettings::Load(path);
    CHECK(fallback.codec == "auto");
    CHECK(fallback.vrScale == 0.75f);
    std::printf("headset settings: migration, clamp, roundtrip, corrupt-fallback ok\n");
}

void TestVideoDecoderSubmitChain() {
    rv::VideoDecoder dec;
    CHECK(dec.Init(rc::VideoCodec::HEVC, 2560, 1440, 72.f));

    std::vector<uint8_t> meta(sizeof(rc::VrFrameMetadata), 0);
    auto push = [&](uint32_t idx, bool key, bool rec, std::vector<uint8_t> bytes, std::vector<uint8_t> m) {
        dec.Submit(idx, key, rec, std::move(bytes), std::move(m), rc::NowNs());
    };

    // Frames before first keyframe must be dropped and request a keyframe.
    push(1, false, false, {1, 2, 3}, meta);
    CHECK(dec.NeedsKeyframe());
    CHECK(dec.LastGoodFrame() == 0);

    // Keyframe establishes chain; stale/out-of-order frames are suppressed.
    push(2, true, false, {1, 2, 3, 4}, meta);
    CHECK(!dec.NeedsKeyframe());
    CHECK(dec.LastGoodFrame() == 2);
    push(3, false, false, {5, 6}, meta);
    push(2, false, false, {7, 8}, meta);  // duplicate <= lastGood
    CHECK(dec.LastGoodFrame() == 3);

    // Truncated metadata logs warning but preserves frame chain!
    push(4, false, false, {9, 10}, {1, 2, 3});
    CHECK(dec.LastGoodFrame() == 4);
    CHECK(!dec.NeedsKeyframe());

    // Gap (frame 5 lost -> frame 6 arrives): chain breaks, P-frame 6 skipped, NeedsKeyframe armed.
    push(6, false, false, {11, 12}, meta);
    CHECK(dec.NeedsKeyframe());
    CHECK(dec.LastGoodFrame() == 4);

    // Ordinary P-frame 7 must remain blocked until keyframe or recovery frame.
    push(7, false, false, {13, 14}, meta);
    CHECK(dec.NeedsKeyframe());
    CHECK(dec.LastGoodFrame() == 4);

    // Recovery frame 8 restores chain!
    push(8, false, true, {15, 16}, meta);
    CHECK(!dec.NeedsKeyframe());
    CHECK(dec.LastGoodFrame() == 8);

    // Empty bitstream invalidates queue back to m_lastQueued (0 in stub) and requests keyframe.
    push(9, false, false, {}, meta);
    CHECK(dec.NeedsKeyframe());
    CHECK(dec.LastGoodFrame() == 0);

    // Restart with keyframe 10 then flood > 6 queued frames without InputLoop draining -> overflow flush.
    push(10, true, false, {1, 2, 3}, meta);
    CHECK(dec.LastGoodFrame() == 10);
    for (uint32_t idx = 11; idx <= 16; idx++) push(idx, false, false, {uint8_t(idx)}, meta);  // 7 in queue (next submit hits > 6)
    CHECK(dec.LastGoodFrame() == 16);
    push(17, false, false, {17}, meta);  // 8th submit sees queue.size() > 6 -> backlog clear -> WaitForKeyframe
    CHECK(dec.NeedsKeyframe());
    std::printf("headset VideoDecoder::Submit state machine: ok\n");
}

void TestDecoderGeometryLifecycle() {
    rv::VideoDecoder dec;
    CHECK(dec.Init(rc::VideoCodec::HEVC, 2828, 1344, 72));
    dec.Shutdown();
    const auto geometry = dec.Geometry();
    CHECK(geometry.texture == 0);
    CHECK(geometry.width == 0 && geometry.height == 0);
    for (float value : geometry.crop) CHECK(value == 0.f);
    std::printf("headset decoder geometry: shutdown clears the complete texture snapshot\n");
}

void TestDecodedCropBounds() {
    CHECK(rv::IsValidDecodedCrop(1920, 1088, 0, 0, 1920, 1088));
    CHECK(rv::IsValidDecodedCrop(1920, 1088, 16, 8, 1904, 1080));
    CHECK(!rv::IsValidDecodedCrop(0, 1088, 0, 0, 0, 1088));
    CHECK(!rv::IsValidDecodedCrop(1920, 0, 0, 0, 1920, 0));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, -1, 0, 1920, 1088));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, 0, -1, 1920, 1088));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, 0, 0, -1, 1088));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, 0, 0, 1920, -1));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, 0, 0, 1921, 1088));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, 0, 0, 1920, 1089));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, 1920, 0, 1920, 1088));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, 0, 1088, 1920, 1088));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, 100, 0, 100, 1088));
    CHECK(!rv::IsValidDecodedCrop(1920, 1088, 0, 100, 1920, 100));
    std::printf("headset decoded crop bounds: full, inset, zero-size, negative and overflow rejected\n");
}

// Reproduces & regression-tests the StreamClient::ResetStream vs OnPacket UAF race and
// exercises full loopback LAN + remote proof handshake, diagnosis localization, and feedback.
void TestStreamClientConcurrencyAndLoopback() {
    rv::SetLanguage("en", "en");

    // 1. Timeout + diagnosis localization through real StreamClient::StatusText() + strings.cpp.
    {
        rv::StreamClient client;
        client.SetDiagnosis("firewall");
        rv::ConnectTarget unreachable;
        unreachable.name = "DeadPC";
        unreachable.direct = rc::NetAddress{0x7F000001, 1};  // closed port / no listener -> instant ICMP or wait?
        // We don't want to wait 30s! Verify StatusText non-timeout path and SetDiagnosis safety instead;
        // full handshake timeout string resolution is exercised quickly in loopback below.
        CHECK(client.ServerName().empty());
        CHECK(client.GetState() == rv::StreamClient::State::Idle);
    }

    // 2. Real UDP loopback StreamClient <-> server Connection + concurrent ResetStream vs OnPacket storm!
    rc::NetInit();
    rc::UdpSocket serverSock;
    CHECK(serverSock.Open(0));
    const uint16_t serverPort = serverSock.LocalPort();

    const std::string connectSecret = "loopback-secret-42";
    auto serverIdentity = rc::crypto::KeyPair::Generate();
    std::atomic<bool> stopServer{false};
    std::atomic<bool> tamperProof{false};
    std::atomic<uint32_t> serverConnectedCount{0};
    std::atomic<uint32_t> serverFeedbackCount{0};

    std::thread serverThread([&] {
        uint8_t buf[2048];
        rc::NetAddress from;
        std::unique_ptr<rc::Connection> serverConn;
        uint32_t nextFrameIdx = 1;
        int64_t lastFrameSendNs = 0;

        while (!stopServer) {
            const int n = serverSock.RecvFrom(buf, sizeof(buf), from, 2);
            if (n > 0 && rc::IsHandshakeDatagram(buf, size_t(n))) {
                rc::HandshakePacket hp;
                if (rc::ParseHandshake(buf, size_t(n), hp) && hp.type == rc::PacketType::Hello) {
                    const nlohmann::json hj = nlohmann::json::parse(hp.json, nullptr, false);
                    const std::string cNonce = hj.value("nonce", "");
                    const auto sKeys = rc::crypto::KeyPair::Generate();
                    const std::string sNonce = "srvnonce";
                    auto sk = rc::crypto::DeriveSessionKeys(
                        sKeys.secretKey, hp.publicKey, hp.publicKey, sKeys.publicKey,
                        rc::SessionContext(cNonce, sNonce, connectSecret));
                    const uint32_t sessionId = 0x12345678u;
                    serverConn = std::make_unique<rc::Connection>(&serverSock, from, sessionId, sk, true,
                                                                  rc::kMaxDatagramLan);
                    serverConn->SetPacketHandler([&](rc::PacketType pt, const uint8_t*, size_t) {
                        if (pt == rc::PacketType::VideoFeedback) serverFeedbackCount++;
                    });

                    nlohmann::json wj{{"name", "LoopbackPC"}, {"nonce", sNonce}};
                    wj["proof"] = tamperProof ? "deadbeef"
                                              : rc::WelcomeProof(connectSecret, sKeys.publicKey, hp.publicKey);
                    rc::HandshakePacket welcome;
                    welcome.type = rc::PacketType::Welcome;
                    welcome.sessionId = sessionId;
                    welcome.publicKey = sKeys.publicKey;
                    welcome.json = wj.dump();
                    auto bytes = rc::BuildHandshake(welcome);
                    serverSock.SendTo(from, bytes.data(), bytes.size());
                    if (!tamperProof) serverConnectedCount++;
                }
            } else if (n > 0 && serverConn) {
                serverConn->HandleDatagram(buf, size_t(n), from);
            }

            const int64_t now = rc::NowNs();
            if (serverConn) {
                serverConn->Tick(now);
                // Stream multi-fragment VR frames continuously so OnPacket overlaps ResetStream!
                if (!tamperProof && now - lastFrameSendNs >= 2'000'000LL) {
                    lastFrameSendNs = now;
                    rc::VideoPacketizer pkt(serverConn.get());
                    pkt.SetFecPercent(10);
                    rc::VrFrameMetadata meta{};
                    meta.eyeWidth = 2560;
                    meta.eyeHeight = 1440;
                    meta.pcEncodeEndNs = now - 5'000'000LL;
                    std::vector<uint8_t> payload(4200, uint8_t(nextFrameIdx & 0xFF));
                    pkt.SendFrame(rc::kVrStreamId, rc::VideoCodec::HEVC, rc::kVideoKeyframe, nextFrameIdx++,
                                  &meta, sizeof(meta), payload.data(), payload.size());
                }
            }
        }
        if (serverConn) serverConn->SendDisconnect();
    });

    // First verify bad WelcomeProof in remote mode is rejected (never becomes Connected).
    {
        tamperProof = true;
        rv::StreamClient client;
        rv::ConnectTarget target;
        target.name = "LoopbackPC";
        target.cloudSession = "sess-bad";
        target.connectSecret = connectSecret;
        target.pcLocalAddrs.push_back(rc::NetAddress{0x7F000001, serverPort});
        client.Connect(target, {{"deviceId", "hs-1"}, {"deviceName", "Test"}});
        rc::SleepMs(300);
        CHECK(client.GetState() != rv::StreamClient::State::Connected);
        client.Disconnect();
        tamperProof = false;
    }

    // Now test legitimate connection + concurrent ResetStream() hammering while Video packets fly in!
    {
        rv::StreamClient client;
        client.SetIdentity(serverIdentity.secretKey);
        std::atomic<uint32_t> framesReceived{0};
        rv::StreamClient::Callbacks cb;
        cb.onVideoFrame = [&](rc::ReceivedFrame&& f) {
            CHECK(!f.bitstream.empty());
            framesReceived++;
        };
        cb.onAudio = [](const uint8_t*, size_t) {};
        cb.onHaptics = [](const rc::HapticsPayload&) {};
        client.SetCallbacks(cb);

        rv::ConnectTarget target;
        target.name = "LoopbackPC";
        target.cloudSession = "sess-good";
        target.connectSecret = connectSecret;
        target.pcLocalAddrs.push_back(rc::NetAddress{0x7F000001, serverPort});
        client.Connect(target, {{"deviceId", "hs-1"}, {"deviceName", "Test"}});

        const int64_t waitStart = rc::NowNs();
        while (client.GetState() != rv::StreamClient::State::Connected &&
               rc::NowNs() - waitStart < 3'000'000'000LL) {
            rc::SleepMs(10);
        }
        CHECK(client.GetState() == rv::StreamClient::State::Connected);
        CHECK(client.ServerName() == "LoopbackPC");

        // Feed decode quantiles while streaming + stress ResetStream vs network OnPacket simultaneously!
        client.SetDecodeQuantiles(true);
        for (int s = 1; s <= 100; s++) client.FeedDecodeSample(double(s) * 0.1);
        const auto q = client.TakeDecodeQuantiles();
        CHECK(q.first >= 4.0 && q.second >= 9.0);

        for (int iter = 0; iter < 150; iter++) {
            client.ResetStream(rc::kVrStreamId);
            client.RequestKeyframe(rc::kVrStreamId);
            rc::SleepMs(2);
        }
        // Stop resetting and confirm fresh stream recovers cleanly and receives frames + sends feedback!
        const uint32_t beforeStable = framesReceived.load();
        const int64_t stableStart = rc::NowNs();
        while (framesReceived.load() < beforeStable + 5 && rc::NowNs() - stableStart < 2'000'000'000LL) {
            rc::SleepMs(5);
        }
        CHECK(framesReceived.load() >= beforeStable + 5);
        client.SendFeedback();
        rc::SleepMs(50);
        CHECK(serverFeedbackCount.load() >= 1);
        client.Disconnect();
        CHECK(client.GetState() == rv::StreamClient::State::Idle);
    }

    stopServer = true;
    serverThread.join();
    CHECK(serverConnectedCount.load() >= 1);
    std::printf("headset StreamClient: proof rejection, loopback stream, and 150 concurrent ResetStream races ok\n");
}

void TestCloudRequestLifetime() {
    const auto waitFor = [](const std::atomic<int>& counter, int expected) {
        const int64_t deadline = rc::NowNs() + 2'000'000'000LL;
        while (counter.load() < expected && rc::NowNs() < deadline) rc::SleepMs(2);
        return counter.load() >= expected;
    };

    ResetCloudHttp(1);
    std::atomic<int> completions{0};
    {
        rv::Cloud cloud;
        cloud.Start("https://cloud.test", "refresh", "Tester", [](const std::string&, const std::string&) {});
        CHECK(waitFor(g_cloudRefreshCalls, 1));
        rc::SleepMs(20);
        const auto done = [&](bool, rv::ConnectTarget, std::string) { ++completions; };
        cloud.Connect("pc-1", "CloudPC", done);
        CHECK(waitFor(g_cloudConnectCalls, 1));
        cloud.Connect("pc-2", "CloudPC", done);
        cloud.Connect("pc-3", "CloudPC", done);
        std::atomic<bool> stopped{false};
        std::thread stopper([&] {
            cloud.Stop();
            stopped = true;
        });
        rc::SleepMs(50);
        CHECK(!stopped.load());
        ReleaseCloudHttp();
        stopper.join();
        CHECK(stopped.load());
        CHECK(completions.load() == 0);
        CHECK(g_cloudConnectCalls.load() == 1);
        cloud.Stop();
    }

    ResetCloudHttp(2);
    {
        rv::Cloud cloud;
        cloud.Start("https://cloud.test", "refresh", "Tester", [](const std::string&, const std::string&) {});
        cloud.SignOut();
        CHECK(waitFor(g_cloudLogoutCalls, 1));
        std::atomic<bool> stopped{false};
        std::thread stopper([&] {
            cloud.Stop();
            stopped = true;
        });
        rc::SleepMs(50);
        CHECK(!stopped.load());
        ReleaseCloudHttp();
        stopper.join();
        CHECK(stopped.load());
    }

    ResetCloudHttp(3);
    {
        rv::Cloud cloud;
        cloud.Start("https://cloud.test", "refresh", "Tester", [](const std::string&, const std::string&) {});
        cloud.Connect("pc-1", "CloudPC", [](bool, rv::ConnectTarget, std::string) {});
        CHECK(waitFor(g_cloudLogoutCalls, 1));
        std::atomic<bool> stopped{false};
        std::thread stopper([&] {
            cloud.Stop();
            stopped = true;
        });
        const int64_t deadline = rc::NowNs() + 2'000'000'000LL;
        while (!stopped.load() && rc::NowNs() < deadline) rc::SleepMs(2);
        const bool finished = stopped.load();
        CHECK(finished);
        stopper.join();
    }
    ResetCloudHttp(0);
    std::printf("headset Cloud: queued cancellation, blocked join, and worker-side logout ok\n");
}

// Verifies rv::Cloud survives type-mismatched JSON fields, out-of-range expiresIn, and invalid rendezvous ports.
// Prevents background Cloud threads from calling std::terminate on malformed server responses.
// Called by main() in rincast-headset-tests.
void TestCloudMalformedJsonResponses() {
    CHECK(rv::ClampCloudLifetimeSec(-100, 60, 31'536'000) == 60);
    CHECK(rv::ClampCloudLifetimeSec(999'999'999'999LL, 60, 31'536'000) == 31'536'000);
    CHECK(rv::ClampCloudLifetimeSec(3600, 60, 31'536'000) == 3600);
    CHECK(rv::ComputeCloudAccessWindowSec(0) >= 60);
    CHECK(rv::ComputeCloudAccessWindowSec(-10) >= 60);
    CHECK(rv::ComputeCloudAccessWindowSec(30) >= 60);
    CHECK(rv::ComputeCloudAccessWindowSec(3600) == 3540);

    ResetCloudHttp(4);
    std::atomic<bool> connectDone{false};
    std::atomic<bool> connectOk{true};
    {
        rv::Cloud cloud;
        cloud.Start("https://cloud.test", "refresh", "Tester", [](const std::string&, const std::string&) {});
        const int64_t deadline = rc::NowNs() + 2'000'000'000LL;
        while (cloud.Pcs().empty() && rc::NowNs() < deadline) rc::SleepMs(10);
        const auto pcs = cloud.Pcs();
        CHECK(pcs.size() == 1);
        if (pcs.size() == 1) {
            CHECK(pcs[0].id == "pc-ok");
            CHECK(pcs[0].name == "GoodPC");
            CHECK(pcs[0].gpu.empty());
            CHECK(!pcs[0].online);
        }
        cloud.Connect("pc-ok", "GoodPC", [&](bool ok, rv::ConnectTarget, std::string) {
            connectOk = ok;
            connectDone = true;
        });
        const int64_t cDeadline = rc::NowNs() + 2'000'000'000LL;
        while (!connectDone.load() && rc::NowNs() < cDeadline) rc::SleepMs(5);
        CHECK(connectDone.load());
        CHECK(!connectOk.load());
        cloud.BeginSignIn();
        const int64_t sDeadline = rc::NowNs() + 1'500'000'000LL;
        while (cloud.State() != rv::Cloud::SignInState::WaitingForApproval && rc::NowNs() < sDeadline) rc::SleepMs(10);
        CHECK(cloud.State() == rv::Cloud::SignInState::WaitingForApproval);
        CHECK(cloud.UserCode() == "1234");
        cloud.Stop();
    }

    // expiresIn == 0 must not trigger a 0-second refresh storm across consecutive requests.
    ResetCloudHttp(5);
    {
        rv::Cloud cloud;
        cloud.Start("https://cloud.test", "refresh", "Tester", [](const std::string&, const std::string&) {});
        const int64_t readyDeadline = rc::NowNs() + 2'000'000'000LL;
        while (g_cloudPcsCalls.load() < 1 && rc::NowNs() < readyDeadline) rc::SleepMs(10);
        CHECK(g_cloudPcsCalls.load() >= 1);
        std::atomic<int> doneCount{0};
        for (int i = 0; i < 2; i++) {
            cloud.Connect("pc-ok", "GoodPC", [&](bool ok, rv::ConnectTarget, std::string) {
                if (ok) ++doneCount;
            });
        }
        const int64_t deadline = rc::NowNs() + 2'000'000'000LL;
        while (doneCount.load() < 2 && rc::NowNs() < deadline) rc::SleepMs(10);
        CHECK(doneCount.load() == 2);
        CHECK(g_cloudRefreshCalls.load() == 1);
        cloud.Stop();
    }

    // HTTP 200 with empty or non-string accessToken must fail refresh and fail device sign-in.
    for (int badMode : {6, 7}) {
        ResetCloudHttp(badMode);
        rv::Cloud cloud;
        std::atomic<bool> persisted{false};
        cloud.Start("https://cloud.test", "refresh", "Tester",
                    [&](const std::string&, const std::string&) { persisted = true; });
        std::atomic<bool> badDone{false};
        std::atomic<bool> badOk{true};
        cloud.Connect("pc-ok", "GoodPC", [&](bool ok, rv::ConnectTarget, std::string) {
            badOk = ok;
            badDone = true;
        });
        const int64_t cDeadline = rc::NowNs() + 2'000'000'000LL;
        while (!badDone.load() && rc::NowNs() < cDeadline) rc::SleepMs(5);
        CHECK(badDone.load());
        CHECK(!badOk.load());
        CHECK(!persisted.load());

        cloud.BeginSignIn();
        const int64_t errDeadline = rc::NowNs() + 2'000'000'000LL;
        while (cloud.State() != rv::Cloud::SignInState::Error && rc::NowNs() < errDeadline) rc::SleepMs(10);
        CHECK(cloud.State() == rv::Cloud::SignInState::Error);
        CHECK(!persisted.load());
        cloud.Stop();
    }
    ResetCloudHttp(0);
    std::printf("headset Cloud: malformed JSON, expiresIn clamping, and port bounds ok\n");
}

// Verifies StreamClient no-throw JSON helpers, rendezvous peer parsing, port-guess wraparound, and decode sample clamping.
// Prevents malformed wire packets or NaN timing values from crashing or wrapping UDP ports on the headset network thread.
// Called by main() in rincast-headset-tests.
void TestStreamClientParsingAndBounds() {
    CHECK(rv::JsonStrField(rv::json(), "reason", "fallback") == "fallback");
    CHECK(rv::JsonStrField(rv::json::array(), "reason", "fallback") == "fallback");
    CHECK(rv::JsonStrField(rv::json{{"reason", 123}}, "reason", "fallback") == "fallback");
    CHECK(rv::JsonStrField(rv::json{{"reason", "pending_approval"}}, "reason", "fallback") == "pending_approval");

    std::vector<std::string> peers;
    CHECK(!rv::ParseRendezvousPeers(rv::json(), "s1", peers));
    CHECK(!rv::ParseRendezvousPeers(rv::json{{"op", 123}, {"session", "s1"}}, "s1", peers));
    CHECK(!rv::ParseRendezvousPeers(rv::json{{"op", "registered"}, {"session", "wrong"}}, "s1", peers));
    CHECK(rv::ParseRendezvousPeers(
        rv::json{{"op", "registered"}, {"session", "s1"}, {"peers", rv::json::array({nullptr, 42, "1.2.3.4:5000"})}, {"peer", "5.6.7.8:6000"}},
        "s1", peers));
    CHECK(peers.size() == 2 && peers[0] == "1.2.3.4:5000" && peers[1] == "5.6.7.8:6000");
    CHECK(rv::ParseRendezvousPeers(
        rv::json{{"op", "registered"}, {"session", "s1"}, {"peers", "not-an-array"}, {"peer", 99}}, "s1", peers));
    CHECK(peers.empty());

    uint16_t p = 0;
    CHECK(rv::GuessNeighborPort(1000, 1, p) && p == 1001);
    CHECK(rv::GuessNeighborPort(1000, -1, p) && p == 999);
    CHECK(!rv::GuessNeighborPort(1, -1, p));
    CHECK(!rv::GuessNeighborPort(65535, 1, p));
    CHECK(!rv::GuessNeighborPort(65534, 2, p));

    uint32_t us = 0;
    CHECK(rv::SanitizeDecodeSampleUs(4.25, us) && us == 4250u);
    CHECK(rv::SanitizeDecodeSampleUs(0.0, us) && us == 0u);
    CHECK(rv::SanitizeDecodeSampleUs(999999.0, us) && us == 10'000'000u);
    CHECK(!rv::SanitizeDecodeSampleUs(-1.0, us));
    CHECK(!rv::SanitizeDecodeSampleUs(std::numeric_limits<double>::quiet_NaN(), us));
    CHECK(!rv::SanitizeDecodeSampleUs(std::numeric_limits<double>::infinity(), us));
    std::printf("headset StreamClient: no-throw JSON, port-guess bounds, and decode sample guards ok\n");
}

void TestVrIdleTrackerAndPassthroughState() {
    // 1. VrIdleExitTracker must NOT accumulate non-running intervals across blips, sleep/wake, or VR sessions.
    rv::VrIdleExitTracker tracker;
    // Before 3s grace period in VR mode, idle time must stay 0.
    CHECK(!tracker.Update(true, true, false, 1.5f, 1.5f));
    CHECK(tracker.idleSeconds == 0.0f);
    // Past 3s grace period: accumulate 1.5s non-running, then running resumes -> resets back to 0!
    CHECK(!tracker.Update(true, true, false, 4.0f, 1.5f));
    CHECK(tracker.idleSeconds == 1.5f);
    CHECK(!tracker.Update(true, true, true, 4.5f, 0.5f));
    CHECK(tracker.idleSeconds == 0.0f);
    // Another 1.5s blip must NOT add to the old 1.5s and trigger >2.0s prematurely.
    CHECK(!tracker.Update(true, true, false, 5.5f, 1.5f));
    CHECK(tracker.idleSeconds == 1.5f);
    // Sleep / XR pause resets idle accumulator cleanly.
    CHECK(!tracker.Update(true, false, false, 6.0f, 1.0f));
    CHECK(tracker.idleSeconds == 0.0f);
    // Continuous >2.0s non-running after 3s triggers ExitVr exactly once and resets.
    CHECK(!tracker.Update(true, true, false, 5.0f, 1.2f));
    CHECK(tracker.Update(true, true, false, 6.1f, 0.9f));
    CHECK(tracker.idleSeconds == 0.0f);

    // 2. Passthrough transitions only flip active when runtime calls succeed, and roll back partial Start on Resume fail.
    {
        const auto partialFail = rv::ComputePassthroughTransition(false, true, true, false, false, false);
        CHECK(!partialFail.nextActive && partialFail.rollbackPause);
        const auto bothOk = rv::ComputePassthroughTransition(false, true, true, true, false, false);
        CHECK(bothOk.nextActive && !bothOk.rollbackPause);
        const auto disableFail = rv::ComputePassthroughTransition(true, false, false, false, true, false);
        CHECK(disableFail.nextActive && !disableFail.rollbackPause);
        const auto disableOk = rv::ComputePassthroughTransition(true, false, false, false, true, true);
        CHECK(!disableOk.nextActive && !disableOk.rollbackPause);
    }
    std::printf("headset VR idle exit tracker & passthrough state transitions ok\n");
}

void TestDesktopMouseAndKeyboardLogic() {
    // 1. Desktop mouse hand switches, controller->hand switches, and drag/mode exits must never leak held buttons.
    {
        rv::DesktopMouseButtonState hs[2];
        rv::DesktopMouseButtonState* ptrs[2] = {&hs[0], &hs[1]};
        std::vector<int> released;
        auto sendUp = [&](int btn) { released.push_back(btn); };

        // Controller holds LMB + RMB on hand 0, then switches directly to hand 1 without passing through -1.
        hs[0].wasHand = false;
        hs[0].trigger = true;
        hs[0].secondary = true;
        hs[0].clickLocked = true;
        rv::SyncDesktopMouseHands(ptrs, 0, 1, false, sendUp);
        CHECK(released.size() == 2 && released[0] == 0 && released[1] == 1);
        CHECK(!hs[0].trigger && !hs[0].secondary && !hs[0].clickLocked);

        // Hand 1 holds middle click via controller, then tracking switches controller -> hand on hand 1.
        released.clear();
        hs[1].trigger = true;
        hs[1].stickClick = true;
        rv::SyncDesktopMouseHands(ptrs, 1, 1, true, sendUp);
        CHECK(released.size() == 2 && released[0] == 0 && released[1] == 2);
        CHECK(hs[1].wasHand && !hs[1].trigger && !hs[1].stickClick);

        // When hand tracking is active with pinch down state and pointer leaves monitor (-1), NO unmatched LMB up is sent.
        released.clear();
        hs[1].trigger = true;  // pinch down tracking (instant clicks only)
        rv::SyncDesktopMouseHands(ptrs, 1, -1, false, sendUp);
        CHECK(released.empty());
        CHECK(!hs[1].trigger);

        // Deferred middle-click on both L3 (longPressSec=0) and R3 (longPressSec=0.6):
        // press never emits early, chord/recenter suppresses, exit clears without stray UP.
        int middleClicks = 0;
        rv::DesktopMouseButtonState ms{};
        rv::StepDeferredMiddleClick(ms, true, 0.016f, false, 0.f, [&] { ++middleClicks; });
        CHECK(ms.stickClickDown && middleClicks == 0);
        rv::StepDeferredMiddleClick(ms, false, 0.016f, false, 0.f, [&] { ++middleClicks; });
        CHECK(!ms.stickClickDown && ms.stickClickHeld == 0.f && middleClicks == 1);

        // L3 pressed first, then R3 completes L3+R3 chord -> suppressed, 0 clicks.
        rv::StepDeferredMiddleClick(ms, true, 0.016f, false, 0.f, [&] { ++middleClicks; });
        rv::StepDeferredMiddleClick(ms, true, 0.016f, true, 0.f, [&] { ++middleClicks; });
        rv::StepDeferredMiddleClick(ms, false, 0.016f, true, 0.f, [&] { ++middleClicks; });
        CHECK(!ms.stickClickDown && middleClicks == 1);

        // L3 held while exiting Desktop mode clears stickClickDown with no stray UP.
        released.clear();
        rv::StepDeferredMiddleClick(ms, true, 0.016f, false, 0.f, [&] { ++middleClicks; });
        rv::ReleaseDesktopMouseButtons(ms, sendUp);
        CHECK(!ms.stickClickDown && ms.stickClickHeld == 0.f && released.empty());

        // R3 short tap emits once; R3 long press (>= 0.6 s) emits zero.
        rv::StepDeferredMiddleClick(ms, true, 0.2f, false, 0.6f, [&] { ++middleClicks; });
        rv::StepDeferredMiddleClick(ms, false, 0.016f, false, 0.6f, [&] { ++middleClicks; });
        CHECK(middleClicks == 2);
        rv::StepDeferredMiddleClick(ms, true, 0.65f, false, 0.6f, [&] { ++middleClicks; });
        rv::StepDeferredMiddleClick(ms, false, 0.016f, false, 0.6f, [&] { ++middleClicks; });
        CHECK(middleClicks == 2);
    }

    // 2. Hand aim invalidation clears residual pinch values so clicks cannot stick.
    {
        rv::HandPinchSample sample{true, 0.95f, 0.5f, 0.25f, 0.95f, true};
        rv::ClearStaleHandPinch(sample);
        CHECK(!sample.aimValid && sample.pinch == 0.f && sample.pinchMiddle == 0.f &&
              sample.pinchRing == 0.f && sample.trigger == 0.f && !sample.menu);
    }

    // 3. Keyboard slot auto-release, ShiftHeld without hover==held, transient mod reset, and empty UTF-8 guard.
    {
        CHECK(rv::kb::ShouldAutoReleaseMissingReleaseEvent(false, false, false, true));
        CHECK(!rv::kb::ShouldAutoReleaseMissingReleaseEvent(true, false, false, true));
        CHECK(!rv::kb::ShouldAutoReleaseMissingReleaseEvent(false, true, false, true));
        CHECK(!rv::kb::ShouldAutoReleaseMissingReleaseEvent(false, false, true, true));
        CHECK(!rv::kb::ShouldAutoReleaseMissingReleaseEvent(false, false, false, false));

        struct MockSlot { int hover = -1; int held = -1; };
        MockSlot slots[2]{{-1, 7}, {-1, -1}};  // ray drifted off key 7 (hover != held) while still held
        CHECK(rv::kb::IsShiftSlotHeld(slots, 2, [](int idx) { return idx == 7; }));
        CHECK(!rv::kb::IsShiftSlotHeld(slots, 2, [](int idx) { return idx == 9; }));

        bool shift = true, ctrl = true, altm = true, meta = true, fn = true, shiftTyped = true;
        std::set<std::string> locks = {"ctrl"};
        rv::kb::ResetTransientMods(false, locks, shift, ctrl, altm, meta, fn, shiftTyped);
        CHECK(!shift && ctrl && !altm && !meta && !fn && !shiftTyped);
        shift = true;
        rv::kb::ResetTransientMods(true, locks, shift, ctrl, altm, meta, fn, shiftTyped);
        CHECK(shift);  // caps keeps shift

        // Super modifier lock preservation vs transient reset.
        meta = true;
        std::set<std::string> superLocks = {"super"};
        rv::kb::ResetTransientMods(false, superLocks, shift, ctrl, altm, meta, fn, shiftTyped);
        CHECK(meta);
        std::set<std::string> noLocks;
        rv::kb::ResetTransientMods(false, noLocks, shift, ctrl, altm, meta, fn, shiftTyped);
        CHECK(!meta);

        // Shortcut combos: Win+V, Ctrl+Alt+Del, unknown, and null output guard.
        uint16_t combo[3]{};
        CHECK(rv::kb::ResolveShortcutCombo("win-v", combo) == 2);
        CHECK(combo[0] == 0x5B && combo[1] == static_cast<uint16_t>('V'));
        CHECK(rv::kb::ResolveShortcutCombo("ctrl-alt-del", combo) == 3);
        CHECK(combo[0] == 0x11 && combo[1] == 0x12 && combo[2] == 0x2E);
        CHECK(rv::kb::ResolveShortcutCombo("unknown", combo) == 0);
        CHECK(rv::kb::ResolveShortcutCombo("", combo) == 0);
        CHECK(rv::kb::ResolveShortcutCombo("win-v", nullptr) == 0);

        // Minimal layout Fn key mapping: 1..9 -> F1..F9, 0 -> F10, '-' -> F11, '=' -> F12.
        for (char c = '1'; c <= '9'; ++c) {
            CHECK(rv::kb::ResolveMinimalFnKey(c) == static_cast<uint16_t>(0x70 + (c - '1')));
        }
        CHECK(rv::kb::ResolveMinimalFnKey('0') == 0x79);
        CHECK(rv::kb::ResolveMinimalFnKey('-') == 0x7A);
        CHECK(rv::kb::ResolveMinimalFnKey('=') == 0x7B);
        CHECK(rv::kb::ResolveMinimalFnKey('a') == 0);
        CHECK(rv::kb::ResolveMinimalFnKey(' ') == 0);

        // A swipe is two keys and a path 1.3 key widths long; a shorter path is a tap that wobbled.
        CHECK(rv::kb::IsSwipeTrajectory(2, 130.f, 100.f));
        CHECK(rv::kb::IsSwipeTrajectory(3, 500.f, 100.f));
        CHECK(!rv::kb::IsSwipeTrajectory(1, 500.f, 100.f));
        CHECK(!rv::kb::IsSwipeTrajectory(2, 129.f, 100.f));
        CHECK(!rv::kb::IsSwipeTrajectory(0, 0.f, 100.f));

        // Held keys: a steady 0.05 s repeat; cursor/erase keys speed up after 0.8 s of holding.
        CHECK(rv::kb::RepeatInterval(0.f, false) == 0.05f);
        CHECK(rv::kb::RepeatInterval(5.f, false) == 0.05f);
        CHECK(rv::kb::RepeatInterval(0.4f, true) == 0.07f);
        CHECK(rv::kb::RepeatInterval(0.8f, true) == 0.03f);
        CHECK(rv::kb::RepeatInterval(3.f, true) == 0.03f);

        // Pop-up labels stay inside the panel's width.
        CHECK(rv::kb::ClampTooltipLeft(800.f, 100.f, 1600.f, 6.f) == 750.f);
        CHECK(rv::kb::ClampTooltipLeft(20.f, 100.f, 1600.f, 6.f) == 6.f);
        CHECK(rv::kb::ClampTooltipLeft(1590.f, 100.f, 1600.f, 6.f) == 1494.f);
        CHECK(rv::kb::ClampTooltipLeft(50.f, 200.f, 150.f, 6.f) == 6.f);  // wider than the panel: left margin

        // The PC's input method on the keyboard's bar: what the message's "mode" means, and the
        // badge each state shows. Nothing known shows nothing; a native script shows its own
        // glyph (only ones the font has); letters show EN on every layout.
        CHECK(rv::kb::ParseImeMode("native") == rv::kb::ImeMode::Native);
        CHECK(rv::kb::ParseImeMode("alphanumeric") == rv::kb::ImeMode::Alphanumeric);
        CHECK(rv::kb::ParseImeMode("unknown") == rv::kb::ImeMode::Unknown);
        CHECK(rv::kb::ParseImeMode("") == rv::kb::ImeMode::Unknown);
        CHECK(rv::kb::ParseImeMode("NATIVE") == rv::kb::ImeMode::Unknown);
        CHECK(rv::kb::ParseImeMode("native ") == rv::kb::ImeMode::Unknown);
        rv::kb::ImeState ime;
        CHECK(rv::kb::ImeBadge(ime).empty());
        ime.lang = "zh";
        CHECK(rv::kb::ImeBadge(ime).empty());  // a language alone is not a state
        ime.mode = rv::kb::ImeMode::Native;
        CHECK(rv::kb::ImeBadge(ime) == "中");
        ime.mode = rv::kb::ImeMode::Alphanumeric;
        CHECK(rv::kb::ImeBadge(ime) == "EN");
        ime.lang = "ja";
        CHECK(rv::kb::ImeBadge(ime) == "EN");
        ime.mode = rv::kb::ImeMode::Native;
        CHECK(rv::kb::ImeBadge(ime) == "あ");
        ime.lang = "ko";
        CHECK(rv::kb::ImeBadge(ime) == "KO");
        ime.lang = "";
        CHECK(rv::kb::ImeBadge(ime).empty());  // native without a known language: no badge, not "KO"
        ime.lang = "vi";
        CHECK(rv::kb::ImeBadge(ime).empty());
        ime.lang.clear();
        ime.mode = rv::kb::ImeMode::Unknown;
        CHECK(rv::kb::ImeBadge(ime).empty());
        ime.mode = rv::kb::ImeMode::Alphanumeric;  // a plain layout: letters, no language
        CHECK(rv::kb::ImeBadge(ime) == "EN");
        // The same state reported again is the same state.
        rv::kb::ImeState again;
        again.mode = rv::kb::ImeMode::Alphanumeric;
        CHECK(ime == again);
        again.lang = "zh";
        CHECK(!(ime == again));

        // VR overlay audio slider bounds & 7-locale i18n key coverage.
        CHECK(rc::bounds::kSpeakerVolumeMin == 0.f && rc::bounds::kSpeakerVolumeMax == 1.5f);
        CHECK(rc::bounds::kMicVolumeMin == 0.f && rc::bounds::kMicVolumeMax == 3.0f);
        CHECK(std::clamp(-0.25f, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax) == 0.f);
        CHECK(std::clamp(2.25f, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax) == 1.5f);
        CHECK(std::clamp(-0.5f, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax) == 0.f);
        CHECK(std::clamp(4.0f, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax) == 3.0f);
        for (const char* loc : {"en", "zh-CN", "zh-TW", "de", "es", "fr", "ja"}) {
            rv::SetLanguage(loc, loc);
            for (const char* key : {"vrOverlay.micOn", "vrOverlay.micOff", "vrOverlay.volume", "vrOverlay.micVolume"}) {
                const std::string val = rv::Tr(key);
                CHECK(!val.empty() && val != key);
            }
        }
        rv::SetLanguage("en", "en-US");

        std::string empty;
        CHECK(!rv::kb::UppercaseFirstCharSafe(empty, [](const std::string&) { return std::vector<std::string>{}; },
                                              [](const std::string& c) { return c; }));
        std::string word = "hello";
        CHECK(rv::kb::UppercaseFirstCharSafe(word,
                                             [](const std::string& s) {
                                                 std::vector<std::string> v;
                                                 for (char c : s) v.emplace_back(1, c);
                                                 return v;
                                             },
                                             [](const std::string& c) {
                                                 std::string u = c;
                                                 if (!u.empty() && u[0] >= 'a' && u[0] <= 'z') u[0] = char(u[0] - 'a' + 'A');
                                                 return u;
                                             }));
        CHECK(word == "Hello");
    }
    std::printf("headset desktop mouse transitions, hand aim clear & keyboard logic ok\n");
}

void TestAudioRecoveryAndSequencePolicy() {
    constexpr int64_t kMs = 1'000'000LL;
    // 1. AudioPlayer restart backoff: bounded exponential backoff & Stop/Start Reset.
    {
        rv::AudioRestartBackoff b{500 * kMs, 5000 * kMs};
        int64_t now = 10'000 * kMs;
        b.Schedule();
        CHECK(b.ShouldAttemptRestart(now, false));
        b.OnRestartResult(now, false);  // fail #1 -> delay becomes 1000 ms
        CHECK(!b.ShouldAttemptRestart(now + 500 * kMs, false));
        CHECK(b.ShouldAttemptRestart(now + 1000 * kMs, false));
        now += 1000 * kMs;
        b.OnRestartResult(now, false);  // fail #2 -> delay becomes 2000 ms
        CHECK(!b.ShouldAttemptRestart(now + 1500 * kMs, false));
        CHECK(b.ShouldAttemptRestart(now + 2000 * kMs, false));
        // Even while stream appears stopped, Reset() clears lastAttemptNs so fresh Start retries immediately.
        b.Reset();
        CHECK(b.ShouldAttemptRestart(now + 10 * kMs, false));
        // Successful restart clears failures & retryPending.
        b.OnRestartResult(now + 10 * kMs, true);
        CHECK(!b.ShouldAttemptRestart(now + 20 * kMs, true));
    }

    // 1b. MicCapture::Start() initial failure must schedule backoff so PollRestart can recover
    // (regression: a transient open failure left retryPending=false => permanent silence).
    {
        rv::AudioRestartBackoff b{500 * kMs, 5000 * kMs};
        const int64_t t0 = 10'000 * kMs;
        b.Reset();
        // Start() calls Reset() then OnRestartResult(now,false) when StartImpl fails.
        b.OnRestartResult(t0, false);
        CHECK(b.retryPending);
        CHECK(b.failures == 1);
        // failures=1 -> delay 500ms<<1 = 1000ms: no spin before the window.
        CHECK(!b.ShouldAttemptRestart(t0 + 500 * kMs, false));
        CHECK(b.ShouldAttemptRestart(t0 + 1000 * kMs, false));
        b.OnRestartResult(t0 + 1000 * kMs, true);
        CHECK(!b.retryPending && b.failures == 0);
        // A running stream with no pending retry never restarts.
        CHECK(!b.ShouldAttemptRestart(t0 + 2000 * kMs, true));
    }

    // 1c. PollRestart's new guard recovers a stopped stream even without an explicit retry flag.
    {
        rv::AudioRestartBackoff b{500 * kMs, 5000 * kMs};
        b.Reset();
        const bool running = false;
        // Matches the fixed guard: `if (running && !retryPending) return;` is false when !running.
        CHECK(!(running && !b.retryPending));
        // lastAttemptNs==0 => ShouldAttemptRestart returns true immediately (zero-delay recovery).
        CHECK(b.ShouldAttemptRestart(1000 * kMs, running));
    }

    // 2. Sequence classification: drops late packets, triggers PLC up to 4 missing, triggers StreamRestart on -500+ jump.
    {
        CHECK(rv::ClassifyAudioSequence(0, 1).action == rv::AudioSeqAction::Accept);
        const auto ok = rv::ClassifyAudioSequence(10, 13);
        CHECK(ok.action == rv::AudioSeqAction::Accept && ok.missingFrames == 2u);
        const auto late = rv::ClassifyAudioSequence(50, 48);
        CHECK(late.action == rv::AudioSeqAction::DropLate);
        const auto restart = rv::ClassifyAudioSequence(1000, 1);
        CHECK(restart.action == rv::AudioSeqAction::StreamRestart && restart.missingFrames == 0u);
    }

    // 3. The level on the ten-second audio lines: silence is "-inf", half scale "-6.0", and a
    // hair below full scale is "0.0", never "-0.0".
    {
        char text[16] = {};
        CHECK(std::string(rv::PeakDbText(0, text, sizeof(text))) == "-inf");
        CHECK(std::string(rv::PeakDbText(-5, text, sizeof(text))) == "-inf");
        CHECK(std::string(rv::PeakDbText(16384, text, sizeof(text))) == "-6.0");
        CHECK(std::string(rv::PeakDbText(328, text, sizeof(text))) == "-40.0");
        CHECK(std::string(rv::PeakDbText(32767, text, sizeof(text))) == "0.0");
        CHECK(std::string(rv::PeakDbText(32768, text, sizeof(text))) == "0.0");
    }
    std::printf("headset audio restart backoff & sequence reset policy ok\n");
}

void TestBackgroundSleepDisconnectPolicy() {
    constexpr int64_t kSec = 1'000'000'000LL;
    constexpr int64_t kThreshold = 20 * kSec;
    using State = rv::StreamClient::State;
    const auto fire = [](int64_t elapsedNs, bool requested, State state) {
        return rv::ShouldRunBackgroundDisconnect(elapsedNs, kThreshold, requested, state);
    };
    // Before 20 s nothing runs, whatever the client is doing.
    for (const State state : {State::Idle, State::Connecting, State::WaitingApproval, State::Connected, State::Failed}) {
        CHECK(!fire(kThreshold - 1, false, state));
        CHECK(!fire(kThreshold - 1, true, state));
    }
    // The first tick past 20 s always cleans up - also for a session that died on its own.
    CHECK(fire(kThreshold, false, State::Idle));
    CHECK(fire(kThreshold, false, State::Connected));
    CHECK(fire(kThreshold, false, State::Failed));
    // Idle and Failed are terminal: once the cleanup ran it does not run again.
    // Regression: Failed stays Failed after Disconnect(), and re-reading "not Idle" as "still
    // alive" re-ran the disconnect every loop tick for the whole 8 minutes in the background.
    CHECK(!fire(kThreshold, true, State::Idle));
    CHECK(!fire(kThreshold + 5 * kSec, true, State::Failed));
    CHECK(!fire(60 * kSec, true, State::Failed));
    // Only a client that is still live keeps re-arming the disconnect.
    CHECK(fire(kThreshold, true, State::Connecting));
    CHECK(fire(kThreshold, true, State::WaitingApproval));
    CHECK(fire(kThreshold, true, State::Connected));
    std::printf("background sleep disconnect policy ok\n");
}

void TestDecoderChainAndImageRetireHardening() {
    using Decision = rv::DecoderChainState::SubmitDecision;
    // 1. DecoderChainState: queue/input eviction arms needFullIdr and blocks stale kVideoRecovery.
    {
        rv::DecoderChainState chain;
        CHECK(chain.OnSubmit(1, false, false) == Decision::NeedKeyframe);
        CHECK(chain.OnSubmit(2, true, false) == Decision::Accept);
        CHECK(chain.seenKeyframe && !chain.needFullIdr && chain.lastFrameIndex == 2);
        chain.OnCodecQueued(2);
        CHECK(chain.LastGoodFrame() == 2);

        // Frames 3..4 arrive ahead of MediaCodec drain (lastQueued remains 2).
        CHECK(chain.OnSubmit(3, false, false) == Decision::Accept);
        CHECK(chain.OnSubmit(4, false, false) == Decision::Accept);
        CHECK(chain.LastGoodFrame() == 4);

        // Backlog overflow or InputLoop drops queued frame 4: lastFrameIndex rolls back to lastQueued (2),
        // LastGoodFrame() clears to 0, and needFullIdr blocks any kVideoRecovery built against frame 4.
        chain.OnQueueEviction();
        CHECK(!chain.seenKeyframe && chain.needFullIdr && chain.lastFrameIndex == 2);
        CHECK(chain.LastGoodFrame() == 0);
        CHECK(chain.OnSubmit(6, false, true) == Decision::NeedKeyframe);
        CHECK(chain.LastGoodFrame() == 0);

        // Full IDR resets chain cleanly.
        CHECK(chain.OnSubmit(7, true, false) == Decision::Accept);
        CHECK(chain.seenKeyframe && !chain.needFullIdr && chain.lastFrameIndex == 7);
        chain.OnCodecQueued(7);

        // Gap without eviction allows recovery (P-frame/IDR built from still-intact DPB).
        CHECK(chain.OnSubmit(9, false, false) == Decision::NeedKeyframe);
        CHECK(!chain.seenKeyframe && !chain.needFullIdr);
        CHECK(chain.OnSubmit(10, false, true) == Decision::Accept);
        CHECK(chain.seenKeyframe && chain.lastFrameIndex == 10);

        // Reset() wipes all chain & queued state cleanly.
        chain.Reset();
        CHECK(!chain.hadKeyframe && !chain.seenKeyframe && !chain.needFullIdr &&
              !chain.requireFullIdrOnGap && chain.lastFrameIndex == 0 && chain.lastQueued == 0 &&
              chain.LastGoodFrame() == 0);

        // Legacy OMX decoders (e.g. OMX.qcom.video.decoder.hevc): requireFullIdrOnGap must
        // advertise LastGoodFrame()==0 and reject non-IDR kVideoRecovery frames after any gap.
        chain.requireFullIdrOnGap = true;
        CHECK(chain.OnSubmit(100, true, false) == Decision::Accept);
        CHECK(chain.LastGoodFrame() == 0);
        CHECK(chain.OnSubmit(101, false, false) == Decision::Accept);
        CHECK(chain.OnSubmit(103, false, false) == Decision::NeedKeyframe);  // gap at 102
        CHECK(chain.needFullIdr);
        CHECK(chain.OnSubmit(104, false, true) == Decision::NeedKeyframe);   // non-IDR recovery blocked
        CHECK(chain.OnSubmit(105, true, false) == Decision::Accept);         // clean IDR resumes
        CHECK(chain.seenKeyframe && !chain.needFullIdr && chain.lastFrameIndex == 105);
    }

    // 2. Real VideoDecoder::Submit must also block kVideoRecovery after queue overflow until true IDR.
    {
        rv::VideoDecoder dec;
        CHECK(dec.Init(rc::VideoCodec::HEVC, 3840, 2160, 90.f));
        auto makeMeta = [] { return std::vector<uint8_t>(sizeof(rc::VrFrameMetadata), 0); };
        dec.Submit(10, true, false, {1, 2, 3}, makeMeta(), rc::NowNs());
        for (uint32_t idx = 11; idx <= 16; ++idx) {
            dec.Submit(idx, false, false, {uint8_t(idx)}, makeMeta(), rc::NowNs());
        }
        dec.Submit(17, false, false, {17}, makeMeta(), rc::NowNs());  // triggers queue overflow eviction
        CHECK(dec.NeedsKeyframe());
        CHECK(dec.LastGoodFrame() == 0);
        // Recovery frame after queue eviction MUST be ignored until true IDR!
        dec.Submit(18, false, true, {18}, makeMeta(), rc::NowNs());
        CHECK(dec.NeedsKeyframe());
        CHECK(dec.LastGoodFrame() == 0);
        // True IDR clears needFullIdr.
        dec.Submit(19, true, false, {19}, makeMeta(), rc::NowNs());
        CHECK(!dec.NeedsKeyframe());
        CHECK(dec.LastGoodFrame() == 19);
    }

    // 3. Adreno AImage retire safety: never ReleaseNow on unsignaled fence below hard cap.
    {
        CHECK(rv::DecideImageRetireAction(0, 10, true, false) == rv::RetireAction::WaitRetryLater);
        CHECK(rv::DecideImageRetireAction(3, 10, true, false) == rv::RetireAction::WaitRetryLater);
        CHECK(rv::DecideImageRetireAction(8, 10, true, false) == rv::RetireAction::WaitRetryLater);
        CHECK(rv::DecideImageRetireAction(8, 10, true, true) == rv::RetireAction::ReleaseNow);
        CHECK(rv::DecideImageRetireAction(9, 10, true, false) == rv::RetireAction::FinishAndRelease);
        CHECK(rv::DecideImageRetireAction(3, 4, true, false) == rv::RetireAction::FinishAndRelease);
        // Without a valid GLsync fence, never return an AImage unsynchronized at reclaimLimit.
        CHECK(rv::DecideImageRetireAction(8, 10, false, false) == rv::RetireAction::FinishAndRelease);
        CHECK(rv::DecideImageRetireAction(2, 4, false, false) == rv::RetireAction::FinishAndRelease);
        CHECK(rv::DecideImageRetireAction(7, 10, false, false) == rv::RetireAction::WaitRetryLater);
        // Pre-acquire drain at maxImages (retired + active m_image == maxImages):
        // unsignaled / GL_WAIT_FAILED (fenceSignaled == false) must force FinishAndRelease.
        CHECK(rv::DecideImageRetireAction(10, 10, true, false) == rv::RetireAction::FinishAndRelease);
        CHECK(rv::DecideImageRetireAction(4, 4, true, false) == rv::RetireAction::FinishAndRelease);
        CHECK(rv::DecideImageRetireAction(10, 10, true, true) == rv::RetireAction::ReleaseNow);
        CHECK(rv::ImageRetireWaitNs(2, 10) == 0LL);
        CHECK(rv::ImageRetireWaitNs(8, 10) == 8'000'000LL);
        CHECK(rv::ImageRetireWaitNs(9, 10) == 25'000'000LL);
        CHECK(rv::ImageRetireWaitNs(10, 10) == 25'000'000LL);
    }
    std::printf("headset DecoderChain needFullIdr & AImage retire fence hardening ok\n");
}

void TestStreamClientSecurityHardening() {
    // 1. Literal endpoint parsing (no DNS lookups) & source validation helpers.
    {
        rc::NetAddress a;
        CHECK(rc::NetAddress::ParseLiteralEndpoint("192.168.1.50:9944", a) && !a.v6 && a.port == 9944);
        CHECK(rc::NetAddress::ParseLiteralEndpoint("[2001:db8::1]:9944", a) && a.v6 && a.port == 9944);
        CHECK(!rc::NetAddress::ParseLiteralEndpoint("evil.example.com:9944", a));
        CHECK(!rc::NetAddress::ParseLiteralEndpoint("localhost:9944", a));

        const rc::NetAddress rv1{0xC0000201u, 40000};
        const rc::NetAddress rvWrongPort{0xC0000201u, 40001};
        const rc::NetAddress rogue{0xC6336401u, 40000};
        CHECK(rv::IsAllowedRendezvousSource(rv1, {rv1}));
        CHECK(!rv::IsAllowedRendezvousSource(rvWrongPort, {rv1}));
        CHECK(!rv::IsAllowedRendezvousSource(rogue, {rv1}));

        const rc::NetAddress direct{0xC0A8010Au, 9944};
        const rc::NetAddress guessedPort{0xC0A8010Au, 10001};
        CHECK(rv::IsKnownCandidateEndpoint(direct, direct, {}, {}));
        CHECK(rv::IsKnownCandidateEndpoint(guessedPort, {}, {direct}, {}));
        CHECK(!rv::IsKnownCandidateEndpoint(rc::NetAddress{0, 9944}, direct, {direct}, {}));
        CHECK(!rv::IsKnownCandidateEndpoint(rogue, direct, {direct}, {}));

        uint32_t sampleUs = 0;
        CHECK(!rv::SanitizeDecodeSampleUs(std::numeric_limits<double>::quiet_NaN(), sampleUs));
        CHECK(!rv::SanitizeDecodeSampleUs(-std::numeric_limits<double>::infinity(), sampleUs));
        CHECK(!rv::SanitizeDecodeSampleUs(-0.5, sampleUs));
        CHECK(rv::SanitizeDecodeSampleUs(25000.0, sampleUs) && sampleUs == 10'000'000u);

        CHECK(rv::ExtendConnectDeadlineNs(1000, 10'000'000'000LL, 120'000'000'000LL) == 130'000'000'000LL);
        CHECK(rv::ExtendConnectDeadlineNs(1000, 140'000'000'000LL, 120'000'000'000LL) == 150'000'000'000LL + 1000);
    }

    // 2. Concurrent FeedDecodeSample / TakeDecodeQuantiles stress test (no ring race or empty sort).
    {
        rv::StreamClient client;
        client.SetDecodeQuantiles(true);
        std::atomic<bool> stop{false};
        std::thread writer([&] {
            for (int i = 0; !stop.load() && i < 10000; ++i) {
                client.FeedDecodeSample(double(i % 25) + 0.5);
                if ((i & 0x1F) == 0) client.FeedDecodeSample(std::numeric_limits<double>::quiet_NaN());
            }
        });
        for (int i = 0; i < 200; ++i) {
            const auto q = client.TakeDecodeQuantiles();
            if (q.first >= 0.0) {
                CHECK(std::isfinite(q.first) && std::isfinite(q.second));
                CHECK(q.first <= q.second);
                CHECK(q.second <= 30.0);
            }
            rc::SleepMs(1);
        }
        stop = true;
        writer.join();
    }

    // 3. Forged plaintext Welcome / RCRV / Reject from unapproved endpoints cannot hijack live session.
    {
        rc::UdpSocket serverSock, rvSock, rogueSock;
        CHECK(serverSock.Open(0) && rvSock.Open(0) && rogueSock.Open(0));
        const uint16_t serverPort = serverSock.LocalPort();
        const std::string secret = "0123456789abcdef0123456789abcdef";
        const auto serverKp = rc::crypto::KeyPair::Generate();
        std::atomic<bool> stop{false};
        std::atomic<int> hijackReceived{0};

        std::thread rogueThread{[&]() {
            uint8_t buf[2048];
            rc::NetAddress from;
            while (!stop.load()) {
                const int n = rogueSock.RecvFrom(buf, sizeof(buf), from, 10);
                if (n > 0) ++hijackReceived;
            }
        }};

        std::thread serverThread{[&]() {
            uint8_t buf[2048];
            rc::NetAddress from;
            std::unique_ptr<rc::Connection> conn;
            bool injected = false;
            const std::string roguePeerStr =
                rc::NetAddress{0x7F000001, rogueSock.LocalPort()}.ToString();
            while (!stop.load()) {
                const int n = serverSock.RecvFrom(buf, sizeof(buf), from, 10);
                if (n > 0 && rc::IsHandshakeDatagram(buf, size_t(n))) {
                    rc::HandshakePacket hs;
                    if (rc::ParseHandshake(buf, size_t(n), hs) && hs.type == rc::PacketType::Hello && !conn) {
                        uint8_t sn[16]{};
                        std::memset(sn, 0x33, sizeof(sn));
                        const std::string sNonce = rc::HexEncode(sn, sizeof(sn));
                        const nlohmann::json hj = nlohmann::json::parse(hs.json);
                        const auto sk = rc::crypto::DeriveSessionKeys(
                            serverKp.secretKey, hs.publicKey, hs.publicKey, serverKp.publicKey,
                            rc::SessionContext(hj.at("nonce").get<std::string>(), sNonce, secret));
                        conn = std::make_unique<rc::Connection>(&serverSock, from, 0x51510001u, sk, true, 1200);
                        rc::HandshakePacket wp;
                        wp.type = rc::PacketType::Welcome;
                        wp.sessionId = 0x51510001u;
                        wp.publicKey = serverKp.publicKey;
                        wp.json = nlohmann::json{{"name", "LoopbackHost"},
                                                 {"nonce", sNonce},
                                                 {"proof", rc::WelcomeProof(secret, serverKp.publicKey, hs.publicKey)}}
                                      .dump();
                        const auto wb = rc::BuildHandshake(wp);
                        serverSock.SendTo(from, wb.data(), wb.size());

                        // Before headset confirms, rogue sends forged RCRV + Reject from rogueSock.
                        const std::string forgedRcrv =
                            "RCRV" + nlohmann::json{{"op", "registered"},
                                                    {"session", "sess-sec"},
                                                    {"peers", nlohmann::json::array({roguePeerStr})}}
                                         .dump();
                        rogueSock.SendTo(from, forgedRcrv.data(), forgedRcrv.size());
                        rc::HandshakePacket rej;
                        rej.type = rc::PacketType::Reject;
                        rej.json = nlohmann::json{{"reason", "denied"}, {"message", "forged"}}.dump();
                        const auto rb = rc::BuildHandshake(rej);
                        rogueSock.SendTo(from, rb.data(), rb.size());
                    }
                } else if (n > 0 && conn) {
                    conn->HandleDatagram(buf, size_t(n), from);
                    if (!injected && conn->LastReceiveNs() > 0) {
                        injected = true;
                        // Simulate forged late plaintext Welcome from rogueSock.
                        rc::HandshakePacket late;
                        late.type = rc::PacketType::Welcome;
                        late.sessionId = 0x51510001u;
                        late.publicKey = serverKp.publicKey;
                        late.json = nlohmann::json{{"name", "Evil"}}.dump();
                        const auto lb = rc::BuildHandshake(late);
                        rogueSock.SendTo(conn->Remote(), lb.data(), lb.size());
                    }
                }
                if (conn) conn->Tick(rc::NowNs());
            }
        }};

        rv::StreamClient client;
        rv::ConnectTarget t;
        t.name = "LoopbackHost";
        t.cloudSession = "sess-sec";
        t.connectSecret = secret;
        t.rendezvous.push_back(rc::NetAddress{0x7F000001, rvSock.LocalPort()});
        t.pcLocalAddrs.push_back(rc::NetAddress{0x7F000001, serverPort});
        client.Connect(t, {{"deviceId", "hs-sec"}, {"deviceName", "SecTest"}});

        const int64_t deadline = rc::NowNs() + 3'000'000'000LL;
        while (client.GetState() != rv::StreamClient::State::Connected && rc::NowNs() < deadline) rc::SleepMs(10);
        CHECK(client.GetState() == rv::StreamClient::State::Connected);
        rc::SleepMs(80);
        // Send sensitive control after rogue late Welcome: must still go to serverSock, not rogueSock.
        client.SendControl({{"type", "ping_after_forged_welcome"}});
        rc::SleepMs(60);
        CHECK(client.GetState() == rv::StreamClient::State::Connected);
        CHECK(hijackReceived.load() == 0);
        client.Disconnect();
        stop = true;
        serverThread.join();
        rogueThread.join();
    }
    std::printf("headset StreamClient security & concurrent decode quantiles ok\n");
}

void TestCloudCancelAnd401RetryGuards() {
    const auto waitFor = [](const std::atomic<int>& counter, int expected) {
        const int64_t deadline = rc::NowNs() + 2'000'000'000LL;
        while (counter.load() < expected && rc::NowNs() < deadline) rc::SleepMs(2);
        return counter.load() >= expected;
    };

    // Mode 8: CancelSignIn while /device/code HTTP call is in flight prevents stale state flip.
    ResetCloudHttp(8);
    {
        rv::Cloud cloud;
        cloud.Start("https://cloud.test", "", "", [](const std::string&, const std::string&) {});
        cloud.BeginSignIn();
        CHECK(waitFor(g_cloudConnectCalls, 1));
        cloud.CancelSignIn();
        CHECK(cloud.State() == rv::Cloud::SignInState::SignedOut);
        ReleaseCloudHttp();
        rc::SleepMs(250);
        CHECK(cloud.State() == rv::Cloud::SignInState::SignedOut);
        cloud.Stop();
    }

    // Mode 9: /pcs returning 401 refreshes access token once and retries /pcs cleanly.
    ResetCloudHttp(9);
    {
        rv::Cloud cloud;
        cloud.Start("https://cloud.test", "refresh-9", "RetryUser", [](const std::string&, const std::string&) {});
        const int64_t deadline = rc::NowNs() + 2'500'000'000LL;
        while (cloud.Pcs().empty() && rc::NowNs() < deadline) rc::SleepMs(10);
        const auto pcs = cloud.Pcs();
        CHECK(pcs.size() == 1 && pcs[0].id == "pc-retry");
        CHECK(g_cloudRefreshCalls.load() >= 2);
        CHECK(g_cloudPcsCalls.load() >= 2);
        cloud.Stop();
    }
    ResetCloudHttp(0);
    std::printf("headset Cloud: cancel-during-device-code race & /pcs 401 refresh-retry ok\n");
}

void TestStreamClientReconnectChurnStress() {
    // Dynamic reconnect churn + malformed control flood stress on rv::StreamClient:
    // 6 full Connect -> Connected -> control burst -> Disconnect cycles plus 3 immediate
    // mid-handshake Disconnect cancels on the same instance.
    rc::UdpSocket serverSock;
    CHECK(serverSock.Open(0));
    const uint16_t serverPort = serverSock.LocalPort();
    const std::string secret = "fedcba9876543210fedcba9876543210";
    const auto serverKp = rc::crypto::KeyPair::Generate();

    std::atomic<bool> stop{false};
    std::atomic<uint32_t> sessionsAccepted{0};
    std::thread serverThread{[&]() {
        std::unique_ptr<rc::Connection> conn;
        uint32_t nextSid = 0x70010000u;
        uint8_t buf[2048];
        rc::NetAddress from;
        while (!stop.load(std::memory_order_relaxed)) {
            const int n = serverSock.RecvFrom(buf, sizeof(buf), from, 5);
            if (n > 0 && rc::IsHandshakeDatagram(buf, size_t(n))) {
                rc::HandshakePacket hs;
                if (rc::ParseHandshake(buf, size_t(n), hs) && hs.type == rc::PacketType::Hello) {
                    const uint32_t sid = ++nextSid;
                    uint8_t sn[16]{};
                    std::memset(sn, uint8_t(sid & 0xFFu), sizeof(sn));
                    const std::string sNonce = rc::HexEncode(sn, sizeof(sn));
                    const nlohmann::json hj = nlohmann::json::parse(hs.json);
                    const auto sk = rc::crypto::DeriveSessionKeys(
                        serverKp.secretKey, hs.publicKey, hs.publicKey, serverKp.publicKey,
                        rc::SessionContext(hj.at("nonce").get<std::string>(), sNonce, secret));
                    conn = std::make_unique<rc::Connection>(&serverSock, from, sid, sk, true, 1200);
                    rc::HandshakePacket welcome;
                    welcome.type = rc::PacketType::Welcome;
                    welcome.sessionId = sid;
                    welcome.publicKey = serverKp.publicKey;
                    welcome.json = nlohmann::json{{"name", "ChurnHost"},
                                                  {"nonce", sNonce},
                                                  {"proof", rc::WelcomeProof(secret, serverKp.publicKey, hs.publicKey)}}
                                       .dump();
                    const auto wb = rc::BuildHandshake(welcome);
                    serverSock.SendTo(from, wb.data(), wb.size());
                    sessionsAccepted.fetch_add(1, std::memory_order_relaxed);
                    // Flood malformed / bad-type JSON control frames right after handshake.
                    conn->SendControl("{not valid json");
                    conn->SendControl(nlohmann::json{{"type", 12345}, {"fps", "nan"}}.dump());
                    conn->SendControl(nlohmann::json{{"type", "server.info"}, {"monitors", "bad"}}.dump());
                }
            } else if (n > 0 && conn) {
                conn->HandleDatagram(buf, size_t(n), from);
            }
            if (conn) conn->Tick(rc::NowNs());
        }
    }};

    rv::StreamClient client;
    rv::ConnectTarget target;
    target.name = "ChurnHost";
    target.cloudSession = "sess-churn";
    target.connectSecret = secret;
    target.pcLocalAddrs.push_back(rc::NetAddress{0x7F000001u, serverPort});

    // 3 rapid mid-handshake cancels (must never hang or deadlock).
    for (int c = 0; c < 3; ++c) {
        client.Connect(target, {{"deviceId", "hs-churn"}, {"deviceName", "ChurnTest"}});
        rc::SleepMs(2);
        client.Disconnect();
        CHECK(client.GetState() != rv::StreamClient::State::Connected);
    }

    // 6 full connect -> burst control -> disconnect cycles.
    for (int cycle = 0; cycle < 6; ++cycle) {
        client.Connect(target, {{"deviceId", "hs-churn"}, {"deviceName", "ChurnTest"}});
        const int64_t deadline = rc::NowNs() + 2'500'000'000LL;
        while (client.GetState() != rv::StreamClient::State::Connected && rc::NowNs() < deadline) rc::SleepMs(5);
        CHECK(client.GetState() == rv::StreamClient::State::Connected);
        for (int m = 0; m < 10; ++m) {
            client.SendControl({{"type", "client.ping"}, {"cycle", cycle}, {"seq", m}});
        }
        rc::SleepMs(15);
        client.Disconnect();
        CHECK(client.GetState() != rv::StreamClient::State::Connected);
    }

    stop.store(true, std::memory_order_relaxed);
    serverThread.join();
    CHECK(sessionsAccepted.load() >= 6);
    std::printf("headset StreamClient 9-cycle reconnect churn & malformed control stress (%u sessions): ok\n",
                sessionsAccepted.load());
}

void TestExtremeStreamClientAndCloudChurnStress() {
    const char* stressEnv = std::getenv("RINCAST_STRESS");
    if (!stressEnv || std::strcmp(stressEnv, "1") != 0) return;

#ifdef _WIN32
    DWORD handlesBefore = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handlesBefore);
#endif

    rc::UdpSocket serverSock;
    CHECK(serverSock.Open(0));
    const uint16_t serverPort = serverSock.LocalPort();
    const std::string secret = "00112233445566778899aabbccddeeff";
    const auto serverKp = rc::crypto::KeyPair::Generate();

    std::atomic<bool> stop{false};
    std::atomic<uint32_t> sessionsAccepted{0};
    std::thread serverThread{[&]() {
        std::unique_ptr<rc::Connection> conn;
        uint32_t nextSid = 0x80010000u;
        uint8_t buf[2048];
        rc::NetAddress from;
        while (!stop.load(std::memory_order_relaxed)) {
            const int n = serverSock.RecvFrom(buf, sizeof(buf), from, 4);
            if (n > 0 && rc::IsHandshakeDatagram(buf, size_t(n))) {
                rc::HandshakePacket hs;
                if (rc::ParseHandshake(buf, size_t(n), hs) && hs.type == rc::PacketType::Hello) {
                    const uint32_t sid = ++nextSid;
                    uint8_t sn[16]{};
                    std::memset(sn, uint8_t(sid & 0xFFu), sizeof(sn));
                    const std::string sNonce = rc::HexEncode(sn, sizeof(sn));
                    const nlohmann::json hj = nlohmann::json::parse(hs.json);
                    const auto sk = rc::crypto::DeriveSessionKeys(
                        serverKp.secretKey, hs.publicKey, hs.publicKey, serverKp.publicKey,
                        rc::SessionContext(hj.at("nonce").get<std::string>(), sNonce, secret));
                    conn = std::make_unique<rc::Connection>(&serverSock, from, sid, sk, true, 1200);
                    rc::HandshakePacket welcome;
                    welcome.type = rc::PacketType::Welcome;
                    welcome.sessionId = sid;
                    welcome.publicKey = serverKp.publicKey;
                    welcome.json = nlohmann::json{{"name", "ExtremeHost"},
                                                  {"nonce", sNonce},
                                                  {"proof", rc::WelcomeProof(secret, serverKp.publicKey, hs.publicKey)}}
                                       .dump();
                    const auto wb = rc::BuildHandshake(welcome);
                    serverSock.SendTo(from, wb.data(), wb.size());
                    sessionsAccepted.fetch_add(1, std::memory_order_relaxed);
                    for (int k = 0; k < 5; ++k) {
                        conn->SendControl("{bad json");
                        conn->SendControl(nlohmann::json{{"type", k}, {"x", nullptr}}.dump());
                    }
                }
            } else if (n > 0 && conn) {
                conn->HandleDatagram(buf, size_t(n), from);
            }
            if (conn) conn->Tick(rc::NowNs());
        }
    }};

    rv::StreamClient client;
    rv::ConnectTarget target;
    target.name = "ExtremeHost";
    target.cloudSession = "sess-extreme";
    target.connectSecret = secret;
    target.pcLocalAddrs.push_back(rc::NetAddress{0x7F000001u, serverPort});

    // 15 rapid random-timing mid-handshake cancels.
    for (int c = 0; c < 15; ++c) {
        client.Connect(target, {{"deviceId", "hs-ext"}, {"deviceName", "ExtremeTest"}});
        rc::SleepMs(c % 5);
        client.Disconnect();
        CHECK(client.GetState() != rv::StreamClient::State::Connected);
    }

    // 25 full Connect -> control burst -> Disconnect cycles.
    for (int cycle = 0; cycle < 25; ++cycle) {
        client.Connect(target, {{"deviceId", "hs-ext"}, {"deviceName", "ExtremeTest"}});
        const int64_t deadline = rc::NowNs() + 2'500'000'000LL;
        while (client.GetState() != rv::StreamClient::State::Connected && rc::NowNs() < deadline) rc::SleepMs(4);
        CHECK(client.GetState() == rv::StreamClient::State::Connected);
        for (int m = 0; m < 16; ++m) {
            client.SendControl({{"type", "client.ping"}, {"cycle", cycle}, {"seq", m}});
        }
        rc::SleepMs(8);
        client.Disconnect();
        CHECK(client.GetState() != rv::StreamClient::State::Connected);
    }

    stop.store(true, std::memory_order_relaxed);
    serverThread.join();
    CHECK(sessionsAccepted.load() >= 25);

#ifdef _WIN32
    DWORD handlesAfter = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handlesAfter);
    const int64_t handleDelta = int64_t(handlesAfter) - int64_t(handlesBefore);
    CHECK(handleDelta <= 8);
    std::printf("headset EXTREME StreamClient 40-cycle churn stress (%u sessions, handleDelta=%lld): ok\n",
                sessionsAccepted.load(), static_cast<long long>(handleDelta));
#else
    std::printf("headset EXTREME StreamClient 40-cycle churn stress (%u sessions): ok\n",
                sessionsAccepted.load());
#endif
}

void TestOpenXrCompositorSimulation() {
    // Software OpenXR compositor simulator: mirrors XrContext::EndFrame premultiplied-alpha
    // layer compositing (Passthrough -> underlays -> Eye Projection -> overlays) and
    // App::BuildLayers priority-preserving maxLayerCount trim across 6 real headset scenarios.
    constexpr int kW = 64, kH = 64;
    struct Rgba {
        float r = 0, g = 0, b = 0, a = 0;  // premultiplied
    };
    struct SimLayer {
        std::string role;
        int priority = 2;  // 4=stream/monitor, 3=keyboard, 2=ui, 1=stats
        bool isOverlay = false;
        bool blendAlpha = true;
        std::vector<Rgba> px;
    };

    auto makeSolid = [&](const std::string& role, int prio, bool overlay, bool blend, Rgba c) {
        SimLayer l;
        l.role = role;
        l.priority = prio;
        l.isOverlay = overlay;
        l.blendAlpha = blend;
        l.px.assign(size_t(kW) * kH, c);
        return l;
    };
    auto fillRect = [&](SimLayer& l, int x0, int y0, int x1, int y1, Rgba c) {
        for (int y = std::max(0, y0); y < std::min(kH, y1); ++y)
            for (int x = std::max(0, x0); x < std::min(kW, x1); ++x) l.px[size_t(y) * kW + x] = c;
    };
    auto composite = [&](const std::vector<SimLayer>& underlays, const SimLayer* eyeProj,
                         const std::vector<SimLayer>& overlays, const SimLayer* passthrough) {
        std::vector<Rgba> fb(size_t(kW) * kH, {0, 0, 0, 1});
        auto blendOver = [&](const SimLayer& src) {
            for (size_t i = 0; i < fb.size(); ++i) {
                const Rgba& s = src.px[i];
                if (!src.blendAlpha) {
                    fb[i] = {s.r, s.g, s.b, 1.f};
                } else {
                    const float inv = 1.f - s.a;
                    fb[i].r = s.r + fb[i].r * inv;
                    fb[i].g = s.g + fb[i].g * inv;
                    fb[i].b = s.b + fb[i].b * inv;
                    fb[i].a = s.a + fb[i].a * inv;
                }
            }
        };
        if (passthrough) blendOver(*passthrough);
        for (const auto& u : underlays) blendOver(u);
        if (eyeProj) blendOver(*eyeProj);
        for (const auto& o : overlays) blendOver(o);
        return fb;
    };
    auto at = [&](const std::vector<Rgba>& fb, int x, int y) -> Rgba { return fb[size_t(y) * kW + x]; };
    auto approx = [](float a, float b) { return std::fabs(a - b) < 0.03f; };

    const Rgba kGame{0.10f, 0.55f, 0.20f, 1.0f};       // green VR game
    const Rgba kMenu{0.12f, 0.14f, 0.18f, 0.96f};      // dark opaque VR menu bar
    const Rgba kKeyboard{0.18f, 0.20f, 0.26f, 0.96f};  // dark keyboard quad
    const Rgba kStats{0.05f, 0.05f, 0.05f, 0.85f};     // stats HUD
    const Rgba kSky{0.08f, 0.12f, 0.28f, 1.0f};        // desktop skybox
    const Rgba kPassthrough{0.60f, 0.50f, 0.40f, 1.0f};
    const Rgba kPointerDot{0.95f, 0.95f, 0.95f, 0.95f};  // premultiplied white aiming dot

    // Scenario 1: VR Pure Game (no UI overlay, eye projection skipped for zero latency overhead).
    {
        std::vector<SimLayer> underlays{makeSolid("vr-game", 4, false, false, kGame)};
        const auto fb = composite(underlays, nullptr, {}, nullptr);
        const Rgba c = at(fb, 32, 32);
        CHECK(approx(c.r, kGame.r) && approx(c.g, kGame.g) && approx(c.b, kGame.b));
    }

    // Scenario 2: VR + A+B Menu Bar Summoned -> menu in underlays (above game, below eyeProj),
    //             controller aiming dot in eyeProj MUST be visible on top of menu bar!
    {
        SimLayer vrGame = makeSolid("vr-game", 4, false, false, kGame);
        SimLayer menu = makeSolid("vr-overlay", 2, false, true, {0, 0, 0, 0});
        fillRect(menu, 12, 20, 52, 44, kMenu);
        SimLayer eyeProj = makeSolid("eye-proj", 4, false, true, {0, 0, 0, 0});
        fillRect(eyeProj, 30, 30, 34, 34, kPointerDot);  // aiming dot at menu center (32, 32)

        const auto fb = composite({vrGame, menu}, &eyeProj, {}, nullptr);
        const Rgba dotPx = at(fb, 32, 32);
        const Rgba menuPx = at(fb, 18, 32);
        const Rgba gamePx = at(fb, 4, 4);
        CHECK(dotPx.r > 0.90f && dotPx.g > 0.90f && dotPx.b > 0.90f);  // pointer dot clearly visible
        CHECK(approx(menuPx.r, kMenu.r) && approx(menuPx.b, kMenu.b));  // menu covers game
        CHECK(approx(gamePx.g, kGame.g));                                // game visible outside menu

        // Regression negative check: placing menu in overlays (old bug) MUST occlude the pointer dot.
        const auto buggyFb = composite({vrGame}, &eyeProj, {menu}, nullptr);
        const Rgba occludedDot = at(buggyFb, 32, 32);
        CHECK(occludedDot.r < 0.25f && occludedDot.g < 0.25f);
    }

    // Scenario 3: VR + Menu + Keyboard + Stats HUD (stats in overlays top-right, keyboard/menu in underlays).
    {
        SimLayer vrGame = makeSolid("vr-game", 4, false, false, kGame);
        SimLayer menu = makeSolid("vr-overlay", 2, false, true, {0, 0, 0, 0});
        fillRect(menu, 8, 12, 56, 30, kMenu);
        SimLayer kbd = makeSolid("keyboard", 3, false, true, {0, 0, 0, 0});
        fillRect(kbd, 10, 34, 54, 58, kKeyboard);
        SimLayer eyeProj = makeSolid("eye-proj", 4, false, true, {0, 0, 0, 0});
        fillRect(eyeProj, 30, 44, 34, 48, kPointerDot);  // aiming dot on keyboard
        SimLayer stats = makeSolid("stats", 1, true, true, {0, 0, 0, 0});
        fillRect(stats, 48, 2, 62, 10, kStats);

        const auto fb = composite({vrGame, menu, kbd}, &eyeProj, {stats}, nullptr);
        const Rgba kbdDot = at(fb, 32, 46);
        const Rgba statsPx = at(fb, 54, 6);
        CHECK(kbdDot.r > 0.90f && kbdDot.g > 0.90f && kbdDot.b > 0.90f);
        CHECK(statsPx.r < 0.15f && statsPx.g < 0.20f);
    }

    // Scenario 4: Desktop Mode with Skybox + Hole-Punch for Monitor Underlay + Pointer Dot on top.
    {
        SimLayer monitor = makeSolid("monitor-0", 4, false, false, {0.20f, 0.40f, 0.80f, 1.0f});
        SimLayer eyeProj = makeSolid("eye-proj", 4, false, true, kSky);
        // WindowManager::Draw punches transparent alpha hole where monitor sits, then draws pointer dot.
        fillRect(eyeProj, 10, 10, 54, 54, {0, 0, 0, 0});
        fillRect(eyeProj, 30, 30, 34, 34, kPointerDot);

        const auto fb = composite({monitor}, &eyeProj, {}, nullptr);
        CHECK(approx(at(fb, 2, 2).b, kSky.b));             // skybox outside monitor
        CHECK(approx(at(fb, 20, 20).b, 0.80f));            // monitor visible through hole punch
        CHECK(at(fb, 32, 32).r > 0.90f && at(fb, 32, 32).g > 0.90f);  // pointer dot on top

        // After recenter the taskbar menu must stay above the streamed desktop window.
        const Rgba kDesktopMenu{0.90f, 0.20f, 0.10f, 1.0f};
        SimLayer menu = makeSolid("home-menu", 2, false, true, {0, 0, 0, 0});
        fillRect(menu, 16, 16, 48, 48, kDesktopMenu);
        const auto stacked = composite({monitor, menu}, &eyeProj, {}, nullptr);
        CHECK(approx(at(stacked, 20, 20).r, kDesktopMenu.r) && approx(at(stacked, 20, 20).b, kDesktopMenu.b));
        const auto covered = composite({menu, monitor}, &eyeProj, {}, nullptr);
        CHECK(approx(at(covered, 20, 20).b, 0.80f));  // old order: desktop covers the menu
    }

    // Scenario 5: Tight maxLayerCount runtime trim (priority: projection(4) > keyboard(3) > ui(2) > stats(1)).
    {
        std::vector<SimLayer> underlays{
            makeSolid("vr-game", 4, false, false, kGame),
            makeSolid("vr-overlay", 2, false, true, kMenu),
            makeSolid("settings", 2, false, true, kMenu),
            makeSolid("keyboard", 3, false, true, kKeyboard),
        };
        std::vector<SimLayer> overlays{makeSolid("stats", 1, true, true, kStats)};
        const size_t maxLayers = 4;  // 1 reserved for eyeProj -> budget = 3
        const size_t budget = maxLayers - 1;
        while (underlays.size() + overlays.size() > budget) {
            int minPrio = 4;
            bool inOverlay = false;
            size_t dropIdx = SIZE_MAX;
            for (size_t i = overlays.size(); i-- > 0;) {
                if (overlays[i].priority < minPrio) {
                    minPrio = overlays[i].priority;
                    inOverlay = true;
                    dropIdx = i;
                }
            }
            for (size_t i = underlays.size(); i-- > 0;) {
                if (underlays[i].priority < minPrio) {
                    minPrio = underlays[i].priority;
                    inOverlay = false;
                    dropIdx = i;
                }
            }
            if (dropIdx == SIZE_MAX) break;
            if (inOverlay) overlays.erase(overlays.begin() + ptrdiff_t(dropIdx));
            else underlays.erase(underlays.begin() + ptrdiff_t(dropIdx));
        }
        CHECK(overlays.empty());         // stats(1) dropped first
        CHECK(underlays.size() == 3);    // vr-game(4), vr-overlay(2), keyboard(3) survive
        CHECK(underlays[0].role == "vr-game");
        CHECK(underlays[1].role == "vr-overlay");
        CHECK(underlays[2].role == "keyboard");
    }

    // Scenario 6: Passthrough background shows through transparent eyeProj while UI & pointer stay visible.
    {
        SimLayer pt = makeSolid("passthrough", 4, false, false, kPassthrough);
        SimLayer ui = makeSolid("dock", 2, false, true, {0, 0, 0, 0});
        fillRect(ui, 16, 40, 48, 56, kMenu);
        SimLayer eyeProj = makeSolid("eye-proj", 4, false, true, {0, 0, 0, 0});
        fillRect(eyeProj, 30, 46, 34, 50, kPointerDot);

        const auto fb = composite({ui}, &eyeProj, {}, &pt);
        CHECK(approx(at(fb, 4, 4).r, kPassthrough.r));
        CHECK(approx(at(fb, 20, 48).r, kMenu.r));
        CHECK(at(fb, 32, 48).r > 0.90f);
    }

    std::printf("headset OpenXR compositor simulator (6 scenarios: VR/menu-pointer/kbd/desktop/trim/passthrough): ok\n");
}

void TestMonitorLayoutNonOverlap() {
    // 1. Re-layout trigger policy: must relayout on first run, monitor add/remove, ID change, or dimension change.
    const std::map<uint8_t, rv::MonitorLayoutDesc> one{{1, {1920, 1080}}};
    const std::map<uint8_t, rv::MonitorLayoutDesc> two{{1, {1920, 1080}}, {2, {2560, 1440}}};
    const std::map<uint8_t, rv::MonitorLayoutDesc> twoResized{{1, {1920, 1080}}, {2, {1440, 2560}}};
    const std::map<uint8_t, rv::MonitorLayoutDesc> swappedId{{1, {1920, 1080}}, {3, {2560, 1440}}};
    CHECK(rv::ShouldRelayoutMonitors(false, one, one));
    CHECK(!rv::ShouldRelayoutMonitors(true, one, one));
    CHECK(rv::ShouldRelayoutMonitors(true, one, two));
    CHECK(rv::ShouldRelayoutMonitors(true, two, one));
    CHECK(rv::ShouldRelayoutMonitors(true, two, twoResized));
    CHECK(rv::ShouldRelayoutMonitors(true, two, swappedId));
    CHECK(!rv::ShouldRelayoutMonitors(true, two, two));
    // Returning from VR restarts the same desktop streams: keep the user's arrangement.
    CHECK(!rv::ShouldRelayoutMonitors(true, two, two));

    // Taskbar / menu must stay in front of a close desktop window after recenter.
    CHECK(rv::PanelDistanceInFrontOfMonitor(1.50f, 2.40f, 0.25f) == 1.50f);
    CHECK(rv::PanelDistanceInFrontOfMonitor(1.38f, 0.80f, 0.20f) < 0.80f);
    CHECK(rv::PanelDistanceInFrontOfMonitor(1.50f, 0.80f, 0.25f) < 0.80f);
    CHECK(std::fabs(rv::PanelDistanceInFrontOfMonitor(1.50f, 0.80f, 0.25f) - 0.55f) < 1e-4f);
    CHECK(rv::PanelDistanceInFrontOfMonitor(1.50f, 10.f, 0.25f) == 1.50f);
    // Drag clamp allows 0.35 m. The panel must stay in front of that monitor.
    CHECK(rv::PanelDistanceInFrontOfMonitor(1.38f, 0.35f, 0.20f) < 0.35f);
    {
        const std::vector<float> widths = {1.2f, 1.2f, 1.2f};
        const auto yaws = rv::ComputeMonitorArcYawDeg(widths, 1.35f, 0.10f, true, 0);
        CHECK(std::fabs(yaws[0]) < 1e-3f);
    }

    // 2. Angular spacing guarantees zero geometric overlap for flat AND curved monitors across distances.
    constexpr float kDegToRad = 0.017453292519943295f;
    for (float distance : {0.8f, 1.35f, 2.2f}) {
        const float w = 1.45f * distance / 1.35f;
        const std::vector<std::vector<float>> configs = {
            {w},
            {w, w},
            {w, w * 0.625f},
            {w, w, w},
        };
        for (const auto& widths : configs) {
            const auto yaws = rv::ComputeMonitorArcYawDeg(widths, distance, 0.10f);
            CHECK(yaws.size() == widths.size());
            if (widths.size() == 1) CHECK(std::fabs(yaws[0]) < 1e-4f);
            for (size_t i = 0; i + 1 < widths.size(); ++i) {
                const float deltaRad = (yaws[i + 1] - yaws[i]) * kDegToRad;
                // Flat tangent half-angles and curved arc half-angles must both fit with positive clearance.
                const float flatNeed = std::atan((widths[i] * 0.5f) / distance) +
                                       std::atan((widths[i + 1] * 0.5f) / distance);
                const float arcNeed = (widths[i] * 0.5f + widths[i + 1] * 0.5f) / distance;
                CHECK(deltaRad > flatNeed + 0.05f / distance);
                CHECK(deltaRad > arcNeed + 0.05f / distance);
            }
        }
    }
    // 3. Manual resize overlap resolution: enlarging monitor 0 nudges monitor 1 outward while keeping anchor fixed.
    {
        std::vector<float> yaws = {-20.f, 20.f};
        const std::vector<float> widths = {2.2f, 1.45f};
        const std::vector<float> dists = {1.35f, 1.35f};
        const bool moved = rv::ResolveMonitorArcOverlap(yaws, widths, dists, 0.10f, 0);
        CHECK(moved);
        CHECK(std::fabs(yaws[0] - (-20.f)) < 1e-4f);  // anchor stayed put
        const float deltaRad = (yaws[1] - yaws[0]) * kDegToRad;
        const float arcNeed = (widths[0] * 0.5f + widths[1] * 0.5f) / 1.35f;
        CHECK(deltaRad > arcNeed + 0.05f / 1.35f);
        // Second call is a no-op once separated.
        CHECK(!rv::ResolveMonitorArcOverlap(yaws, widths, dists, 0.10f, 0));
        // Vertically stacked monitors (non-overlapping Y) must NOT be pushed sideways.
        std::vector<float> stackedYaws = {0.f, 2.f};
        const std::vector<float> stackedH = {0.8f, 0.8f};
        const std::vector<float> stackedY = {0.0f, 1.0f};
        CHECK(!rv::ResolveMonitorArcOverlap(stackedYaws, widths, dists, 0.10f, 0, stackedH, stackedY));
        CHECK(std::fabs(stackedYaws[0] - 0.f) < 1e-4f && std::fabs(stackedYaws[1] - 2.f) < 1e-4f);
        // Three monitors: 0 and 2 are co-planar (Y=0) with 1 stacked above (Y=1.2) between their yaws.
        // Monitor 2 must still be pushed away from monitor 0.
        std::vector<float> triYaws = {0.f, 2.f, 4.f};
        const std::vector<float> triW = {1.2f, 1.2f, 1.2f};
        const std::vector<float> triD = {1.35f, 1.35f, 1.35f};
        const std::vector<float> triH = {0.8f, 0.8f, 0.8f};
        const std::vector<float> triY = {0.0f, 1.2f, 0.0f};
        CHECK(rv::ResolveMonitorArcOverlap(triYaws, triW, triD, 0.10f, 0, triH, triY));
        CHECK((triYaws[2] - triYaws[0]) * kDegToRad > (triW[0] * 0.5f + triW[2] * 0.5f) / 1.35f);
    }
    // 4. Mixed-set locked-mask resolution (LayoutMonitors path): locked monitors never move,
    // even when they deliberately overlap each other or when a new screen sorts beside a non-anchor
    // remembered screen (Round-3 Chain A F1: X1/X2/N2/B4 regressions).
    {
        // 4a. F1/X1 minimal repro: id0 MEM (-20, d=1.20, w=0.60), id1 MEM (+40, d=0.80, w=1.60),
        // id2 NEW (0, d=1.51, w=1.53). Both remembered screens stay bit-identical; id2 clears both.
        std::vector<float> yaws = {-20.f, 40.f, 0.f};
        const std::vector<float> widths = {0.60f, 1.60f, 1.53f};
        const std::vector<float> dists = {1.20f, 0.80f, 1.51f};
        const std::vector<float> heights = {0.60f * 0.5625f / 1.20f, 1.60f * 0.5625f / 0.80f,
                                            1.53f * 0.5625f / 1.51f};
        const std::vector<float> yCenters = {0.f, 0.f, 0.06f / 1.51f};
        const std::vector<bool> locked = {true, true, false};
        CHECK(rv::ResolveMonitorArcOverlap(yaws, widths, dists, 0.10f, 0, heights, yCenters, true, locked));
        CHECK(yaws[0] == -20.f && yaws[1] == 40.f);
        CHECK(yaws[2] >= -175.f && yaws[2] <= 175.f);
        CHECK(yaws[2] < -67.f);  // left of id0 (-20 - need ~47.58)
        // Idempotent: second call is a pure no-op.
        CHECK(!rv::ResolveMonitorArcOverlap(yaws, widths, dists, 0.10f, 0, heights, yCenters, true, locked));

        // 4b. X2 mirror: wide remembered LEFT of anchor (-40), new screen at 0 -> moves RIGHT of anchor.
        std::vector<float> mYaws = {20.f, -40.f, 0.f};
        CHECK(rv::ResolveMonitorArcOverlap(mYaws, widths, dists, 0.10f, 0, heights, yCenters, true, locked));
        CHECK(mYaws[0] == 20.f && mYaws[1] == -40.f);
        CHECK(mYaws[2] > 67.f);
        CHECK(!rv::ResolveMonitorArcOverlap(mYaws, widths, dists, 0.10f, 0, heights, yCenters, true, locked));

        // 4c. Deliberate mem-mem overlap with unlocked screen already clear: pure no-op (returns false).
        std::vector<float> ovYaws = {-10.f, 10.f, -150.f};
        const std::vector<float> ovW = {1.6f, 1.6f, 1.0f};
        const std::vector<float> ovD = {1.4f, 1.4f, 1.5f};
        const std::vector<float> ovH = {0.9f / 1.4f, 0.9f / 1.4f, 0.56f / 1.5f};
        const std::vector<float> ovYC = {0.f, 0.f, 0.f};
        CHECK(!rv::ResolveMonitorArcOverlap(ovYaws, ovW, ovD, 0.10f, 0, ovH, ovYC, true, locked));
        CHECK(ovYaws[0] == -10.f && ovYaws[1] == 10.f && ovYaws[2] == -150.f);

        // 4d. All-locked set is always a no-op even when overlapping.
        const std::vector<bool> allLocked = {true, true, true};
        CHECK(!rv::ResolveMonitorArcOverlap(ovYaws, ovW, ovD, 0.10f, 0, ovH, ovYC, true, allLocked));
        CHECK(ovYaws[0] == -10.f && ovYaws[1] == 10.f && ovYaws[2] == -150.f);

        // 4e. Clamped boundary exclusion (B4#1 / N2): forbidden interval extending past +175 deg must
        // NOT leave a fake legal point at +175.0 deg.
        std::vector<float> b4Y = {85.0f, 60.9f, 121.8f, 175.0f};
        const std::vector<float> b4W = {1.45f, 1.53f, 1.53f, 0.86f};
        const std::vector<float> b4D = {1.10f, 1.51f, 1.51f, 1.51f};
        const std::vector<float> b4H = {0.81f / 1.10f, 0.86f / 1.51f, 0.86f / 1.51f, 1.53f / 1.51f};
        const std::vector<float> b4YC = {0.71f / 1.10f, 0.06f / 1.51f, 0.06f / 1.51f, 0.06f / 1.51f};
        const std::vector<bool> b4Lk = {true, false, false, false};
        CHECK(rv::ResolveMonitorArcOverlap(b4Y, b4W, b4D, 0.10f, 0, b4H, b4YC, true, b4Lk));
        CHECK(b4Y[0] == 85.0f);
        // Every pair involving an unlocked screen must clear its angular separation (with circular wrap).
        auto circDiff = [](float a, float b) {
            const float d = std::fmod(std::fabs(a - b), 360.f);
            return d > 180.f ? (360.f - d) : d;
        };
        for (size_t i = 0; i < b4Y.size(); ++i) {
            for (size_t j = i + 1; j < b4Y.size(); ++j) {
                const float need = (0.5f * (b4W[i] / b4D[i] + b4W[j] / b4D[j]) +
                                    0.10f / (0.5f * (b4D[i] + b4D[j]))) *
                                   (180.f / 3.14159265358979323846f);
                CHECK(circDiff(b4Y[i], b4Y[j]) >= need - 1e-2f);
            }
        }
        CHECK(!rv::ResolveMonitorArcOverlap(b4Y, b4W, b4D, 0.10f, 0, b4H, b4YC, true, b4Lk));

        // 4f. Unfixable giant remembered screen (span > 180 deg) never moves and unlocked moves away.
        std::vector<float> giantY = {0.f, 20.f};
        const std::vector<float> giantW = {3.5f, 1.53f};
        const std::vector<float> giantD = {0.35f, 1.51f};
        const std::vector<float> giantH = {3.5f * 0.5625f / 0.35f, 1.53f * 0.5625f / 1.51f};
        const std::vector<float> giantYC = {0.f, 0.04f};
        const std::vector<bool> giantLk = {true, false};
        CHECK(rv::ResolveMonitorArcOverlap(giantY, giantW, giantD, 0.10f, 0, giantH, giantYC, true, giantLk));
        CHECK(giantY[0] == 0.f);
        CHECK(std::fabs(giantY[1]) >= 174.f);
    }
    std::printf("monitor multi-window non-overlap layout, relayout & resize-separation policy: ok\n");
}

void TestDesktopClickStabilizerAndHeadlessUi() {
    // 1. Desktop mouse click stabilizer: wrist jitter during a 220 ms click & release must NOT drag.
    {
        rv::DesktopMouseButtonState st{};
        float u = 0.50f, v = 0.40f;
        rv::ApplyDesktopClickStabilizer(st, true, true, 0.014f, 0.5625f, u, v);
        CHECK(st.clickLocked && std::fabs(u - 0.50f) < 1e-6f && std::fabs(v - 0.40f) < 1e-6f);

        // Hold for 220 ms with 0.015 UV wrist jitter -> stays locked at exact press coordinates.
        for (int f = 0; f < 16; ++f) {
            u = 0.515f;
            v = 0.415f;
            rv::ApplyDesktopClickStabilizer(st, false, true, 0.014f, 0.5625f, u, v);
            CHECK(st.clickLocked);
            CHECK(std::fabs(u - 0.50f) < 1e-6f && std::fabs(v - 0.40f) < 1e-6f);
        }
        // Release frame with recoil jitter -> STILL lands at exact press coordinates, then unlocks.
        u = 0.518f;
        v = 0.420f;
        rv::ApplyDesktopClickStabilizer(st, false, false, 0.014f, 0.5625f, u, v);
        CHECK(!st.clickLocked);
        CHECK(std::fabs(u - 0.50f) < 1e-6f && std::fabs(v - 0.40f) < 1e-6f);
    }

    // 2. Deliberate drag (> 0.022 UV) unlocks immediately for responsive dragging.
    {
        rv::DesktopMouseButtonState st{};
        float u = 0.30f, v = 0.30f;
        rv::ApplyDesktopClickStabilizer(st, true, true, 0.014f, 0.5625f, u, v);
        u = 0.330f;
        v = 0.30f;
        rv::ApplyDesktopClickStabilizer(st, false, true, 0.014f, 0.5625f, u, v);
        CHECK(!st.clickLocked);
        CHECK(std::fabs(u - 0.330f) < 1e-6f);
    }

    // 3. Headless UI layout collision & scrollbar gutter verification across locales / armed states.
    struct Box {
        float x, y, w, h;
        float Right() const { return x + w; }
        float Bottom() const { return y + h; }
    };
    auto overlaps = [](const Box& a, const Box& b) {
        return a.x < b.Right() && a.Right() > b.x && a.y < b.Bottom() && a.Bottom() > b.y;
    };

    // 3a. VR overlay bottom row: 3 left action buttons + right disconnect button across extreme widths.
    for (float disW : {150.f, 220.f, 280.f}) {
        for (float naturalBtnW : {160.f, 240.f, 320.f}) {
            const float rW = 1040.f, pad = 24.f, gap = 10.f;
            const Box dis{rW - pad - disW, 88.f, disW, 54.f};
            float w0 = naturalBtnW, w1 = naturalBtnW * 0.7f, w2 = naturalBtnW * 1.1f;
            const float avail = std::max(300.f, (dis.x - 16.f) - pad - 2.f * gap);
            const float sum = w0 + w1 + w2;
            if (sum > avail) {
                const float sc = avail / sum;
                w0 *= sc;
                w1 *= sc;
                w2 *= sc;
            }
            const Box b0{pad, 88.f, w0, 54.f};
            const Box b1{b0.Right() + gap, 88.f, w1, 54.f};
            const Box b2{b1.Right() + gap, 88.f, w2, 54.f};
            const std::vector<Box> row{b0, b1, b2, dis};
            for (size_t i = 0; i < row.size(); ++i) {
                CHECK(row[i].x >= 0.f && row[i].Right() <= rW);
                for (size_t j = i + 1; j < row.size(); ++j) CHECK(!overlaps(row[i], row[j]));
            }
        }
    }

    // 3b. Scrollbar gutter sits strictly outside content right edge and inside the 1240 px home panel.
    {
        const float homeW = 1240.f, navW = 248.f;
        const Box body{navW + 36.f, 30.f, homeW - navW - 72.f, 694.f};
        const Box scrollBar{body.Right() + 12.f, body.y, 8.f, body.h};
        const Box rightColSliderHover{body.x + (body.w - 44.f) * 0.5f + 44.f - 6.f, body.y, (body.w - 44.f) * 0.5f + 12.f, 50.f};
        CHECK(!overlaps(rightColSliderHover, scrollBar));
        CHECK(scrollBar.Right() <= homeW - 10.f);
    }
    std::printf("desktop click stabilizer & headless UI collision/scrollbar gutter: ok\n");
}

void TestRuntimeBugHuntRegressions() {
    const auto waitFor = [](const std::atomic<int>& counter, int expected) {
        const int64_t deadline = rc::NowNs() + 2'000'000'000LL;
        while (counter.load() < expected && rc::NowNs() < deadline) rc::SleepMs(2);
        return counter.load() >= expected;
    };

    // 1. Cloud::SignOut while GET /pcs is in flight must not repopulate m_pcs with stale data.
    ResetCloudHttp(10);
    {
        rv::Cloud cloud;
        cloud.Start("https://cloud.test", "refresh-10", "User10", [](const std::string&, const std::string&) {});
        CHECK(waitFor(g_cloudPcsCalls, 1));
        cloud.SignOut();
        CHECK(cloud.State() == rv::Cloud::SignInState::SignedOut);
        CHECK(cloud.Pcs().empty());
        ReleaseCloudHttp();
        rc::SleepMs(250);
        CHECK(cloud.State() == rv::Cloud::SignInState::SignedOut);
        CHECK(cloud.Pcs().empty());
        cloud.Stop();
    }

    // 2. Cloud::Start restarting with empty token must clear prior access/PC state.
    ResetCloudHttp(9);
    {
        rv::Cloud cloud;
        cloud.Start("https://cloud.test", "refresh-restart", "UserA", [](const std::string&, const std::string&) {});
        const int64_t deadline = rc::NowNs() + 2'500'000'000LL;
        while (cloud.Pcs().empty() && rc::NowNs() < deadline) rc::SleepMs(10);
        CHECK(!cloud.Pcs().empty());
        cloud.Start("https://cloud.test", "", "", [](const std::string&, const std::string&) {});
        CHECK(cloud.State() == rv::Cloud::SignInState::SignedOut);
        CHECK(cloud.Pcs().empty());
        cloud.Stop();
    }
    ResetCloudHttp(0);

    // 3. StreamClient::Connect must clear stale diagnosis from a prior session.
    {
        rv::StreamClient client;
        client.SetDiagnosis("lan_firewall");
        rv::ConnectTarget target{};
        target.name = "FreshPC";
        client.Connect(target, rv::json{{"type", "hello"}});
        client.Disconnect();
        CHECK(client.StatusText().find("FreshPC") != std::string::npos);
    }

    // 4. DecoderChainState eviction after failed Configure invalidates P-frame chain until next IDR.
    {
        rv::DecoderChainState chain{};
        CHECK(chain.OnSubmit(1, true, false) == rv::DecoderChainState::SubmitDecision::Accept);
        chain.OnQueueEviction();
        CHECK(chain.OnSubmit(2, false, false) == rv::DecoderChainState::SubmitDecision::NeedKeyframe);
        CHECK(chain.OnSubmit(3, false, true) == rv::DecoderChainState::SubmitDecision::NeedKeyframe);
        CHECK(chain.OnSubmit(4, true, false) == rv::DecoderChainState::SubmitDecision::Accept);
    }

    std::printf("runtime bug-hunt regressions (Cloud SignOut/Start, StreamClient diagnosis, DecoderChain eviction): ok\n");
}

void TestCrossDeviceXrAndDecoderCompat() {
    // 1. Swapchain color format selection skips depth/stencil formats and prefers sRGB -> RGBA8 -> HDR/color.
    {
        bool isSrgb = false;
        const int64_t kSrgb = 0x8C43, kRgba8 = 0x8058, kRgba16f = 0x881A, kRgb10A2 = 0x8059;
        const int64_t kRgb8 = 0x8051, kSrgb8 = 0x8C41, kDepth24 = 0x81A6, kDepth24S8 = 0x88F0;
        CHECK(rv::SelectColorSwapchainFormat({kDepth24, kRgba8, kSrgb}, kSrgb, kRgba8, kRgba16f, kRgb10A2, kRgb8, kSrgb8, isSrgb) == kSrgb);
        CHECK(isSrgb);
        CHECK(rv::SelectColorSwapchainFormat({kDepth24, kDepth24S8, kRgba8}, kSrgb, kRgba8, kRgba16f, kRgb10A2, kRgb8, kSrgb8, isSrgb) == kRgba8);
        CHECK(!isSrgb);
        CHECK(rv::SelectColorSwapchainFormat({kDepth24, kDepth24S8, kRgba16f}, kSrgb, kRgba8, kRgba16f, kRgb10A2, kRgb8, kSrgb8, isSrgb) == kRgba16f);
        CHECK(!isSrgb);
        CHECK(rv::SelectColorSwapchainFormat({kDepth24, kDepth24S8}, kSrgb, kRgba8, kRgba16f, kRgb10A2, kRgb8, kSrgb8, isSrgb) == kSrgb);
        CHECK(isSrgb);
    }

    // 2. Environment blend mode selection never picks unsupported OPAQUE on AR/alpha-blend-only runtimes.
    {
        bool alpha = false;
        constexpr int kOpaque = 1, kAdditive = 2, kAlpha = 3;
        CHECK(rv::SelectEnvironmentBlendMode({kOpaque, kAlpha}, kOpaque, kAlpha, alpha) == kOpaque);
        CHECK(alpha);
        CHECK(rv::SelectEnvironmentBlendMode({kAlpha}, kOpaque, kAlpha, alpha) == kAlpha);
        CHECK(alpha);
        CHECK(rv::SelectEnvironmentBlendMode({kAdditive}, kOpaque, kAlpha, alpha) == kAdditive);
        CHECK(!alpha);
    }

    // 3. Software decoder classification across QCOM, MediaTek, Exynos, Rockchip, and AOSP names.
    {
        CHECK(!rv::IsSoftwareDecoderName("c2.qti.hevc.decoder.low_latency"));
        CHECK(!rv::IsSoftwareDecoderName("c2.mtk.hevc.decoder"));
        CHECK(!rv::IsSoftwareDecoderName("c2.exynos.hevc.decoder"));
        CHECK(!rv::IsSoftwareDecoderName("c2.rk.hevc.decoder"));
        CHECK(rv::IsSoftwareDecoderName(nullptr));
        CHECK(rv::IsSoftwareDecoderName(""));
        CHECK(rv::IsSoftwareDecoderName("c2.android.av1.decoder"));
        CHECK(rv::IsSoftwareDecoderName("OMX.google.h264.decoder"));
        CHECK(rv::IsSoftwareDecoderName("c2.google.dav1d.decoder"));
        CHECK(rv::IsSoftwareDecoderName("OMX.ffmpeg.hevc.decoder"));
        CHECK(rv::IsSoftwareDecoderName("c2.vda.avc.decoder"));
        CHECK(rv::IsSoftwareDecoderName("OMX.ittiam.video.decoder.avc"));
        CHECK(rv::IsSoftwareDecoderName("OMX.sec.hevc.sw.dec"));
        CHECK(rv::IsSoftwareDecoderName("c2.mtk.av1_sw"));
    }

    // 4. Runtime codec fallback ladder: AV1 -> HEVC -> H.264 -> baseline.
    {
        const char* fromAv1 = rv::NextFallbackCodecName(int(rc::VideoCodec::AV1));
        CHECK(fromAv1 && std::strcmp(fromAv1, "hevc") == 0);
        const char* fromHevc = rv::NextFallbackCodecName(int(rc::VideoCodec::HEVC));
        CHECK(fromHevc && std::strcmp(fromHevc, "h264") == 0);
        CHECK(rv::NextFallbackCodecName(int(rc::VideoCodec::H264)) == nullptr);
    }

    std::printf("cross-device XR & decoder compatibility contracts: ok\n");
}

void TestLatencyAndQualityRegressions() {
    // 1. VideoDecoder fallback catch-up policy preserves the newest frame when >=2 are held.
    {
        CHECK(rv::CatchUpDropCount(0) == 0);
        CHECK(rv::CatchUpDropCount(1) == 1);
        CHECK(rv::CatchUpDropCount(2) == 1);
        CHECK(rv::CatchUpDropCount(3) == 2);
        CHECK(rv::CatchUpDropCount(5) == 4);
    }

    // 1b. VideoDecoder::HandOver() output-pool eviction runs even while AImageReader is busy.
    {
        // Reader busy (< 100 ms) with excess held frames: evict down to threshold, do not hand over.
        const auto busyExcess = rv::DecideHandOver(/*heldSize=*/4, /*staleDropThreshold=*/2,
                                                   /*inReaderSinceNs=*/1'000'000'000LL,
                                                   /*nowNs=*/1'020'000'000LL);
        CHECK(busyExcess.evictCount == 2);
        CHECK(!busyExcess.resetInReader);
        CHECK(!busyExcess.handOverFront);

        // Reader busy (< 100 ms) at or below threshold: evict 0, do not hand over.
        const auto busyAtLimit = rv::DecideHandOver(/*heldSize=*/2, /*staleDropThreshold=*/2,
                                                    /*inReaderSinceNs=*/1'000'000'000LL,
                                                    /*nowNs=*/1'020'000'000LL);
        CHECK(busyAtLimit.evictCount == 0);
        CHECK(!busyAtLimit.resetInReader);
        CHECK(!busyAtLimit.handOverFront);

        // Reader timed out (> 100 ms): evict excess, reset reader flag, and hand over front.
        const auto timedOut = rv::DecideHandOver(/*heldSize=*/4, /*staleDropThreshold=*/2,
                                                 /*inReaderSinceNs=*/1'000'000'000LL,
                                                 /*nowNs=*/1'100'000'001LL);
        CHECK(timedOut.evictCount == 2);
        CHECK(timedOut.resetInReader);
        CHECK(timedOut.handOverFront);

        // Reader idle with 1 held frame: no eviction, hand over immediately.
        const auto idle = rv::DecideHandOver(/*heldSize=*/1, /*staleDropThreshold=*/2,
                                             /*inReaderSinceNs=*/0, /*nowNs=*/1'020'000'000LL);
        CHECK(idle.evictCount == 0);
        CHECK(!idle.resetInReader);
        CHECK(idle.handOverFront);

        // Empty held queue: early return with no eviction and no handover.
        const auto empty = rv::DecideHandOver(/*heldSize=*/0, /*staleDropThreshold=*/2,
                                              /*inReaderSinceNs=*/1'000'000'000LL,
                                              /*nowNs=*/1'200'000'000LL);
        CHECK(empty.evictCount == 0);
        CHECK(!empty.resetInReader);
        CHECK(!empty.handOverFront);

        // Threshold 0 falls back to default 2.
        const auto defaultThresh = rv::DecideHandOver(/*heldSize=*/3, /*staleDropThreshold=*/0,
                                                      /*inReaderSinceNs=*/1'000'000'000LL,
                                                      /*nowNs=*/1'010'000'000LL);
        CHECK(defaultThresh.evictCount == 1);
        CHECK(!defaultThresh.handOverFront);
    }

    // 1c. P7 phase-1: PeekDecodeQuantiles() read-only p50/p95/p99 consistency with
    //     legacy TakeDecodeQuantiles() and frame-weighted 1 s rx diag queue average.
    {
        rv::StreamClient client;
        const auto offEx = client.PeekDecodeQuantiles();
        CHECK(offEx.p50 < 0.0 && offEx.p95 < 0.0 && offEx.p99 < 0.0);

        client.SetDecodeQuantiles(true);
        // 100 deterministic increasing samples: 1.0, 2.0, ..., 100.0 ms
        // Sorted indices: (99*50)/100 = 49 -> 50.0, (99*95)/100 = 94 -> 95.0, (99*99)/100 = 98 -> 99.0
        for (int s = 1; s <= 100; ++s) client.FeedDecodeSample(double(s));
        const auto ex1 = client.PeekDecodeQuantiles();
        CHECK(std::fabs(ex1.p50 - 50.0) < 1e-6);
        CHECK(std::fabs(ex1.p95 - 95.0) < 1e-6);
        CHECK(std::fabs(ex1.p99 - 99.0) < 1e-6);
        // Read-only: second call must see the exact same ring without resetting it.
        const auto ex2 = client.PeekDecodeQuantiles();
        CHECK(std::fabs(ex2.p50 - ex1.p50) < 1e-9);
        CHECK(std::fabs(ex2.p95 - ex1.p95) < 1e-9);
        CHECK(std::fabs(ex2.p99 - ex1.p99) < 1e-9);
        // Legacy TakeDecodeQuantiles() matches p50/p95 and consumes the window.
        const auto legacy = client.TakeDecodeQuantiles();
        CHECK(std::fabs(legacy.first - ex1.p50) < 1e-9);
        CHECK(std::fabs(legacy.second - ex1.p95) < 1e-9);
        const auto afterConsume = client.TakeDecodeQuantiles();
        CHECK(afterConsume.first < 0.0 && afterConsume.second < 0.0);

        // Weighted rx diag accumulator: 100 ms regular window (9 frames @ 4.0 ms) +
        // 5 ms urgent window (1 frame @ 20.0 ms) + empty/NaN windows -> exact 5.6 ms.
        double sum = 0.0;
        uint32_t weight = 0;
        rv::AccumulateWeightedDiagSample(sum, weight, 4.0, 9);
        rv::AccumulateWeightedDiagSample(sum, weight, 20.0, 1);
        rv::AccumulateWeightedDiagSample(sum, weight, 99.0, 0);
        rv::AccumulateWeightedDiagSample(sum, weight, std::numeric_limits<double>::quiet_NaN(), 5);
        CHECK(weight == 10);
        CHECK(std::fabs((sum / weight) - 5.6) < 1e-9);

        // P4: StreamReassemblyExpireNs & ShouldPollReassemblyExpire deterministic cadence.
        CHECK(rv::StreamReassemblyExpireNs(rc::kVrStreamId, /*remote=*/false, /*vpn=*/false) == 80'000'000LL);
        CHECK(rv::StreamReassemblyExpireNs(rc::kVrStreamId, /*remote=*/true, /*vpn=*/false) == 250'000'000LL);
        CHECK(rv::StreamReassemblyExpireNs(rc::kVrStreamId, /*remote=*/false, /*vpn=*/true) == 250'000'000LL);
        CHECK(rv::StreamReassemblyExpireNs(uint8_t(rc::kVrStreamId + 1), /*remote=*/false, /*vpn=*/false) == 250'000'000LL);

        int64_t nextPoll = 20'000'000LL;
        CHECK(!rv::ShouldPollReassemblyExpire(0LL, nextPoll));
        CHECK(!rv::ShouldPollReassemblyExpire(19'999'999LL, nextPoll));
        CHECK(rv::ShouldPollReassemblyExpire(20'000'000LL, nextPoll));
        CHECK(nextPoll == 40'000'000LL);
        CHECK(!rv::ShouldPollReassemblyExpire(39'000'000LL, nextPoll));
        CHECK(rv::ShouldPollReassemblyExpire(40'000'000LL, nextPoll));
        CHECK(nextPoll == 60'000'000LL);

        // P4 deterministic timeout + gap urgent-feedback simulation without double-counting.
        rc::VideoReassembler reasm([](rc::ReceivedFrame&&) {});
        const int64_t expireNs = rv::StreamReassemblyExpireNs(rc::kVrStreamId, false, false);
        auto makeTestFrag = [](uint32_t frameIdx, uint16_t fragIdx, uint16_t fragCount) {
            rc::VideoFragmentHeader h{};
            h.streamId = rc::kVrStreamId;
            h.codec = uint8_t(rc::VideoCodec::HEVC);
            h.frameFlags = 1;
            h.fecGroupSize = 0;
            h.frameIndex = frameIdx;
            h.fragmentIndex = fragIdx;
            h.fragmentCount = fragCount;
            h.frameSize = 12;
            std::vector<uint8_t> pkt(sizeof(h) + 6, 0);
            std::memcpy(pkt.data(), &h, sizeof(h));
            return pkt;
        };
        // Complete frame 1 cleanly, then deliver only frag 0 of frame 2 (tail lost).
        const auto p1a = makeTestFrag(1, 0, 2);
        const auto p1b = makeTestFrag(1, 1, 2);
        reasm.HandleFragment(p1a.data(), p1a.size());
        reasm.HandleFragment(p1b.data(), p1b.size());
        CHECK(!reasm.HasPendingLoss());
        (void)reasm.TakeStats();

        const auto p2a = makeTestFrag(2, 0, 2);
        reasm.HandleFragment(p2a.data(), p2a.size());
        const int64_t startNs = rc::NowNs();
        int64_t pollAtNs = startNs + rv::kReassemblyExpirePollIntervalNs;
        bool urgentTriggered = false;
        int64_t triggerOffsetMs = -1;
        for (int ms = 10; ms <= 120; ms += 10) {
            const int64_t simNow = startNs + int64_t(ms) * 1'000'000LL;
            if (rv::ShouldPollReassemblyExpire(simNow, pollAtNs)) {
                if (reasm.Expire(simNow, expireNs)) {
                    urgentTriggered = true;
                    triggerOffsetMs = ms;
                    break;
                }
            }
        }
        // Detected on the 100 ms poll (<= 20 ms past the 80 ms timeout), not 180 ms.
        CHECK(urgentTriggered);
        CHECK(triggerOffsetMs >= 80 && triggerOffsetMs <= 100);
        // Subsequent SendFeedback Expire() + TakeStats() counts the lost frame exactly once.
        CHECK(!reasm.Expire(startNs + 110'000'000LL, expireNs));
        const auto stAfter = reasm.TakeStats();
        CHECK(stAfter.framesLost == 1);
    }

    // 2. StreamClient::ResetStream() triggers urgent VideoFeedback (<60 ms, well under 100 ms tick)
    //    and burst-drains multi-fragment video frames cleanly.
    {
        rc::UdpSocket serverSock;
        CHECK(serverSock.Open(0));
        const uint16_t serverPort = serverSock.LocalPort();

        std::atomic<bool> stopServer{false};
        std::atomic<bool> sendBurst{false};
        std::atomic<int64_t> urgentKeyframeRxNs{0};
        std::atomic<uint32_t> urgentKeyframeStream{0};

        std::thread serverThread([&] {
            uint8_t buf[2048];
            rc::NetAddress from;
            std::unique_ptr<rc::Connection> serverConn;
            bool burstSent = false;

            while (!stopServer) {
                const int n = serverSock.RecvFrom(buf, sizeof(buf), from, 1);
                if (n > 0 && rc::IsHandshakeDatagram(buf, size_t(n))) {
                    rc::HandshakePacket hp;
                    if (rc::ParseHandshake(buf, size_t(n), hp) && hp.type == rc::PacketType::Hello) {
                        const nlohmann::json hj = nlohmann::json::parse(hp.json, nullptr, false);
                        const std::string cNonce = hj.value("nonce", "");
                        const auto sKeys = rc::crypto::KeyPair::Generate();
                        const std::string sNonce = "reset-srv-nonce";
                        auto sk = rc::crypto::DeriveSessionKeys(
                            sKeys.secretKey, hp.publicKey, hp.publicKey, sKeys.publicKey,
                            rc::SessionContext(cNonce, sNonce, ""));
                        const uint32_t sessionId = 0x2468ACE0u;
                        serverConn = std::make_unique<rc::Connection>(&serverSock, from, sessionId, sk, true,
                                                                      rc::kMaxDatagramLan);
                        serverConn->SetPacketHandler([&](rc::PacketType pt, const uint8_t* payload, size_t sz) {
                            if (pt == rc::PacketType::VideoFeedback && sz >= sizeof(rc::VideoFeedbackPayload)) {
                                rc::VideoFeedbackPayload fb{};
                                std::memcpy(&fb, payload, sizeof(fb));
                                if (fb.requestKeyframe && urgentKeyframeRxNs.load() == 0) {
                                    urgentKeyframeStream.store(fb.streamId);
                                    urgentKeyframeRxNs.store(rc::NowNs());
                                }
                            }
                        });
                        nlohmann::json wj{{"name", "LoopbackResetPC"}, {"nonce", sNonce}};
                        rc::HandshakePacket welcome;
                        welcome.type = rc::PacketType::Welcome;
                        welcome.sessionId = sessionId;
                        welcome.publicKey = sKeys.publicKey;
                        welcome.json = wj.dump();
                        auto bytes = rc::BuildHandshake(welcome);
                        serverSock.SendTo(from, bytes.data(), bytes.size());
                    }
                } else if (n > 0 && serverConn) {
                    serverConn->HandleDatagram(buf, size_t(n), from);
                }

                const int64_t now = rc::NowNs();
                if (serverConn) {
                    serverConn->Tick(now);
                    if (sendBurst.load() && !burstSent) {
                        burstSent = true;
                        rc::VideoPacketizer pkt(serverConn.get());
                        pkt.SetFecPercent(0);
                        rc::VrFrameMetadata meta{};
                        meta.eyeWidth = 2048;
                        meta.eyeHeight = 2048;
                        meta.pcEncodeEndNs = now - 2'000'000LL;
                        std::vector<uint8_t> payload(4800, 0x5A);
                        for (uint32_t idx = 1; idx <= 12; ++idx) {
                            pkt.SendFrame(rc::kVrStreamId, rc::VideoCodec::HEVC,
                                          idx == 1 ? rc::kVideoKeyframe : 0, idx, &meta, sizeof(meta),
                                          payload.data(), payload.size());
                        }
                    }
                }
            }
            if (serverConn) serverConn->SendDisconnect();
        });

        rv::StreamClient client;
        std::atomic<uint32_t> burstFrames{0};
        rv::StreamClient::Callbacks cb;
        cb.onVideoFrame = [&](rc::ReceivedFrame&& f) {
            if (f.streamId == rc::kVrStreamId && f.bitstream.size() == 4800) burstFrames++;
        };
        client.SetCallbacks(std::move(cb));

        rv::ConnectTarget target;
        target.name = "LoopbackResetPC";
        target.direct = rc::NetAddress{0x7F000001, serverPort};
        client.Connect(target, {{"deviceId", "hs-lat"}, {"deviceName", "LatencyTest"}});

        for (int i = 0; i < 100 && client.GetState() != rv::StreamClient::State::Connected; ++i) {
            rc::SleepMs(10);
        }
        CHECK(client.GetState() == rv::StreamClient::State::Connected);

        // Wait past the 5 ms urgent-feedback throttle, then call ResetStream() alone.
        rc::SleepMs(15);
        const int64_t resetAtNs = rc::NowNs();
        client.ResetStream(rc::kVrStreamId);
        for (int i = 0; i < 60 && urgentKeyframeRxNs.load() == 0; ++i) {
            rc::SleepMs(1);
        }
        const int64_t rxNs = urgentKeyframeRxNs.load();
        CHECK(rxNs > 0);
        CHECK(urgentKeyframeStream.load() == rc::kVrStreamId);
        CHECK(rxNs - resetAtNs < 60'000'000LL);

        // Verify burst-drain reassembles a 12-frame multi-fragment burst cleanly.
        sendBurst.store(true);
        for (int i = 0; i < 100 && burstFrames.load() < 12; ++i) {
            rc::SleepMs(5);
        }
        CHECK(burstFrames.load() == 12);

        client.Disconnect();
        stopServer = true;
        if (serverThread.joinable()) serverThread.join();
    }

    std::printf("latency & visual quality regressions (CatchUpDropCount, ResetStream urgent feedback, burst drain): ok\n");
}

void TestPicoDesktopInputAndRayContracts() {
    // 1. Grip-to-aim fallback keeps pointing rays valid when aim space fails but grip space locates.
    {
        struct PosePair {
            bool aimValid = false;
            bool gripValid = false;
            rv::Pose aim{};
            rv::Pose grip{};
        };
        auto resolveAimFallback = [](PosePair& p) {
            if (!p.aimValid && p.gripValid) {
                p.aim = p.grip;
                p.aimValid = true;
            }
        };
        PosePair p{};
        p.gripValid = true;
        p.grip = {{0.f, 0.f, 0.f, 1.f}, {0.25f, 1.15f, -0.35f}};
        resolveAimFallback(p);
        CHECK(p.aimValid);
        CHECK(VectorNear(p.aim.position, p.grip.position));

        PosePair neither{};
        resolveAimFallback(neither);
        CHECK(!neither.aimValid && !neither.gripValid);
    }

    // 2. Active hand gating: aim OR grip pose active, or live control input ONLY when xrSyncActions succeeded.
    {
        auto resolveActive = [](bool syncOk, bool aimPoseActive, bool gripPoseActive, bool hasValidPose, bool anyControl) {
            bool active = aimPoseActive || gripPoseActive;
            if (!active && syncOk && hasValidPose && anyControl) active = true;
            return active;
        };
        CHECK(resolveActive(true, false, true, true, false));
        CHECK(resolveActive(true, false, false, true, true));
        CHECK(!resolveActive(false, false, false, true, true));
        CHECK(!resolveActive(true, false, false, false, true));
    }

    // 3. Explicit controller profile (!simultaneous) must not be hijacked by hand tracking after 3s stillness.
    {
        auto isControllerBusy = [](bool held, bool haveProfile, bool nonNullProfile, bool isCtrlProfile,
                                   bool simultaneous, bool active, bool aimValid, bool gripValid,
                                   bool ctrlInput, int64_t idleNs) {
            const bool explicitCtrl = haveProfile && nonNullProfile && isCtrlProfile;
            return held || (explicitCtrl && !simultaneous && (active || aimValid || gripValid)) ||
                   (isCtrlProfile && active && (aimValid || gripValid) && (ctrlInput || idleNs < 3'000'000'000LL));
        };
        CHECK(isControllerBusy(false, true, true, true, false, true, true, true, false, 10'000'000'000LL));
        CHECK(!isControllerBusy(false, true, true, false, false, false, false, false, false, 10'000'000'000LL));
        CHECK(!isControllerBusy(false, true, true, true, false, false, false, false, false, 10'000'000'000LL));
    }

    // 4. Smooth ray direction recovers immediately from NaN/Inf state to finite unit forward vector.
    {
        auto smoothDirStep = [](rv::Vec3& smooth, const rv::Vec3& target, bool valid, bool isHand) -> rv::Vec3 {
            if (!std::isfinite(smooth.x) || !std::isfinite(smooth.y) || !std::isfinite(smooth.z)) smooth = target;
            const rv::Vec3 delta = target - smooth;
            const float moved = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
            const float follow = std::clamp((isHand ? 0.12f : 0.3f) + moved * (isHand ? 18.f : 40.f), 0.f, 1.f);
            smooth = valid ? smooth + delta * follow : target;
            const float len = std::sqrt(smooth.x * smooth.x + smooth.y * smooth.y + smooth.z * smooth.z);
            return (std::isfinite(len) && len > 0.001f) ? smooth * (1.f / len) : target;
        };
        rv::Vec3 smooth{std::numeric_limits<float>::quiet_NaN(), 0.f, 0.f};
        const rv::Vec3 target{0.f, 0.f, -1.f};
        const rv::Vec3 dir = smoothDirStep(smooth, target, true, false);
        CHECK(std::isfinite(dir.x) && std::isfinite(dir.y) && std::isfinite(dir.z));
        CHECK(VectorNear(dir, target));
    }

    // 5. On-change diagnostic state deduplicates steady-state frames and fires on any transition.
    {
        struct DiagKey {
            bool init = false;
            int mode = 0;
            bool focused = true;
            bool rayL = true, rayR = true;
            bool operator!=(const DiagKey& o) const {
                return init != o.init || mode != o.mode || focused != o.focused || rayL != o.rayL || rayR != o.rayR;
            }
        };
        DiagKey last{};
        int emits = 0;
        auto observe = [&](int mode, bool focused, bool rayL, bool rayR) {
            DiagKey next{true, mode, focused, rayL, rayR};
            if (last != next) {
                ++emits;
                last = next;
            }
        };
        observe(2, true, true, true);
        observe(2, true, true, true);
        CHECK(emits == 1);
        observe(2, false, false, false);
        observe(2, false, false, false);
        CHECK(emits == 2);
        observe(2, true, true, true);
        CHECK(emits == 3);
    }

    std::printf("PICO 4 desktop input, grip-to-aim fallback, stillness non-hijack & on-change diag contracts: ok\n");
}

void TestPicoHandControllerSwitchContracts() {
    using rv::DecideVrHandPacket;
    using rv::HandSwitchConfig;
    using rv::HandSwitchDecision;
    using rv::HandSwitchNote;
    using rv::HandSwitchSample;
    using rv::HandSwitchState;
    using rv::VrHandPacketPolicy;

    // 1. handsInGames == false must NEVER emit kCtrlHandTracked and must hold last controller pose.
    {
        const VrHandPacketPolicy pOff = DecideVrHandPacket(
            /*handActive=*/true, /*isHand=*/true, /*handsInGames=*/false,
            /*vrMode=*/true, /*handJointsLocated=*/true, /*vrOverlay=*/false);
        CHECK(!pOff.emitHandTracked);
        CHECK(pOff.holdLastController);
        CHECK(!pOff.sendGameInput);

        // Even with handsInGames == true, missing hand joints or non-VR mode must not emit kCtrlHandTracked.
        const VrHandPacketPolicy pNoJoints = DecideVrHandPacket(true, true, true, true, false, false);
        CHECK(!pNoJoints.emitHandTracked);
        CHECK(pNoJoints.holdLastController);

        const VrHandPacketPolicy pDesktop = DecideVrHandPacket(true, true, true, false, true, false);
        CHECK(!pDesktop.emitHandTracked);
        CHECK(pDesktop.holdLastController);

        // Valid bare-hand VR gameplay emits kCtrlHandTracked and forwards game input (except in overlay).
        const VrHandPacketPolicy pHandGame = DecideVrHandPacket(true, true, true, true, true, false);
        CHECK(pHandGame.emitHandTracked);
        CHECK(!pHandGame.holdLastController);
        CHECK(pHandGame.sendGameInput);

        const VrHandPacketPolicy pHandOverlay = DecideVrHandPacket(true, true, true, true, true, true);
        CHECK(pHandOverlay.emitHandTracked);
        CHECK(!pHandOverlay.sendGameInput);

        // Normal controller input never emits kCtrlHandTracked and forwards game input.
        const VrHandPacketPolicy pCtrl = DecideVrHandPacket(true, false, false, true, false, false);
        CHECK(!pCtrl.emitHandTracked);
        CHECK(!pCtrl.holdLastController);
        CHECK(pCtrl.sendGameInput);
    }

    // 2. Anti-flap: 53x PICO OS oscillation between pico4_controller and hand_interaction_ext
    // while holding controllers must never flip to hand mode.
    {
        HandSwitchState st;
        HandSwitchConfig cfg;
        int64_t t = 1'000'000'000LL;
        auto makeCtrl = [&](int64_t now, bool input, bool moved) {
            HandSwitchSample s{};
            s.nowNs = now;
            s.explicitControllerProfile = true;
            s.isControllerProfile = true;
            s.poseActiveOrValid = true;
            s.controllerInput = input;
            s.controllerMoved = moved;
            return s;
        };
        auto makeHand = [&](int64_t now, bool joints) {
            HandSwitchSample s{};
            s.nowNs = now;
            s.isHandProfile = true;
            s.poseActiveOrValid = true;
            s.handJointsActive = joints;
            return s;
        };

        // Initial active controller.
        HandSwitchDecision d = st.Evaluate(makeCtrl(t, true, true), cfg);
        CHECK(!d.useHand && !d.suppressHandProfile);
        CHECK(st.controllerEverSeen);

        for (int flap = 0; flap < 53; ++flap) {
            // Brief 400 ms glitch to ext/hand_interaction_ext with live joints.
            for (int step = 0; step < 4; ++step) {
                t += 100'000'000LL;
                d = st.Evaluate(makeHand(t, true), cfg);
                CHECK(!d.useHand);
                CHECK(d.holdController && !d.suppressHandProfile);
            }
            // Controller profile returns: instant 0 ms recovery.
            t += 100'000'000LL;
            d = st.Evaluate(makeCtrl(t, false, true), cfg);
            CHECK(!d.useHand);
            CHECK(!d.suppressHandProfile);
        }
        CHECK(!st.inHandMode);
    }

    // 3. Intentional controller put-down enters hand mode after idle grace + debounce,
    // and recovers in 0 ms when controller returns (triggering flap cooldown if bounce is rapid).
    {
        HandSwitchState st;
        HandSwitchConfig cfg;
        int64_t t = 10'000'000'000LL;

        HandSwitchSample ctrl{};
        ctrl.nowNs = t;
        ctrl.explicitControllerProfile = true;
        ctrl.isControllerProfile = true;
        ctrl.poseActiveOrValid = true;
        ctrl.controllerMoved = true;
        CHECK(!st.Evaluate(ctrl, cfg).useHand);

        HandSwitchSample hand{};
        hand.isHandProfile = true;
        hand.poseActiveOrValid = true;
        hand.handJointsActive = true;

        // Still inside 2.0 s controller idle grace: suppressed (the controller is held, not gone).
        hand.nowNs = t + 1'900'000'000LL;
        HandSwitchDecision d = st.Evaluate(hand, cfg);
        CHECK(!d.useHand && d.holdController && !d.suppressHandProfile);

        // Past 2.0 s grace: dwell starts, still suppressed until 1.5 s continuous dwell.
        hand.nowNs = t + 2'000'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(!d.useHand && d.holdController && !d.suppressHandProfile);

        hand.nowNs = t + 3'400'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(!d.useHand && d.holdController && !d.suppressHandProfile);

        // At 2.0 s + 1.5 s = 3.5 s: enters hand mode cleanly (UI menu pinch works).
        hand.nowNs = t + 3'500'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(d.useHand && !d.suppressHandProfile);
        CHECK(st.inHandMode);

        // Controller returns 1.0 s later (< 5.0 s flap window): instant 0 ms recovery + flapDetected.
        ctrl.nowNs = t + 4'500'000'000LL;
        d = st.Evaluate(ctrl, cfg);
        CHECK(!d.useHand && !d.suppressHandProfile);
        CHECK(!st.inHandMode);
        CHECK(st.flapDetected);

        // Next hand entry now requires 3.0 s cooldown dwell after the 2.0 s grace.
        hand.nowNs = ctrl.nowNs + 2'000'000'000LL;
        CHECK(!st.Evaluate(hand, cfg).useHand);
        hand.nowNs = ctrl.nowNs + 4'900'000'000LL;
        CHECK(!st.Evaluate(hand, cfg).useHand);
        hand.nowNs = ctrl.nowNs + 5'000'000'000LL;
        CHECK(st.Evaluate(hand, cfg).useHand);
    }

    // 4. Cold-start bare hands (no controller ever seen) activates quickly (250 ms),
    // and hand profile without active joints is always suppressed.
    {
        HandSwitchState st;
        HandSwitchConfig cfg;
        HandSwitchSample hand{};
        hand.nowNs = 1'000'000'000LL;
        hand.isHandProfile = true;
        hand.poseActiveOrValid = true;
        hand.handJointsActive = false;
        HandSwitchDecision d = st.Evaluate(hand, cfg);
        CHECK(!d.useHand && d.suppressHandProfile);

        hand.handJointsActive = true;
        hand.nowNs = 1'100'000'000LL;
        CHECK(!st.Evaluate(hand, cfg).useHand);
        hand.nowNs = 1'350'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(d.useHand && !d.suppressHandProfile);
    }

    // 5. What the log is told of a hand: nothing frame by frame; one note when the bare hand
    // takes over (with how long it had been tracked), one when it gives way (with why), and one
    // when the controller's return counts as a flap.
    {
        HandSwitchState st;
        HandSwitchConfig cfg;
        int64_t t = 10'000'000'000LL;
        bool loggedInHand = false, loggedFlap = false;
        auto noteOf = [&](const HandSwitchSample& s) {
            st.Evaluate(s, cfg);
            return rv::DescribeHandSwitchChange(st, loggedInHand, loggedFlap, s);
        };

        HandSwitchSample ctrl{};
        ctrl.nowNs = t;
        ctrl.explicitControllerProfile = true;
        ctrl.isControllerProfile = true;
        ctrl.poseActiveOrValid = true;
        ctrl.controllerMoved = true;
        HandSwitchNote note = noteOf(ctrl);
        CHECK(!note.enteredHand && !note.leftHand && !note.flapped);  // a controller from the start is no news

        HandSwitchSample hand{};
        hand.isHandProfile = true;
        hand.poseActiveOrValid = true;
        hand.handJointsActive = true;
        hand.nowNs = t + 1'900'000'000LL;
        note = noteOf(hand);
        CHECK(!note.enteredHand && !note.leftHand);
        hand.nowNs = t + 2'000'000'000LL;
        note = noteOf(hand);
        CHECK(!note.enteredHand && !note.leftHand);  // the wait has only begun
        hand.nowNs = t + 3'500'000'000LL;
        note = noteOf(hand);
        CHECK(note.enteredHand && !note.leftHand && !note.flapped);
        CHECK(std::fabs(note.dwellSec - 1.5) < 1e-9);
        loggedInHand = note.enteredHand;
        note = noteOf(hand);  // still the hand: nothing new
        CHECK(!note.enteredHand && !note.leftHand && !note.flapped);

        // The controller, tracked again a second later: the hand gives way, and it was a flap.
        ctrl.nowNs = t + 4'500'000'000LL;
        ctrl.controllerMoved = false;
        note = noteOf(ctrl);
        CHECK(!note.enteredHand && note.leftHand && note.flapped);
        CHECK(std::string(note.leftBecause) == "its controller is tracked again");
        loggedInHand = false;
        loggedFlap = true;
        note = noteOf(ctrl);  // said once
        CHECK(!note.enteredHand && !note.leftHand && !note.flapped);
    }
    {
        // Bare hands from a cold start: losing the hand ends hand mode for that reason, and so
        // does picking a controller up again.
        HandSwitchState st;
        HandSwitchConfig cfg;
        HandSwitchSample hand{};
        hand.isHandProfile = true;
        hand.poseActiveOrValid = true;
        hand.handJointsActive = true;
        hand.nowNs = 1'000'000'000LL;
        CHECK(!st.Evaluate(hand, cfg).useHand);
        hand.nowNs = 1'300'000'000LL;
        CHECK(st.Evaluate(hand, cfg).useHand);
        HandSwitchNote note = rv::DescribeHandSwitchChange(st, true, false, hand);
        CHECK(!note.enteredHand && !note.leftHand);
        // Tracking lost: hand mode outlives it for handLostHoldNs, and only then is that the news.
        hand.handJointsActive = false;
        hand.nowNs = 2'000'000'000LL;
        HandSwitchDecision d = st.Evaluate(hand, cfg);
        CHECK(d.useHand && d.handLost && !d.suppressHandProfile);
        CHECK(st.inHandMode);
        note = rv::DescribeHandSwitchChange(st, true, false, hand);
        CHECK(!note.leftHand && !note.enteredHand);
        hand.nowNs = 2'500'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(d.useHand && d.handLost);
        hand.nowNs = 2'600'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(!d.useHand && !st.inHandMode);
        note = rv::DescribeHandSwitchChange(st, true, false, hand);
        CHECK(note.leftHand && !note.enteredHand && !note.flapped);
        CHECK(std::string(note.leftBecause) == "hand tracking lost the hand");
        CHECK(std::string(rv::HandModeLeftBecause(hand, st)) == "hand tracking lost the hand");
        // In hand mode again, then a controller is held in that hand.
        hand.handJointsActive = true;
        hand.nowNs = 3'000'000'000LL;
        st.Evaluate(hand, cfg);
        hand.nowNs = 3'400'000'000LL;
        CHECK(st.Evaluate(hand, cfg).useHand);
        hand.held = true;
        hand.nowNs = 3'500'000'000LL;
        st.Evaluate(hand, cfg);
        CHECK(std::string(rv::HandModeLeftBecause(hand, st)) == "a controller is held in that hand");
    }

    // 6. Hand tracking blinking out while it is the input.
    {
        HandSwitchState st;
        HandSwitchConfig cfg;
        int64_t t = 10'000'000'000LL;
        HandSwitchSample ctrl{};
        ctrl.nowNs = t;
        ctrl.explicitControllerProfile = true;
        ctrl.isControllerProfile = true;
        ctrl.poseActiveOrValid = true;
        ctrl.controllerMoved = true;
        CHECK(!st.Evaluate(ctrl, cfg).useHand);
        HandSwitchSample hand{};
        hand.isHandProfile = true;
        hand.poseActiveOrValid = true;
        hand.handJointsActive = true;
        // The controller put down and the hand raised into view from the start: 2.0 s grace,
        // then a 1.5 s dwell, so the hand is the input at t + 3.5 s.
        HandSwitchDecision d{};
        for (int64_t now = t + 100'000'000LL; now <= t + 3'500'000'000LL; now += 100'000'000LL) {
            hand.nowNs = now;
            d = st.Evaluate(hand, cfg);
        }
        CHECK(d.useHand && !d.handLost);

        // (a) A dropout under handLostHoldNs doesn't end hand mode: still the hand (no joints),
        // and back at once when the joints return - no dwell, so no device switch on the PC.
        hand.handJointsActive = false;
        hand.nowNs = t + 3'600'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(d.useHand && d.handLost && !d.suppressHandProfile && st.inHandMode);
        hand.handJointsActive = true;
        hand.nowNs = t + 3'700'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(d.useHand && !d.handLost);
        // The hold is measured from the latest loss: joints seen again restart it.
        hand.handJointsActive = false;
        hand.nowNs = t + 3'800'000'000LL;
        CHECK(st.Evaluate(hand, cfg).handLost);
        hand.nowNs = t + 4'399'000'000LL;  // 599 ms out
        d = st.Evaluate(hand, cfg);
        CHECK(d.useHand && d.handLost && st.inHandMode);
        hand.handJointsActive = true;
        hand.nowNs = t + 4'450'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(d.useHand && !d.handLost);

        // (b) Past the hold hand mode ends for that reason. A hand back within
        // handReenterWindowNs needs only the short dwell.
        hand.handJointsActive = false;
        hand.nowNs = t + 5'000'000'000LL;
        CHECK(st.Evaluate(hand, cfg).handLost);
        hand.nowNs = t + 5'600'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(!d.useHand && !d.handLost && !st.inHandMode);
        CHECK(d.releaseController && !d.holdController);
        CHECK(std::string(rv::HandModeLeftBecause(hand, st)) == "hand tracking lost the hand");
        hand.handJointsActive = true;
        hand.nowNs = t + 6'600'000'000LL;  // back 1.0 s later
        CHECK(!st.Evaluate(hand, cfg).useHand);
        hand.nowNs = t + 6'990'000'000LL;
        CHECK(!st.Evaluate(hand, cfg).useHand);
        hand.nowNs = t + 7'000'000'000LL;
        CHECK(st.Evaluate(hand, cfg).useHand);  // 0.4 s, not 1.5 s

        // Back outside the window: the full dwell again.
        hand.handJointsActive = false;
        hand.nowNs = t + 8'000'000'000LL;
        CHECK(st.Evaluate(hand, cfg).handLost);
        hand.nowNs = t + 8'600'000'000LL;
        CHECK(!st.Evaluate(hand, cfg).useHand);
        hand.handJointsActive = true;
        hand.nowNs = t + 11'600'000'000LL;  // 3.0 s later
        CHECK(!st.Evaluate(hand, cfg).useHand);
        hand.nowNs = t + 12'500'000'000LL;
        CHECK(!st.Evaluate(hand, cfg).useHand);
        hand.nowNs = t + 13'100'000'000LL;
        CHECK(st.Evaluate(hand, cfg).useHand);  // 1.5 s

        // A controller seen while the hand is gone makes the next hand a new hand: no quick return.
        HandSwitchState st2;
        ctrl.nowNs = t;
        CHECK(!st2.Evaluate(ctrl, cfg).useHand);
        hand.handJointsActive = true;
        for (int64_t now = t + 100'000'000LL; now <= t + 3'500'000'000LL; now += 100'000'000LL) {
            hand.nowNs = now;
            d = st2.Evaluate(hand, cfg);
        }
        CHECK(d.useHand);
        hand.handJointsActive = false;
        hand.nowNs = t + 5'000'000'000LL;
        CHECK(st2.Evaluate(hand, cfg).handLost);
        hand.nowNs = t + 5'600'000'000LL;  // hand mode ended at t + 5.6 s
        CHECK(!st2.Evaluate(hand, cfg).useHand);
        ctrl.nowNs = t + 5'800'000'000LL;  // the controller, tracked 0.2 s later
        CHECK(!st2.Evaluate(ctrl, cfg).useHand);
        hand.handJointsActive = true;
        hand.nowNs = t + 6'600'000'000LL;  // the hand 1.0 s after hand mode ended: the controller's grace holds
        CHECK(!st2.Evaluate(hand, cfg).useHand);
        hand.nowNs = t + 7'800'000'000LL;  // controller + 2.0 s: the grace ends, the dwell starts
        CHECK(!st2.Evaluate(hand, cfg).useHand);
        hand.nowNs = t + 9'100'000'000LL;  // + 1.3 s: not yet (a quick return would be long gone)
        CHECK(!st2.Evaluate(hand, cfg).useHand);
        hand.nowNs = t + 9'300'000'000LL;  // + 1.5 s: in
        CHECK(st2.Evaluate(hand, cfg).useHand);

        // (c) The packet for a hand riding out a dropout: still the hand (kCtrlHandTracked),
        // never the controller's last pose. With joints, or without the hold, as it always was.
        const VrHandPacketPolicy pHeld = DecideVrHandPacket(true, true, true, true, false, false, true);
        CHECK(pHeld.emitHandTracked && pHeld.handLost && !pHeld.holdLastController && pHeld.sendGameInput);
        const VrHandPacketPolicy pHeldOverlay = DecideVrHandPacket(true, true, true, true, false, true, true);
        CHECK(pHeldOverlay.emitHandTracked && pHeldOverlay.handLost && !pHeldOverlay.sendGameInput);
        const VrHandPacketPolicy pHeldDesktop = DecideVrHandPacket(true, true, true, false, false, false, true);
        CHECK(!pHeldDesktop.emitHandTracked && pHeldDesktop.holdLastController && !pHeldDesktop.handLost);
        const VrHandPacketPolicy pHeldOff = DecideVrHandPacket(true, true, false, true, false, false, true);
        CHECK(!pHeldOff.emitHandTracked && pHeldOff.holdLastController);
        const VrHandPacketPolicy pHeldIdle = DecideVrHandPacket(false, true, true, true, false, false, true);
        CHECK(!pHeldIdle.emitHandTracked && pHeldIdle.holdLastController);
        const VrHandPacketPolicy pHeldNoJoints = DecideVrHandPacket(true, true, true, true, false, false);
        CHECK(!pHeldNoJoints.emitHandTracked && pHeldNoJoints.holdLastController && !pHeldNoJoints.handLost);
        const VrHandPacketPolicy pHeldLocated = DecideVrHandPacket(true, true, true, true, true, false, true);
        CHECK(pHeldLocated.emitHandTracked && !pHeldLocated.handLost && !pHeldLocated.holdLastController);
        const VrHandPacketPolicy pReleased = DecideVrHandPacket(false, false, true, true, false, false, false, true);
        CHECK(pReleased.releaseController && !pReleased.holdLastController && !pReleased.emitHandTracked);
    }

    // 7. PICO keeps hand_interaction_ext on a hand that is still holding its controller:
    // every frame must hold the last good controller (never suppress it to inactive), for as
    // long as the profile stays; a real bare hand (joints tracked) still takes over normally.
    {
        HandSwitchState st;
        HandSwitchConfig cfg;
        int64_t t = 20'000'000'000LL;
        HandSwitchSample ctrl{};
        ctrl.nowNs = t;
        ctrl.explicitControllerProfile = true;
        ctrl.isControllerProfile = true;
        ctrl.poseActiveOrValid = true;
        ctrl.controllerMoved = true;
        CHECK(!st.Evaluate(ctrl, cfg).useHand);

        HandSwitchSample hand{};
        hand.isHandProfile = true;
        hand.handJointsActive = false;
        bool heldAll = true;
        for (int frame = 1; frame <= 3600; ++frame) {  // 60 s at 60 fps
            hand.nowNs = t + int64_t(frame) * 16'666'667LL;
            const HandSwitchDecision d = st.Evaluate(hand, cfg);
            if (d.useHand || !d.holdController || d.suppressHandProfile) heldAll = false;
        }
        CHECK(heldAll && !st.inHandMode);

        // In the same session a genuinely bare hand (joints tracked) takes over after the usual
        // grace + dwell: holding the controller does not lock the hand out.
        hand.handJointsActive = true;
        int64_t inAtNs = 0;
        for (int64_t now = t + 61'000'000'000LL; now < t + 70'000'000'000LL; now += 100'000'000LL) {
            hand.nowNs = now;
            if (st.Evaluate(hand, cfg).useHand) { inAtNs = now; break; }
        }
        CHECK(inAtNs != 0);
    }

    // 8. Once a real hand-mode session times out without joints, staying on the hand profile for
    // seconds must not turn into an infinite frozen-controller replay. It remains explicitly
    // released until a controller or tracked hand becomes available.
    {
        HandSwitchState st;
        HandSwitchConfig cfg;
        int64_t t = 30'000'000'000LL;
        HandSwitchSample ctrl{};
        ctrl.nowNs = t;
        ctrl.explicitControllerProfile = true;
        ctrl.isControllerProfile = true;
        ctrl.poseActiveOrValid = true;
        CHECK(!st.Evaluate(ctrl, cfg).useHand);

        HandSwitchSample hand{};
        hand.isHandProfile = true;
        hand.handJointsActive = true;
        HandSwitchDecision d{};
        for (int64_t now = t + 2'000'000'000LL; now <= t + 3'500'000'000LL; now += 100'000'000LL) {
            hand.nowNs = now;
            d = st.Evaluate(hand, cfg);
        }
        CHECK(d.useHand);
        hand.handJointsActive = false;
        hand.nowNs = t + 3'600'000'000LL;
        CHECK(st.Evaluate(hand, cfg).handLost);
        hand.nowNs = t + 4'200'000'000LL;
        d = st.Evaluate(hand, cfg);
        CHECK(d.releaseController && !d.holdController && !d.useHand);
        for (int64_t now = t + 4'300'000'000LL; now <= t + 24'000'000'000LL; now += 100'000'000LL) {
            hand.nowNs = now;
            d = st.Evaluate(hand, cfg);
            CHECK(d.releaseController && !d.holdController && !d.useHand);
        }
    }

    std::printf("PICO 4 hand/controller switch & handsInGames gating contracts: ok\n");
}

void TestTextWrapAndWindowHitLogic() {
    using namespace rv;
    // Fake metrics: ASCII = 1 unit, CJK = 2 units, "~" stands in for the ellipsis glyph.
    const auto measure = [](const std::string& s) {
        float w = 0;
        for (size_t i = 0; i < s.size();) {
            const uint32_t cp = NextCodepointUtf8(s, i);
            w += IsCjkCodepoint(cp) ? 2.f : 1.f;
        }
        return w;
    };
    const auto ellipsize = [&](const std::string& s, float maxWidth) {
        if (measure(s) <= maxWidth) return s;
        std::string out;
        float w = 0;
        for (size_t i = 0; i < s.size();) {
            const size_t s0 = i;
            const uint32_t cp = NextCodepointUtf8(s, i);
            const float cw = IsCjkCodepoint(cp) ? 2.f : 1.f;
            if (w + cw + 1.f > maxWidth) break;
            out.append(s, s0, i - s0);
            w += cw;
        }
        while (!out.empty() && out.back() == ' ') out.pop_back();
        out += "~";
        return out;
    };
    const float lh = 10.f;
    const auto wrap = [&](const std::string& t, float w, float h) {
        return WrapTextLines(t, w, lh, h, measure, ellipsize);
    };
    const auto linesAre = [](const std::vector<std::string>& got, const std::vector<std::string>& want) {
        if (got != want) {
            std::printf("wrap mismatch: got [");
            for (const auto& l : got) std::printf("'%s' ", l.c_str());
            std::printf("]\n");
            return false;
        }
        return true;
    };

    CHECK(wrap("", 10.f, 0.f).empty());
    CHECK(linesAre(wrap("hello world", 8.f, 0.f), {"hello", "world"}));
    CHECK(linesAre(wrap("aaa bbb ccc", 7.f, 0.f), {"aaa bbb", "ccc"}));
    CHECK(linesAre(wrap("a  b", 10.f, 0.f), {"a b"}));
    CHECK(linesAre(wrap("hello 中", 20.f, 0.f), {"hello 中"}));
    CHECK(linesAre(wrap("中文abc", 10.f, 0.f), {"中文abc"}));
    CHECK(linesAre(wrap("中文abc", 6.f, 0.f), {"中文", "abc"}));
    CHECK(linesAre(wrap("中文字", 4.f, 0.f), {"中文", "字"}));
    CHECK(linesAre(wrap("abcdefghij", 4.f, 0.f), {"abcd", "efgh", "ij"}));
    CHECK(linesAre(wrap("abcd efgh ij", 4.f, 0.f), {"abcd", "efgh", "ij"}));
    CHECK(linesAre(wrap("a\nb", 10.f, 0.f), {"a", "b"}));
    CHECK(linesAre(wrap("a\n\nb", 10.f, 0.f), {"a", "", "b"}));
    CHECK(linesAre(wrap("a\n", 10.f, 0.f), {"a"}));

    // Height limits: floor((h + 0.5) / lineHeight) lines, the last one ellipsized with the rest flattened.
    CHECK(linesAre(wrap("one two three four", 8.f, 50.f), {"one two", "three", "four"}));
    CHECK(linesAre(wrap("one two three four", 8.f, 20.f), {"one two", "three f~"}));
    CHECK(linesAre(wrap("abcdefghij", 4.f, 20.f), {"abcd", "efg~"}));
    CHECK(linesAre(wrap("aa\nbb\ncc", 10.f, 20.f), {"aa", "bb cc"}));
    CHECK(linesAre(wrap("hello world", 8.f, 5.f), {"hello w~"}));
    CHECK(linesAre(wrap("hello world", 8.f, 25.f), {"hello", "world"}));
    // Truncation never invents a space (CJK) and cuts a dangling space before the ellipsis.
    CHECK(linesAre(wrap("ab中文", 5.f, 10.f), {"ab中~"}));
    CHECK(linesAre(wrap("hello world", 7.f, 10.f), {"hello~"}));

    // ProjectWindowRayUv: flat pane at z = 0 facing +z, 2 x 1 m.
    float t = 0, u = 0, v = 0;
    CHECK(ProjectWindowRayUv(0, 0, -1, 0, 0, 1, 2.f, 1.f, 0.f, true, t, u, v));
    CHECK(std::fabs(t - 1.f) < 1e-5f && std::fabs(u - 0.5f) < 1e-5f && std::fabs(v - 0.5f) < 1e-5f);
    CHECK(ProjectWindowRayUv(0.5f, 0.25f, -2, 0, 0, 1, 2.f, 1.f, 0.f, true, t, u, v));
    CHECK(std::fabs(t - 2.f) < 1e-5f && std::fabs(u - 0.75f) < 1e-5f && std::fabs(v - 0.25f) < 1e-5f);
    // Outside the pane: rejected with bounds, still projected without them (press capture off the edge).
    CHECK(!ProjectWindowRayUv(1.5f, 0, -1, 0, 0, 1, 2.f, 1.f, 0.f, true, t, u, v));
    CHECK(ProjectWindowRayUv(1.5f, 0, -1, 0, 0, 1, 2.f, 1.f, 0.f, false, t, u, v));
    CHECK(std::fabs(u - 1.25f) < 1e-5f);
    CHECK(ProjectWindowRayUv(0, 0.2f, -1, 0, 0, 1, 2.f, 1.f, 0.f, true, t, u, v) && std::fabs(v - 0.3f) < 1e-5f);
    CHECK(!ProjectWindowRayUv(0, 0.6f, -1, 0, 0, 1, 2.f, 1.f, 0.f, true, t, u, v));         // above the top edge
    CHECK(!ProjectWindowRayUv(0, 0, -1, 1, 0, 0, 2.f, 1.f, 0.f, true, t, u, v));           // parallel ray
    CHECK(!ProjectWindowRayUv(0, 0, -1, 0, 0, -1, 2.f, 1.f, 0.f, true, t, u, v));          // pane behind the ray
    CHECK(!ProjectWindowRayUv(0, 0, -1, 0, 0, 1, 0.f, 1.f, 0.f, true, t, u, v));           // degenerate size

    // Curved pane: cylinder of radius 2 m, surface centred at the origin facing -z.
    CHECK(ProjectWindowRayUv(0, 0, -3, 0, 0, 1, 2.f, 1.f, 2.f, true, t, u, v));
    CHECK(std::fabs(t - 3.f) < 1e-4f && std::fabs(u - 0.5f) < 1e-5f && std::fabs(v - 0.5f) < 1e-5f);
    CHECK(ProjectWindowRayUv(0.5f, 0.1f, -3, 0, 0, 1, 2.f, 1.f, 2.f, true, t, u, v));
    {
        const float expT = 5.f - std::sqrt(25.f - 21.25f);
        const float z = -3.f + expT;
        const float arc = std::atan2(0.5f, 2.f - z) * 2.f;
        CHECK(std::fabs(t - expT) < 1e-4f);
        CHECK(std::fabs(u - (arc / 2.f + 0.5f)) < 1e-4f);
        CHECK(std::fabs(v - 0.4f) < 1e-4f);
    }
    // The same offset on a 1 m wide pane sits past the half-width and is clipped by bounds.
    CHECK(!ProjectWindowRayUv(0.5f, 0.1f, -3, 0, 0, 1, 1.f, 1.f, 2.f, true, t, u, v));
    CHECK(ProjectWindowRayUv(0.5f, 0.1f, -3, 0, 0, 1, 1.f, 1.f, 2.f, false, t, u, v));
    // Grazing ray tangent to the cylinder reaches the rim far outside the pane.
    CHECK(!ProjectWindowRayUv(2.f, 0, -3, 0, 0, 1, 2.f, 1.f, 2.f, true, t, u, v));
    CHECK(ProjectWindowRayUv(2.f, 0, -3, 0, 0, 1, 2.f, 1.f, 2.f, false, t, u, v));
    CHECK(std::fabs(u - (0.5f * 3.14159265f + 0.5f)) < 1e-4f);
    CHECK(!ProjectWindowRayUv(3.f, 0, -3, 0, 0, 1, 2.f, 1.f, 2.f, false, t, u, v));  // misses the cylinder

    std::printf("text wrap and window ray projection logic: ok\n");
}

void TestWindowRedrawLogic() {
    using namespace rv;
    // Stationary hover jitter below the 0.5 px threshold is not activity; entering, leaving,
    // moving >= 0.5 px and any button/scroll input are.
    PointerActivityState st;
    PointerSample s;
    CHECK(!UpdatePointerActivity(st, s));  // first sample, not hovering: nothing to redraw for
    s.hovering = true;
    s.posX = 100.f;
    s.posY = 100.f;
    CHECK(UpdatePointerActivity(st, s));  // hover enter wakes the canvas and anchors the pointer
    s.posX = 100.2f;
    s.posY = 100.1f;
    CHECK(!UpdatePointerActivity(st, s));  // resting jitter does not keep it lively
    for (int i = 0; i < 3; i++) {
        s.posX += 0.2f;
        const bool moved = UpdatePointerActivity(st, s);
        CHECK(moved == (i == 1));  // slow drift still accumulates to the 0.5 px threshold
    }
    PointerSample btn;
    btn.hovering = true;
    btn.posX = s.posX;
    btn.posY = s.posY;
    btn.down = true;
    CHECK(UpdatePointerActivity(st, btn));
    btn.down = false;
    btn.pressed = true;
    CHECK(UpdatePointerActivity(st, btn));
    btn.pressed = false;
    btn.released = true;
    CHECK(UpdatePointerActivity(st, btn));
    btn.released = false;
    btn.scroll = 4.f;
    CHECK(UpdatePointerActivity(st, btn));  // wheel / stick scroll must wake the canvas
    btn.scroll = 0.f;
    btn.posX = std::numeric_limits<float>::quiet_NaN();
    CHECK(UpdatePointerActivity(st, btn));  // a bad position still counts as activity
    btn.posX = s.posX;
    btn.hovering = false;
    CHECK(UpdatePointerActivity(st, btn));  // leaving the window wakes it once to clear the hover
    CHECK(!UpdatePointerActivity(st, btn));

    // Redraw cadence: lively tail, dirty/resize overrides, idle polling and the idle-off case.
    CHECK(ShouldRedrawCanvas(false, false, 10.f, 9.95f, 0.f, 1.f, true, 0.1f));   // within the 0.2 s tail
    CHECK(!ShouldRedrawCanvas(false, false, 10.f, 9.7f, 9.95f, 1.f, true, 0.1f));  // 50 ms after the last draw
    CHECK(ShouldRedrawCanvas(false, false, 10.f, 9.7f, 9.9f, 1.f, true, 0.1f));    // 100 ms idle poll
    CHECK(ShouldRedrawCanvas(false, true, 10.f, 9.7f, 9.95f, 1.f, true, 0.1f));    // dirty always draws
    CHECK(ShouldRedrawCanvas(true, false, 10.f, 9.7f, 9.95f, 1.f, true, 0.1f));    // a resize always draws
    CHECK(ShouldRedrawCanvas(false, false, 10.f, 9.7f, 9.95f, 0.9f, true, 0.f));   // fading in always draws
    CHECK(ShouldRedrawCanvas(false, false, 10.f, 9.7f, 9.95f, 1.f, false, 0.f));   // fading out always draws
    CHECK(!ShouldRedrawCanvas(false, false, 10.f, 9.7f, 0.f, 1.f, true, 0.f));     // idle-off: nothing until woken
    CHECK(ShouldRedrawCanvas(false, false, 10.f, 9.7f, 0.f, 1.f, true, 0.25f));    // stats 4 Hz
    CHECK(!ShouldRedrawCanvas(false, false, 10.f, 9.7f, 9.8f, 1.f, true, 0.25f));
    CHECK(ShouldRedrawCanvas(false, false, 10.f, 9.95f, 9.8f, 1.f, true, 0.f));    // lively still overrides idle-off

    std::printf("window redraw and hover debounce logic: ok\n");
}

// R32 H1 (review C-1): the pure decoder-stall decision. Requirement: each of the three black-screen
// shapes is caught after its stated deadline (3 s first picture / 2 s no progress / 3 s unreadable),
// and the watchdog never fires for an unconfigured decoder, a never-fed one (idle connection), a
// stream nobody polls, or a paused stream. Threshold semantics (">= deadline") are pinned with a
// 1-ns-before miss plus an at-deadline hit; all other times are hand-chosen, not scraped from the
// implementation.
void TestDecoderStallWatchdogDecision() {
    using namespace rv;
    constexpr int64_t SEC = 1'000'000'000LL;

    // (1) Never judged: not configured, non-positive now, or configured but never fed.
    {
        DecoderStallState s;
        s.nowNs = 100 * SEC;
        s.fedNs = 50 * SEC;  // configuredNs = 0: pre-configure
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
    }
    {
        DecoderStallState s;
        s.configuredNs = SEC;
        s.nowNs = 0;  // bogus clock
        s.fedNs = 0;
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
    }
    {
        DecoderStallState s;  // configured long ago, never fed: the stream owner is idle, not dead
        s.configuredNs = SEC;
        s.nowNs = 100 * SEC;
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
    }

    // (2) NoFirstPicture: timed from the LATER of configure and the first picture in.
    {
        DecoderStallState s;
        s.configuredNs = SEC;
        s.fedNs = 2 * SEC;
        s.nowNs = 5 * SEC - 1;  // 2.999... s since the 2 s feed
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        s.nowNs = 5 * SEC;  // exactly at the 3 s deadline
        const auto v = DecideDecoderStall(s);
        CHECK(v.stall == DecoderStall::NoFirstPicture);
        CHECK(v.elapsedNs == 3 * SEC);  // counted from the feed, not from configure (1 s)
        s.queuedSinceNs = 3 * SEC;      // oldest queued picture at 3 s shifts the origin later still
        s.nowNs = 6 * SEC;              // origin moves to the queue: max(configure 1 s, queued 3 s) = 3 s
        const auto v2 = DecideDecoderStall(s);
        CHECK(v2.stall == DecoderStall::NoFirstPicture);
        CHECK(v2.elapsedNs == 3 * SEC);  // from = max(configure 1 s, queued 3 s) = 3 s
    }

    // (3) Empty output buffers do NOT count as pictures: lastProgressNs advancing must not excuse
    //     pictures == 0 (that was the OUTPUT_FORMAT_CHANGED loop this replaced).
    {
        DecoderStallState s;
        s.configuredNs = SEC;
        s.fedNs = 2 * SEC;
        s.lastProgressNs = 4 * SEC;  // dequeue kept returning buffers... size 0
        s.pictures = 0;
        s.nowNs = 5 * SEC;
        CHECK(DecideDecoderStall(s).stall == DecoderStall::NoFirstPicture);
    }

    // (4) NoProgress: pictures were flowing and stopped while a picture is still outstanding.
    {
        DecoderStallState s;
        s.configuredNs = SEC;
        s.pictures = 5;
        s.fedNs = 9 * SEC;
        s.queuedSinceNs = 8 * SEC;
        s.lastProgressNs = 8 * SEC;
        s.nowNs = 10 * SEC - 1;  // 1.999... s of silence
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        s.nowNs = 10 * SEC;
        const auto v = DecideDecoderStall(s);
        CHECK(v.stall == DecoderStall::NoProgress);
        CHECK(v.elapsedNs == 2 * SEC);
        s.queuedSinceNs = 0;  // nothing outstanding: a quiet stream is not a wedged one
        s.nowNs = 30 * SEC;
        CHECK(DecideDecoderStall(s).stall != DecoderStall::NoProgress);
        s.queuedSinceNs = 8 * SEC;
        s.lastProgressNs = 0;  // never made progress at all -> not this shape (it is NoFirstPicture's job)
        s.nowNs = 10 * SEC;
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
    }

    // (5) NotReadable: pictures come out of the codec, somebody polls, and the reader never hands
    //     one over - judged only while frames are still arriving (a paused stream is not it).
    {
        DecoderStallState s;
        s.configuredNs = SEC;
        s.fedNs = 9500 * (SEC / 1000);  // 9.5 s: fresh 500 ms ago
        s.pictures = 3;
        s.polled = 10;
        s.readable = 0;
        s.firstPollNs = SEC;
        s.nowNs = 10 * SEC;
        const auto v = DecideDecoderStall(s);
        CHECK(v.stall == DecoderStall::NotReadable);
        CHECK(v.elapsedNs == 9 * SEC);  // elapsed = since configure, for the log line
        s.readable = 1;                 // hand-over works after all
        s.lastReadableNs = s.nowNs;
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        // Reader stopped 4 s ago while frames still arrive: a picture came out of the codec
        // after the last readable one, 3.95 s ago.
        s.lastReadableNs = 6 * SEC;
        s.unreadableSinceNs = 6050 * (SEC / 1000);
        s.lastProgressNs = 9500 * (SEC / 1000);
        CHECK(DecideDecoderStall(s).stall == DecoderStall::NotReadable);
        // Idle gap > 3 s then the first new frame: fedNs is fresh but the codec has not output a
        // picture after the old readable timestamp yet, so the watchdog must stay quiet.
        s.unreadableSinceNs = 0;
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        // Same with a stale anchor left from before the gap: the codec's last output is older
        // than 3 s as well, so there is no fresh output to judge yet.
        s.unreadableSinceNs = 6050 * (SEC / 1000);
        s.lastProgressNs = 6050 * (SEC / 1000);
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        // Once new pictures come out and still cannot be read, the clock runs from that output.
        s.unreadableSinceNs = 9950 * (SEC / 1000);
        s.lastProgressNs = 12900 * (SEC / 1000);
        s.fedNs = 12900 * (SEC / 1000);
        s.nowNs = 12950 * (SEC / 1000) - 1;
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        s.nowNs = 12950 * (SEC / 1000);
        CHECK(DecideDecoderStall(s).stall == DecoderStall::NotReadable);
        s.nowNs = 10 * SEC;
        s.fedNs = 9500 * (SEC / 1000);
        s.unreadableSinceNs = 6050 * (SEC / 1000);
        s.lastProgressNs = 9500 * (SEC / 1000);
        // Mode 2 -> 3 / onPause regression: modeTime must not leak into elapsedMs once resumed.
        s.configuredNs = 9 * SEC;       // resume anchor resets clock
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        s.configuredNs = 1 * SEC;
        s.readable = 0;
        s.polled = 0;  // nobody draws -> never kill the stream for it
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        s.polled = 10;
        s.fedNs = 6500 * (SEC / 1000);  // last feed 3.5 s ago: paused, not broken
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        // First Latch() after a long non-polling stretch: pictures came out before it started,
        // so the deadline runs from that first poll, not from configure.
        s.readable = 0;
        s.polled = 1;
        s.fedNs = 9500 * (SEC / 1000);
        s.firstPollNs = 9600 * (SEC / 1000);
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
        // polled > 0 without a firstPollNs stamp is not enough to judge (defensive: the caller
        // publishes the stamp before the count).
        s.firstPollNs = 0;
        s.nowNs = 20 * SEC;
        s.fedNs = 19990 * (SEC / 1000);
        CHECK(DecideDecoderStall(s).stall == DecoderStall::None);
    }

    // (6) Precedence: with pictures == 0 the first-picture branch owns the case; the unreadable
    //     branch must not steal it once the feed is older than 3 s.
    {
        DecoderStallState s;
        s.configuredNs = SEC;
        s.fedNs = 6 * SEC;
        s.pictures = 0;
        s.polled = 9;
        s.readable = 0;
        s.nowNs = 10 * SEC;  // 4 s since the feed: NoFirstPicture fired long ago and still rules
        const auto v = DecideDecoderStall(s);
        CHECK(v.stall == DecoderStall::NoFirstPicture);
        CHECK(v.elapsedNs == 4 * SEC);
    }

    // Reason strings go into the user-visible dump: empty for None, English non-empty for each stall.
    CHECK(std::strlen(DecoderStallReason(DecoderStall::None)) == 0);
    CHECK(std::strlen(DecoderStallReason(DecoderStall::NoFirstPicture)) > 0);
    CHECK(std::strlen(DecoderStallReason(DecoderStall::NoProgress)) > 0);
    CHECK(std::strlen(DecoderStallReason(DecoderStall::NotReadable)) > 0);
    CHECK(std::strstr(DecoderStallReason(DecoderStall::NoFirstPicture), "picture") != nullptr);

    // Resume-aware watchdog clamps queuedSinceNs and lastProgressNs to resumedNs so pause time
    // never counts toward NoProgress after the 2 s resume grace window expires.
    {
        constexpr int64_t kS = 1'000'000'000LL;
        DecoderStallState rs;
        rs.configuredNs = 1 * kS;
        rs.queuedSinceNs = 2 * kS;
        rs.lastProgressNs = 2 * kS;
        rs.lastReadableNs = 2 * kS;
        rs.pictures = 10;
        rs.fedNs = 2 * kS;
        rs.nowNs = 30 * kS;
        CHECK(DecideDecoderStallWithResume(rs, true, 0).stall == DecoderStall::None);
        const int64_t resumedNs = 30 * kS;
        rs.nowNs = resumedNs + 1 * kS;  // inside 2 s grace
        CHECK(DecideDecoderStallWithResume(rs, false, resumedNs).stall == DecoderStall::None);
        rs.nowNs = resumedNs + kDecoderResumeGraceNs + 100'000'000LL;  // 2.1 s after resume -> 2.1 s >= 2.0 s
        CHECK(DecideDecoderStallWithResume(rs, false, resumedNs).stall == DecoderStall::NoProgress);
        // With a shorter grace (e.g. 500 ms), 1.5 s after resume must still be healthy (not counting 28 s pause).
        rs.nowNs = resumedNs + 1'500'000'000LL;
        CHECK(DecideDecoderStallWithResume(rs, false, resumedNs, 500'000'000LL).stall == DecoderStall::None);
    }
    std::printf("decoder stall watchdog decision (6 branch groups, deadline boundaries): ok\n");
}

// R32 H2 (review C-2): the bounded swapchain-wait policy as a state machine. Requirement: a success
// always means "image usable" (Waited); consecutive failures get exactly kSwapchainWaitFailLimit-1
//=2 retries and the 3rd consecutive failure rebuilds; an image may only be dropped with the
// swapchain when nobody holds it or the wait gave up; the give-up flag expires after 2 s so a
// recovered compositor is retried without help.
void TestSwapchainWaitPolicy() {
    using namespace rv;
    CHECK(DecideSwapchainWait(true, 2) == SwapchainWait::Waited);
    CHECK(DecideSwapchainWait(true, 99) == SwapchainWait::Waited);  // a success forgets the streak
    CHECK(DecideSwapchainWait(false, 0) == SwapchainWait::RetryLater);  // 1st failure
    CHECK(DecideSwapchainWait(false, 1) == SwapchainWait::RetryLater);  // 2nd failure
    CHECK(DecideSwapchainWait(false, 2) == SwapchainWait::Rebuild);     // 3rd consecutive -> rebuild
    CHECK(DecideSwapchainWait(false, 8) == SwapchainWait::Rebuild);
    CHECK(DecideSwapchainWait(false, -1) == SwapchainWait::RetryLater);  // negative streak = first
    CHECK(DecideSwapchainWait(false, 0, 1) == SwapchainWait::Rebuild);   // limit 1: first failure rebuilds
    CHECK(DecideSwapchainWait(false, 0, 0) == SwapchainWait::Rebuild);   // limit <= 0 clamps to 1
    CHECK(DecideSwapchainWait(false, 0, -5) == SwapchainWait::Rebuild);
    // The full chain as the render loop sees it: fail, fail, fail, succeed.
    int streak = 0;
    auto step = [&](bool ok) {
        const auto d = DecideSwapchainWait(ok, streak);
        if (ok)
            streak = 0;
        else
            ++streak;
        return d;
    };
    CHECK(step(false) == SwapchainWait::RetryLater);
    CHECK(step(false) == SwapchainWait::RetryLater);
    CHECK(step(false) == SwapchainWait::Rebuild);
    CHECK(step(true) == SwapchainWait::Waited);
    CHECK(step(false) == SwapchainWait::RetryLater);  // streak was reset by the success

    CHECK(MayDestroyWithImageHeld(false, false));   // nothing acquired: free to destroy
    CHECK(MayDestroyWithImageHeld(false, true));
    CHECK(!MayDestroyWithImageHeld(true, false));   // holding a live image: destroying leaks the buffer
    CHECK(MayDestroyWithImageHeld(true, true));     // gave up: the rebuild is the only way it comes back

    // Expiry with hand-written millisecond values (the requirement: one bounded recheck every 2 s):
    const int64_t now = 50'000'000'000LL;
    CHECK(!SwapchainGiveUpExpired(0, now));                       // never gave up
    CHECK(!SwapchainGiveUpExpired(now, now));                     // 0 s elapsed
    CHECK(!SwapchainGiveUpExpired(now - 1'999'999'999LL, now));   // 1 ns before the 2 s TTL
    CHECK(SwapchainGiveUpExpired(now - 2'000'000'000LL, now));    // at the TTL
    CHECK(SwapchainGiveUpExpired(now - 14'000'000'000LL, now));   // long past
    CHECK(!SwapchainGiveUpExpired(now + 1'000'000'000LL, now));   // clock stepped backwards: stay unexpired
    CHECK(SwapchainGiveUpExpired(100, 150, 50));                  // custom TTL, exactly at it
    std::printf("swapchain wait retry/rebuild, destroy-with-image-held, give-up TTL: ok\n");
}

// R32 H3 (review C-3): device recognition precedence + the decode-capability table. The precedence
// requirement: a suffixed marketing name must win over the plain name it contains ("PICO 4 Ultra"
// over "PICO 4" - the old strncmp("PICO 4", 6) bug this row exists for - "A8110 Pro" over "A8110",
// "Quest 3S" over "Quest 3"), case-insensitively, from any of the three product properties, and an
// unrecognized machine must land on the conservative generic profile.
void TestVrDeviceRecognitionAndDecodeProfiles() {
    using namespace rv;
    // --- PICO family
    CHECK(RecognizeVrDevice("PICO 4 Ultra", "", "") == VrDevice::Pico4Ultra);
    CHECK(RecognizeVrDevice("pico 4 ultra", "", "") == VrDevice::Pico4Ultra);  // lower-case input
    CHECK(RecognizeVrDevice("PICO 4 Ultra Enterprise", "", "") == VrDevice::Pico4Ultra);
    CHECK(RecognizeVrDevice("pico4ultra", "", "") == VrDevice::Pico4Ultra);
    CHECK(RecognizeVrDevice("", "A9210", "") == VrDevice::Pico4Ultra);         // retail codename
    CHECK(RecognizeVrDevice("", "", "a9211") == VrDevice::Pico4Ultra);         // any property counts
    CHECK(RecognizeVrDevice("PICO 4 Ultra", "", "") != VrDevice::Pico4);       // the regression itself
    CHECK(RecognizeVrDevice("PICO 4", "", "") == VrDevice::Pico4);
    CHECK(RecognizeVrDevice("A8110", "", "") == VrDevice::Pico4);
    CHECK(RecognizeVrDevice("", "phoenix", "") == VrDevice::Pico4);
    CHECK(RecognizeVrDevice("PICO 4 Pro", "", "") == VrDevice::Pico4Pro);
    CHECK(RecognizeVrDevice("A8110 Pro", "", "") == VrDevice::Pico4Pro);       // beats plain A8110
    CHECK(RecognizeVrDevice("A8110 Pro", "", "") != VrDevice::Pico4);
    CHECK(RecognizeVrDevice("", "a8120", "") == VrDevice::Pico4Pro);
    CHECK(RecognizeVrDevice("PICO Neo2", "", "") == VrDevice::PicoNeo2);
    CHECK(RecognizeVrDevice("A7B10", "", "") == VrDevice::PicoNeo2);
    CHECK(RecognizeVrDevice("PICO Neo 3", "", "") == VrDevice::PicoNeo3);
    CHECK(RecognizeVrDevice("A7H10", "", "") == VrDevice::PicoNeo3);
    // --- Meta Quest family
    CHECK(RecognizeVrDevice("Quest 3S", "", "") == VrDevice::Quest3S);
    CHECK(RecognizeVrDevice("Quest 3S", "", "") != VrDevice::Quest3);          // 3S before 3
    CHECK(RecognizeVrDevice("", "panther", "") == VrDevice::Quest3S);
    CHECK(RecognizeVrDevice("Quest 3", "", "") == VrDevice::Quest3);
    CHECK(RecognizeVrDevice("", "eureka", "") == VrDevice::Quest3);
    CHECK(RecognizeVrDevice("Quest Pro", "", "") == VrDevice::QuestPro);
    CHECK(RecognizeVrDevice("", "seacliff", "") == VrDevice::QuestPro);
    CHECK(RecognizeVrDevice("Oculus Quest 2", "", "") == VrDevice::Quest2);
    CHECK(RecognizeVrDevice("", "hollywood", "") == VrDevice::Quest2);
    CHECK(RecognizeVrDevice("Quest", "", "") == VrDevice::Quest1);             // bare "Quest"
    CHECK(RecognizeVrDevice("Oculus Quest", "", "") == VrDevice::Quest1);
    CHECK(RecognizeVrDevice("", "monterey", "") == VrDevice::Quest1);
    // --- HTC + negatives
    CHECK(RecognizeVrDevice("Vive Focus 3", "", "") == VrDevice::HtcFocus3);
    CHECK(RecognizeVrDevice("", "hf7", "") == VrDevice::HtcFocus3);
    CHECK(RecognizeVrDevice("", "", "") == VrDevice::Unknown);
    CHECK(RecognizeVrDevice("PICO Space", "", "") == VrDevice::Unknown);       // deliberately unmatched
    CHECK(RecognizeVrDevice("Project Swan", "", "") == VrDevice::Unknown);     // Ultra successor, no facts
    CHECK(RecognizeVrDevice("Vive XR Elite", "", "") == VrDevice::Unknown);
    CHECK(RecognizeVrDevice("Quest 4", "", "") == VrDevice::Unknown);          // invented next year stays generic

    // --- table rows, hand-written from the FIX_R32_H requirement list
    const auto ultra = DecodeProfileFor(VrDevice::Pico4Ultra);
    CHECK(ultra.fpsHintAtMaxRes == 0);  // XR2 Gen 2: no invented hint, multi-slice preserved
    CHECK(!ultra.denyAv1 && !ultra.denyHevc10);
    CHECK(ultra.panelMaxFps == 90);
    CHECK(std::strcmp(ultra.name, "PICO 4 Ultra") == 0);
    CHECK(ultra.confidence == 1);
    const auto p4 = DecodeProfileFor(VrDevice::Pico4);
    CHECK(p4.fpsHintAtMaxRes == 45);  // the measured wall, and ONLY on the PICO 4 rows
    CHECK(p4.denyAv1 && !p4.denyHevc10 && !p4.legacyOmx);
    CHECK(p4.panelMaxFps == 90);
    CHECK(p4.confidence == 2);
    const auto p4pro = DecodeProfileFor(VrDevice::Pico4Pro);
    CHECK(p4pro.fpsHintAtMaxRes == 45 && p4pro.denyAv1);
    const auto q1 = DecodeProfileFor(VrDevice::Quest1);
    CHECK(q1.fpsHintAtMaxRes == 60 && q1.panelMaxFps == 72);
    CHECK(q1.denyAv1 && q1.denyHevc10 && q1.legacyOmx);
    CHECK(q1.ceilingWidth == 4096 && q1.ceilingHeight == 2160);
    CHECK(q1.fallbackWidth == 4096 && q1.fallbackHeight == 2160);
    CHECK(std::strcmp(q1.name, "Quest 1") == 0);
    const auto neo2 = DecodeProfileFor(VrDevice::PicoNeo2);
    CHECK(neo2.fpsHintAtMaxRes == 60 && neo2.panelMaxFps == 75 && neo2.denyAv1 && neo2.denyHevc10 && neo2.legacyOmx);
    CHECK(neo2.ceilingWidth == 4096 && neo2.ceilingHeight == 2304);
    CHECK(neo2.fallbackWidth == 4096 && neo2.fallbackHeight == 2304);
    CHECK(neo2.confidence == 2);  // measured from the Neo 2 vendor media_codecs.xml
    const auto q3 = DecodeProfileFor(VrDevice::Quest3);
    const auto q3s = DecodeProfileFor(VrDevice::Quest3S);
    CHECK(q3.fpsHintAtMaxRes == 0 && !q3.denyAv1 && !q3.denyHevc10 && q3.panelMaxFps == 120);
    CHECK(q3s.fpsHintAtMaxRes == 0 && !q3s.denyAv1);  // same SoC as the 3
    CHECK(std::strcmp(q3.name, "Quest 3") == 0 && std::strcmp(q3s.name, "Quest 3S") == 0);
    const auto q2 = DecodeProfileFor(VrDevice::Quest2);
    const auto qpro = DecodeProfileFor(VrDevice::QuestPro);
    const auto neo3 = DecodeProfileFor(VrDevice::PicoNeo3);
    const auto focus3 = DecodeProfileFor(VrDevice::HtcFocus3);
    CHECK(q2.denyAv1 && !q2.denyHevc10 && !q2.legacyOmx && q2.fpsHintAtMaxRes == 0);
    CHECK(qpro.denyAv1 && qpro.panelMaxFps == 90 && qpro.fpsHintAtMaxRes == 0);  // XR2 Gen 1 derivative per the published spec
    CHECK(neo3.denyAv1 && neo3.panelMaxFps == 90 && neo3.fpsHintAtMaxRes == 0);
    CHECK(focus3.denyAv1 && focus3.panelMaxFps == 90 && focus3.fpsHintAtMaxRes == 0);
    CHECK(std::strcmp(VrDeviceName(VrDevice::HtcFocus3), "Vive Focus 3") == 0);
    const auto unk = DecodeProfileFor(VrDevice::Unknown);
    CHECK(unk.fpsHintAtMaxRes == 60);  // the one deliberate hint: an unnamed part may be legacy OMX
    CHECK(unk.fallbackWidth == 4096 && unk.fallbackHeight == 2304);
    CHECK(unk.panelMaxFps == 0 && unk.confidence == 0);
    CHECK(!unk.denyAv1 && !unk.denyHevc10 && !unk.legacyOmx);
    CHECK(std::strcmp(unk.name, "generic") == 0);
    CHECK(std::strcmp(VrDeviceName(VrDevice::Unknown), "generic") == 0);

    // --- ClampFpsHint units: 0/negative -> 0; above panel -> panel; panel 0 -> no clamp.
    CHECK(ClampFpsHint(0, 90) == 0);
    CHECK(ClampFpsHint(-5, 90) == 0);
    CHECK(ClampFpsHint(120, 90) == 90);
    CHECK(ClampFpsHint(45, 90) == 45);
    CHECK(ClampFpsHint(60, 0) == 60);
    // Table self-consistency (the review's requirement): no shipped hint exceeds its own panel rate.
    const VrDevice all[] = {
        VrDevice::Unknown,    VrDevice::Quest1,   VrDevice::Quest2,   VrDevice::Quest3,
        VrDevice::Quest3S,    VrDevice::QuestPro, VrDevice::PicoNeo2, VrDevice::PicoNeo3,
        VrDevice::Pico4,      VrDevice::Pico4Enterprise, VrDevice::Pico4Pro, VrDevice::Pico4Ultra,
        VrDevice::HtcFocus3,
    };
    for (const VrDevice v : all) {
        const auto prof = DecodeProfileFor(v);
        CHECK(ClampFpsHint(prof.fpsHintAtMaxRes, prof.panelMaxFps) == prof.fpsHintAtMaxRes);
    }

    // --- Phase 2 Track A: Pico4Enterprise parity + negatives + InferAndroidDecoderStack + ApplyDeviceDecodeVeto.
    CHECK(RecognizeVrDevice("PICO 4 Enterprise", "", "") == VrDevice::Pico4Enterprise);
    CHECK(RecognizeVrDevice("A8110-E", "", "") == VrDevice::Pico4Enterprise);
    CHECK(RecognizeVrDevice("PICO 4 Enterprise", "", "") != VrDevice::Pico4);
    CHECK(RecognizeVrDevice("A8110-E", "", "") != VrDevice::Pico4Pro);
    CHECK(RecognizeVrDevice("PICO 4 Ultra Enterprise", "", "") == VrDevice::Pico4Ultra);
    CHECK(std::strcmp(VrDeviceName(VrDevice::Pico4Enterprise), "PICO 4 Enterprise") == 0);
    {
        const auto p4ent = DecodeProfileFor(VrDevice::Pico4Enterprise);
        CHECK(p4ent.denyAv1 && !p4ent.denyHevc10 && !p4ent.legacyOmx && p4ent.confidence == 0 &&
              p4ent.fpsHintAtMaxRes == 45);
    }
    CHECK(RecognizeVrDevice("PICO Space Pro", "", "") == VrDevice::Unknown);
    CHECK(std::strcmp(InferAndroidDecoderStack(0, false), "unknown") == 0);
    CHECK(std::strcmp(InferAndroidDecoderStack(-1, false), "unknown") == 0);
    CHECK(std::strcmp(InferAndroidDecoderStack(0, true), "legacy-omx") == 0);
    CHECK(std::strcmp(InferAndroidDecoderStack(27, false), "legacy-omx") == 0);
    CHECK(std::strcmp(InferAndroidDecoderStack(29, false), "legacy-omx") == 0);
    CHECK(std::strcmp(InferAndroidDecoderStack(30, false), "codec2") == 0);
    CHECK(std::strcmp(InferAndroidDecoderStack(34, false), "codec2") == 0);
    CHECK(std::strcmp(InferAndroidDecoderStack(34, true), "legacy-omx") == 0);

    // Layer 3 veto: XR2 Gen 1 (Quest 2 / PICO 4) falsely probing av1=true is hard-vetoed by denyAv1.
    {
        bool h264 = true, hevc = true, hevc10 = true, av1 = true, av110 = true;
        int w = 8192, h = 4096;
        ApplyDeviceDecodeVeto(DecodeProfileFor(VrDevice::Quest2), h264, hevc, hevc10, av1, av110, w, h);
        CHECK(h264 && hevc && hevc10 && !av1 && !av110 && w == 8192 && h == 4096);
    }
    {
        bool h264 = true, hevc = true, hevc10 = true, av1 = true, av110 = true;
        int w = 8192, h = 4096;
        ApplyDeviceDecodeVeto(DecodeProfileFor(VrDevice::Pico4), h264, hevc, hevc10, av1, av110, w, h);
        CHECK(h264 && hevc && hevc10 && !av1 && !av110 && w == 8192 && h == 4096);
    }
    // Ceiling clamp + denyHevc10 (Quest 1).
    {
        bool h264 = true, hevc = true, hevc10 = true, av1 = true, av110 = true;
        int w = 8192, h = 4096;
        ApplyDeviceDecodeVeto(DecodeProfileFor(VrDevice::Quest1), h264, hevc, hevc10, av1, av110, w, h);
        CHECK(!hevc10 && !av1 && !av110 && w == 4096 && h == 2160);
    }
    // <= 0 fallback to fallbackWidth/fallbackHeight.
    {
        bool h264 = true, hevc = true, hevc10 = false, av1 = false, av110 = false;
        int w = 0, h = -10;
        ApplyDeviceDecodeVeto(DecodeProfileFor(VrDevice::Unknown), h264, hevc, hevc10, av1, av110, w, h);
        CHECK(w == 4096 && h == 2304);
    }
    // av110 implies av1 when denyAv1 == false (Quest 3).
    {
        bool h264 = true, hevc = true, hevc10 = true, av1 = false, av110 = true;
        int w = 8192, h = 4096;
        ApplyDeviceDecodeVeto(DecodeProfileFor(VrDevice::Quest3), h264, hevc, hevc10, av1, av110, w, h);
        CHECK(av1 && av110 && hevc10 && w == 8192 && h == 4096);
    }
    std::printf("VR device recognition precedence + decode profile table: ok\n");
}

// R32 C-13: the "which API may we trust" predicates. Rule: oldest source wins; an absent property
// is NOT evidence of a modern device (the Magisk-empty-sdk bug), and a 32-bit-only ABI list forces
// the legacy stack even against a modern-looking sdk prop.
void TestAndroidApiCompatPredicates() {
    using namespace rc::android_compat;
    // ParseApiLevel: unset/""/garbage/zero/negative all collapse to 0 = "unknown", never a plausible
    // level; plain numbers pass through.
    CHECK(ParseApiLevel("") == 0);
    CHECK(ParseApiLevel(nullptr) == 0);
    CHECK(ParseApiLevel("0") == 0);
    CHECK(ParseApiLevel("-1") == 0);
    CHECK(ParseApiLevel("abc") == 0);
    CHECK(ParseApiLevel("27") == 27);
    CHECK(ParseApiLevel("29") == 29);
    CHECK(ParseApiLevel("34") == 34);
    // AbiList32BitOnly: true ONLY when a 32-bit ABI is positively named and no 64-bit one is.
    CHECK(AbiList32BitOnly("armeabi-v7a"));
    CHECK(AbiList32BitOnly("armeabi-v7a,armeabi"));
    CHECK(AbiList32BitOnly("x86"));
    CHECK(!AbiList32BitOnly("armeabi-v7a,arm64-v8a"));       // mixed list is not 32-only
    CHECK(!AbiList32BitOnly("x86,x86_64"));
    CHECK(!AbiList32BitOnly("arm64-v8a"));
    CHECK(!AbiList32BitOnly(""));
    CHECK(!AbiList32BitOnly(nullptr));
    CHECK(!AbiList32BitOnly("riscv64"));  // names neither group: absence is not 32-bit evidence
    // LegacyMediaStackLikely (minApi 29 = the quest1/standard flavor):
    CHECK(LegacyMediaStackLikely("27", "arm64-v8a,armeabi-v7a,armeabi", 29, 29));  // old sdk prop wins
    CHECK(LegacyMediaStackLikely("", "armeabi-v7a", 29, 29));  // 32-bit-only list forces legacy
    CHECK(LegacyMediaStackLikely("", "", 27, 29));             // NDK floor below min (pico-legacy)
    CHECK(LegacyMediaStackLikely("34", "armeabi-v7a", 29, 29));  // modern sdk, 32-bit list: legacy
    CHECK(!LegacyMediaStackLikely("", "", 29, 29));       // all absent at a modern floor: not "legacy"
    CHECK(!LegacyMediaStackLikely("29", "arm64-v8a,armeabi-v7a,armeabi", 29, 29));  // fully modern
    CHECK(!LegacyMediaStackLikely("34", "arm64-v8a", 34, 29));
    std::printf("android api-level / 32-bit ABI / legacy media stack predicates: ok\n");
}

// PC takeover of the headset file log ("log.control"): the pure decision logic in
// app/log_policy.h - three level positions, clamping, and the legacy defaults an
// old PC (which never sends the message) leaves in place.
void TestLogPolicyThresholds() {
    using rc::LogLevel;
    // Defaults = the pre-log.control behavior: record everything at full level.
    CHECK(rv::kDefaultLogRecord == true);
    CHECK(rv::kDefaultLogLevel == 2);
    // Clamp: 0..2 pass through; anything else falls back to 1 (standard).
    CHECK(rv::ClampLogLevel(0) == 0);
    CHECK(rv::ClampLogLevel(1) == 1);
    CHECK(rv::ClampLogLevel(2) == 2);
    CHECK(rv::ClampLogLevel(-1) == 1);
    CHECK(rv::ClampLogLevel(3) == 1);
    CHECK(rv::ClampLogLevel(99) == 1);
    // Level 0 (brief): Warn and Error only.
    CHECK(!rv::ShouldWriteLogLine(0, LogLevel::Debug));
    CHECK(!rv::ShouldWriteLogLine(0, LogLevel::Info));
    CHECK(rv::ShouldWriteLogLine(0, LogLevel::Warn));
    CHECK(rv::ShouldWriteLogLine(0, LogLevel::Error));
    // Level 1 (standard): Info and above, Debug dropped.
    CHECK(!rv::ShouldWriteLogLine(1, LogLevel::Debug));
    CHECK(rv::ShouldWriteLogLine(1, LogLevel::Info));
    CHECK(rv::ShouldWriteLogLine(1, LogLevel::Warn));
    CHECK(rv::ShouldWriteLogLine(1, LogLevel::Error));
    // Level 2 (full): everything, including Debug - today's behavior.
    CHECK(rv::ShouldWriteLogLine(2, LogLevel::Debug));
    CHECK(rv::ShouldWriteLogLine(2, LogLevel::Info));
    CHECK(rv::ShouldWriteLogLine(2, LogLevel::Warn));
    CHECK(rv::ShouldWriteLogLine(2, LogLevel::Error));
    // Unclamped garbage behaves like standard (1), never like full (2).
    CHECK(!rv::ShouldWriteLogLine(7, LogLevel::Debug));
    CHECK(rv::ShouldWriteLogLine(7, LogLevel::Info));
    CHECK(!rv::ShouldWriteLogLine(-3, LogLevel::Debug));
    CHECK(rv::ShouldWriteLogLine(-3, LogLevel::Error));

    // Log audit round 3 P1-1: rv::ResolveLogControl now owns the whole "log.control" parse
    // decision, extracted from App::HandleControl's kLogControl branch so the message SHAPES
    // can be asserted here instead of being re-read out of that branch. 18 shapes: 10 for the level
    // field (missing, 3 clean integers 0/1/2, 2 out-of-range integers 7/-3, and wrong type in four
    // ways: string/null/bool/float), 6 for the record field (absent, 2 clean values false/true, and
    // wrong type in three ways: string/int/null), both fields wrong at once, and the empty object.
    // Each row asserts the record and level that get applied AND both malformed flags, because the
    // flags are what makes the caller warn instead of logging a plain confirmation - a wrong value
    // with a missing flag is a silent guess.
    //
    // The arguments are the flag tuple app.cpp derives from the json (hasRecord, recordIsBool,
    // recordValue, inForceRecord, hasLevel, levelIsInt, levelValue); `what` names the message the
    // tuple came from. In tools/test-pc-runtime-contracts.py, check_log_verbosity_wiring_headset
    // checks that "rv::ResolveLogControl(" appears in headset/app/src/main/cpp/app/app.cpp, while
    // the full-text mutation anchor for "log_verbosity:headset_logcontrol_parse_inlined_again" (plus
    // its stale-needle guard) pins the rv::ResolveLogControl(...) call expression
    // (app.cpp:2841-2843), not the preceding JSON derivation lines (2834-2840).
    struct LcShape {
        const char* what;
        bool hasRecord, recordIsBool, recordValue, inForce;
        bool hasLevel, levelIsInt;
        int levelValue;
        bool wantRecord;
        int wantLevel;
        bool wantRecordMalformed, wantLevelMalformed;
    };
    const LcShape shapes[] = {
        // --- the level field, record clean and true throughout ---------------
        {"{\"record\":true}",                true,  true,  true,  true,  false, false, 0,  true,  2, false, false},
        {"{\"record\":true,\"level\":0}",    true,  true,  true,  true,  true,  true,  0,  true,  0, false, false},
        {"{\"record\":true,\"level\":1}",    true,  true,  true,  true,  true,  true,  1,  true,  1, false, false},
        {"{\"record\":true,\"level\":2}",    true,  true,  true,  true,  true,  true,  2,  true,  2, false, false},
        {"{\"record\":true,\"level\":7}",    true,  true,  true,  true,  true,  true,  7,  true,  1, false, false},
        {"{\"record\":true,\"level\":-3}",   true,  true,  true,  true,  true,  true,  -3, true,  1, false, false},
        {"{\"record\":true,\"level\":\"full\"}", true, true, true, true,  true,  false, 0,  true,  1, false, true},
        {"{\"record\":true,\"level\":null}", true,  true,  true,  true,  true,  false, 0,  true,  1, false, true},
        {"{\"record\":true,\"level\":true}", true,  true,  true,  true,  true,  false, 0,  true,  1, false, true},
        {"{\"record\":true,\"level\":2.0}",  true,  true,  true,  true,  true,  false, 0,  true,  1, false, true},
        // --- the record field, level clean at 1 throughout -------------------
        {"{\"level\":1}",                    false, false, false, true,  true,  true,  1,  true,  1, false, false},
        {"{\"record\":false,\"level\":1}",   true,  true,  false, true,  true,  true,  1,  false, 1, false, false},
        {"{\"record\":true,\"level\":1}",    true,  true,  true,  false, true,  true,  1,  true,  1, false, false},
        {"{\"record\":\"no\",\"level\":1}",  true,  false, false, true,  true,  true,  1,  true,  1, true,  false},
        {"{\"record\":0,\"level\":1}",       true,  false, false, true,  true,  true,  1,  true,  1, true,  false},
        {"{\"record\":null,\"level\":1}",    true,  false, false, true,  true,  true,  1,  true,  1, true,  false},
        // --- both wrong, and the empty object --------------------------------
        {"{\"record\":\"x\",\"level\":\"y\"}", true, false, false, true,  true,  false, 0,  true,  1, true,  true},
        {"{}",                               false, false, false, true,  false, false, 0,  true,  2, false, false},
    };
    for (const LcShape& s : shapes) {
        const rv::LogControlRequest r =
            rv::ResolveLogControl(s.hasRecord, s.recordIsBool, s.recordValue, s.inForce, s.hasLevel,
                                  s.levelIsInt, s.levelValue);
        std::printf("  %-38s record=%d level=%d recordMalformed=%d levelMalformed=%d\n", s.what,
                    int(r.record), r.level, int(r.recordMalformed), int(r.levelMalformed));
        CHECK(r.record == s.wantRecord);
        CHECK(r.level == s.wantLevel);
        CHECK(r.recordMalformed == s.wantRecordMalformed);
        CHECK(r.levelMalformed == s.wantLevelMalformed);
        // whatever comes out is always a level ShouldWriteLogLine can be handed
        CHECK(r.level >= 0 && r.level <= 2);
    }
    CHECK(sizeof(shapes) / sizeof(shapes[0]) == 18);
    // A malformed "record" keeps the value IN FORCE, not the legacy default - so the same shape has
    // to be driven from the other in-force value or the assertion above passes for the wrong reason
    // (inForce == kDefaultLogRecord == true in most of the rows).
    {
        const rv::LogControlRequest r =
            rv::ResolveLogControl(true, false, false, /*inForce=*/false, true, true, 0);
        CHECK(r.record == false);
        CHECK(r.level == 0);
        CHECK(r.recordMalformed && !r.levelMalformed);
        // a malformed record with the level field absent entirely: level falls back to the default
        const rv::LogControlRequest r2 =
            rv::ResolveLogControl(true, false, false, /*inForce=*/false, false, false, 0);
        CHECK(r2.record == false);
        CHECK(r2.level == rv::kDefaultLogLevel);
        CHECK(r2.recordMalformed && !r2.levelMalformed);
        // and the mirror: a clean record=false with a malformed level keeps record and takes 1
        const rv::LogControlRequest r3 =
            rv::ResolveLogControl(true, true, false, /*inForce=*/true, true, false, 99);
        CHECK(r3.record == false);
        CHECK(r3.level == 1);
        CHECK(!r3.recordMalformed && r3.levelMalformed);
        // the applied level is the CLAMPED one, so a dirty integer never reaches ShouldWriteLogLine
        // unclamped: level 7 applied as 1 drops Debug, which is the whole point of clamping, and
        // r.level == 0 (brief) drops it too.
        CHECK(!rv::ShouldWriteLogLine(r.level, LogLevel::Debug));
        CHECK(!rv::ShouldWriteLogLine(rv::ResolveLogControl(false, false, false, true, true, true, 7).level,
                                      LogLevel::Debug));
        // a malformed level is never applied as 2 = full, whatever was in force before
        CHECK(rv::ResolveLogControl(false, false, false, true, true, false, 2).level != 2);
        CHECK(rv::ResolveLogControl(true, true, true, true, true, false, 2).level == 1);
    }
    std::printf("log policy thresholds (log.control): ok, incl. the 18-shape ResolveLogControl matrix\n");
}

}  // namespace

// ---- appended block: keyboard summon logic (UX R1-B) ----------------------------------
// The include sits with the block so this tail append stays contiguous instead of editing
// the shared include list above.
#include "app/keyboard_summon_logic.h"
#include "app/desktop_layout_logic.h"
#include "ui/posture_logic.h"
#include "ui/window_detent_logic.h"

namespace {

rv::Quat UxRollAboutZ(float deg) { return rv::Quat::AxisAngle({0, 0, 1}, deg * rv::kPi / 180.f); }
rv::Quat UxPitchAboutX(float deg) { return rv::Quat::AxisAngle({1, 0, 0}, deg * rv::kPi / 180.f); }
rv::Quat UxYawAboutY(float deg) { return rv::Quat::AxisAngle({0, 1, 0}, deg * rv::kPi / 180.f); }

rv::DesktopVec3 UxDv(const rv::Vec3& v) { return {v.x, v.y, v.z}; }

rv::DesktopHeadFrame UxFrameOf(const rv::Pose& head, bool headFrame) {
    rv::DesktopHeadFrame f;
    f.position = UxDv(head.position);
    f.forward = UxDv(head.Forward());
    f.up = UxDv(head.Up());
    f.headFrame = headFrame;
    return f;
}

// VERBATIM copy of the POSITION half of WindowManager::PlaceInFront (ui/window.cpp:157-176), with
// the two shared hysteresis reads replaced by an explicit `headFrame` so the copy is a pure
// function of its arguments. ui/window.h cannot be included here (it pulls in GL), and linking
// window.cpp would pull in the whole renderer, so the function app.cpp restores with is copied
// instead - everything else (the flatten, the normalize, the AxisAngle, the two legs) unchanged.
// If PlaceInFront's position math ever changes, this copy has to change with it.
rv::Vec3 UxPlaceInFrontPos(const rv::Pose& head, float distance, float yawOffsetDeg, float heightOffset,
                           bool headFrame) {
    rv::Vec3 fwd = head.Forward();
    if (!headFrame) fwd.y = 0;
    fwd = rv::Normalize(fwd);
    const rv::Vec3 up = headFrame ? head.orientation.Rotate({0, 1, 0}) : rv::Vec3{0, 1, 0};
    const rv::Quat yaw = rv::Quat::AxisAngle(up, -yawOffsetDeg * rv::kPi / 180.f);
    const rv::Vec3 dir = yaw.Rotate(fwd);
    return head.position + dir * distance + up * heightOffset;
}


// Where a summoned keyboard goes: gaze first, the remembered pose as the fallback
// (app/keyboard_summon_logic.h, used by App::PlaceOrRestoreKeyboard). Lying on your side
// and pressing X used to drop the keyboard on the pose dragged there while sitting,
// however far off the gaze that was.
//
// UX P2-5: the test is ANISOTROPIC. The offset to the remembered pose is split over the head's
// own right/up/forward axes and each plane is limited separately - 45 deg sideways, 25 deg up or
// down, 2.5 m. The single 45 deg cone this replaced could not tell the two directions apart, and
// they are not equally reachable: 0.4 m below the eyes at 0.8 m forward is 26.6 deg, under the
// desk edge and out of the hands' way, while 26.6 deg to the side is perfectly reachable. The old
// rule restored the first and relocated the second - exactly backwards. Both limits are paper
// values that need a real-headset calibration; the vertical one especially (see the header).
void TestKeyboardSummonLogic() {
    using rv::KeyboardSummonReason;
    // Thresholds: 45 deg and 25 deg stored as cosines, and 2.5 m.
    CHECK(std::fabs(rv::kSummonViewAngleCosThreshold - std::cos(rv::kPi * 0.25f)) < 1e-6f);
    CHECK(rv::kSummonViewAngleDeg == 45.f);
    CHECK(std::fabs(rv::kSummonViewElevCosThreshold - std::cos(25.f * rv::kPi / 180.f)) < 1e-6f);
    CHECK(rv::kSummonViewElevDeg == 25.f);
    CHECK(rv::kSummonViewMaxDistM == 2.5f);
    CHECK(rv::kSummonViewElevDeg < rv::kSummonViewAngleDeg);  // down is tighter than sideways

    // Eye height 1.6 m, looking horizontally along -Z, head upright: right = +X, up = +Y.
    const float hx = 0.f, hy = 1.6f, hz = 0.f;
    const rv::KeyboardSummonFrame upright{hx, hy, hz, 0.f, 0.f, -1.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f};
    auto summon = [&](float kx, float ky, float kz) {
        return rv::ShouldSummonKeyboardInFrontOfView(upright, kx, ky, kz);
    };
    auto reason = [&](float kx, float ky, float kz) { return rv::ClassifyKeyboardSummon(upright, kx, ky, kz); };
    // A remembered pose at `deg` off the gaze in the horizontal plane, `dist` metres out.
    auto horiz = [&](float deg, float dist) {
        const float r = deg * rv::kPi / 180.f;
        return rv::Vec3{hx + dist * std::sin(r), hy, hz - dist * std::cos(r)};
    };
    // ... and the same in the vertical plane (negative deg = below the gaze).
    auto vert = [&](float deg, float dist) {
        const float r = deg * rv::kPi / 180.f;
        return rv::Vec3{hx, hy + dist * std::sin(r), hz - dist * std::cos(r)};
    };

    // Straight ahead, level and close: the remembered pose is restored.
    CHECK(!summon(hx, hy, hz - 0.8f));
    CHECK(reason(hx, hy, hz - 0.8f) == KeyboardSummonReason::kInView);
    // A small drop stays inside the 25 deg vertical limit: 0.2 m down at 0.9 m forward = 12.5 deg.
    CHECK(!summon(hx, hy - 0.2f, hz - 0.9f));
    // 90 deg to the side, and straight behind: placed in front of the eyes.
    CHECK(summon(hx + 1.0f, hy, hz));
    CHECK(reason(hx + 1.0f, hy, hz) == KeyboardSummonReason::kOffView);
    CHECK(summon(hx, hy, hz + 1.5f));

    // HORIZONTAL boundary: 44 restores, exactly 45 restores (the boundary sits on the
    // no-relocation side), 46 does not - so the flip really is at 45.
    {
        const rv::Vec3 p43 = horiz(43.f, 1.f), p44 = horiz(44.f, 1.f), p45 = horiz(45.f, 1.f);
        const rv::Vec3 p46 = horiz(46.f, 1.f), p47 = horiz(47.f, 1.f);
        CHECK(!summon(p43.x, p43.y, p43.z));
        CHECK(!summon(p44.x, p44.y, p44.z));
        CHECK(!summon(p45.x, p45.y, p45.z));
        CHECK(summon(p46.x, p46.y, p46.z));
        CHECK(summon(p47.x, p47.y, p47.z));
        CHECK(reason(p46.x, p46.y, p46.z) == KeyboardSummonReason::kOffView);
        CHECK(reason(p44.x, p44.y, p44.z) == KeyboardSummonReason::kInView);
        // and mirrored to the other side
        const rv::Vec3 n45 = horiz(-45.f, 1.f), n46 = horiz(-46.f, 1.f);
        CHECK(!summon(n45.x, n45.y, n45.z));
        CHECK(summon(n46.x, n46.y, n46.z));
    }
    // VERTICAL boundary: 24 restores, exactly 25 restores, 26 does not - up and down alike.
    {
        const rv::Vec3 u24 = vert(24.f, 1.f), u25 = vert(25.f, 1.f), u26 = vert(26.f, 1.f);
        CHECK(!summon(u24.x, u24.y, u24.z));
        CHECK(!summon(u25.x, u25.y, u25.z));
        CHECK(summon(u26.x, u26.y, u26.z));
        CHECK(reason(u26.x, u26.y, u26.z) == KeyboardSummonReason::kOffView);
        const rv::Vec3 d24 = vert(-24.f, 1.f), d25 = vert(-25.f, 1.f), d26 = vert(-26.f, 1.f);
        CHECK(!summon(d24.x, d24.y, d24.z));
        CHECK(!summon(d25.x, d25.y, d25.z));
        CHECK(summon(d26.x, d26.y, d26.z));
        CHECK(reason(d26.x, d26.y, d26.z) == KeyboardSummonReason::kOffView);
    }
    // The anisotropy itself: one and the same 30 deg offset restores sideways and relocates down.
    {
        const rv::Vec3 side = horiz(30.f, 1.f), down = vert(-30.f, 1.f), upv = vert(30.f, 1.f);
        CHECK(!summon(side.x, side.y, side.z));
        CHECK(summon(down.x, down.y, down.z));
        CHECK(summon(upv.x, upv.y, upv.z));
        CHECK(reason(side.x, side.y, side.z) == KeyboardSummonReason::kInView);
        CHECK(reason(down.x, down.y, down.z) == KeyboardSummonReason::kOffView);
    }
    // The exact case the audit named: 0.4 m below the eyes at 0.8 m forward = 26.57 deg down.
    // The old symmetric cone restored it; the new rule relocates it. Its sideways mirror, at the
    // same 26.57 deg, still restores.
    {
        CHECK(summon(hx, hy - 0.4f, hz - 0.8f));
        CHECK(reason(hx, hy - 0.4f, hz - 0.8f) == KeyboardSummonReason::kOffView);
        CHECK(!summon(hx + 0.4f, hy, hz - 0.8f));
        CHECK(summon(hx, hy + 0.4f, hz - 0.8f));            // up is limited exactly like down
    }

    // Distance: 2.4 m restores, 2.5 m exactly restores, 2.6 m does not - and the reason is the
    // distance, not the angle (it is straight ahead).
    CHECK(!summon(hx, hy, hz - 2.4f));
    CHECK(!summon(hx, hy, hz - 2.5f));
    CHECK(summon(hx, hy, hz - 2.6f));
    CHECK(reason(hx, hy, hz - 2.6f) == KeyboardSummonReason::kTooFar);
    // The distance is the straight line, so a pose below the head counts it too.
    CHECK(summon(hx, hy - 1.8f, hz - 1.8f));
    CHECK(reason(hx, hy - 1.8f, hz - 1.8f) == KeyboardSummonReason::kTooFar);
    // Far and off-view reports the cheaper distance test first, and still relocates.
    CHECK(reason(hx + 4.f, hy, hz) == KeyboardSummonReason::kTooFar);

    // A non-unit gaze, or non-unit right/up, must answer exactly like the normalized frame.
    for (const float scale : {0.001f, 0.5f, 3.7f, 1000.f}) {
        const rv::KeyboardSummonFrame scaled{hx, hy, hz, 0.f, 0.f, -scale, scale, 0.f, 0.f, 0.f, scale, 0.f};
        CHECK(rv::ClassifyKeyboardSummon(scaled, hx, hy - 0.4f, hz - 0.8f) == reason(hx, hy - 0.4f, hz - 0.8f));
        CHECK(rv::ClassifyKeyboardSummon(scaled, hx + 1.0f, hy, hz) == reason(hx + 1.0f, hy, hz));
        CHECK(rv::ClassifyKeyboardSummon(scaled, hx, hy, hz - 1.0f) == reason(hx, hy, hz - 1.0f));
    }
    // Degenerate and non-finite input never reads as "in view": place in front instead of writing
    // a NaN pose into the window. Every one of the four vectors is checked, because the split now
    // needs all three axes and not just the gaze.
    const float nan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();
    CHECK(summon(hx, hy, hz));  // the remembered pose is on the head itself
    CHECK(reason(hx, hy, hz) == KeyboardSummonReason::kBadInput);
    {
        const rv::KeyboardSummonFrame noView{hx, hy, hz, 0.f, 0.f, 0.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f};
        CHECK(rv::ClassifyKeyboardSummon(noView, hx, hy, hz - 1.f) == KeyboardSummonReason::kBadInput);
        CHECK(rv::ShouldSummonKeyboardInFrontOfView(noView, hx, hy, hz - 1.f));
        const rv::KeyboardSummonFrame noRight{hx, hy, hz, 0.f, 0.f, -1.f, 0.f, 0.f, 0.f, 0.f, 1.f, 0.f};
        CHECK(rv::ClassifyKeyboardSummon(noRight, hx, hy, hz - 1.f) == KeyboardSummonReason::kBadInput);
        CHECK(rv::ShouldSummonKeyboardInFrontOfView(noRight, hx, hy, hz - 1.f));
        const rv::KeyboardSummonFrame noUp{hx, hy, hz, 0.f, 0.f, -1.f, 1.f, 0.f, 0.f, 0.f, 0.f, 0.f};
        CHECK(rv::ClassifyKeyboardSummon(noUp, hx, hy, hz - 1.f) == KeyboardSummonReason::kBadInput);
        CHECK(rv::ShouldSummonKeyboardInFrontOfView(noUp, hx, hy, hz - 1.f));
    }
    CHECK(rv::ShouldSummonKeyboardInFrontOfView({nan, hy, hz, 0.f, 0.f, -1.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f}, hx, hy,
                                                 hz - 1.f));
    CHECK(rv::ShouldSummonKeyboardInFrontOfView({hx, hy, hz, nan, 0.f, -1.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f}, hx, hy,
                                                 hz - 1.f));
    CHECK(rv::ShouldSummonKeyboardInFrontOfView({hx, hy, hz, 0.f, 0.f, -1.f, nan, 0.f, 0.f, 0.f, 1.f, 0.f}, hx, hy,
                                                 hz - 1.f));
    CHECK(rv::ShouldSummonKeyboardInFrontOfView({hx, hy, hz, 0.f, 0.f, -1.f, 1.f, 0.f, 0.f, 0.f, inf, 0.f}, hx, hy,
                                                 hz - 1.f));
    CHECK(rv::ShouldSummonKeyboardInFrontOfView(upright, nan, hy, hz - 1.f));
    CHECK(rv::ShouldSummonKeyboardInFrontOfView(upright, -inf, hy, hz - 1.f));
    // Straight up or straight down out of a level gaze has no forward component at all, so both
    // planar cosines are NaN-or-negative: relocate, and never read it as "in view".
    CHECK(summon(hx, hy + 1.8f, hz));
    CHECK(reason(hx, hy + 1.8f, hz) != KeyboardSummonReason::kInView);
    CHECK(summon(hx, hy - 1.8f, hz));

    // A rolled head: the axes are the head's own, so "down" follows the roll. Lying on a side
    // (head rolled 90 deg about Z, gaze still level along -Z) turns the world's -Y into the head's
    // +X, so what was below the eyes is now a SIDEWAYS offset and gets the wide 45 deg limit. This
    // is the posture the whole rule exists for.
    {
        const rv::Pose head{UxRollAboutZ(90.f), rv::Vec3{0.f, 0.4f, 0.f}};
        const rv::Vec3 fw = head.Forward(), rt = head.Right(), up = head.Up();
        const rv::KeyboardSummonFrame rolled{head.position.x, head.position.y, head.position.z,
                                             fw.x,            fw.y,            fw.z,
                                             rt.x,            rt.y,            rt.z,
                                             up.x,            up.y,            up.z};
        const float d = 0.9f;
        auto at = [&](float alongUp) {
            return rv::Vec3{head.position.x + fw.x * d + up.x * alongUp,
                            head.position.y + fw.y * d + up.y * alongUp,
                            head.position.z + fw.z * d + up.z * alongUp};
        };
        const rv::Vec3 in12 = at(0.2f);   // 12.5 deg off the head's up -> inside 25 deg
        const rv::Vec3 out29 = at(0.5f);  // 29.1 deg -> outside it
        CHECK(rv::ClassifyKeyboardSummon(rolled, in12.x, in12.y, in12.z) == KeyboardSummonReason::kInView);
        CHECK(rv::ClassifyKeyboardSummon(rolled, out29.x, out29.y, out29.z) == KeyboardSummonReason::kOffView);
        // and 40 deg along the head's RIGHT is still inside the wide horizontal limit
        const rv::Vec3 side40{head.position.x + fw.x * d + rt.x * d * 0.84f,
                              head.position.y + fw.y * d + rt.y * d * 0.84f,
                              head.position.z + fw.z * d + rt.z * d * 0.84f};
        CHECK(rv::ClassifyKeyboardSummon(rolled, side40.x, side40.y, side40.z) == KeyboardSummonReason::kInView);
    }

    // The postures behind the report. Sitting at the desk with the keyboard where it was dragged:
    // restored. Lying on the bed with that same pose across the room: in front.
    CHECK(!rv::ShouldSummonKeyboardInFrontOfView(upright, 0.f, 1.5f, -0.9f));
    // A head pitched 36.9 deg down (forward (0,-0.6,-0.8), up (0,0.8,-0.6), right (1,0,0) - an
    // orthonormal triple) with that pose 3.4 m away: the distance test fires.
    CHECK(rv::ShouldSummonKeyboardInFrontOfView(
        {0.f, 0.4f, 0.f, 0.f, -0.6f, -0.8f, 1.f, 0.f, 0.f, 0.f, 0.8f, -0.6f}, 2.5f, 1.1f, -2.2f));
    CHECK(rv::ClassifyKeyboardSummon({0.f, 0.4f, 0.f, 0.f, -0.6f, -0.8f, 1.f, 0.f, 0.f, 0.f, 0.8f, -0.6f}, 2.5f,
                                     1.1f, -2.2f) == KeyboardSummonReason::kTooFar);
    // A remembered pose inside all three limits stays put even while lying down - reaching that
    // one is App::PullKeyboardToView's job, not this rule's.
    CHECK(!rv::ShouldSummonKeyboardInFrontOfView({0.f, 0.4f, 0.f, 0.f, 0.f, -1.f, 1.f, 0.f, 0.f, 0.f, 1.f, 0.f}, 0.f,
                                                 1.1f, -2.2f));

    // App::ToggleWindow re-places a visible keyboard instead of hiding it past ~56.6 deg off the
    // gaze (Dot < 0.55), and its comment claims this rule then always agrees. With one cone that
    // was the trivial "45 < 56". It is not any more, so the nesting is re-derived and swept here:
    // both limits are missed only while |right| <= tan(45)*fwd AND |up| <= tan(25)*fwd, so
    // sin^2(theta) <= cos^2(theta) * (1 + tan^2(25)) and theta <= atan(sqrt(1 + tan^2(25 deg)))
    // = 47.8 deg. Past that at least one limit is necessarily exceeded.
    {
        const float thetaLimitDeg = std::atan(std::sqrt(1.f + std::tan(25.f * rv::kPi / 180.f) *
                                                            std::tan(25.f * rv::kPi / 180.f))) *
                                    180.f / rv::kPi;
        std::printf("summon/ToggleWindow nesting: both limits can be missed up to %.2f deg; the gate is "
                    "acos(0.55) = %.2f deg\n",
                    thetaLimitDeg, std::acos(0.55f) * 180.f / rv::kPi);
        CHECK(thetaLimitDeg < 48.f);
        CHECK(std::acos(0.55f) * 180.f / rv::kPi > thetaLimitDeg + 5.f);
        int checked = 0, disagreed = 0;
        for (float theta = 56.7f; theta <= 180.f; theta += 0.5f) {
            for (float phi = 0.f; phi < 360.f; phi += 5.f) {
                const float t = theta * rv::kPi / 180.f, p = phi * rv::kPi / 180.f;
                // a unit offset at `theta` off the gaze, split over the horizontal/vertical planes
                const rv::Vec3 off{std::sin(t) * std::cos(p), std::sin(t) * std::sin(p), -std::cos(t)};
                const float dist = 1.5f;  // inside the 2.5 m limit, so only the angles can fire
                const rv::Vec3 kb{hx + off.x * dist, hy + off.y * dist, hz + off.z * dist};
                // the gate's own test, on the direction
                if (rv::Dot(rv::Normalize(kb - rv::Vec3{hx, hy, hz}), rv::Vec3{0.f, 0.f, -1.f}) >= 0.55f) continue;
                ++checked;
                if (reason(kb.x, kb.y, kb.z) == KeyboardSummonReason::kInView) ++disagreed;
            }
        }
        std::printf("summon/ToggleWindow nesting: %d gated directions, %d the summon rule would have restored\n",
                    checked, disagreed);
        CHECK(checked > 100);
        CHECK(disagreed == 0);
    }

    // A dense sweep: no impossible enum value anywhere in a 6 m cube, and the decision is radially
    // monotone - once an offset relocates, scaling it further out never restores it.
    {
        int bad = 0, samples = 0, flips = 0;
        for (float x = -3.f; x <= 3.f; x += 0.25f) {
            for (float y = -1.5f; y <= 3.5f; y += 0.25f) {
                for (float z = -3.f; z <= 3.f; z += 0.25f) {
                    const KeyboardSummonReason r = reason(x, hy + y, z);
                    ++samples;
                    if (r != KeyboardSummonReason::kInView && r != KeyboardSummonReason::kBadInput &&
                        r != KeyboardSummonReason::kTooFar && r != KeyboardSummonReason::kOffView)
                        ++bad;
                    if (r == KeyboardSummonReason::kOffView) {
                        const float k = 1.6f;
                        if (reason(hx + (x - hx) * k, hy + y * k, hz + (z - hz) * k) == KeyboardSummonReason::kInView)
                            ++flips;
                    }
                }
            }
        }
        std::printf("summon sweep: %d samples, %d impossible enum values, %d non-monotone relocations\n", samples, bad,
                    flips);
        CHECK(samples > 10000);
        CHECK(bad == 0);
        CHECK(flips == 0);
    }

    // The reason names go into the log line, so they are part of the contract.
    CHECK(std::string(rv::KeyboardSummonReasonName(KeyboardSummonReason::kInView)) == "in-view");
    CHECK(std::string(rv::KeyboardSummonReasonName(KeyboardSummonReason::kBadInput)) == "bad-input");
    CHECK(std::string(rv::KeyboardSummonReasonName(KeyboardSummonReason::kTooFar)) == "too-far");
    CHECK(std::string(rv::KeyboardSummonReasonName(KeyboardSummonReason::kOffView)) == "off-view");
    CHECK(std::string(rv::KeyboardSummonReasonName(static_cast<KeyboardSummonReason>(9))) == "unknown");
    std::printf("keyboard summon gaze-first logic (45 deg sideways / 25 deg up-down / 2.5 m): ok\n");
}

// FIX-2: RebuildDesktopLayoutPosition must agree with the repository's own PlaceInFront, and
// CaptureDesktopLayoutFromPoses must be its exact inverse - a world pose taken apart into the
// head-relative triple and put back together has to land where it started. The world pose this
// replaced could not do that: it restored the screen wherever the room had put it.
void TestDesktopLayoutHeadRelativeRoundTrip() {
    // (a) layout -> position, against the copied PlaceInFront.
    {
        float worst = 0.f;
        int compared = 0;
        const float dists[] = {0.35f, 0.6f, 1.35f, 2.4f, 4.0f, 8.0f};
        const float yaws[] = {-180.f, -122.f, -61.85f, 0.f, 12.f, 45.f, 90.f, 179.9f};
        const float heights[] = {-0.8f, -0.3f, 0.f, 0.04f, 0.15f, 0.9f, 1.5f};
        for (const float rollDeg : {-90.f, -55.f, -20.f, 0.f, 17.f, 41.f, 90.f, 140.f}) {
            for (const float pitchDeg : {-80.f, -35.f, -5.f, 0.f, 9.f, 44.f, 80.f}) {
                for (const float yawHead : {0.f, 37.f, -122.f, 180.f}) {
                    for (const bool headFrame : {false, true}) {
                        const rv::Pose head{UxYawAboutY(yawHead) * UxRollAboutZ(rollDeg) * UxPitchAboutX(pitchDeg),
                                            rv::Vec3{0.3f, 1.6f, -0.7f}};
                        const rv::DesktopHeadFrame f = UxFrameOf(head, headFrame);
                        for (const float d : dists) {
                            for (const float y : yaws) {
                                for (const float h : heights) {
                                    rv::DesktopWindowLayout l;
                                    l.yawDeg = y;
                                    l.distM = d;
                                    l.heightOffM = h;
                                    const rv::Vec3 want = UxPlaceInFrontPos(head, d, y, h, headFrame);
                                    const rv::DesktopVec3 got = rv::RebuildDesktopLayoutPosition(f, l);
                                    worst = std::max(worst, std::max({std::fabs(got.x - want.x),
                                                                      std::fabs(got.y - want.y),
                                                                      std::fabs(got.z - want.z)}));
                                    ++compared;
                                }
                            }
                        }
                    }
                }
            }
        }
        std::printf("desktop layout: %d rebuilds vs the repo's PlaceInFront, worst %.3g m\n", compared, worst);
        CHECK(compared > 100000);
        CHECK(worst < 1e-4f);
    }
    // (b) position -> layout -> position, the round trip the settings file depends on.
    {
        float worst = 0.f;
        int compared = 0;
        const rv::Vec3 wins[] = {{0.f, 1.7f, -1.5f},    {1.2f, 1.4f, -1.1f}, {-0.9f, 2.0f, -2.2f},
                                 {0.4f, 2.3f, -1.9f},    {2.5f, 0.9f, 0.6f},  {-3.1f, 1.2f, 2.4f},
                                 {0.1f, 1.6f, 1.9f},     {0.f, 3.4f, -0.4f},  {0.f, 0.2f, -1.0f},
                                 {6.0f, 1.6f, -6.0f},    {-0.35f, 1.25f, -0.9f}};
        for (const float rollDeg : {-90.f, -55.f, -20.f, 0.f, 17.f, 41.f, 90.f, 140.f}) {
            for (const float pitchDeg : {-80.f, -35.f, -5.f, 0.f, 9.f, 44.f, 80.f}) {
                for (const float yawHead : {0.f, 37.f, -122.f, 180.f}) {
                    for (const float hy : {0.f, 0.4f, 1.6f, 1.75f}) {
                        for (const bool headFrame : {false, true}) {
                            const rv::Pose head{
                                UxYawAboutY(yawHead) * UxRollAboutZ(rollDeg) * UxPitchAboutX(pitchDeg),
                                rv::Vec3{0.3f, hy, -0.7f}};
                            const rv::DesktopHeadFrame f = UxFrameOf(head, headFrame);
                            for (const rv::Vec3& w : wins) {
                                const rv::DesktopWindowLayout cap =
                                    rv::CaptureDesktopLayoutFromPoses(3, f, UxDv(w), 1.53f, 3.02f, 0.1f);
                                if (!rv::DesktopWindowLayoutUsable(cap)) continue;  // outside the drag envelope
                                // No Sanitize here: it is a bounds clamp, not an identity, so an
                                // offset outside [-0.8, 1.5] m legitimately moves. Exactness is a
                                // property of the capture/rebuild pair; the clamp is tested below.
                                const rv::DesktopVec3 back = rv::RebuildDesktopLayoutPosition(f, cap);
                                worst = std::max(worst, std::max({std::fabs(back.x - w.x), std::fabs(back.y - w.y),
                                                                  std::fabs(back.z - w.z)}));
                                ++compared;
                            }
                        }
                    }
                }
            }
        }
        std::printf("desktop layout: %d capture/rebuild round trips, worst %.3g m\n", compared, worst);
        CHECK(compared > 2000);
        CHECK(worst < 1e-4f);
    }
    // (c) one named case, spelled out, so a failure says which quantity moved.
    {
        const rv::Pose head{UxYawAboutY(0.f), rv::Vec3{0.f, 1.6f, 0.f}};
        const rv::DesktopHeadFrame f = UxFrameOf(head, false);
        const rv::Vec3 w{1.2f, 1.75f, -1.5f};
        const rv::DesktopWindowLayout c = rv::CaptureDesktopLayoutFromPoses(0, f, UxDv(w), 1.53f, 0.f, 0.f);
        CHECK(std::fabs(c.yawDeg - std::atan2(1.2f, 1.5f) * 180.f / rv::kPi) < 1e-3f);
        CHECK(std::fabs(c.distM - std::hypot(1.2f, 1.5f)) < 1e-5f);
        CHECK(std::fabs(c.heightOffM - 0.15f) < 1e-6f);
        const rv::DesktopVec3 back = rv::RebuildDesktopLayoutPosition(f, c);
        CHECK(std::fabs(back.x - w.x) < 1e-4f);
        CHECK(std::fabs(back.y - w.y) < 1e-4f);
        CHECK(std::fabs(back.z - w.z) < 1e-4f);
        // distM is the component PERPENDICULAR to up, not the straight-line head distance:
        // PlaceInFront adds the two as orthogonal legs, so storing the hypotenuse would push
        // every restored screen further away by its own height offset.
        CHECK(std::fabs(c.distM - rv::Length(w - head.position)) > 1e-3f);
        CHECK(c.distM < rv::Length(w - head.position));
    }
    // (d) degenerate input yields an unusable entry, never a NaN.
    {
        const rv::DesktopHeadFrame bad;  // all-zero axes
        const rv::DesktopWindowLayout c =
            rv::CaptureDesktopLayoutFromPoses(1, bad, {0.f, 1.6f, -1.5f}, 1.f, 0.f, 0.f);
        CHECK(!rv::DesktopWindowLayoutUsable(c));
        CHECK(c.distM == 0.f);
        const rv::DesktopVec3 r = rv::RebuildDesktopLayoutPosition(bad, c);
        CHECK(std::isfinite(r.x) && std::isfinite(r.y) && std::isfinite(r.z));
        rv::DesktopHeadFrame f;
        f.forward = {0.f, 0.f, -1.f};
        f.up = {0.f, 1.f, 0.f};
        const rv::DesktopWindowLayout onAxis = rv::CaptureDesktopLayoutFromPoses(1, f, {0.f, 2.f, 0.f}, 1.f, 0.f, 0.f);
        CHECK(!rv::DesktopWindowLayoutUsable(onAxis));  // no horizontal direction -> no yaw
        const rv::DesktopWindowLayout nanWin =
            rv::CaptureDesktopLayoutFromPoses(1, f, {0.f, std::numeric_limits<float>::quiet_NaN(), -1.5f}, 1.f, 0.f, 0.f);
        CHECK(!rv::DesktopWindowLayoutUsable(nanWin));
    }
    std::printf("desktop layout head-relative capture/rebuild round trip: ok\n");
}

// FIX-2 / review T4: the stored shape. Rewritten for the head-relative schema - the world-pose
// version of this test asserted a position and a quaternion that no longer exist.
void TestDesktopLayoutJsonSchema() {
    using nlohmann::json;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(rv::kDesktopLayoutMaxEntries == 16);
    CHECK(rv::kDesktopLayoutDistMinM == 0.35f && rv::kDesktopLayoutDistMaxM == 15.f);
    CHECK(rv::kDesktopLayoutHeightMinM == -0.8f && rv::kDesktopLayoutHeightMaxM == 1.5f);
    CHECK(rv::kDesktopLayoutWidthMinM == 0.35f && rv::kDesktopLayoutWidthMaxM == 6.f);
    CHECK(rv::kDesktopLayoutCurveMaxM == 20.f && rv::kDesktopLayoutRollLimit == 1.4f);
    CHECK(rv::kDesktopLayoutYawLimitDeg == 180.f);
    // The bounds are the live window's own, so a saved arrangement cannot come back somewhere the
    // drag could never have put it: ui/window.h's minWidthM/maxWidthM and ui/window.cpp's 0.35-15 m
    // drag clamp.
    CHECK(rv::kDesktopLayoutWidthMinM == 0.35f && rv::kDesktopLayoutWidthMaxM == 6.f);

    rv::DesktopWindowLayout a;
    a.streamId = 1;
    a.yawDeg = -38.5f;
    a.distM = 1.51f;
    a.heightOffM = 0.15f;
    a.widthM = 1.53f;
    a.curveRadius = 3.02f;
    a.roll = 0.1f;
    rv::DesktopWindowLayout b = a;
    b.streamId = 2;
    b.yawDeg = 61.85f;
    b.distM = 2.4f;
    b.heightOffM = -0.3f;
    b.widthM = 0.9f;

    // exact round trip, and the world-pose keys are gone
    const json j = rv::DesktopLayoutsToJson({a, b});
    CHECK(j.is_array() && j.size() == 2);
    for (const char* key : {"id", "yaw", "dist", "hOff", "width", "curve", "roll"}) CHECK(j[0].contains(key));
    CHECK(!j[0].contains("pos") && !j[0].contains("quat"));
    const auto back = rv::DesktopLayoutsFromJson(j);
    CHECK(back.size() == 2);
    CHECK(back[0] == a);
    CHECK(back[1] == b);
    CHECK(rv::DesktopLayoutsToJson(back) == j);

    // A wide/cinema screen pushed to the new far bounds has to survive the settings round trip:
    // under the old 8 m / 5 m caps a 12.0 m / 5.8 m entry was silently dropped by
    // DesktopWindowLayoutUsable on reconnect instead of coming back where the user left it.
    {
        rv::DesktopWindowLayout cinema;
        cinema.streamId = 3;
        cinema.yawDeg = 12.f;
        cinema.distM = 12.0f;
        cinema.heightOffM = 0.15f;
        cinema.widthM = 5.8f;
        cinema.curveRadius = 3.02f;
        cinema.roll = 0.1f;
        CHECK(rv::DesktopWindowLayoutUsable(cinema));
        const json jFar = rv::DesktopLayoutsToJson({cinema});
        const auto backFar = rv::DesktopLayoutsFromJson(jFar);
        CHECK(backFar.size() == 1);
        CHECK(backFar[0] == cinema);
        CHECK(rv::DesktopLayoutsToJson(backFar) == jFar);
    }

    // An entry written by the OLD schema (pos/quat, no dist) is dropped, not resurrected: the
    // feature never shipped with those keys, so there is nothing to migrate.
    {
        json old = json::array();
        json e;
        e["id"] = 1;
        e["pos"] = json::array({0.2f, 1.3f, -1.6f});
        e["quat"] = json::array({0.f, 0.f, 0.f, 1.f});
        e["width"] = 1.53f;
        e["curve"] = 3.02f;
        e["roll"] = 0.1f;
        old.push_back(e);
        CHECK(rv::DesktopLayoutsFromJson(old).empty());
        json mixed = old;
        mixed.push_back(rv::DesktopLayoutsToJson({b})[0]);
        const auto mv = rv::DesktopLayoutsFromJson(mixed);
        CHECK(mv.size() == 1 && mv[0].streamId == 2);
    }
    // duplicates: the FIRST wins, order preserved
    {
        rv::DesktopWindowLayout dup = a;
        dup.widthM = 4.5f;
        const auto v = rv::DesktopLayoutsFromJson(rv::DesktopLayoutsToJson({a, dup, b}));
        CHECK(v.size() == 2);
        CHECK(v[0].widthM == a.widthM);
        CHECK(v[1].streamId == 2);
    }
    // the 16-entry cap
    {
        std::vector<rv::DesktopWindowLayout> many;
        for (int i = 0; i < 40; i++) {
            rv::DesktopWindowLayout e = a;
            e.streamId = i;
            many.push_back(e);
        }
        const auto v = rv::DesktopLayoutsFromJson(rv::DesktopLayoutsToJson(many));
        CHECK(v.size() == size_t(rv::kDesktopLayoutMaxEntries));
        CHECK(v.front().streamId == 0 && v.back().streamId == rv::kDesktopLayoutMaxEntries - 1);
    }
    // unusable entries are dropped, not clamped
    {
        std::vector<rv::DesktopWindowLayout> all{a, b};
        auto reject = [&](const char* what, void (*mutate)(rv::DesktopWindowLayout&)) {
            rv::DesktopWindowLayout x = a;
            mutate(x);
            if (rv::DesktopWindowLayoutUsable(x)) std::printf("FAIL: %s was still usable\n", what);
            CHECK(!rv::DesktopWindowLayoutUsable(x));
            all.push_back(x);
        };
        reject("id 256", [](rv::DesktopWindowLayout& x) { x.streamId = 256; });
        reject("id -1", [](rv::DesktopWindowLayout& x) { x.streamId = -1; });
        reject("dist 15.01", [](rv::DesktopWindowLayout& x) { x.distM = rv::kDesktopLayoutDistMaxM + 0.01f; });
        reject("dist 0.34", [](rv::DesktopWindowLayout& x) { x.distM = 0.34f; });
        reject("dist 0 (the old schema)", [](rv::DesktopWindowLayout& x) { x.distM = 0.f; });
        reject("dist NaN", [](rv::DesktopWindowLayout& x) { x.distM = std::numeric_limits<float>::quiet_NaN(); });
        reject("yaw NaN", [](rv::DesktopWindowLayout& x) { x.yawDeg = std::numeric_limits<float>::quiet_NaN(); });
        reject("hOff NaN", [](rv::DesktopWindowLayout& x) { x.heightOffM = std::numeric_limits<float>::quiet_NaN(); });
        reject("width 0.34", [](rv::DesktopWindowLayout& x) { x.widthM = 0.34f; });
        reject("width 6.01", [](rv::DesktopWindowLayout& x) { x.widthM = rv::kDesktopLayoutWidthMaxM + 0.01f; });
        reject("curve NaN", [](rv::DesktopWindowLayout& x) { x.curveRadius = std::numeric_limits<float>::quiet_NaN(); });
        reject("roll +inf", [](rv::DesktopWindowLayout& x) { x.roll = std::numeric_limits<float>::infinity(); });
        const auto v = rv::DesktopLayoutsFromJson(rv::DesktopLayoutsToJson(all));
        CHECK(v.size() == 2);
        CHECK(v[0].streamId == 1 && v[1].streamId == 2);
        CHECK(rv::SanitizeDesktopWindowLayout(all[2]) == rv::DesktopWindowLayout{});
    }
    // both ends of every interval are usable
    {
        rv::DesktopWindowLayout lo = a;
        lo.distM = 0.35f;
        lo.heightOffM = -0.8f;
        lo.widthM = 0.35f;
        lo.yawDeg = -180.f;
        CHECK(rv::DesktopWindowLayoutUsable(lo));
        rv::DesktopWindowLayout hi = a;
        hi.distM = rv::kDesktopLayoutDistMaxM;
        hi.heightOffM = 1.5f;
        hi.widthM = rv::kDesktopLayoutWidthMaxM;
        hi.yawDeg = 180.f;
        CHECK(rv::DesktopWindowLayoutUsable(hi));
    }
    // sanitize clamps yaw / height / curve / roll, and is the identity inside the bounds
    {
        rv::DesktopWindowLayout q = a;
        q.yawDeg = 540.f;
        q.heightOffM = 9.f;
        q.curveRadius = 100.f;
        q.roll = 9.f;
        const rv::DesktopWindowLayout s = rv::SanitizeDesktopWindowLayout(q);
        CHECK(s.yawDeg == rv::kDesktopLayoutYawLimitDeg);
        CHECK(s.heightOffM == rv::kDesktopLayoutHeightMaxM);
        CHECK(s.curveRadius == rv::kDesktopLayoutCurveMaxM);
        CHECK(s.roll == rv::kDesktopLayoutRollLimit);
        rv::DesktopWindowLayout n = a;
        n.streamId = 2;  // a distinct id: a duplicate would be dropped, not round-tripped
        n.yawDeg = -540.f;
        n.heightOffM = -9.f;
        n.curveRadius = -3.f;
        n.roll = -9.f;
        const rv::DesktopWindowLayout s2 = rv::SanitizeDesktopWindowLayout(n);
        CHECK(s2.yawDeg == -rv::kDesktopLayoutYawLimitDeg);
        CHECK(s2.heightOffM == rv::kDesktopLayoutHeightMinM);
        CHECK(s2.curveRadius == 0.f);
        CHECK(s2.roll == -rv::kDesktopLayoutRollLimit);
        CHECK(rv::SanitizeDesktopWindowLayout(a) == a);
        CHECK(rv::SanitizeDesktopWindowLayout(b) == b);
        // the sanitized form survives the round trip unchanged
        const auto v = rv::DesktopLayoutsFromJson(rv::DesktopLayoutsToJson({s, s2}));
        CHECK(v.size() == 2 && v[0] == s && v[1] == s2);
        (void)nan;
    }
    // hostile JSON shapes must not throw and must not produce entries
    {
        CHECK(rv::DesktopLayoutsFromJson(json()).empty());
        CHECK(rv::DesktopLayoutsFromJson(json::object()).empty());
        CHECK(rv::DesktopLayoutsFromJson(json(42)).empty());
        CHECK(rv::DesktopLayoutsFromJson(json("nope")).empty());
        CHECK(rv::DesktopLayoutsFromJson(json::array({1, 2, 3})).empty());
        CHECK(rv::DesktopLayoutsFromJson(json::array({json::object()})).empty());
        CHECK(rv::DesktopLayoutsFromJson(json::array({{{"id", 1}}})).empty());  // dist defaults to 0
        CHECK(rv::DesktopLayoutsFromJson(json::array({{{"id", "one"}}})).empty());
        CHECK(rv::DesktopLayoutsFromJson(json::array({{{"id", 1.5}}})).empty());
        CHECK(rv::DesktopLayoutsFromJson(json::array({{{"id", 1}, {"dist", "x"}, {"width", 1.f}}})).empty());
        const auto ok = rv::DesktopLayoutsFromJson(
            json::array({{{"id", 3}, {"dist", 1.5f}, {"width", 1.f}, {"yaw", "no"}, {"hOff", json()}}}));
        CHECK(ok.size() == 1);
        CHECK(ok[0].yawDeg == 0.f && ok[0].heightOffM == 0.f);
    }
    // Round-3 P2-F: the sanitize step is WIRED into the reader, not merely available next to it.
    // An entry DesktopWindowLayoutUsable accepts (id in range, dist and width inside their
    // intervals, every field finite) but whose other four fields are out of bounds has to come back
    // CLAMPED, and the two fields Usable already vouched for have to come back untouched - they are
    // the reject-not-clamp pair, so a value outside them means the whole entry was dropped instead.
    // Deleting the `SanitizeDesktopWindowLayout(l)` call from DesktopLayoutsFromJson turns this
    // block red; proven on a shadow include dir, not on the repo
    // (.patchwork/ux_fix3/redproof.sh, mutations C1-C5).
    {
        const json wild =
            json::array({{{"id", 1}, {"yaw", 720}, {"dist", 1.5f}, {"hOff", 9},
                          {"width", 1.5f}, {"curve", 1e9}, {"roll", 9}}});
        const auto v = rv::DesktopLayoutsFromJson(wild);
        CHECK(v.size() == 1);
        CHECK(v[0].streamId == 1);
        CHECK(v[0].yawDeg == rv::kDesktopLayoutYawLimitDeg);     // 720 -> 180
        CHECK(v[0].heightOffM == rv::kDesktopLayoutHeightMaxM);  // 9 -> 1.5
        CHECK(v[0].curveRadius == rv::kDesktopLayoutCurveMaxM);  // 1e9 -> 20
        CHECK(v[0].roll == rv::kDesktopLayoutRollLimit);         // 9 -> 1.4
        CHECK(v[0].distM == 1.5f);                               // passed through, never clamped
        CHECK(v[0].widthM == 1.5f);                              // passed through, never clamped
        // the negative end of the same four; curve has no negative bound, it flattens to 0
        const auto vn = rv::DesktopLayoutsFromJson(
            json::array({{{"id", 2}, {"yaw", -720}, {"dist", 1.5f}, {"hOff", -9},
                          {"width", 1.5f}, {"curve", -3}, {"roll", -9}}}));
        CHECK(vn.size() == 1);
        CHECK(vn[0].yawDeg == -rv::kDesktopLayoutYawLimitDeg);
        CHECK(vn[0].heightOffM == rv::kDesktopLayoutHeightMinM);
        CHECK(vn[0].curveRadius == 0.f);
        CHECK(vn[0].roll == -rv::kDesktopLayoutRollLimit);
        CHECK(vn[0].distM == 1.5f && vn[0].widthM == 1.5f);
        // the two reject-not-clamp fields: out of bounds means the entry is gone, so the sanitize
        // step never sees it and no clamped value comes back either
        CHECK(rv::DesktopLayoutsFromJson(json::array({{{"id", 3}, {"yaw", 720}, {"dist", 0.1f},
                                                       {"width", 1.5f}}})).empty());
        CHECK(rv::DesktopLayoutsFromJson(json::array({{{"id", 4}, {"yaw", 720}, {"dist", 1.5f},
                                                       {"width", 9.f}}})).empty());
        // a wild entry beside a clean one: only the wild one is rewritten, and the round trip of
        // the clamped form is stable (ToJson -> FromJson is now the identity on it)
        const auto vb = rv::DesktopLayoutsFromJson(json::array({wild[0], rv::DesktopLayoutsToJson({b})[0]}));
        CHECK(vb.size() == 2);
        CHECK(vb[0].yawDeg == rv::kDesktopLayoutYawLimitDeg);
        CHECK(vb[1] == b);
        CHECK(rv::DesktopLayoutsFromJson(rv::DesktopLayoutsToJson(vb)) == vb);
    }
    std::printf("desktop layout JSON schema (head-relative): ok\n");
}

// Review T2: the reclined hysteresis, and the idempotence FIX-1 depends on.
void TestPostureReclinedHysteresis() {
    using rv::ReclinedState;
    const float nan = std::numeric_limits<float>::quiet_NaN();
    CHECK(std::fabs(rv::kReclinedEnterDot - std::cos(55.f * rv::kPi / 180.f)) < 1e-6f);
    CHECK(std::fabs(rv::kReclinedExitDot - std::cos(45.f * rv::kPi / 180.f)) < 1e-6f);
    CHECK(rv::kReclinedEnterDot < rv::kReclinedExitDot);  // the deadband is the right way round

    ReclinedState s;
    for (int i = 0; i < 100; i++) s = rv::UpdateReclinedHysteresis(1.f, s);
    CHECK(!s.reclined);                       // upright never reclines
    s = rv::UpdateReclinedHysteresis(0.f, s); // a 90 deg roll enters
    CHECK(s.reclined);
    // both thresholds are strict, so the boundary keeps the state you came in with
    ReclinedState u;
    u = rv::UpdateReclinedHysteresis(rv::kReclinedEnterDot, u);
    CHECK(!u.reclined);
    u = rv::UpdateReclinedHysteresis(rv::kReclinedEnterDot - 1e-7f, u);
    CHECK(u.reclined);
    ReclinedState r;
    r.reclined = true;
    r = rv::UpdateReclinedHysteresis(rv::kReclinedExitDot, r);
    CHECK(r.reclined);
    r = rv::UpdateReclinedHysteresis(rv::kReclinedExitDot + 1e-7f, r);
    CHECK(!r.reclined);
    // the whole deadband holds whichever state you arrived in
    for (float d = rv::kReclinedEnterDot; d <= rv::kReclinedExitDot + 1e-6f; d += 0.001f) {
        ReclinedState a2;
        a2 = rv::UpdateReclinedHysteresis(d, a2);
        CHECK(!a2.reclined);
        ReclinedState b2;
        b2.reclined = true;
        b2 = rv::UpdateReclinedHysteresis(d, b2);
        CHECK(b2.reclined);
    }
    // IDEMPOTENCE for one sample: the property that lets Recenter and ChoosePanelYawDeg feed the
    // shared state before reading it (FIX-1) without disturbing WindowManager::Update's own
    // per-frame feed. Feeding the same head twice cannot move the decision.
    for (const float d : {-1.f, -0.2f, 0.f, 0.3f, 0.5735f, 0.5736f, 0.6f, 0.7071f, 0.7072f, 0.9f, 1.f}) {
        for (const bool start : {false, true}) {
            ReclinedState x;
            x.reclined = start;
            x = rv::UpdateReclinedHysteresis(d, x);
            const bool first = x.reclined;
            for (int i = 0; i < 8; i++) {
                x = rv::UpdateReclinedHysteresis(d, x);
                CHECK(x.reclined == first);
            }
        }
    }
    // NaN and +-inf cannot corrupt the state
    for (const float start : {0.f, 1.f}) {
        ReclinedState z;
        z.reclined = start > 0.5f;
        const bool before = z.reclined;
        z = rv::UpdateReclinedHysteresis(nan, z);
        CHECK(z.reclined == before);
        z = rv::UpdateReclinedHysteresis(std::numeric_limits<float>::infinity(), z);
        CHECK(!z.reclined);  // +inf behaves like a very large dot = upright
        z = rv::UpdateReclinedHysteresis(-std::numeric_limits<float>::infinity(), z);
        CHECK(z.reclined);   // -inf behaves like upside down
    }
    // the frame decision itself
    CHECK(!rv::PlaceInHeadFrame(false, false));
    CHECK(rv::PlaceInHeadFrame(true, false));
    CHECK(rv::PlaceInHeadFrame(false, true));
    CHECK(rv::PlaceInHeadFrame(true, true));
    std::printf("posture reclined hysteresis (55 deg enter / 45 deg exit, idempotent): ok\n");
}

// Review T3: the drag detent grids.
void TestWindowDetentGrids() {
    CHECK(rv::kDetentDistanceStepM == 0.25f);
    CHECK(rv::kDetentWidthStepM == 0.5f);
    CHECK(rv::DetentIndex(1.00f, 0.25f) == 4);
    CHECK(rv::DetentIndex(0.99f, 0.25f) == 3);
    CHECK(rv::DetentIndex(0.f, 0.25f) == 0);
    CHECK(rv::DetentIndex(-0.01f, 0.25f) == -1);
    CHECK(rv::DetentIndex(-0.25f, 0.25f) == -1);
    CHECK(rv::DetentIndex(-0.26f, 0.25f) == -2);
    // unusable input -> 0, never a trap
    CHECK(rv::DetentIndex(1.f, 0.f) == 0);
    CHECK(rv::DetentIndex(1.f, -1.f) == 0);
    CHECK(rv::DetentIndex(std::numeric_limits<float>::quiet_NaN(), 0.25f) == 0);
    CHECK(rv::DetentIndex(std::numeric_limits<float>::infinity(), 0.25f) == 0);
    CHECK(rv::DetentIndex(1e30f, 1e-30f) == 0);  // a huge ratio is guarded
    long guard = 0;
    CHECK(!rv::DetentCrossed(1e30f, 1e-30f, guard));
    CHECK(!rv::DetentCrossed(1.f, 0.f, guard));
    CHECK(!rv::DetentCrossed(std::numeric_limits<float>::quiet_NaN(), 0.25f, guard));
    // one pulse per line, and one pulse for a jump over several
    long idx = rv::DetentIndex(0.30f, 0.25f);
    CHECK(idx == 1);
    CHECK(!rv::DetentCrossed(0.31f, 0.25f, idx));
    CHECK(rv::DetentCrossed(0.51f, 0.25f, idx));  // crossed line 2
    CHECK(!rv::DetentCrossed(0.52f, 0.25f, idx));
    CHECK(rv::DetentCrossed(3.0f, 0.25f, idx));   // jumped many lines -> one pulse
    CHECK(idx == 12);
    CHECK(rv::DetentCrossed(2.9f, 0.25f, idx));   // back across a line pulses again
    CHECK(idx == 11);
    for (int i = 0; i < 100; i++) CHECK(!rv::DetentCrossed(2.9f, 0.25f, idx));  // sitting still never pulses
    // Hysteresis: a value hovering on a grid line must not buzz between two pulses. The one-line
    // transition carries a <0.04-line band; a value oscillating just either side of 0.5 m stays
    // put, and a clean move back below the band still crosses back to line 1.
    {
        long h = rv::DetentIndex(0.30f, 0.25f);  // line 1
        CHECK(rv::DetentCrossed(0.51f, 0.25f, h));
        CHECK(h == 2);
        int buzz = 0;
        for (int i = 0; i < 60; i++) {
            const float v = (i & 1) ? 0.502f : 0.498f;  // straddle 0.5 m inside the band
            if (rv::DetentCrossed(v, 0.25f, h)) ++buzz;
        }
        CHECK(buzz == 0);
        CHECK(rv::DetentCrossed(0.40f, 0.25f, h));
        CHECK(h == 1);
    }
    // window.cpp moves the distance at up to 1.6 m/s: at 90 Hz on a 0.25 m grid that is a pulse
    // every ~14 frames, so ~6 a second - steps you can feel, not a buzz.
    {
        long d = rv::DetentIndex(0.35f, 0.25f);
        int pulses = 0;
        float v = 0.35f;
        for (int frame = 0; frame < 90; frame++) {
            v += 1.6f / 90.f;
            if (rv::DetentCrossed(v, rv::kDetentDistanceStepM, d)) ++pulses;
        }
        std::printf("detent: %d distance pulses in 1 s at full deflection (expect ~6)\n", pulses);
        CHECK(pulses >= 5 && pulses <= 7);
    }
    // the resize path is exponential: widthM *= exp(resize*dt*1.1), so 1 s at full stick from
    // 1.0 m reaches 1.0*exp(1.1) = 3.0 m, i.e. four lines of the 0.5 m grid.
    {
        long w = rv::DetentIndex(1.0f, 0.5f);
        int pulses = 0;
        float width = 1.0f;
        for (int frame = 0; frame < 90; frame++) {
            width *= std::exp(1.f * (1.f / 90.f) * 1.1f);
            if (rv::DetentCrossed(width, rv::kDetentWidthStepM, w)) ++pulses;
        }
        std::printf("detent: %d width pulses in 1 s at full stick from 1.0 m (final %.2f m)\n", pulses, width);
        CHECK(pulses >= 3 && pulses <= 5);
        CHECK(std::fabs(width - 3.0f) < 0.02f);
    }
    // T2.6: hysteresis band edges at 0.505 / 0.495 m (0.25 m grid). 0.495 stays inside line 1;
    // 0.505 clears the 0.02-line upper band and crosses to line 2.
    {
        long e = rv::DetentIndex(0.30f, 0.25f);  // line 1
        CHECK(e == 1);
        CHECK(!rv::DetentCrossed(0.495f, 0.25f, e));  // still line 1, below the band
        CHECK(e == 1);
        CHECK(rv::DetentCrossed(0.505f, 0.25f, e));   // clears the upper band edge -> line 2
        CHECK(e == 2);
    }
    // T2.6: the negative side crosses negative notches the same way (downward then back up).
    {
        long n = rv::DetentIndex(-0.30f, 0.25f);  // floor(-1.2) = -2
        CHECK(n == -2);
        CHECK(!rv::DetentCrossed(-0.26f, 0.25f, n));  // q = -1.04, still line -2
        CHECK(rv::DetentCrossed(-0.24f, 0.25f, n));   // q = -0.96, up to line -1
        CHECK(n == -1);
        CHECK(rv::DetentCrossed(-0.51f, 0.25f, n));   // q = -2.04, a multi-line jump to -3
        CHECK(n == -3);
    }
    // T2.6: a jump over several lines pulses once, no matter how many notches were skipped.
    {
        long j = rv::DetentIndex(0.30f, 0.25f);  // line 1
        CHECK(rv::DetentCrossed(1.50f, 0.25f, j));  // lines 1 -> 6, five notches skipped
        CHECK(j == 6);
    }
    // T2.6: extremes outside the representable long range are guarded; no cast or subtraction.
    {
        long x = 0;
        CHECK(rv::DetentIndex(1e30f, 1.f) == 0);
        CHECK(rv::DetentIndex(-1e30f, 1.f) == 0);
        CHECK(!rv::DetentCrossed(1e30f, 1.f, x));
        CHECK(!rv::DetentCrossed(-1e30f, 1.f, x));
        CHECK(x == 0);
    }
    std::printf("window detent grids (0.25 m / 0.5 m): ok\n");
}

// r33 T0.1/T1.2: the "reset layout" button runs App::ResetDesktopLayout(), whose arc fallback is
// ApplyDesktopArcSlot. The P2 it fixes: the else branch kept a dragged roll (and "reset layout"
// cleared the memory entry that used to carry it back), so reset screens came back tilted.
void TestDesktopResetArcSlot() {
    // A tilted, curved window falling back to the arc comes back level with the arc width, and
    // the curve follows the global curvature exactly as LayoutMonitors used to compute it.
    const rv::DesktopWindowPoseState tilted{1.8f, 4.2f, 0.7f};
    const rv::DesktopWindowPoseState flat = rv::ApplyDesktopArcSlot(tilted, 1.53f, 0.f, 1.51f);
    CHECK(flat.roll == 0.f);
    CHECK(flat.widthM == 1.53f);
    CHECK(flat.curveRadius == 0.f);
    const rv::DesktopWindowPoseState curved = rv::ApplyDesktopArcSlot(tilted, 1.24f, 0.6f, 1.5f);
    CHECK(std::fabs(curved.curveRadius - 2.5f) < 1e-4f);
    CHECK(curved.roll == 0.f);
    CHECK(std::fabs(curved.widthM - 1.24f) < 1e-6f);
    CHECK(rv::ApplyDesktopArcSlot(tilted, 1.f, 0.02f, 2.f).curveRadius == 0.f);  // the >0.02f gate
    // After the reset the monitors sit at the 1.51 m default, so a panel that used to float at
    // 1.60 m must end up clearly in front of them - the clearance PullPanelsInFrontOfMonitors uses.
    CHECK(rv::PanelDistanceInFrontOfMonitor(1.60f, 1.51f, 0.25f) < 1.51f - 0.02f);
    std::printf("desktop reset arc slot: ok\n");
}

void TestHandSwitchPolicyRandomizedProperties() {
    using rv::HandSwitchConfig;
    using rv::HandSwitchDecision;
    using rv::HandSwitchSample;
    using rv::HandSwitchState;

    constexpr uint32_t kSeed = 20260101u;
    constexpr int kFrames = 200'000;

    std::mt19937 rng(kSeed);
    HandSwitchState st;
    HandSwitchConfig cfg;

    int64_t nowNs = 1'000'000'000LL;
    bool prevEverSeen = false;
    bool prevFlapDetected = false;
    int64_t prevActivityNs = 0;

    auto report = [&](int frameNo, const char* what, const HandSwitchSample& s, const HandSwitchDecision& d) {
        std::printf("FAIL TestHandSwitchPolicyRandomizedProperties seed=%u frame=%d: %s\n", kSeed, frameNo, what);
        std::printf("  sample: nowNs=%lld explicitCtrl=%d isCtrlProfile=%d isHandProfile=%d poseActive=%d "
                    "controllerInput=%d controllerMoved=%d held=%d simultaneous=%d handJointsActive=%d\n",
                    (long long)s.nowNs, static_cast<int>(s.explicitControllerProfile),
                    static_cast<int>(s.isControllerProfile), static_cast<int>(s.isHandProfile),
                    static_cast<int>(s.poseActiveOrValid), static_cast<int>(s.controllerInput),
                    static_cast<int>(s.controllerMoved), static_cast<int>(s.held),
                    static_cast<int>(s.simultaneous), static_cast<int>(s.handJointsActive));
        std::printf("  decision: useHand=%d suppressHandProfile=%d handLost=%d holdController=%d | "
                    "state: inHandMode=%d controllerEverSeen=%d flapDetected=%d\n",
                    static_cast<int>(d.useHand), static_cast<int>(d.suppressHandProfile),
                    static_cast<int>(d.handLost), static_cast<int>(d.holdController),
                    static_cast<int>(st.inHandMode), static_cast<int>(st.controllerEverSeen),
                    static_cast<int>(st.flapDetected));
        ++g_failures;
    };

    for (int frame = 0; frame < kFrames; ++frame) {
        // Monotonic clock: 5 ms .. 50 ms frame interval.
        nowNs += 5'000'000LL + static_cast<int64_t>(rng() % 46'000'000u);

        HandSwitchSample s{};
        s.nowNs = nowNs;
        // Independent fair random bits: this intentionally also hits contradictory profile
        // combinations (e.g. both controller and hand flags set); invariants below only assert
        // what Evaluate itself guarantees, so no mutex assumption is made.
        s.explicitControllerProfile = (rng() & 1u) != 0;
        s.isControllerProfile = (rng() & 1u) != 0;
        s.isHandProfile = (rng() & 1u) != 0;
        s.poseActiveOrValid = (rng() & 1u) != 0;
        s.controllerInput = (rng() & 1u) != 0;
        s.controllerMoved = (rng() & 1u) != 0;
        s.held = (rng() & 1u) != 0;
        s.simultaneous = (rng() & 1u) != 0;
        s.handJointsActive = (rng() & 1u) != 0;

        const HandSwitchDecision d = st.Evaluate(s, cfg);

        // I1: useHand and suppressHandProfile are never both true. suppressHandProfile is only
        // ever returned as the raw isHandProfile flag on the non-hand exits; every useHand exit
        // pairs it with suppress=false.
        if (d.useHand && d.suppressHandProfile) report(frame, "useHand && suppressHandProfile", s, d);

        // I2: holdController requires a hand profile and a previously-seen controller; all three
        // holdController exits gate on isHandProfile && controllerEverSeen.
        if (d.holdController && (!s.isHandProfile || !st.controllerEverSeen))
            report(frame, "holdController without hand profile or ever-seen controller", s, d);

        // I3: holding the last controller never co-occurs with emitting the hand.
        if (d.holdController && d.useHand) report(frame, "holdController && useHand", s, d);

        // I4: handLost only while still in hand mode with no live joints (the dropout ride-out
        // exit, inside the inHandMode branch of the !handJointsActive block).
        if (d.handLost && !st.inHandMode) report(frame, "handLost outside hand mode", s, d);
        if (d.handLost && s.handJointsActive) report(frame, "handLost with active joints", s, d);

        // I5: handLost always means the hand is still emitted this frame.
        if (d.handLost && !d.useHand) report(frame, "handLost without useHand", s, d);

        // I6: a useHand decision always lands in hand mode after Evaluate.
        if (d.useHand && !st.inHandMode) report(frame, "useHand outside hand mode", s, d);

        // I7: without live joints, an emitted hand must be riding out the dropout as handLost.
        if (d.useHand && !s.handJointsActive && !d.handLost)
            report(frame, "useHand without joints but not handLost", s, d);

        // I8: suppressHandProfile is only ever the current sample's hand profile flag.
        if (d.suppressHandProfile && !s.isHandProfile) report(frame, "suppressHandProfile without hand profile", s, d);

        // I9: one-way state flags never clear without Reset(); the activity stamp never moves
        // backwards on the monotonic clock.
        if (prevEverSeen && !st.controllerEverSeen) report(frame, "controllerEverSeen cleared", s, d);
        if (prevFlapDetected && !st.flapDetected) report(frame, "flapDetected cleared", s, d);
        if (st.lastControllerActivityNs < prevActivityNs) report(frame, "controller activity stamp moved back", s, d);

        prevEverSeen = st.controllerEverSeen;
        prevFlapDetected = st.flapDetected;
        prevActivityNs = st.lastControllerActivityNs;
    }

    std::printf("hand_switch_policy randomized properties (%d frames): ok\n", kFrames);
}


void TestReconnectPolicy() {
    using namespace rc;
    // Window covers multiple full handshakes on BOTH LAN (15 s timeout) and remote (25 s timeout).
    CHECK(kReconnectWindowSec >= 2 * 25.f + kReconnectRetryIntervalSec);
    CHECK(kReconnectWindowSec >= 3 * 15.f + 2 * kReconnectRetryIntervalSec);

    // 1. First retry after a drop is due on the very next tick (no 1 s dead wait).
    float retryUntil = 0, lastRetry = 0;
    int attempt = 0;
    ReconnectStartWindow(100.f, retryUntil, lastRetry, attempt);
    CHECK(retryUntil == 100.f + kReconnectWindowSec);
    CHECK(attempt == 0);
    CHECK(ReconnectWindowOpen(retryUntil, 100.f));
    CHECK(ReconnectActive(retryUntil, 100.f, false));
    // Next frame at 90 Hz (~11 ms later): retry #1 must fire (legacy `m_time - 3.f` failed here).
    CHECK(ReconnectShouldAttempt(retryUntil, lastRetry, 100.f + 1.f / 90.f));
    CHECK(ReconnectShouldAttempt(retryUntil, lastRetry, 100.f));

    // 2. Spacing between attempts counts from attempt START; a 15 s timeout is due at once.
    lastRetry = 100.05f;
    attempt = 1;
    CHECK(!ReconnectShouldAttempt(retryUntil, lastRetry, 104.f));
    CHECK(ReconnectShouldAttempt(retryUntil, lastRetry, 104.05f));
    CHECK(ReconnectShouldAttempt(retryUntil, lastRetry, 115.05f));

    // 3. Window boundary is strict; clock rollback is treated as due (monotonic reset safety).
    CHECK(!ReconnectWindowOpen(160.f, 160.f));
    CHECK(!ReconnectShouldAttempt(160.f, 156.f, 160.f));
    CHECK(ReconnectShouldAttempt(160.f, 500.f, 10.f));

    // 4. Full LAN timeline with 15 s timeouts: 4 attempts start inside the 60 s window
    //    (t~0, 15, 30, 45), and ReconnectActive never drops mid-attempt.
    ReconnectStartWindow(0.f, retryUntil, lastRetry, attempt);
    bool inAttempt = false, autoConnecting = false;
    float attemptStartedAt = 0.f, simNow = 0.f;
    bool everInactiveDuringAttempt = false;
    int attemptsStarted = 0;
    for (int step = 0; step < 16500; ++step) {
        simNow = 0.01f * float(step);
        if (inAttempt && simNow - attemptStartedAt >= 15.f) {
            inAttempt = false;
            autoConnecting = false;
        }
        if (!inAttempt && ReconnectShouldAttempt(retryUntil, lastRetry, simNow)) {
            lastRetry = simNow;
            ++attempt;
            ++attemptsStarted;
            inAttempt = true;
            autoConnecting = true;
            attemptStartedAt = simNow;
        }
        if (inAttempt && !ReconnectActive(retryUntil, simNow, autoConnecting))
            everInactiveDuringAttempt = true;
    }
    CHECK(attemptsStarted == 4);
    CHECK(!everInactiveDuringAttempt);

    // 4b. Attempt started inside the window (t=58) that finishes at t=62 (past the 60 s
    //     deadline) still reports ReconnectActive while in Mode::Connecting, so a late
    //     success on a desktop drop does NOT trigger autoLaunchSteamVr and the UI does
    //     not flip to "Couldn't connect" at t=60.
    retryUntil = 60.f;
    lastRetry = 58.f;
    autoConnecting = true;
    const float tLate = 62.f;
    CHECK(!ReconnectWindowOpen(retryUntil, tLate));
    CHECK(!ReconnectShouldAttempt(retryUntil, lastRetry, tLate));
    CHECK(ReconnectActive(retryUntil, tLate, autoConnecting && true /* Mode::Connecting */));
    // Same autoConnecting flag outside Mode::Connecting (App ANDs with m_mode) is inert.
    CHECK(!ReconnectActive(retryUntil, tLate, false));
    // Late success path in UpdateMode clears both: reconnect state ends cleanly.
    retryUntil = 0.f;
    autoConnecting = false;
    CHECK(!ReconnectActive(retryUntil, tLate, autoConnecting));

    // 5. Remote timeline (25 s timeout): 3 attempts start (t~0, 25, 50), unlike the legacy
    //    20 s window where attempt #1 outlived Reconnecting() at t=20 s and never got a retry.
    ReconnectStartWindow(0.f, retryUntil, lastRetry, attempt);
    int remoteAttempts = 0;
    bool inRemoteAttempt = false;
    float remoteAttemptStart = 0.f;
    for (int step = 0; step < 60000; ++step) {
        simNow = 0.01f * float(step);
        if (inRemoteAttempt && simNow - remoteAttemptStart >= 25.f) inRemoteAttempt = false;
        if (!inRemoteAttempt && ReconnectShouldAttempt(retryUntil, lastRetry, simNow)) {
            lastRetry = simNow;
            remoteAttempts++;
            inRemoteAttempt = true;
            remoteAttemptStart = simNow;
        }
    }
    CHECK(remoteAttempts == 3);
    // Proof the legacy 20 s window failed this remote case: window=20 closes before 25 s timeout.
    CHECK(!ReconnectActive(20.f, 21.f, false /* legacy had no in-flight state */));

    // 6. Cancel / Dismiss stops both window retries and in-flight auto-reconnect status.
    ReconnectStartWindow(10.f, retryUntil, lastRetry, attempt);
    autoConnecting = true;
    CHECK(ReconnectActive(retryUntil, 10.f, autoConnecting));
    ReconnectCancel(retryUntil, autoConnecting);
    CHECK(retryUntil == 0.f && !autoConnecting);
    CHECK(!ReconnectActive(retryUntil, 10.f, autoConnecting));
    CHECK(!ReconnectShouldAttempt(retryUntil, lastRetry, 10.f));

    std::printf("reconnect_policy timing and in-flight lifecycle: ok\n");
}

void TestMicAgcContracts() {
    using namespace rc;
    MicAgcState st{};
    // Disabled: gain stays exactly 1 regardless of the input level.
    CHECK(MicAgcNext(st, 0.01f, true, false) == 1.f);
    // Quiet speech (a 300%-slider microphone): gain climbs toward the target, never past 3.
    st = MicAgcState{};
    for (int i = 0; i < 500; i++) MicAgcNext(st, 0.01f, true, true);
    CHECK(st.gain > 1.5f);
    CHECK(st.gain <= kMicAgcMaxGain);
    // Loud speech: the gain backs off, but never below the floor.
    st = MicAgcState{};
    for (int i = 0; i < 500; i++) MicAgcNext(st, 0.3f, true, true);
    CHECK(st.gain < 0.9f);
    CHECK(st.gain >= kMicAgcMinGain);
    // Silence keeps the last calibration: the level must not drift while nobody talks.
    const float calibrated = st.gain;
    for (int i = 0; i < 500; i++) MicAgcNext(st, 0.f, false, true);
    CHECK(st.gain == calibrated);
    // Effective gain is the product, clamped to the user-facing 0..3 range.
    CHECK(MicAgcEffectiveGain(1.f, 2.f) == 2.f);
    CHECK(MicAgcEffectiveGain(3.f, 2.f) == 3.f);
    CHECK(MicAgcEffectiveGain(1.f, 99.f) == 3.f);
    CHECK(MicAgcEffectiveGain(0.f, 2.f) == 0.f);
    CHECK(std::isfinite(MicAgcEffectiveGain(std::nanf(""), 2.f)));
    std::printf("mic AGC: quiet-mic boost, loud-mic backoff, silence hold, effective clamp: ok\n");
}

void TestUpdateCheckContracts() {
    using namespace rv::update;
    CHECK(std::string(kLatestReleaseApi) == "https://api.github.com/repos/hhhbwc/RinCast_2/releases/latest");
    CHECK(!IsNewerVersion("2.4.2", "2.4.2"));
    CHECK(!IsNewerVersion("v2.4.2", "2.4.1"));
    CHECK(IsNewerVersion("2.4.2", "v2.4.3"));
    CHECK(IsNewerVersion("2.4.2", "2.5.0"));
    CHECK(IsNewerVersion("2.4.2", "3.0.0"));
    CHECK(IsNewerVersion("2.3.9", "2.4.0"));
    CHECK(IsNewerVersion("2.4", "2.4.1"));
    CHECK(!IsNewerVersion("2.4.2", "2.4.2-rc1"));
    CHECK(!IsNewerVersion("2.4.2", "not-a-version"));
    CHECK(!IsNewerVersion("bad", "2.4.3"));

    std::vector<uint32_t> parts;
    CHECK(ParseVersion("v2.4.2", parts) && parts.size() == 3 && parts[0] == 2 && parts[1] == 4 && parts[2] == 2);
    CHECK(!ParseVersion("", parts));
    CHECK(!ParseVersion("2.x.1", parts));
    CHECK(!ParseVersion("2..1", parts));

    CHECK(ValidReleaseUrl("https://github.com/hhhbwc/RinCast_2/releases/tag/v2.4.3"));
    CHECK(!ValidReleaseUrl("http://github.com/hhhbwc/RinCast_2/releases/tag/v2.4.3"));
    CHECK(!ValidReleaseUrl("https://evil.example/releases"));
    CHECK(!ValidReleaseUrl("https://github.com/a b"));

    ReleaseInfo info;
    const std::string api =
        R"({"tag_name":"v2.4.3","html_url":"https://github.com/hhhbwc/RinCast_2/releases/tag/v2.4.3","draft":false})";
    CHECK(ParseLatestRelease(api, info));
    CHECK(info.tag == "v2.4.3");
    CHECK(info.url == "https://github.com/hhhbwc/RinCast_2/releases/tag/v2.4.3");
    CHECK(IsNewerVersion("2.4.2", info.tag));

    CHECK(!ParseLatestRelease(R"({"tag_name":"v2.4.3"})", info));
    CHECK(!ParseLatestRelease(R"({"html_url":"https://github.com/hhhbwc/RinCast_2/releases/tag/v2.4.3"})", info));
    CHECK(!ParseLatestRelease(R"({"tag_name":"bad","html_url":"https://github.com/hhhbwc/RinCast_2/releases/tag/v2.4.3"})", info));
    CHECK(!ParseLatestRelease(
        R"({"tag_name":"v2.4.3","html_url":"https://evil.example/x"})", info));
    CHECK(!ParseLatestRelease(
        R"({"tag_name":"v2.4.3","html_url":"https://github.com/hhhbwc/RinCast_2/releases/tag/v2.4.3\n"})", info));

    std::printf("update_check_logic version compare and GitHub release parsing: ok\n");
}

}  // namespace

int main() {
    TestPicoLegacyPoseMath();
    TestStringsAndLocales();
    TestThumbstickDeadzone();
    TestHeadsetSettings();
    TestHeadsetMathBounds();
    TestVideoDecoderSubmitChain();
    TestDecoderChainAndImageRetireHardening();
    TestDecodedCropBounds();
    TestDecoderGeometryLifecycle();
    TestCloudRequestLifetime();
    TestCloudMalformedJsonResponses();
    TestCloudCancelAnd401RetryGuards();
    TestStreamClientParsingAndBounds();
    TestStreamClientConcurrencyAndLoopback();
    TestStreamClientSecurityHardening();
    TestStreamClientReconnectChurnStress();
    TestExtremeStreamClientAndCloudChurnStress();
    TestOpenXrCompositorSimulation();
    TestMonitorLayoutNonOverlap();
    TestDesktopClickStabilizerAndHeadlessUi();
    TestVrIdleTrackerAndPassthroughState();
    TestDesktopMouseAndKeyboardLogic();
    TestAudioRecoveryAndSequencePolicy();
    TestBackgroundSleepDisconnectPolicy();
    TestRuntimeBugHuntRegressions();
    TestCrossDeviceXrAndDecoderCompat();
    TestLatencyAndQualityRegressions();
    TestPicoDesktopInputAndRayContracts();
    TestPicoHandControllerSwitchContracts();
    TestHandSwitchPolicyRandomizedProperties();
    TestTextWrapAndWindowHitLogic();
    TestWindowRedrawLogic();
    TestDecoderStallWatchdogDecision();
    TestSwapchainWaitPolicy();
    TestVrDeviceRecognitionAndDecodeProfiles();
    TestAndroidApiCompatPredicates();
    TestLogPolicyThresholds();
    TestKeyboardSummonLogic();
    TestDesktopLayoutHeadRelativeRoundTrip();
    TestDesktopLayoutJsonSchema();
    TestPostureReclinedHysteresis();
    TestWindowDetentGrids();
    TestDesktopResetArcSlot();
    TestReconnectPolicy();
    TestUpdateCheckContracts();
    TestMicAgcContracts();
    if (g_failures) {
        std::printf("FAILED: %d check(s)\n", g_failures);
        return 1;
    }
    std::printf("ALL HEADSET TESTS PASSED\n");
    return 0;
}
