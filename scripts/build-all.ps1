<#
  Builds every RinCast component and stages the PC package in dist\RinCast.

      powershell -ExecutionPolicy Bypass -File scripts\build-all.ps1 [-Config Release] [-Skip pc,audio,headset,server]
                 [-WdkRoot <path>] [-Deps <folder>] [-TestSign] [-SignedAudio <folder>] [-OpenXR]
                 [-Package] [-DebugApk] [-BuildDir <folder>] [-OutDir <folder>]

  Outputs
    dist\RinCast\            PC package; run install.ps1 inside it
    dist\RinCast.apk         headset app (adb install -r dist\RinCast.apk)
    dist\RinCast-quest1.apk  the same app for the Quest 1 (it runs on the other headsets too)
    dist\rincast-server.exe  account server (also see server\Dockerfile)
    dist\rincast-server-linux-amd64, -linux-arm64   static Linux builds (systemd unit in server\deploy)
    dist\LICENSE, dist\THIRD_PARTY_NOTICES.md       licence texts for the server binaries

  With -Package, also the files to publish, named after the VERSION file:
    dist\RinCast-<version>-windows-x64.zip
    dist\RinCast-<version>.apk and RinCast-<version>-quest1.apk (with -debug added for -DebugApk)
    dist\rincast-server-<version>-windows-amd64.exe, -linux-amd64, -linux-arm64
    dist\SHA256SUMS.txt

  The audio driver is only staged when Windows can load it: from -SignedAudio (a folder
  with the Microsoft-signed rincastaudio.sys, .cat and RinCastAudio.inf), or with -TestSign
  for development machines. -Package refuses test-signed files and RinCast XR.

  Release APKs need the RINCAST_KEYSTORE variables (docs\BUILDING.md). Without them a plain
  build falls back to a debug APK, and -Package stops unless you pass -DebugApk.

  Requirements: Visual Studio 2022 (C++ desktop workload), CMake 3.22+,
  Android Studio (JBR, SDK, NDK 27.3.13750724), Go 1.26+ with a C compiler
  (gcc/MSVC) on PATH for the CGO-enabled `-race` test and native Windows server
  build (CGO_ENABLED=1; the static Linux cross builds disable CGO), and for the
  audio driver the WDK (scripts\fetch-deps.ps1).
#>
[CmdletBinding()]
param(
    [ValidateSet('Release', 'Debug')][string]$Config = 'Release',
    [string[]]$Skip = @(),
    [string]$WdkRoot = '',
    [string]$Deps = '',
    [switch]$TestSign,
    [string]$SignedAudio = '',
    [switch]$OpenXR,
    [switch]$Package,
    [switch]$DebugApk,
    [switch]$IncludeNeo2,
    [string]$BuildDir = '',
    [string]$OutDir = ''
)

$ErrorActionPreference = 'Stop'
$Skip = @($Skip | ForEach-Object { $_ -split ',' } | Where-Object { $_ -ne '' })  # powershell -File passes "a,b" as one string
# R11 E11-06: reject typos/mis-cased tokens instead of silently building everything.
$skipTokens = 'pc', 'audio', 'headset', 'server'
$badSkip = @($Skip | Where-Object { $skipTokens -notcontains $_.ToLowerInvariant() })
if ($badSkip) { throw "Unknown -Skip value(s): $($badSkip -join ', '). Valid values: $($skipTokens -join ', ')." }
$Skip = @($Skip | ForEach-Object { $_.ToLowerInvariant() })
$root = (Resolve-Path (Join-Path $PSScriptRoot '..')).Path
# Absolute: later steps run from other folders. Windows PowerShell's Join-Path breaks when the
# child is already rooted (e.g. -OutDir 'D:\out'), so rooted paths skip the join (R11 E11-01).
function Resolve-ArgPath([string]$p) {
    if ([IO.Path]::IsPathRooted($p)) { return [IO.Path]::GetFullPath($p) }
    return [IO.Path]::GetFullPath((Join-Path (Get-Location).ProviderPath $p))
}
$build = if ($BuildDir) { Resolve-ArgPath $BuildDir } else { Join-Path $root 'build' }
$dist = if ($OutDir) { Resolve-ArgPath $OutDir } else { Join-Path $root 'dist' }
$stage = Join-Path $dist 'RinCast'
$version = (Get-Content (Join-Path $root 'VERSION') -TotalCount 1).Trim()
$notices = "$root\LICENSE", "$root\THIRD_PARTY_NOTICES.md"
$signingVars = 'RINCAST_KEYSTORE', 'RINCAST_KEYSTORE_PASSWORD', 'RINCAST_KEY_ALIAS', 'RINCAST_KEY_PASSWORD'
$missingSigning = @($signingVars | Where-Object { -not [Environment]::GetEnvironmentVariable($_) })

