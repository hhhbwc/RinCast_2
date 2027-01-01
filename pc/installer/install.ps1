<#
  RinCast PC installer: the steps RinCast-<version>-Setup.exe runs, and what a manual install
  from the unpacked release zip or a staged package (dist\RinCast) runs.

      powershell -ExecutionPolicy Bypass -File install.ps1 [-InstallDir <path>] [-SkipAudio] [-NoStart] [-AllowPublic]

  What it does:
    1. Copies RinCast Streamer, the service and the SteamVR driver to -InstallDir
       (default %ProgramFiles%\RinCast; a legacy per-user install in %LOCALAPPDATA%\Programs
       is migrated there when run elevated).
    2. Adds firewall rules, registers the OpenXR runtime and the audio driver - admin only.
    3. Registers the SteamVR driver with vrpathreg (if SteamVR is installed).
    4. Creates a Start menu shortcut and an uninstall entry (HKLM when admin, HKCU otherwise).
    5. Registers and starts RinCastService when admin, and cleans up the legacy per-user folder.

  Firewall rules, the system-wide OpenXR runtime and the optional audio driver need
  administrator rights. They are skipped in per-user mode and left for a later setup path.
  If Run as Administrator is chosen explicitly, those system-wide steps are still available.
#>
#Requires -Version 5.1
[CmdletBinding()]
param(
    [string]$InstallDir = (Join-Path $env:ProgramFiles 'RinCast'),
    [switch]$SkipAudio,
    [switch]$NoStart,
    [switch]$NoServiceStart,
    [switch]$AllowPublic,
    [switch]$AllowPartial,
    [string]$ExpectedTestCertThumbprint = '',
    [switch]$AllowUnpinnedTestCert
)

$ErrorActionPreference = 'Stop'
try { [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false) } catch {}
$source = $PSScriptRoot
$sentinelName = '.rincast-install'
$tempSentinelName = '.rincast-install.tmp'
$packageItems = @(
    'RinCast Streamer.exe', 'RinCast Service.exe', 'RinCast Capture.exe', 'Uninstall RinCast.exe',
    'rincast-audio-setup.exe', 'ui', 'driver', 'openxr', 'audio',
    'install.ps1', 'uninstall.ps1', 'LICENSES', 'LICENSE', 'THIRD_PARTY_NOTICES.md', 'VERSION'
)
# Earlier flat-layout installs placed UI, license texts and the OpenVR driver directly in
# the install root. Those exact names are ours to reclaim on upgrade (only when the folder
# carries our sentinel); any other unknown file still blocks the install.
$legacyItems = @(
    'app.css', 'app.js', 'i18n.js', 'index.html', 'mark.png', 'rincast',
    'Inter.txt', 'MaterialSymbols.txt', 'Monocypher.md', 'OpenVR.txt', 'OpenXR.txt',
    'Opus.txt', 'SimpleAudioSample.txt', 'WebView2.txt'
)
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)

# One installer at a time (r33 P1-2): two overlapping runs treat each other's staging/backup
# trees as residue and delete them mid-move, and both restart RinCastService on a half-swapped
# file set. Global namespace so an elevated run and a per-user run also serialize.
$script:installMutexCreated = $false
try {
    $script:installMutex = [System.Threading.Mutex]::new($false, 'Global\RinCast.Installer.Singleton', [ref]$script:installMutexCreated)
    if (-not $script:installMutexCreated) {
        Write-Host "`nRinCast was not installed: another RinCast installer is already running." -ForegroundColor Red
        exit 1
    }
} catch [System.UnauthorizedAccessException] {
    # Another session holds the same-named global mutex without giving us SYNCHRONIZE: refuse
    # to run concurrently rather than proceed without the lock.
    Write-Host "`nRinCast was not installed: another RinCast installer is already running (shared namespace)." -ForegroundColor Red
    exit 1
}

function Step($text) { Write-Host "-> $text" -ForegroundColor Cyan }
# Not Write-Warning: its prefix is translated, and RinCast's setup looks for these.
function Warn($text) { Write-Host "!  $text" -ForegroundColor Yellow }

# Where a failure came from. The setup program quotes only the text after
# "RinCast was not installed: ", so a message that is just a localized Windows string -
# "The system cannot find the file specified" said nothing about which command, on which line,
# with which code, and the firewall step was where it stopped.
function Get-ErrorAt($record) {
    if ($record.InvocationInfo -and $record.InvocationInfo.ScriptName) {
        return "$(Split-Path -Leaf $record.InvocationInfo.ScriptName):$($record.InvocationInfo.ScriptLineNumber)"
    }
    return 'unknown line'
}
function Get-ErrorDetail($e) {
    # A CIM failure carries a reason name on the outer exception and the real Win32 code on the
    # exception inside it, so a number found anywhere in the chain wins over a reason name.
    $reason = ''
    for ($x = $e; $x; $x = $x.InnerException) {
        $code = $x.PSObject.Properties['NativeErrorCode']
        if ($code -and $code.Value) {
            if ($code.Value -is [int] -or $code.Value -is [long] -or $code.Value -is [uint32]) { return "win32=$($code.Value)" }
            if (-not $reason) { $reason = "$($code.Value)" }
        }
    }
    if ($reason) { return "cim=$reason" }
    if ($e -and $e.HResult) { return ('hresult=0x{0:X8}' -f $e.HResult) }
    return 'no error code'
}

$issues = @()
# Runs one step's work. It failing costs that step, nothing else; the streamer's own health
# check reports a closed firewall, and RinCast Streamer re-registers the driver it needs.
function Invoke-Guarded {
    param([string]$what, [scriptblock]$body)
    try {
        & $body | Out-Null
        return $true
    } catch {
        Warn "$what failed [$(Get-ErrorAt $_), $($_.Exception.GetType().Name), $(Get-ErrorDetail $_.Exception)]: $($_.Exception.Message)"
        $script:issues += $what
        return $false
    }
}

function Wait-ProcessesExit {
    param([string[]]$Names, [int]$TimeoutSeconds)
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        if (-not @(Get-Process -Name $Names -ErrorAction SilentlyContinue)) { return $true }
        Start-Sleep -Milliseconds 150
    }
    return (-not @(Get-Process -Name $Names -ErrorAction SilentlyContinue))
}

# Kernel32 helpers for same-volume atomic placement, same-volume verification and reboot
# removal. MoveFileExW flags: REPLACE_EXISTING|WRITE_THROUGH is the supported pair for a
# replace; DELAY_UNTIL_REBOOT (0x4) is used ALONE for reboot removal (the docs forbid
# combining it with COPY_ALLOWED). ReplaceFileW is called with NO flags: the
# REPLACEFILE_WRITE_THROUGH (0x1) value is deprecated/ignored and must never be passed.
if (-not ('RinCastSetup.NativeMove' -as [type])) {
    Add-Type -Namespace 'RinCastSetup' -Name 'NativeMove' -MemberDefinition @'
        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode, EntryPoint = "MoveFileExW")]
        static extern bool MoveFileExWNative(string lpExistingFileName, string lpNewFileName, int dwFlags);
        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode, EntryPoint = "ReplaceFileW")]
        static extern bool ReplaceFileWNative(string lpReplacedFileName, string lpReplacementFileName, string lpBackupFileName, uint dwFlags, IntPtr lpExclude, IntPtr lpReserved);
        [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        public static extern bool GetVolumePathNameW(string lpszFileName, System.Text.StringBuilder lpszVolumePathName, uint cchBufferLength);
        // Return 0 on success or the Win32 error code captured inside this managed frame.
        // Reading Marshal.GetLastWin32Error() from PowerShell 5.1 after the call returned a
        // clobbered 203 instead of the real busy code (5/32/33), failing every locked file.
        // The nullable string parameters are typed object so a PowerShell $null stays null:
        // PowerShell converts $null to "" for [string] parameters, and ReplaceFileW("") /
        // MoveFileExW(..., "") both fail with ERROR_PATH_NOT_FOUND (3) instead of meaning
        // "no backup" / "delete at reboot".
        public static int MoveFileExW(string lpExistingFileName, object lpNewFileName, int dwFlags) {
            return MoveFileExWNative(lpExistingFileName, lpNewFileName as string, dwFlags) ? 0 : System.Runtime.InteropServices.Marshal.GetLastWin32Error();
        }
        public static int ReplaceFileW(string lpReplacedFileName, string lpReplacementFileName, object lpBackupFileName, uint dwFlags, IntPtr lpExclude, IntPtr lpReserved) {
            return ReplaceFileWNative(lpReplacedFileName, lpReplacementFileName, lpBackupFileName as string, dwFlags, lpExclude, lpReserved) ? 0 : System.Runtime.InteropServices.Marshal.GetLastWin32Error();
        }
'@ -ErrorAction SilentlyContinue
}

# Restart Manager: when placement fails with a sharing violation, name the process holding
# the file instead of guessing (r33 P1-4).
if (-not ('RinCastSetup.LockInfo' -as [type])) {
    Add-Type -Namespace 'RinCastSetup' -Name 'LockInfo' -MemberDefinition @'
        [StructLayout(LayoutKind.Sequential)] public struct RM_UNIQUE_PROCESS { public int dwProcessId; public System.Runtime.InteropServices.ComTypes.FILETIME ProcessStartTime; }
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)] public struct RM_PROCESS_INFO {
            public RM_UNIQUE_PROCESS Process;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string strAppName;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 64)] public string strServiceShortName;
            public int ApplicationType; public uint AppStatus; public uint TSSessionId; [MarshalAs(UnmanagedType.Bool)] public bool bRestartable;
        }
        [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)] public static extern int RmStartSession(out uint pSessionHandle, int dwSessionFlags, System.Text.StringBuilder strSessionKey);
        [DllImport("rstrtmgr.dll")] public static extern int RmEndSession(uint dwSessionHandle);
        [DllImport("rstrtmgr.dll", CharSet = CharSet.Unicode)] public static extern int RmRegisterResources(uint dwSessionHandle, uint nFiles, string[] rgsFilenames, uint nApplications, RM_UNIQUE_PROCESS[] rgApplications, uint nServices, string[] rgsServiceNames);
        [DllImport("rstrtmgr.dll")] public static extern int RmGetList(uint dwSessionHandle, out uint pnProcInfoNeeded, ref uint pnProcInfo, [In, Out] RM_PROCESS_INFO[] rgAffectedApps, ref uint lpdwRebootReasons);
        public static string Who(string path) {
            try {
                uint session; var key = new System.Text.StringBuilder(64);
                if (RmStartSession(out session, 0, key) != 0) return "";
                try {
                    if (RmRegisterResources(session, 1, new string[] { path }, 0, null, 0, null) != 0) return "";
                    uint needed = 0, count = 0, reasons = 0;
                    int rc = RmGetList(session, out needed, ref count, null, ref reasons);
                    if (rc == 234 && needed > 0) { // ERROR_MORE_DATA
                        count = needed;
                        var infos = new RM_PROCESS_INFO[count];
                        rc = RmGetList(session, out needed, ref count, infos, ref reasons);
                        if (rc != 0) return "";
                        var names = new System.Collections.Generic.List<string>();
                        for (int i = 0; i < count; i++) names.Add(infos[i].strAppName + "(pid=" + infos[i].Process.dwProcessId + ")");
                        return string.Join(", ", names.ToArray());
                    }
                    return "";
                } finally { RmEndSession(session); }
            } catch { return ""; }
        }
'@ -ErrorAction SilentlyContinue
}

$REPLACEFILE_NONE = 0
$MOVEFILE_REPLACE_EXISTING = 1
$MOVEFILE_WRITE_THROUGH = 2
$MOVEFILE_DELAY_UNTIL_REBOOT = 4
# Placement may only take the move-aside path on these win32 codes: ACCESS_DENIED(5),
# SHARING_VIOLATION(32), LOCK_VIOLATION(33). Anything else is a real failure.
$script:busyErrorCodes = @(5, 32, 33)

