// RinCast wire protocol definitions.
//
// Everything that crosses the network between the PC streamer and the headset
// is defined here. Both sides compile this header, so layouts are fixed-size,
// little-endian and packed. See docs/PROTOCOL.md for the narrative version.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <type_traits>

#if defined(__BYTE_ORDER__) && defined(__ORDER_LITTLE_ENDIAN__)
static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__,
              "RinCast wire protocol requires little-endian byte order");
#elif !defined(_WIN32) && !defined(__LITTLE_ENDIAN__) && !defined(__x86_64__) && \
    !defined(__aarch64__) && !defined(__arm__) && !defined(_M_IX86) &&           \
    !defined(_M_X64) && !defined(_M_ARM64)
#error "RinCast wire protocol requires little-endian byte order"
#endif

static_assert(sizeof(float) == 4 && std::numeric_limits<float>::is_iec559,
              "RinCast wire protocol requires 32-bit IEEE-754 float");

namespace rc {

constexpr uint16_t kProtocolVersion = 3;
static_assert(kProtocolVersion == 3);

// Ports. Discovery is UDP, everything else is multiplexed on a single UDP
// socket so that the same code path works locally, hole-punched and relayed.
constexpr uint16_t kDiscoveryPort = 38710;
constexpr uint16_t kStreamPort = 38711;

// Maximum datagram we ever send. 1400 fits Ethernet/Wi-Fi with room for
// IPv4/IPv6+UDP headers; remote sessions drop to 1200 to survive tunnels.
constexpr size_t kMaxDatagramLan = 1400;
constexpr size_t kMaxDatagramWan = 1200;
constexpr size_t kMaxDatagram = kMaxDatagramLan;

constexpr size_t kMacSize = 16;  // Poly1305 tag

// ---------------------------------------------------------------------------
// Discovery (plaintext, LAN only)
// ---------------------------------------------------------------------------

constexpr uint32_t kDiscoveryMagic = 0x52434453;  // 'RCDS'
constexpr size_t kMaxDiscoveryJsonSize = 1024;

enum class DiscoveryType : uint8_t {
    Probe = 1,     // headset -> broadcast
    Announce = 2,  // streamer -> unicast reply / periodic broadcast
};

#pragma pack(push, 1)
struct DiscoveryHeader {
    uint32_t magic;
    uint16_t protocolVersion;
    uint8_t type;
    uint8_t reserved;
    // Followed by a UTF-8 JSON document (<= 1024 bytes).
};
#pragma pack(pop)
static_assert(sizeof(DiscoveryHeader) == 8);
static_assert(std::is_trivially_copyable_v<DiscoveryHeader>);
static_assert(sizeof(DiscoveryHeader) + kMaxDiscoveryJsonSize <= kMaxDatagramWan);

// ---------------------------------------------------------------------------
// Stream transport
// ---------------------------------------------------------------------------

enum class PacketType : uint8_t {
    // Handshake (plaintext, payload is JSON + raw keys)
    Hello = 1,
    Welcome = 2,
    Reject = 3,
    // Encrypted from here on.
    Control = 10,        // reliable, ordered chunk of a JSON message
    Ack = 11,            // acknowledgement for Control
    Video = 12,          // fragment of an encoded video frame
    VideoParity = 13,    // XOR parity over a FEC group of Video fragments
    Audio = 14,          // Opus packet
    Tracking = 15,       // headset -> PC poses & buttons
    Pointer = 16,        // headset -> PC absolute mouse position (unreliable, idempotent)
    Ping = 17,
    Pong = 18,
    VideoFeedback = 19,  // headset -> PC per-frame timing & loss
    Haptics = 20,        // PC -> headset
    Disconnect = 21,
    BodyTracking = 22,   // headset -> PC body joints, while body tracking is on
    HandSkeleton = 23,   // headset -> PC SteamVR hand bones, while a tracked hand plays a game
    FaceTracking = 24,   // headset -> PC face expressions and eye gaze, while face tracking is on
    // Rendezvous helpers (server relay / hole punching), plaintext.
    Punch = 30,
};

enum PacketFlags : uint16_t {
    kFlagNone = 0,
    kFlagEncrypted = 1 << 0,
};

#pragma pack(push, 1)
// Common header. For encrypted packets the header is authenticated (AAD) and
// the 64-bit sequence is the AEAD nonce counter for the sending direction.
struct PacketHeader {
    uint8_t version;     // low byte of kProtocolVersion
    uint8_t type;        // PacketType
    uint16_t flags;      // PacketFlags
    uint32_t sessionId;  // chosen by the streamer in Welcome
    uint64_t sequence;   // per-direction monotonic counter
};
static_assert(sizeof(PacketHeader) == 16);
static_assert(std::is_trivially_copyable_v<PacketHeader>);

// --- Control channel -------------------------------------------------------
struct ControlChunkHeader {
    uint32_t chunkSeq;     // reliable sequence number of this chunk
    uint32_t messageId;    // message this chunk belongs to
    uint16_t chunkIndex;   // index inside the message
    uint16_t chunkCount;   // total chunks for the message
};
static_assert(sizeof(ControlChunkHeader) == 12);
static_assert(std::is_trivially_copyable_v<ControlChunkHeader>);

struct AckPayload {
    uint32_t cumulative;    // all chunks < cumulative were received
    uint32_t selectiveMask; // bit i => chunk (cumulative + 1 + i) received
};
static_assert(sizeof(AckPayload) == 8);
static_assert(std::is_trivially_copyable_v<AckPayload>);

// --- Video -----------------------------------------------------------------
enum class VideoCodec : uint8_t { H264 = 0, HEVC = 1, AV1 = 2 };

enum VideoFrameFlags : uint8_t {
    kVideoKeyframe = 1 << 0,
    kVideoHasPose = 1 << 1,   // VR frame: carries render pose
    kVideoHdr10 = 1 << 2,     // 10-bit stream
    kVideoCodecConfig = 1 << 3,
    // Loss recovery without a keyframe: this frame only references frames up to the
    // VideoFeedbackPayload::lastGoodFrame the headset reported, so a decoder that is
    // waiting after a loss can resume with it.
    kVideoRecovery = 1 << 4,
};

// Stream ids. VR always uses 0; desktop monitors use 1..15.
constexpr uint8_t kVrStreamId = 0;
constexpr uint8_t kFirstMonitorStreamId = 1;
constexpr uint8_t kMaxStreams = 16;

struct VideoFragmentHeader {
    uint8_t streamId;
    uint8_t codec;            // VideoCodec
    uint8_t frameFlags;       // VideoFrameFlags
    uint8_t fecGroupSize;     // data fragments per parity packet (0 = none)
    uint32_t frameIndex;
    uint16_t fragmentIndex;
    uint16_t fragmentCount;   // data fragments
    uint32_t frameSize;       // total encoded bytes
};
static_assert(sizeof(VideoFragmentHeader) == 16);
static_assert(std::is_trivially_copyable_v<VideoFragmentHeader>);

struct VideoParityHeader {
    uint8_t streamId;
    uint8_t fecGroupSize;
    uint16_t groupIndex;       // parity covers fragments [groupIndex*G, groupIndex*G+G)
    uint32_t frameIndex;
    uint16_t fragmentCount;
    uint16_t lastFragmentSize; // size of the final (possibly short) fragment
    uint32_t frameSize;
};
static_assert(sizeof(VideoParityHeader) == 16);
static_assert(std::is_trivially_copyable_v<VideoParityHeader>);

// Pose & timing metadata that precedes the bitstream of a VR frame.
struct Pose {
    float orientation[4];  // x, y, z, w
    float position[3];
};
static_assert(sizeof(Pose) == 28);
static_assert(std::is_trivially_copyable_v<Pose>);

struct VrFrameMetadata {
    uint64_t trackingTimestampNs;   // headset clock: the target display time the pose was predicted for
    Pose renderPose;                // HMD pose the PC rendered with
    float fovTan[2][4];             // per-eye left, right, up, down tangents
    float ipd;
    uint32_t eyeWidth;
    uint32_t eyeHeight;
    int64_t pcSubmitNs;             // PC clock, game submitted frame
    int64_t pcEncodeStartNs;
    int64_t pcEncodeEndNs;
};
static_assert(sizeof(VrFrameMetadata) == 104);
static_assert(std::is_trivially_copyable_v<VrFrameMetadata>);
static_assert(offsetof(VrFrameMetadata, trackingTimestampNs) == 0);
static_assert(offsetof(VrFrameMetadata, renderPose) == 8);
static_assert(offsetof(VrFrameMetadata, fovTan) == 36);
static_assert(offsetof(VrFrameMetadata, ipd) == 68);
static_assert(offsetof(VrFrameMetadata, eyeWidth) == 72);
static_assert(offsetof(VrFrameMetadata, eyeHeight) == 76);
static_assert(offsetof(VrFrameMetadata, pcSubmitNs) == 80);
static_assert(offsetof(VrFrameMetadata, pcEncodeStartNs) == 88);
static_assert(offsetof(VrFrameMetadata, pcEncodeEndNs) == 96);

// Foveated encoding: the PC keeps every pixel of a square around where the eyes look and half
// of them elsewhere, which the headset undoes when it draws the frame. A VR stream whose config
// has "foveation" carries this right after VrFrameMetadata (before any motion field).
//
// Along each axis of an eye, the picture's 0..1 is three parts: [0, a) at density s, [a, a + F)
// at full density, [a + F, 1] at s again. F is the config's "size"; s follows from the sizes,
// (encoded / eye - F) / (1 - F), separately for x and y.
struct VrFoveationMetadata {
    float foveaStart[2][2];  // a per eye (left, right): x, y (from the top), as a part of the eye's picture
};

struct DesktopFrameMetadata {
    uint32_t width;
    uint32_t height;
    int64_t pcCaptureNs;
    int64_t pcEncodeEndNs;
    int32_t cursorX;     // in pixels, -1 when hidden
    int32_t cursorY;
};
static_assert(sizeof(VrFoveationMetadata) == 16);
static_assert(std::is_trivially_copyable_v<VrFoveationMetadata>);
static_assert(sizeof(DesktopFrameMetadata) == 32);
static_assert(std::is_trivially_copyable_v<DesktopFrameMetadata>);

// --- Tracking ----------------------------------------------------------------
enum ControllerButtons : uint32_t {
    kBtnA = 1u << 0,
    kBtnB = 1u << 1,
    kBtnX = 1u << 2,
    kBtnY = 1u << 3,
    kBtnMenu = 1u << 4,
    kBtnSystem = 1u << 5,
    kBtnThumbstick = 1u << 6,
    kBtnTrigger = 1u << 7,       // digital (value > threshold)
    kBtnGrip = 1u << 8,
    kTouchA = 1u << 16,
    kTouchB = 1u << 17,
    kTouchX = 1u << 18,
    kTouchY = 1u << 19,
    kTouchThumbstick = 1u << 20,
    kTouchTrigger = 1u << 21,
    kTouchThumbrest = 1u << 22,
};

enum ControllerFlags : uint8_t {
    kCtrlConnected = 1 << 0,
    kCtrlPoseValid = 1 << 1,
    kCtrlHandTracked = 1 << 2,   // pose comes from hand tracking, buttons synthesized
};

struct ControllerState {
    uint8_t flags;
    uint8_t reserved[3];
    uint32_t buttons;
    float trigger;
    float grip;
    float thumbstick[2];
    Pose pose;              // grip pose
    float linearVelocity[3];
    float angularVelocity[3];
};
static_assert(sizeof(ControllerState) == 76);
static_assert(std::is_trivially_copyable_v<ControllerState>);

enum TrackingFlags : uint8_t {
    kTrackHmdValid = 1 << 0,
    kTrackRecentered = 1 << 1,
};

struct TrackingPayload {
    uint64_t sampleTimeNs;          // headset clock when sampled
    uint64_t targetDisplayTimeNs;   // headset clock the poses are predicted for
    uint8_t flags;
    uint8_t reserved[3];
    Pose hmd;
    float hmdLinearVelocity[3];
    float hmdAngularVelocity[3];
    ControllerState controllers[2];  // 0 = left, 1 = right
};
static_assert(sizeof(TrackingPayload) == 224);
static_assert(std::is_trivially_copyable_v<TrackingPayload>);

// --- Body tracking ----------------------------------------------------------
inline constexpr int kBodyTrackerCount = 10;
enum class BodyTracker : uint8_t {
    Waist, Chest, LeftFoot, RightFoot, LeftKnee, RightKnee, LeftElbow, RightElbow, LeftShoulder, RightShoulder,
};

struct BodyTrackingPayload {
    uint16_t validMask;  // bit per BodyTracker
    uint16_t reserved;
    Pose poses[kBodyTrackerCount];
};
static_assert(sizeof(BodyTrackingPayload) == 284);
static_assert(std::is_trivially_copyable_v<BodyTrackingPayload>);

// --- Face and eye tracking --------------------------------------------------
inline constexpr int kFaceExpressionCount = 70;  // XR_FB_face_tracking2's, in its order
enum FaceTrackingFlags : uint8_t {
    kFaceTrackedValid = 1 << 0,
    kFaceTrackedFromAudio = 1 << 1,  // estimated from the microphone (Quest 3 / 3S)
    kFaceLeftEyeValid = 1 << 2,
    kFaceRightEyeValid = 1 << 3,
};

struct FaceTrackingPayload {
    uint8_t flags;                              // FaceTrackingFlags
    uint8_t upperFaceConfidence;                // 0..255 = 0..1
    uint8_t lowerFaceConfidence;
    uint8_t expressions[kFaceExpressionCount];  // 0..255 = 0..1
    uint8_t gazeConfidence[2];                  // left, right
    uint8_t reserved[5];
    float gaze[2][3];                           // eye directions in the head's space: +x right, +y up, -z ahead
};
static_assert(sizeof(FaceTrackingPayload) == 104);
static_assert(std::is_trivially_copyable_v<FaceTrackingPayload>);

// Where the eyes look, for foveated encoding: appended to a TrackingPayload (older PCs ignore
// it) by headsets that track the eyes, while foveated encoding is on.
enum GazeFlags : uint8_t {
    kGazeLeftValid = 1 << 0,
    kGazeRightValid = 1 << 1,
};

struct GazePayload {
    uint8_t flags;  // GazeFlags
    uint8_t reserved[3];
    float gaze[2][3];  // eye directions in the head's space: +x right, +y up, -z ahead
};
static_assert(sizeof(GazePayload) == 28);
static_assert(std::is_trivially_copyable_v<GazePayload>);

// Optional tracking extension, after TrackingPayload, GazePayload and BatteryPayload. Old peers
// can ignore it; old packets without it retain model-based controller aiming.
struct ControllerAimPayload {
    uint32_t validMask;  // bit per controller; poses share the tracking prediction time
    Pose poses[2];
};
static_assert(sizeof(ControllerAimPayload) == 60);
inline constexpr uint32_t kBatteryMagic = 0x54424352;  // RCBT
enum BatteryFlags : uint32_t {
    kBatteryValid = 1 << 0,
    kBatteryChargingKnown = 1 << 1,
    kBatteryCharging = 1 << 2,
};
struct BatteryState {
    float level;  // 0..1; meaningful only with kBatteryValid
    uint32_t flags;
};
struct BatteryPayload {
    uint32_t magic;  // kBatteryMagic
    BatteryState devices[3];  // headset, left physical controller, right physical controller
};
static_assert(sizeof(BatteryPayload) == 28);

// --- Tracked hands in games -------------------------------------------------
inline constexpr int kHandJointCount = 26;  // XR_EXT_hand_tracking
inline constexpr int kHandBoneCount = 31;   // SteamVR's hand skeleton

struct HandSkeletonPayload {
    uint8_t hand;  // 0 left, 1 right
    uint8_t reserved[3];
    Pose bones[kHandBoneCount];
};
static_assert(sizeof(HandSkeletonPayload) == 872);
static_assert(std::is_trivially_copyable_v<HandSkeletonPayload>);

// --- Pointer (desktop mouse) ------------------------------------------------
struct PointerPayload {
    uint8_t monitorStreamId;
    uint8_t visible;
    uint16_t reserved;
    float u;    // 0..1 across the monitor
    float v;
    uint32_t inputSeq;
};
static_assert(sizeof(PointerPayload) == 16);
static_assert(std::is_trivially_copyable_v<PointerPayload>);

// --- Timing -----------------------------------------------------------------
struct PingPayload {
    uint64_t senderTimeNs;
    uint32_t pingId;
};
static_assert(sizeof(PingPayload) == 12);
static_assert(std::is_trivially_copyable_v<PingPayload>);

struct PongPayload {
    uint64_t originalSenderTimeNs;
    uint64_t responderTimeNs;
    uint32_t pingId;
};
static_assert(sizeof(PongPayload) == 20);
static_assert(std::is_trivially_copyable_v<PongPayload>);

struct VideoFeedbackPayload {
    uint8_t streamId;
    uint8_t requestKeyframe;
    uint16_t reserved;
    uint32_t lastCompleteFrame;
    uint32_t framesLost;          // since last feedback
    uint32_t fragmentsReceived;   // since last feedback
    uint32_t fragmentsRecovered;  // via FEC
    uint32_t fragmentsLost;
    float decodeMs;               // average
    float networkMs;              // average arrival spread
    float totalLatencyMs;         // tracking sample -> display (VR) or capture -> display
    uint32_t receivedKbps;
    // Newest frame of the unbroken chain the decoder was given (0 = unknown). With
    // requestKeyframe set, the PC may answer with a kVideoRecovery frame based on it
    // instead of a keyframe. Older headsets don't send this field.
    uint32_t lastGoodFrame;
    // How much longer frames currently take to arrive than the quickest ones of the
    // last 10 s: time spent waiting in queues (router, Wi-Fi) because the stream is
    // faster than the path. Below 0 = not measured. Older headsets don't send it.
    float queueDelayMs;
};
constexpr size_t kVideoFeedbackMinSize = offsetof(VideoFeedbackPayload, lastGoodFrame);
static_assert(kVideoFeedbackMinSize == 40);
static_assert(sizeof(VideoFeedbackPayload) == 48);
static_assert(std::is_trivially_copyable_v<VideoFeedbackPayload>);

struct HapticsPayload {
    uint8_t hand;        // 0 left, 1 right
    uint8_t reserved[3];
    float durationS;
    float frequency;
    float amplitude;
};
static_assert(sizeof(HapticsPayload) == 16);
static_assert(std::is_trivially_copyable_v<HapticsPayload>);

// --- Audio --------------------------------------------------------------------
// MicToPcRedundancy is an identical copy of one MicToPc frame (same sequence,
// timestamp and Opus payload) sent right behind it, so the receiver can decode the
// real packet when the original is lost instead of concealing it. Builds that only
// know MicToPc ignore it: they filter on payload[0] != MicToPc.
enum class AudioStream : uint8_t { PcToHeadset = 0, MicToPc = 1, MicToPcRedundancy = 2 };

struct AudioPacketHeader {
    uint8_t stream;        // AudioStream
    uint8_t channels;
    uint16_t frameSamples; // samples per channel in this packet (Opus frame)
    uint32_t sequence;
    uint64_t timestampNs;
};
static_assert(sizeof(AudioPacketHeader) == 16);
static_assert(std::is_trivially_copyable_v<AudioPacketHeader>);

constexpr uint32_t kAudioSampleRate = 48000;

#pragma pack(pop)

// ---------------------------------------------------------------------------
// Wire payload bounds & safe deserialization/validation helpers
// ---------------------------------------------------------------------------

constexpr size_t kMaxPayloadLan = kMaxDatagramLan - sizeof(PacketHeader) - kMacSize;
constexpr size_t kMaxPayloadWan = kMaxDatagramWan - sizeof(PacketHeader) - kMacSize;
constexpr size_t kMaxControlChunkPayloadLan = kMaxPayloadLan - sizeof(ControlChunkHeader);
constexpr size_t kMaxControlChunkPayloadWan = kMaxPayloadWan - sizeof(ControlChunkHeader);
constexpr size_t kMaxVideoFragmentPayloadLan = kMaxPayloadLan - sizeof(VideoFragmentHeader);
constexpr size_t kMaxVideoFragmentPayloadWan = kMaxPayloadWan - sizeof(VideoFragmentHeader);

static_assert(sizeof(TrackingPayload) + sizeof(GazePayload) <= kMaxPayloadWan);
static_assert(sizeof(BodyTrackingPayload) <= kMaxPayloadWan);
static_assert(sizeof(FaceTrackingPayload) <= kMaxPayloadWan);
static_assert(sizeof(HandSkeletonPayload) <= kMaxPayloadWan);
static_assert(sizeof(VideoFeedbackPayload) <= kMaxPayloadWan);
static_assert(sizeof(AckPayload) <= kMaxPayloadWan);
static_assert(sizeof(PointerPayload) <= kMaxPayloadWan);
static_assert(sizeof(PingPayload) <= kMaxPayloadWan);
static_assert(sizeof(PongPayload) <= kMaxPayloadWan);
static_assert(sizeof(HapticsPayload) <= kMaxPayloadWan);

template <typename T>
inline bool ReadWireStruct(const uint8_t* data, size_t size, T& out) {
    static_assert(std::is_trivially_copyable_v<T>, "Wire struct must be trivially copyable");
    if (data == nullptr || size < sizeof(T)) return false;
    std::memcpy(&out, data, sizeof(T));
    return true;
}

template <typename T>
inline bool WriteWireStruct(uint8_t* dst, size_t capacity, const T& value) {
    static_assert(std::is_trivially_copyable_v<T>, "Wire struct must be trivially copyable");
    if (dst == nullptr || capacity < sizeof(T)) return false;
    std::memcpy(dst, &value, sizeof(T));
    return true;
}

inline constexpr bool IsValidDiscoveryHeader(const DiscoveryHeader& h) {
    return h.magic == kDiscoveryMagic &&
           (h.type == static_cast<uint8_t>(DiscoveryType::Probe) ||
            h.type == static_cast<uint8_t>(DiscoveryType::Announce));
}

inline constexpr bool IsValidControlChunkHeader(const ControlChunkHeader& h) {
    return h.chunkCount > 0 && h.chunkIndex < h.chunkCount;
}

inline constexpr bool IsValidVideoFragmentHeader(const VideoFragmentHeader& h,
                                                 size_t maxFragmentPayload = kMaxVideoFragmentPayloadLan) {
    return h.streamId < kMaxStreams &&
           h.codec <= static_cast<uint8_t>(VideoCodec::AV1) &&
           h.fragmentCount > 0 &&
           h.fragmentIndex < h.fragmentCount &&
           h.frameSize > 0 &&
           maxFragmentPayload > 0 &&
           uint64_t(h.frameSize) <= uint64_t(h.fragmentCount) * uint64_t(maxFragmentPayload);
}

inline constexpr bool IsValidVideoParityHeader(const VideoParityHeader& h,
                                               size_t maxFragmentPayload = kMaxVideoFragmentPayloadLan) {
    return h.streamId < kMaxStreams &&
           h.fecGroupSize > 0 &&
           h.fragmentCount > 0 &&
           uint32_t(h.groupIndex) * uint32_t(h.fecGroupSize) < uint32_t(h.fragmentCount) &&
           h.lastFragmentSize > 0 &&
           h.lastFragmentSize <= maxFragmentPayload &&
           h.frameSize >= h.lastFragmentSize &&
           uint64_t(h.frameSize) <= uint64_t(h.fragmentCount) * uint64_t(maxFragmentPayload);
}

inline constexpr bool IsValidAudioPacketHeader(const AudioPacketHeader& h) {
    return h.stream <= static_cast<uint8_t>(AudioStream::MicToPcRedundancy) &&
           h.channels >= 1 && h.channels <= 2 &&
           h.frameSamples > 0;
}

// ---------------------------------------------------------------------------
// Control message types (JSON "type" field). Kept as strings for
// forward-compatibility; listed here so both sides agree on spelling.
// ---------------------------------------------------------------------------
namespace msg {
// headset -> PC
inline constexpr const char* kClientInfo = "client.info";           // device caps, display, codecs
inline constexpr const char* kControllerProfiles = "controller.profiles";
inline constexpr const char* kRequestSettings = "settings.get";
inline constexpr const char* kUpdateSettings = "settings.set";
inline constexpr const char* kStartDesktop = "desktop.start";
inline constexpr const char* kStopDesktop = "desktop.stop";
inline constexpr const char* kStartVr = "vr.start";                 // start or resume VR streaming
inline constexpr const char* kStopVr = "vr.stop";                   // pause it; the game keeps running
inline constexpr const char* kLaunchSteamVr = "vr.launchSteamVR";
// Closes SteamVR itself (not just the VR stream). The dock offers it once SteamVR is running
// and the desktop is up; before this the only way back was the PC.
inline constexpr const char* kStopSteamVr = "vr.stopSteamVR";
inline constexpr const char* kLaunchGame = "games.launch";
inline constexpr const char* kListGames = "games.list";
inline constexpr const char* kMouseButton = "input.mouseButton";
inline constexpr const char* kMouseWheel = "input.mouseWheel";
inline constexpr const char* kKey = "input.key";
inline constexpr const char* kText = "input.text";
inline constexpr const char* kPcKeyboard = "input.pcKeyboard";
// The headset's keyboard switches the input method of the window in front over.
inline constexpr const char* kImeToggle = "input.imeToggle";
inline constexpr const char* kGamepad = "input.gamepad";
inline constexpr const char* kRecenter = "vr.recenter";
inline constexpr const char* kStats = "stats.client";
// A chunk of the headset's own log (file_log.h), pushed over the control channel so a
// session leaves evidence next to streamer.log without adb. "run" names the headset app
// session it belongs to, "text" carries the lines, "final" closes that run's file.
inline constexpr const char* kHmdLog = "hmd.log";
// "shiftNs": move the VR frame timing, + = later. Or "slipNs": move it later by that much,
// spread over time (kVrPhaseSlipRate), for a PC whose server.info says "vrPhaseSlip".
inline constexpr const char* kVrPhase = "vr.phase";
// PC -> headset
inline constexpr const char* kServerInfo = "server.info";
inline constexpr const char* kSettings = "settings";
inline constexpr const char* kMonitors = "desktop.monitors";
inline constexpr const char* kGames = "games";
inline constexpr const char* kVrState = "vr.state";                 // idle / launching / running / error
inline constexpr const char* kStreamConfig = "stream.config";       // codec + resolution per stream
inline constexpr const char* kServerStats = "stats.server";
inline constexpr const char* kNotice = "notice";
inline constexpr const char* kLogControl = "log.control";  // PC -> headset: diagnostic log record gate + verbosity level
// Once a second while SteamVR takes poses: how long tracking packets waited on the PC before
// the driver picked one up for a frame. "waitNs" for most of them (the circular average over
// one vsync period), "lowNs" for the 2% that waited least (below 0: missed it), "periodNs".
// A headset may hold its poses back by up to that much less a margin, and sample them later.
inline constexpr const char* kVrPoseWait = "vr.poseWait";
// Whether the input method of the window in front is turning letters into another script:
// "mode" is native, alphanumeric or unknown, "lang" the layout's language (zh, ja, ko, or
// empty). Sent when it changes, while the headset may type.
inline constexpr const char* kImeState = "input.imeState";
}  // namespace msg

// Settings both ends can change and both ends show: the PC pushes its value, the headset
// applies it (and stops pushing its own), and the other way round. "Last change wins" -
// whoever touched a setting last owns it until the other side changes it too.
// The bitrate is deliberately not here: the headset's "follow the PC" (0) already covers it.
namespace synced {
inline constexpr const char* kCodec = "codec";
inline constexpr const char* kTenBit = "tenBit";
inline constexpr const char* kAdaptiveBitrate = "adaptiveBitrate";
inline constexpr const char* kDesktopFps = "desktopFps";
inline constexpr const char* kStreamProfile = "streamProfile";
inline constexpr const char* kGazeFoveation = "gazeFoveation";
inline constexpr const char* kFoveaSize = "foveaSize";
inline constexpr const char* kFoveaPeriphery = "foveaPeriphery";
inline constexpr const char* kStreamAudio = "streamAudio";
inline constexpr const char* kMicPassthrough = "micPassthrough";
inline constexpr const char* kMicNoiseSuppression = "micNoiseSuppression";
inline constexpr const char* kMicNoiseStrength = "micNoiseStrength";
inline constexpr const char* kMicVolume = "micVolume";
inline constexpr const char* kMicMonitor = "micMonitor";
// Registry of every settings key that may appear in a synced-settings payload.
// NOTE (R7 D-02): the PC (kSessionSyncedKeys in pc/streamer/src/settings.h) and the headset
// (kKeys in headset/app/src/main/cpp/app/app.cpp) keep their own local lists and do NOT
// consume kAll; kStreamProfile is intentionally listed here but excluded from both endpoint
// lists (A86: picture tier is not synced). When adding/removing a synced key, update this
// registry AND both endpoint lists together; tools/test-setting-sync.py pins the endpoint
// lists' contents.
inline constexpr const char* kAll[] = {
    kCodec,
    kTenBit,
    kAdaptiveBitrate,
    kDesktopFps,
    kStreamProfile,
    kGazeFoveation,
    kFoveaSize,
    kFoveaPeriphery,
    kStreamAudio,
    kMicPassthrough,
    kMicNoiseSuppression,
    kMicNoiseStrength,
    kMicVolume,
    kMicMonitor,
};
}  // namespace synced

// How fast the PC moves its VR frame timing for a "slipNs": 3% of the time that passes, so a
// whole frame at 120 Hz takes 280 ms and the game runs 3% slow for that long. The headset
// waits that out before it steers the timing again.
inline constexpr double kVrPhaseSlipRate = 0.03;

}  // namespace rc