function Step($text) { Write-Host "`n== $text" -ForegroundColor Cyan }
function Run($exe, [string[]]$arguments) {
    & $exe @arguments
    if ($LASTEXITCODE -ne 0) { throw "$exe failed with exit code $LASTEXITCODE" }
}
function Find-Package($pattern) {
    $roots = @($Deps, (Join-Path $root 'deps')) | Where-Object { $_ -and (Test-Path $_) }
    foreach ($r in $roots) {
        $hit = Get-ChildItem (Join-Path $r 'packages') -Directory -Filter $pattern -ErrorAction SilentlyContinue | Select-Object -Last 1
        if ($hit) { return $hit.FullName }
    }
    return $null
}
# Windows loads a driver for ordinary users only with Microsoft's signature on its catalog.
function Assert-MicrosoftSigned($dir) {
    $cat = Join-Path $dir 'rincastaudio.cat'
    if (-not (Test-Path $cat)) { throw "$cat is missing, so the audio driver in $dir isn't signed." }
    $sig = Get-AuthenticodeSignature $cat
    if ($sig.Status -ne 'Valid' -or $sig.SignerCertificate.Subject -notmatch 'Microsoft Windows Hardware') {
        throw "$cat isn't signed by Microsoft (status $($sig.Status), signer $($sig.SignerCertificate.Subject))."
    }
}

# Fail before the long builds, not after them.
if ($Package) {
    if ($Config -ne 'Release') { throw '-Package needs -Config Release.' }
    if ($TestSign) { throw '-Package refuses -TestSign: a test-signed driver must never be published.' }
    if ($OpenXR) { throw '-Package refuses -OpenXR: RinCast XR contains components that cannot be redistributed.' }
    if ($Skip -notcontains 'headset' -and -not $DebugApk -and $missingSigning) {
        throw "-Package needs a signed APK. Set $($missingSigning -join ', ') (see docs\BUILDING.md), or pass -DebugApk."
    }
}
if ($TestSign -and $SignedAudio) { throw 'Use either -TestSign or -SignedAudio, not both.' }

New-Item -ItemType Directory -Force $dist | Out-Null

