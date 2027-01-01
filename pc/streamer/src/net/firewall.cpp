#include "firewall.h"

#include <netfw.h>
#include <netlistmgr.h>
#include <windows.h>
#include <wrl/client.h>

#include <algorithm>
#include <cctype>
#include <map>
#include <stdexcept>
#include <vector>

#include "../util.h"
#include "rc/protocol.h"
#include "rc/socket.h"

using Microsoft::WRL::ComPtr;

namespace rcs::firewall {

namespace {

constexpr wchar_t kUsbRule[] = L"RinCast Streamer (USB cable)";

std::string Narrow(const wchar_t* w) {
    if (!w || !*w) return {};
    return rcs::Narrow(std::wstring(w));
}

std::string Lower(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// The installer's rules can carry %USERPROFILE%-style expansions or \\?\ prefixes; a raw
// string compare against the running exe's path misjudges both, so both sides are expanded
// and made absolute before they are compared (r33 P2: firewall.cpp:266-267).
std::wstring NormalizeExePath(const wchar_t* path) {
    if (!path || !*path) return {};
    std::wstring p = path;
    wchar_t buf[4096];
    const DWORD n = ExpandEnvironmentStringsW(p.c_str(), buf, 4096);
    if (n > 0 && n <= 4096) p = buf;
    if (p.rfind(L"\\\\?\\", 0) == 0) p = p.substr(4);
    const DWORD f = GetFullPathNameW(p.c_str(), 4096, buf, nullptr);
    if (f > 0 && f < 4096) p = buf;
    return p;
}

// The category of the network each connected adapter is on, by adapter GUID ("{...}", lower case).
std::map<std::string, NLM_NETWORK_CATEGORY> NetworkCategories() {
    std::map<std::string, NLM_NETWORK_CATEGORY> out;
    ComPtr<INetworkListManager> nlm;
    ComPtr<IEnumNetworkConnections> connections;
    if (FAILED(CoCreateInstance(CLSID_NetworkListManager, nullptr, CLSCTX_ALL, IID_PPV_ARGS(&nlm))) ||
        FAILED(nlm->GetNetworkConnections(&connections)))
        return out;
    ComPtr<INetworkConnection> c;
    while (connections->Next(1, &c, nullptr) == S_OK) {
        GUID adapter{};
        ComPtr<INetwork> network;
        NLM_NETWORK_CATEGORY category = NLM_NETWORK_CATEGORY_PUBLIC;
        if (SUCCEEDED(c->GetAdapterId(&adapter)) && SUCCEEDED(c->GetNetwork(&network)) &&
            SUCCEEDED(network->GetCategory(&category))) {
            wchar_t id[64];
            StringFromGUID2(adapter, id, 64);
            out[Lower(Narrow(id))] = category;
        }
        c.Reset();
    }
    return out;
}

// The interfaces a rule is limited to, or none for a rule that applies to all of them.
std::vector<std::string> RuleInterfaces(INetFwRule* rule) {
    std::vector<std::string> out;
    if (!rule) return out;
    VARIANT v;
    VariantInit(&v);
    // A failed read means "no adapter scope known": clear the variant and report no scope,
    // which the caller treats conservatively rather than as a wildcard.
    if (FAILED(rule->get_Interfaces(&v))) {
        VariantClear(&v);
        return out;
    }
    if ((v.vt & VT_ARRAY) && v.parray && v.parray->cDims == 1) {
        const VARTYPE elemType = v.vt & VT_TYPEMASK;
        if (elemType == VT_VARIANT) {
            VARIANT* items = nullptr;
            if (SUCCEEDED(SafeArrayAccessData(v.parray, reinterpret_cast<void**>(&items))) && items) {
                for (ULONG i = 0; i < v.parray->rgsabound[0].cElements; i++)
                    if (items[i].vt == VT_BSTR && items[i].bstrVal) out.push_back(Narrow(items[i].bstrVal));
                SafeArrayUnaccessData(v.parray);
            }
        } else if (elemType == VT_BSTR) {
            BSTR* items = nullptr;
            if (SUCCEEDED(SafeArrayAccessData(v.parray, reinterpret_cast<void**>(&items))) && items) {
                for (ULONG i = 0; i < v.parray->rgsabound[0].cElements; i++)
                    if (items[i]) out.push_back(Narrow(items[i]));
                SafeArrayUnaccessData(v.parray);
            }
        }
    }
    VariantClear(&v);
    return out;
}

// Split a comma-delimited firewall property into trimmed lower-case tokens. The whole
// whitespace class is trimmed (r33 P2: "38710\r" used to survive as a token and match nothing).
std::vector<std::string> SplitRuleList(const wchar_t* raw) {
    std::vector<std::string> out;
    if (!raw || !*raw) return out;
    const auto ws = [](wchar_t c) { return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n' || c == L'\v' || c == L'\f'; };
    std::wstring cur;
    for (const wchar_t* p = raw; ; ++p) {
        if (*p == L',' || *p == L'\0') {
            // Trim leading/trailing whitespace before lower-casing.
            size_t a = 0, b = cur.size();
            while (a < b && ws(cur[a])) ++a;
            while (b > a && ws(cur[b - 1])) --b;
            const auto token = Lower(Narrow(cur.substr(a, b - a).c_str()));
            if (!token.empty()) out.push_back(token);
            cur.clear();
            if (!*p) break;
        } else {
            cur += *p;
        }
    }
    return out;
}

bool DigitsOnly(const std::string& s) {
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isdigit(c) != 0; });
}

std::string TrimSpaces(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// A single port or an inclusive "lo-hi" range; anything unparseable does not match.
bool PortTokenCovers(const std::string& token, uint16_t port) {
    auto dash = token.find('-');
    long lo = 0, hi = 0;
    try {
        if (dash == std::string::npos) {
            const std::string a = TrimSpaces(token);
            if (!DigitsOnly(a)) return false;
            lo = hi = std::stol(a);
        } else {
            // COM may return "38710 - 38711": blanks around the dash are tolerated.
            const std::string a = TrimSpaces(token.substr(0, dash)), b = TrimSpaces(token.substr(dash + 1));
            if (!DigitsOnly(a) || !DigitsOnly(b)) return false;
            lo = std::stol(a);
            hi = std::stol(b);
        }
    } catch (const std::exception&) {
        return false;
    }
    // "0-65535" is how netsh spells Any: full coverage, like the wildcard tokens above.
    if (lo == 0 && hi == 65535) return true;
    // Any other window must be sane: an out-of-range or reversed pair is never a match
    // (no fail-open on garbage).
    if (lo < 1 || hi > 65535 || lo > hi) return false;
    return port >= lo && port <= hi;
}

// Does this rule's local-port list cover one specific streamer UDP socket?
bool PortListCovers(const std::vector<std::string>& ports, uint16_t port) {
    if (ports.empty()) return true;
    for (const auto& p : ports) {
        if (p == "any" || p == "*" || p == "all") return true;
        if (PortTokenCovers(p, port)) return true;
    }
    return false;
}

// Does this rule's remote-address list expose the streamer to LAN headsets? A scoped
// single address does not count as open. COM itself only has "LocalSubnet"; the 4/6
// spellings come from the PowerShell layer and are kept for compatibility. CIDR entries
// stay scoped on purpose (decision r33): a rule narrowed to one prefix is not evidence
// the streamer is reachable from the rest of the LAN, so it neither opens nor closes.
bool RuleRemoteOpen(const std::vector<std::string>& addrs) {
    if (addrs.empty()) return true;
    for (const auto& a : addrs) {
        if (a == "any" || a == "*" || a == "localsubnet" || a == "localsubnet4" || a == "localsubnet6" ||
            a == "intranet")
            return true;
    }
    return false;
}

// An allow reaches every interface only when it is unrestricted: an empty/wildcard list, or
// "Lan,Wireless" together (r33 P1: rejecting that combo was a false alarm). A block needs no
// such check on the caller's side - one applicable interface type is enough to hit the socket.
bool RuleAllowsEverywhere(const std::vector<std::string>& types) {
    if (types.empty()) return true;
    bool lan = false, wireless = false;
    for (const auto& t : types) {
        if (t == "all" || t == "*" || t == "any") return true;
        if (t == "lan") lan = true;
        if (t == "wireless") wireless = true;
    }
    return lan && wireless;
}

std::wstring Base64(const std::wstring& text) {
    // PowerShell's -EncodedCommand: UTF-16LE in base64, so paths with quotes or spaces need no escaping.
    const auto* bytes = reinterpret_cast<const unsigned char*>(text.data());
    const size_t n = text.size() * 2;
    static const char k[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::wstring out;
    for (size_t i = 0; i < n; i += 3) {
        const uint32_t v = bytes[i] << 16 | (i + 1 < n ? bytes[i + 1] << 8 : 0) | (i + 2 < n ? bytes[i + 2] : 0);
        out += wchar_t(k[(v >> 18) & 63]);
        out += wchar_t(k[(v >> 12) & 63]);
        out += i + 1 < n ? wchar_t(k[(v >> 6) & 63]) : L'=';
        out += i + 2 < n ? wchar_t(k[v & 63]) : L'=';
    }
    return out;
}

std::wstring Quote(const std::wstring& s) {
    std::wstring out = L"'";
    for (wchar_t c : s) {
        if (c == L'\'' || c == L'\x2018' || c == L'\x2019' || c == L'\x201A' || c == L'\x201B') {
            out.append(2, c);
        } else {
            out += c;
        }
    }
    return out + L"'";
}

// One elevated PowerShell script; exit code 0 when it went through.
bool RunScript(const std::wstring& script) {
    wchar_t system[MAX_PATH]{};
    const UINT n = GetSystemDirectoryW(system, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    const std::wstring ps = std::wstring(system) + L"\\WindowsPowerShell\\v1.0\\powershell.exe";
    const std::wstring wrapped = L"$ErrorActionPreference='Stop'; try { " + script + L" } catch { exit 1 }";
    return RunElevated(ps, L"-NoProfile -NonInteractive -ExecutionPolicy Bypass -EncodedCommand " + Base64(wrapped), true) == 0;
}

// Keeps the USB cable rule's adapters through a rewrite of the program's rules.
const wchar_t kKeepUsb[] =
    L"$usb = @(Get-NetFirewallRule -DisplayName 'RinCast Streamer (USB cable)' -ErrorAction SilentlyContinue | "
    L"Get-NetFirewallInterfaceFilter | ForEach-Object InterfaceAlias | Where-Object { $_ -and $_ -ne 'Any' }); ";

std::wstring AddUsbRule(const std::wstring& exe) {
    return L"Remove-NetFirewallRule -DisplayName '" + std::wstring(kUsbRule) + L"' -ErrorAction SilentlyContinue; "
           L"if ($usb.Count) { New-NetFirewallRule -DisplayName '" + std::wstring(kUsbRule) +
           L"' -Direction Inbound -Action Allow -Protocol UDP -Profile Any -Program " + Quote(exe) +
           L" -InterfaceAlias ($usb | Select-Object -Unique) | Out-Null }";
}

}  // namespace

Status Query(const std::wstring& exe) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    Status status;  // when Windows can't tell, don't raise a false alarm
    {
        // Networks by category, the USB cable's apart.
        const auto categories = NetworkCategories();
        NLM_NETWORK_CATEGORY usbCategory = NLM_NETWORK_CATEGORY_PUBLIC;
        bool publicElsewhere = false, haveCategories = !categories.empty();
        std::vector<std::string> usbIds;
        for (const auto& itf : rc::ListInterfacesV6())
            if (itf.usbNcm) {
                if (status.usbAdapter.empty()) status.usbAdapter = itf.name;
                usbIds.push_back(Lower(itf.adapterId));
            }
        for (const auto& [id, category] : categories) {
            bool usb = false;
            for (const auto& u : usbIds) usb = usb || u == id;
            if (usb) usbCategory = category;
            else if (category == NLM_NETWORK_CATEGORY_PUBLIC) publicElsewhere = true;
        }

        ComPtr<INetFwPolicy2> policy;
        ComPtr<INetFwRules> rules;
        ComPtr<IUnknown> enumUnknown;
        ComPtr<IEnumVARIANT> rulesEnum;
        long active = 0;
        if (SUCCEEDED(CoCreateInstance(__uuidof(NetFwPolicy2), nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&policy))) &&
            SUCCEEDED(policy->get_CurrentProfileTypes(&active)) && SUCCEEDED(policy->get_Rules(&rules)) &&
            SUCCEEDED(rules->get__NewEnum(&enumUnknown)) && SUCCEEDED(enumUnknown.As(&rulesEnum))) {
            // Profiles that stop an inbound packet unless a rule allows it.
            long guarded = 0;
            for (const NET_FW_PROFILE_TYPE2 p : {NET_FW_PROFILE2_DOMAIN, NET_FW_PROFILE2_PRIVATE, NET_FW_PROFILE2_PUBLIC}) {
                VARIANT_BOOL enabled = VARIANT_TRUE;
                NET_FW_ACTION fallback = NET_FW_ACTION_BLOCK;
                policy->get_FirewallEnabled(p, &enabled);
                policy->get_DefaultInboundAction(p, &fallback);
                if (enabled != VARIANT_FALSE && fallback == NET_FW_ACTION_BLOCK) guarded |= p;
            }
            // Allow and Block are tallied apart, per UDP socket, with the adapter-scoped
            // USB rules in their own buckets (r33 P1: one combined pair let a rule opening
            // just 38710 declare the streamer fully open, and dropped scoped blocks).
            long discAllowed = 0, discBlocked = 0, streamAllowed = 0, streamBlocked = 0;
            long discUsbAllowed = 0, discUsbBlocked = 0, streamUsbAllowed = 0, streamUsbBlocked = 0;
            const std::wstring exeNorm = NormalizeExePath(exe.c_str());
            VARIANT item;
            VariantInit(&item);
            while (rulesEnum->Next(1, &item, nullptr) == S_OK) {
                ComPtr<INetFwRule> rule;
                if (item.vt == VT_DISPATCH && item.pdispVal && SUCCEEDED(item.pdispVal->QueryInterface(IID_PPV_ARGS(&rule)))) {
                    VARIANT_BOOL enabled = VARIANT_FALSE;
                    NET_FW_RULE_DIRECTION direction = NET_FW_RULE_DIR_OUT;
                    BSTR program = nullptr, localPorts = nullptr, remoteAddrs = nullptr, ifTypes = nullptr;
                    long protocol = 0, profiles = 0;
                    NET_FW_ACTION action = NET_FW_ACTION_ALLOW;
                    // Every get_* is checked (r33 P2: an ignored failure used to leave an empty
                    // property reading as a wildcard, and a failed get_Action as Block). Any
                    // failure skips the rule entirely: no evidence, no verdict.
                    const bool props = SUCCEEDED(rule->get_Enabled(&enabled)) && enabled != VARIANT_FALSE &&
                                       SUCCEEDED(rule->get_Direction(&direction)) && direction == NET_FW_RULE_DIR_IN &&
                                       SUCCEEDED(rule->get_ApplicationName(&program)) && program &&
                                       _wcsicmp(NormalizeExePath(program).c_str(), exeNorm.c_str()) == 0 &&
                                       SUCCEEDED(rule->get_Protocol(&protocol)) &&
                                       (protocol == NET_FW_IP_PROTOCOL_UDP || protocol == NET_FW_IP_PROTOCOL_ANY) &&
                                       SUCCEEDED(rule->get_Profiles(&profiles)) && SUCCEEDED(rule->get_Action(&action));
                    if (props && SUCCEEDED(rule->get_LocalPorts(&localPorts)) &&
                        SUCCEEDED(rule->get_RemoteAddresses(&remoteAddrs)) && SUCCEEDED(rule->get_InterfaceTypes(&ifTypes))) {
                        const auto portList = SplitRuleList(localPorts);
                        const auto remoteList = SplitRuleList(remoteAddrs);
                        const auto typeList = SplitRuleList(ifTypes);
                        // Coverage is per socket: an allow counts only where it actually opens
                        // the port; any block touching either socket lands on that socket.
                        const bool coverDisc = PortListCovers(portList, rc::kDiscoveryPort);
                        const bool coverStream = PortListCovers(portList, rc::kStreamPort);
                        // Allows must apply to every interface type (or none); blocks count on
                        // a single applicable type - "Wireless" alone still shuts the socket.
                        const bool scopeOk = action != NET_FW_ACTION_ALLOW || RuleAllowsEverywhere(typeList);
                        if ((coverDisc || coverStream) && scopeOk) {
                            const auto interfaces = RuleInterfaces(rule.Get());
                            const bool remoteOk = action != NET_FW_ACTION_ALLOW || RuleRemoteOpen(remoteList);
                            if (remoteOk) {
                                if (interfaces.empty()) {
                                    if (coverDisc)
                                        (action == NET_FW_ACTION_ALLOW ? discAllowed : discBlocked) |= profiles;
                                    if (coverStream)
                                        (action == NET_FW_ACTION_ALLOW ? streamAllowed : streamBlocked) |= profiles;
                                } else if (!status.usbAdapter.empty()) {
                                    // Limited to some adapters: only says something about those.
                                    for (const auto& i : interfaces) {
                                        if (Lower(i) == Lower(status.usbAdapter)) {
                                            if (coverDisc)
                                                (action == NET_FW_ACTION_ALLOW ? discUsbAllowed : discUsbBlocked) |= profiles;
                                            if (coverStream)
                                                (action == NET_FW_ACTION_ALLOW ? streamUsbAllowed : streamUsbBlocked) |= profiles;
                                            break;
                                        }
                                    }
                                }
                            }
                        }
                    }
                    if (program) SysFreeString(program);
                    if (localPorts) SysFreeString(localPorts);
                    if (remoteAddrs) SysFreeString(remoteAddrs);
                    if (ifTypes) SysFreeString(ifTypes);
                }
                VariantClear(&item);
            }
            // Both UDP sockets must be allowed on a profile before the streamer is reachable
            // there; a block rule wins over an allow rule on the socket it covers.
            const long reachable = (discAllowed & ~discBlocked) & (streamAllowed & ~streamBlocked);
            const long otherInUse = active & guarded & ~long(NET_FW_PROFILE2_PUBLIC);
            status.otherNetworksOpen = (otherInUse & reachable) == otherInUse;
            status.publicInUse = haveCategories ? publicElsewhere : (active & NET_FW_PROFILE2_PUBLIC) != 0;
            status.publicUnguarded = (guarded & NET_FW_PROFILE2_PUBLIC) == 0;
            status.publicAllowed = status.publicUnguarded || (reachable & NET_FW_PROFILE2_PUBLIC) != 0;
            if (!status.usbAdapter.empty()) {
                const long usbProfile = usbCategory == NLM_NETWORK_CATEGORY_PRIVATE ? NET_FW_PROFILE2_PRIVATE
                                        : usbCategory == NLM_NETWORK_CATEGORY_DOMAIN_AUTHENTICATED ? NET_FW_PROFILE2_DOMAIN
                                                                                                   : NET_FW_PROFILE2_PUBLIC;
                const long usbReachable =
                    ((discAllowed | discUsbAllowed) & ~(discBlocked | discUsbBlocked)) &
                    ((streamAllowed | streamUsbAllowed) & ~(streamBlocked | streamUsbBlocked));
                status.usbOpen = (guarded & usbProfile) == 0 || (usbReachable & usbProfile) != 0;
            }
        }
    }
    if (SUCCEEDED(co)) CoUninitialize();
    return status;
}

bool Set(const std::wstring& exe, bool allowPublic) {
    // Dismissing Windows' own prompt leaves block rules for the program, so those go first.
    // Scoped to this program, not to ports: nothing else gets in on a public network.
    const std::wstring script =
        std::wstring(kKeepUsb) + L"$exe = " + Quote(exe) + L"; "
        L"$names = @(Get-NetFirewallApplicationFilter -Program $exe -ErrorAction SilentlyContinue | Get-NetFirewallRule | "
        L"Where-Object Direction -eq Inbound | Select-Object -ExpandProperty Name | Select-Object -Unique); "
        L"foreach ($n in $names) { Remove-NetFirewallRule -Name $n -ErrorAction SilentlyContinue }; "
        L"New-NetFirewallRule -DisplayName 'RinCast Streamer' -Direction Inbound -Action Allow -Protocol UDP -Program $exe "
        L"-Profile " + std::wstring(allowPublic ? L"Domain,Private,Public" : L"Domain,Private") + L" | Out-Null; " + AddUsbRule(exe);
    return RunScript(script);
}

bool AllowUsbAdapter(const std::wstring& exe, const std::string& adapter) {
    if (adapter.empty()) return false;
    const std::wstring name = rcs::Widen(adapter);
    if (name.empty()) return false;
    return RunScript(std::wstring(kKeepUsb) + L"$usb += " + Quote(name) + L"; " + AddUsbRule(exe));
}

}  // namespace rcs::firewall