function ConvertTo-ExtendedPath([string]$Path) {
    # \\?\ forms so kernel32 calls keep working past MAX_PATH (r33 P2).
    if ([string]::IsNullOrWhiteSpace($Path)) { return $Path }
    if ($Path.StartsWith('\\?\')) { return $Path }
    if ($Path -match '^[A-Za-z]:\\') { return "\\?\$Path" }
    if ($Path.StartsWith('\\')) { return "\\UNC?\$($Path.Substring(2))" }
    return $Path
}

# Staging/backup trees hold the binaries an elevated process is about to load: a pre-created
# junction or an ACL that lets a standard user swap the content turns the installer into the
# elevation primitive. The tree is created fresh with a protected SYSTEM+Administrators DACL,
# and pre-existing names or reparse points are refused outright (r33 P1-1).
function New-ProtectedTree([string]$Path, [bool]$Admin) {
    if (Test-Path -LiteralPath $Path) { throw "Refusing pre-existing staging tree: $Path" }
    $probe = Get-Item -LiteralPath $Path -Force -ErrorAction SilentlyContinue
    if ($probe -and (($probe.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0)) { throw "Refusing reparse point at staging tree path: $Path" }
    if ($Admin) {
        $sysSid = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-18')
        $admSid = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-32-544')
        $usersSid = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-32-545')
        # The Program Files tree lets standard users and app containers read but never write.
        # Staged files keep the staging tree's ACEs when moved into place, so without these
        # read+execute ACEs every installed file ends up admin-only: the WebView2 renderer
        # (and the user launching the Streamer) gets ERR_ACCESS_DENIED on ui\index.html
        # (r40 shipped broken this way). RX only - no write/delete bits, so the
        # Assert-AdminOnlyPathAcl check on protected artifacts still holds.
        $readerSids = @(
            $usersSid,
            [System.Security.Principal.SecurityIdentifier]::new('S-1-15-2-1'),  # ALL APPLICATION PACKAGES
            [System.Security.Principal.SecurityIdentifier]::new('S-1-15-2-2')   # ALL RESTRICTED APPLICATION PACKAGES
        )
        $acl = [System.Security.AccessControl.DirectorySecurity]::new()
        $acl.SetOwner($admSid)
        $acl.SetAccessRuleProtection($true, $false)
        $inherit = [System.Security.AccessControl.InheritanceFlags]::ContainerInherit -bor [System.Security.AccessControl.InheritanceFlags]::ObjectInherit
        $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($sysSid, [System.Security.AccessControl.FileSystemRights]::FullControl, $inherit, [System.Security.AccessControl.PropagationFlags]::None, [System.Security.AccessControl.AccessControlType]::Allow))
        $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($admSid, [System.Security.AccessControl.FileSystemRights]::FullControl, $inherit, [System.Security.AccessControl.PropagationFlags]::None, [System.Security.AccessControl.AccessControlType]::Allow))
        foreach ($sid in $readerSids) {
            $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($sid, [System.Security.AccessControl.FileSystemRights]::ReadAndExecute, $inherit, [System.Security.AccessControl.PropagationFlags]::None, [System.Security.AccessControl.AccessControlType]::Allow))
        }
        [System.IO.Directory]::CreateDirectory($Path, $acl) | Out-Null
    } else {
        [System.IO.Directory]::CreateDirectory($Path) | Out-Null
    }
    $created = Get-Item -LiteralPath $Path -Force -ErrorAction Stop
    if (($created.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { throw "Staging tree path became a reparse point: $Path" }
}

# No symbolic links on the way down to a target file: a replaced intermediate directory would
# send the atomic move through an attacker-controlled path (r33 P1-1).
function Assert-NoReparseChain([string]$Target, [string]$Root) {
    $rootFull = [System.IO.Path]::GetFullPath($Root).TrimEnd('\')
    $cur = Split-Path -Parent $Target
    while ($cur -and $cur.Length -gt $rootFull.Length -and
           $cur.StartsWith($rootFull, [System.StringComparison]::OrdinalIgnoreCase)) {
        $item = Get-Item -LiteralPath $cur -Force -ErrorAction SilentlyContinue
        if ($item -and (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0)) {
            throw "Refusing reparse point inside the install tree: $cur"
        }
        $parent = Split-Path -Parent $cur
        if (-not $parent -or $parent -eq $cur) { break }
        $cur = $parent
    }
}

# Bottom-up removal of a residue tree that never follows a link: reparse entries are unlinked
# themselves, files are deleted, directories only once empty. Remove-Item -Recurse -Force must
# not be pointed at trees this run did not create (r33 P1-2).
function Remove-TreeNoFollow([string]$Dir) {
    $stack = [System.Collections.Generic.Stack[object]]::new()
    $stack.Push([pscustomobject]@{ Dir = [System.IO.DirectoryInfo]::new($Dir); Expanded = $false })
    while ($stack.Count -gt 0) {
        $frame = $stack.Pop()
        if (-not $frame.Expanded) {
            $frame.Expanded = $true
            $stack.Push($frame)
            try {
                foreach ($child in $frame.Dir.EnumerateFileSystemInfos()) {
                    if (($child.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                        try { $child.Delete() } catch {}
                    } elseif ($child -is [System.IO.DirectoryInfo]) {
                        $stack.Push([pscustomobject]@{ Dir = $child; Expanded = $false })
                    } else {
                        try { $child.Delete() } catch {}
                    }
                }
            } catch {}
        } else {
            try { [System.IO.Directory]::Delete($frame.Dir.FullName, $false) } catch {}
        }
    }
}

# Sweeps trees a crashed run of THIS install target left behind: own hash prefix only, older
# than a day (a younger tree may belong to the concurrent run the global mutex is supposed to
# have blocked; never delete it), admin-only owner/ACL verified, reparse points unlinked.
function Remove-OwnResidue([string]$Base) {
    if (-not $Base -or -not $script:installHash) { return }
    if (-not (Test-Path -LiteralPath $Base)) { return }
    foreach ($tree in @(Get-ChildItem -LiteralPath $Base -Directory -Force -ErrorAction SilentlyContinue)) {
        if ($tree.Name -notlike ".rincast-staging-$($script:installHash)-*" -and
            $tree.Name -notlike ".rincast-backup-$($script:installHash)-*") { continue }
        if (($tree.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { continue }
        if (((Get-Date) - $tree.LastWriteTime).TotalHours -lt 24) { continue }
        if (-not (Test-AdminOnlyPathAcl $tree.FullName)) {
            Warn "Residue '$($tree.FullName)' is not admin-protected; leaving it for manual review."
            continue
        }
        Remove-TreeNoFollow $tree.FullName
    }
}

# Atomic same-volume placement: ReplaceFileW (existing target) or MoveFileExW with
# REPLACE_EXISTING|WRITE_THROUGH (new target). Returns 0 on success, the busy win32 code
# (5/32/33) when the caller should take the move-aside path, and throws on anything else
# with the Restart Manager's owner list attached (r33 P1-4).
function Place-Stage([string]$Stage, [string]$Target, [bool]$WasExisting) {
    if (-not ('RinCastSetup.NativeMove' -as [type])) {
        try { Move-Item -LiteralPath $Stage -Destination $Target -Force -ErrorAction Stop } catch { return 32 }
        return 0
    }
    $lpT = ConvertTo-ExtendedPath $Target
    $lpS = ConvertTo-ExtendedPath $Stage
    # Both P/Invoke wrappers return 0 on success or the Win32 error code (see NativeMove);
    # reading Marshal.GetLastWin32Error from PowerShell 5.1 yielded a clobbered 203 instead
    # of the real sharing violation (32), turning every locked file into a hard failure.
    $code = if ($WasExisting) {
        # ReplaceFileW gets NO flags: REPLACEFILE_WRITE_THROUGH (0x1) is deprecated and must never be passed.
        [RinCastSetup.NativeMove]::ReplaceFileW($lpT, $lpS, $null, $REPLACEFILE_NONE, [IntPtr]::Zero, [IntPtr]::Zero)
    } else {
        [RinCastSetup.NativeMove]::MoveFileExW($lpS, $lpT, ($MOVEFILE_REPLACE_EXISTING -bor $MOVEFILE_WRITE_THROUGH))
    }
    if ($code -eq 0) { return 0 }
    if ($script:busyErrorCodes -contains $code) { return $code }
    $who = ''
    try { if ('RinCastSetup.LockInfo' -as [type]) { $who = [RinCastSetup.LockInfo]::Who($lpT) } } catch {}
    throw "Could not place '$Target' atomically (win32=$code)$(if ($who) { "; locked by: $who" })"
}

# File-install rollback state. Files are staged to a same-volume tree and backed up
# before anything in $InstallDir is replaced; if the replacement fails, the trap restores
# the originals in reverse order and removes the newly added files.
$script:fileInstallPlan = @()
$script:fileInstallCommitted = $false
$script:stagingDir = $null
$script:backupDir = $null
$script:rollbackProblems = $false
$script:createdTargetDirs = @()

function Undo-FileInstall {
    if ($script:fileInstallCommitted) { return }
    # Tree cleanup below must run even when the plan is empty or never got assembled: the
    # staging tree is created before the first entry and would otherwise leak on every early
    # failure (r33 P2).
    if ($script:fileInstallPlan -and $script:fileInstallPlan.Count -gt 0) {
        for ($i = $script:fileInstallPlan.Count - 1; $i -ge 0; $i--) {
            $entry = $script:fileInstallPlan[$i]
            # Only entries that actually moved onto the target need undoing; anything before
            # them in the plan never touched $InstallDir.
            if (-not $entry.PSObject.Properties['Replaced'] -or -not $entry.Replaced) { continue }
            try {
                $hasBackup = $entry.PSObject.Properties['WasExisting'] -and $entry.WasExisting
                if ($hasBackup) {
                    if (-not (Test-Path -LiteralPath $entry.Backup)) {
                        $script:rollbackProblems = $true
                        Warn "Rollback backup '$($entry.Backup)' for '$($entry.Rel)' is missing; '$($entry.Target)' cannot be restored."
                        continue
                    }
                    $parent = Split-Path -Parent $entry.Target
                    if (-not (Test-Path -LiteralPath $parent)) { [System.IO.Directory]::CreateDirectory($parent) | Out-Null }
                    Move-Item -LiteralPath $entry.Backup -Destination $entry.Target -Force -ErrorAction Stop
                } elseif ($entry.PSObject.Properties['Target'] -and (Test-Path -LiteralPath $entry.Target)) {
                    Remove-Item -LiteralPath $entry.Target -Force -ErrorAction Stop
                }
            } catch {
                $script:rollbackProblems = $true
                if ($hasBackup) {
                    Warn "Rollback could not restore '$($entry.Rel)'; backup kept at '$($entry.Backup)': $($_.Exception.Message)"
                } else {
                    Warn "Rollback could not remove newly added file '$($entry.Rel)': $($_.Exception.Message)"
                }
            }
        }
    }
    # Directories the replace phase had to create go last, deepest first, and only while empty.
    for ($i = $script:createdTargetDirs.Count - 1; $i -ge 0; $i--) {
        try {
            $d = $script:createdTargetDirs[$i]
            if ((Test-Path -LiteralPath $d) -and -not @(Get-ChildItem -LiteralPath $d -Force -ErrorAction Stop)) {
                [System.IO.Directory]::Delete($d)
            }
        } catch {}
    }
    # The staging tree can always go; the backup tree stays when an original could not be restored.
    try {
        if ($script:stagingDir -and (Test-Path -LiteralPath $script:stagingDir)) {
            Remove-Item -LiteralPath $script:stagingDir -Recurse -Force -ErrorAction Stop
        }
    } catch {
        Warn "Could not remove staging directory '$($script:stagingDir)': $($_.Exception.Message)"
    }
    if ($script:rollbackProblems) {
        Warn "File install was rolled back; originals are kept in '$($script:backupDir)' and were not removed."
    } else {
        try {
            if ($script:backupDir -and (Test-Path -LiteralPath $script:backupDir)) {
                Remove-Item -LiteralPath $script:backupDir -Recurse -Force -ErrorAction Stop
            }
        } catch {
            Warn "Could not remove backup directory '$($script:backupDir)': $($_.Exception.Message)"
        }
    }
}

$script:serviceDisabledByInstall = $false
$script:serviceOrigStartType = $null
$script:serviceWasRunning = $false

function Remove-InstallServiceState {
    try {
        $statePath = Join-Path (Join-Path $env:ProgramData 'RinCast') 'install-service-state.txt'
        if (Test-Path -LiteralPath $statePath) {
            $item = Get-Item -LiteralPath $statePath -Force -ErrorAction Stop
            if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -eq 0) {
                Remove-Item -LiteralPath $statePath -Force -ErrorAction SilentlyContinue
            }
        }
    } catch {}
}

function New-AdminOnlyStateFileAcl([System.Security.Principal.SecurityIdentifier]$sysSid, [System.Security.Principal.SecurityIdentifier]$admSid) {
    $acl = [System.Security.AccessControl.FileSecurity]::new()
    $acl.SetOwner($admSid)
    $acl.SetAccessRuleProtection($true, $false)
    $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($sysSid, [System.Security.AccessControl.FileSystemRights]::FullControl, [System.Security.AccessControl.AccessControlType]::Allow))
    $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($admSid, [System.Security.AccessControl.FileSystemRights]::FullControl, [System.Security.AccessControl.AccessControlType]::Allow))
    return $acl
}

function New-InstalledFileAcl {
    $sysSid = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-18')
    $admSid = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-32-544')
    $acl = [System.Security.AccessControl.FileSecurity]::new()
    $acl.SetOwner($admSid)
    # ReplaceFileW keeps the replaced file's old security descriptor. Make the post-install DACL
    # canonical instead of inheriting an upgrade's legacy admin-only (or otherwise broken) ACL.
    $acl.SetAccessRuleProtection($true, $false)
    $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($sysSid, [System.Security.AccessControl.FileSystemRights]::FullControl, [System.Security.AccessControl.AccessControlType]::Allow))
    $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($admSid, [System.Security.AccessControl.FileSystemRights]::FullControl, [System.Security.AccessControl.AccessControlType]::Allow))
    foreach ($sid in @(
        [System.Security.Principal.SecurityIdentifier]::new('S-1-5-32-545'),
        [System.Security.Principal.SecurityIdentifier]::new('S-1-15-2-1'),
        [System.Security.Principal.SecurityIdentifier]::new('S-1-15-2-2')
    )) {
        $acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($sid, [System.Security.AccessControl.FileSystemRights]::ReadAndExecute, [System.Security.AccessControl.AccessControlType]::Allow))
    }
    return $acl
}

