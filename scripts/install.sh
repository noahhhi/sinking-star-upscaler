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
    if [[ -n "$GAME_DIR" ]]; then
        [[ -f "$GAME_DIR/sinking_star.exe" ]] || return 1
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
LEGACY_BACKUP="$TARGET_DIR/dxgi.dll.sinking_star_mod.bak"
STATE_DIR="$TARGET_DIR/.sinking-star-upscaler-install"
STATE_FILE="$STATE_DIR/state"
ORIGINAL_DLL="$STATE_DIR/original.dxgi.dll"
ORIGINAL_INI="$STATE_DIR/original.ini"

# Installation ownership is explicit, not inferred from an INI or a DLL name.
# Never follow symlinks or overwrite a non-file at a managed path.
check_file() {
    local path="$1"
    [[ ! -L "$path" && ( ! -e "$path" || -f "$path" ) ]] || err "Not a regular file: $path"
}
file_hash() { sha256sum -- "$1" | awk '{print tolower($1)}'; }
maybe_hash() { if [[ -f "$1" ]]; then file_hash "$1"; else echo '-'; fi; }
is_hash() { [[ "$1" =~ ^[0-9a-f]{64}$ ]]; }
is_original_hash() { [[ "$1" == '-' ]] || is_hash "$1"; }

check_file "$DXGI_TARGET"
check_file "$INI_TARGET"
check_file "$LEGACY_BACKUP"
[[ ! -L "$STATE_DIR" && ( ! -e "$STATE_DIR" || -d "$STATE_DIR" ) ]] || err "Invalid installer state directory: $STATE_DIR"

load_state() {
    local lines=()
    check_file "$STATE_FILE"
    check_file "$ORIGINAL_DLL"
    check_file "$ORIGINAL_INI"
    [[ -f "$STATE_FILE" ]] || err "Incomplete installer state; preserve $STATE_DIR and recover manually."
    mapfile -t lines < "$STATE_FILE"
    [[ "${#lines[@]}" -eq 4 && "${lines[0]}" == installed_dll=* && "${lines[1]}" == installed_ini=* && "${lines[2]}" == original_dll=* && "${lines[3]}" == original_ini=* ]] || err "Invalid installer state; no files changed."
    INSTALLED_DLL_SHA="${lines[0]#installed_dll=}"
    INSTALLED_INI_SHA="${lines[1]#installed_ini=}"
    ORIGINAL_DLL_SHA="${lines[2]#original_dll=}"
    ORIGINAL_INI_SHA="${lines[3]#original_ini=}"
    is_hash "$INSTALLED_DLL_SHA" && is_hash "$INSTALLED_INI_SHA" && is_original_hash "$ORIGINAL_DLL_SHA" && is_original_hash "$ORIGINAL_INI_SHA" || err "Invalid installer state hashes; no files changed."
    CURRENT_DLL_SHA="$(maybe_hash "$DXGI_TARGET")"
    # Steam verification or manual removal may leave the original or no proxy.
    # Recover those two known states; never overwrite an unknown replacement.
    [[ "$CURRENT_DLL_SHA" == "$INSTALLED_DLL_SHA" || "$CURRENT_DLL_SHA" == "$ORIGINAL_DLL_SHA" || "$CURRENT_DLL_SHA" == '-' ]] || err "Installed dxgi.dll is changed; refusing to overwrite or uninstall an unknown replacement."
    [[ "$(maybe_hash "$ORIGINAL_DLL")" == "$ORIGINAL_DLL_SHA" && "$(maybe_hash "$ORIGINAL_INI")" == "$ORIGINAL_INI_SHA" ]] || err "Original backup missing or changed; no files changed."
    # A left-over stage indicates interrupted work; keep its recovery files.
    for name in next.dll next.ini next.state; do
        [[ ! -e "$STATE_DIR/$name" && ! -L "$STATE_DIR/$name" ]] || err "Interrupted installer operation; preserve $STATE_DIR and recover manually."
    done
}