# ---- PC: streamer, SteamVR driver, tools --------------------------------------
if ($Skip -notcontains 'pc') {
    Step 'PC components'
    $xrOption = if ($OpenXR) { 'ON' } else { 'OFF' }
    Run cmake @('-S', "$root\pc", '-B', "$build\pc", '-G', 'Visual Studio 17 2022', '-A', 'x64', "-DRINCAST_BUILD_OPENXR=$xrOption")
    Run cmake @('--build', "$build\pc", '--config', $Config, '--parallel')
    # SteamVR may have the staged driver loaded (or the streamer may be running from dist):
    # files in use can't be deleted or overwritten, but they can be renamed aside.
    function Copy-Replacing([string]$from, [string]$toDir) {
        if (Test-Path $from -PathType Container) {
            $target = Join-Path $toDir (Split-Path $from -Leaf)
            New-Item -ItemType Directory -Force $target | Out-Null
            Get-ChildItem $from | ForEach-Object { Copy-Replacing $_.FullName $target }
            return
        }
        $dest = Join-Path $toDir (Split-Path $from -Leaf)
        try {
            Copy-Item $from $dest -Force -ErrorAction Stop
        } catch {
            $aside = "$dest.in-use-$(Get-Date -Format yyyyMMddHHmmss)"
            Rename-Item $dest $aside -ErrorAction Stop
            Copy-Item $from $dest -Force
            Write-Warning "$dest was in use; the old file was renamed to $(Split-Path $aside -Leaf)"
        }
    }
    if (Test-Path $stage) {
        Get-ChildItem $stage -Recurse -File -Filter '*.in-use-*' -ErrorAction SilentlyContinue |
            Remove-Item -Force -ErrorAction SilentlyContinue
        Remove-Item $stage -Recurse -Force -ErrorAction SilentlyContinue  # whatever is not locked
    }
    New-Item -ItemType Directory -Force $stage | Out-Null
    $bin = Join-Path $build "pc\bin\$Config"
    $items = @('RinCast Streamer.exe', 'RinCast Service.exe', 'RinCast Capture.exe', 'rincast-audio-setup.exe', 'ui', 'driver')
    # Only when asked for: an older build folder may still hold a runtime from before.
    if ($OpenXR -and (Test-Path "$bin\openxr")) { $items += 'openxr' }
    foreach ($item in $items) { Copy-Replacing (Join-Path $bin $item) $stage }
    # The setup program without files in it is the uninstaller.
    Copy-Item (Join-Path $bin 'Uninstall RinCast.exe') (Join-Path $stage 'Uninstall RinCast.exe') -Force
    Copy-Item "$root\pc\installer\install.ps1", "$root\pc\installer\uninstall.ps1", "$root\VERSION" $stage -Force
    Copy-Item $notices $stage -Force
    New-Item -ItemType Directory -Force "$stage\LICENSES" | Out-Null
    $licenses = @{
        'Inter.txt'            = 'third_party\fonts\Inter-LICENSE.txt'
        'MaterialSymbols.txt'  = 'third_party\fonts\MaterialSymbols-LICENSE.txt'
        'Monocypher.md'        = 'third_party\monocypher\LICENCE.md'
        'OpenVR.txt'           = 'third_party\openvr\LICENSE'
        'OpenXR.txt'           = 'third_party\openxr\LICENSE'
        'Opus.txt'             = 'third_party\opus\COPYING'
        'WebView2.txt'         = 'third_party\webview2\LICENSE.txt'
        'SimpleAudioSample.txt' = 'pc\audio-driver\LICENSE.ms-pl'
    }
    if ($items -contains 'openxr') {
        $licenses['VDXR.txt'] = 'pc\runtime-openxr\LICENSE.vdxr'
        $licenses['VDXR-third-party.txt'] = 'pc\runtime-openxr\THIRD_PARTY.vdxr'
    }
    foreach ($k in $licenses.Keys) { Copy-Item (Join-Path $root $licenses[$k]) (Join-Path "$stage\LICENSES" $k) -Force }
}

# Installer scripts are package data, not build output. Refresh them even when -Skip pc
# reuses an existing stage: r35..r37 were packed from a stage last refreshed on 12-29, so the
# r34 installfix (legacy flat-layout allowance in install.ps1) never reached those packages and
# every Setup stopped at preflight with "already contains other files (...)".
if (Test-Path $stage) {
    Copy-Item "$root\pc\installer\install.ps1", "$root\pc\installer\uninstall.ps1", "$root\VERSION" $stage -Force
    Copy-Item $notices $stage -Force
}

