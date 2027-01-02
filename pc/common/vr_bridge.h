// Shared-memory bridge between the RinCast Streamer and the VR producers that
// run inside other processes: the SteamVR driver (vrserver.exe) and the
// RinCast OpenXR runtime (inside the game).
//
//  Streamer  --(config, tracking, haptics ack)-->  shared memory  <--(frames, haptics)--  driver/runtime
//
// Frames travel through D3D11 shared textures (NT handles, keyed mutex) that
// the streamer creates and names; producers open them by name, render both
// eyes side by side, and mark the slot ready. Small scalar state uses a
// seqlock so neither side ever blocks the other.
//
// On Linux the producer is the RinCast Monado runtime (docs/LINUX.md): the same layout in POSIX
// shared memory, futex counters for the two events, and the frames as DMA-BUF images (passed
// over a Unix socket, not named in here).
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "win_compat.h"

#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#ifdef __linux__
#include <linux/futex.h>
#include <sys/syscall.h>
#endif
#include <time.h>
#include <unistd.h>

#include <climits>

// win_compat.h leaves these to <windows.h>; our fork's seqlock helpers and the producer's
// wait loop use them on every platform.
inline void SwitchToThread() { sched_yield(); }
inline LONG64 InterlockedCompareExchange64(volatile LONG64* p, LONG64 exchange, LONG64 comparand) {
    __atomic_compare_exchange_n(p, &comparand, exchange, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    return comparand;
}
#endif

namespace rcvr {

#ifdef _WIN32
inline constexpr wchar_t kSharedMemoryName[] = L"Local\\RinCastVRBridge.v1";
inline constexpr wchar_t kFrameReadyEventName[] = L"Local\\RinCastVRFrameReady.v1";
inline constexpr wchar_t kTrackingEventName[] = L"Local\\RinCastVRTracking.v1";

// Names the streamer hands a producer that is pointed at another bridge instance (tests, a
// second runtime). The defaults are the names every installed producer opens.
struct BridgeNames {
    const wchar_t* sharedMemory = kSharedMemoryName;
    const wchar_t* frameReady = kFrameReadyEventName;
    const wchar_t* trackingEvent = kTrackingEventName;
};
#else
inline constexpr char kSharedMemoryName[] = "/rincast-vr-bridge.v1";

// Unused on POSIX: the bridge always opens kSharedMemoryName.
struct BridgeNames {};
#endif
inline constexpr uint32_t kMagic = 0x42564352;  // 'RCVB'
// Bump whenever Shared layout changes. Streamer and SteamVR driver must be installed
// from the same build; a version mismatch is rejected by BridgeClient::Open().
// v9 = official main 2f7f39b; +1 = our fork extensions (playspace appended at 10).
inline constexpr uint32_t kVersion = 10;
inline constexpr int kFrameSlots = 3;
inline constexpr int kHapticsRing = 32;
inline constexpr int kBodyTrackers = 10;  // rc::kBodyTrackerCount
inline constexpr int kHandBones = 31;     // rc::kHandBoneCount

enum class ProducerKind : uint32_t { None = 0, SteamVR = 1, OpenXR = 2 };

enum SlotState : LONG { kSlotFree = 0, kSlotWriting = 1, kSlotReady = 2, kSlotReading = 3 };

#pragma pack(push, 8)

struct BridgePose {
    float orientation[4];  // x y z w
    float position[3];
    float linearVelocity[3];
    float angularVelocity[3];
};

struct BridgeController {
    uint32_t flags;     // rc::ControllerFlags
    uint32_t buttons;   // rc::ControllerButtons
    float trigger;
    float grip;
    float thumbstick[2];
    BridgePose pose;    // grip pose
    uint32_t aimValid;
    BridgePose aim;  // OpenXR aim pose, predicted at the same time as grip
};

struct BridgeBattery {
    float level;
    uint32_t flags;  // rc::BatteryFlags
};

struct TrackingSnapshot {
    uint64_t sequence;               // increments per update
    int64_t receivedPcNs;            // PC QPC ns when the sample arrived
    int64_t targetDisplayPcNs;       // predicted display time, PC clock
    uint64_t headsetTargetNs;        // headset clock; echoed back with the frame
    uint32_t flags;                  // rc::TrackingFlags
    uint32_t reserved;
    BridgePose hmd;
    BridgeController controllers[2];
    BridgeBattery battery[3];  // headset, left, right
};

struct BodySnapshot {
    int64_t receivedPcNs;            // PC QPC ns when the sample arrived
    uint32_t validMask;              // bit per rc::BodyTracker
    uint32_t reserved;
    BridgePose poses[kBodyTrackers];
};

struct HandSnapshot {
    int64_t receivedPcNs;            // PC QPC ns when the sample arrived
    BridgePose bones[kHandBones];
};

struct DisplayConfig {
    uint32_t eyeWidth;
    uint32_t eyeHeight;
    float refreshRate;
    float ipd;                       // meters
    float fovTan[2][4];              // per eye: left, right, up, down (positive tangents)
    LUID adapterLuid;
    char headsetModel[64];
    char headsetSerial[64];
    // What SteamVR is told to render per eye (its 100%), when that isn't eyeWidth x eyeHeight:
    // matching SteamVR's resolution, the stream follows what it renders instead. 0 = eyeWidth.
    uint32_t renderEyeWidth;
    uint32_t renderEyeHeight;
    uint32_t touchControllers;        // 0 = native headset controllers, 1 = Oculus Touch compatibility
    char controllerProfiles[2][256];  // active OpenXR interaction profiles reported by the headset
};

struct FrameSlot {
    volatile LONG state;             // SlotState
    uint32_t reserved;
    uint64_t frameIndex;
    uint64_t trackingSequence;       // tracking sample the frame was rendered with
    uint64_t headsetTargetNs;
    int64_t submitPcNs;
    BridgePose renderPose;
    float fovTan[2][4];
};

struct HapticEvent {
    uint32_t sequence;
    uint32_t hand;                   // 0 left, 1 right
    float durationS;
    float frequency;
    float amplitude;
};

// World-space playspace offset written by the streamer (Space Drag / Space Turn)
// and applied by the SteamVR driver to all tracked devices.
struct PlayspaceOffset {
    float offset[3];  // world-space translation in meters (+X right, +Y up, -Z forward)
    float yawRad;     // rotation around world +Y in radians (CCW viewed from +Y)
};

struct Shared {
    uint32_t magic;
    uint32_t version;

    // ---- written by the streamer ----
    volatile LONG64 streamerHeartbeatNs;   // QPC ns, updated ~10 Hz
    volatile LONG headsetConnected;        // a headset is connected and in (or entering) VR mode
    volatile LONG configGeneration;        // bumped whenever config / textures change
    volatile LONG64 configSeqlock;         // protects the full display/controller config
    DisplayConfig config;
    wchar_t textureNames[kFrameSlots][64];
    uint32_t textureWidth;                 // = 2 * eyeWidth
    uint32_t textureHeight;
    uint32_t textureFormat;                // DXGI_FORMAT
    volatile LONG64 vsyncEpochNs;          // the driver's vsyncs: this + k * period, steered to the headset's display
    volatile LONG recenterCount;

    volatile LONG64 trackingSeqlock;       // odd while writing
    TrackingSnapshot tracking;

    // ---- written by the producer ----
    volatile LONG producerKind;            // ProducerKind
    volatile LONG producerPid;
    volatile LONG64 producerHeartbeatNs;
    volatile LONG64 latestReadySlot;       // index | (frameIndex << 8), -1 = none
    FrameSlot slots[kFrameSlots];
    char applicationName[128];             // running VR app, for the UI

    volatile LONG hapticsWrite;            // producer increments after writing
    HapticEvent haptics[kHapticsRing];

    // ---- written by the streamer ----
    volatile LONG64 bodySeqlock;           // odd while writing
    BodySnapshot body;
    volatile LONG64 handSeqlock[2];        // odd while writing
    HandSnapshot hands[2];

    // ---- written by the producer ----
    volatile LONG renderedEyeWidth;        // what the app actually renders an eye at (SteamVR: with its
    volatile LONG renderedEyeHeight;       // resolution setting applied), 0 = no frame yet

    // ---- appended in v10 (our fork, written by the streamer) ----
    // v10 = official main 2f7f39b (v9) + our fork extensions. Kept ahead of the Linux-only
    // event counters below so sizeof(Shared) and every offset above stay identical on all
    // platforms the bridge builds for.
    volatile LONG64 playspaceSeqlock;      // odd while writing
    PlayspaceOffset playspace;
#ifndef _WIN32
    // Linux: the events, as counters a futex waits on (see Signal / WaitSignal below).
    volatile LONG frameSignal;             // producer increments per published frame
    volatile LONG trackingSignal;          // streamer increments per tracking sample
#endif
};

static_assert(kVersion == 10);
static_assert(kFrameSlots == 3);
static_assert(sizeof(BridgeController) == 132);
static_assert(sizeof(TrackingSnapshot) == 384);
static_assert(sizeof(DisplayConfig) == 708);
static_assert(sizeof(FrameSlot) == 128);
static_assert(sizeof(BodySnapshot) == 536);
static_assert(sizeof(HandSnapshot) == 1624);
static_assert(sizeof(PlayspaceOffset) == 16);
static_assert(sizeof(Shared) == 6568);
static_assert(offsetof(Shared, config) == 32);
static_assert(offsetof(Shared, textureNames) == 740);
static_assert(offsetof(Shared, trackingSeqlock) == 1152);
static_assert(offsetof(Shared, tracking) == 1160);
static_assert(offsetof(Shared, latestReadySlot) == 1560);
static_assert(offsetof(Shared, slots) == 1568);
static_assert(offsetof(Shared, applicationName) == 1952);
static_assert(offsetof(Shared, hapticsWrite) == 2080);
static_assert(offsetof(Shared, haptics) == 2084);
static_assert(offsetof(Shared, bodySeqlock) == 2728);
static_assert(offsetof(Shared, body) == 2736);
static_assert(offsetof(Shared, handSeqlock) == 3272);
static_assert(offsetof(Shared, hands) == 3288);
static_assert(offsetof(Shared, renderedEyeWidth) == 6536);
static_assert(offsetof(Shared, renderedEyeHeight) == 6540);
static_assert(offsetof(Shared, playspaceSeqlock) == 6544);
static_assert(offsetof(Shared, playspace) == 6552);

#pragma pack(pop)

// ---------------------------------------------------------------------------

// Writers are serialized by VrBridgeHost's mutex.
inline void WriteDisplayConfig(Shared* s, const DisplayConfig& config) {
    InterlockedIncrement64(&s->configSeqlock);
    MemoryBarrier();
    std::memcpy(&s->config, &config, sizeof(config));
    MemoryBarrier();
    InterlockedIncrement64(&s->configSeqlock);
}

inline bool ReadDisplayConfig(const Shared* s, DisplayConfig& config) {
    for (int attempt = 0; attempt < 64; ++attempt) {
        const LONG64 before = s->configSeqlock;
        if (before & 1) {
            YieldProcessor();
            continue;
        }
        MemoryBarrier();
        std::memcpy(&config, &s->config, sizeof(config));
        MemoryBarrier();
        if (before == s->configSeqlock) return true;
    }
    return false;
}

inline void WriteTracking(Shared* s, const TrackingSnapshot& snap) {
    InterlockedIncrement64(&s->trackingSeqlock);  // -> odd
    MemoryBarrier();
    std::memcpy(&s->tracking, &snap, sizeof(snap));
    MemoryBarrier();
    InterlockedIncrement64(&s->trackingSeqlock);  // -> even
}

inline LONG64 ReadSeqlockAcquire(const volatile LONG64* seq) {
    return InterlockedCompareExchange64(const_cast<volatile LONG64*>(seq), 0, 0);
}

inline bool ReadTracking(const Shared* s, TrackingSnapshot& out) {
    for (int attempt = 0; attempt < 64; attempt++) {
        const LONG64 before = ReadSeqlockAcquire(&s->trackingSeqlock);
        if (before & 1) {
            if (attempt < 32) YieldProcessor();
            else SwitchToThread();
            continue;
        }
        std::memcpy(&out, const_cast<const TrackingSnapshot*>(&s->tracking), sizeof(out));
        MemoryBarrier();
        if (ReadSeqlockAcquire(&s->trackingSeqlock) == before) return before != 0;
    }
    return false;
}

inline void WriteBody(Shared* s, const BodySnapshot& snap) {
    InterlockedIncrement64(&s->bodySeqlock);  // -> odd
    MemoryBarrier();
    std::memcpy(&s->body, &snap, sizeof(snap));
    MemoryBarrier();
    InterlockedIncrement64(&s->bodySeqlock);  // -> even
}

inline bool ReadBody(const Shared* s, BodySnapshot& out) {
    for (int attempt = 0; attempt < 64; attempt++) {
        const LONG64 before = ReadSeqlockAcquire(&s->bodySeqlock);
        if (before & 1) {
            if (attempt < 32) YieldProcessor();
            else SwitchToThread();
            continue;
        }
        std::memcpy(&out, const_cast<const BodySnapshot*>(&s->body), sizeof(out));
        MemoryBarrier();
        if (ReadSeqlockAcquire(&s->bodySeqlock) == before) return before != 0;
    }
    return false;
}

inline void WriteHand(Shared* s, int hand, const HandSnapshot& snap) {
    InterlockedIncrement64(&s->handSeqlock[hand]);  // -> odd
    MemoryBarrier();
    std::memcpy(&s->hands[hand], &snap, sizeof(snap));
    MemoryBarrier();
    InterlockedIncrement64(&s->handSeqlock[hand]);  // -> even
}

inline bool ReadHand(const Shared* s, int hand, HandSnapshot& out) {
    for (int attempt = 0; attempt < 64; attempt++) {
        const LONG64 before = ReadSeqlockAcquire(&s->handSeqlock[hand]);
        if (before & 1) {
            if (attempt < 32) YieldProcessor();
            else SwitchToThread();
            continue;
        }
        std::memcpy(&out, const_cast<const HandSnapshot*>(&s->hands[hand]), sizeof(out));
        MemoryBarrier();
        if (ReadSeqlockAcquire(&s->handSeqlock[hand]) == before) return before != 0;
    }
    return false;
}

inline void WritePlayspace(Shared* s, const PlayspaceOffset& in) {
    if (!s) return;
    InterlockedIncrement64(&s->playspaceSeqlock);  // odd: writer active
    MemoryBarrier();
    s->playspace = in;
    MemoryBarrier();
    InterlockedIncrement64(&s->playspaceSeqlock);  // even: consistent snapshot
}

// Reads the streamer's current playspace offset. Returns true with zero offset
// when never written yet (before == 0); returns false on torn read after retries
// so callers can retain the previous frame's value.
inline bool ReadPlayspace(const Shared* s, PlayspaceOffset& out) {
    if (!s) return false;
    for (int tries = 0; tries < 64; tries++) {
        const LONG64 before = ReadSeqlockAcquire(&s->playspaceSeqlock);
        if (before & 1) {
            YieldProcessor();
            continue;
        }
        if (before == 0) {
            out = {};
            return true;
        }
        std::memcpy(&out, const_cast<const PlayspaceOffset*>(&s->playspace), sizeof(out));
        MemoryBarrier();
        if (ReadSeqlockAcquire(&s->playspaceSeqlock) == before) return true;
    }
    return false;
}

#ifdef _WIN32
inline int64_t QpcNowNs() {
    static const int64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return int64_t(f.QuadPart);
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return (c.QuadPart / freq) * 1000000000LL + (c.QuadPart % freq) * 1000000000LL / freq;
}
#else
// CLOCK_MONOTONIC, as rc::NowNs on Linux: both sides of the bridge and the streamer agree.
inline int64_t QpcNowNs() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t(ts.tv_sec) * 1000000000LL + ts.tv_nsec;
}

#ifdef __linux__
// The bridge's events: a counter bumped and woken, waited on with a futex (shared between
// processes, so not FUTEX_PRIVATE).
inline void Signal(volatile LONG* counter) {
    __atomic_add_fetch(counter, 1, __ATOMIC_SEQ_CST);
    syscall(SYS_futex, const_cast<LONG*>(counter), FUTEX_WAKE, INT_MAX, nullptr, nullptr, 0);
}
// Waits until the counter moves on from `seen` or the timeout passes; returns the new value.
inline LONG WaitSignal(volatile LONG* counter, LONG seen, DWORD timeoutMs) {
    const LONG now = __atomic_load_n(counter, __ATOMIC_SEQ_CST);
    if (now != seen) return now;
    timespec ts{time_t(timeoutMs / 1000), long(timeoutMs % 1000) * 1000000L};
    syscall(SYS_futex, const_cast<LONG*>(counter), FUTEX_WAIT, seen, &ts, nullptr, 0);
    return __atomic_load_n(counter, __ATOMIC_SEQ_CST);
}
#else
// Without a futex (macOS, where no VR producer runs yet): the counter alone, polled.
inline void Signal(volatile LONG* counter) { __atomic_add_fetch(counter, 1, __ATOMIC_SEQ_CST); }
inline LONG WaitSignal(volatile LONG* counter, LONG seen, DWORD timeoutMs) {
    const int64_t end = QpcNowNs() + int64_t(timeoutMs) * 1000000;
    LONG now;
    while ((now = __atomic_load_n(counter, __ATOMIC_SEQ_CST)) == seen && QpcNowNs() < end) usleep(1000);
    return now;
}
#endif
#endif

#ifdef _WIN32
// What a keyed-mutex acquire actually did. IDXGIKeyedMutex::AcquireSync reports the wait
// result *as a win32 wait code in an HRESULT*, and WAIT_TIMEOUT (0x102) / WAIT_ABANDONED
// (0x80) both have SEVERITY_SUCCESS, so `FAILED(hr)` cannot tell the outcomes apart and
// `hr == S_OK` throws away the ones that still granted ownership. A bool return also made it
// impossible to tell "the peer is slow" from "the D3D device is gone", which is why the
// driver's sync-texture handling never surfaced 0x887A0005 (DXGI_ERROR_DEVICE_REMOVED).
enum class KeyedAcquire : uint32_t {
    Acquired = 0,   // we own the mutex now and MUST ReleaseSync it
    TimedOut = 1,   // we do not own it
    DeviceLost = 2, // we do not own it; the device is removed/hung/reset
    Error = 3,      // we do not own it; unexpected code, logged by the caller
    Abandoned = 4,  // we own it, but the shared surface is inconsistent and must be recreated
};

inline bool KeyedAcquireOwns(KeyedAcquire state) {
    return state == KeyedAcquire::Acquired || state == KeyedAcquire::Abandoned;
}

// Classifies an AcquireSync result and reports the raw HRESULT back through outHr.
// Note: there is no DXGI_ERROR_ABANDONED. WAIT_ABANDONED grants the mutex, and
// IDXGIKeyedMutex documents that the shared surface is then inconsistent: release
// the mutex and recreate the surface. Treating that result as a normal acquire
// copies or presents a frame whose contents are no longer defined.
inline KeyedAcquire ClassifyAcquire(HRESULT hr, HRESULT* outHr = nullptr) {
    if (outHr) *outHr = hr;
    // 0x80 = WAIT_ABANDONED; newer SDKs also define WAIT_ABANDONED_WRITE (0x82) and
    // WAIT_ABANDONED_EXECUTE (0x83) for the same inheritance. Named by value because
    // only WAIT_ABANDONED exists in every SDK this builds against.
    if (hr == S_OK) return KeyedAcquire::Acquired;
    if (static_cast<DWORD>(hr) >= 0x80u && static_cast<DWORD>(hr) <= 0x83u) return KeyedAcquire::Abandoned;
    switch (static_cast<DWORD>(hr)) {
        case WAIT_TIMEOUT:                                    // 0x00000102
        case static_cast<DWORD>(DXGI_ERROR_WAIT_TIMEOUT):     // 0x887A0027
            return KeyedAcquire::TimedOut;
        case static_cast<DWORD>(DXGI_ERROR_DEVICE_REMOVED):   // 0x887A0005
        case static_cast<DWORD>(DXGI_ERROR_DEVICE_HUNG):      // 0x887A0006
        case static_cast<DWORD>(DXGI_ERROR_DEVICE_RESET):     // 0x887A0007
            return KeyedAcquire::DeviceLost;
        default:
            return KeyedAcquire::Error;
    }
}

// Keyed-mutex acquire that also accepts ownership inherited from a crashed
// process (WAIT_ABANDONED and its WRITE/EXECUTE variants), which otherwise
// wedges the texture forever. Every state it reports as Acquired must be
// paired with a ReleaseSync, which is why callers keep the mutex in an RAII
// guard instead of a bare bool.
//
// One AcquireSync call. Its millisecond timeout is a wall-clock deadline only
// while this device is otherwise idle. On a multithread-protected device, a
// second thread doing heavy GPU work can make the call return long after the
// timeout; polling AcquireSync(0) does not fix that, and Sleep(1) between polls
// adds about one 15.6 ms timer tick after the mutex is released. Measured on
// this GPU with the mutex released after a short hold: one AcquireSync returned
// in 14.9 ms on average, while the poll loop returned in 30.7 ms. The streamer
// therefore keeps the encoder off the VR device for the acquire, and this
// function stays a single AcquireSync so a brief mutex hold wakes immediately.
template <typename KeyedMutex>
inline KeyedAcquire AcquireKeyedResult(KeyedMutex* mutex, DWORD timeoutMs, HRESULT* outHr) {
    if (!mutex) {
        if (outHr) *outHr = E_POINTER;
        return KeyedAcquire::Error;
    }
    return ClassifyAcquire(mutex->AcquireSync(0, timeoutMs), outHr);
}

template <typename KeyedMutex>
inline bool AcquireKeyed(KeyedMutex* mutex, DWORD timeoutMs) {
    const KeyedAcquire got = AcquireKeyedResult(mutex, timeoutMs, nullptr);
    if (got == KeyedAcquire::Abandoned) {
        // The bool API cannot ask the caller to recreate the surface. Give the mutex
        // back so the texture is not left locked, and report failure.
        if (mutex) mutex->ReleaseSync(0);
        return false;
    }
    return got == KeyedAcquire::Acquired;
}
#endif

// The reader finished with a slot. Only clear it if this reader still owns it:
// a texture rebuild or a newer producer may already have moved the slot on.
inline void ReleaseReadingSlot(volatile LONG* state) {
    if (state) InterlockedCompareExchange(state, kSlotFree, kSlotReading);
}

// Host side of the slot-leak contract (P1-2). A producer that dies mid-frame - or that is racing
// a configGeneration bump - leaves its slot in kSlotWriting, and three of those starve every later
// producer, because nothing else ever moves a Writing slot: CreateTextures resets slots only when
// the resolution or format changed, and a refresh-rate / IPD / FOV change bumps the generation
// without new textures. Both reclaim entries are CAS-only, so a producer that is in fact alive
// either wins the race (its own guard publishes or abandons the frame) or loses it and drops
// exactly that one frame; no slot can be freed twice and no Ready/Reading slot (the streamer's)
// is touched. Returns how many slots went back to kSlotFree.
inline int ReclaimWritingSlots(Shared* shared) {
    if (!shared) return 0;
    int reclaimed = 0;
    for (int i = 0; i < kFrameSlots; i++) {
        if (InterlockedCompareExchange(&shared->slots[i].state, kSlotFree, kSlotWriting) == kSlotWriting)
            reclaimed++;
    }
    return reclaimed;
}

// The grace-period form, for a producer that may still be running: only reclaim once its
// heartbeat has been quiet for heartbeatStaleNs. Compare ActiveProducerLocked's window in
// vr_bridge_host.cpp, which decides the same thing for the "who is producing" label.
// Note (R7 A-02): producerHeartbeatNs is a plain atomic heartbeat (writers use
// InterlockedExchange64), NOT a seqlock-protected field; ReadSeqlockAcquire here is just
// an aligned atomic load and does not imply the odd/even double-read protocol.
inline int ReclaimStaleWritingSlots(Shared* shared, int64_t heartbeatStaleNs) {
    if (!shared) return 0;
    if (QpcNowNs() - ReadSeqlockAcquire(&shared->producerHeartbeatNs) <= heartbeatStaleNs) return 0;
    return ReclaimWritingSlots(shared);
}

// Producer side helper: maps the bridge (returns nullptr if the streamer is
// not running).
class BridgeClient {
   public:
    ~BridgeClient() { Close(); }

#ifdef _WIN32
    bool Open(const BridgeNames& names = {}) {
        if (m_shared) return true;
        m_mapping = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, names.sharedMemory);
        if (!m_mapping) return false;
        m_shared = static_cast<Shared*>(MapViewOfFile(m_mapping, FILE_MAP_ALL_ACCESS, 0, 0, sizeof(Shared)));
        if (!m_shared || m_shared->magic != kMagic || m_shared->version != kVersion) {
            Close();
            return false;
        }
        m_frameReady = OpenEventW(EVENT_MODIFY_STATE | SYNCHRONIZE, FALSE, names.frameReady);
        m_trackingEvent = OpenEventW(SYNCHRONIZE, FALSE, names.trackingEvent);
        return true;
    }

    void Close() {
        if (m_shared) UnmapViewOfFile(m_shared);
        if (m_mapping) CloseHandle(m_mapping);
        if (m_frameReady) CloseHandle(m_frameReady);
        if (m_trackingEvent) CloseHandle(m_trackingEvent);
        m_shared = nullptr;
        m_mapping = m_frameReady = m_trackingEvent = nullptr;
    }

    Shared* shared() const { return m_shared; }

    bool StreamerAlive() const {
        return m_shared && QpcNowNs() - m_shared->streamerHeartbeatNs < 2'000'000'000LL;
    }

    void SignalFrame() {
        if (m_frameReady) SetEvent(m_frameReady);
    }

    // Waits for a new tracking sample (or timeout).
    void WaitTracking(DWORD timeoutMs) {
        if (m_trackingEvent) WaitForSingleObject(m_trackingEvent, timeoutMs);
    }
#else
    bool Open() {
        if (m_shared) return true;
        const int fd = shm_open(kSharedMemoryName, O_RDWR, 0);
        if (fd < 0) return false;
        void* p = mmap(nullptr, sizeof(Shared), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        close(fd);
        if (p == MAP_FAILED) return false;
        m_shared = static_cast<Shared*>(p);
        if (m_shared->magic != kMagic || m_shared->version != kVersion) {
            Close();
            return false;
        }
        m_trackingSeen = m_shared->trackingSignal;
        return true;
    }

    void Close() {
        if (m_shared) munmap(m_shared, sizeof(Shared));
        m_shared = nullptr;
    }

    Shared* shared() const { return m_shared; }

    bool StreamerAlive() const {
        return m_shared && QpcNowNs() - m_shared->streamerHeartbeatNs < 2'000'000'000LL;
    }

    void SignalFrame() {
        if (m_shared) Signal(&m_shared->frameSignal);
    }

    // Waits for a new tracking sample (or timeout).
    void WaitTracking(DWORD timeoutMs) {
        if (m_shared) m_trackingSeen = WaitSignal(&m_shared->trackingSignal, m_trackingSeen, timeoutMs);
    }
#endif

    // Claims a slot for writing: a free one, or the oldest ready one the
    // streamer hasn't picked up yet (newest frame wins). Returns -1 if all busy.
    int AcquireSlot() {
        if (!m_shared) return -1;
        for (int i = 0; i < kFrameSlots; i++) {
            if (InterlockedCompareExchange(&m_shared->slots[i].state, kSlotWriting, kSlotFree) == kSlotFree) return i;
        }
        int oldest = -1;
        uint64_t oldestIndex = ~0ull;
        for (int i = 0; i < kFrameSlots; i++) {
            if (m_shared->slots[i].state == kSlotReady && m_shared->slots[i].frameIndex < oldestIndex) {
                oldest = i;
                oldestIndex = m_shared->slots[i].frameIndex;
            }
        }
        if (oldest >= 0 &&
            InterlockedCompareExchange(&m_shared->slots[oldest].state, kSlotWriting, kSlotReady) == kSlotReady)
            return oldest;
        return -1;
    }

    // Slot hand-off is compare-exchange on purpose: Writing -> Ready only succeeds while this
    // producer still owns the slot. A streamer-side config change (CreateTextures, or the
    // reclaim in Configure) may have reset it to Free mid-frame, and an unconditional
    // exchange there would publish a half-written frame over a texture the streamer may
    // already be re-handing out. False = the frame was voided, nothing was signalled.
    bool PublishSlot(int slot) {
        if (!m_shared || slot < 0 || slot >= kFrameSlots) return false;
        const uint64_t frameIndex = m_shared->slots[slot].frameIndex;
        MemoryBarrier();
        if (InterlockedCompareExchange(&m_shared->slots[slot].state, kSlotReady, kSlotWriting) != kSlotWriting)
            return false;
        InterlockedExchange64(&m_shared->latestReadySlot,
                              LONG64(slot) | LONG64(frameIndex << 8));
        SignalFrame();
        return true;
    }

    // Give back a slot this producer still owns. CAS instead of exchange so a slot the
    // streamer already moved on (or the host reset together with new textures) is left
    // alone; false = we no longer owned it. Every Present() path must reach this or a
    // PublishSlot, otherwise kSlotWriting leaks and the producer eventually starves.
    bool AbandonSlot(int slot) {
        if (!m_shared || slot < 0 || slot >= kFrameSlots) return false;
        return InterlockedCompareExchange(&m_shared->slots[slot].state, kSlotFree, kSlotWriting) == kSlotWriting;
    }

    // Pacing to the encoder: whether the streamer still has to take the frame published in
    // `slot` as `frameIndex`. While a headset streams, the streamer takes a frame only when its
    // encoder is about to want one, so a producer that waits for this before starting its next
    // frame renders at the rate the encoder keeps up with, not frames that would be replaced.
    bool Untaken(int slot, uint64_t frameIndex) const {
        if (!m_shared || slot < 0 || slot >= kFrameSlots) return false;
        const volatile FrameSlot& fs = m_shared->slots[slot];
        return fs.state == kSlotReady && fs.frameIndex == frameIndex;
    }
    // Waits while Untaken, up to timeoutNs; false if it timed out.
    bool WaitTaken(int slot, uint64_t frameIndex, int64_t timeoutNs) const {
        const int64_t start = QpcNowNs();
        while (Untaken(slot, frameIndex)) {
            const int64_t waited = QpcNowNs() - start;
            if (waited > timeoutNs) return false;
            // Usually it's taken right away: spin briefly before giving up the CPU.
            if (waited < 500'000) {
                YieldProcessor();
            } else {
#ifdef _WIN32
                Sleep(1);
#else
                usleep(1000);
#endif
            }
        }
        return true;
    }
    // Whether holding the producer for the streamer makes sense: a headset streams from it.
    bool Streaming() const { return m_shared && m_shared->headsetConnected && StreamerAlive(); }

    void PushHaptic(uint32_t hand, float duration, float frequency, float amplitude) {
        if (!m_shared) return;
        const uint32_t index = uint32_t(InterlockedIncrement(&m_shared->hapticsWrite)) - 1u;
        HapticEvent& e = m_shared->haptics[index % uint32_t(kHapticsRing)];
        e.hand = hand;
        e.durationS = duration;
        e.frequency = frequency;
        e.amplitude = amplitude;
        MemoryBarrier();
        e.sequence = index + 1u;
    }

   private:
#ifdef _WIN32
    HANDLE m_mapping = nullptr;
    HANDLE m_frameReady = nullptr;
    HANDLE m_trackingEvent = nullptr;
#else
    LONG m_trackingSeen = 0;
#endif
    Shared* m_shared = nullptr;
};

}  // namespace rcvr