function Assert-InstalledFileReadAcl([string]$Path) {
    $acl = Get-Acl -LiteralPath $Path -ErrorAction Stop
    $readMask = [int][System.Security.AccessControl.FileSystemRights]::ReadAndExecute
    foreach ($sid in @('S-1-5-32-545', 'S-1-15-2-1', 'S-1-15-2-2')) {
        $allowed = $false
        $rules = $acl.GetAccessRules($true, $false, [System.Security.Principal.SecurityIdentifier])
        foreach ($rule in @($rules)) {
            $ruleSid = $rule.IdentityReference.Value
            if ($ruleSid -ne $sid) { continue }
            if ($rule.AccessControlType -eq [System.Security.AccessControl.AccessControlType]::Deny -and
                (([int]$rule.FileSystemRights -band $readMask) -ne 0)) {
                throw "Installed file has a read Deny ACE for $sid`: $Path"
            }
            if ($rule.AccessControlType -eq [System.Security.AccessControl.AccessControlType]::Allow -and
                ($rule.PropagationFlags -band [System.Security.AccessControl.PropagationFlags]::InheritOnly) -eq 0 -and
                (([int]$rule.FileSystemRights -band $readMask) -eq $readMask)) {
                $allowed = $true
            }
        }
        if (-not $allowed) { throw "Installed file is not readable by $sid`: $Path" }
    }
}

function Set-AdminOnlyAclWithTakeown([string]$LiteralPath, [System.Security.AccessControl.FileSystemSecurity]$AclObject) {
    try {
        Set-Acl -LiteralPath $LiteralPath -AclObject $AclObject -ErrorAction Stop
    } catch [System.UnauthorizedAccessException] {
        # A standard user can pre-create %ProgramData%\RinCast and strip Administrators'
        # WRITE_OWNER/WRITE_DAC. takeown.exe enables SeTakeOwnershipPrivilege itself; once the
        # Owner is Administrators, the Owner's implicit WRITE_DAC lets the second Set-Acl write
        # the protected DACL. Re-check for a reparse point before handing the path to takeown.
        $item = Get-Item -LiteralPath $LiteralPath -Force -ErrorAction Stop
        if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { throw }
        $takeown = Join-Path $env:SystemRoot 'System32\takeown.exe'
        if (-not (Test-Path -LiteralPath $takeown)) { throw }
        & $takeown /F $LiteralPath /A | Out-Null
        if ($LASTEXITCODE -ne 0) { throw }
        Set-Acl -LiteralPath $LiteralPath -AclObject $AclObject -ErrorAction Stop
    }
}

