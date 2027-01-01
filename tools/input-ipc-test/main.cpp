// Offline loopback test for the CaptureHost input pipe server (P2-4 step 2).
//
// Runs the real RunInputPipeServer over a real local Named Pipe with injected fake hooks:
// the hooks NEVER call SendInput, NEVER trigger Ctrl+Alt+Del, and NEVER switch the user's
// desktop. Only the handshake / framing / nonce / seq / batch validation / reconnect logic
// of the server is exercised, over the real pipe I/O helpers.
#include <windows.h>
#include <sddl.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

#include "input_pipe_server.h"

using namespace rcs::capture_host;

namespace {

int g_failures = 0;

void Check(bool condition, const char* what) {
    if (!condition) {
        ++g_failures;
        std::fprintf(stderr, "FAIL: %s\n", what);
    } else {
        std::printf("ok: %s\n", what);
    }
}

std::wstring CurrentUserSidString() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return {};
    DWORD needed = 0;
    GetTokenInformation(token, TokenUser, nullptr, 0, &needed);
    std::vector<uint8_t> buf(needed > 0 ? needed : 0);
    std::wstring sidText;
    if (needed > 0 && GetTokenInformation(token, TokenUser, buf.data(), needed, &needed)) {
        auto* tu = reinterpret_cast<TOKEN_USER*>(buf.data());
        LPWSTR s = nullptr;
        if (ConvertSidToStringSidW(tu->User.Sid, &s) && s) {
            sidText = s;
            LocalFree(s);
        }
    }
    CloseHandle(token);
    return sidText;
}

INPUT KeyInput(WORD vk, bool down) {
    INPUT in{};
    in.type = INPUT_KEYBOARD;
    in.ki.wVk = vk;
    in.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
    return in;
}

INPUT MouseMoveInput(LONG dx, LONG dy) {
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dwFlags = MOUSEEVENTF_MOVE;
    in.mi.dx = dx;
    in.mi.dy = dy;
    return in;
}

// Which hooks the fixture leaves empty, and what a present sendSas reports. Hooks are fixed when
// the server thread starts, so each degradation case below runs its own fixture.
struct HookConfig {
    bool sendSasReportsFailure = false;  // sendSas present, returns false ("Ctrl+Alt+Del not delivered")
    bool nullSendSas = false;            // sendSas left as an empty std::function
    bool nullSwitchDesktop = false;      // switchDesktop left as an empty std::function
    bool nullSendInput = false;          // sendInput left as an empty std::function
};

// Test double for the CaptureHost input pipe server + fake hooks. Every side effect is a
// counter/lambda; nothing reaches the real Win32 input queue or the secure desktop.
struct ServerFixture {
    std::wstring fullPipe;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    std::atomic<bool> stop{false};
    std::thread thread;
    uint8_t nonce[16]{};

    std::atomic<int> verifyCalls{0};
    std::atomic<int> switchCalls{0};
    std::atomic<int> sendCalls{0};
    std::atomic<int> sasCalls{0};
    std::atomic<int> totalInputs{0};

    // When >= 0, the first fake SendInput call of the next batch returns this count (to
    // exercise the server's partial-send + switch-desktop retry path).
    std::atomic<int> partialFirst{ -1 };
    int batchCalls = 0;
    std::vector<INPUT> lastInputs;

