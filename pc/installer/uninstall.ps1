<#
  Removes the per-user RinCast install: streamer, SteamVR driver registration, shortcuts,
  uninstaller entry and settings. System-wide firewall, OpenXR and audio-driver cleanup is
  only attempted when this script is explicitly run as administrator.

      powershell -ExecutionPolicy Bypass -File uninstall.ps1 [-KeepSettings]
#>
[CmdletBinding()]
param([switch]$KeepSettings)

$ErrorActionPreference = 'Continue'
# Same as install.ps1: the setup window decodes our "!  " / "-> " lines as UTF-8.
try { [Console]::OutputEncoding = [System.Text.UTF8Encoding]::new($false) } catch {}
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
$userUn = 'HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\RinCast'
$machineUn = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\RinCast'

# Not Write-Warning: its prefix is localized, and RinCast Setup collects exactly these lines
# into the "issues" list on its result page.
function Warn($text) { Write-Host "!  $text" -ForegroundColor Yellow }

function Wait-ProcessesExit {
    param([string[]]$Names, [int]$TimeoutSeconds)
    $deadline = (Get-Date).AddSeconds($TimeoutSeconds)
    while ((Get-Date) -lt $deadline) {
        if (-not @(Get-Process -Name $Names -ErrorAction SilentlyContinue)) { return $true }
        Start-Sleep -Milliseconds 150
    }
    return (-not @(Get-Process -Name $Names -ErrorAction SilentlyContinue))
}

