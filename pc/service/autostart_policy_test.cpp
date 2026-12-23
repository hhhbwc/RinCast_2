#include <cassert>
#include <cstdio>

#include "autostart_policy.h"

int main() {
    using rc_ipc::ParseStartWithWindowsJson;
    using rc_ipc::ShouldAutoLaunchUserStreamer;
    using rc_ipc::ShouldWritePerUserRunKey;

    // 1. Standard pretty-printed & compact JSON
    assert(ParseStartWithWindowsJson("{\n  \"pcName\": \"Studio\",\n  \"startWithWindows\": false\n}") == false);
    assert(ParseStartWithWindowsJson("{\n  \"pcName\": \"Studio\",\n  \"startWithWindows\": true\n}") == true);
    assert(ParseStartWithWindowsJson("{\"startWithWindows\":false}") == false);
    assert(ParseStartWithWindowsJson("{\"startWithWindows\":true}") == true);

    // 2. UTF-8 BOM handling
    assert(ParseStartWithWindowsJson("\xEF\xBB\xBF{\"startWithWindows\": false}") == false);

    // 3. Missing key / empty / corrupt / truncated -> default true
    assert(ParseStartWithWindowsJson("{\"pcName\": \"Studio\"}") == true);
    assert(ParseStartWithWindowsJson("") == true);
    assert(ParseStartWithWindowsJson("not json") == true);
    assert(ParseStartWithWindowsJson("{\"startWithWindows\": false") == true);
    assert(ParseStartWithWindowsJson("{\"startWithWindows\": false, \"x\": \"unterminated}") == true);

    // 4. Non-boolean values & prefix collisions -> ignored (default true)
    assert(ParseStartWithWindowsJson("{\"startWithWindows\": \"false\"}") == true);
    assert(ParseStartWithWindowsJson("{\"startWithWindows\": 0}") == true);
    assert(ParseStartWithWindowsJson("{\"startWithWindows\": null}") == true);
    assert(ParseStartWithWindowsJson("{\"startWithWindows\": falsehood}") == true);
    assert(ParseStartWithWindowsJson("{\"startWithWindows\": {\"nested\": false}}") == true);

    // 5. Spoofed key inside string value or nested object/array must be ignored
    assert(ParseStartWithWindowsJson("{\"pcName\": \"\\\"startWithWindows\\\": false\"}") == true);
    assert(ParseStartWithWindowsJson(
               "{\"pcName\": \"\\\"startWithWindows\\\": false\", \"startWithWindows\": true}") == true);
    assert(ParseStartWithWindowsJson("{\"nested\": {\"startWithWindows\": false}}") == true);
    assert(ParseStartWithWindowsJson("{\"trustedDevices\": [{\"startWithWindows\": false}]}") == true);

    // 6. Escaped backslash right before closing quote in preceding value
    assert(ParseStartWithWindowsJson("{\"path\": \"C:\\\\\", \"startWithWindows\": false}") == false);

    // 7. Service auto-launch & kill-recovery gating
    assert(ShouldAutoLaunchUserStreamer(true, false, true, false) == true);   // boot or kill-recovery when enabled
    assert(ShouldAutoLaunchUserStreamer(true, false, false, false) == false); // disabled -> no boot/relaunch
    assert(ShouldAutoLaunchUserStreamer(false, false, true, false) == false); // no logged-in user
    assert(ShouldAutoLaunchUserStreamer(true, true, true, false) == false);   // already tracked by service
    assert(ShouldAutoLaunchUserStreamer(true, false, true, true) == false);   // manually started Streamer already running

    // 8. HKCU Run key ownership (supervised vs non-supervised + service presence)
    assert(ShouldWritePerUserRunKey(true, true, true) == false);
    assert(ShouldWritePerUserRunKey(true, false, true) == false);
    assert(ShouldWritePerUserRunKey(false, true, true) == false);   // manual launch while Auto service installed
    assert(ShouldWritePerUserRunKey(false, true, false) == false);
    assert(ShouldWritePerUserRunKey(false, false, true) == true);   // standalone/no-service enabled
    assert(ShouldWritePerUserRunKey(false, false, false) == false); // standalone/no-service disabled

    std::puts("autostart_policy_test: ALL PASSED");
    return 0;
}

