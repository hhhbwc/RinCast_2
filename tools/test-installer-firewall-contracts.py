"""Static contracts for the R33 installer staging/rollback (INST-1) and the firewall
rule Query scoping (FW-1).

Scope: static source only. install.ps1 / uninstall.ps1 are never executed, and no
firewall rule, service, or executable is touched.

INST-1 invariants checked against pc/installer/install.ps1 (r33 P1-1/P1-2/P1-4 + P2):
   1. Files are copied and hash-verified into a same-volume staging tree before anything
      in $InstallDir is replaced; the tree name is a GUID bound to the target-dir hash,
      created fresh under a protected SYSTEM+Administrators DACL, and GetVolumePathNameW
      proves it sits on the target volume.
   2. A global named Mutex serializes installer runs; residue sweeps only touch own-hash
      trees older than 24h with admin-only ACLs, via a manual stack walk that unlinks
      reparse points instead of Remove-Item -Recurse.
   3. Existing targets are captured with Get-Item -Force (a dangling symlink counts as
      existing and is refused) and backed up by relative path before the replace.
   4. Replacement is atomic: ReplaceFileW with NO flags (REPLACEFILE_WRITE_THROUGH is
      forbidden) for existing targets, MoveFileExW REPLACE_EXISTING|WRITE_THROUGH for new
      ones, through \\?\ long paths; only win32 5/32/33 take the move-aside path, and the
      Restart Manager (RmGetList) names the locking process on hard failures.
   5. The failure trap undoes the staged install (only Replaced entries, reverse order,
      newly created directories removed last, a missing backup is called out) and restarts
      the LocalSystem service ONLY when the rollback itself was clean.
   6. DELAY_UNTIL_REBOOT (named constant, return checked) is registered only while the
      aside copy is really out of the way; non-admin runs are told to clean up manually.
   7. Before committing, every artifact an elevated process loads or runs (streamer,
      driver\*, openxr\*, audio inf/cat/sys/thumbprint, uninstall exe + ps1) is reparse-
      checked and Assert-AdminOnlyPathAcl'd; package-side reparse points are refused.
   8. Firewall cleanup/recheck enumerate program filters with environment expansion (no
      raw -Program $exe compare), tolerate only NotFound (1168 / 0x80070490), keep the
      USB-cable rule's adapters through the rewrite and rebuild it per kKeepUsb, and a
      reused Allow rule is validated (Enabled/Action/Direction/Protocol/Profile/Port/Program)
      and corrected instead of silently accepted.
   9. The audio test certificate fails closed without a pinned thumbprint unless the
      -AllowUnpinnedTestCert opt-in is given; registry writes use -LiteralPath;
      InstallDir rejects '%'; CREATOR OWNER is only skipped as an inherit-only ACE.

FW-1 invariants checked against pc/streamer/src/net/firewall.cpp (r33 P1/P2 rework):
  1. Allow and Block are tallied apart per UDP socket (disc/stream, USB adapter buckets
     separate); a rule covering only one port can no longer declare the streamer open.
  2. Allows need an unrestricted interface scope (empty/all/any or Lan+Wireless together);
     blocks count on ANY applicable type - a Wireless-only block is never silently dropped.
  3. Every get_* return is checked; a failed read skips the rule (never wildcard fail-open,
     never get_Action failure read as Block).
  4. Program comparison expands environment strings and normalizes long paths.
  5. Port windows are sanity-checked ("0-65535" = Any, reversed/out-of-range never matches);
     token trimming covers the whole whitespace class; "intranet" joins the LocalSubnet family.
  6. The frozen runtime-contract anchors (RuleInterfaces SAFEARRAY type guard, the
     usbReachable expression, the usbOpen expression) stay intact.

C: installer cleanup and its post-install check enumerate inbound Block rules whose
   expanded -Program equals $exe, independent of DisplayName.
"""
from pathlib import Path
import re
import sys

REPO = Path(__file__).resolve().parent.parent

INSTALL = REPO / "pc/installer/install.ps1"
FIREWALL = REPO / "pc/streamer/src/net/firewall.cpp"


def read(p: Path) -> str:
    return p.read_text(encoding="utf-8", errors="replace")