# ---- Audio driver -------------------------------------------------------------
# Only clear the staged audio when we are (re)building or restaging it; skipping
# audio must not delete a pre-existing staged driver.
if ($Skip -notcontains 'audio' -and (Test-Path "$stage\audio")) { Remove-Item "$stage\audio" -Recurse -Force }
$audioToStage = $null
if ($SignedAudio) {
    Assert-MicrosoftSigned $SignedAudio
    $audioToStage = $SignedAudio
}
if ($Skip -notcontains 'audio' -and -not $SignedAudio) {
    Step 'Audio driver (RinCast Speaker / RinCast Microphone)'
    if (-not $WdkRoot) {
        $pkg = Find-Package 'Microsoft.Windows.WDK.x64.*'
        if ($pkg) { $WdkRoot = Join-Path $pkg 'c' }
    }
    if (-not $WdkRoot) {
        if ($TestSign) { throw 'WDK not found. Run scripts\fetch-deps.ps1 or pass -WdkRoot.' }
        Write-Warning 'WDK not found; skipping the audio driver build. Release packages use Steam''s streaming devices.'
    } else {
        # CMake reads these two when it first configures a build folder.
        $env:CXXFLAGS = "/experimental:deterministic /pathmap:$root=rincast"
        $env:LDFLAGS = '/PDBALTPATH:%_PDB%'
        try {
            Run cmake @('-S', "$root\pc\audio-driver", '-B', "$build\audio", '-G', 'Visual Studio 17 2022', '-A', 'x64', "-DWDK_ROOT=$WdkRoot")
        } finally { $env:CXXFLAGS = $null; $env:LDFLAGS = $null }
        Run cmake @('--build', "$build\audio", '--config', $Config)
        $pkgDir = Join-Path $build 'audio\package'
        New-Item -ItemType Directory -Force $pkgDir | Out-Null
        Remove-Item "$pkgDir\*.cer" -Force -ErrorAction SilentlyContinue
        Copy-Item "$build\audio\$Config\rincastaudio.sys", "$root\pc\audio-driver\RinCastAudio.inf" $pkgDir -Force
        # Stamp the INF date/version, then create the catalog. DriverVer is what Windows
        # ranks driver packages by, so it has to move whenever the driver does: the version
        # comes from VERSION and the date is the last commit that touched pc\audio-driver,
        # which keeps two builds of one commit identical while a real driver change always
        # dates forward (audit RC-1). Only this package copy is stamped - the checked-in INF
        # keeps a readable baseline, and a -SignedAudio folder is never touched because its
        # catalog was signed over its own INF.
        if ($version -match '^(\d+)\.(\d+)\.(\d+)') {
            $driverVer = "$($Matches[1]).$($Matches[2]).$($Matches[3]).0"
        } else {
            throw "VERSION '$version' is not major.minor.patch; cannot stamp DriverVer."
        }
        $driverDate = ''
        try {
            $driverDate = (& git -C $root log -1 --format=%cd --date=format-local:%m/%d/%Y -- pc/audio-driver 2>$null | Select-Object -First 1).Trim()
        } catch { $driverDate = '' }
        if ($driverDate -notmatch '^\d{2}/\d{2}/\d{4}$') {
            $driverDate = Get-Date -Format 'MM/dd/yyyy'
            Write-Warning "git gave no commit date for pc\audio-driver; DriverVer uses today ($driverDate)."
        }
        $infPath = Join-Path $pkgDir 'RinCastAudio.inf'
        # Latin-1 round-trips every byte, so the INF's CRLF endings and any ANSI byte
        # survive the rewrite; Setup wants an ANSI INF, not a UTF-8 one.
        $infEnc = [Text.Encoding]::GetEncoding(28591)
        $infText = [IO.File]::ReadAllText($infPath, $infEnc)
        # Count the matches, don't compare the text: on a release whose baseline already
        # agrees with VERSION the replacement is a no-op and the file must still be fine.
        $dvHits = [regex]::Matches($infText, '(?m)^DriverVer[^\r\n]*')
        if ($dvHits.Count -ne 1) { throw "Expected one DriverVer line in $infPath, found $($dvHits.Count)." }
        $stamped = [regex]::Replace($infText, '(?m)^DriverVer[^\r\n]*', "DriverVer   = $driverDate,$driverVer")
        [IO.File]::WriteAllText($infPath, $stamped, $infEnc)
        Write-Host "  DriverVer = $driverDate,$driverVer"
        $srcInf = [IO.File]::ReadAllText("$root\pc\audio-driver\RinCastAudio.inf", $infEnc)
        $srcInfVer = if ($srcInf -match 'DriverVer\s*=\s*[^,]+,\s*([0-9.]+)') { $Matches[1] } else { '' }
        if ($srcInfVer -ne $driverVer) {
            Write-Warning "pc\audio-driver\RinCastAudio.inf still says DriverVer version '$srcInfVer'; update its baseline to $driverVer so a source-tree install matches the package."
        }
        # Create the catalog.
        $inf2cat = Get-ChildItem $WdkRoot -Recurse -Filter Inf2Cat.exe | Select-Object -First 1
        Run $inf2cat.FullName @("/driver:$pkgDir", '/os:10_X64,10_RS5_X64,10_VB_X64,10_CO_X64,10_NI_X64,10_GE_X64', '/uselocaltime')
        if ($TestSign) {
            & "$PSScriptRoot\audio\test-sign.ps1" -Package $pkgDir
            $audioToStage = $pkgDir
        } else {
            Write-Host "The unsigned driver is in $pkgDir and isn't staged: Windows won't load it. See docs\BUILDING.md."
        }
    }
}
if ($audioToStage -and (Test-Path $stage)) {
    New-Item -ItemType Directory -Force "$stage\audio" | Out-Null
    Copy-Item "$audioToStage\*" "$stage\audio" -Force
}

