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
[CmdletBinding()]
param(
    [string]$InstallDir = (Join-Path $env:ProgramFiles 'RinCast'),
    [switch]$SkipAudio,
    [switch]$NoStart,
    [switch]$NoServiceStart,
    [switch]$AllowPublic,
    [switch]$AllowPartial,
    [string]$ExpectedTestCertThumbprint = ''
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
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)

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

$script:serviceDisabledByInstall = $false
$script:serviceOrigStartType = $null
$script:serviceWasRunning = $false

function Write-InstallServiceState {
    try {
        $dir = Join-Path $env:ProgramData 'RinCast'
        New-Item -ItemType Directory -Force -Path $dir | Out-Null
        $start = if ($script:serviceOrigStartType) { $script:serviceOrigStartType } else { '' }
        $running = if ($script:serviceWasRunning) { '1' } else { '0' }
        Set-Content -LiteralPath (Join-Path $dir 'install-service-state.txt') -Value @("start=$start", "running=$running") -Encoding ASCII
    } catch {}
}

function Get-ServiceScStartType([string]$Name) {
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
        } else {
            Write-Warning "Could not restore RinCastService start type to $($script:serviceOrigStartType)."
        }
    }
}

trap {
    $err = $_
    Restore-ServiceAfterFailedInstall
    Write-Host "`nRinCast was not installed: $($err.Exception.Message) [at $(Get-ErrorAt $err), $($err.Exception.GetType().Name), $(Get-ErrorDetail $err.Exception)]" -ForegroundColor Red
    exit 1
}

