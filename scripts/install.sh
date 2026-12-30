#!/usr/bin/env bash
# One-click installer & uninstaller for Order of the Sinking Star Upscaler Mod
# Designed for SteamOS / Steam Deck (Proton + VKD3D-Proton) and Linux desktops.
#
# Quick Install (Steam Deck / Linux):
#   curl -fsSL https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/main/scripts/install.sh | bash
#
# Options:
#   --preset <steamdeck_fsr4_lite|balanced_fsr4_q|balanced_dlss45_m|ultra_iq_dlss45_m>
#   --game-dir "<path>"
#   --fsr-dll "<path/to/amd_fidelityfx_upscaler_dx12.dll>"
#   --release <latest|tag>
#   --uninstall

set -euo pipefail

REPO="${SINKING_STAR_REPO:-noahhhi/sinking-star-upscaler}"
RELEASE_TAG="latest"
PRESET="auto"
GAME_DIR=""
FSR_DLL=""
UNINSTALL=0

info() { printf '\033[1;36m[SinkingStar-Mod]\033[0m %s\n' "$*"; }
ok()   { printf '\033[1;32m[SinkingStar-Mod]\033[0m %s\n' "$*"; }
warn() { printf '\033[1;33m[SinkingStar-Mod]\033[0m %s\n' "$*"; }
err()  { printf '\033[1;31m[SinkingStar-Mod]\033[0m %s\n' "$*" >&2; exit 1; }

while [[ $# -gt 0 ]]; do
    case "$1" in
        --preset)    PRESET="$2"; shift 2 ;;
        --game-dir)  GAME_DIR="$2"; shift 2 ;;
        --fsr-dll)   FSR_DLL="$2"; shift 2 ;;
        --release)   RELEASE_TAG="$2"; shift 2 ;;
        --repo)      REPO="$2"; shift 2 ;;
        --uninstall) UNINSTALL=1; shift ;;
        -h|--help)
            sed -n '2,13p' "$0"
            exit 0
            ;;
        *) err "Unknown option: $1" ;;
    esac
done