# ---- Headset app --------------------------------------------------------------
if ($Skip -notcontains 'headset') {
    Step 'Headset app'
    if (-not $env:JAVA_HOME) {
        $jbr = Join-Path $env:ProgramFiles 'Android\Android Studio\jbr'
        if (Test-Path $jbr) { $env:JAVA_HOME = $jbr }
    }
    $flavor = $Config.ToLower()
    if ($flavor -eq 'release' -and ($DebugApk -or $missingSigning)) {
        if (-not $DebugApk) { Write-Warning "$($missingSigning -join ', ') not set; building a debug APK. See docs\BUILDING.md." }
        $flavor = 'debug'
    }
    $tasks = if ($flavor -eq 'release') {
        @('assembleStandardRelease', 'assembleQuest1Release')
    } else {
        @('assembleStandardDebug', 'assembleQuest1Debug')
    }
    if ($IncludeNeo2) {
        $tasks += if ($flavor -eq 'release') { 'assembleNeo2Release' } else { 'assembleNeo2Debug' }
    }
    Push-Location "$root\headset"
    try { Run '.\gradlew.bat' ($tasks + @('--no-daemon', '--console=plain')) } finally { Pop-Location }
    Copy-Item "$root\headset\app\build\outputs\apk\standard\$flavor\app-standard-$flavor.apk" "$dist\RinCast.apk" -Force
    Copy-Item "$root\headset\app\build\outputs\apk\quest1\$flavor\app-quest1-$flavor.apk" "$dist\RinCast-quest1.apk" -Force
    if ($IncludeNeo2) {
        Copy-Item "$root\headset\app\build\outputs\apk\neo2\$flavor\app-neo2-$flavor.apk" "$dist\RinCast-neo2.apk" -Force
    }
}