function Write-InstallServiceState {
    try {
        $dir = Join-Path $env:ProgramData 'RinCast'
        if (-not (Test-Path -LiteralPath $dir)) {
            New-Item -ItemType Directory -Force -Path $dir | Out-Null
        }
        $dirItem = Get-Item -LiteralPath $dir -Force -ErrorAction Stop
        if (($dirItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { throw "Refusing reparse point: $dir" }
        $sysSid = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-18')
        $admSid = [System.Security.Principal.SecurityIdentifier]::new('S-1-5-32-544')
        # A standard user can pre-create %ProgramData%\RinCast. Take ownership and lock the folder
        # to SYSTEM + Admins BEFORE writing the state file, so no TOCTOU/reparse swap window remains;
        # SetOwner is also required by setup.cpp IsAdminOnlyHandleAcl for crash recovery.
        # Must be DirectorySecurity: a fresh FileSecurity() is non-container, so AddAccessRule
        # rejects any InheritanceFlags with "No flags can be set. Parameter name: inheritanceFlags".
        $dirAcl = [System.Security.AccessControl.DirectorySecurity]::new()
        $dirAcl.SetOwner($admSid)
        $dirAcl.SetAccessRuleProtection($true, $false)
        $dirInherit = [System.Security.AccessControl.InheritanceFlags]::ContainerInherit -bor [System.Security.AccessControl.InheritanceFlags]::ObjectInherit
        $dirAcl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($sysSid, [System.Security.AccessControl.FileSystemRights]::FullControl, $dirInherit, [System.Security.AccessControl.PropagationFlags]::None, [System.Security.AccessControl.AccessControlType]::Allow))
        $dirAcl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new($admSid, [System.Security.AccessControl.FileSystemRights]::FullControl, $dirInherit, [System.Security.AccessControl.PropagationFlags]::None, [System.Security.AccessControl.AccessControlType]::Allow))
        Set-AdminOnlyAclWithTakeown $dir $dirAcl
        Assert-AdminOnlyPathAcl $dir
        $statePath = Join-Path $dir 'install-service-state.txt'
        # Get-Item -Force reads the directory entry itself, so a dangling symlink (which
        # Test-Path would resolve to $false) is still caught as a reparse point.
        $fileItem = Get-Item -LiteralPath $statePath -Force -ErrorAction SilentlyContinue
        if ($null -ne $fileItem) {
            if (($fileItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { throw "Refusing reparse point: $statePath" }
            Set-AdminOnlyAclWithTakeown $statePath (New-AdminOnlyStateFileAcl $sysSid $admSid)
        }
        $start = if ($script:serviceOrigStartType) { $script:serviceOrigStartType } else { '' }
        $running = if ($script:serviceWasRunning) { '1' } else { '0' }
        Set-Content -LiteralPath $statePath -Value @("service=RinCastService", "start=$start", "running=$running") -Encoding ASCII -ErrorAction Stop
        Set-AdminOnlyAclWithTakeown $statePath (New-AdminOnlyStateFileAcl $sysSid $admSid)
        # Single-node check on the folder and the state file (no parent walk: ProgramData/root carry
        # inherited Users/Authenticated Users rules that this script must not tighten).
        try {
            Assert-AdminOnlyPathAcl $dir
            Assert-AdminOnlyPathAcl $statePath
        } catch {
            Warn "Installer state ACL is not admin-only [$($_.Exception.Message)]"
            $script:issues += 'Installer state ACL'
        }
    } catch {
        Warn "Write-InstallServiceState failed [$(Get-ErrorAt $_), $($_.Exception.GetType().Name), $(Get-ErrorDetail $_.Exception)]: $($_.Exception.Message)"
        $script:issues += 'Installer state write'
    }
}

function Get-ServiceScStartType([string]$Name) {
    try {
        if ($Name -match '^[A-Za-z0-9_-]+$') {
            $regPath = "HKLM:\SYSTEM\CurrentControlSet\Services\$Name"
            $props = Get-ItemProperty -LiteralPath $regPath -ErrorAction Stop
            if ($null -ne $props.Start) {
                switch ([int]$props.Start) {
                    2 {
                        $delayed = 0
                        try { $delayed = [int]$props.DelayedAutostart } catch { $delayed = 0 }
                        if ($delayed -eq 1) { return 'delayed-auto' }
                        return 'auto'
                    }
                    3 { return 'demand' }
                    4 { return 'disabled' }
                }
            }
        }
    } catch {}
    try {
        $qc = (& sc.exe qc $Name 2>$null) -join "`n"
        if ($LASTEXITCODE -eq 0 -and $qc) {
            if ($qc -match 'START_TYPE\s*:\s*2\b.*DELAYED') { return 'delayed-auto' }
            if ($qc -match 'START_TYPE\s*:\s*2\b') { return 'auto' }
            if ($qc -match 'START_TYPE\s*:\s*3\b') { return 'demand' }
            if ($qc -match 'START_TYPE\s*:\s*4\b') { return 'disabled' }
        }
    } catch {}
    try {
        $s = Get-Service -Name $Name -ErrorAction SilentlyContinue
        if ($s -and $s.PSObject.Properties['StartType']) {
            switch ("$($s.StartType)") {
                'Automatic' { return 'auto' }
                'Manual'    { return 'demand' }
                'Disabled'  { return 'disabled' }
            }
        }
    } catch {}
    return $null
}

function Restore-ServiceAfterFailedInstall {
    Restore-ServiceStartType
    if ($script:serviceWasRunning) {
        try {
            Start-Service -Name 'RinCastService' -ErrorAction Stop
        } catch {
            Write-Warning "Could not restart RinCastService after the failed install."
        }
    }
}

function Restore-ServiceStartType {
    if ($script:serviceDisabledByInstall -and $script:serviceOrigStartType) {
        $restored = $false
        try {
            $global:LASTEXITCODE = 0
            & sc.exe config RinCastService start= $script:serviceOrigStartType 2>$null | Out-Null
            $restored = ($LASTEXITCODE -eq 0)
        } catch {}
        if ($restored) {
            $script:serviceDisabledByInstall = $false
            Remove-InstallServiceState
        } else {
            Write-Warning "Could not restore RinCastService start type to $($script:serviceOrigStartType)."
        }
    }
}

trap {
    $err = $_
    Undo-FileInstall
    # Starting the LocalSystem service against a file set that could not be fully restored is
    # worse than leaving it stopped: it would load whichever half-swapped binaries remain
    # (r33 P1-4). Only restart after a clean rollback.
    if (-not $script:rollbackProblems) {
        Restore-ServiceAfterFailedInstall
    } else {
        Write-Host '   Rollback was incomplete; RinCastService is left stopped.' -ForegroundColor Yellow
    }
    Write-Host "`nRinCast was not installed: $($err.Exception.Message) [at $(Get-ErrorAt $err), $($err.Exception.GetType().Name), $(Get-ErrorDetail $err.Exception)]" -ForegroundColor Red
    exit 1
}

if ([string]::IsNullOrWhiteSpace($InstallDir)) {
    throw 'InstallDir cannot be empty.'
}
# A '%' in the install dir would be silently rewritten wherever the stored path is later
# expanded (firewall program paths, registry values), pointing at a different file than the
# one checked here (r33 P2).
if ($InstallDir -match '["%\x00-\x1F]') {
    throw "InstallDir contains invalid characters (quotes, percent signs or control codes): $InstallDir"
}
$InstallDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($InstallDir).TrimEnd('\')
# Bind residue names to this target: the sweep below may only delete trees that provably
# belong to a previous run against the same InstallDir (r33 P1-2).
$shaInstaller = [System.Security.Cryptography.SHA256]::Create()
$script:installHash = ([BitConverter]::ToString($shaInstaller.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($InstallDir.ToLowerInvariant())))).Replace('-', '').Substring(0, 12).ToLowerInvariant()

if (-not (Test-Path -LiteralPath (Join-Path $source 'RinCast Streamer.exe'))) {
    throw "RinCast Streamer.exe isn't next to install.ps1. Unpack the whole release zip first."
}

# uninstall.ps1 removes the whole install folder, so never adopt one that holds other files.
# A sentinel does not make the folder safe: a user who dropped their own files into an
# existing install folder would lose them to the uninstaller's recursive delete, so the
# check runs whether or not one is there. The two sentinels themselves are ours.
$sentinel = Join-Path $InstallDir $sentinelName
$tempSentinel = Join-Path $InstallDir $tempSentinelName
$hadSentinel = (Test-Path -LiteralPath $sentinel)
if ($InstallDir -eq [IO.Path]::GetPathRoot($InstallDir).TrimEnd('\')) {
    throw "Choose a folder for RinCast, not the root of a drive ($InstallDir)."
}
if (Test-Path -LiteralPath $InstallDir) {
    $known = $packageItems + @($sentinelName, $tempSentinelName, 'desktop.ini', 'Thumbs.db')
    if ($hadSentinel) { $known += $legacyItems }
    $existing = @(Get-ChildItem -LiteralPath $InstallDir -Force)
    # Our own (hash-bound) staging/backup trees are residue to be swept, not user files.
    $unknown = @($existing | Where-Object {
        ($known -notcontains $_.Name) -and ($_.Name -notlike '*.in-use-*') -and
        ($_.Name -notlike ".rincast-staging-$($script:installHash)-*") -and
        ($_.Name -notlike ".rincast-backup-$($script:installHash)-*")
    })
    if ($unknown.Count -gt 0) {
        $names = ($unknown | Select-Object -First 5 -ExpandProperty Name) -join ', '
        throw "$InstallDir already contains other files ($names). Move them out, or choose an empty folder."
    }
}

$versionFile = Join-Path $source 'VERSION'
$version = if (Test-Path -LiteralPath $versionFile) { (Get-Content -LiteralPath $versionFile -TotalCount 1).Trim() } else { '0.0.0' }

function Assert-AdminOnlyPathAcl([string]$path, [switch]$WalkParents) {
    $resolved = [System.IO.Path]::GetFullPath($path).TrimEnd('\')
    if ($resolved.StartsWith('\\')) {
        throw "Refusing to install LocalSystem service in '$path' (UNC/network paths are not allowed). Please install to '$env:ProgramFiles\RinCast'."
    }
    $trustedSids = @(
        'S-1-5-18',                                                              # NT AUTHORITY\SYSTEM
        'S-1-5-32-544',                                                          # BUILTIN\Administrators
        'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464'         # NT SERVICE\TrustedInstaller
    )
    # Exact write/delete/ACL-mutation bits only (NEVER include Read/Execute/Synchronize bits from Modify/FullControl).
    # WriteData(0x2) | AppendData(0x4) | WriteEA(0x10) | DeleteChild(0x40) | WriteAttr(0x100) |
    # Delete(0x10000) | WRITE_DAC(0x40000) | WRITE_OWNER(0x80000) | GENERIC_ALL(0x10000000) | GENERIC_WRITE(0x40000000)
    $writeMask = 0x500D0156
    # Drive root (e.g. C:\) grants Authenticated Users AppendData (create new root folders) by Windows default,
    # which cannot rename/delete existing protected folders like C:\Program Files.
    $rootWriteMask = 0x500D0042
    $checkOne = {
        param([string]$target, [bool]$isRoot, [bool]$checkInheritable)
        $item = Get-Item -LiteralPath $target -Force -ErrorAction Stop
        if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
            throw "Refusing to install LocalSystem service in '$target' (path is a reparse point). Please install to '$env:ProgramFiles\RinCast'."
        }
        $acl = Get-Acl -LiteralPath $target -ErrorAction Stop
        $ownerSid = $null
        try {
            $ownerSid = ([System.Security.Principal.NTAccount]$acl.Owner).Translate([System.Security.Principal.SecurityIdentifier]).Value
        } catch {
            try { $ownerSid = $acl.GetOwner([System.Security.Principal.SecurityIdentifier]).Value } catch {}
        }
        if (-not $ownerSid -or ($trustedSids -notcontains $ownerSid)) {
            throw "Refusing to install LocalSystem service in '$target' (owner is '$($acl.Owner)', not Administrators/SYSTEM). Please install to '$env:ProgramFiles\RinCast'."
        }
        $rules = @($acl.Access)
        if ($rules.Count -eq 0) {
            throw "Refusing to install LocalSystem service in '$target' (missing or empty DACL). Please install to '$env:ProgramFiles\RinCast'."
        }
        $mask = if ($isRoot) { $rootWriteMask } else { $writeMask }
        foreach ($rule in $rules) {
            if ($rule.AccessControlType -ne [System.Security.AccessControl.AccessControlType]::Allow) { continue }
            $isInheritOnly = (($rule.PropagationFlags -band [System.Security.AccessControl.PropagationFlags]::InheritOnly) -ne 0)
            if ($isInheritOnly) {
                $inheritable = (($rule.InheritanceFlags -band ([System.Security.AccessControl.InheritanceFlags]::ContainerInherit -bor [System.Security.AccessControl.InheritanceFlags]::ObjectInherit)) -ne 0)
                if (-not $checkInheritable -or -not $inheritable) { continue }
            }
            $sid = $null
            try {
                $sid = $rule.IdentityReference.Translate([System.Security.Principal.SecurityIdentifier]).Value
            } catch {
                $sid = $null
            }
            # CREATOR OWNER is a placeholder ONLY meaningful as an inherit-only entry; a
            # non-inherit-only S-1-3-0 ACE on the path itself grants the creating user write
            # access and must not be skipped (r33 P2).
            if ($sid -eq 'S-1-3-0' -and $isInheritOnly) { continue }
            $effectiveMask = if ($isInheritOnly) { $writeMask } else { $mask }
            if ((-not $sid -or ($trustedSids -notcontains $sid)) -and (([int]$rule.FileSystemRights -band $effectiveMask) -ne 0)) {
                throw "Refusing to install LocalSystem service in '$target' (writable by $($rule.IdentityReference)). Please install to '$env:ProgramFiles\RinCast'."
            }
        }
    }

    $cur = $resolved
    if (-not $WalkParents) {
        if (Test-Path -LiteralPath $cur) { & $checkOne $cur $false $false }
        return
    }
    $targetExists = Test-Path -LiteralPath $resolved
    # Walk up to the first existing directory, then validate every directory up to drive root.
    while ($cur) {
        $probe = if ($cur -match '^[A-Za-z]:$') { "$cur\" } else { $cur }
        if (Test-Path -LiteralPath $probe) { break }
        $parent = Split-Path -Parent $cur
        if (-not $parent -or $parent -eq $cur) { break }
        $cur = $parent.TrimEnd('\')
    }
    $root = [IO.Path]::GetPathRoot($resolved).TrimEnd('\')
    $firstExisting = $true
    while ($cur) {
        $isRoot = ($cur -ieq $root)
        $probe = if ($isRoot) { "$root\" } else { $cur }
        $checkInheritable = (-not $targetExists) -and $firstExisting
        if (Test-Path -LiteralPath $probe) { & $checkOne $probe $isRoot $checkInheritable }
        $firstExisting = $false
        if ($isRoot) { break }
        $parent = Split-Path -Parent $cur
        if (-not $parent -or $parent -eq $cur) { break }
        $cur = $parent.TrimEnd('\')
    }
}

function Test-AdminOnlyPathAcl([string]$Path) {
    if ([string]::IsNullOrWhiteSpace($Path) -or -not (Test-Path -LiteralPath $Path)) { return $false }
    $allowedOwners = @(
        'S-1-5-18',                                                              # NT AUTHORITY\SYSTEM
        'S-1-5-32-544',                                                          # BUILTIN\Administrators
        'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464'         # NT SERVICE\TrustedInstaller
    )
    $allowedWriters = $allowedOwners + @('S-1-3-0')                              # CREATOR OWNER
    $cur = try { [System.IO.Path]::GetFullPath($Path).TrimEnd('\') } catch { return $false }
    if ($cur.StartsWith('\\')) { return $false }
    if ($cur -match '^[A-Za-z]:$') { $cur += '\' }
    $root = [System.IO.Path]::GetPathRoot($cur)
    while ($true) {
        $item = Get-Item -LiteralPath $cur -Force -ErrorAction SilentlyContinue
        if (-not $item) { return $false }
        if ($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) { return $false }
        $acl = Get-Acl -LiteralPath $cur -ErrorAction SilentlyContinue
        if (-not $acl) { return $false }
        $ownerSid = try { $acl.GetOwner([System.Security.Principal.SecurityIdentifier]).Value } catch { $null }
        if (-not $ownerSid -or ($allowedOwners -notcontains $ownerSid)) { return $false }
        $isRoot = ($cur.TrimEnd('\') -ieq $root.TrimEnd('\'))
        $writeMask = if ($isRoot) { 0x500D0042 } else { 0x500D0156 }
        $rules = @($acl.Access)
        if ($rules.Count -eq 0) { return $false }
        foreach ($rule in $rules) {
            if ($rule.AccessControlType -ne [System.Security.AccessControl.AccessControlType]::Allow) { continue }
            if ($rule.PropagationFlags -band [System.Security.AccessControl.PropagationFlags]::InheritOnly) { continue }
            $sid = try { $rule.IdentityReference.Translate([System.Security.Principal.SecurityIdentifier]).Value } catch { '' }
            if ($allowedWriters -contains $sid) { continue }
            if (([int]$rule.FileSystemRights) -band $writeMask) { return $false }
        }
        if ($isRoot) { break }
        $parent = Split-Path -Parent $cur
        if (-not $parent -or $parent -ieq $cur) { break }
        $cur = $parent
    }
    return $true
}

# Pre-flight ACL check BEFORE stopping services or copying any files.
if ($isAdmin) {
    Assert-AdminOnlyPathAcl $InstallDir -WalkParents
}

# Remember any legacy per-user install location so we can clean up the old program folder after upgrade.
$legacyUserUn = 'HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\RinCast'
$legacyInstallDir = (Get-ItemProperty -LiteralPath $legacyUserUn -ErrorAction SilentlyContinue).InstallLocation
if ($legacyInstallDir) { $legacyInstallDir = $legacyInstallDir.TrimEnd('\') }
$prevMachineUn = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\RinCast'
$prevMachineInstallDir = (Get-ItemProperty -LiteralPath $prevMachineUn -ErrorAction SilentlyContinue).InstallLocation
if ($prevMachineInstallDir) { $prevMachineInstallDir = $prevMachineInstallDir.TrimEnd('\') }

# 1. Files -------------------------------------------------------------------
Step "Copying files to $InstallDir"
if ($isAdmin) {
    $svc = Get-Service -Name 'RinCastService' -ErrorAction SilentlyContinue
    if ($svc) { $script:serviceOrigStartType = Get-ServiceScStartType 'RinCastService' }
    if ($svc -and $svc.Status -ne 'Stopped') {
        $script:serviceWasRunning = $true
        Write-InstallServiceState
        try {
            Stop-Service -Name 'RinCastService' -Force -ErrorAction Stop
            $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(20))
        } catch {
            Warn "Graceful stop of RinCastService did not finish in time ($($_.Exception.Message)); terminating service process."
        }
        $svc = Get-Service -Name 'RinCastService' -ErrorAction SilentlyContinue
        if ($svc -and $svc.Status -ne 'Stopped') {
            # Disable auto-start before force-kill so SCM recovery cannot respawn the service mid-copy.
            $script:serviceOrigStartType = Get-ServiceScStartType 'RinCastService'
            $global:LASTEXITCODE = 0
            & sc.exe config RinCastService start= disabled | Out-Null
            if ($LASTEXITCODE -eq 0) {
                if (-not $script:serviceOrigStartType) { $script:serviceOrigStartType = 'delayed-auto' }
                if ($script:serviceOrigStartType -ne 'disabled') {
                    $script:serviceDisabledByInstall = $true
                }
            }
            Write-InstallServiceState
            $svcProcs = @(Get-Process -Name 'RinCast Service' -ErrorAction SilentlyContinue)
            if ($svcProcs) {
                $svcProcs | Stop-Process -Force -ErrorAction SilentlyContinue
                $null = Wait-ProcessesExit -Names @('RinCast Service') -TimeoutSeconds 8
            }
            $svc = Get-Service -Name 'RinCastService' -ErrorAction SilentlyContinue
            if ($svc -and $svc.Status -ne 'Stopped') {
                try { $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(5)) } catch {}
                $svc = Get-Service -Name 'RinCastService' -ErrorAction SilentlyContinue
            }
            if ($svc -and $svc.Status -ne 'Stopped') {
                throw "Could not stop RinCastService (current status: $($svc.Status)). Please stop it in Services or reboot and try again."
            }
        }
    }
}
# SteamVR keeps RinCast's driver loaded, so it has to close too, or copying the driver fails
# halfway through and leaves old and new files mixed.
$killNames = @('RinCast Service', 'RinCast Streamer', 'RinCast Capture', 'vrserver', 'vrmonitor', 'vrcompositor', 'vrdashboard', 'vrwebhelper', 'vrstartup')
$running = @(Get-Process -Name $killNames -ErrorAction SilentlyContinue)
if ($running | Where-Object ProcessName -like 'vr*') { Write-Host '   SteamVR is closing to update its RinCast driver.' }
if ($running) {
    foreach ($proc in $running) { try { $null = $proc.CloseMainWindow() } catch {} }
    $null = Wait-ProcessesExit -Names $killNames -TimeoutSeconds 2
    $remaining = @(Get-Process -Name $killNames -ErrorAction SilentlyContinue)
    if ($remaining) {
        $remaining | Stop-Process -Force -ErrorAction SilentlyContinue
        # Windows keeps the exe locked until the process has really gone.
        $null = Wait-ProcessesExit -Names $killNames -TimeoutSeconds 8
    }
    $stuck = @(Get-Process -Name $killNames -ErrorAction SilentlyContinue)
    if ($stuck) {
        $names = ($stuck | Select-Object -ExpandProperty ProcessName -Unique) -join ', '
        throw "Could not close $names (running with administrator rights?). Please quit $names from the system tray, or right-click RinCast Setup and choose Run as Administrator."
    }
}
Start-Sleep -Milliseconds 500
[System.IO.Directory]::CreateDirectory($InstallDir) | Out-Null
# Write a temporary sentinel before copying so an interrupted install can always be recovered or cleaned up.
if (-not (Test-Path -LiteralPath $sentinel)) {
    Set-Content -LiteralPath $tempSentinel -Value 'RinCast installation in progress.' -Encoding Ascii
}
if ($source.TrimEnd('\') -ine $InstallDir) {
    # Clean up any prior .in-use-* leftovers that are no longer locked.
    Get-ChildItem -LiteralPath $InstallDir -Recurse -File -Filter '*.in-use-*' -ErrorAction SilentlyContinue |
        ForEach-Object { Remove-Item -LiteralPath $_.FullName -Force -ErrorAction SilentlyContinue }
    $installParent = Split-Path -Parent $InstallDir
    # The .rincast-staging-* / .rincast-backup-* trees normally sit next to $InstallDir; when that
    # parent is not itself admin-only (anyone could watch or swap our trees there) they go inside
    # $InstallDir instead. Residue from a crashed run is swept by Remove-OwnResidue: own hash
    # prefix + older than a day + admin-only ACL, never a blind Remove-Item -Recurse (r33 P1-2).
    $script:stagingBase = if (-not $isAdmin -or (Test-AdminOnlyPathAcl $installParent)) { $installParent } else { $InstallDir }
    # Staging only buys atomicity on the target volume; across volumes the move degrades to a
    # copy, so refuse instead of pretending (r33 P1-1).
    if ('RinCastSetup.NativeMove' -as [type]) {
        $volTarget = New-Object System.Text.StringBuilder 261
        $volStaging = New-Object System.Text.StringBuilder 261
        if ([RinCastSetup.NativeMove]::GetVolumePathNameW($InstallDir, $volTarget, 261) -and
            [RinCastSetup.NativeMove]::GetVolumePathNameW($script:stagingBase, $volStaging, 261) -and
            $volTarget.ToString() -and $volStaging.ToString() -and
            $volTarget.ToString().TrimEnd('\') -ine $volStaging.ToString().TrimEnd('\')) {
            throw "Staging base '$script:stagingBase' is on a different volume than '$InstallDir'."
        }
    } elseif ($isAdmin) {
        throw 'Kernel32 staging helpers are unavailable; refusing a non-atomic install as administrator.'
    }
    Remove-OwnResidue $installParent
    if ($script:stagingBase -ine $installParent) { Remove-OwnResidue $InstallDir }
    $script:scheduledInUseCleanup = $false
    # 1. Build the plan: every file this package places, relative to $InstallDir.
    $plan = @()
    foreach ($item in $packageItems) {
        $from = Join-Path $source $item
        if (-not (Test-Path -LiteralPath $from)) { continue }
        if (Test-Path -LiteralPath $from -PathType Container) {
            $fromItem = Get-Item -LiteralPath $from -Force -ErrorAction Stop
            if (($fromItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { throw "Refusing reparse point in the package: $from" }
            foreach ($f in (Get-ChildItem -LiteralPath $from -Recurse -File)) {
                # Staging a file that is itself a link (or below one) would hash the link target,
                # not package content (r33 P1-1).
                if (($f.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { throw "Refusing reparse point in the package: $($f.FullName)" }
                # Relative to the package root, not to the item folder: 'driver' and 'ui'
                # files must land under $InstallDir\driver\... and $InstallDir\ui\...
                # (relative to $from they lost the top-level folder, were written into the
                # install root, and then deleted by the legacy cleanup below as leftovers).
                $rel = $f.FullName.Substring($source.Length).TrimStart('\')
                Assert-NoReparseChain $f.FullName $from
                $plan += [pscustomobject]@{ Rel = $rel; Source = $f.FullName }
            }
        } else {
            $fromItem = Get-Item -LiteralPath $from -Force -ErrorAction Stop
            if (($fromItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { throw "Refusing reparse point in the package: $from" }
            $plan += [pscustomobject]@{ Rel = $item; Source = $from }
        }
    }
    # 2. Stage everything to a same-volume tree, verifying size then hash before touching $InstallDir.
    # GUID names bound to the target's hash: predictable PID/tick names leak and collide, and the
    # residue sweep needs the hash to prove a tree belongs to this InstallDir (r33 P1-1).
    $script:stagingDir = Join-Path $script:stagingBase (".rincast-staging-$($script:installHash)-$([Guid]::NewGuid().ToString('N'))")
    $script:backupDir = Join-Path $script:stagingBase (".rincast-backup-$($script:installHash)-$([Guid]::NewGuid().ToString('N'))")
    New-ProtectedTree $script:stagingDir $isAdmin
    New-ProtectedTree $script:backupDir $isAdmin
    foreach ($entry in $plan) {
        $stage = Join-Path $script:stagingDir $entry.Rel
        $stageParent = Split-Path -Parent $stage
        if (-not (Test-Path -LiteralPath $stageParent)) { [System.IO.Directory]::CreateDirectory($stageParent) | Out-Null }
        Copy-Item -LiteralPath $entry.Source -Destination $stage -Force -ErrorAction Stop
        $srcItem = Get-Item -LiteralPath $entry.Source -Force
        $stageItem = Get-Item -LiteralPath $stage -Force
        if ($srcItem.Length -ne $stageItem.Length) { throw "Staged file '$($entry.Rel)' size mismatch ($($srcItem.Length) vs $($stageItem.Length))." }
        $srcHash = (Get-FileHash -LiteralPath $entry.Source -Algorithm SHA256).Hash
        $stageHash = (Get-FileHash -LiteralPath $stage -Algorithm SHA256).Hash
        if ($srcHash -ne $stageHash) { throw "Staged file '$($entry.Rel)' hash mismatch." }
        $entry | Add-Member -NotePropertyName Stage -NotePropertyValue $stage
    }
    # 3. Back up any existing target by relative path, before replacing anything.
    foreach ($entry in $plan) {
        $target = Join-Path $InstallDir $entry.Rel
        # Get-Item -Force sees the directory entry itself, so a dangling symlink counts as
        # existing and is refused below, instead of Test-Path resolving it away and the
        # replace writing through the link (r33 P2).
        $existingItem = Get-Item -LiteralPath $target -Force -ErrorAction SilentlyContinue
        $existing = $null -ne $existingItem
        $entry | Add-Member -NotePropertyName Target -NotePropertyValue $target
        $entry | Add-Member -NotePropertyName WasExisting -NotePropertyValue $existing
        if ($existing) {
            if (($existingItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { throw "Refusing reparse point: $target" }
            Assert-NoReparseChain $target $InstallDir
            $backup = Join-Path $script:backupDir $entry.Rel
            $backupParent = Split-Path -Parent $backup
            if (-not (Test-Path -LiteralPath $backupParent)) { [System.IO.Directory]::CreateDirectory($backupParent) | Out-Null }
            Copy-Item -LiteralPath $target -Destination $backup -Force -ErrorAction Stop
            $entry | Add-Member -NotePropertyName Backup -NotePropertyValue $backup
        } else {
            $entry | Add-Member -NotePropertyName Backup -NotePropertyValue $null
        }
    }
    $script:fileInstallPlan = $plan
    # 4. Replace in plan order; a locked destination is renamed aside, then retried.
    foreach ($entry in $plan) {
        $target = $entry.Target
        $targetParent = Split-Path -Parent $target
        if (-not (Test-Path -LiteralPath $targetParent)) {
            [System.IO.Directory]::CreateDirectory($targetParent) | Out-Null
            $script:createdTargetDirs += $targetParent
        }
        $rc = Place-Stage $entry.Stage $target ([bool]$entry.WasExisting)
        if ($rc -eq 0) {
            $entry | Add-Member -NotePropertyName Replaced -NotePropertyValue $true
            continue
        }
        # Only busy codes land here (Place-Stage throws on the rest). A brand-new path has
        # nothing legitimate to move aside, so fail it instead of guessing.
        if (-not $entry.WasExisting) {
            $lockers = ''
            try { if ('RinCastSetup.LockInfo' -as [type]) { $lockers = [RinCastSetup.LockInfo]::Who((ConvertTo-ExtendedPath $target)) } } catch {}
            throw "Could not place new file '$($entry.Rel)' (win32=$rc)$(if ($lockers) { '; locked by: ' + $lockers })."
        }
        $inUse = "$target.in-use-$PID-$([Guid]::NewGuid().ToString('N').Substring(0,8))"
        Move-Item -LiteralPath $target -Destination $inUse -Force -ErrorAction Stop
        # The old target was moved aside above, so the retry must take the MoveFileExW path:
        # ReplaceFileW fails with ERROR_FILE_NOT_FOUND (2) when the replaced file does not exist.
        $placed = (Place-Stage $entry.Stage $target $false) -eq 0
        $restoredBack = $false
        if (-not $placed) {
            # Restore the old file before surfacing the failure.
            try { Move-Item -LiteralPath $inUse -Destination $target -Force -ErrorAction Stop; $restoredBack = $true } catch {}
        }
        # Register the aside copy for reboot removal only while it is really out of the way:
        # after a successful place, or after a failed restore-back. DELAY_UNTIL_REBOOT is used
        # ALONE (the docs forbid combining it with COPY_ALLOWED), the call goes through the
        # \\?\ long-path form, and the return value is checked (r33 P2).
        if (($placed -or -not $restoredBack) -and ('RinCastSetup.NativeMove' -as [type])) {
            if ($isAdmin) {
                $schedCode = 0
                try { $schedCode = [int][RinCastSetup.NativeMove]::MoveFileExW((ConvertTo-ExtendedPath $inUse), $null, $MOVEFILE_DELAY_UNTIL_REBOOT) } catch { $schedCode = -1 }
                if ($schedCode -eq 0) { $script:scheduledInUseCleanup = $true }
                else { Warn "Could not schedule '$inUse' for removal at restart (win32=$schedCode)." }
            } else {
                Warn "Not running as administrator: '$inUse' stays until removed manually after the next reboot."
            }
        }
        if (-not $placed) {
            $lockers = ''
            try { if ('RinCastSetup.LockInfo' -as [type]) { $lockers = [RinCastSetup.LockInfo]::Who((ConvertTo-ExtendedPath $target)) } } catch {}
            Warn "Could not place '$($entry.Rel)' after moving the old file aside$(if ($lockers) { '; still locked by: ' + $lockers }); restored as far as possible."
            throw "Could not place '$($entry.Rel)' after moving the old file aside; restored as far as possible."
        }
        $entry | Add-Member -NotePropertyName Replaced -NotePropertyValue $true
    }
    # Everything an elevated process later loads or runs from this folder must be
    # admin-protected and link-free, not just the service binaries the old code asserted
    # (r33 P1-1). Checked before the commit so the trap can still restore the originals.
    if ($isAdmin) {
        # Place-Stage's ReplaceFileW path intentionally preserves the old target's DACL. Rebuild
        # every packaged file's DACL before validation so an upgrade also repairs files that were
        # already unreadable by standard users or app containers.
        foreach ($entry in $plan) {
            Set-AdminOnlyAclWithTakeown $entry.Target (New-InstalledFileAcl)
        }
        $protectedFiles = @('RinCast Streamer.exe', 'Uninstall RinCast.exe', 'uninstall.ps1', 'rincast-audio-setup.exe',
                            'audio\RinCastAudio.inf', 'audio\RinCastAudio.cat', 'audio\RinCastAudio.sys',
                            'audio\RinCastTest.thumbprint')
        $protectedDirs = @('driver', 'openxr')
        $badArtifacts = @()
        foreach ($rel in $protectedFiles) {
            $p = Join-Path $InstallDir $rel
            $item = Get-Item -LiteralPath $p -Force -ErrorAction SilentlyContinue
            if (-not $item) { continue }
            if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { $badArtifacts += "$rel (reparse point)"; continue }
            try { Assert-AdminOnlyPathAcl $p } catch { $badArtifacts += $rel }
        }
        foreach ($d in $protectedDirs) {
            $dp = Join-Path $InstallDir $d
            if (-not (Test-Path -LiteralPath $dp)) { continue }
            foreach ($f in @(Get-ChildItem -LiteralPath $dp -Recurse -File -Force -ErrorAction SilentlyContinue)) {
                if (($f.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { $badArtifacts += $f.FullName; continue }
                try { Assert-AdminOnlyPathAcl $f.FullName } catch { $badArtifacts += $f.FullName }
            }
        }
        if ($badArtifacts) { throw "Installed artifacts are not admin-protected: $($badArtifacts -join ', ')" }
        $unreadableArtifacts = @()
        foreach ($entry in $plan) {
            try { Assert-InstalledFileReadAcl $entry.Target } catch { $unreadableArtifacts += $entry.Rel }
        }
        if ($unreadableArtifacts) { throw "Installed artifacts are not readable by standard users/app containers: $($unreadableArtifacts -join ', ')" }
    }
    $script:fileInstallCommitted = $true
    # Reclaim flat-layout RinCast leftovers now that the new file set is committed.
    # Only the exact names in $legacyItems and only inside a sentinel-bearing install
    # folder are touched; reparse points are never traversed.
    if ($hadSentinel) {
        foreach ($name in $legacyItems) {
            $legacy = Join-Path $InstallDir $name
            $item = Get-Item -LiteralPath $legacy -Force -ErrorAction SilentlyContinue
            if (-not $item) { continue }
            try {
                if (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                    throw 'reparse point'
                }
                if ($item.PSIsContainer) {
                    foreach ($child in @(Get-ChildItem -LiteralPath $legacy -Recurse -Force -ErrorAction Stop)) {
                        if (($child.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                            throw "reparse point in '$($child.FullName)'"
                        }
                    }
                    Remove-Item -LiteralPath $legacy -Recurse -Force -ErrorAction Stop
                } else {
                    Remove-Item -LiteralPath $legacy -Force -ErrorAction Stop
                }
                Step "Removed legacy $name"
            } catch {
                Warn "Could not remove legacy '$name': $($_.Exception.Message)"
            }
        }
    }
    # 5. Success path: staging and backup trees are cleaned up; a cleanup failure is only a Warn.
    foreach ($tree in @($script:stagingDir, $script:backupDir)) {
        try {
            if ($tree -and (Test-Path -LiteralPath $tree)) { Remove-Item -LiteralPath $tree -Recurse -Force -ErrorAction Stop }
        } catch {
            Warn "Could not remove '$tree': $($_.Exception.Message)"
        }
    }
    if ($isAdmin -and $script:scheduledInUseCleanup) { Warn 'Some files were in use during update and were scheduled for cleanup on next restart.' }
}
Set-Content -LiteralPath $sentinel -Value 'Created by the RinCast installer. uninstall.ps1 removes this folder only if this file exists.' -Encoding Ascii
if (Test-Path -LiteralPath $tempSentinel) {
    Remove-Item -LiteralPath $tempSentinel -Force -ErrorAction SilentlyContinue
}
# A downloaded zip marks every file as coming from the internet.
Get-ChildItem -LiteralPath $InstallDir -Recurse -File | ForEach-Object { Unblock-File -LiteralPath $_.FullName -ErrorAction SilentlyContinue }
$exe = Join-Path $InstallDir 'RinCast Streamer.exe'

# 2. Firewall ----------------------------------------------------------------
if ($isAdmin) {
Step 'Adding firewall rules'
# Someone who allowed Public networks in RinCast Streamer keeps that choice.
$hadPublic = $false
$null = Invoke-Guarded 'Reading the Public-network choice' {
    $script:hadPublic = @(Get-NetFirewallRule -DisplayName 'RinCast Streamer' -ErrorAction SilentlyContinue |
        Where-Object { $_.Enabled -eq 'True' -and $_.Action -eq 'Allow' -and "$($_.Profile)" -match 'Public|Any' }).Count -gt 0
}
$programProfiles = if ($AllowPublic -or $hadPublic) { 'Private', 'Domain', 'Public' } else { 'Private', 'Domain' }
$profiles = 'Private', 'Domain'
# The USB-cable rule the streamer maintains: its adapter aliases survive a ruleset rewrite,
# exactly like firewall.cpp's kKeepUsb does (r33 P2).
$script:usbAliases = @()
$null = Invoke-Guarded 'Removing the old firewall rules' {
    # A95: read the names first, then delete one at a time. Get-NetFirewallRule piped into
    # Remove-NetFirewallRule deletes out of the enumerator it is still walking, and once the
    # store shifts under it the next MoveNext is the "file not specified" failure. Two identical
    # 'RinCast Streamer' rules were left behind that way, so this also deduplicates on the way in.
    # The rule RinCast Streamer writes itself has the same name, outside the group, and dismissing
    # Windows' firewall prompt leaves "Block" rules for the exe, which win over Allow rules.
    $script:usbAliases = @(Get-NetFirewallRule -DisplayName 'RinCast Streamer (USB cable)' -ErrorAction SilentlyContinue |
        Get-NetFirewallInterfaceFilter -ErrorAction SilentlyContinue | ForEach-Object { $_.InterfaceAlias } |
        Where-Object { $_ -and $_ -ne 'Any' } | Select-Object -Unique)
    $names = @(Get-NetFirewallRule -Group 'RinCast' -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name)
    $names += @(Get-NetFirewallRule -DisplayName 'RinCast Streamer', 'RinCast Streamer (USB cable)' -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name)
    # Dismissing Windows' prompt leaves a Block rule named after the exe, and other firewalls
    # keep their own custom-named Block rules: enumerate by the program filter, inbound Block only.
    # Stored program paths can carry %VARIABLES%; a raw -Program $exe compare misses those rules,
    # so every filter is expanded and fully qualified before matching (r33 P2).
    $exeFull = [System.IO.Path]::GetFullPath($exe)
    $names += @(Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue |
        Where-Object {
            $p = [Environment]::ExpandEnvironmentVariables($_.Program)
            if (-not $p) { return $false }
            try { [System.IO.Path]::GetFullPath($p) -ieq $exeFull } catch { return $false }
        } |
        Get-NetFirewallRule -ErrorAction SilentlyContinue |
        Where-Object { $_.Direction -eq 'Inbound' -and $_.Action -eq 'Block' } |
        Select-Object -ExpandProperty Name)
    $left = @()
    foreach ($name in ($names | Where-Object { $_ } | Select-Object -Unique)) {
        try { Remove-NetFirewallRule -Name $name -ErrorAction Stop } catch {
            # Only "rule already gone" is tolerable; every other failure is reported (r33 P2).
            $code = 0
            for ($x = $_.Exception; $x; $x = $x.InnerException) {
                if ($x.PSObject.Properties['NativeErrorCode'] -and $x.NativeErrorCode) { $code = [int]$x.NativeErrorCode; break }
            }
            if ($code -eq 1168 -or (($_.Exception.HResult -band 0x0000FFFF) -eq 1168)) { continue }
            $left += "$name ($($_.Exception.Message))"
        }
    }
    if ($left) { Warn "Old firewall rules could not be removed and stay in place: $($left -join '; ')" }
}
$specs = @(
    @{ DisplayName = 'RinCast Streamer'; Group = 'RinCast'; Direction = 'Inbound'; Action = 'Allow'; Program = $exe; Protocol = 'UDP'; Profile = $programProfiles },
    @{ DisplayName = 'RinCast discovery (UDP 38710)'; Group = 'RinCast'; Direction = 'Inbound'; Action = 'Allow'; LocalPort = 38710; Protocol = 'UDP'; Profile = $profiles },
    @{ DisplayName = 'RinCast streaming (UDP 38711)'; Group = 'RinCast'; Direction = 'Inbound'; Action = 'Allow'; LocalPort = 38711; Protocol = 'UDP'; Profile = $profiles }
)
foreach ($spec in $specs) {
    $what = "Adding the firewall rule '$($spec.DisplayName)'"
    # Each rule gets its own guard: on 11-24 01:26 the second add died and took the third with it.
    $null = Invoke-Guarded $what {
        # Adding a rule is two writes (the rule, then its filter), and the 01:26 failure was the
        # second write of one rule colliding with the first write of the next. A retry is the
        # answer to that race; the read-back below, not this loop, is what decides whether it worked.
        # Already-present means the delete above did not take: skipping is what leaves the old
        # rule's settings, whereas a duplicate of the same name is the residue we are cleaning up.
        for ($try = 1; $try -le 2; $try++) {
            # -Group and -DisplayName are different parameter sets; query the group, then filter.
            $existing = @(Get-NetFirewallRule -Group 'RinCast' -ErrorAction SilentlyContinue |
                Where-Object { $_.DisplayName -eq $spec.DisplayName })
            if ($existing.Count) {
                $sameTarget = $true
                if ($spec.ContainsKey('Program')) {
                    $sameTarget = $false
                    foreach ($er in $existing) {
                        $af = Get-NetFirewallApplicationFilter -AssociatedNetFirewallRule $er -ErrorAction SilentlyContinue
                        $afProg = if ($af) { [Environment]::ExpandEnvironmentVariables($af.Program) } else { '' }
                        if ($afProg -ieq $spec.Program) { $sameTarget = $true; break }
                    }
                }
                if ($sameTarget) {
                    # Reusing a rule the delete above missed is only safe when it still says
                    # what this package needs: an old rule that is disabled, flipped to Block,
                    # narrowed to another profile or port leaves a silent hole (r33 P2).
                    foreach ($er in $existing) {
                        $pf = Get-NetFirewallPortFilter -AssociatedNetFirewallRule $er -ErrorAction SilentlyContinue
                        $wantProfiles = (@($spec.Profile) | Sort-Object) -join ','
                        $haveProfiles = (@("$($er.Profile)" -split ',' | ForEach-Object { $_.Trim() } | Where-Object { $_ } | Sort-Object) -join ',')
                        $drift = ($er.Enabled -ne 'True') -or ($er.Action -ne 'Allow') -or ($er.Direction -ne 'Inbound') -or
                                 ($haveProfiles -ne $wantProfiles -and "$($er.Profile)" -inotlike '*Any*') -or
                                 ($pf -and ($pf.Protocol -ne 'UDP' -or ($spec.ContainsKey('LocalPort') -and "$($pf.LocalPort)" -ne "$($spec.LocalPort)")))
                        if (-not $drift) { continue }
                        try {
                            Set-NetFirewallRule -Name $er.Name -Enabled True -Action Allow -Direction Inbound -Profile $spec.Profile -ErrorAction Stop | Out-Null
                            if ($pf) {
                                if ($spec.ContainsKey('LocalPort')) { Set-NetFirewallPortFilter -InputObject $pf -Protocol UDP -LocalPort $spec.LocalPort -ErrorAction Stop | Out-Null }
                                else { Set-NetFirewallPortFilter -InputObject $pf -Protocol UDP -ErrorAction Stop | Out-Null }
                            }
                            Warn "Reused firewall rule '$($spec.DisplayName)' did not match the package and was corrected."
                        } catch {
                            Warn "Reused firewall rule '$($spec.DisplayName)' needs a look: $($_.Exception.Message)"
                            $script:issues += "Firewall rule '$($spec.DisplayName)'"
                        }
                    }
                    break
                }
            }
            if ($try -gt 1) { Start-Sleep -Milliseconds 500 }
            try { New-NetFirewallRule @spec -ErrorAction Stop | Out-Null; break }
            catch {
                if ($try -eq 2) { throw }
                Warn "$what failed, trying once more [$(Get-ErrorAt $_), $(Get-ErrorDetail $_.Exception)]: $($_.Exception.Message)"
            }
        }
    }
}
# The USB-cable rule was swept with the rest; put the user's saved adapters back, the same
# way firewall.cpp rebuilds it under kKeepUsb (r33 P2).
if ($script:usbAliases) {
    $null = Invoke-Guarded 'Restoring the USB cable firewall rule' {
        New-NetFirewallRule -DisplayName 'RinCast Streamer (USB cable)' -Group 'RinCast' -Direction Inbound -Action Allow -Protocol UDP -Profile Any -Program $exe -InterfaceAlias $script:usbAliases | Out-Null
    }
}
# A95: say it out loud rather than leave a hole. A rule that reported success but never landed,
# or one an old Block rule still covers, looks exactly like a working install from here.
$null = Invoke-Guarded 'Checking the firewall rules took effect' {
    $rules = @(Get-NetFirewallRule -Group 'RinCast' -ErrorAction SilentlyContinue)
    $present = @($rules | Select-Object -ExpandProperty DisplayName)
    $want = @('RinCast Streamer', 'RinCast discovery (UDP 38710)', 'RinCast streaming (UDP 38711)')
    if ($script:usbAliases) { $want += 'RinCast Streamer (USB cable)' }
    $absent = $want | Where-Object { $present -notcontains $_ }
    if ($absent) { throw "still missing: $($absent -join ', ')" }
    # Same env-expanded matching as the cleanup above; a %VARIABLES%-spelled Block rule for this
    # exe is just as lethal as a literal-path one (r33 P2).
    $exeFull = [System.IO.Path]::GetFullPath($exe)
    $blocked = @(Get-NetFirewallApplicationFilter -ErrorAction SilentlyContinue |
        Where-Object {
            $p = [Environment]::ExpandEnvironmentVariables($_.Program)
            if (-not $p) { return $false }
            try { [System.IO.Path]::GetFullPath($p) -ieq $exeFull } catch { return $false }
        } |
        Get-NetFirewallRule -ErrorAction SilentlyContinue |
        Where-Object { $_.Enabled -eq 'True' -and $_.Direction -eq 'Inbound' -and $_.Action -eq 'Block' })
    if ($blocked) { throw "$($blocked.Count) inbound Block rule(s) still cover $exe, and those win over the Allow rules" }
}
} else {
    Write-Host '   Firewall setup needs administrator rights and is skipped. Windows may ask for network access when RinCast first connects.' -ForegroundColor DarkGray
}

# 3. OpenXR runtime (local builds only) ---------------------------------------
if ($isAdmin -and (Test-Path -LiteralPath (Join-Path $source 'openxr\rincast-openxr.json'))) {
    Step 'Registering the RinCast XR OpenXR runtime'
    $null = Invoke-Guarded 'Registering the RinCast XR OpenXR runtime' {
        $manifest = Join-Path $InstallDir 'openxr\rincast-openxr.json'
        $xrRoot = 'HKLM:\SOFTWARE\Khronos\OpenXR\1'
        $xrKey = "$xrRoot\AvailableRuntimes"
        New-Item -Force $xrKey -ErrorAction Stop | Out-Null
        New-ItemProperty -LiteralPath $xrKey -Name $manifest -Value 0 -PropertyType DWord -Force -ErrorAction Stop | Out-Null
        foreach ($oldDir in (@($legacyInstallDir, $prevMachineInstallDir) | Where-Object { $_ -and ($_ -ine $InstallDir) } | Select-Object -Unique)) {
            $legacyManifest = Join-Path $oldDir 'openxr\rincast-openxr.json'
            if ($legacyManifest -ine $manifest) {
                # -LiteralPath takes the value name as-is; a [WildcardPattern]::Escape here would
                # turn it into a wrong literal name and the stale value would survive.
                Remove-ItemProperty -LiteralPath $xrKey -Name $legacyManifest -ErrorAction SilentlyContinue
                $activeXr = (Get-ItemProperty -LiteralPath $xrRoot -ErrorAction SilentlyContinue).ActiveRuntime
                if ($activeXr -and ($activeXr -ieq $legacyManifest)) {
                    Set-ItemProperty -LiteralPath $xrRoot -Name ActiveRuntime -Value $manifest -ErrorAction Stop
                }
            }
        }
    }
}

# 4. SteamVR driver -----------------------------------------------------------
$driverDir = Join-Path $InstallDir 'driver\rincast'
$null = Invoke-Guarded 'Registering the SteamVR driver' {
    $steam = (Get-ItemProperty -LiteralPath 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
    $vrpathreg = if ($steam) { Join-Path $steam 'steamapps\common\SteamVR\bin\win64\vrpathreg.exe' }
    if ($vrpathreg -and (Test-Path -LiteralPath $vrpathreg)) {
        if ($isAdmin -and -not (Test-AdminOnlyPathAcl $vrpathreg)) {
            Write-Host '   Skipping elevated vrpathreg; RinCast Streamer registers the driver when launched.' -ForegroundColor DarkGray
        } else {
            Step 'Registering the SteamVR driver'
            foreach ($oldDir in (@($legacyInstallDir, $prevMachineInstallDir) | Where-Object { $_ -and ($_ -ine $InstallDir) } | Select-Object -Unique)) {
                $legacyDriverDir = Join-Path $oldDir 'driver\rincast'
                if ($legacyDriverDir -ine $driverDir) { & $vrpathreg removedriver $legacyDriverDir | Out-Null }
            }
            $global:LASTEXITCODE = 0
            & $vrpathreg adddriver $driverDir | Out-Null
            if ($LASTEXITCODE -ne 0) { throw "vrpathreg adddriver exited with code $LASTEXITCODE" }
        }
    } else {
        Write-Host '   SteamVR not found; RinCast Streamer registers the driver once SteamVR is installed.' -ForegroundColor DarkGray
    }
}

# 5. Audio driver -------------------------------------------------------------
if (-not $SkipAudio) {
    if (Test-Path -LiteralPath (Join-Path $source 'audio\RinCastAudio.inf')) {
        if (-not $isAdmin) {
            Write-Host '   Audio driver setup needs administrator rights and is skipped. Audio uses Steam streaming devices for now.' -ForegroundColor DarkGray
        } else {
        $inf = Join-Path $InstallDir 'audio\RinCastAudio.inf'
        Step 'Installing RinCast Speaker and RinCast Microphone'
        $null = Invoke-Guarded 'Installing RinCast Speaker and RinCast Microphone' {
            $audioSetupExe = Join-Path $InstallDir 'rincast-audio-setup.exe'
            if (-not (Test-AdminOnlyPathAcl $InstallDir) -or -not (Test-AdminOnlyPathAcl $audioSetupExe)) {
                throw "Refusing elevated audio driver setup in '$InstallDir' (path failed admin-only ACL check)."
            }
            $cert = Join-Path $InstallDir 'audio\RinCastTest.cer'
            if (Test-Path -LiteralPath $cert) {
                if (-not (Test-AdminOnlyPathAcl $cert)) {
                    throw "Refusing to trust $($cert): certificate path failed admin-only ACL check."
                }
                # Test-signed development build: validate certificate subject, validity, and thumbprint before trusting.
                $x509 = $null
                try {
                    $x509 = [System.Security.Cryptography.X509Certificates.X509Certificate2]::new($cert)
                    $now = Get-Date
                    if ($x509.HasPrivateKey) {
                        throw "Refusing to trust $($cert): certificate must not contain a private key."
                    }
                    if ($x509.Subject -ne 'CN=RinCast Test Signing' -or $x509.Issuer -ne 'CN=RinCast Test Signing') {
                        throw "Refusing to trust $($cert): unexpected subject/issuer ('$($x509.Subject)' / '$($x509.Issuer)')."
                    }
                    if ($now -lt $x509.NotBefore -or $now -gt $x509.NotAfter) {
                        throw "Refusing to trust $($cert): certificate is outside its validity period ($($x509.NotBefore) - $($x509.NotAfter))."
                    }
                    $expectedThumbprint = ($ExpectedTestCertThumbprint -replace '[\s:]', '').Trim()
                    $thumbFile = Join-Path $InstallDir 'audio\RinCastTest.thumbprint'
                    if (-not $expectedThumbprint) {
                        $thumbItem = Get-Item -LiteralPath $thumbFile -Force -ErrorAction SilentlyContinue
                        if ($thumbItem) {
                            if (($thumbItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                                throw "Refusing to trust $($cert): thumbprint file is a reparse point: $thumbFile"
                            }
                            $rawThumb = Get-Content -LiteralPath $thumbFile -TotalCount 1
                            if ($rawThumb) { $expectedThumbprint = ($rawThumb -replace '[\s:]', '').Trim() }
                        }
                    }
                    # Without a pinned thumbprint ANY certificate passing the name/validity checks
                    # would be imported into the machine Root store: fail closed unless the caller
                    # opts in explicitly (r33 P2).
                    if (-not $expectedThumbprint -and -not $AllowUnpinnedTestCert) {
                        throw "Refusing to trust $($cert): no expected thumbprint (pass -ExpectedTestCertThumbprint or ship audio\RinCastTest.thumbprint; -AllowUnpinnedTestCert is for local development only)."
                    }
                    if ($expectedThumbprint) {
                        if ($expectedThumbprint -notmatch '^[0-9A-Fa-f]{40}$') {
                            throw "Refusing to trust $($cert): expected thumbprint '$expectedThumbprint' is not a valid SHA-1 hex string."
                        }
                        if ($x509.Thumbprint -ine $expectedThumbprint) {
                            throw "Refusing to trust $($cert): thumbprint '$($x509.Thumbprint)' does not match expected '$expectedThumbprint'."
                        }
                    }
                    $cat = Join-Path $InstallDir 'audio\RinCastAudio.cat'
                    if (-not (Test-Path -LiteralPath $cat)) {
                        throw "Refusing to trust $($cert): expected catalog file '$cat' is missing."
                    }
                    $sig = Get-AuthenticodeSignature -LiteralPath $cat -ErrorAction Stop
                    # RI-20: fail closed on tampered/unsigned catalogs. UnknownError is tolerated
                    # only because the test root CA is not trusted yet at this point; the cert
                    # subject/issuer/validity/thumbprint were already pinned and checked above.
                    if ($sig.Status -ne [System.Management.Automation.SignatureStatus]::Valid -and
                        $sig.Status -ne [System.Management.Automation.SignatureStatus]::UnknownError) {
                        throw "Refusing to trust $($cert): catalog '$cat' Authenticode status is '$($sig.Status)'; only Valid or UnknownError are accepted."
                    }
                    if (-not $sig.SignerCertificate -or ($sig.SignerCertificate.Thumbprint -ine $x509.Thumbprint)) {
                        throw "Refusing to trust $($cert): thumbprint '$($x509.Thumbprint)' does not match $cat signer."
                    }
                    # Import the already-validated in-memory certificate directly (avoids TOCTOU and wildcard issues).
                    foreach ($storeName in 'Root', 'TrustedPublisher') {
                        $store = [System.Security.Cryptography.X509Certificates.X509Store]::new(
                            $storeName,
                            [System.Security.Cryptography.X509Certificates.StoreLocation]::LocalMachine
                        )
                        try {
                            $store.Open([System.Security.Cryptography.X509Certificates.OpenFlags]::ReadWrite)
                            $store.Add($x509)
                        } finally {
                            $store.Close()
                        }
                    }
                } finally {
                    if ($x509) { $x509.Reset() }
                }
                $global:LASTEXITCODE = 0
                $bcd = (bcdedit /enum '{current}' 2>$null) -join "`n"
                if ($LASTEXITCODE -ne 0 -or ($bcd -notmatch 'testsigning\s+(Yes|\u662F|\u306F\u3044|Ja|Oui|S\u00ED|Sim|\u0414\u0430|\uC608|Tak|Ano|S\u00EC)(?:\s|$)')) {
                    Warn ('The audio driver is test-signed. Enable test signing with "bcdedit /set testsigning on", ' +
                        'reboot, and run "rincast-audio-setup.exe install audio\RinCastAudio.inf" again.')
                }
            }
            $global:LASTEXITCODE = 0
            & $audioSetupExe install $inf
            switch ($LASTEXITCODE) {
                0 { }
                3010 { Warn 'Restart Windows to finish installing the audio driver.' }
                default { Warn "Audio driver setup failed (exit code $LASTEXITCODE). Audio uses Steam's streaming devices instead, if Steam has installed them." }
            }
        }
        }
    } else {
        Write-Host "   This package has no RinCast audio driver. Audio uses Steam's streaming devices (Steam Streaming Speakers and Steam Streaming Microphone)." -ForegroundColor DarkGray
    }
}

# 6. Shortcuts and uninstall entry --------------------------------------------
Step 'Creating shortcuts'
$null = Invoke-Guarded 'Creating the Start menu shortcut' {
    $shell = New-Object -ComObject WScript.Shell
    try {
        $programs = if ($isAdmin) { [Environment]::GetFolderPath('CommonPrograms') } else { [Environment]::GetFolderPath('Programs') }
        $lnk = $shell.CreateShortcut((Join-Path $programs 'RinCast Streamer.lnk'))
        $lnk.TargetPath = $exe
        $lnk.WorkingDirectory = $InstallDir
        $lnk.Save()
    } finally {
        [void][System.Runtime.InteropServices.Marshal]::ReleaseComObject($shell)
    }
}

$null = Invoke-Guarded 'Registering the uninstall entry' {
    $un = if ($isAdmin) { 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\RinCast' } else { 'HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\RinCast' }
    New-Item -Force $un -ErrorAction Stop | Out-Null
    # Apps > Installed apps runs the uninstaller program where there is one (setup packages).
    $uninstaller = Join-Path $InstallDir 'Uninstall RinCast.exe'
    $psExe = Join-Path $PSHOME 'powershell.exe'
    $uninstall = if (Test-Path -LiteralPath $uninstaller) { "`"$uninstaller`"" } else { "`"$psExe`" -ExecutionPolicy Bypass -File `"$InstallDir\uninstall.ps1`"" }
    $sizeKb = [int]((Get-ChildItem -LiteralPath $InstallDir -Recurse -File | Measure-Object Length -Sum).Sum / 1KB)
    $props = @{
        DisplayName     = 'RinCast'
        DisplayVersion  = $version
        Publisher       = 'RinCast contributors'
        DisplayIcon     = $exe
        InstallLocation = $InstallDir
        UninstallString = $uninstall
        URLInfoAbout    = 'https://rincast.com'
        EstimatedSize   = $sizeKb
        NoModify        = 1
        NoRepair        = 1
    }
    if (Test-Path -LiteralPath $uninstaller) { $props.QuietUninstallString = "`"$uninstaller`" --quiet" }
    foreach ($k in $props.Keys) {
        $type = if ($props[$k] -is [int]) { 'DWord' } else { 'String' }
        New-ItemProperty -LiteralPath $un -Name $k -Value $props[$k] -PropertyType $type -Force -ErrorAction Stop | Out-Null
    }
}

$serviceExe = Join-Path $InstallDir 'RinCast Service.exe'
$captureExe = Join-Path $InstallDir 'RinCast Capture.exe'
$serviceRegistered = $false
if ($isAdmin -and (Test-Path -LiteralPath $serviceExe)) {
    Step 'Registering RinCast background service'
    Assert-AdminOnlyPathAcl $InstallDir
    Assert-AdminOnlyPathAcl $serviceExe
    if (Test-Path -LiteralPath $captureExe) { Assert-AdminOnlyPathAcl $captureExe }
    $serviceRegistered = Invoke-Guarded 'Registering RinCast background service' {
        $global:LASTEXITCODE = 0
        & $serviceExe --install
        if ($LASTEXITCODE -ne 0) { throw "RinCast Service --install exited with code $LASTEXITCODE" }
        if ($script:serviceDisabledByInstall) {
            if ($script:serviceOrigStartType -and $script:serviceOrigStartType -ne 'delayed-auto') {
                $global:LASTEXITCODE = 0
                $restored = $false
                try {
                    & sc.exe config RinCastService start= $script:serviceOrigStartType 2>$null | Out-Null
                    $restored = ($LASTEXITCODE -eq 0)
                } catch {
                    $restored = $false
                }
                if ($restored) {
                    $script:serviceDisabledByInstall = $false
                } else {
                    Restore-ServiceStartType
                }
            } else {
                $script:serviceDisabledByInstall = $false
            }
        }
        # Remove per-user HKCU\Run autostart so it does not race the service-managed instance.
        Remove-ItemProperty -LiteralPath 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'RinCast Streamer' -ErrorAction SilentlyContinue
        if (-not $NoServiceStart) {
            $global:LASTEXITCODE = 0
            & $serviceExe --start
            if ($LASTEXITCODE -ne 0) { throw "RinCast Service --start exited with code $LASTEXITCODE" }
            $svc = Get-Service -Name 'RinCastService' -ErrorAction Stop
            $svc.WaitForStatus('Running', [TimeSpan]::FromSeconds(10))
            if (Get-Process -Name 'explorer' -ErrorAction SilentlyContinue) {
                $deadline = (Get-Date).AddSeconds(5)
                while ((Get-Date) -lt $deadline) {
                    $m = $null
                    $mutexFound = $false
                    try {
                        if ([System.Threading.Mutex]::TryOpenExisting('Local\RinCast.Streamer.Singleton', [ref]$m)) {
                            $m.Dispose()
                            $mutexFound = $true
                        }
                    } catch [System.UnauthorizedAccessException] {
                        # Mutex exists under another user/integrity level.
                        $mutexFound = $true
                    } catch {}
                    if ($mutexFound) { break }
                    if (Get-Process -Name 'RinCast Streamer' -ErrorAction SilentlyContinue) { break }
                    Start-Sleep -Milliseconds 200
                }
            }
        }
    }
}
if ($script:serviceDisabledByInstall) {
    Restore-ServiceStartType
}
Remove-InstallServiceState

# Clean up legacy per-user program folder and shortcut only if service registration succeeded
# (user settings in %LOCALAPPDATA%\RinCast are always preserved).
if ($isAdmin -and $legacyInstallDir -and ($legacyInstallDir -ine $InstallDir)) {
    if ($serviceRegistered -or -not (Test-Path -LiteralPath $serviceExe)) {
        Remove-Item -LiteralPath (Join-Path ([Environment]::GetFolderPath('Programs')) 'RinCast Streamer.lnk') -ErrorAction SilentlyContinue
        try {
            $legacyItem = Get-Item -LiteralPath $legacyInstallDir -Force -ErrorAction SilentlyContinue
            $legacySentinel = Join-Path $legacyInstallDir $sentinelName
            if (-not $legacyItem -or -not $legacyItem.PSIsContainer) {
                Warn "Old version path $legacyInstallDir is missing or not a directory; skipping cleanup."
            } elseif (-not (Test-Path -LiteralPath $legacySentinel)) {
                Warn "Old version remains at $legacyInstallDir (no installer marker); please remove it manually."
            } else {
                $legacyFull = [System.IO.Path]::GetFullPath($legacyItem.FullName).TrimEnd('\')
                $installFull = [System.IO.Path]::GetFullPath($InstallDir).TrimEnd('\')
                $legacyRoot = [System.IO.Path]::GetPathRoot($legacyFull).TrimEnd('\')
                if ($legacyFull -ieq $legacyRoot) {
                    Warn "Refusing to remove legacy install path $legacyInstallDir because it is a drive root."
                } elseif (
                    $legacyFull -ieq $installFull -or
                    $installFull.StartsWith("$legacyFull\", [System.StringComparison]::OrdinalIgnoreCase) -or
                    $legacyFull.StartsWith("$installFull\", [System.StringComparison]::OrdinalIgnoreCase)
                ) {
                    Warn "Refusing to remove legacy install path $legacyInstallDir because it overlaps the current install directory $InstallDir."
                } elseif ($legacyItem.Attributes -band [System.IO.FileAttributes]::ReparsePoint) {
                    Warn "Refusing to remove legacy install path $legacyInstallDir because it is a reparse point."
                } elseif (-not (Test-AdminOnlyPathAcl $legacyFull)) {
                    Warn "Old version remains at $legacyInstallDir because it is in a user-writable location; please remove it manually."
                    Remove-Item -LiteralPath $legacyUserUn -Recurse -Force -ErrorAction SilentlyContinue
                } else {
                    $knownLegacy = $packageItems + @($sentinelName, $tempSentinelName, 'desktop.ini', 'Thumbs.db')
                    if ($legacySentinel -and (Test-Path -LiteralPath $legacySentinel)) { $knownLegacy += $legacyItems }
                    $legacyChildren = @(Get-ChildItem -LiteralPath $legacyFull -Force -ErrorAction Stop)
                    $unknownLegacy = @($legacyChildren | Where-Object { $knownLegacy -notcontains $_.Name })
                    $foundReparse = $null
                    $filesToClearReadOnly = [System.Collections.Generic.List[System.IO.FileInfo]]::new()
                    $walkStack = [System.Collections.Generic.Stack[System.IO.DirectoryInfo]]::new()
                    $walkStack.Push([System.IO.DirectoryInfo]::new($legacyFull))
                    while ($walkStack.Count -gt 0) {
                        $dirInfo = $walkStack.Pop()
                        if (($dirInfo.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                            $foundReparse = $dirInfo.FullName
                            break
                        }
                        foreach ($entry in $dirInfo.EnumerateFileSystemInfos()) {
                            if (($entry.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) {
                                $foundReparse = $entry.FullName
                                break
                            }
                            if ($entry -is [System.IO.DirectoryInfo]) {
                                $walkStack.Push($entry)
                            } elseif (($entry.Attributes -band [System.IO.FileAttributes]::ReadOnly) -ne 0) {
                                $filesToClearReadOnly.Add($entry)
                            }
                        }
                        if ($foundReparse) { break }
                    }
                    if ($foundReparse) {
                        Warn "Old version remains at $legacyInstallDir because it contains a reparse point ($foundReparse); please remove it manually."
                    } elseif ($unknownLegacy.Count -gt 0) {
                        $names = ($unknownLegacy | Select-Object -First 5 -ExpandProperty Name) -join ', '
                        Warn "Old version remains at $legacyInstallDir because it contains unexpected files ($names); please remove it manually."
                    } else {
                        foreach ($roFile in $filesToClearReadOnly) {
                            try { $roFile.Attributes = ($roFile.Attributes -band (-bnot [System.IO.FileAttributes]::ReadOnly)) } catch {}
                        }
                        [System.IO.Directory]::Delete($legacyFull, $true)
                        Remove-Item -LiteralPath $legacyUserUn -Recurse -Force -ErrorAction SilentlyContinue
                    }
                }
            }
        } catch {
            Warn "Old version remains at $legacyInstallDir; please remove it manually ($($_.Exception.Message))."
        }
    } else {
        Warn "Keeping old version at $legacyInstallDir because service registration failed."
    }
}

if ($issues) {
    $summary = "RinCast $version is installed, with $($issues.Count) step(s) that need a look: $($issues -join '; ')"
    Write-Host "`n$summary" -ForegroundColor Yellow
    Warn $summary
} else {
    Write-Host "`nRinCast $version is installed." -ForegroundColor Green
}
if (-not $NoStart -and ($AllowPartial -or -not $issues) -and (-not ($isAdmin -and (Test-Path -LiteralPath $serviceExe)))) {
    # No service in this package and -NoStart wasn't given: start the streamer directly.
    # (An earlier "Start-Process explorer.exe <exe>" was wrong: explorer.exe opens the folder
    # around a file path, it does not run it, so nothing launched. The normal Setup path passes
    # -NoStart and wakes the service-owned streamer itself.)
    Start-Process -FilePath $exe
}
if ($issues -and -not $AllowPartial) {
    exit 2
}
exit 0