if [[ "$UNINSTALL" -eq 1 ]]; then
    if [[ ! -d "$STATE_DIR" ]]; then
        warn "No recorded installation. Leaving all files untouched (including any legacy backup)."
        exit 0
    fi
    load_state
    CURRENT_INI_SHA="$(maybe_hash "$INI_TARGET")"
    # The game can update its INI. Preserve edited settings, and never silently
    # replace them with an earlier config. If both versions exist, let the user
    # choose how to reconcile them before retrying.
    if [[ "$CURRENT_INI_SHA" != '-' && "$CURRENT_INI_SHA" != "$INSTALLED_INI_SHA" && "$ORIGINAL_INI_SHA" != '-' ]]; then
        err "INI changed after installation; original INI is backed up in $STATE_DIR. Preserve your settings and reconcile manually before uninstalling."
    fi
    if [[ "$ORIGINAL_DLL_SHA" != '-' ]]; then
        cp -- "$ORIGINAL_DLL" "$STATE_DIR/next.dll"
        mv -f -- "$STATE_DIR/next.dll" "$DXGI_TARGET"
        ok "Restored pre-existing dxgi.dll from verified backup"
    else
        rm -f -- "$DXGI_TARGET"
        ok "Removed recorded dxgi.dll"
    fi
    if [[ "$ORIGINAL_INI_SHA" != '-' ]]; then
        cp -- "$ORIGINAL_INI" "$STATE_DIR/next.ini"
        mv -f -- "$STATE_DIR/next.ini" "$INI_TARGET"
    elif [[ "$CURRENT_INI_SHA" == "$INSTALLED_INI_SHA" ]]; then
        rm -- "$INI_TARGET"
    elif [[ "$CURRENT_INI_SHA" != '-' ]]; then
        warn "Preserved changed sinking_star_upscaler.ini."
    fi
    rm -f -- "$STATE_FILE" "$ORIGINAL_DLL" "$ORIGINAL_INI"
    rmdir -- "$STATE_DIR" || warn "Retained nonempty state directory: $STATE_DIR"
    ok "Uninstall complete! (d3d12.dll, scskiller.cfg, and Proton saves were untouched.)"
    exit 0
fi

if [[ -d "$STATE_DIR" ]]; then
    load_state
elif [[ -e "$LEGACY_BACKUP" ]]; then
    err "Legacy backup exists; reconcile it manually before installing. No files changed."
fi

# A normal one-click reinstall retains the user's existing configuration.
# Explicit --preset remains an intentional config replacement.
KEEP_EXISTING_INI=0
if [[ "$PRESET" == auto && -d "$STATE_DIR" && -f "$INI_TARGET" ]]; then
    KEEP_EXISTING_INI=1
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

# Resolve latest once, so the DLL, checksum and preset all use one release tag.
if [[ "$RELEASE_TAG" == 'latest' ]]; then
    TAG_URL="https://github.com/$REPO/releases/tag/"
    RESOLVED_URL="$(curl -fsSL -o /dev/null -w '%{url_effective}' "https://github.com/$REPO/releases/latest")"
    [[ "$RESOLVED_URL" == "$TAG_URL"* ]] || err "Could not resolve latest release tag."
    RELEASE_TAG="${RESOLVED_URL#"$TAG_URL"}"
fi
[[ "$RELEASE_TAG" =~ ^[A-Za-z0-9._-]+$ && "$RELEASE_TAG" != '.' && "$RELEASE_TAG" != '..' ]] || err "Invalid release tag."
[[ "$PRESET" =~ ^(steamdeck_fsr4_lite|balanced_fsr4_q|balanced_dlss45_m|ultra_iq_dlss45_m)$ ]] || err "Unknown preset: $PRESET"
DL_BASE="https://github.com/$REPO/releases/download/$RELEASE_TAG"
RAW_BASE="https://raw.githubusercontent.com/$REPO/$RELEASE_TAG"

TMP_DIR="$(mktemp -d)"
trap 'rm -rf -- "$TMP_DIR"' EXIT