# ---- Server -------------------------------------------------------------------
if ($Skip -notcontains 'server') {
    Step 'Account server'
    Push-Location "$root\server"
    # Preserve the caller's Go environment. The native Windows test/build pins
    # windows/amd64 with CGO enabled (-race needs CGO + a C compiler); the static
    # Linux cross builds disable CGO. Restore every saved variable afterwards,
    # including CXXFLAGS/LDFLAGS which the audio driver section may have set.
    $saved = @{
        GOOS = $env:GOOS; GOARCH = $env:GOARCH; CGO_ENABLED = $env:CGO_ENABLED
        CXXFLAGS = $env:CXXFLAGS; LDFLAGS = $env:LDFLAGS
    }
    try {
        $env:GOOS = 'windows'; $env:GOARCH = 'amd64'; $env:CGO_ENABLED = '1'
        Run go @('test', '-race', '-count=1', './...')
        Run go @('build', '-trimpath', '-ldflags', '-s -w', '-o', "$dist\rincast-server.exe", '.')
        # Static Linux builds for servers (x86-64 and ARM64, e.g. Ampere/Graviton).
        $env:GOOS = 'linux'; $env:CGO_ENABLED = '0'
        foreach ($arch in 'amd64', 'arm64') {
            $env:GOARCH = $arch
            Run go @('build', '-trimpath', '-ldflags', '-s -w', '-o', "$dist\rincast-server-linux-$arch", '.')
        }
    } finally {
        $env:GOOS = $saved.GOOS; $env:GOARCH = $saved.GOARCH; $env:CGO_ENABLED = $saved.CGO_ENABLED
        $env:CXXFLAGS = $saved.CXXFLAGS; $env:LDFLAGS = $saved.LDFLAGS
        Pop-Location
    }
    Copy-Item $notices $dist -Force
}

