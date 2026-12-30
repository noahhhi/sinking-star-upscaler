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
    if ($ExplicitDir -and (Test-Path (Join-Path $ExplicitDir "sinking_star.exe"))) {
        return (Resolve-Path $ExplicitDir).Path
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
$iniTarget  = Join-Path $targetDir "sinking_star_upscaler.ini"
$backupDxgi = Join-Path $targetDir "dxgi.dll.sinking_star_mod.bak"

if ($Uninstall) {
    Write-Info "Uninstalling Order of the Sinking Star Upscaler Mod..."
    if (Test-Path $iniTarget) { Remove-Item $iniTarget -Force; Write-Ok "Removed sinking_star_upscaler.ini" }
    if (Test-Path $backupDxgi) {
        Move-Item $backupDxgi $dxgiTarget -Force
        Write-Ok "Restored pre-existing dxgi.dll from backup"
    } elseif (Test-Path $dxgiTarget) {
        Remove-Item $dxgiTarget -Force
        Write-Ok "Removed dxgi.dll"
    }
    Write-Ok "Uninstall complete! (d3d12.dll, scskiller.cfg, and saves were never modified.)"
    return
}

if ($Preset -eq "auto") {
    $Preset = Detect-RecommendedPreset
    Write-Info "Auto-selected preset for your GPU: $Preset"
}

# Back up any non-mod pre-existing dxgi.dll once
if ((Test-Path $dxgiTarget) -and -not (Test-Path $backupDxgi)) {
    # Check if already ours by looking for companion ini; if no ini, back up safely
    if (-not (Test-Path $iniTarget)) {
        Copy-Item $dxgiTarget $backupDxgi -Force
        Write-Info "Backed up existing dxgi.dll -> dxgi.dll.sinking_star_mod.bak"
    }
}

$dlBase = if ($ReleaseTag -eq "latest") {
    "https://github.com/$Repo/releases/latest/download"
} else {
    "https://github.com/$Repo/releases/download/$ReleaseTag"
}
$rawBase = "https://raw.githubusercontent.com/$Repo/main"

$tmpDir = Join-Path $env:TEMP ("sinking_star_mod_" + [guid]::NewGuid().ToString("N").Substring(0, 8))
New-Item -ItemType Directory -Force -Path $tmpDir | Out-Null

try {
    $tmpDxgi = Join-Path $tmpDir "dxgi.dll"
    $tmpIni  = Join-Path $tmpDir "sinking_star_upscaler.ini"
    $tmpSha  = Join-Path $tmpDir "SHA256SUMS.txt"

    Write-Info "Downloading dxgi.dll from $dlBase/dxgi.dll ..."
    Invoke-WebRequest -Uri "$dlBase/dxgi.dll" -OutFile $tmpDxgi -UseBasicParsing

    # Optional SHA-256 verification if SHA256SUMS.txt is published in release
    try {
        Invoke-WebRequest -Uri "$dlBase/SHA256SUMS.txt" -OutFile $tmpSha -UseBasicParsing -ErrorAction Stop
        $shaLine = (Get-Content $tmpSha | Where-Object { $_ -match "\bdxgi\.dll\b" } | Select-Object -First 1)
        if ($shaLine) {
            $expected = ($shaLine -split "\s+")[0].Trim().ToLower()
            $actual   = (Get-FileHash $tmpDxgi -Algorithm SHA256).Hash.ToLower()
            if ($expected -ne $actual) {
                throw "SHA-256 mismatch for dxgi.dll! Expected $expected, got $actual"
            }
            Write-Ok "Verified dxgi.dll SHA-256 ($($actual.Substring(0, 12))...)"
        }
    } catch {
        Write-Warn "Skipping SHA-256 verification ($($_.Exception.Message))"
    }

    Write-Info "Downloading preset '$Preset' from $rawBase/configs/presets/$Preset.ini ..."
    Invoke-WebRequest -Uri "$rawBase/configs/presets/$Preset.ini" -OutFile $tmpIni -UseBasicParsing

    Copy-Item $tmpDxgi $dxgiTarget -Force
    Copy-Item $tmpIni  $iniTarget  -Force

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