def check_installer_staging_rollback(src: str) -> bool:
    # --- single instance (r33 P1-2) ---
    if "Global\\RinCast.Installer.Singleton" not in src:
        return False
    if "if (-not $script:installMutexCreated) {" not in src:
        return False

    # --- trap: undo first, service restart ONLY after a clean rollback (r33 P1-4) ---
    trap_pos = src.find("trap {")
    if trap_pos < 0:
        return False
    trap_end = src.find("exit 1", trap_pos)
    trap_block = src[trap_pos:trap_end]
    if trap_block.find("Undo-FileInstall") < 0:
        return False
    if trap_block.find("Undo-FileInstall") > trap_block.find("Restore-ServiceAfterFailedInstall"):
        return False
    if "if (-not $script:rollbackProblems) {\n        Restore-ServiceAfterFailedInstall" not in src:
        return False

    # --- Undo-FileInstall: no early return before tree cleanup, Replaced gate, reverse order,
    #     created dirs removed last, missing backup called out ---
    undo_start = src.find("function Undo-FileInstall")
    undo_end = src.find("$script:serviceDisabledByInstall = $false")
    undo = src[undo_start:undo_end]
    if undo_start < 0 or undo_end < 0:
        return False
    if "if (-not $script:fileInstallPlan -or $script:fileInstallPlan.Count -eq 0) { return }" in undo:
        return False
    if "Count - 1" not in undo or "for ($i = " not in undo:
        return False
    if "for ($i = $script:fileInstallPlan.Count - 1; $i -ge 0; $i--) {" not in undo:
        return False
    if "if (-not $entry.PSObject.Properties['Replaced'] -or -not $entry.Replaced) { continue }" not in undo:
        return False
    if "Move-Item -LiteralPath $entry.Backup -Destination $entry.Target" not in undo:
        return False
    if "Remove-Item -LiteralPath $entry.Target" not in undo:
        return False
    if "Rollback could not restore" not in undo:
        return False
    if "Rollback backup '$($entry.Backup)'" not in undo:
        return False
    if "$script:createdTargetDirs.Count - 1" not in undo:
        return False
    # cleanup of staging/backup trees lives inside Undo, after the per-entry loop
    if undo.find("Remove-Item -LiteralPath $script:stagingDir") < undo.find("Rollback could not restore"):
        return False

    def pos(needle: str) -> int:
        i = src.find(needle)
        return i if i >= 0 else 10 ** 9

    # Stage -> size check -> hash check -> backup -> replace -> commit -> cleanup.
    staging = pos("$script:stagingDir = Join-Path")
    staged_copy = pos("Copy-Item -LiteralPath $entry.Source -Destination $stage")
    size_check = pos("if ($srcItem.Length -ne $stageItem.Length)")
    hash_check = pos("Get-FileHash -LiteralPath $stage")
    backup = pos("Copy-Item -LiteralPath $target -Destination $backup")
    replace = pos("Place-Stage $entry.Stage $target ([bool]$entry.WasExisting)")
    committed = pos("$script:fileInstallCommitted = $true")
    cleanup = pos("Remove-Item -LiteralPath $tree")
    if cleanup == 10 ** 9 or committed == 10 ** 9:
        return False
    if not (staging < staged_copy < size_check < hash_check < backup < replace < committed < cleanup):
        return False

    # --- hash-bound GUID tree names + protected creation + same volume (r33 P1-1) ---
    if "$script:installHash = ([BitConverter]::ToString" not in src:
        return False
    if '".rincast-staging-$($script:installHash)-$([Guid]::NewGuid().ToString(' not in src:
        return False
    if '".rincast-backup-$($script:installHash)-$([Guid]::NewGuid().ToString(' not in src:
        return False
    if "function New-ProtectedTree" not in src:
        return False
    if "New-ProtectedTree $script:stagingDir $isAdmin" not in src:
        return False
    if "New-ProtectedTree $script:backupDir $isAdmin" not in src:
        return False
    npt = src[src.find("function New-ProtectedTree"):src.find("# No symbolic links")]
    if "SetAccessRuleProtection($true, $false)" not in npt:
        return False
    if "[System.IO.Directory]::CreateDirectory($Path, $acl)" not in npt:
        return False
    if "Refusing pre-existing staging tree" not in npt:
        return False
    if "GetVolumePathNameW($InstallDir, $volTarget, 261)" not in src:
        return False
    if "is on a different volume than" not in src:
        return False

    # The manifest records the pre-replace state of every entry.
    for field in ("Target", "WasExisting", "Backup", "Stage"):
        if f"Add-Member -NotePropertyName {field}" not in src:
            return False
    if "Add-Member -NotePropertyName Replaced -NotePropertyValue $true" not in src:
        return False

    # --- residue sweep: own hash prefix + age + ACL + stack walk, no blind -Recurse (r33 P1-2) ---
    if "function Remove-OwnResidue" not in src:
        return False
    if "function Remove-TreeNoFollow" not in src:
        return False
    if "Remove-TreeNoFollow $tree.FullName" not in src:
        return False
    if ".TotalHours -lt 24" not in src:
        return False
    if "Test-AdminOnlyPathAcl $tree.FullName" not in src:
        return False
    if "$_.Name -like '.rincast-staging-*' -or" in src:
        return False  # the old prefix-only blind sweep must stay gone

    # --- atomic replace path (r33 P1-4): ReplaceFileW with NO flags, MOVEFILE pair for new
    #     files, busy codes 5/32/33 only, Restart Manager named on hard failures ---
    if "[RinCastSetup.NativeMove]::ReplaceFileW($lpT, $lpS, $null, $REPLACEFILE_NONE, [IntPtr]::Zero, [IntPtr]::Zero)" not in src:
        return False
    if "$REPLACEFILE_NONE -bor" in src:  # no flags may be combined into ReplaceFileW
        return False
    if "$REPLACEFILE_NONE = 0" not in src:
        return False
    if "$MOVEFILE_REPLACE_EXISTING -bor $MOVEFILE_WRITE_THROUGH" not in src:
        return False
    if "$script:busyErrorCodes = @(5, 32, 33)" not in src:
        return False
    if "$script:busyErrorCodes -contains $code" not in src:
        return False
    # r33 hotfix: the Win32 error code must be captured inside the C# wrappers; PowerShell 5.1
    # clobbered Marshal.GetLastWin32Error() to 203 and hid the busy codes. The retry after moving
    # a locked target aside must use MoveFileExW ($false), not ReplaceFileW on a missing target.
    if src.count("? 0 : System.Runtime.InteropServices.Marshal.GetLastWin32Error()") != 2:
        return False
    if "object lpBackupFileName" not in src or "object lpNewFileName" not in src:
        return False  # PowerShell turns $null into "" for [string] params -> ReplaceFileW("") fails with error 3
    if "$code = Get-LastWin32Error" in src:
        return False
    if "Place-Stage $entry.Stage $target $true" in src:
        return False
    if "MoveFileExW((ConvertTo-ExtendedPath $inUse), $null, $MOVEFILE_DELAY_UNTIL_REBOOT)" not in src:
        return False
    if "RmGetList(session" not in src:
        return False
    if "[RinCastSetup.LockInfo]::Who" not in src:
        return False

    # --- long-path + conditional, named-constant DELAY_UNTIL_REBOOT registration (r33 P2) ---
    if r"$Path.StartsWith('\\?\')" not in src:
        return False
    if "$MOVEFILE_DELAY_UNTIL_REBOOT = 4" not in src:
        return False
    if "MoveFileExW((ConvertTo-ExtendedPath $inUse), $null, $MOVEFILE_DELAY_UNTIL_REBOOT)" not in src:
        return False
    if "if (($placed -or -not $restoredBack)" not in src:
        return False

    # Locked-file fallback: the aside copy is restored back (and recorded as restored) when the
    # second placement fails; either way it is registered for reboot removal (no orphan); a
    # non-admin run is told to clean it manually.
    replace_block = src[src.find("# 4. Replace in plan order"):]
    if "Move-Item -LiteralPath $target -Destination $inUse" not in replace_block:
        return False
    if "Move-Item -LiteralPath $inUse -Destination $target -Force -ErrorAction Stop; $restoredBack = $true" not in replace_block:
        return False
    if "Not running as administrator" not in replace_block:
        return False

    # --- phase-3 capture + chains + package-side reparse refusal (r33 P2) ---
    if "$existing = $null -ne $existingItem" not in src:
        return False
    if "Assert-NoReparseChain $target $InstallDir" not in src:
        return False
    if "Assert-NoReparseChain $f.FullName $from" not in src:
        return False
    if "Refusing reparse point in the package" not in src:
        return False

    # --- artifact protection sweep before commit (r33 P1-1) ---
    if "$protectedFiles = @('RinCast Streamer.exe', 'Uninstall RinCast.exe', 'uninstall.ps1'" not in src.replace("\r\n", "\n"):
        return False
    if "'audio\\RinCastTest.thumbprint')" not in src:
        return False
    if "$protectedDirs = @('driver', 'openxr')" not in src:
        return False
    if "Installed artifacts are not admin-protected" not in src:
        return False

    # No direct source -> InstallDir copy in the replace phase: copies land in the
    # staging tree first; the only destination of a staged move is the target.
    if "Copy-Item -LiteralPath $entry.Source -Destination $target" in src:
        return False

    # --- P2 misc: '%' rejection, CREATOR OWNER only as inherit-only ---
    if "$InstallDir -match '[\"%\\x00-\\x1F]'" not in src:
        return False
    if "if ($sid -eq 'S-1-3-0' -and $isInheritOnly) { continue }" not in src:
        return False

    # --- registry -LiteralPath, cert fail-closed ---
    for needle in ("New-ItemProperty -LiteralPath $xrKey", "New-ItemProperty -LiteralPath $un",
                   "Remove-ItemProperty -LiteralPath", "Get-ItemProperty -LiteralPath $legacyUserUn",
                   "Get-AuthenticodeSignature -LiteralPath $cat"):
        if needle not in src:
            return False
    if "New-ItemProperty -Path" in src or "Remove-ItemProperty -Path" in src:
        return False
    if "[WildcardPattern]::Escape($cat)" in src:
        return False
    if "if (-not $expectedThumbprint -and -not $AllowUnpinnedTestCert) {" not in src:
        return False
    if "thumbprint file is a reparse point" not in src:
        return False
    return True


