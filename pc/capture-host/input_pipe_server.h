// CaptureHost input pipe server loop + shared helpers (P2-4 step 2).
// Extracted verbatim from pc/capture-host/main.cpp so the same code runs in the
// production CaptureHost and in the offline loopback test. The test injects fake hooks
// and never calls SendInput / TriggerSoftwareSas / SwitchThreadToInputDesktop.
#pragma once

#include <windows.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace rcs::capture_host {

constexpr uint32_t kIpcMagic = 0x52434348u;  // "RCCH"
constexpr uint32_t kOpSendInput = 1;
constexpr uint32_t kOpAuth = 2;
constexpr uint32_t kOpSendSas = 3;
constexpr uint32_t kMaxInputsPerBatch = 64;

#pragma pack(push, 1)
struct IpcHandshake {
    uint32_t magic;
    uint32_t op;
    uint8_t nonce[16];
};

struct IpcInputHeader {
    uint32_t magic;
    uint32_t op;
    uint64_t seq;
    uint32_t count;
};
#pragma pack(pop)

// Shared helpers (also used by the video pipe path in CaptureHost/main.cpp).
bool ParseHex16(const std::wstring& hex, uint8_t out[16]);
bool IsValidSidString(const std::wstring& s);
bool ConstantTimeEqual16(const uint8_t a[16], const uint8_t b[16]);
bool VerifyAuthenticode(const std::wstring& path);
bool PeerImageMatchesExpected(const std::filesystem::path& actualExe, const std::filesystem::path& expectedExe,
                              std::filesystem::path* outCanonicalActual = nullptr);
bool VerifyPeerProcess(HANDLE pipe, const std::filesystem::path& expectedExe, bool requireSignature,
                       ULONG* outClientPid = nullptr);
bool ReadExact(HANDLE pipe, void* buf, DWORD bytes);
bool WriteExact(HANDLE pipe, const void* buf, DWORD bytes);
HANDLE CreateRestrictedPipe(const std::wstring& fullPipeName, const std::wstring& userSid, DWORD maxInstances = 1,
                            bool firstInstance = false);

// Injectable side effects of the input pipe server. Production supplies the real
// SwitchThreadToInputDesktop / SendInput / TriggerSoftwareSas / VerifyPeerProcess; tests
// supply fakes so no input is sent, no SAS fires and no desktop is switched.
struct InputPipeServerHooks {
    std::function<bool(HANDLE, const std::filesystem::path&, bool, ULONG*)> verifyPeer;
    std::function<bool()> switchDesktop;
    std::function<UINT(UINT, const INPUT*, int)> sendInput;
    std::function<void()> sendSas;
};

// Runs the input pipe accept/authenticate/execute loop until `stop` becomes true.
// Mirrors the previous wmain loop: handshake with nonce, strictly increasing seq, SAS
// only when count==0, SendInput batches 1..64 with the switch-desktop retry, then
// FlushFileBuffers + DisconnectNamedPipe before accepting the next client.
void RunInputPipeServer(HANDLE pipe, const std::filesystem::path& expectedStreamer, bool requireSignature,
                        const uint8_t expectedNonce[16], const std::atomic<bool>& stop,
                        const InputPipeServerHooks& hooks);

}  // namespace rcs::capture_host
