<#
.SYNOPSIS
    One-click installer & uninstaller for Order of the Sinking Star Upscaler Mod (DLSS 4.5 / FSR 4.1.2).
.DESCRIPTION
    Auto-detects your Steam installation of Order of the Sinking Star (AppID 499170),
    downloads dxgi.dll and your chosen preset INI from GitHub Releases, safely backs up
    any pre-existing dxgi.dll, and NEVER overwrites d3d12.dll (SCSKiller), scskiller.cfg, or saves.

    One-line install (Windows PowerShell):
      irm https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/main/scripts/install.ps1 | iex

    Install specific preset or uninstall:
      & ([scriptblock]::Create((irm https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/main/scripts/install.ps1))) -Preset balanced_fsr4_q
      & ([scriptblock]::Create((irm https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/main/scripts/install.ps1))) -Uninstall
#>
param(
    [ValidateSet("auto", "balanced_dlss45_m", "ultra_iq_dlss45_m", "balanced_fsr4_q")]
    [string]$Preset = "auto",
    [string]$GameDir = "",
    [string]$FfxDllPath = "",
    [string]$Repo = "noahhhi/sinking-star-upscaler",
    [string]$ReleaseTag = "latest",
    [switch]$Uninstall
)

$ErrorActionPreference = "Stop"

function Write-Info($msg) { Write-Host "[SinkingStar-Mod] $msg" -ForegroundColor Cyan }
function Write-Ok($msg)   { Write-Host "[SinkingStar-Mod] $msg" -ForegroundColor Green }
function Write-Warn($msg) { Write-Host "[SinkingStar-Mod] $msg" -ForegroundColor Yellow }

function Find-GameDirectory {
    param([string]$ExplicitDir)
    if ($ExplicitDir) {
        if (-not (Test-Path -LiteralPath (Join-Path $ExplicitDir "sinking_star.exe") -PathType Leaf)) {
            throw "Invalid explicit game directory: '$ExplicitDir' (sinking_star.exe not found)."
        }
        return (Resolve-Path -LiteralPath $ExplicitDir).Path
    }

    $candidates = [System.Collections.Generic.List[string]]::new()

    # 1. Read SteamPath from Registry and parse libraryfolders.vdf
    $steamRoots = @()
    foreach ($regPath in @("HKCU:\Software\Valve\Steam", "HKLM:\SOFTWARE\WOW6432Node\Valve\Steam")) {
        try {
            $p = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).SteamPath
            if (-not $p) { $p = (Get-ItemProperty -Path $regPath -ErrorAction SilentlyContinue).InstallPath }
            if ($p -and (Test-Path $p)) { $steamRoots += $p }
        } catch {}
    }

    foreach ($sr in ($steamRoots | Select-Object -Unique)) {
        $candidates.Add((Join-Path $sr "steamapps\common\Order of the Sinking Star"))
        $vdf = Join-Path $sr "steamapps\libraryfolders.vdf"
        if (Test-Path $vdf) {
            $content = Get-Content $vdf -Raw -ErrorAction SilentlyContinue
            foreach ($m in [regex]::Matches($content, '"path"\s+"([^"]+)"')) {
                $libPath = $m.Groups[1].Value -replace '\\\\', '\'
                $candidates.Add((Join-Path $libPath "steamapps\common\Order of the Sinking Star"))
            }
        }
    }

    # 2. Common fallback drive paths
    foreach ($drv in @("C", "D", "E", "F", "G")) {
        $candidates.Add("${drv}:\SteamLibrary\steamapps\common\Order of the Sinking Star")
        $candidates.Add("${drv}:\Program Files (x86)\Steam\steamapps\common\Order of the Sinking Star")
    }

    foreach ($c in ($candidates | Select-Object -Unique)) {
        if (Test-Path (Join-Path $c "sinking_star.exe")) {
            return (Resolve-Path $c).Path
        }
    }
    return $null
}

function Detect-RecommendedPreset {
    try {
        $gpus = Get-CimInstance Win32_VideoController -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Name
        $all = ($gpus -join " ")
        if ($all -match "RTX|GeForce|NVIDIA") {
            return "balanced_dlss45_m"
        }
    } catch {}
    return "balanced_fsr4_q"
}

