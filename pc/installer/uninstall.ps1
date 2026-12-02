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

$installDir = $PSScriptRoot.TrimEnd('\')
if ($isAdmin) {
    # Never let user-writable HKCU redirect an elevated uninstall.
    if (-not (Test-Path (Join-Path $installDir '.rincast-install'))) {
        $loc = (Get-ItemProperty $machineUn -ErrorAction SilentlyContinue).InstallLocation
        if ($loc) { $installDir = $loc.TrimEnd('\') }
    }
} else {
    $loc = (Get-ItemProperty $userUn -ErrorAction SilentlyContinue).InstallLocation
    if ($loc) { $installDir = $loc.TrimEnd('\') }
}

function Test-AdminOnlyPathAcl([string]$Path) {
    if (-not (Test-Path -LiteralPath $Path)) { return $false }
    $allowedOwners = @(
        'S-1-5-18', 'S-1-5-32-544',
        'S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464'
    )
    $allowedWriters = $allowedOwners + @('S-1-3-0')
    $cur = [System.IO.Path]::GetFullPath($Path).TrimEnd('\')
    if ($cur -match '^[A-Za-z]:$') { $cur += '\' }
    $root = [System.IO.Path]::GetPathRoot($cur)
    while ($true) {
        $item = Get-Item -LiteralPath $cur -Force -ErrorAction SilentlyContinue
        if (-not $item) { return $false }
        if ($item.Attributes -band [System.IO.FileAttributes]::ReparsePoint) { return $false }
        $acl = Get-Acl -LiteralPath $cur -ErrorAction SilentlyContinue
        if (-not $acl) { return $false }
        $ownerSid = $acl.GetOwner([System.Security.Principal.SecurityIdentifier]).Value
        if ($allowedOwners -notcontains $ownerSid) { return $false }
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

$trustedAdminDir = $isAdmin -and (Test-Path (Join-Path $installDir '.rincast-install')) -and (Test-AdminOnlyPathAcl $installDir)

if ($isAdmin) {
    $serviceExe = Join-Path $installDir 'RinCast Service.exe'
    if ($trustedAdminDir -and (Test-Path $serviceExe) -and (Test-AdminOnlyPathAcl $serviceExe)) {
        & $serviceExe --uninstall | Out-Null
    } else {
        $svc = Get-Service -Name 'RinCastService' -ErrorAction SilentlyContinue
        if ($svc) {
            Stop-Service -Name 'RinCastService' -Force -ErrorAction SilentlyContinue
            try { $svc.WaitForStatus('Stopped', [TimeSpan]::FromSeconds(20)) } catch {}
            & sc.exe delete RinCastService | Out-Null
        }
    }
}

$running = Get-Process 'RinCast Streamer' -ErrorAction SilentlyContinue
if ($running) {
    $running | Stop-Process -Force
    $running | Wait-Process -Timeout 10 -ErrorAction SilentlyContinue
}
$capRunning = Get-Process 'RinCast Capture' -ErrorAction SilentlyContinue
if ($capRunning) {
    $capRunning | Stop-Process -Force -ErrorAction SilentlyContinue
    $capRunning | Wait-Process -Timeout 5 -ErrorAction SilentlyContinue
}

$audioRestoreFailed = $false
$streamer = Join-Path $installDir 'RinCast Streamer.exe'
if (Test-Path $streamer) {
    if ($isAdmin -and (-not $trustedAdminDir -or -not (Test-AdminOnlyPathAcl $streamer))) {
        Write-Warning "Skipping elevated audio restore because $streamer failed ACL check."
        $audioRestoreFailed = $true
    } else {
        try {
            $p = Start-Process -FilePath $streamer -ArgumentList '--restore-audio-defaults' -Wait -PassThru -ErrorAction Stop
            if ($p -and $p.ExitCode -ne 0) { $audioRestoreFailed = $true }
        } catch {
            $audioRestoreFailed = $true
            Write-Warning "Failed to restore default audio devices: $($_.Exception.Message)"
        }
    }
}

if ($isAdmin) {
    $setup = Join-Path $installDir 'rincast-audio-setup.exe'
    if ($trustedAdminDir -and (Test-Path $setup) -and (Test-AdminOnlyPathAcl $setup)) { & $setup remove | Out-Null }

    foreach ($store in 'Root', 'TrustedPublisher') {
        Get-ChildItem "Cert:\LocalMachine\$store" | Where-Object Subject -eq 'CN=RinCast Test Signing' | Remove-Item -ErrorAction SilentlyContinue
    }

    $manifest = Join-Path $installDir 'openxr\rincast-openxr.json'
    $xr = 'HKLM:\SOFTWARE\Khronos\OpenXR\1'
    Remove-ItemProperty -Path "$xr\AvailableRuntimes" -Name $manifest -ErrorAction SilentlyContinue
    $active = (Get-ItemProperty $xr -ErrorAction SilentlyContinue).ActiveRuntime
    if ($active -and ($active -ieq $manifest)) {
        $steam = (Get-ItemProperty 'HKCU:\Software\Valve\Steam' -ErrorAction SilentlyContinue).SteamPath
        $steamXr = if ($steam) { Join-Path $steam 'steamapps\common\SteamVR\steamxr_win64.json' }
        if ($steamXr -and (Test-Path $steamXr)) { Set-ItemProperty $xr -Name ActiveRuntime -Value $steamXr }
        else { Remove-ItemProperty $xr -Name ActiveRuntime -ErrorAction SilentlyContinue }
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
if ($vrpathreg -and (Test-Path $vrpathreg)) {
    & $vrpathreg removedriver (Join-Path $installDir 'driver\rincast') | Out-Null
    if ($LASTEXITCODE -ne 0) { Write-Warning "vrpathreg removedriver exited with code $LASTEXITCODE" }
}

Remove-ItemProperty 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Name 'RinCast Streamer' -ErrorAction SilentlyContinue
$programs = if ($isAdmin) { [Environment]::GetFolderPath('CommonPrograms') } else { [Environment]::GetFolderPath('Programs') }
Remove-Item (Join-Path $programs 'RinCast Streamer.lnk') -ErrorAction SilentlyContinue
$userInstall = (Get-ItemProperty $userUn -ErrorAction SilentlyContinue).InstallLocation
if (-not $userInstall -or $userInstall.TrimEnd('\') -ieq $installDir) { Remove-Item $userUn -Recurse -ErrorAction SilentlyContinue }
if ($isAdmin) {
    $machineInstall = (Get-ItemProperty $machineUn -ErrorAction SilentlyContinue).InstallLocation
    if (-not $machineInstall -or $machineInstall.TrimEnd('\') -ieq $installDir) { Remove-Item $machineUn -Recurse -ErrorAction SilentlyContinue }
}

if (-not $KeepSettings) {
    if ($audioRestoreFailed) {
        Write-Warning "Keeping RinCast data directories so replaced-audio-defaults.txt is preserved: $(Join-Path $env:LOCALAPPDATA 'RinCast') / $(Join-Path $env:ProgramData 'RinCast')"
    } else {
        Remove-Item (Join-Path $env:LOCALAPPDATA 'RinCast') -Recurse -Force -ErrorAction SilentlyContinue
        if ($isAdmin) {
            Remove-Item (Join-Path $env:ProgramData 'RinCast') -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

$isDriveRoot = $installDir -eq [IO.Path]::GetPathRoot($installDir).TrimEnd('\')
$isDefault = $installDir -ieq (Join-Path $env:LOCALAPPDATA 'Programs\RinCast') -or
    ($isAdmin -and $installDir -ieq (Join-Path $env:ProgramFiles 'RinCast'))
if (-not $isDriveRoot -and (Test-Path (Join-Path $installDir '.rincast-install'))) {
    Start-Process cmd.exe -WindowStyle Hidden -ArgumentList "/c timeout /t 2 >nul & rmdir /s /q `"$installDir`""
    Write-Host 'RinCast was removed.' -ForegroundColor Green
} else {
    Write-Host "RinCast was removed, but $installDir was kept because it has no installer marker. Delete it yourself if you don't need it." -ForegroundColor Yellow
}