if ([string]::IsNullOrWhiteSpace($InstallDir)) {
    throw 'InstallDir cannot be empty.'
}
if ($InstallDir -match '["\x00-\x1F]') {
    throw "InstallDir contains invalid characters: $InstallDir"
}
$InstallDir = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($InstallDir).TrimEnd('\')

if (-not (Test-Path -LiteralPath (Join-Path $source 'RinCast Streamer.exe'))) {
    throw "RinCast Streamer.exe isn't next to install.ps1. Unpack the whole release zip first."
}

# uninstall.ps1 removes the whole install folder, so never adopt one that holds other files.
# A sentinel does not make the folder safe: a user who dropped their own files into an
# existing install folder would lose them to the uninstaller's recursive delete, so the
# check runs whether or not one is there. The two sentinels themselves are ours.
$sentinel = Join-Path $InstallDir $sentinelName
$tempSentinel = Join-Path $InstallDir $tempSentinelName
if ($InstallDir -eq [IO.Path]::GetPathRoot($InstallDir).TrimEnd('\')) {
    throw "Choose a folder for RinCast, not the root of a drive ($InstallDir)."
}
if (Test-Path -LiteralPath $InstallDir) {
    $known = $packageItems + @($sentinelName, $tempSentinelName, 'desktop.ini', 'Thumbs.db')
    $existing = @(Get-ChildItem -LiteralPath $InstallDir -Force)
    $unknown = @($existing | Where-Object { ($known -notcontains $_.Name) -and ($_.Name -notlike '*.in-use-*') })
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
            if ($sid -eq 'S-1-3-0') { continue } # CREATOR OWNER (inherit-only placeholder)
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
$legacyInstallDir = (Get-ItemProperty $legacyUserUn -ErrorAction SilentlyContinue).InstallLocation
if ($legacyInstallDir) { $legacyInstallDir = $legacyInstallDir.TrimEnd('\') }
$prevMachineUn = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\RinCast'
$prevMachineInstallDir = (Get-ItemProperty $prevMachineUn -ErrorAction SilentlyContinue).InstallLocation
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
    if ($isAdmin) {
        Add-Type -Namespace 'RinCastSetup' -Name 'NativeMove' -MemberDefinition @'
            [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
            public static extern bool MoveFileExW(string lpExistingFileName, string lpNewFileName, int dwFlags);
'@ -ErrorAction SilentlyContinue
    }
    $script:scheduledInUseCleanup = $false
    function Copy-FileSafe([string]$srcFile, [string]$dstFile) {
        $dstParent = Split-Path -Parent $dstFile
        if (-not (Test-Path -LiteralPath $dstParent)) { [System.IO.Directory]::CreateDirectory($dstParent) | Out-Null }
        try {
            Copy-Item -LiteralPath $srcFile -Destination $dstFile -Force -ErrorAction Stop
        } catch {
            if (-not (Test-Path -LiteralPath $dstFile)) { throw }
            $inUse = "$dstFile.in-use-$PID-$([Environment]::TickCount)"
            Move-Item -LiteralPath $dstFile -Destination $inUse -Force -ErrorAction Stop
            $scheduled = $false
            if ($isAdmin -and ('RinCastSetup.NativeMove' -as [type])) {
                try {
                    $scheduled = [bool][RinCastSetup.NativeMove]::MoveFileExW($inUse, $null, 4) # MOVEFILE_DELAY_UNTIL_REBOOT
                } catch {}
            }
            Copy-Item -LiteralPath $srcFile -Destination $dstFile -Force -ErrorAction Stop
            if ($scheduled) { $script:scheduledInUseCleanup = $true }
        }
    }
    foreach ($item in $packageItems) {
        $from = Join-Path $source $item
        if (-not (Test-Path -LiteralPath $from)) { continue }
        $dst = Join-Path $InstallDir $item
        if (Test-Path -LiteralPath $from -PathType Container) {
            Get-ChildItem -LiteralPath $from -Recurse -File | ForEach-Object {
                $rel = $_.FullName.Substring($from.Length).TrimStart('\')
                Copy-FileSafe $_.FullName (Join-Path $dst $rel)
            }
        } else {
            Copy-FileSafe $from $dst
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
$null = Invoke-Guarded 'Removing the old firewall rules' {
    # A95: read the names first, then delete one at a time. Get-NetFirewallRule piped into
    # Remove-NetFirewallRule deletes out of the enumerator it is still walking, and once the
    # store shifts under it the next MoveNext is the "file not specified" failure. Two identical
    # 'RinCast Streamer' rules were left behind that way, so this also deduplicates on the way in.
    # The rule RinCast Streamer writes itself has the same name, outside the group, and dismissing
    # Windows' firewall prompt leaves "Block" rules for the exe, which win over Allow rules.
    $names = @(Get-NetFirewallRule -Group 'RinCast' -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name)
    $names += @(Get-NetFirewallRule -DisplayName 'RinCast Streamer' -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name)
    $names += @(Get-NetFirewallRule -DisplayName 'rincast streamer.exe' -ErrorAction SilentlyContinue |
        Where-Object Action -eq 'Block' | Select-Object -ExpandProperty Name)
    $left = @()
    foreach ($name in ($names | Where-Object { $_ } | Select-Object -Unique)) {
        try { Remove-NetFirewallRule -Name $name -ErrorAction Stop } catch { $left += "$name ($($_.Exception.Message))" }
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
            if (@(Get-NetFirewallRule -Group 'RinCast' -ErrorAction SilentlyContinue |
                Where-Object { $_.DisplayName -eq $spec.DisplayName }).Count) { break }
            if ($try -gt 1) { Start-Sleep -Milliseconds 500 }
            try { New-NetFirewallRule @spec -ErrorAction Stop | Out-Null; break }
            catch {
                if ($try -eq 2) { throw }
                Warn "$what failed, trying once more [$(Get-ErrorAt $_), $(Get-ErrorDetail $_.Exception)]: $($_.Exception.Message)"
            }
        }
    }
}
# A95: say it out loud rather than leave a hole. A rule that reported success but never landed,
# or one an old Block rule still covers, looks exactly like a working install from here.
$null = Invoke-Guarded 'Checking the firewall rules took effect' {
    $rules = @(Get-NetFirewallRule -Group 'RinCast' -ErrorAction SilentlyContinue)
    $present = @($rules | Select-Object -ExpandProperty DisplayName)
    $absent = @('RinCast Streamer', 'RinCast discovery (UDP 38710)', 'RinCast streaming (UDP 38711)') |
        Where-Object { $present -notcontains $_ }
    if ($absent) { throw "still missing: $($absent -join ', ')" }
    $blocked = @(Get-NetFirewallApplicationFilter -Program $exe -ErrorAction SilentlyContinue |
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
        New-ItemProperty -Path $xrKey -Name $manifest -Value 0 -PropertyType DWord -Force -ErrorAction Stop | Out-Null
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
    $steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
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
                    if (-not $expectedThumbprint -and (Test-Path -LiteralPath $thumbFile)) {
                        $rawThumb = Get-Content -LiteralPath $thumbFile -TotalCount 1
                        if ($rawThumb) { $expectedThumbprint = ($rawThumb -replace '[\s:]', '').Trim() }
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
                    $sig = Get-AuthenticodeSignature -FilePath ([WildcardPattern]::Escape($cat)) -ErrorAction Stop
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
        New-ItemProperty -Path $un -Name $k -Value $props[$k] -PropertyType $type -Force -ErrorAction Stop | Out-Null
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
            if ((Get-ServiceScStartType 'RinCastService') -eq 'disabled' -and $script:serviceOrigStartType) {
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
        Remove-ItemProperty -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'RinCast Streamer' -ErrorAction SilentlyContinue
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

