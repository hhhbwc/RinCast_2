<#
  Downloads the build-time dependencies that are not vendored in third_party/:
  the Windows Driver Kit and Windows SDK NuGet packages (for the audio driver).

      powershell -ExecutionPolicy Bypass -File scripts\fetch-deps.ps1 [-Dest <folder>]

  Everything else (Monocypher, Opus, OpenXR/OpenVR headers, NVENC/AMF headers,
  WebView2, stb, nlohmann/json, fonts) is vendored in third_party/. Android
  builds need Android Studio (or the SDK + NDK 27.3.13750724 + CMake 3.22.1).
#>
#Requires -Version 5.1
[CmdletBinding()]
param([string]$Dest)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

# Pinned nuget.exe release (RI-18): fixed version, SHA-256 hash and Authenticode
# signer are pinned and verified before the binary is moved into place.
$nugetVersion = '8.0.1'
$nugetUrl = "https://dist.nuget.org/win-x86-commandline/v$nugetVersion/nuget.exe"
$nugetExpectedSha256 = '9d5477e6945035f9200391f20e42446590f8eab173a0fef5dd34c00e6f2e67b7'
$nugetSignerSubject = 'CN=Microsoft Corporation'

# Not as the parameter's default: $PSScriptRoot can be empty there (seen on GitHub's runners).
if (-not $Dest) { $Dest = Join-Path (Split-Path -Parent $MyInvocation.MyCommand.Path) '..\deps' }
$wdkVersion = '10.0.28000.2526'
$sdkVersion = '10.0.28000.1721'

New-Item -ItemType Directory -Force $Dest | Out-Null
$Dest = (Resolve-Path $Dest).Path
$nuget = Join-Path $Dest 'nuget.exe'

function Test-NugetPackage {
    param([string]$Path)

    $hash = (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
    if ($hash -ne $nugetExpectedSha256) {
        Write-Host "nuget.exe SHA-256 mismatch: expected $nugetExpectedSha256, got $hash."
        return $false
    }

    $sig = Get-AuthenticodeSignature -LiteralPath $Path
    if ($sig.Status -ne [System.Management.Automation.SignatureStatus]::Valid) {
        Write-Host "nuget.exe Authenticode status is '$($sig.Status)'; expected Valid."
        return $false
    }

    $subject = ''
    if ($sig.SignerCertificate) { $subject = $sig.SignerCertificate.Subject }
    if (-not $subject -or $subject -notlike "*$nugetSignerSubject*") {
        Write-Host "nuget.exe signer certificate subject '$subject' does not contain '$nugetSignerSubject'."
        return $false
    }

    return $true
}

function Ensure-Nuget {
    if (Test-Path -LiteralPath $nuget) {
        if (Test-NugetPackage -Path $nuget) { return }
        Write-Host 'Cached nuget.exe failed verification; redownloading.'
        Remove-Item -LiteralPath $nuget -Force
    }

    $part = "$nuget.part"
    Write-Host 'Downloading nuget.exe'
    Invoke-WebRequest -Uri $nugetUrl -OutFile $part -UseBasicParsing

    if (-not (Test-NugetPackage -Path $part)) {
        Remove-Item -LiteralPath $part -Force -ErrorAction SilentlyContinue
        throw "nuget.exe failed SHA-256/Authenticode verification from $nugetUrl"
    }

    Move-Item -LiteralPath $part -Destination $nuget -Force
}

Ensure-Nuget

$packages = Join-Path $Dest 'packages'
foreach ($p in @(
        @{ Id = 'Microsoft.Windows.WDK.x64'; Version = $wdkVersion },
        @{ Id = 'Microsoft.Windows.SDK.CPP'; Version = $sdkVersion },
        @{ Id = 'Microsoft.Windows.SDK.CPP.x64'; Version = $sdkVersion })) {
    if (-not (Test-Path (Join-Path $packages "$($p.Id).$($p.Version)"))) {
        Write-Host "Fetching $($p.Id) $($p.Version)"
        & $nuget install $p.Id -Version $p.Version -OutputDirectory $packages -NonInteractive | Out-Null
    }
}
Write-Host "Dependencies are in $packages"
Write-Host "WDK_ROOT = $(Join-Path $packages "Microsoft.Windows.WDK.x64.$wdkVersion\c")"