def check_firewall_query_scoping(cpp: str) -> bool:
    q_start = cpp.find("Status Query(")
    q_end = cpp.find("bool Set(")
    if q_start < 0 or q_end < 0:
        return False
    q = cpp[q_start:q_end]
    cq = re.sub(r"\s+", "", q)

    # Every get_* return is checked; a failure skips the rule (no wildcard fail-open,
    # no get_Action failure inferred as Block).
    for call in ("get_Enabled(&enabled)", "get_Direction(&direction)", "get_ApplicationName(&program)",
                 "get_Protocol(&protocol)", "get_Profiles(&profiles)", "get_Action(&action)",
                 "get_LocalPorts(&localPorts)", "get_RemoteAddresses(&remoteAddrs)",
                 "get_InterfaceTypes(&ifTypes)"):
        if f"SUCCEEDED(rule->{call})" not in q:
            return False

    # Allow/Block per socket, USB adapter buckets separate, block wins per covered socket.
    for bucket in ("discAllowed", "discBlocked", "streamAllowed", "streamBlocked",
                   "discUsbAllowed", "discUsbBlocked", "streamUsbAllowed", "streamUsbBlocked"):
        if bucket not in q:
            return False
    if "(discAllowed&~discBlocked)&(streamAllowed&~streamBlocked)" not in cq:
        return False
    if "RuleCoversPorts" in cpp:  # the single-port `||` combined gate must stay gone
        return False
    if "PortListCovers(portList,rc::kDiscoveryPort)" not in cq or "PortListCovers(portList,rc::kStreamPort)" not in cq:
        return False
    if "coverDisc" not in q or "coverStream" not in q:
        return False

    # Allows: unrestricted scope only (empty/all/any or Lan+Wireless together).
    # Blocks: counted on any applicable type (scopeOk skips the gate for blocks).
    if "action!=NET_FW_ACTION_ALLOW||RuleAllowsEverywhere(typeList)" not in cq:
        return False
    if 'if (t == "lan") lan = true;' not in cpp or 'if (t == "wireless") wireless = true;' not in cpp:
        return False
    if "returnlan&&wireless;" not in re.sub(r"\s+", "", cpp):
        return False
    # Allows must additionally expose the LAN; remote gate applies to allows only.
    if "action!=NET_FW_ACTION_ALLOW||RuleRemoteOpen(remoteList)" not in cq:
        return False

    # Environment variables and long paths are normalized before comparing the program.
    if "ExpandEnvironmentStringsW" not in cpp or "GetFullPathNameW" not in cpp:
        return False
    if "NormalizeExePath(program)" not in q or "NormalizeExePath(exe.c_str())" not in q:
        return False

    # Port parsing: sanity window, "0-65535" as Any, blanks around the dash tolerated;
    # tokens trimmed across the whole whitespace class; LocalSubnet family incl. intranet.
    if "if (lo == 0 && hi == 65535) return true;" not in cpp:
        return False
    if "if (lo < 1 || hi > 65535 || lo > hi) return false;" not in cpp:
        return False
    if "TrimSpaces(token.substr(0, dash))" not in cpp or "TrimSpaces(token.substr(dash + 1))" not in cpp:
        return False
    if "catch (const std::exception&)" not in cpp:
        return False
    if "cur.substr(a, b - a)" not in cpp:
        return False
    if "L'\\f'" not in cpp or "L'\\r'" not in cpp:
        return False
    if "localsubnet4" not in cpp or "localsubnet6" not in cpp or '"intranet"' not in cpp:
        return False

    # No direct COM rule writes: they are made through PowerShell only, so the
    # put_Protocol-before-put_LocalPorts ordering hazard cannot reappear silently.
    if "put_LocalPorts" in cpp or "put_Protocol" in cpp:
        return False

    # Every fetched BSTR is freed (nullptr-safe SysFreeString).
    for bstr in ("localPorts", "remoteAddrs", "ifTypes"):
        if f"if ({bstr}) SysFreeString({bstr});" not in q:
            return False

    # Frozen runtime-contract anchors.
    usb_reachable = re.sub(r"\s+", "",
        "const long usbReachable = ((discAllowed | discUsbAllowed) & ~(discBlocked | discUsbBlocked)) & "
        "((streamAllowed | streamUsbAllowed) & ~(streamBlocked | streamUsbBlocked));")
    if usb_reachable not in cq:
        return False
    if not re.search(
        r"status\.usbOpen=\([A-Za-z_]\w*&[A-Za-z_]\w*\)==0\|\|\([A-Za-z_]\w*&[A-Za-z_]\w*\)!=0;", cq
    ):
        return False
    if "usbRule||" in cq:
        return False

    rif_start = cpp.find("std::vector<std::string> RuleInterfaces(")
    rif_end = cpp.find("std::vector<std::string> SplitRuleList(")
    rif = cpp[rif_start:rif_end]
    if "VT_TYPEMASK" not in rif or "VT_VARIANT" not in rif:
        return False
    if rif.find("VT_VARIANT") >= rif.find("VARIANT*"):
        return False
    # The failed get_Interfaces path must VariantClear too (no VARIANT leak on skip).
    if re.sub(r"\s+", "", "if (FAILED(rule->get_Interfaces(&v))) {\n        VariantClear(&v);\n        return out;\n    }") not in re.sub(r"\s+", "", rif):
        return False
    return True