find_game_dir() {
    if [[ -n "$GAME_DIR" && -f "$GAME_DIR/sinking_star.exe" ]]; then
        echo "$GAME_DIR"
        return 0
    fi

    local candidates=(
        "$HOME/.local/share/Steam/steamapps/common/Order of the Sinking Star"
        "$HOME/.steam/steam/steamapps/common/Order of the Sinking Star"
        "$HOME/.var/app/com.valvesoftware.Steam/.local/share/Steam/steamapps/common/Order of the Sinking Star"
    )

    # Parse libraryfolders.vdf for SD card & secondary Steam libraries
    local vdf
    for vdf in \
        "$HOME/.local/share/Steam/steamapps/libraryfolders.vdf" \
        "$HOME/.steam/steam/steamapps/libraryfolders.vdf"; do
        if [[ -f "$vdf" ]]; then
            while IFS= read -r lib; do
                candidates+=("$lib/steamapps/common/Order of the Sinking Star")
            done < <(grep -oE '"path"[[:space:]]+"[^"]+"' "$vdf" | sed -E 's/^"path"[[:space:]]+"([^"]+)"$/\1/')
        fi
    done

    # Also scan Steam Deck SD card mounts
    local media_dir
    for media_dir in /run/media/* /run/media/"$USER"/*; do
        [[ -d "$media_dir/steamapps/common/Order of the Sinking Star" ]] && \
            candidates+=("$media_dir/steamapps/common/Order of the Sinking Star")
    done

    local c
    for c in "${candidates[@]}"; do
        if [[ -f "$c/sinking_star.exe" ]]; then
            echo "$c"
            return 0
        fi
    done
    return 1
}

TARGET_DIR="$(find_game_dir || true)"
if [[ -z "$TARGET_DIR" ]]; then
    err "Could not auto-detect 'Order of the Sinking Star' (sinking_star.exe). Re-run with --game-dir \"<path>\"."
fi
info "Game directory: $TARGET_DIR"

if pgrep -f "sinking_star.exe" >/dev/null 2>&1; then
    err "sinking_star.exe is currently running! Close the game first and re-run."
fi

DXGI_TARGET="$TARGET_DIR/dxgi.dll"
INI_TARGET="$TARGET_DIR/sinking_star_upscaler.ini"
BACKUP_DXGI="$TARGET_DIR/dxgi.dll.sinking_star_mod.bak"

if [[ "$UNINSTALL" -eq 1 ]]; then
    info "Uninstalling Order of the Sinking Star Upscaler Mod..."
    [[ -f "$INI_TARGET" ]] && rm -f "$INI_TARGET" && ok "Removed sinking_star_upscaler.ini"
    if [[ -f "$BACKUP_DXGI" ]]; then
        mv -f "$BACKUP_DXGI" "$DXGI_TARGET"
        ok "Restored pre-existing dxgi.dll from backup"
    elif [[ -f "$DXGI_TARGET" ]]; then
        rm -f "$DXGI_TARGET"
        ok "Removed dxgi.dll"
    fi
    ok "Uninstall complete! (d3d12.dll, scskiller.cfg, and Proton saves were untouched.)"
    exit 0
fi

# Detect Steam Deck vs generic Linux
IS_DECK=0
if [[ -f /etc/os-release ]] && grep -qiE 'steamos|steamdeck|holo' /etc/os-release; then
    IS_DECK=1
fi

if [[ "$PRESET" == "auto" ]]; then
    if [[ "$IS_DECK" -eq 1 ]]; then
        PRESET="steamdeck_fsr4_lite"
    else
        PRESET="balanced_fsr4_q"
    fi
    info "Auto-selected preset: $PRESET (Steam Deck=$IS_DECK)"
fi

if [[ -f "$DXGI_TARGET" && ! -f "$BACKUP_DXGI" && ! -f "$INI_TARGET" ]]; then
    cp -f "$DXGI_TARGET" "$BACKUP_DXGI"
    info "Backed up pre-existing dxgi.dll -> dxgi.dll.sinking_star_mod.bak"
fi

if [[ "$RELEASE_TAG" == "latest" ]]; then
    DL_BASE="https://github.com/$REPO/releases/latest/download"
else
    DL_BASE="https://github.com/$REPO/releases/download/$RELEASE_TAG"
fi
RAW_BASE="https://raw.githubusercontent.com/$REPO/main"

TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

info "Downloading dxgi.dll from $DL_BASE/dxgi.dll ..."
curl -fsSL "$DL_BASE/dxgi.dll" -o "$TMP_DIR/dxgi.dll"

if curl -fsSL "$DL_BASE/SHA256SUMS.txt" -o "$TMP_DIR/SHA256SUMS.txt" 2>/dev/null; then
    EXPECTED_SHA="$(awk '$2 ~ /(^|\/)dxgi\.dll$/ {print tolower($1); exit}' "$TMP_DIR/SHA256SUMS.txt" || true)"
    if [[ -n "$EXPECTED_SHA" ]]; then
        ACTUAL_SHA="$(sha256sum "$TMP_DIR/dxgi.dll" | awk '{print tolower($1)}')"
        if [[ "$EXPECTED_SHA" != "$ACTUAL_SHA" ]]; then
            err "SHA-256 mismatch for dxgi.dll! Expected $EXPECTED_SHA, got $ACTUAL_SHA"
        fi
        ok "Verified dxgi.dll SHA-256 (${ACTUAL_SHA:0:12}...)"
    fi
fi

info "Downloading preset '$PRESET' from $RAW_BASE/configs/presets/$PRESET.ini ..."
curl -fsSL "$RAW_BASE/configs/presets/$PRESET.ini" -o "$TMP_DIR/sinking_star_upscaler.ini"

cp -f "$TMP_DIR/dxgi.dll" "$DXGI_TARGET"
cp -f "$TMP_DIR/sinking_star_upscaler.ini" "$INI_TARGET"

if [[ -n "$FSR_DLL" && -f "$FSR_DLL" ]]; then
    cp -f "$FSR_DLL" "$TARGET_DIR/amd_fidelityfx_upscaler_dx12.dll"
    ok "Installed amd_fidelityfx_upscaler_dx12.dll from $FSR_DLL"
elif [[ ! -f "$TARGET_DIR/amd_fidelityfx_upscaler_dx12.dll" ]]; then
    warn "FSR 4 requires 'amd_fidelityfx_upscaler_dx12.dll' (GitHub FSR 4.1.2 Lite INT8 recommended for Steam Deck, or FSR 4.1.2 INT8 for desktop) next to dxgi.dll:"
    warn "  $TARGET_DIR/amd_fidelityfx_upscaler_dx12.dll"
fi

echo ""
ok "Installation complete!"
echo "  Preset : $PRESET ($INI_TARGET)"
echo "  Proxy  : $DXGI_TARGET"
echo "  Hotkeys: F10 = Toggle Upscaler On/Off | F11 = Cycle DLSS 4.5 / FSR 4 -> Off"
echo ""
info "IMPORTANT for SteamOS / Proton Launch Options:"
echo "  In Steam -> Order of the Sinking Star -> Properties -> Launch Options, set:"
echo '    WINEDLLOVERRIDES="dxgi=n,b" %command%'