function Test-ContainsReparsePoint([string]$RootPath) {
    try {
        $rootInfo = [System.IO.DirectoryInfo]::new($RootPath)
        if (-not $rootInfo.Exists) { return $false }
        if (($rootInfo.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { return $true }
        $stack = [System.Collections.Generic.Stack[System.IO.DirectoryInfo]]::new()
        $stack.Push($rootInfo)
        while ($stack.Count -gt 0) {
            $dirInfo = $stack.Pop()
            foreach ($entry in $dirInfo.EnumerateFileSystemInfos()) {
                if (($entry.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { return $true }
                if ($entry -is [System.IO.DirectoryInfo]) { $stack.Push($entry) }
            }
        }
        return $false
    } catch {
        # Fail closed if the directory tree cannot be inspected safely.
        return $true
    }
}

$installDir = $PSScriptRoot.TrimEnd('\')
if ($isAdmin) {
    # Never let user-writable HKCU redirect an elevated uninstall.
    if (-not (Test-Path -LiteralPath (Join-Path $installDir '.rincast-install')) -and
        -not (Test-Path -LiteralPath (Join-Path $installDir '.rincast-install.tmp'))) {
        $loc = (Get-ItemProperty $machineUn -ErrorAction SilentlyContinue).InstallLocation
        if ($loc) { $installDir = $loc.TrimEnd('\') }
    }
} else {
    # Same rule as the elevated path: trust this script's folder when it is a real install.
    if (-not (Test-Path -LiteralPath (Join-Path $installDir '.rincast-install')) -and
        -not (Test-Path -LiteralPath (Join-Path $installDir '.rincast-install.tmp'))) {
        $loc = (Get-ItemProperty $userUn -ErrorAction SilentlyContinue).InstallLocation
        if ($loc) { $installDir = $loc.TrimEnd('\') }
    }
}
if (-not [string]::IsNullOrWhiteSpace($installDir)) {
    try { $installDir = [System.IO.Path]::GetFullPath($installDir).TrimEnd('\') } catch {}
}

function Test-AdminOnlyPathAcl([string]$Path) {
    if ([string]::IsNullOrWhiteSpace($Path) -or -not (Test-Path -LiteralPath $Path)) { return $false }
    $allowedOwners = @(
        'S-1-5-18', 'S-1-5-32-544',
        'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464'
    )
    $allowedWriters = $allowedOwners + @('S-1-3-0')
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

function Test-AdminOnlyProgramDataTree([string]$Path) {
    if ([string]::IsNullOrWhiteSpace($Path) -or -not (Test-Path -LiteralPath $Path)) { return $false }
    $allowedOwners = @(
        'S-1-5-18', 'S-1-5-32-544',
        'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464'
    )
    $allowedWriters = $allowedOwners + @('S-1-3-0')
    $checkNode = {
        param([string]$target, [int]$mask)
        $item = Get-Item -LiteralPath $target -Force -ErrorAction SilentlyContinue
        if (-not $item -or (($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0)) { return $false }
        $acl = Get-Acl -LiteralPath $target -ErrorAction SilentlyContinue
        if (-not $acl) { return $false }
        $ownerSid = try { $acl.GetOwner([System.Security.Principal.SecurityIdentifier]).Value } catch { $null }
        if (-not $ownerSid -or ($allowedOwners -notcontains $ownerSid)) { return $false }
        $rules = @($acl.Access)
        if ($rules.Count -eq 0) { return $false }
        foreach ($rule in $rules) {
            if ($rule.AccessControlType -ne [System.Security.AccessControl.AccessControlType]::Allow) { continue }
            if ($rule.PropagationFlags -band [System.Security.AccessControl.PropagationFlags]::InheritOnly) { continue }
            $sid = try { $rule.IdentityReference.Translate([System.Security.Principal.SecurityIdentifier]).Value } catch { '' }
            if ($allowedWriters -contains $sid) { continue }
            if (([int]$rule.FileSystemRights) -band $mask) { return $false }
        }
        return $true
    }
    try {
        $full = [System.IO.Path]::GetFullPath($Path).TrimEnd('\')
        if ($full.StartsWith('\\')) { return $false }
        $parent = Split-Path -Parent $full
        while ($parent) {
            if (-not (& $checkNode $parent 0x500D0040)) { return $false }
            $next = Split-Path -Parent $parent
            if (-not $next -or $next -ieq $parent) { break }
            $parent = $next
        }
        $stack = [System.Collections.Generic.Stack[System.IO.DirectoryInfo]]::new()
        $stack.Push([System.IO.DirectoryInfo]::new($full))
        while ($stack.Count -gt 0) {
            $dirInfo = $stack.Pop()
            if (-not (& $checkNode $dirInfo.FullName 0x500D0156)) { return $false }
            foreach ($entry in $dirInfo.EnumerateFileSystemInfos()) {
                if (($entry.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { return $false }
                if ($entry -is [System.IO.DirectoryInfo]) { $stack.Push($entry) }
            }
        }
        return $true
    } catch { return $false }
}

$trustedAdminDir = $isAdmin -and (-not [string]::IsNullOrWhiteSpace($installDir)) -and
    (Test-Path -LiteralPath (Join-Path $installDir '.rincast-install')) -and (Test-AdminOnlyPathAcl $installDir)

# RinCast Capture sets bit 0 ("Services") of SoftwareSASGeneration while it forwards
# Ctrl+Alt+Del and puts it straight back afterwards. It runs inside a KILL_ON_JOB_CLOSE job, so a
# hard kill inside that window leaves the bit set machine-wide. CaptureHost records that it owns
# the bit in a value under its own service key; SCM deletes that key together with the service, so
# the marker has to be read before the uninstall below.
$sasMarkerPath = 'HKLM:\SYSTEM\CurrentControlSet\Services\RinCastService\Parameters'
$sasOwned = $false
if ($isAdmin) {
    try {
        $sasOwned = ((Get-ItemProperty -LiteralPath $sasMarkerPath -Name SasPolicyOwned -ErrorAction Stop).SasPolicyOwned -eq 1)
    } catch {
        $sasOwned = $false
    }
}

if ($isAdmin) {
    $serviceExe = Join-Path $installDir 'RinCast Service.exe'
    $serviceUninstalled = $false
    if ($trustedAdminDir -and (Test-Path -LiteralPath $serviceExe) -and (Test-AdminOnlyPathAcl $serviceExe)) {
        $global:LASTEXITCODE = 0
        & $serviceExe --uninstall | Out-Null
        if ($LASTEXITCODE -eq 0 -and -not (Get-Service -Name 'RinCastService' -ErrorAction SilentlyContinue)) {
            $serviceUninstalled = $true
        }
    }
    if (-not $serviceUninstalled) {
        $svc = Get-Service -Name 'RinCastService' -ErrorAction SilentlyContinue
        if ($svc) {
            if ($svc.Status -ne 'Stopped') {
                Stop-Service -Name 'RinCastService' -Force -ErrorAction SilentlyContinue
                try { $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(20)) } catch {}
            }
            $svc = Get-Service -Name 'RinCastService' -ErrorAction SilentlyContinue
            if ($svc -and $svc.Status -ne 'Stopped') {
                & sc.exe config RinCastService start= disabled | Out-Null
                $svcProcs = @(Get-Process -Name 'RinCast Service' -ErrorAction SilentlyContinue)
                if ($svcProcs) {
                    $svcProcs | Stop-Process -Force -ErrorAction SilentlyContinue
                    $null = Wait-ProcessesExit -Names @('RinCast Service') -TimeoutSeconds 8
                }
            }
            $global:LASTEXITCODE = 0
            & sc.exe delete RinCastService | Out-Null
        }
    }
}

$svcStray = @(Get-Process -Name 'RinCast Service' -ErrorAction SilentlyContinue)
if ($svcStray) {
    $svcStray | Stop-Process -Force -ErrorAction SilentlyContinue
    $null = Wait-ProcessesExit -Names @('RinCast Service') -TimeoutSeconds 5
}
$running = @(Get-Process -Name 'RinCast Streamer' -ErrorAction SilentlyContinue)
if ($running) {
    $running | Stop-Process -Force -ErrorAction SilentlyContinue
    $null = Wait-ProcessesExit -Names @('RinCast Streamer') -TimeoutSeconds 10
}
$capRunning = @(Get-Process -Name 'RinCast Capture' -ErrorAction SilentlyContinue)
if ($capRunning) {
    $capRunning | Stop-Process -Force -ErrorAction SilentlyContinue
    $null = Wait-ProcessesExit -Names @('RinCast Capture') -TimeoutSeconds 5
}
$vrNames = @('vrserver', 'vrmonitor', 'vrcompositor', 'vrdashboard', 'vrwebhelper', 'vrstartup')
$vrRunning = @(Get-Process -Name $vrNames -ErrorAction SilentlyContinue)
if ($vrRunning) {
    foreach ($proc in $vrRunning) { try { $null = $proc.CloseMainWindow() } catch {} }
    $null = Wait-ProcessesExit -Names $vrNames -TimeoutSeconds 2
    $vrRemaining = @(Get-Process -Name $vrNames -ErrorAction SilentlyContinue)
    if ($vrRemaining) {
        $vrRemaining | Stop-Process -Force -ErrorAction SilentlyContinue
        $null = Wait-ProcessesExit -Names $vrNames -TimeoutSeconds 8
    }
}

if ($isAdmin -and $sasOwned) {
    # Every RinCast process is stopped above, so nothing can re-relax the policy while we restore.
    $sasPolicyPath = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System'
    try {
        $sasCurrent = [int](Get-ItemProperty -LiteralPath $sasPolicyPath -Name SoftwareSASGeneration -ErrorAction Stop).SoftwareSASGeneration
        $sasRestored = $sasCurrent -band (-bnot 1)
        if ($sasRestored -eq 0) {
            # 0 is the Windows default (the value is normally absent), so drop it entirely.
            Remove-ItemProperty -LiteralPath $sasPolicyPath -Name SoftwareSASGeneration -ErrorAction SilentlyContinue
        } else {
            Set-ItemProperty -LiteralPath $sasPolicyPath -Name SoftwareSASGeneration -Value $sasRestored
        }
        Warn 'Restored the SoftwareSASGeneration policy that RinCast Capture had left relaxed.'
    } catch {
        Warn "Could not restore SoftwareSASGeneration ($($_.Exception.Message)); check HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Policies\System."
    }
    Remove-ItemProperty -LiteralPath $sasMarkerPath -Name SasPolicyOwned -ErrorAction SilentlyContinue
}

$audioRestoreFailed = $false
$streamer = Join-Path $installDir 'RinCast Streamer.exe'
if (Test-Path -LiteralPath $streamer) {
    if ($isAdmin -and (-not $trustedAdminDir -or -not (Test-AdminOnlyPathAcl $streamer))) {
        Write-Warning "Skipping elevated audio restore because $streamer failed ACL check."
        $audioRestoreFailed = $true
    } else {
        $p = $null
        try {
            $psi = [System.Diagnostics.ProcessStartInfo]::new()
            $psi.FileName = $streamer
            $psi.Arguments = '--restore-audio-defaults'
            $psi.UseShellExecute = $false
            $psi.CreateNoWindow = $true
            $p = [System.Diagnostics.Process]::Start($psi)
            if ($p) {
                if (-not $p.WaitForExit(15000)) {
                    try { $p.Kill() } catch {}
                    $audioRestoreFailed = $true
                    Write-Warning 'Timed out waiting for RinCast Streamer to restore default audio devices.'
                } elseif ($p.ExitCode -ne 0) {
                    $audioRestoreFailed = $true
                }
            } else {
                $audioRestoreFailed = $true
            }
        } catch {
            $audioRestoreFailed = $true
            Write-Warning "Failed to restore default audio devices: $($_.Exception.Message)"
        } finally {
            if ($p) { $p.Dispose() }
        }
    }
} else {
    $audioRestoreFailed = $true
    Write-Warning "RinCast Streamer.exe is missing at $streamer; could not restore default audio devices automatically. Please check Windows Sound settings to verify your default speaker and microphone."
}
if ($audioRestoreFailed) {
    Warn 'Default audio devices could not be restored automatically. Please check Windows Sound settings to verify your default playback and recording devices.'
}

$audioRemoveIncomplete = $false
if ($isAdmin) {
    $setup = Join-Path $installDir 'rincast-audio-setup.exe'
    if (Test-Path -LiteralPath $setup) {
        if (-not $trustedAdminDir -or -not (Test-AdminOnlyPathAcl $setup)) {
            $audioRemoveIncomplete = $true
            Write-Warning "Skipping elevated audio driver removal because rincast-audio-setup.exe failed ACL check."
            Warn 'Skipping elevated audio driver removal because rincast-audio-setup.exe failed admin-only ACL check.'
        } else {
            $global:LASTEXITCODE = 0
            & $setup remove | Out-Null
            if ($LASTEXITCODE -eq 3010) {
                $audioRemoveIncomplete = $true
                Warn 'Restart Windows to finish removing the RinCast audio driver.'
            } elseif ($LASTEXITCODE -ne 0) {
                $audioRemoveIncomplete = $true
                Write-Warning "rincast-audio-setup remove exited with code $LASTEXITCODE"
                Warn 'Could not fully remove the RinCast audio driver (device may be in use). Restart Windows to finish removal.'
            }
        }
    }

    foreach ($store in 'Root', 'TrustedPublisher') {
        Get-ChildItem -LiteralPath "Cert:\LocalMachine\$store" -ErrorAction SilentlyContinue |
            Where-Object { $_.Subject -eq 'CN=RinCast Test Signing' -and $_.Issuer -eq 'CN=RinCast Test Signing' } |
            Remove-Item -ErrorAction SilentlyContinue
    }

    $manifest = Join-Path $installDir 'openxr\rincast-openxr.json'
    $xr = 'HKLM:\SOFTWARE\Khronos\OpenXR\1'
    Remove-ItemProperty -LiteralPath "$xr\AvailableRuntimes" -Name $manifest -ErrorAction SilentlyContinue
    $active = (Get-ItemProperty -LiteralPath $xr -ErrorAction SilentlyContinue).ActiveRuntime
    if ($active -and ($active -ieq $manifest)) {
        $steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
        $steamXr = if ($steam) {
            try { [System.IO.Path]::GetFullPath((Join-Path $steam 'steamapps\common\SteamVR\steamxr_win64.json')) } catch { $null }
        }
        # Test-AdminOnlyPathAcl already returns $false for a missing/blank path, so the first
        # branch is "verified", the second is exactly "exists but failed the ACL/reparse check",
        # and the else is "no candidate SteamVR manifest at all".
        if ($steamXr -and (Test-AdminOnlyPathAcl $steamXr)) {
            Set-ItemProperty -LiteralPath $xr -Name ActiveRuntime -Value $steamXr
        } elseif ($steamXr -and (Test-Path -LiteralPath $steamXr)) {
            # Refusing to *write* the unverified path is right; leaving the deleted RinCast
            # manifest *in* ActiveRuntime is not. $manifest was removed from AvailableRuntimes
            # above and $installDir is deleted below, so an unchanged ActiveRuntime would dangle
            # and every OpenXR app would fail with XR_ERROR_RUNTIME_FAILURE with no UI repair.
            # "No active runtime" is recoverable from SteamVR/Meta settings; a dangling one is not.
            Remove-ItemProperty -LiteralPath $xr -Name ActiveRuntime -ErrorAction SilentlyContinue
            Warn "Cleared HKLM OpenXR ActiveRuntime instead of pointing it at $steamXr, which failed the admin-only ACL/reparse check; re-select your preferred OpenXR runtime in SteamVR/Meta settings."
        } else {
            Remove-ItemProperty -LiteralPath $xr -Name ActiveRuntime -ErrorAction SilentlyContinue
        }
    }

    $names = @(Get-NetFirewallRule -Group 'RinCast' -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name)
    foreach ($display in 'RinCast Streamer', 'RinCast Streamer (USB cable)', 'rincast streamer.exe') {
        $names += @(Get-NetFirewallRule -DisplayName $display -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name)
    }
    foreach ($name in ($names | Where-Object { $_ } | Select-Object -Unique)) {
        Remove-NetFirewallRule -Name $name -ErrorAction SilentlyContinue
    }
}

$steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
$vrpathreg = if ($steam) { Join-Path $steam 'steamapps\common\SteamVR\bin\win64\vrpathreg.exe' }
$vrDriverDir = Join-Path $installDir 'driver\rincast'
# The native PICO controller resource-only driver is registered from the desktop user's
# LocalAppData (docs/ARCHITECTURE.md), so it has to be unregistered too.
$vrNativeDriverDir = Join-Path $env:LOCALAPPDATA 'RinCast\native-controller-resources'
$vrUnregistered = $false
if ($vrpathreg -and (Test-Path -LiteralPath $vrpathreg)) {
    if ($isAdmin -and -not (Test-AdminOnlyPathAcl $vrpathreg)) {
        Write-Warning "Skipping elevated SteamVR driver unregistration because $vrpathreg failed admin-only ACL/reparse check."
    } else {
        $global:LASTEXITCODE = 0
        & $vrpathreg removedriver $vrDriverDir | Out-Null
        if ($LASTEXITCODE -eq 0) { $vrUnregistered = $true }
        else { Write-Warning "vrpathreg removedriver exited with code $LASTEXITCODE" }
        if (Test-Path -LiteralPath $vrNativeDriverDir) {
            $global:LASTEXITCODE = 0
            & $vrpathreg removedriver $vrNativeDriverDir | Out-Null
            if ($LASTEXITCODE -ne 0) { Write-Warning "vrpathreg removedriver exited with code $LASTEXITCODE (native controller resources)" }
        }
    }
}
if (-not $vrUnregistered -and -not [string]::IsNullOrWhiteSpace($installDir)) {
    $vrDir = Join-Path $env:LOCALAPPDATA 'openvr'
    $vrJsonPath = Join-Path $vrDir 'openvrpaths.vrpath'
    if (Test-Path -LiteralPath $vrJsonPath) {
        if (-not $isAdmin) {
            # Fallback: prune our external_drivers entry directly when running non-elevated.
            try {
                if (((Get-Item -LiteralPath $vrDir -Force).Attributes -band [System.IO.FileAttributes]::ReparsePoint) -eq 0 -and
                    ((Get-Item -LiteralPath $vrJsonPath -Force).Attributes -band [System.IO.FileAttributes]::ReparsePoint) -eq 0) {
                    $vrCfg = Get-Content -LiteralPath $vrJsonPath -Raw -Encoding UTF8 | ConvertFrom-Json
                    if ($vrCfg -and $vrCfg.external_drivers) {
                        $targetNorms = @($vrDriverDir, $vrNativeDriverDir | ForEach-Object {
                            try { [System.IO.Path]::GetFullPath($_).TrimEnd('\') } catch { $null }
                        } | Where-Object { $_ })
                        $filtered = @($vrCfg.external_drivers | Where-Object {
                            try { $targetNorms -notcontains ([System.IO.Path]::GetFullPath($_).TrimEnd('\')) } catch { $true }
                        })
                        if ($filtered.Count -ne @($vrCfg.external_drivers).Count) {
                            $vrCfg.external_drivers = $filtered
                            $utf8NoBom = [System.Text.UTF8Encoding]::new($false)
                            [System.IO.File]::WriteAllText($vrJsonPath, ($vrCfg | ConvertTo-Json -Depth 10), $utf8NoBom)
                        }
                    }
                }
            } catch {
                Warn "Could not remove SteamVR driver registration from openvrpaths.vrpath ($($_.Exception.Message))."
            }
        } else {
            # Never write into user-writable %LOCALAPPDATA% while elevated.
            Warn "SteamVR driver entry in $vrJsonPath was left in place (this uninstall ran elevated); remove it manually if SteamVR still lists RinCast."
        }
    }
}

Remove-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'RinCast Streamer' -ErrorAction SilentlyContinue
$programs = if ($isAdmin) { [Environment]::GetFolderPath('CommonPrograms') } else { [Environment]::GetFolderPath('Programs') }
Remove-Item -LiteralPath (Join-Path $programs 'RinCast Streamer.lnk') -ErrorAction SilentlyContinue
$userInstall = (Get-ItemProperty $userUn -ErrorAction SilentlyContinue).InstallLocation
if (-not $userInstall -or $userInstall.TrimEnd('\') -ieq $installDir) { Remove-Item -LiteralPath $userUn -Recurse -ErrorAction SilentlyContinue }
if ($isAdmin) {
    $machineInstall = (Get-ItemProperty $machineUn -ErrorAction SilentlyContinue).InstallLocation
    if (-not $machineInstall -or $machineInstall.TrimEnd('\') -ieq $installDir) { Remove-Item -LiteralPath $machineUn -Recurse -ErrorAction SilentlyContinue }
}

if (-not $KeepSettings) {
    if ($audioRestoreFailed) {
        Write-Warning "Keeping RinCast data directories so replaced-audio-defaults.txt is preserved: $(Join-Path $env:LOCALAPPDATA 'RinCast') / $(Join-Path $env:ProgramData 'RinCast')"
    } else {
        $localData = Join-Path $env:LOCALAPPDATA 'RinCast'
        if (Test-Path -LiteralPath $localData) {
            if ($isAdmin) {
                # Setup's "settings were removed too" sentence needs correcting on screen.
                Warn "Settings in $localData were kept (this uninstall ran elevated); delete them by hand if you don't need them."
            } elseif (Test-ContainsReparsePoint $localData) {
                Write-Warning "Skipping removal of $localData because it contains a reparse point."
            } else {
                Remove-Item -LiteralPath $localData -Recurse -Force -ErrorAction SilentlyContinue
            }
        }
        if ($isAdmin) {
            $progData = Join-Path $env:ProgramData 'RinCast'
            if (Test-Path -LiteralPath $progData) {
                if (-not (Test-AdminOnlyProgramDataTree $progData)) {
                    Write-Warning "Skipping removal of $progData because it failed admin-only ACL/reparse validation."
                } else {
                    Remove-Item -LiteralPath $progData -Recurse -Force -ErrorAction SilentlyContinue
                }
            }
        }
    }
}

$isEmptyPath = [string]::IsNullOrWhiteSpace($installDir)
$isDriveRoot = (-not $isEmptyPath) -and ($installDir -eq [IO.Path]::GetPathRoot($installDir).TrimEnd('\'))
# Only the real marker authorises deleting the folder, as its own text says and as
# $trustedAdminDir and setup.cpp already require. .rincast-install.tmp alone means an
# install was interrupted before the copy finished: nothing has verified what is in
# there, so wiping it could take files that were never ours.
$hasMarker = (-not $isEmptyPath) -and (Test-Path -LiteralPath (Join-Path $installDir '.rincast-install'))
$hasReparse = (-not $isEmptyPath) -and $hasMarker -and (Test-ContainsReparsePoint $installDir)
if ($audioRemoveIncomplete) {
    # "!  " so the setup window lists it as an issue on the result page instead of a clean "done".
    Warn "RinCast was removed, but $installDir was kept so the audio driver can be removed after a restart. Run uninstall.ps1 again then, or delete the folder yourself."
} elseif ($isAdmin -and -not $trustedAdminDir) {
    Warn "RinCast was removed, but $installDir was kept because it is not in an admin-only location. Delete it yourself if you don't need it."
} elseif (-not $isEmptyPath -and -not $isDriveRoot -and $hasMarker -and -not $hasReparse) {
    $dirB64 = [Convert]::ToBase64String([System.Text.Encoding]::UTF8.GetBytes($installDir))
    $cleanupScript = @"
`$target = [System.Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('$dirB64'))
Start-Sleep -Seconds 2
if (-not (Test-Path -LiteralPath (Join-Path `$target '.rincast-install'))) { exit 0 }
for (`$i = 0; `$i -lt 5; `$i++) {
    if (-not (Test-Path -LiteralPath `$target)) { break }
    try {
        `$item = Get-Item -LiteralPath `$target -Force -ErrorAction Stop
        if ((`$item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { break }
        Remove-Item -LiteralPath `$target -Recurse -Force -ErrorAction Stop
        break
    } catch {
        Start-Sleep -Milliseconds 500
    }
}
"@
    $encodedCmd = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($cleanupScript))
    $psExe = Join-Path $PSHOME 'powershell.exe'
    Start-Process -FilePath $psExe -WindowStyle Hidden -WorkingDirectory $env:SystemRoot -ArgumentList @('-NoProfile', '-NonInteractive', '-EncodedCommand', $encodedCmd)
    Write-Host 'RinCast was removed.' -ForegroundColor Green
} elseif ($hasReparse) {
    Warn "RinCast was removed, but $installDir was kept because it contains a reparse point. Delete it yourself if you don't need it."
} else {
    Warn "RinCast was removed, but $installDir was kept because it has no installer marker. Delete it yourself if you don't need it."
}