def check_installer_firewall_cleanup(ps1: str) -> bool:
    cleanup_start = ps1.find("Removing the old firewall rules")
    rebuild_start = ps1.find("Restoring the USB cable firewall rule")
    check_start = ps1.find("Checking the firewall rules")
    if cleanup_start < 0 or rebuild_start < 0 or check_start < 0:
        return False
    cleanup = ps1[cleanup_start:rebuild_start]
    check = ps1[check_start:]

    # Cleanup enumerates program-bound inbound Block rules for any DisplayName, comparing
    # the EXPANDED program path - a raw -Program $exe filter misses %VARIABLES% rules.
    if "Get-NetFirewallApplicationFilter -Program $exe" in cleanup or "Get-NetFirewallApplicationFilter -Program $exe" in check:
        return False
    if "Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue" not in cleanup:
        return False
    if "[Environment]::ExpandEnvironmentVariables($_.Program)" not in cleanup:
        return False
    if "Direction -eq 'Inbound' -and $_.Action -eq 'Block'" not in cleanup:
        return False
    # The post-install check detects the same program-bound inbound Block residue.
    if "Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue" not in check:
        return False
    if "[Environment]::ExpandEnvironmentVariables($_.Program)" not in check:
        return False
    if "Direction -eq 'Inbound' -and $_.Action -eq 'Block'" not in check:
        return False

    # Only NotFound (win32 1168 / 0x80070490) may be swallowed by the delete loop.
    if "$code -eq 1168 -or (($_.Exception.HResult -band 0x0000FFFF) -eq 1168)" not in cleanup:
        return False

    # The USB-cable rule's adapters are captured before the sweep and the rule rebuilt after.
    if "Get-NetFirewallInterfaceFilter" not in cleanup:
        return False
    if "$script:usbAliases = @(" not in cleanup:
        return False
    if "-InterfaceAlias $script:usbAliases" not in ps1[rebuild_start:check_start]:
        return False
    if "'RinCast Streamer (USB cable)'" not in ps1[rebuild_start:check_start]:
        return False
    # A reused rule is validated (Enabled/Action/Direction/Protocol/Profile/Port) and fixed.
    if "$drift = ($er.Enabled -ne 'True')" not in cleanup:
        return False
    if "Set-NetFirewallRule -Name $er.Name" not in cleanup:
        return False
    # The post-check also demands the USB rule when it was present.
    if "$want += 'RinCast Streamer (USB cable)'" not in check:
        return False
    return True


