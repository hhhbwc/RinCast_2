#include "input_pipe_server.h"

#include <sddl.h>
#include <softpub.h>
#include <wintrust.h>

#include <cstdio>
#include <cstring>
#include <vector>

namespace rcs::capture_host {

bool ParseHex16(const std::wstring& hex, uint8_t out[16]) {
    if (hex.size() != 32) return false;
    auto val = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
        if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
        return -1;
    };
    for (int i = 0; i < 16; ++i) {
        const int hi = val(hex[i * 2]);
        const int lo = val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = uint8_t((hi << 4) | lo);
    }
    return true;
}

bool IsValidSidString(const std::wstring& s) {
    if (s.size() < 4 || s.rfind(L"S-1-", 0) != 0) return false;
    PSID sid = nullptr;
    if (!ConvertStringSidToSidW(s.c_str(), &sid)) return false;
    LocalFree(sid);
    return true;
}

bool ConstantTimeEqual16(const uint8_t a[16], const uint8_t b[16]) {
    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) diff |= uint8_t(a[i] ^ b[i]);
    return diff == 0;
}

bool VerifyAuthenticode(const std::wstring& path) {
    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = path.c_str();
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &fileInfo;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    const LONG st = WinVerifyTrust(nullptr, &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &data);
    return st == ERROR_SUCCESS;
}

bool PeerImageMatchesExpected(const std::filesystem::path& actualExe, const std::filesystem::path& expectedExe,
                              std::filesystem::path* outCanonicalActual) {
    if (outCanonicalActual) outCanonicalActual->clear();
    if (actualExe.empty() || expectedExe.empty()) return false;
    std::error_code ecActual;
    std::error_code ecExpected;
    const std::filesystem::path actual = std::filesystem::canonical(actualExe, ecActual);
    const std::filesystem::path expected = std::filesystem::canonical(expectedExe, ecExpected);
    if (outCanonicalActual && !ecActual) *outCanonicalActual = actual;
    if (ecActual || ecExpected || actual.empty() || expected.empty()) return false;
    return _wcsicmp(actual.c_str(), expected.c_str()) == 0;
}

bool VerifyPeerProcess(HANDLE pipe, const std::filesystem::path& expectedExe, bool requireSignature,
                       ULONG* outClientPid) {
    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &clientPid) || clientPid == 0) {
        fwprintf(stderr, L"[WARN] CaptureHost: GetNamedPipeClientProcessId failed (err=%lu)\n", GetLastError());
        return false;
    }
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, clientPid);
    if (!proc) {
        fwprintf(stderr, L"[WARN] CaptureHost: OpenProcess(%lu) failed (err=%lu)\n", clientPid, GetLastError());
        return false;
    }
    wchar_t imgBuf[MAX_PATH * 2]{};
    DWORD imgLen = DWORD(std::size(imgBuf));
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, imgBuf, &imgLen);
    CloseHandle(proc);
    if (!ok || imgLen == 0) {
        fwprintf(stderr, L"[WARN] CaptureHost: QueryFullProcessImageNameW(%lu) failed (err=%lu)\n", clientPid,
                 GetLastError());
        return false;
    }
    std::filesystem::path actual;
    if (!PeerImageMatchesExpected(std::filesystem::path(imgBuf), expectedExe, &actual)) {
        fwprintf(stderr, L"[WARN] CaptureHost: rejected unexpected client pid=%lu image=%ls\n", clientPid,
                 actual.empty() ? imgBuf : actual.c_str());
        return false;
    }
    if (requireSignature && !VerifyAuthenticode(actual.wstring())) {
        fwprintf(stderr, L"[WARN] CaptureHost: rejected unsigned/untrusted client pid=%lu image=%ls\n", clientPid,
                 actual.c_str());
        return false;
    }
    if (outClientPid) *outClientPid = clientPid;
    return true;
}

bool ReadExact(HANDLE pipe, void* buf, DWORD bytes) {
    auto* p = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < bytes) {
        DWORD got = 0;
        if (!ReadFile(pipe, p + total, bytes - total, &got, nullptr) || got == 0) return false;
        total += got;
    }
    return true;
}

bool WriteExact(HANDLE pipe, const void* buf, DWORD bytes) {
    const auto* p = static_cast<const uint8_t*>(buf);
    DWORD total = 0;
    while (total < bytes) {
        DWORD put = 0;
        if (!WriteFile(pipe, p + total, bytes - total, &put, nullptr) || put == 0) return false;
        total += put;
    }
    return true;
}

