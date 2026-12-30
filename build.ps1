$ErrorActionPreference = "Stop"

$UserHome = $env:USERPROFILE
$LlvmBin = if ($env:SINKING_STAR_LLVM_BIN) { $env:SINKING_STAR_LLVM_BIN } else { Join-Path $UserHome "Documents\Codex\2026-10-06\steam-flash-vrr\tools\llvm-mingw\llvm-mingw-20260922-ucrt-x86_64\bin" }
$NlohmannInc = if ($env:SINKING_STAR_NLOHMANN_INC) { $env:SINKING_STAR_NLOHMANN_INC } else { Join-Path $UserHome "Documents\Codex\2026-11-12\dmc5-upscaler-benchmark\downloads\OptiScaler-master\external" }
$FfxInc = if ($env:SINKING_STAR_FFX_INC) { $env:SINKING_STAR_FFX_INC } else { Join-Path $UserHome "Documents\Codex\2026-11-12\fsr-tensor-port\FSR4All\include" }
$DxcExe = if ($env:SINKING_STAR_DXC_EXE) { $env:SINKING_STAR_DXC_EXE } else { Join-Path $UserHome "Documents\Codex\2026-11-12\dmc5-upscaler-benchmark\downloads\OptiScaler-master\OptiScaler\shaders\shader_tools\dxc.exe" }

New-Item -ItemType Directory -Force -Path "build" | Out-Null

Write-Host "Compiling HLSL Compute Shader src\shaders\mv_reactive.hlsl -> build\mv_reactive_cs.h..."
& $DxcExe -T cs_6_0 -E CSMain -O3 -WX -Vn g_MvReactiveCS -Fh "build\mv_reactive_cs.h" "src\shaders\mv_reactive.hlsl"
if ($LASTEXITCODE -ne 0) { throw "DXC shader compilation failed with exit code $LASTEXITCODE" }

$sources = @(
    "src\core\dxgi_proxy.cpp",
    "src\core\engine_hooks.cpp",
    "src\core\gpu_profiler.cpp",
    "src\core\frame_capture.cpp",
    "src\core\ipc_server.cpp",
    "src\upscaler\ngx_dlss.cpp",
    "src\upscaler\ffx_fsr.cpp",
    "src\upscaler\upscaler_manager.cpp"
)

Write-Host "Compiling build\dxgi.dll with llvm-mingw Clang 23.1.2..."
& "$LlvmBin\clang++.exe" `
    -std=c++20 -O2 -s -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers `
    -DNOMINMAX -DWIN32_LEAN_AND_MEAN -DUNICODE -D_UNICODE `
    -I"src" -I"build" -I"$NlohmannInc" -I"$FfxInc" `
    -shared `
    -static-libgcc -static-libstdc++ "-Wl,-Bstatic" -lpthread "-Wl,-Bdynamic" `
    @sources "src\core\dxgi_exports.def" `
    -ldxguid -luser32 -ladvapi32 -lgdi32 -lws2_32 `
    -o "build\dxgi.dll"

if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }

$dllInfo = Get-Item "build\dxgi.dll"
Write-Host ("Built {0} ({1:N0} bytes)" -f $dllInfo.FullName, $dllInfo.Length)

Write-Host "=== Verifying PE Imports ==="
& "$LlvmBin\llvm-readobj.exe" --coff-imports "build\dxgi.dll" | Select-String "Name:"
