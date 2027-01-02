# Order of the Sinking Star — DLSS 4.5 & FSR 4 Native Upscaler Mod

Native C++20 D3D12 interposer (`dxgi.dll`) for **Order of the Sinking Star** (《沉星之序》, Steam AppID `499170`, custom Jai D3D12 engine), delivering **NVIDIA DLSS 4.5 (2nd-Gen Transformer Preset M)** on RTX GPUs and **AMD FSR 4.1.2 INT8 (Full & Lite)** on Steam Deck OLED / Linux (Proton + VKD3D-Proton) and Windows — integrated **directly into the game's native Graphics Settings menu** with full controller, Steam Deck Game Mode, and multi-language support.

> **Safe & Non-Invasive**: Coexists cleanly with third-party `d3d12.dll` (SCSKiller) via a 20-ordinal `dxgi.dll` proxy + IAT hook on `d3d12.dll!#101`. Never modifies game saves (`settings.menu_state`), `d3d12.dll`, or `scskiller.cfg`.

---

## One-Click Install

### Windows (PowerShell)
```powershell
irm https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/main/scripts/install.ps1 | iex
```
*Auto-detects your Steam library, selects `balanced_dlss45_m` on NVIDIA RTX (or `balanced_fsr4_q` on AMD/Intel), verifies `dxgi.dll` SHA-256, and backs up any existing `dxgi.dll`.*

Optional preset / uninstall:
```powershell
# Choose a specific preset (balanced_dlss45_m | ultra_iq_dlss45_m | balanced_fsr4_q):
& ([scriptblock]::Create((irm https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/main/scripts/install.ps1))) -Preset ultra_iq_dlss45_m

# Clean uninstall (restores verified originals for a recorded install):
& ([scriptblock]::Create((irm https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/main/scripts/install.ps1))) -Uninstall
```

### Steam Deck / SteamOS / Linux (Bash)
```bash
curl -fsSL https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/main/scripts/install.sh | bash
```
Then set Steam Launch Options for **Order of the Sinking Star** (**Properties → Launch Options**):
```bash
WINEDLLOVERRIDES="dxgi=n,b" %command%
```
For **FSR 4 on Steam Deck / AMD**, place a single community GitHub **FSR 4.1.2 INT8** DLL (`amd_fidelityfx_upscaler_dx12.dll` — **`4.1.2l-lossy`** recommended for Steam Deck OLED, **`4.1.2l-exact`** for maximum Lite sharpness, or **`4.1.2-exact`** for maximum desktop/handheld IQ) right next to `dxgi.dll` in the game folder (no `amdxc64.dll` shim or extra `WINEDLLOVERRIDES` required!).

Uninstall on SteamOS / Linux:
```bash
curl -fsSL https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/main/scripts/install.sh | bash -s -- --uninstall
```

### Installer safety and rollback (Windows / SteamOS)