    bool Start(const std::wstring& shortName, const uint8_t nonceBytes[16], bool rejectPeer = false,
               const HookConfig& cfg = {}) {
        std::memcpy(nonce, nonceBytes, 16);
        fullPipe = L"\\\\.\\pipe\\" + shortName;
        const std::wstring sid = CurrentUserSidString();
        pipe = CreateRestrictedPipe(fullPipe, sid, 1, true);
        if (pipe == INVALID_HANDLE_VALUE) return false;
        InputPipeServerHooks hooks;
        hooks.verifyPeer = [this, rejectPeer](HANDLE h, const std::filesystem::path&, bool, ULONG* pid) {
            ++verifyCalls;
            if (rejectPeer) return false;
            ULONG clientPid = 0;
            if (!GetNamedPipeClientProcessId(h, &clientPid) || clientPid == 0) return false;
            if (clientPid != GetCurrentProcessId()) return false;
            if (pid) *pid = clientPid;
            return true;
        };
        if (!cfg.nullSwitchDesktop) {
            hooks.switchDesktop = [this] {
                ++switchCalls;
                return true;
            };
        }
        if (!cfg.nullSendInput) {
            hooks.sendInput = [this](UINT count, const INPUT* inputs, int cbSize) -> UINT {
                if (cbSize != int(sizeof(INPUT))) return 0;
                ++sendCalls;
                ++batchCalls;
                UINT ret = count;
                const int partial = partialFirst.load(std::memory_order_relaxed);
                if (partial >= 0 && batchCalls == 1) ret = std::min<UINT>(UINT(partial), count);
                if (inputs && count) {
                    lastInputs.assign(inputs, inputs + count);
                    totalInputs.fetch_add(int(count), std::memory_order_relaxed);
                }
                return ret;
            };
        }
        if (!cfg.nullSendSas) {
            hooks.sendSas = [this, cfg] {
                ++sasCalls;
                return !cfg.sendSasReportsFailure;
            };
        }
        thread = std::thread([this, hooks] {
            RunInputPipeServer(pipe, L"C:\\nonexistent\\RinCast Streamer.exe", false, nonce, stop, hooks);
        });
        return true;
    }

