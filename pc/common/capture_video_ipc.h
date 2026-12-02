// Binary IPC protocol for the dedicated cross-desktop video capture pipe
// (\\.\pipe\<pipeName>.video) between RinCast Capture.exe (LocalSystem) and
// RinCast Streamer.exe (logged-in user).
//
// Physically isolated from the input pipe (\\.\pipe\<pipeName>) so DXGI frame
// waits and GPU copies can never stall mouse/keyboard SendInput.
#pragma once

#include <cstdint>

namespace rcs::ipc {

constexpr uint32_t kVideoIpcMagic = 0x52435643u;  // "RCVC"
constexpr uint32_t kOpVideoAuth = 1;
constexpr uint32_t kOpVideoInit = 2;
constexpr uint32_t kOpVideoCapture = 3;

constexpr uint32_t kCapResultNewFrame = 0;
constexpr uint32_t kCapResultNoChange = 1;
constexpr uint32_t kCapResultLost = 2;
constexpr uint32_t kCapResultError = 3;

constexpr uint32_t kVideoRingSlots = 2;
constexpr uint32_t kKeyedMutexTimeoutMs = 100;

#pragma pack(push, 1)
struct VideoAuthReq {
    uint32_t magic;
    uint32_t op;
    uint8_t nonce[16];
};

struct VideoAuthReply {
    uint32_t ok;
};

struct VideoInitReq {
    uint32_t magic;
    uint32_t op;
    int32_t adapterLuidHigh;
    uint32_t adapterLuidLow;
    uint32_t outWidth;
    uint32_t outHeight;
    int32_t monitorWidth;
    int32_t monitorHeight;
    int32_t rotation;
    char monitorId[64];  // null-terminated, e.g. "\\.\DISPLAY1"
};

struct VideoInitReply {
    uint32_t ok;
    uint64_t peerHandles[kVideoRingSlots];
};

struct VideoCaptureReq {
    uint32_t magic;
    uint32_t op;
    uint32_t timeoutMs;
};

struct VideoCaptureReply {
    uint32_t result;      // kCapResult*
    int32_t slot;         // 0 or 1 when NewFrame, else -1
    uint32_t hasDesktop;  // 0 or 1
    int32_t cursorX;
    int32_t cursorY;
};
#pragma pack(pop)

}  // namespace rcs::ipc