$targetDir = Find-GameDirectory -ExplicitDir $GameDir
if (-not $targetDir) {
    Write-Warn "Could not auto-detect 'Order of the Sinking Star' installation."
    $entered = Read-Host "Enter full path to folder containing sinking_star.exe"
    if ($entered -and (Test-Path (Join-Path $entered "sinking_star.exe"))) {
        $targetDir = (Resolve-Path $entered).Path
    } else {
        throw "Invalid game directory: '$entered' (sinking_star.exe not found)."
    }
}

Write-Info "Game directory: $targetDir"

# Refuse to touch files while game is running
if (Get-Process -Name "sinking_star" -ErrorAction SilentlyContinue) {
    throw "sinking_star.exe is currently running! Please close the game first and re-run."
}

$dxgiTarget = Join-Path $targetDir "dxgi.dll"
$iniTarget = Join-Path $targetDir "sinking_star_upscaler.ini"
$legacyBackup = Join-Path $targetDir "dxgi.dll.sinking_star_mod.bak"
$stateDir = Join-Path $targetDir ".sinking-star-upscaler-install"
$stateFile = Join-Path $stateDir "state"
$originalDll = Join-Path $stateDir "original.dxgi.dll"
$originalIni = Join-Path $stateDir "original.ini"
$nextDll = Join-Path $stateDir "next.dll"
$nextIni = Join-Path $stateDir "next.ini"
$nextState = Join-Path $stateDir "next.state"