HANDLE CreateRestrictedPipe(const std::wstring& fullPipeName, const std::wstring& userSid, DWORD maxInstances,
                            bool firstInstance) {
    // Allow ONLY SYSTEM (SY), Administrators (BA), and the specific logged-in user SID.
    // Explicit access bits 0x0012019B (READ_CONTROL|SYNCHRONIZE|FILE_READ_DATA|FILE_WRITE_DATA|
    // FILE_READ_EA|FILE_WRITE_EA|FILE_READ_ATTRIBUTES|FILE_WRITE_ATTRIBUTES) exclude
    // FILE_CREATE_PIPE_INSTANCE (0x4) so the user cannot squat additional pipe instances.
    const std::wstring sddl = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x0012019B;;;" + userSid + L")";
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        return INVALID_HANDLE_VALUE;
    }
    sa.lpSecurityDescriptor = sd;
    const DWORD openMode = PIPE_ACCESS_DUPLEX | (firstInstance ? FILE_FLAG_FIRST_PIPE_INSTANCE : 0u);
    HANDLE pipe = CreateNamedPipeW(
        fullPipeName.c_str(),
        openMode,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        maxInstances,
        8192,
        8192,
        0,
        &sa);
    LocalFree(sd);
    return pipe;
}

void RunInputPipeServer(HANDLE pipe, const std::filesystem::path& expectedStreamer, bool requireSignature,
                        const uint8_t expectedNonce[16], const std::atomic<bool>& stop,
                        const InputPipeServerHooks& hooks) {
    std::vector<INPUT> inputs;
    while (!stop.load(std::memory_order_relaxed)) {
        const BOOL connected = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (!connected || stop.load(std::memory_order_relaxed)) {
            DisconnectNamedPipe(pipe);
            continue;
        }

        if (hooks.verifyPeer(pipe, expectedStreamer, requireSignature, nullptr) &&
            !stop.load(std::memory_order_acquire)) {
            IpcHandshake hs{};
            if (ReadExact(pipe, &hs, sizeof(hs)) && hs.magic == kIpcMagic && hs.op == kOpAuth &&
                ConstantTimeEqual16(hs.nonce, expectedNonce)) {
                const uint32_t authOk = 1;
                if (WriteExact(pipe, &authOk, sizeof(authOk))) {
                    uint64_t lastSeq = 0;
                    while (!stop.load(std::memory_order_relaxed)) {
                        IpcInputHeader hdr{};
                        if (!ReadExact(pipe, &hdr, sizeof(hdr))) break;
                        if (hdr.magic != kIpcMagic) break;
                        if (hdr.op == kOpSendSas && hdr.count == 0) {
                            uint32_t reply = 0;
                            if (hdr.seq > lastSeq) {
                                lastSeq = hdr.seq;
                                hooks.sendSas();
                                reply = 1;
                            }
                            if (!WriteExact(pipe, &reply, sizeof(reply))) break;
                            continue;
                        }
                        if (hdr.op != kOpSendInput || hdr.count == 0 || hdr.count > kMaxInputsPerBatch) {
                            break;
                        }
                        inputs.resize(hdr.count);
                        if (!ReadExact(pipe, inputs.data(), DWORD(hdr.count * sizeof(INPUT)))) break;

                        uint32_t reply = 0;
                        if (hdr.seq > lastSeq) {
                            lastSeq = hdr.seq;
                            hooks.switchDesktop();
                            UINT sent = hooks.sendInput(hdr.count, inputs.data(), int(sizeof(INPUT)));
                            if (sent < hdr.count && hooks.switchDesktop()) {
                                sent += hooks.sendInput(hdr.count - sent, inputs.data() + sent, int(sizeof(INPUT)));
                            }
                            reply = uint32_t(sent);
                        }
                        if (!WriteExact(pipe, &reply, sizeof(reply))) break;
                    }
                }
            } else {
                fwprintf(stderr, L"[WARN] CaptureHost: client failed nonce handshake\n");
            }
        }

        if (!stop.load(std::memory_order_acquire)) FlushFileBuffers(pipe);
        DisconnectNamedPipe(pipe);
    }
}

}  // namespace rcs::capture_host