    HANDLE ConnectClient() {
        for (int i = 0; i < 400; ++i) {
            HANDLE h = CreateFileW(fullPipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                   SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (h != INVALID_HANDLE_VALUE) return h;
            if (GetLastError() == ERROR_PIPE_BUSY) WaitNamedPipeW(fullPipe.c_str(), 50);
            Sleep(2);
        }
        return INVALID_HANDLE_VALUE;
    }

    void Stop() {
        stop.store(true, std::memory_order_release);
        // Wake ConnectNamedPipe/ReadFile so the server loop can observe stop.
        for (int i = 0; i < 200; ++i) {
            HANDLE wake = CreateFileW(fullPipe.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                      SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (wake != INVALID_HANDLE_VALUE) {
                CloseHandle(wake);
                break;
            }
            // The server may already have observed `stop` and returned. It then leaves the instance
            // disconnected without re-arming ConnectNamedPipe, and a disconnected instance answers
            // CreateFileW with ERROR_PIPE_BUSY forever, so this loop would burn its whole budget
            // (~3.1 s per fixture: Sleep(2) really sleeps one 15.6 ms tick) waking a thread that is
            // already gone. Nothing is lost by stopping early: CancelIoEx below has nothing left to
            // cancel and join() returns at once.
            DWORD serverExitCode = 0;
            if (GetExitCodeThread(thread.native_handle(), &serverExitCode) && serverExitCode != STILL_ACTIVE) break;
            Sleep(2);
        }
        if (pipe != INVALID_HANDLE_VALUE) CancelIoEx(pipe, nullptr);
        if (thread.joinable()) thread.join();
        if (pipe != INVALID_HANDLE_VALUE) {
            CloseHandle(pipe);
            pipe = INVALID_HANDLE_VALUE;
        }
    }
};

bool SendHandshake(HANDLE h, uint32_t magic, uint32_t op, const uint8_t nonce[16], uint32_t* reply) {
    IpcHandshake hs{};
    hs.magic = magic;
    hs.op = op;
    std::memcpy(hs.nonce, nonce, 16);
    if (!WriteExact(h, &hs, sizeof(hs))) return false;
    return ReadExact(h, reply, sizeof(*reply));
}

bool SendInputBatch(HANDLE h, uint64_t seq, const std::vector<INPUT>& inputs, uint32_t* reply) {
    IpcInputHeader hdr{kIpcMagic, kOpSendInput, seq, uint32_t(inputs.size())};
    if (!WriteExact(h, &hdr, sizeof(hdr))) return false;
    if (!inputs.empty() && !WriteExact(h, inputs.data(), DWORD(inputs.size() * sizeof(INPUT)))) return false;
    return ReadExact(h, reply, sizeof(*reply));
}

bool SendSasRequest(HANDLE h, uint64_t seq, uint32_t* reply) {
    IpcInputHeader hdr{kIpcMagic, kOpSendSas, seq, 0};
    if (!WriteExact(h, &hdr, sizeof(hdr))) return false;
    return ReadExact(h, reply, sizeof(*reply));
}

bool SendRawHeader(HANDLE h, uint32_t magic, uint32_t op, uint64_t seq, uint32_t count) {
    IpcInputHeader hdr{magic, op, seq, count};
    return WriteExact(h, &hdr, sizeof(hdr));
}

// Server disconnects an invalid/failed client: a reply read must fail (broken pipe / EOF).
bool ExpectDisconnected(HANDLE h) {
    uint32_t reply = 0xDEADBEEF;
    return !ReadExact(h, &reply, sizeof(reply));
}

void TestMainScenario(ServerFixture& srv, const uint8_t nonce[16], const std::wstring& shortName) {
    // --- 1) Wrong nonce is rejected without touching hooks. ---
    {
        HANDLE c = srv.ConnectClient();
        Check(c != INVALID_HANDLE_VALUE, "client connects for wrong-nonce probe");
        if (c != INVALID_HANDLE_VALUE) {
            uint8_t badNonce[16];
            std::memcpy(badNonce, nonce, 16);
            badNonce[0] ^= 0xFF;
            uint32_t reply = 0;
            const bool got = SendHandshake(c, kIpcMagic, kOpAuth, badNonce, &reply);
            Check(!got, "wrong nonce receives no authOk");
            Check(ExpectDisconnected(c), "wrong nonce connection is closed by server");
            CloseHandle(c);
        }
        Check(srv.sendCalls.load() == 0 && srv.sasCalls.load() == 0, "wrong nonce executes no input or SAS");
    }

    // --- 2) Authenticated session: batching, duplicate seq, partial send retry, SAS. ---
    {
        HANDLE c = srv.ConnectClient();
        Check(c != INVALID_HANDLE_VALUE, "client connects for authenticated session");
        if (c == INVALID_HANDLE_VALUE) return;
        uint32_t reply = 0;
        Check(SendHandshake(c, kIpcMagic, kOpAuth, nonce, &reply) && reply == 1, "correct nonce -> authOk 1");

        // seq 1: 3 inputs -> reply 3, one switchDesktop + one SendInput call.
        const std::vector<INPUT> b1{KeyInput('A', true), KeyInput('B', true), MouseMoveInput(7, -3)};
        reply = 0;
        Check(SendInputBatch(c, 1, b1, &reply) && reply == 3, "batch of 3 -> reply 3");
        Check(srv.sendCalls.load() == 1 && srv.switchCalls.load() == 1, "batch of 3 -> one SendInput + one desktop switch");
        Check(srv.lastInputs.size() == b1.size() &&
                  std::memcmp(srv.lastInputs.data(), b1.data(), sizeof(INPUT) * b1.size()) == 0,
              "batch of 3 forwarded byte-for-byte");
        const int sendAfterB1 = srv.sendCalls.load();
        const int switchAfterB1 = srv.switchCalls.load();

        // Duplicate seq 1: not executed again, reply 0 and connection stays usable.
        const std::vector<INPUT> dup{KeyInput('C', true)};
        reply = 0;
        Check(SendInputBatch(c, 1, dup, &reply) && reply == 0, "duplicate seq -> reply 0");
        Check(srv.sendCalls.load() == sendAfterB1 && srv.switchCalls.load() == switchAfterB1,
              "duplicate seq is not executed");

        // Partial send: first call returns 2 of 3, server switches desktop again and sends 1.
        srv.batchCalls = 0;
        srv.partialFirst.store(2, std::memory_order_relaxed);
        const std::vector<INPUT> b2{KeyInput('C', true), KeyInput('D', true), KeyInput('E', true)};
        reply = 0;
        Check(SendInputBatch(c, 2, b2, &reply) && reply == 3, "partial send retried -> reply 3");
        Check(srv.sendCalls.load() == sendAfterB1 + 2, "partial send calls SendInput twice");
        Check(srv.switchCalls.load() == switchAfterB1 + 2, "partial send switches desktop again before retry");
        srv.partialFirst.store(-1, std::memory_order_relaxed);

        // Max batch: 64 inputs accepted.
        std::vector<INPUT> b64;
        b64.reserve(64);
        for (int i = 0; i < 64; ++i) b64.push_back(KeyInput(WORD('A' + (i % 26)), (i % 2) == 0));
        reply = 0;
        Check(SendInputBatch(c, 3, b64, &reply) && reply == 64, "64-input batch accepted -> reply 64");

        // SAS seq 4: reply 1 and exactly one fake SAS; duplicate seq 4 -> reply 0, still one.
        reply = 0;
        Check(SendSasRequest(c, 4, &reply) && reply == 1, "Ctrl+Alt+Del request -> reply 1");
        Check(srv.sasCalls.load() == 1, "Ctrl+Alt+Del invokes fake SAS once");
        reply = 0;
        Check(SendSasRequest(c, 4, &reply) && reply == 0, "duplicate Ctrl+Alt+Del seq -> reply 0");
        Check(srv.sasCalls.load() == 1, "duplicate Ctrl+Alt+Del does not fire again");

        // seq 5 after SAS still accepted.
        const std::vector<INPUT> b5{KeyInput('F', true)};
        reply = 0;
        Check(SendInputBatch(c, 5, b5, &reply) && reply == 1, "input after SAS seq accepted -> reply 1");
        CloseHandle(c);
    }

    // --- 3) Invalid count disconnects, and the server accepts the next client. ---
    {
        HANDLE c = srv.ConnectClient();
        Check(c != INVALID_HANDLE_VALUE, "client connects for invalid-count probe");
        if (c != INVALID_HANDLE_VALUE) {
            uint32_t reply = 0;
            Check(SendHandshake(c, kIpcMagic, kOpAuth, nonce, &reply) && reply == 1, "second client authOk");
            Check(SendRawHeader(c, kIpcMagic, kOpSendInput, 1, 0), "count=0 header sent");
            Check(ExpectDisconnected(c), "count=0 disconnects client");
            CloseHandle(c);
        }
        c = srv.ConnectClient();
        Check(c != INVALID_HANDLE_VALUE, "server accepts client after count=0 disconnect");
        if (c != INVALID_HANDLE_VALUE) {
            uint32_t reply = 0;
            Check(SendHandshake(c, kIpcMagic, kOpAuth, nonce, &reply) && reply == 1, "reconnected client authOk");
            const std::vector<INPUT> one{KeyInput('G', true)};
            reply = 0;
            Check(SendInputBatch(c, 1, one, &reply) && reply == 1, "reconnected client input works (seq resets)");
            Check(SendRawHeader(c, kIpcMagic, kOpSendInput, 2, kMaxInputsPerBatch + 1), "count=65 header sent");
            Check(ExpectDisconnected(c), "count>64 disconnects client");
            CloseHandle(c);
        }
        c = srv.ConnectClient();
        Check(c != INVALID_HANDLE_VALUE, "server accepts client after count=65 disconnect");
        if (c != INVALID_HANDLE_VALUE) {
            uint32_t reply = 0;
            Check(SendHandshake(c, kIpcMagic, kOpAuth, nonce, &reply) && reply == 1, "third client authOk");
            Check(SendRawHeader(c, kIpcMagic + 1, kOpSendInput, 1, 1), "bad magic header sent");
            Check(ExpectDisconnected(c), "bad magic disconnects client");
            CloseHandle(c);
        }
        (void)shortName;
    }
}


// P2-25 + P2-5: a hook that honestly reports failure, and a hook that is absent altogether, must
// both come back as `reply == 0` on a pipe that keeps serving. Two regressions are locked here:
//   * CaptureHost used to answer `reply = 1` whenever SendSAS merely returned, even though SendSAS
//     is a documented no-op unless SoftwareSASGeneration allows the calling context - the Streamer
//     then logged a Ctrl+Alt+Del that never reached the user.
//   * RunInputPipeServer used to call every hook unguarded, and an empty std::function throws
//     std::bad_function_call out of a SYSTEM process, where nothing catches it.
void TestHookDegradation(const uint8_t nonce[16], const std::wstring& prefix) {
    const std::vector<INPUT> two{KeyInput('J', true), KeyInput('J', false)};

    // --- 1) sendSas present but returns false -> reply 0, connection stays usable. ---
    {
        ServerFixture srv;
        HookConfig cfg;
        cfg.sendSasReportsFailure = true;
        Check(srv.Start(prefix + L"-sasfalse", nonce, /*rejectPeer=*/false, cfg), "sendSas=false server started");
        if (srv.pipe != INVALID_HANDLE_VALUE) {
            HANDLE c = srv.ConnectClient();
            Check(c != INVALID_HANDLE_VALUE, "client connects to sendSas=false server");
            if (c != INVALID_HANDLE_VALUE) {
                uint32_t reply = 0xDEADBEEF;
                Check(SendHandshake(c, kIpcMagic, kOpAuth, nonce, &reply) && reply == 1, "sendSas=false authOk");
                reply = 0xDEADBEEF;
                Check(SendSasRequest(c, 1, &reply) && reply == 0,
                      "sendSas returning false -> reply 0 (Ctrl+Alt+Del reported as NOT delivered)");
                Check(srv.sasCalls.load() == 1, "sendSas hook was really consulted once");
                reply = 0xDEADBEEF;
                Check(SendInputBatch(c, 2, two, &reply) && reply == 2,
                      "pipe stays usable after an honest SAS failure");
                CloseHandle(c);
            }
            srv.Stop();
        }
    }

    // --- 2) sendSas absent -> reply 0, loop keeps running, no std::bad_function_call. ---
    {
        ServerFixture srv;
        HookConfig cfg;
        cfg.nullSendSas = true;
        Check(srv.Start(prefix + L"-nullsas", nonce, /*rejectPeer=*/false, cfg), "null-sendSas server started");
        if (srv.pipe != INVALID_HANDLE_VALUE) {
            HANDLE c = srv.ConnectClient();
            Check(c != INVALID_HANDLE_VALUE, "client connects to null-sendSas server");
            if (c != INVALID_HANDLE_VALUE) {
                uint32_t reply = 0xDEADBEEF;
                Check(SendHandshake(c, kIpcMagic, kOpAuth, nonce, &reply) && reply == 1, "null-sendSas authOk");
                reply = 0xDEADBEEF;
                Check(SendSasRequest(c, 1, &reply) && reply == 0, "null sendSas -> reply 0, no throw");
                Check(srv.sasCalls.load() == 0, "null sendSas invokes nothing");
                // The whole point of the guard: the server loop must still be alive, so a following
                // request on the SAME connection must still be answered. Reaching this line at all
                // also proves the process did not abort.
                reply = 0xDEADBEEF;
                Check(SendInputBatch(c, 2, two, &reply) && reply == 2, "server loop survives a null sendSas");
                Check(srv.sendCalls.load() == 1, "input after the null SAS really executed");
                CloseHandle(c);
            }
            srv.Stop();
        }
    }

    // --- 3a) switchDesktop absent, sendInput present: no throw, batch still delivered. ---
    // The guard skips only the missing hook, so the honest reply here is the input count, not 0;
    // asserting 0 would assert something RunInputPipeServer does not do. Case 3c is the one where a
    // missing switchDesktop does produce reply 0 (nothing can be delivered either).
    {
        ServerFixture srv;
        HookConfig cfg;
        cfg.nullSwitchDesktop = true;
        Check(srv.Start(prefix + L"-nullswitch", nonce, /*rejectPeer=*/false, cfg), "null-switchDesktop server started");
        if (srv.pipe != INVALID_HANDLE_VALUE) {
            HANDLE c = srv.ConnectClient();
            Check(c != INVALID_HANDLE_VALUE, "client connects to null-switchDesktop server");
            if (c != INVALID_HANDLE_VALUE) {
                uint32_t reply = 0xDEADBEEF;
                Check(SendHandshake(c, kIpcMagic, kOpAuth, nonce, &reply) && reply == 1, "null-switchDesktop authOk");
                reply = 0xDEADBEEF;
                Check(SendInputBatch(c, 1, two, &reply) && reply == 2,
                      "null switchDesktop -> no throw, batch still delivered (reply 2)");
                Check(srv.switchCalls.load() == 0, "null switchDesktop is never called");
                reply = 0xDEADBEEF;
                Check(SendSasRequest(c, 2, &reply) && reply == 1, "null-switchDesktop server still answers SAS");
                CloseHandle(c);
            }
            srv.Stop();
        }
    }

    // --- 3b) sendInput absent, switchDesktop present -> reply 0, no throw. ---
    {
        ServerFixture srv;
        HookConfig cfg;
        cfg.nullSendInput = true;
        Check(srv.Start(prefix + L"-nullsend", nonce, /*rejectPeer=*/false, cfg), "null-sendInput server started");
        if (srv.pipe != INVALID_HANDLE_VALUE) {
            HANDLE c = srv.ConnectClient();
            Check(c != INVALID_HANDLE_VALUE, "client connects to null-sendInput server");
            if (c != INVALID_HANDLE_VALUE) {
                uint32_t reply = 0xDEADBEEF;
                Check(SendHandshake(c, kIpcMagic, kOpAuth, nonce, &reply) && reply == 1, "null-sendInput authOk");
                reply = 0xDEADBEEF;
                Check(SendInputBatch(c, 1, two, &reply) && reply == 0, "null sendInput -> reply 0, no throw");
                Check(srv.sendCalls.load() == 0, "null sendInput invokes nothing");
                Check(srv.switchCalls.load() >= 1, "switchDesktop still attempted around the missing sendInput");
                reply = 0xDEADBEEF;
                Check(SendSasRequest(c, 2, &reply) && reply == 1, "null-sendInput server still answers SAS");
                CloseHandle(c);
            }
            srv.Stop();
        }
    }

    // --- 3c) switchDesktop AND sendInput absent -> reply 0, no throw, loop alive. ---
    {
        ServerFixture srv;
        HookConfig cfg;
        cfg.nullSwitchDesktop = true;
        cfg.nullSendInput = true;
        Check(srv.Start(prefix + L"-nullboth", nonce, /*rejectPeer=*/false, cfg), "null-both server started");
        if (srv.pipe != INVALID_HANDLE_VALUE) {
            HANDLE c = srv.ConnectClient();
            Check(c != INVALID_HANDLE_VALUE, "client connects to null-both server");
            if (c != INVALID_HANDLE_VALUE) {
                uint32_t reply = 0xDEADBEEF;
                Check(SendHandshake(c, kIpcMagic, kOpAuth, nonce, &reply) && reply == 1, "null-both authOk");
                reply = 0xDEADBEEF;
                Check(SendInputBatch(c, 1, two, &reply) && reply == 0,
                      "null switchDesktop + null sendInput -> reply 0, no throw");
                Check(srv.switchCalls.load() == 0 && srv.sendCalls.load() == 0, "neither absent hook is called");
                reply = 0xDEADBEEF;
                Check(SendSasRequest(c, 2, &reply) && reply == 1, "null-both server still answers SAS (loop alive)");
                CloseHandle(c);
            }
            srv.Stop();
        }
    }
}

}  // namespace

int main() {
    // Watchdog: never let a broken server loop hang the offline gate.
    std::atomic<bool> finished{false};
    std::thread watchdog([&finished] {
        for (int i = 0; i < 300 && !finished.load(std::memory_order_relaxed); ++i) Sleep(100);
        if (!finished.load(std::memory_order_relaxed)) {
            std::fprintf(stderr, "FAIL: rincast-input-ipc-test watchdog timeout\n");
            std::_Exit(2);
        }
    });
    watchdog.detach();

    uint8_t nonce[16];
    for (int i = 0; i < 16; ++i) nonce[i] = uint8_t(0x40 + i * 7);
    const std::wstring shortName =
        L"RinCastInputIpcTest-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64());

    ServerFixture srv;
    Check(srv.Start(shortName, nonce), "restricted input pipe created and server thread started");
    if (srv.pipe != INVALID_HANDLE_VALUE) {
        TestMainScenario(srv, nonce, shortName);
        srv.Stop();
    }

    // Second fixture: rejectPeer=true, so verifyPeer returns false and no handshake is read.
    {
        ServerFixture rej;
        Check(rej.Start(shortName + L"-rej", nonce, /*rejectPeer=*/true), "reject-peer server started");
        if (rej.pipe != INVALID_HANDLE_VALUE) {
            HANDLE c = rej.ConnectClient();
            Check(c != INVALID_HANDLE_VALUE, "client connects to reject-peer server");
            if (c != INVALID_HANDLE_VALUE) {
                IpcHandshake hs{};
                hs.magic = kIpcMagic;
                hs.op = kOpAuth;
                std::memcpy(hs.nonce, nonce, 16);
                const bool wrote = WriteExact(c, &hs, sizeof(hs));
                uint32_t reply = 0;
                Check(!wrote || !ReadExact(c, &reply, sizeof(reply)), "verifyPeer=false -> no auth reply");
                Check(ExpectDisconnected(c), "verifyPeer=false -> connection closed");
                CloseHandle(c);
            }
            Check(rej.verifyCalls.load() == 1 && rej.sendCalls.load() == 0 && rej.sasCalls.load() == 0,
                  "verifyPeer=false executes no input or SAS");
            rej.Stop();
        }
    }

    // Peer image matching must fail closed on empty or uncanonicalizable paths (never match L"" == L"").
    {
        wchar_t selfBuf[MAX_PATH * 2]{};
        const DWORD selfLen = GetModuleFileNameW(nullptr, selfBuf, DWORD(std::size(selfBuf)));
        const std::filesystem::path selfPath = selfLen > 0 ? std::filesystem::path(selfBuf) : std::filesystem::path{};
        std::filesystem::path canonicalActual;
        Check(!PeerImageMatchesExpected({}, {}, &canonicalActual), "PeerImageMatchesExpected rejects empty == empty");
        Check(!PeerImageMatchesExpected({}, selfPath, &canonicalActual), "PeerImageMatchesExpected rejects empty actual");
        Check(!PeerImageMatchesExpected(selfPath, {}, &canonicalActual), "PeerImageMatchesExpected rejects empty expected");
        const std::filesystem::path badPathA(L"C:\\bad|path\\RinCast.exe");
        const std::filesystem::path badPathB(L"C:\\bad|path\\Other.exe");
        Check(!PeerImageMatchesExpected(badPathA, badPathA, &canonicalActual),
              "PeerImageMatchesExpected fails closed on invalid path syntax");
        Check(!PeerImageMatchesExpected(badPathA, badPathB, &canonicalActual),
              "PeerImageMatchesExpected rejects distinct invalid paths");
        if (!selfPath.empty()) {
            std::wstring upperSelf = selfPath.wstring();
            for (wchar_t& ch : upperSelf) {
                if (ch >= L'a' && ch <= L'z') ch = wchar_t(ch - L'a' + L'A');
            }
            Check(PeerImageMatchesExpected(selfPath, std::filesystem::path(upperSelf), &canonicalActual) &&
                      !canonicalActual.empty(),
                  "PeerImageMatchesExpected accepts case-insensitive match for valid exe");
            const std::filesystem::path dotPath = selfPath.parent_path() / L"." / selfPath.filename();
            Check(PeerImageMatchesExpected(dotPath, selfPath, &canonicalActual),
                  "PeerImageMatchesExpected canonicalizes dot segments");
            Check(!PeerImageMatchesExpected(selfPath, selfPath.parent_path() / L"Other.exe", &canonicalActual),
                  "PeerImageMatchesExpected rejects different exe in same dir");
        }
    }

    // P2-25 + P2-5: hook degradation. Own fixtures, own loopback pipe names.
    TestHookDegradation(nonce, shortName);

    finished.store(true, std::memory_order_relaxed);
    std::printf("rincast-input-ipc-test: %s (%d failures)\n", g_failures ? "FAILED" : "PASSED", g_failures);
    return g_failures ? 1 : 0;
}