def main() -> int:
    install = read(INSTALL)
    firewall = read(FIREWALL)

    checks = [
        ("installer_staging_rollback", lambda: check_installer_staging_rollback(install)),
        ("firewall_query_scoping", lambda: check_firewall_query_scoping(firewall)),
        ("installer_firewall_cleanup", lambda: check_installer_firewall_cleanup(install)),
    ]

    for name, ok in checks:
        if not ok():
            print(f"FAIL: installer/firewall contract '{name}' failed")
            return 1

    # Negative mutations: each must be rejected by the relevant check.
    mutations = [
        ("inst1:staging_drops_hash_verify",
         install.replace("        $stageHash = (Get-FileHash -LiteralPath $stage -Algorithm SHA256).Hash\n", "", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:backup_removed_before_replace",
         install.replace("        Copy-Item -LiteralPath $target -Destination $backup -Force -ErrorAction Stop\n", "", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:rollback_restores_forward",
         install.replace("for ($i = $script:fileInstallPlan.Count - 1; $i -ge 0; $i--) {",
                         "for ($i = 0; $i -lt $script:fileInstallPlan.Count; $i++) {", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:trap_drops_undo",
         install.replace("    Undo-FileInstall\n", "", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:success_cleanup_dropped",
         install.replace("Remove-Item -LiteralPath $tree -Recurse -Force -ErrorAction Stop", "", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:mutex_guard_dropped",
         install.replace("if (-not $script:installMutexCreated) {", "if ($false) {", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:rollback_service_guard_dropped",
         install.replace("if (-not $script:rollbackProblems) {\n        Restore-ServiceAfterFailedInstall",
                         "Restore-ServiceAfterFailedInstall", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:undo_early_return_leaks_trees",
         install.replace("    if ($script:fileInstallPlan -and $script:fileInstallPlan.Count -gt 0) {",
                         "    if (-not $script:fileInstallPlan -or $script:fileInstallPlan.Count -eq 0) { return }\n    if ($script:fileInstallPlan -and $script:fileInstallPlan.Count -gt 0) {", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:replaced_gate_dropped",
         install.replace("            if (-not $entry.PSObject.Properties['Replaced'] -or -not $entry.Replaced) { continue }\n", "", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:backup_missing_warn_dropped",
         install.replace("Rollback backup '$($entry.Backup)' for '$($entry.Rel)' is missing; '$($entry.Target)' cannot be restored.",
                         "Rollback problem.", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:created_dir_removal_dropped",
         install.replace("    for ($i = $script:createdTargetDirs.Count - 1; $i -ge 0; $i--) {\n", "", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:tree_name_unbound",
         install.replace('".rincast-staging-$($script:installHash)-$([Guid]::NewGuid().ToString(\'N\'))"',
                         '".rincast-staging-" + $PID', 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:unprotected_tree",
         install.replace("    New-ProtectedTree $script:stagingDir $isAdmin\n",
                         "    [System.IO.Directory]::CreateDirectory($script:stagingDir) | Out-Null\n", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:volume_check_dropped",
         install.replace("GetVolumePathNameW($InstallDir, $volTarget, 261)", "($true)", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:replacefile_writethrough",
         install.replace("$null, $REPLACEFILE_NONE, [IntPtr]::Zero", "$null, ($REPLACEFILE_NONE -bor 1), [IntPtr]::Zero", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:replacefile_dropped",
         install.replace("[RinCastSetup.NativeMove]::ReplaceFileW($lpT, $lpS, $null, $REPLACEFILE_NONE, [IntPtr]::Zero, [IntPtr]::Zero)",
                         "Move-Item -LiteralPath $Stage -Destination $Target -Force -ErrorAction Stop", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:replacefile_backup_param_reverted_to_string",
         install.replace("object lpBackupFileName, uint dwFlags", "string lpBackupFileName, uint dwFlags", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:movefileex_newname_param_reverted_to_string",
         install.replace("object lpNewFileName, int dwFlags", "string lpNewFileName, int dwFlags", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:win32_error_read_clobbered_to_203",
         install.replace("? 0 : System.Runtime.InteropServices.Marshal.GetLastWin32Error()", "? 0 : 203", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:replacefile_null_backup_passed_as_empty_string",
         install.replace("[RinCastSetup.NativeMove]::ReplaceFileW($lpT, $lpS, $null, $REPLACEFILE_NONE, [IntPtr]::Zero, [IntPtr]::Zero)",
                         "[RinCastSetup.NativeMove]::ReplaceFileW($lpT, $lpS, '', $REPLACEFILE_NONE, [IntPtr]::Zero, [IntPtr]::Zero)", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:retry_replaced_as_existing",
         install.replace("$placed = (Place-Stage $entry.Stage $target $false) -eq 0",
                         "$placed = (Place-Stage $entry.Stage $target $true) -eq 0", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:ps_layer_win32_error_read_reintroduced",
         install.replace("    $code = if ($WasExisting) {", "    $code = Get-LastWin32Error\n    if ($WasExisting) {", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:busy_gate_widened",
         install.replace("if ($script:busyErrorCodes -contains $code) { return $code }", "return $code", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:busy_codes_widened",
         install.replace("$script:busyErrorCodes = @(5, 32, 33)", "$script:busyErrorCodes = @(0, 5, 32, 33, 1234)", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:rm_getlist_dropped",
         install.replace("                    uint needed = 0, count = 0, reasons = 0;\n                    int rc = RmGetList(session, out needed, ref count, null, ref reasons);",
                         "                    uint needed = 0, count = 0, reasons = 0;\n                    int rc = 0;", 1)
         .replace("rc = RmGetList(session, out needed, ref count, infos, ref reasons);", "rc = 0;", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:delay_reboot_unconditional",
         install.replace("if (($placed -or -not $restoredBack) -and ('RinCastSetup.NativeMove' -as [type])) {",
                         "if (('RinCastSetup.NativeMove' -as [type])) {", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:aside_restore_back_dropped",
         install.replace("            try { Move-Item -LiteralPath $inUse -Destination $target -Force -ErrorAction Stop; $restoredBack = $true } catch {}\n", "", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:reboot_flag_literal",
         install.replace("MoveFileExW((ConvertTo-ExtendedPath $inUse), $null, $MOVEFILE_DELAY_UNTIL_REBOOT)",
                         "MoveFileExW($inUse, $null, 4)", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:dangling_symlink_capture_dropped",
         install.replace("        $existingItem = Get-Item -LiteralPath $target -Force -ErrorAction SilentlyContinue\n        $existing = $null -ne $existingItem",
                         "        $existing = Test-Path -LiteralPath $target", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:package_reparse_check_dropped",
         install.replace("throw \"Refusing reparse point in the package: $from\"", "continue", 2)
         .replace('throw "Refusing reparse point in the package: $($f.FullName)"', "continue", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:residue_blind_recurse_reintroduced",
         install.replace("Remove-TreeNoFollow $tree.FullName", "Remove-Item -LiteralPath $tree.FullName -Recurse -Force", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:residue_age_gate_dropped",
         install.replace("        if (((Get-Date) - $tree.LastWriteTime).TotalHours -lt 24) { continue }\n", "", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:residue_acl_gate_dropped",
         install.replace("if (-not (Test-AdminOnlyPathAcl $tree.FullName)) {", "if ($false) {", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:artifact_sweep_dropped",
         install.replace("if ($badArtifacts) { throw \"Installed artifacts are not admin-protected: $($badArtifacts -join ', ')\" }", "", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:percent_accept_reintroduced",
         install.replace("$InstallDir -match '[\"%\\x00-\\x1F]'", "$InstallDir -match '[\"\\x00-\\x1F]'", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:creator_owner_unconditional_skip",
         install.replace("if ($sid -eq 'S-1-3-0' -and $isInheritOnly) { continue }", "if ($sid -eq 'S-1-3-0') { continue }", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:registry_wildcard_path_reintroduced",
         install.replace("New-ItemProperty -LiteralPath $xrKey", "New-ItemProperty -Path $xrKey", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("inst1:cert_failopen_reintroduced",
         install.replace("if (-not $expectedThumbprint -and -not $AllowUnpinnedTestCert) {", "if ($false) {", 1),
         lambda s: check_installer_staging_rollback(s)),
        ("fw1:single_port_swing_back",
         firewall.replace("const bool coverStream = PortListCovers(portList, rc::kStreamPort);",
                          "const bool coverStream = coverDisc;", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:block_requires_all_types",
         firewall.replace("action != NET_FW_ACTION_ALLOW || RuleAllowsEverywhere(typeList)",
                          "RuleAllowsEverywhere(typeList)", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:lan_wireless_combo_dropped",
         firewall.replace("return lan && wireless;", "return false;", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:get_action_unchecked",
         firewall.replace("SUCCEEDED(rule->get_Action(&action))", "(rule->get_Action(&action), true)", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:env_expansion_dropped",
         firewall.replace("NormalizeExePath(program)", "program", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:port_range_sanity_dropped",
         firewall.replace("if (lo < 1 || hi > 65535 || lo > hi) return false;", "", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:port_any_wildcard_dropped",
         firewall.replace("if (lo == 0 && hi == 65535) return true;", "", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:usb_buckets_merged",
         firewall.replace("((discAllowed | discUsbAllowed) & ~(discBlocked | discUsbBlocked))",
                          "(discAllowed & ~discBlocked)", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:interfaces_failure_variant_leak",
         firewall.replace("    if (FAILED(rule->get_Interfaces(&v))) {\n        VariantClear(&v);\n        return out;\n    }",
                          "    if (FAILED(rule->get_Interfaces(&v))) return out;", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:intranet_alias_dropped",
         firewall.replace('a == "intranet"', "false", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:whitespace_trim_dropped",
         firewall.replace("c == L' ' || c == L'\\t' || c == L'\\r' || c == L'\\n' || c == L'\\v' || c == L'\\f'",
                          "c == L' ' || c == L'\\t'", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:range_dash_blanks_untrimmed",
         firewall.replace("TrimSpaces(token.substr(0, dash))", "token.substr(0, dash)", 1)
         .replace("TrimSpaces(token.substr(dash + 1))", "token.substr(dash + 1)", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:remote_gate_dropped",
         firewall.replace("action != NET_FW_ACTION_ALLOW || RuleRemoteOpen(remoteList)", "true", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:com_write_reintroduced",
         firewall.replace("bool Set(const std::wstring& exe, bool allowPublic) {",
                          "bool Set(const std::wstring& exe, bool allowPublic) {\n"
                          "    INetFwRule* r = nullptr;\n    r->put_LocalPorts(L\"38710\");", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:rule_token_trim_dropped",
         firewall.replace("Lower(Narrow(cur.substr(a, b - a).c_str()))", "Lower(Narrow(cur.c_str()))", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:stol_out_of_range_unprotected",
         firewall.replace("    } catch (const std::exception&) {\n        return false;\n    }\n", "    }\n", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:localsubnet46_dropped",
         firewall.replace(" || a == \"localsubnet4\" || a == \"localsubnet6\"", "", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fw1:bstr_free_dropped",
         firewall.replace("if (localPorts) SysFreeString(localPorts);\n", "", 1),
         lambda s: check_firewall_query_scoping(s)),
        ("fwc:notfound_ignore_dropped",
         install.replace("            if ($code -eq 1168 -or (($_.Exception.HResult -band 0x0000FFFF) -eq 1168)) { continue }\n", "", 1),
         lambda s: check_installer_firewall_cleanup(s)),
        ("fwc:raw_program_filter_reintroduced",
         install.replace("Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue |",
                         "Get-NetFirewallApplicationFilter -Program $exe -ErrorAction SilentlyContinue |", 1),
         lambda s: check_installer_firewall_cleanup(s)),
        ("fwc:usb_capture_dropped",
         install.replace("$script:usbAliases = @(Get-NetFirewallRule -DisplayName 'RinCast Streamer (USB cable)' -ErrorAction SilentlyContinue |\n        Get-NetFirewallInterfaceFilter -ErrorAction SilentlyContinue | ForEach-Object { $_.InterfaceAlias } |\n        Where-Object { $_ -and $_ -ne 'Any' } | Select-Object -Unique)",
                         "$script:usbAliases = @()", 1),
         lambda s: check_installer_firewall_cleanup(s)),
        ("fwc:usb_rebuild_dropped",
         install.replace("New-NetFirewallRule -DisplayName 'RinCast Streamer (USB cable)' -Group 'RinCast' -Direction Inbound -Action Allow -Protocol UDP -Profile Any -Program $exe -InterfaceAlias $script:usbAliases | Out-Null", "", 1),
         lambda s: check_installer_firewall_cleanup(s)),
        ("fwc:reuse_drift_check_dropped",
         install.replace("$drift = ($er.Enabled -ne 'True') -or ($er.Action -ne 'Allow') -or ($er.Direction -ne 'Inbound') -or", "$drift = $false -or ($er.Action -ne 'Allow') -or ($er.Direction -ne 'Inbound') -or", 1),
         lambda s: check_installer_firewall_cleanup(s)),
        ("fwc:usb_rule_not_required_after_rebuild",
         install.replace("if ($script:usbAliases) { $want += 'RinCast Streamer (USB cable)' }", "", 1),
         lambda s: check_installer_firewall_cleanup(s)),
    ]

    for label, mutated, fn in mutations:
        if mutated == install or mutated == firewall:
            print(f"FAIL: mutation '{label}' did not modify source (stale needle)")
            return 1
        if fn(mutated):
            print(f"FAIL: mutation '{label}' was not rejected")
            return 1

    print(f"PASS: installer/firewall contracts ({len(checks)} groups: INST-1 staging/rollback, "
          f"FW-1 Query scoping, firewall cleanup) enforced; {len(mutations)} regressions rejected")
    print("Scope: static source contract only; install.ps1 was not executed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