# ---- Release package ----------------------------------------------------------
if ($Package) {
    Step "Release package $version"
    if (-not (Test-Path "$stage\RinCast Streamer.exe")) { throw "$stage has no streamer. Don't skip pc when packaging." }
    # A stage kept across -Skip pc runs can carry an older installer script than pc\installer
    # (r35..r37 shipped the pre-r34-installfix install.ps1 and failed on every upgrade). Pack
    # only when the staged scripts and VERSION are byte-identical to the source tree.
    foreach ($pair in @(
        @("$root\pc\installer\install.ps1", "$stage\install.ps1"),
        @("$root\pc\installer\uninstall.ps1", "$stage\uninstall.ps1"),
        @("$root\VERSION", "$stage\VERSION"))) {
        if (-not (Test-Path -LiteralPath $pair[1]) -or
            (Get-FileHash -LiteralPath $pair[0]).Hash -ne (Get-FileHash -LiteralPath $pair[1]).Hash) {
            throw "Stage is stale: $($pair[1]) does not match $($pair[0]). Refresh the stage before packaging."
        }
    }

    $cer = @(Get-ChildItem $stage -Recurse -File -Filter '*.cer')
    if ($cer) { throw "Refusing to package a test certificate: $($cer.FullName -join ', ')" }
    if (Test-Path "$stage\openxr") { throw "Refusing to package RinCast XR: $stage\openxr exists." }
    if (Test-Path "$stage\audio") { Assert-MicrosoftSigned "$stage\audio" }
    $inUse = @(Get-ChildItem $stage -Recurse -File -Filter '*.in-use-*')
    if ($inUse) { throw "Close whatever is running from $stage and build again: $($inUse.FullName -join ', ')" }
    foreach ($f in $notices) {
        if (-not (Test-Path (Join-Path $stage (Split-Path $f -Leaf)))) { throw "$f is missing from $stage." }
    }

    $shortSha = ''
    try { $shortSha = (& git -C $root rev-parse --short HEAD 2>$null).Trim() } catch {}
    # A dirty working tree gets an explicit -dirty tag so a packaged build can't be
    # mistaken for a clean commit build.
    $dirty = ''
    try { if ((& git -C $root status --porcelain 2>$null).Trim()) { $dirty = '-dirty' } } catch {}
    $verTag = if ($shortSha) { "$version-$shortSha$dirty" } else { "$version$dirty" }

    $published = @()
    $zip = Join-Path $dist "RinCast-$verTag-windows-x64.zip"
    # Entry by entry: Windows PowerShell's Compress-Archive and CreateFromDirectory write
    # backslashes into the entry names, which other unzip tools don't treat as folders.
    Add-Type -AssemblyName System.IO.Compression, System.IO.Compression.FileSystem
    if (Test-Path $zip) { Remove-Item $zip -Force }
    $stageFull = (Resolve-Path $stage).Path
    $archive = [IO.Compression.ZipFile]::Open($zip, [IO.Compression.ZipArchiveMode]::Create)
    try {
        foreach ($file in Get-ChildItem $stageFull -Recurse -File -Force) {
            $entry = 'RinCast/' + $file.FullName.Substring($stageFull.Length + 1).Replace('\', '/')
            [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($archive, $file.FullName, $entry, [IO.Compression.CompressionLevel]::Optimal) | Out-Null
        }
    } finally { $archive.Dispose() }
    $published += $zip
    # The same files in one program that installs them: what most people download.
    $setupBin = if ($bin) { Join-Path $bin 'RinCast Setup.exe' } else { Join-Path $build "pc\bin\$Config\RinCast Setup.exe" }
    if (-not (Test-Path $setupBin)) { throw "Missing $setupBin." }
    $setup = Join-Path $dist "RinCast-$verTag-Setup.exe"
    & $setupBin --pack $stageFull $setup | Out-Null
    if ($LASTEXITCODE -ne 0 -or -not (Test-Path $setup)) { throw "Packing $setup failed." }
    $published += $setup
    if ($Skip -notcontains 'headset') {
        $suffix = if ($flavor -eq 'release') { '' } else { '-debug' }
        $apks = [ordered]@{
            'RinCast.apk'        = "RinCast-$verTag$suffix.apk"
            'RinCast-quest1.apk' = "RinCast-$verTag-quest1$suffix.apk"
        }
        if ($IncludeNeo2) {
            $apks['RinCast-neo2.apk'] = "RinCast-$verTag-neo2$suffix.apk"
        }
        $apkPublish = @()
        foreach ($k in $apks.Keys) {
            $srcApk = Join-Path $dist $k
            $dstApk = Join-Path $dist $apks[$k]
            Copy-Item $srcApk $dstApk -Force
            # Only drop the short-lived copy once the publish name exists (R11 E11-08 pattern).
            if (Test-Path $dstApk) { Remove-Item $srcApk -Force -ErrorAction SilentlyContinue; $published += $dstApk; $apkPublish += $dstApk }
        }
        # APK integrity gate: inspect every published APK before packaging; a failed
        # or rejected APK stops the package here instead of shipping unverified.
        $integrityTool = Join-Path $root 'tools\test-apk-integrity.py'
        $python = if (Get-Command python -ErrorAction SilentlyContinue) { 'python' }
                  elseif (Get-Command py -ErrorAction SilentlyContinue) { 'py' }
                  else { throw 'Python not found on PATH; required to run tools\test-apk-integrity.py.' }
        $integrityArgs = @($integrityTool)
        foreach ($apk in $apkPublish) { $integrityArgs += @('--apk', $apk) }
        $integrityArgs += '--out', (Join-Path $dist 'apk-integrity.json')
        Run $python $integrityArgs
    }
    if ($Skip -notcontains 'server') {
        $servers = @{ 'rincast-server.exe' = "rincast-server-$version-windows-amd64.exe"
            'rincast-server-linux-amd64' = "rincast-server-$version-linux-amd64"
            'rincast-server-linux-arm64' = "rincast-server-$version-linux-arm64" }
        foreach ($k in $servers.Keys) {
            $srcServer = Join-Path $dist $k
            $dstServer = Join-Path $dist $servers[$k]
            Copy-Item $srcServer $dstServer -Force
            # R11 E11-08: the publish copy replaces the intermediate dist\rincast-server* file;
            # only remove the source after the copy is confirmed to exist.
            if (Test-Path $dstServer) { Remove-Item $srcServer -Force -ErrorAction SilentlyContinue }
            $published += $dstServer
        }
    }
    $shaLines = $published | Sort-Object | ForEach-Object {
        "$((Get-FileHash $_ -Algorithm SHA256).Hash.ToLower())  $(Split-Path $_ -Leaf)"
    }
    $shaPath = Join-Path $dist 'SHA256SUMS.txt'
    [IO.File]::WriteAllText($shaPath, (($shaLines -join "`n") + "`n"), [Text.Encoding]::ASCII)
    $published | ForEach-Object { Write-Host "  $_" }
}

Write-Host "`nDone. Output in $dist" -ForegroundColor Green
