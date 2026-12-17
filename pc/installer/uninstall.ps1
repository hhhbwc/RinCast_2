<#
  Removes the per-user RinCast install: streamer, SteamVR driver registration, shortcuts,
  uninstaller entry and settings. System-wide firewall, OpenXR and audio-driver cleanup is
  only attempted when this script is explicitly run as administrator.

      powershell -ExecutionPolicy Bypass -File uninstall.ps1 [-KeepSettings]
#>
[CmdletBinding()]
param([switch]$KeepSettings)

$ErrorActionPreference = 'Continue'
$isAdmin = ([Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()).IsInRole(
    [Security.Principal.WindowsBuiltInRole]::Administrator)
$userUn = 'HKCU:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\RinCast'
$machineUn = 'HKLM:\SOFTWARE\Microsoft\Windows\CurrentVersion\Uninstall\RinCast'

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
    $loc = (Get-ItemProperty $userUn -ErrorAction SilentlyContinue).InstallLocation
    if ($loc) { $installDir = $loc.TrimEnd('\') }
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
        foreach ($rule in $acl.Access) {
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

$trustedAdminDir = $isAdmin -and (-not [string]::IsNullOrWhiteSpace($installDir)) -and
    (Test-Path -LiteralPath (Join-Path $installDir '.rincast-install')) -and (Test-AdminOnlyPathAcl $installDir)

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

$audioRestoreFailed = $false
$streamer = Join-Path $installDir 'RinCast Streamer.exe'
if (Test-Path -LiteralPath $streamer) {
    if ($isAdmin -and (-not $trustedAdminDir -or -not (Test-AdminOnlyPathAcl $streamer))) {
        Write-Warning "Skipping elevated audio restore because $streamer failed ACL check."
        $audioRestoreFailed = $true
    } else {
        try {
            $p = Start-Process -FilePath $streamer -ArgumentList '--restore-audio-defaults' -PassThru -ErrorAction Stop
            if ($p) {
                if (-not $p.WaitForExit(15000)) {
                    try { $p.Kill() } catch {}
                    $audioRestoreFailed = $true
                    Write-Warning 'Timed out waiting for RinCast Streamer to restore default audio devices.'
                } elseif ($p.ExitCode -ne 0) {
                    $audioRestoreFailed = $true
                }
            }
        } catch {
            $audioRestoreFailed = $true
            Write-Warning "Failed to restore default audio devices: $($_.Exception.Message)"
        }
    }
} else {
    $audioRestoreFailed = $true
    Write-Warning "RinCast Streamer.exe is missing at $streamer; could not restore default audio devices automatically. Please check Windows Sound settings to verify your default speaker and microphone."
}
if ($audioRestoreFailed) {
    Write-Host '!  Default audio devices could not be restored automatically. Please check Windows Sound settings to verify your default playback and recording devices.' -ForegroundColor Yellow
}

$audioRemoveIncomplete = $false
if ($isAdmin) {
    $setup = Join-Path $installDir 'rincast-audio-setup.exe'
    if (Test-Path -LiteralPath $setup) {
        if (-not $trustedAdminDir -or -not (Test-AdminOnlyPathAcl $setup)) {
            $audioRemoveIncomplete = $true
            Write-Warning "Skipping elevated audio driver removal because $setup failed ACL check."
            Write-Host '!  Skipping elevated audio driver removal because rincast-audio-setup.exe failed admin-only ACL check.' -ForegroundColor Yellow
        } else {
            $global:LASTEXITCODE = 0
            & $setup remove | Out-Null
            if ($LASTEXITCODE -eq 3010) {
                $audioRemoveIncomplete = $true
                Write-Host '!  Restart Windows to finish removing the RinCast audio driver.' -ForegroundColor Yellow
            } elseif ($LASTEXITCODE -ne 0) {
                $audioRemoveIncomplete = $true
                Write-Warning "rincast-audio-setup remove exited with code $LASTEXITCODE"
                Write-Host '!  Could not fully remove the RinCast audio driver (device may be in use). Restart Windows to finish removal.' -ForegroundColor Yellow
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
        if ($steamXr -and (Test-Path -LiteralPath $steamXr) -and (Test-AdminOnlyPathAcl $steamXr)) {
            Set-ItemProperty -LiteralPath $xr -Name ActiveRuntime -Value $steamXr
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
if ($vrpathreg -and (Test-Path -LiteralPath $vrpathreg)) {
    if ($isAdmin -and -not (Test-AdminOnlyPathAcl $vrpathreg)) {
        Write-Warning "Skipping elevated SteamVR driver unregistration because $vrpathreg failed admin-only ACL/reparse check."
        Write-Host "!  Skipping elevated SteamVR driver unregistration because $vrpathreg is not in an admin-only location." -ForegroundColor Yellow
    } else {
        $global:LASTEXITCODE = 0
        & $vrpathreg removedriver (Join-Path $installDir 'driver\rincast') | Out-Null
        if ($LASTEXITCODE -ne 0) { Write-Warning "vrpathreg removedriver exited with code $LASTEXITCODE" }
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
        Remove-Item -LiteralPath (Join-Path $env:LOCALAPPDATA 'RinCast') -Recurse -Force -ErrorAction SilentlyContinue
        if ($isAdmin) {
            Remove-Item -LiteralPath (Join-Path $env:ProgramData 'RinCast') -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

$isEmptyPath = [string]::IsNullOrWhiteSpace($installDir)
$isDriveRoot = (-not $isEmptyPath) -and ($installDir -eq [IO.Path]::GetPathRoot($installDir).TrimEnd('\'))
$isDefault = $installDir -ieq (Join-Path $env:LOCALAPPDATA 'Programs\RinCast') -or
    ($isAdmin -and $installDir -ieq (Join-Path $env:ProgramFiles 'RinCast'))
# Only the real marker authorises deleting the folder, as its own text says and as
# $trustedAdminDir and setup.cpp already require. .rincast-install.tmp alone means an
# install was interrupted before the copy finished: nothing has verified what is in
# there, so wiping it could take files that were never ours.
$hasMarker = (-not $isEmptyPath) -and (Test-Path -LiteralPath (Join-Path $installDir '.rincast-install'))
$hasReparse = (-not $isEmptyPath) -and $hasMarker -and (Test-ContainsReparsePoint $installDir)
if ($audioRemoveIncomplete) {
    Write-Host "RinCast was removed, but $installDir was kept so the audio driver can be removed after a restart. Run uninstall.ps1 again then, or delete the folder yourself." -ForegroundColor Yellow
} elseif (-not $isEmptyPath -and -not $isDriveRoot -and $hasMarker -and -not $hasReparse) {
    $dirB64 = [Convert]::ToBase64String([System.Text.Encoding]::UTF8.GetBytes($installDir))
    $cleanupScript = @"
`$target = [System.Text.Encoding]::UTF8.GetString([Convert]::FromBase64String('$dirB64'))
Start-Sleep -Seconds 2
for (`$i = 0; `$i -lt 5; `$i++) {
    if (-not (Test-Path -LiteralPath `$target)) { break }
    try {
        `$item = Get-Item -LiteralPath `$target -Force -ErrorAction Stop
        if ((`$item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) -ne 0) { break }
        if (-not (Test-Path -LiteralPath (Join-Path `$target '.rincast-install'))) { break }
        Remove-Item -LiteralPath `$target -Recurse -Force -ErrorAction Stop
        break
    } catch {
        Start-Sleep -Milliseconds 500
    }
}
"@
    $encodedCmd = [Convert]::ToBase64String([System.Text.Encoding]::Unicode.GetBytes($cleanupScript))
    $psExe = Join-Path $PSHOME 'powershell.exe'
    Start-Process -FilePath $psExe -WindowStyle Hidden -ArgumentList @('-NoProfile', '-NonInteractive', '-EncodedCommand', $encodedCmd)
    Write-Host 'RinCast was removed.' -ForegroundColor Green
} elseif ($hasReparse) {
    Write-Host "RinCast was removed, but $installDir was kept because it contains a reparse point. Delete it yourself if you don't need it." -ForegroundColor Yellow
} else {
    Write-Host "RinCast was removed, but $installDir was kept because it has no installer marker. Delete it yourself if you don't need it." -ForegroundColor Yellow
}