info "Downloading dxgi.dll from $DL_BASE/dxgi.dll ..."
curl -fsSL "$DL_BASE/dxgi.dll" -o "$TMP_DIR/dxgi.dll"
# Require exactly one well-formed checksum entry, never skip on failure.
curl -fsSL "$DL_BASE/SHA256SUMS.txt" -o "$TMP_DIR/SHA256SUMS.txt"
EXPECTED_SHA="$(awk '{sub(/\r$/, ""); if ($2 ~ /^\*?(\.\/)?dxgi\.dll$/) {n++; h=tolower($1); valid=(NF==2)}} END {if(n==1 && valid) print h; else exit 1}' "$TMP_DIR/SHA256SUMS.txt")" || err "Missing or ambiguous dxgi.dll checksum."
is_hash "$EXPECTED_SHA" || err "Invalid dxgi.dll SHA-256."
ACTUAL_SHA="$(file_hash "$TMP_DIR/dxgi.dll")"
[[ "$EXPECTED_SHA" == "$ACTUAL_SHA" ]] || err "SHA-256 mismatch for dxgi.dll! Expected $EXPECTED_SHA, got $ACTUAL_SHA"
ok "Verified dxgi.dll SHA-256 (${ACTUAL_SHA:0:12}...)"

info "Downloading preset '$PRESET' from $RAW_BASE/configs/presets/$PRESET.ini ..."
curl -fsSL "$RAW_BASE/configs/presets/$PRESET.ini" -o "$TMP_DIR/sinking_star_upscaler.ini"
[[ -s "$TMP_DIR/sinking_star_upscaler.ini" ]] || err "Empty preset."
INI_SHA="$(file_hash "$TMP_DIR/sinking_star_upscaler.ini")"

# Only mutate the game folder after ALL downloads and verification pass.
# Retain the first original backups across upgrades; stage replacements on
# the same filesystem. Incomplete state fails closed on the next invocation.
if [[ -d "$STATE_DIR" ]]; then
    load_state
else
    [[ ! -e "$LEGACY_BACKUP" ]] || err "Legacy backup exists; no files changed."
    ORIGINAL_DLL_SHA="$(maybe_hash "$DXGI_TARGET")"
    ORIGINAL_INI_SHA="$(maybe_hash "$INI_TARGET")"
    mkdir -- "$STATE_DIR"
    if [[ "$ORIGINAL_DLL_SHA" != '-' ]]; then cp -- "$DXGI_TARGET" "$ORIGINAL_DLL"; fi
    if [[ "$ORIGINAL_INI_SHA" != '-' ]]; then cp -- "$INI_TARGET" "$ORIGINAL_INI"; fi
    [[ "$(maybe_hash "$ORIGINAL_DLL")" == "$ORIGINAL_DLL_SHA" && "$(maybe_hash "$ORIGINAL_INI")" == "$ORIGINAL_INI_SHA" ]] || err "Original backup verification failed."
fi
cp -- "$TMP_DIR/dxgi.dll" "$STATE_DIR/next.dll"
if [[ "$KEEP_EXISTING_INI" -eq 1 ]]; then
    # Keep the recorded installer hash (not the edited config's hash), so
    # uninstall does not mistake the user's custom settings for our preset.
    cp -- "$INI_TARGET" "$STATE_DIR/next.ini"
    STAGED_INI_SHA="$(file_hash "$INI_TARGET")"
    INI_SHA="$INSTALLED_INI_SHA"
else
    cp -- "$TMP_DIR/sinking_star_upscaler.ini" "$STATE_DIR/next.ini"
    STAGED_INI_SHA="$INI_SHA"
fi
printf 'installed_dll=%s\ninstalled_ini=%s\noriginal_dll=%s\noriginal_ini=%s\n' "$ACTUAL_SHA" "$INI_SHA" "$ORIGINAL_DLL_SHA" "$ORIGINAL_INI_SHA" > "$STATE_DIR/next.state"
[[ "$(file_hash "$STATE_DIR/next.dll")" == "$ACTUAL_SHA" && "$(file_hash "$STATE_DIR/next.ini")" == "$STAGED_INI_SHA" ]] || err "Staged file verification failed."
mv -f -- "$STATE_DIR/next.dll" "$DXGI_TARGET"
mv -f -- "$STATE_DIR/next.ini" "$INI_TARGET"
mv -f -- "$STATE_DIR/next.state" "$STATE_FILE"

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