function Assert-RegularFile([string]$Path) {
    $item = Get-Item -LiteralPath $Path -Force -ErrorAction SilentlyContinue
    if ($item -and ($item.PSIsContainer -or ($item.Attributes -band [IO.FileAttributes]::ReparsePoint))) {
        throw "Not a regular file: $Path"
    }
}
function Get-Sha([string]$Path) {
    return (Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash.ToLowerInvariant()
}
function Get-MaybeSha([string]$Path) {
    if (Test-Path -LiteralPath $Path -PathType Leaf) { return (Get-Sha $Path) }
    return '-'
}

Assert-RegularFile $dxgiTarget
Assert-RegularFile $iniTarget
Assert-RegularFile $legacyBackup
$stateItem = Get-Item -LiteralPath $stateDir -Force -ErrorAction SilentlyContinue
if ($stateItem -and (-not $stateItem.PSIsContainer -or ($stateItem.Attributes -band [IO.FileAttributes]::ReparsePoint))) {
    throw "Invalid installer state directory: $stateDir"
}

function Read-InstallState {
    Assert-RegularFile $stateFile
    Assert-RegularFile $originalDll
    Assert-RegularFile $originalIni
    if (-not (Test-Path -LiteralPath $stateFile -PathType Leaf)) { throw "Incomplete installer state; preserve $stateDir and recover manually." }
    $lines = @(Get-Content -LiteralPath $stateFile)
    if ($lines.Count -ne 4 -or $lines[0] -cnotmatch '^installed_dll=[0-9a-f]{64}$' -or $lines[1] -cnotmatch '^installed_ini=[0-9a-f]{64}$' -or $lines[2] -cnotmatch '^original_dll=(-|[0-9a-f]{64})$' -or $lines[3] -cnotmatch '^original_ini=(-|[0-9a-f]{64})$') {
        throw "Invalid installer state; no files changed."
    }
    $state = @{
        InstalledDll = $lines[0].Substring(14)
        InstalledIni = $lines[1].Substring(14)
        OriginalDll = $lines[2].Substring(13)
        OriginalIni = $lines[3].Substring(13)
    }
    $currentDllSha = Get-MaybeSha $dxgiTarget
    if ($currentDllSha -notin @($state.InstalledDll, $state.OriginalDll, '-')) {
        throw "Installed dxgi.dll is changed; refusing to overwrite or uninstall an unknown replacement."
    }
    if ((Get-MaybeSha $originalDll) -ne $state.OriginalDll -or (Get-MaybeSha $originalIni) -ne $state.OriginalIni) { throw "Original backup missing or changed; no files changed." }
    foreach ($path in @($nextDll, $nextIni, $nextState)) {
        if (Get-Item -LiteralPath $path -Force -ErrorAction SilentlyContinue) { throw "Interrupted installer operation; preserve $stateDir and recover manually." }
    }
    return $state
}

if ($Uninstall) {
    if (-not (Test-Path -LiteralPath $stateDir -PathType Container)) {
        Write-Warn "No recorded installation. Leaving all files untouched (including any legacy backup)."
        return
    }
    $state = Read-InstallState
    $currentIniSha = Get-MaybeSha $iniTarget
    # The game can edit its INI; do not replace the user's changed settings.
    if ($currentIniSha -ne '-' -and $currentIniSha -ne $state.InstalledIni -and $state.OriginalIni -ne '-') {
        throw "INI changed after installation; original INI is backed up in $stateDir. Preserve your settings and reconcile manually before uninstalling."
    }
    if ($state.OriginalDll -ne '-') {
        Copy-Item -LiteralPath $originalDll -Destination $nextDll
        Move-Item -LiteralPath $nextDll -Destination $dxgiTarget -Force
        Write-Ok "Restored pre-existing dxgi.dll from verified backup"
    } else {
        if (Test-Path -LiteralPath $dxgiTarget) { Remove-Item -LiteralPath $dxgiTarget -Force }
        Write-Ok "Removed recorded dxgi.dll"
    }
    if ($state.OriginalIni -ne '-') {
        Copy-Item -LiteralPath $originalIni -Destination $nextIni
        Move-Item -LiteralPath $nextIni -Destination $iniTarget -Force
    } elseif ($currentIniSha -eq $state.InstalledIni) {
        Remove-Item -LiteralPath $iniTarget -Force
    } elseif ($currentIniSha -ne '-') {
        Write-Warn "Preserved changed sinking_star_upscaler.ini."
    }
    foreach ($path in @($stateFile, $originalDll, $originalIni)) {
        if (Test-Path -LiteralPath $path) { Remove-Item -LiteralPath $path -Force }
    }
    if (@(Get-ChildItem -LiteralPath $stateDir -Force).Count -eq 0) { Remove-Item -LiteralPath $stateDir -Force }
    else { Write-Warn "Retained nonempty state directory: $stateDir" }
    Write-Ok "Uninstall complete! (d3d12.dll, scskiller.cfg, and saves were never modified.)"
    return
}

if (Test-Path -LiteralPath $stateDir -PathType Container) {
    $null = Read-InstallState
} elseif (Test-Path -LiteralPath $legacyBackup) {
    throw "Legacy backup exists; reconcile it manually before installing. No files changed."
}

# Normal one-click reinstalls retain the existing user configuration.
$keepExistingIni = ($Preset -eq 'auto' -and (Test-Path -LiteralPath $stateDir -PathType Container) -and (Test-Path -LiteralPath $iniTarget -PathType Leaf))
if ($Preset -eq "auto") {
    $Preset = Detect-RecommendedPreset
    Write-Info "Auto-selected preset for your GPU: $Preset"
}

# Resolve latest once: never combine a release DLL with a mutable main preset.
if ($ReleaseTag -eq 'latest') {
    $release = Invoke-RestMethod -Uri "https://api.github.com/repos/$Repo/releases/latest" -UseBasicParsing
    $ReleaseTag = [string]$release.tag_name
}
if ($ReleaseTag -cnotmatch '^[A-Za-z0-9._-]+$' -or $ReleaseTag -in @('.', '..')) { throw "Invalid release tag." }
$dlBase = "https://github.com/$Repo/releases/download/$ReleaseTag"
$rawBase = "https://raw.githubusercontent.com/$Repo/$ReleaseTag"

$tmpDir = Join-Path ([IO.Path]::GetTempPath()) ("sinking_star_mod_" + [guid]::NewGuid().ToString("N"))
New-Item -ItemType Directory -Path $tmpDir | Out-Null

try {
    $tmpDxgi = Join-Path $tmpDir "dxgi.dll"
    $tmpIni = Join-Path $tmpDir "sinking_star_upscaler.ini"
    $tmpSha = Join-Path $tmpDir "SHA256SUMS.txt"

    Write-Info "Downloading dxgi.dll from $dlBase/dxgi.dll ..."
    Invoke-WebRequest -Uri "$dlBase/dxgi.dll" -OutFile $tmpDxgi -UseBasicParsing
    # Require exactly one checksum entry; all verification failures are fatal.
    Invoke-WebRequest -Uri "$dlBase/SHA256SUMS.txt" -OutFile $tmpSha -UseBasicParsing
    $entries = @(Get-Content -LiteralPath $tmpSha | Where-Object { $_ -match '^\S+\s+\*?(?:\./)?dxgi\.dll(?:\s|$)' })
    if ($entries.Count -ne 1 -or $entries[0] -cnotmatch '^([0-9A-Fa-f]{64})\s+\*?(?:\./)?dxgi\.dll\s*$') { throw "Missing, ambiguous, or invalid dxgi.dll checksum." }
    $expected = $Matches[1].ToLowerInvariant()
    $actual = Get-Sha $tmpDxgi
    if ($expected -ne $actual) { throw "SHA-256 mismatch for dxgi.dll! Expected $expected, got $actual" }
    Write-Ok "Verified dxgi.dll SHA-256 ($($actual.Substring(0, 12))...)"

    Write-Info "Downloading preset '$Preset' from $rawBase/configs/presets/$Preset.ini ..."
    Invoke-WebRequest -Uri "$rawBase/configs/presets/$Preset.ini" -OutFile $tmpIni -UseBasicParsing
    if ((Get-Item -LiteralPath $tmpIni).Length -eq 0) { throw "Empty preset." }
    $iniSha = Get-Sha $tmpIni

    # Verify downloads first. Keep first originals across upgrades. Stage on
    # the same filesystem; incomplete state prevents destructive retries.
    if (Test-Path -LiteralPath $stateDir -PathType Container) {
        $state = Read-InstallState
        $originalDllSha = $state.OriginalDll
        $originalIniSha = $state.OriginalIni
    } else {
        if (Test-Path -LiteralPath $legacyBackup) { throw "Legacy backup exists; no files changed." }
        $originalDllSha = Get-MaybeSha $dxgiTarget
        $originalIniSha = Get-MaybeSha $iniTarget
        New-Item -ItemType Directory -Path $stateDir | Out-Null
        if ($originalDllSha -ne '-') { Copy-Item -LiteralPath $dxgiTarget -Destination $originalDll }
        if ($originalIniSha -ne '-') { Copy-Item -LiteralPath $iniTarget -Destination $originalIni }
        if ((Get-MaybeSha $originalDll) -ne $originalDllSha -or (Get-MaybeSha $originalIni) -ne $originalIniSha) { throw "Original backup verification failed." }
    }
    Copy-Item -LiteralPath $tmpDxgi -Destination $nextDll
    if ($keepExistingIni) {
        Copy-Item -LiteralPath $iniTarget -Destination $nextIni
        $stagedIniSha = Get-Sha $iniTarget
        # Keep the recorded preset hash, not an edited config's hash.
        $iniSha = $state.InstalledIni
    } else {
        Copy-Item -LiteralPath $tmpIni -Destination $nextIni
        $stagedIniSha = $iniSha
    }
    # Same four LF-terminated lines as the Bash installer, without BOM.
    [IO.File]::WriteAllText($nextState, "installed_dll=$actual`ninstalled_ini=$iniSha`noriginal_dll=$originalDllSha`noriginal_ini=$originalIniSha`n")
    if ((Get-Sha $nextDll) -ne $actual -or (Get-Sha $nextIni) -ne $stagedIniSha) { throw "Staged file verification failed." }
    Move-Item -LiteralPath $nextDll -Destination $dxgiTarget -Force
    Move-Item -LiteralPath $nextIni -Destination $iniTarget -Force
    Move-Item -LiteralPath $nextState -Destination $stateFile -Force

    if ($FfxDllPath -and (Test-Path $FfxDllPath)) {
        Copy-Item $FfxDllPath (Join-Path $targetDir "amd_fidelityfx_upscaler_dx12.dll") -Force
        Write-Ok "Installed amd_fidelityfx_upscaler_dx12.dll from $FfxDllPath"
    } elseif ($Preset -match "fsr" -and -not (Test-Path (Join-Path $targetDir "amd_fidelityfx_upscaler_dx12.dll"))) {
        Write-Warn "FSR preset selected: place 'amd_fidelityfx_upscaler_dx12.dll' (AMD FidelityFX SDK / FSR 4.1.2 INT8) into:"
        Write-Warn "  $targetDir"
    }

    Write-Host ""
    Write-Ok "Installation complete!"
    Write-Host "  Preset : $Preset ($iniTarget)" -ForegroundColor White
    Write-Host "  Proxy  : $dxgiTarget (coexists safely with d3d12.dll / SCSKiller)" -ForegroundColor White
    Write-Host "  Hotkeys: F10 = Toggle Upscaler On/Off | F11 = Cycle DLSS 4.5 M -> FSR 4 -> Off" -ForegroundColor White
    Write-Host "  Safety : Multi-version dynamic resolver protects against Steam game updates (safe passthrough on major changes)." -ForegroundColor White
} finally {
    Remove-Item $tmpDir -Recurse -Force -ErrorAction SilentlyContinue
}