- Both installers require a valid, unique `dxgi.dll` SHA-256 entry from the selected release's `SHA256SUMS.txt`. Missing manifest, missing/ambiguous entry, mismatch or failed preset download stops installation **before changing the game directory**. The DLL and preset are taken from the same resolved release tag (not `main`). This checks integrity against the published checksum; it is not a code-signing guarantee.
- A successful install records the installed DLL/INI hashes and backs up existing files under `.sinking-star-upscaler-install/` in the game directory. Keep that directory; upgrades retain the first originals. A normal one-click reinstall preserves the existing INI (including in-game settings); explicitly selecting a preset replaces it. Do not run multiple installers concurrently or edit the state manually.
- Uninstall handles the recorded DLL, a missing proxy, or the exact original already restored. It restores the verified original backup or removes the owned proxy, and a second uninstall is a no-op. An unknown replacement DLL, invalid state, interrupted operation or damaged backup stops safely. A changed INI is retained; if an original INI backup also exists, uninstall stops to let you preserve/reconcile both versions. Explicitly supplied FSR DLLs are not tracked or removed by uninstall, as before.
- **Migrating v1.0.0 / manual installs:** older installers did not record ownership. The new uninstaller leaves these files untouched rather than guessing. If `dxgi.dll.sinking_star_mod.bak` exists, the new installer refuses to proceed until you reconcile it. Close the game, preserve copies of the current DLL, INI and backup outside the game directory, and verify which DLL is the old upscaler (compare its hash to the appropriate release's SHA256SUMS.txt). Only if you know the backup belongs to the previous proxy, restore it and archive the legacy backup before using the new installer. Do not delete an unknown proxy or backup. Without a legacy backup, unknown pre-existing files are backed up as originals, never assumed to be this mod.
- Offline tests (dummy assets and temporary game directories only): `python3 -m unittest discover -s tests -p test_installers.py -v`. Set `PWSH` to the PowerShell executable if it is not on PATH; unavailable shells are explicitly skipped. No game launch or GPU needed.

**中文提示：** 新脚本严格校验后才写入游戏目录；若 Mod DLL 被删除或恢复成记录中的原始 DLL，直接重跑一键安装即可。默认保留已有 INI。卸载只处理已登记的 DLL、已恢复的原始 DLL 或缺失的 DLL。未知的新 DLL 会停止并提示人工处理。旧版没有所有权记录，默认不删任何文件。请先备份并核实旧 DLL 与 `.bak` 的实际归属，再迁移。不要删除不认识的 DLL 或备份；已修改的 INI 会保留（若同时存在原始 INI 备份，会停止并提示人工处理）。

### Steam updates and Verify integrity

Keep the direct drop-in layout: the mod adds `dxgi.dll`, `sinking_star_upscaler.ini` and its ownership/backup directory alongside the game EXE. It does not patch the executable, shader archive, Steam app manifest or game assets on disk. The optional FSR DLL is a separately supplied dependency. See the [engine survey](docs/01-environment-and-engine-survey.md) and [current depot listing](https://steamdb.info/depot/499171/) for the baseline; the public listing is truncated, not proof of every filename. Ordinary updates replacing only game-owned files should leave the extra mod files in place; the existing dynamic resolver handles supported executable changes and falls back on incompatible builds.

Steam's [Verify integrity](https://help.steampowered.com/en/faqs/view/0C48-FCBD-DA71-93EB) repairs files managed by Steam; **it is not a mod uninstaller** and cannot be relied on to remove added DLLs or restore another mod. To return to stock, use the uninstaller first, then verify if necessary. Re-run the ordinary installer if an update or verification removes the proxy or restores the exact recorded original. A previously unknown DLL could be a new official file or another mod; the scripts stop rather than overwrite it silently. No background updater, Steam manifest edit or read-only file locking is needed. If a future game update claims a filename already used by this mod, retention is not guaranteed; investigate that collision before reinstalling.

**游戏更新：** 继续使用游戏目录覆盖式安装，不需要另建游戏副本。Mod 不修改游戏 EXE、资源包和 Steam 清单；正常游戏更新应保留额外的 Mod 文件。若校验或更新后代理 DLL 缺失或恢复为原始文件，重新执行一键安装即可，保留原有配置。Steam 校验不能代替 Mod 卸载。未来官方若新增同名文件，应先判断归属，不能用强制写保护阻止 Steam 更新。

### Maintainer Steam Deck benchmark

`python3 tools/benchmark/steamdeck_bench.py [probe|bench]` still works with the ordinary live install; optional `--game-dir` / `--compat-data` select another existing game/prefix. The runner snapshots the current proxy, FSR DLL, INI and menu settings **before** temporary replacement and restores them on normal exit, probe, launch failure, exception or ordinary termination. It does not modify the installer ownership record. Close the game first. A nonblocking OS lock serializes benchmark starts using the same project recovery directory until restoration finishes; a competing start refuses before snapshotting or modifying files. The persistent lock file is not an unfinished recovery. Steam and other installers do not honor this lock; do not run Steam updates/verification or other installers during testing. Recovery files are saved under `runs/steamdeck_backup/recovery-*`; if killed abruptly or rollback fails, stop and use that run's `files.json` to restore backed-up paths (entries with null backup were absent before the run). The next benchmark refuses to start with an unfinished recovery. No promise is made about gameplay/save changes beyond those four snapshotted files; a separate Proton prefix remains advisable for gameplay experiments.

Offline regression tests for this flow: `python3 -m unittest discover -s tests -p test_steamdeck_bench.py -v`. They replace the real launcher/IPC with fixtures; physical Steam Deck and live Steam verification are still required for runtime confirmation.

---

## Native In-Game Graphics Menu Integration (Steam Deck & PC)

No external overlay or keyboard shortcuts are required on Steam Deck! Open the game's native **Graphics (`图形` / `圖形` / `Graphics`)** menu:

1. **Upscaling Row (replaces `MSAA` / `多重采样抗锯齿`)**:
   - Auto-adapts to your hardware and UI language (Simplified Chinese, Traditional Chinese, English):
     - **NVIDIA RTX**: `← 超分辨率：DLSS 4.5（Preset M） →` / `← Upscaling: DLSS 4.5 (Preset M) →`
     - **Steam Deck / AMD**: `← 超分辨率：FSR 4.1.2 Lite →` / `← Upscaling: FSR 4.1.2 Lite →`
     - **Dual-capable (RTX + FSR 4 DLL)**: Cycles `DLSS 4.5 ↔ FSR 4 ↔ Off (Native)`
2. **Render Scale Row (added directly below Upscaling)**:
   - Displays live tier, scale percentage, and exact internal resolution:
     - `原生 AA / Native AA (100%)`
     - `超高质量 / Ultra Quality (77%)`
     - `质量 / Quality (67%)` ⭐ Recommended (`854x534` on Steam Deck, `2560x1440` on 4K)
     - `平衡 / Balanced (58%)` (`742x464` on Steam Deck, `2228x1252` on 4K)
     - `性能 / Performance (50%)` (`640x400` on Steam Deck, `1920x1080` on 4K)
   - Controlled natively via **D-Pad / Left Stick Left-Right**, **A Button / Enter**, or **Arrow Keys**.
   - Automatically persists changes to `sinking_star_upscaler.ini` without touching `settings.menu_state`.
3. **Optional Desktop Hotkeys**: **`F10`** toggles Upscaling On/Off, **`F11`** cycles available deep-learning upscalers (`DLSS 4.5 → FSR 4 → Off`).

---

## Verified Performance & Image Quality Benchmarks

### 1. Steam Deck OLED (`1280x800 @ 90 Hz`, SteamOS 3.9.10, Proton 11.0 + VKD3D-Proton)
Head-to-head comparison against **Stock Native 800p Quality (`26.4 FPS`)** and **AMD Official `FSR 4.1.2 *` (`amdxcffx64.dll` + `FSR4Injector` shim)** — evaluated with deterministic 11-frame `pan_yaw` sweeps on CUDA (`tools/iq/metrics.py`):

| Profile (`1280x800` Output) | Internal RT | FPS | Total GPU | Upscaler | VRAM | PSNR | SSIM | `ESPR` | `HF-FFT` | `TFI_ratio` | `GTS` (Ghosting ↓) |
|---|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| **Stock Native 800p Quality** (Ref) | `1280x800` | `26.4` | `37.69 ms` | `0.00 ms` | `3,439 MB` | Ref | Ref | `1.000` | `1.000` | `1.000` | Ref |
| **AMD Official `FSR 4.1.2 *` Quality** *(3 DLLs + shim)* | `854x534` | `72.5` | `13.56 ms` | `2.43 ms` | `2,673 MB` | `32.15 dB` | `0.9453` | `0.957` | `0.934` | `0.852` | `0.0159` |
| **GitHub `4.1.2l-lossy` Quality** ⭐ **Recommended Deck** | `854x534` | **`68.9` (+161%)** | `14.17 ms` | `2.97 ms` | `2,690 MB` (`-749`) | **`32.88 dB`** | **`0.9537`** | `0.968` | **`0.973`** | **`0.870`** | **`0.0132`** |
| **GitHub `4.1.2l-lossy` Balanced** | `742x464` | **`75.7` (+187%)** | `12.86 ms` | `2.95 ms` | `2,684 MB` (`-755`) | `31.97 dB` | `0.9408` | `0.956` | `0.959` | `0.852` | `0.0178` |
| **GitHub `4.1.2l-exact` Quality** *(Sharpest Lite)* | `854x534` | **`68.1` (+158%)** | `14.37 ms` | `3.12 ms` | `2,690 MB` (`-749`) | `32.32 dB` | `0.9487` | **`1.012`** | **`1.040`** | `0.934` | `0.0203` |
| **GitHub `4.1.2-exact` (Full INT8) Quality** ⭐ **Max IQ** | `854x534` | **`59.5` (+125%)** | `16.48 ms` | `5.16 ms` | `2,687 MB` (`-752`) | **`33.08 dB`** | **`0.9560`** | **`1.035`** | **`1.071`** | `0.973` | `0.0156` |
| **Performance + GitHub `4.1.2l-exact` Quality** | `854x534` | **`80.2` (+204%)** | `12.11 ms` | `3.14 ms` | **`2,606 MB` (`-833`)** | — | — | — | — | — | — |

> **Why GitHub Community FSR 4.1.2 INT8 wins over AMD Official on Steam Deck**: `+0.73 to +0.93 dB` higher PSNR, `+4.2% to +14.7%` higher HF-FFT detail, `17%` lower motion ghosting (`GTS`), and **single-DLL drop-in deployment** (`amd_fidelityfx_upscaler_dx12.dll` only — no `amdxcffx64.dll` or `amdxc64.dll` shim needed).

### 2. Windows 4K (`3840x2160` on RTX 5090 D / Ryzen 7 9800X3D)
- **Scene GPU & VRAM Reduction**: Engine `Balanced (mode=3)` + `MSAA Off` + `FXAA Off` + `2560x1440` internal render target cuts scene GPU time by **-58.4%** (`3.911 → 1.628 ms`) and VRAM by **-2.2 to -2.6 GB** (`7.26–7.50 GB → 4.82–5.09 GB`).
- **DLSS 4.5 2nd-Gen Transformer Preset M (1440p → 4K)**: `ESPR = 1.003`, `HF-FFT = 1.018–1.042` (matches/exceeds Native 4K 4x MSAA+FXAA detail), `TFI_ratio = 0.932–0.962` (less shimmer than native), peak-pan rigid roof `PSNR = 35.13 dB`, zero moving-character ghosting.
- **FSR 4.1.2-exact INT8 (1440p → 4K)**: `ESPR = 0.966–0.982`, `GTS = 0.0051`, `-2.25 GB` VRAM.
- **Dynamic Quality Pipeline**: Verified `eval_jitter_sign = (+1, +1)` (2.10× lower static edge wobble), pixel-space jitter-compensated camera reprojection MV (`+1, +1`), dual-source Reactive Mask (pre/post-translucent HDR diff + Reversed-Z 2×2 `prevDepth` disocclusion), and v1.0 Root Signature static sampler `MipLODBias` compensation on `s0..s3, s10`.

---

## Multi-Version Steam Update Compatibility (Zero-Hardcoding Design)

Built to survive Steam game updates automatically without crashing:
- **Generic Jai `Type_Info_Struct` Runtime Reflection**: Reads exact struct member byte offsets (`Graphics_Settings`, `Render_Context_D3D`) live from the executable's own Jai RTTI metadata — automatically adapts when updates add/remove struct fields (e.g. `shore_dilate_radius` added between Nov & Dec 2026 shifting `enable_fxaa` from `+0x5b` to `+0x5f`).
- **3-Tier Dynamic PE Resolver**: Uses `.rdata` anchor strings + `.pdata` `RUNTIME_FUNCTION` bounds + RIP-relative decoding to resolve all engine functions, globals, and native Graphics Menu hooks (`addItem`, `leftRight`, `upDown`, `confirm`, `the_language`) with zero hardcoded RVAs; gracefully degrades to **Tier-3 transparent DXGI passthrough** on incompatible major rewrites.
- **Compile- & Register-Shift-Invariant DXBC `PSV0` Shader Classifier**: Uniquely classifies `hdr_to_ldr`, `fxaa`, `blit`, and `histogram_build` by exact `PSV0` resource binding topology even when `shaders.package` is recompiled AND global texture slot registers shift (verified across `t55/t56` → `t56/t57`).
- **Pre-Blit Backbuffer `ClearRenderTargetView` Guard**: Automatically suppresses redundant pre-Blit `(0,0,0,0)` backbuffer clears present in older engine builds.

### Live-Verified Across 3 Real Historical Steam Builds

| Steam Build / Manifest | Binary Date & Rev | `shaders.package` | Resolver Mode | Jai RTTI `enable_fxaa` | `PSV0` Shader Fallback | Native Menu (`4/4` Hooks) | DLSS 4.5 / FSR 4 Live |
|---|---|---|---|---|---|---|---|
| **2026-11-25** (`719065271286077131`) | `2026-11-21` (`r68307`) | `80.26 MB` (`t55/t56`) | `dynamic_aob_xref` | `+0x5b` (17 fields) | Fired (`t55/t56`, `t55`) | ✅ `add/lr/ud/conf` | ✅ Verified |
| **2026-12-18** (`6703952544606274627`) | `2026-12-15` | `78.96 MB` (`t56/t57`) | `dynamic_aob_xref` | `+0x5f` (18 fields) | Hash + PSV0 ready | ✅ `add/lr/ud/conf` | ✅ Verified |
| **2026-12-19** (`5748244349527229355`) | `2026-12-18` (`r69283`, Build `27506648`) | `78.96 MB` (`t56/t57`) | `exact_27506648` + forced Tier-2 | `+0x5f` (18 fields) | Hash + PSV0 ready | ✅ Windows + Steam Deck | ✅ Verified |

---

## Building from Source

```powershell
# Requires llvm-mingw Clang + Windows SDK DXC (produces standalone dxgi.dll with zero extra runtime DLL deps)
.\build.ps1

# Run multi-version PE resolver unit tests (real PE + shifted synthetic PE + corrupted passthrough PE):
.\build\test_resolver.exe "<path-to-sinking_star.exe>"
```

## Directory Layout
- `src/` — Native C++20 `dxgi.dll` proxy, generic x86-64 trampoline, Jai RTTI + dynamic multi-version resolver, native Graphics Menu hooks, D3D12 timestamp profiler, lossless PNG capture, Named Pipe + loopback TCP IPC, HLSL MV+Reactive compute shader, NGX DLSS 4.5 & FFX FSR 4 backends, and INI auto-persistence.
- `configs/presets/` — Deep-learning presets (`balanced_dlss45_m.ini`, `ultra_iq_dlss45_m.ini`, `balanced_fsr4_q.ini`, `steamdeck_fsr4_lite.ini`).
- `scripts/` — One-click installers & uninstallers (`install.ps1` for Windows, `install.sh` for SteamOS / Steam Deck / Linux).
- `docs/` — Architecture, render graph, SDK ABI, Windows 4K IQ/perf report (`05`), and Steam Deck FSR 4 Lite vs Full vs AMD Official report (`06`).
- `tools/` — Programmatic IPC automation (`tools/control/`), benchmark suites (`tools/benchmark/`), and CUDA NVRTC static/dynamic IQ metrics (`tools/iq/metrics.py`).
- `research/` — Read-only binary reflection, shader package inspection, and multi-version resolver verification harness.
