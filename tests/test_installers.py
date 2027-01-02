"""Offline installer entry-point regressions; no Steam, network or real DLLs.

Run: python3 -m unittest discover -s tests -p test_installers.py -v
Set PWSH to a PowerShell executable (defaults to pwsh or powershell).
On Windows, run the PowerShell cases with Python; Bash is exercised on POSIX.
"""
import hashlib
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
REPO = "noahhhi/sinking-star-upscaler"
TAG = "v1.0.0"
DLL = "dxgi.dll"
INI = "sinking_star_upscaler.ini"
STATE = ".sinking-star-upscaler-install"
LEGACY = "dxgi.dll.sinking_star_mod.bak"
OLD_DLL, OLD_INI = b"third party proxy", b"original config\n"
NEW_DLL, NEW_INI = b"dummy release proxy", b"[mod]\nquality=1\n"
PWSH = os.environ.get("PWSH") or shutil.which("pwsh") or shutil.which("powershell")
BASH = shutil.which("bash") if os.name != "nt" else None

# Stub only the download commands. All hashes, copies, moves, and deletes
# are real operations, isolated to TemporaryDirectory.
CURL_STUB = '''#!/usr/bin/env python3
import os, pathlib, sys, shutil
args = sys.argv[1:]
url = next(v for v in args if v.startswith("https://"))
with open(os.environ["FIXTURE_LOG"], "a") as f: f.write(url + "\\n")
repo, tag = "noahhhi/sinking-star-upscaler", "v1.0.0"
if url == f"https://github.com/{repo}/releases/latest":
    print(f"https://github.com/{repo}/releases/tag/{tag}", end="")
    sys.exit(0)
if url.startswith(f"https://github.com/{repo}/releases/download/{tag}/"):
    name = url.rsplit("/", 1)[-1]
elif url == f"https://raw.githubusercontent.com/{repo}/{tag}/configs/presets/balanced_fsr4_q.ini":
    name = "preset.ini"
else:
    sys.exit("unexpected URL: " + url)
src = pathlib.Path(os.environ["FIXTURE_DIR"]) / name
if not src.is_file(): sys.exit(22)
shutil.copyfile(src, args[args.index("-o") + 1])
'''
PS_STUB = r'''
param([string]$Installer, [string]$GameDir, [string]$Mode, [string]$Tag, [string]$Preset)
$ErrorActionPreference = 'Stop'
# A preflight in this very subprocess prevents negative tests from passing
# merely because Windows PowerShell could not autoload its hashing cmdlet.
$hashCommand = Get-Command Get-FileHash -ErrorAction Stop
if ($hashCommand.ModuleName -ne 'Microsoft.PowerShell.Utility') {
    throw "Unexpected Get-FileHash module: $($hashCommand.ModuleName)"
}
Write-Host "FIXTURE_HASH_READY: $($PSVersionTable.PSVersion) $($hashCommand.ModuleName)"
function Get-CimInstance { param([string]$ClassName) return @{Name = 'Fixture GPU'} }
function Invoke-RestMethod {
    param([string]$Uri, [switch]$UseBasicParsing)
    Add-Content -LiteralPath $env:FIXTURE_LOG -Value $Uri
    if ($Uri -ne 'https://api.github.com/repos/noahhhi/sinking-star-upscaler/releases/latest') { throw "Unexpected URI: $Uri" }
    return @{ tag_name = 'v1.0.0' }
}
function Invoke-WebRequest {
    param([string]$Uri, [string]$OutFile, [switch]$UseBasicParsing)
    Add-Content -LiteralPath $env:FIXTURE_LOG -Value $Uri
    $prefix = 'https://github.com/noahhhi/sinking-star-upscaler/releases/download/v1.0.0/'
    if ($Uri.StartsWith($prefix)) { $name = $Uri.Substring($prefix.Length) }
    elseif ($Uri -eq 'https://raw.githubusercontent.com/noahhhi/sinking-star-upscaler/v1.0.0/configs/presets/balanced_fsr4_q.ini') { $name = 'preset.ini' }
    else { throw "Unexpected URI: $Uri" }
    Copy-Item -LiteralPath (Join-Path $env:FIXTURE_DIR $name) -Destination $OutFile -ErrorAction Stop
}
if ($Mode -eq 'uninstall') { & $Installer -GameDir $GameDir -Uninstall }
else { & $Installer -GameDir $GameDir -Preset $Preset -ReleaseTag $Tag }
'''


def snapshot(directory):
    return {p.relative_to(directory).as_posix(): None if p.is_dir() else p.read_bytes()
            for p in directory.rglob("*")}


class Fixture:
    def __init__(self, root):
        self.root = root
        self.game = root / "fake Steam game"
        self.game.mkdir()
        self.assets = root / "assets"
        self.assets.mkdir()
        self.bin = root / "bin"
        self.bin.mkdir()
        self.log = root / "urls.log"
        self.log.touch()
        self.ps = root / "invoke.ps1"
        self.ps.write_text(PS_STUB, encoding="utf-8")
        (self.bin / "curl").write_text(CURL_STUB, encoding="utf-8")
        (self.bin / "curl").chmod(0o755)
        (self.bin / "pgrep").write_text("#!/bin/sh\nexit 1\n", encoding="utf-8")
        (self.bin / "pgrep").chmod(0o755)
        for name in ("sinking_star.exe", "d3d12.dll", "scskiller.cfg", "settings.menu_state"):
            (self.game / name).write_bytes(name.encode())
        self.set_release(NEW_DLL, NEW_INI)

    def set_release(self, dll, ini):
        (self.assets / DLL).write_bytes(dll)
        (self.assets / "preset.ini").write_bytes(ini)
        (self.assets / "SHA256SUMS.txt").write_bytes((hashlib.sha256(dll).hexdigest() + "  dxgi.dll\r\n").encode())

    def run(self, shell, mode="install", *, tag=TAG, success=True, installer=None, preset="balanced_fsr4_q", game=None):
        env = dict(os.environ, FIXTURE_DIR=str(self.assets), FIXTURE_LOG=str(self.log),
                   PATH=str(self.bin) + os.pathsep + os.environ["PATH"], POWERSHELL_TELEMETRY_OPTOUT="1")
        if shell == "bash":
            cmd = [BASH, str(installer or ROOT / "scripts/install.sh"), "--game-dir", str(game or self.game),
                   "--preset", preset, "--release", tag]
            if mode == "uninstall": cmd += ["--uninstall"]
        else:
            # PowerShell 7 -> Python -> Windows PowerShell may propagate PS7's
            # module search path, breaking 5.1's built-in Utility autoload.
            # Reset only this child environment, never the parent or registry.
            # https://learn.microsoft.com/powershell/module/microsoft.powershell.core/about/about_psmodulepath?view=powershell-5.1
            if os.name == "nt" and Path(PWSH).name.casefold() in ("powershell", "powershell.exe"):
                for key in list(env):
                    if key.casefold() == "psmodulepath":
                        del env[key]
            cmd = [PWSH, "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File", str(self.ps),
                   str(installer or ROOT / "scripts/install.ps1"), str(game or self.game), mode, tag, preset]
            if os.name != "nt":
                # Run in a writable disposable home, including in read-only sandboxes.
                home = str(self.root / "ps-home")
                env.update(HOME=home, XDG_CACHE_HOME=home + "/cache", XDG_CONFIG_HOME=home + "/config", XDG_DATA_HOME=home + "/data")
        result = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=60)
        if shell != "bash" and "FIXTURE_HASH_READY:" not in result.stdout:
            raise AssertionError(f"PowerShell hash preflight failed:\n{result.stdout}\n{result.stderr}")
        if (result.returncode == 0) != success:
            raise AssertionError(f"{shell} {mode}: expected success={success}, got {result.returncode}\n{result.stdout}\n{result.stderr}")
        return result


class InstallerCases:
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.f = Fixture(Path(self.tmp.name))

    def seed_original(self):
        (self.f.game / DLL).write_bytes(OLD_DLL)
        (self.f.game / INI).write_bytes(OLD_INI)

    def assert_rejected_unchanged(self):
        before = snapshot(self.f.game)
        result = self.f.run(self.shell, success=False)
        self.assertEqual(snapshot(self.f.game), before)
        return result

    def test_mismatch_is_fatal_before_any_game_mutation(self):
        self.seed_original()
        (self.f.assets / DLL).write_bytes(b"wrong bytes")
        result = self.assert_rejected_unchanged()
        self.assertIn("SHA-256 mismatch for dxgi.dll!", result.stdout + result.stderr)

    def test_missing_manifest(self):
        self.seed_original()
        (self.f.assets / "SHA256SUMS.txt").unlink()
        self.assert_rejected_unchanged()

    def test_missing_entry(self):
        (self.f.assets / "SHA256SUMS.txt").write_text("0" * 64 + "  other.dll\n")
        self.assert_rejected_unchanged()

    def test_invalid_checksum(self):
        (self.f.assets / "SHA256SUMS.txt").write_text("not-a-hash  dxgi.dll\n")
        self.assert_rejected_unchanged()

    def test_duplicate_checksum(self):
        sums = self.f.assets / "SHA256SUMS.txt"
        sums.write_bytes(sums.read_bytes() * 2)
        self.assert_rejected_unchanged()

    def test_checksum_with_trailing_garbage(self):
        sums = self.f.assets / "SHA256SUMS.txt"
        sums.write_bytes(sums.read_bytes().rstrip() + b" extra\n")
        self.assert_rejected_unchanged()

    def test_missing_preset(self):
        self.seed_original()
        (self.f.assets / "preset.ini").unlink()
        self.assert_rejected_unchanged()

    def test_uninstall_twice_restores_old_proxy_and_ini(self):
        self.seed_original()
        before = snapshot(self.f.game)
        self.f.run(self.shell)
        self.assertEqual((self.f.game / DLL).read_bytes(), NEW_DLL)
        self.f.run(self.shell, "uninstall")
        self.assertEqual(snapshot(self.f.game), before)
        self.f.run(self.shell, "uninstall")
        self.assertEqual(snapshot(self.f.game), before)

    def test_unmanaged_or_legacy_install_is_not_removed(self):
        self.seed_original()
        for legacy in (False, True):
            if legacy: (self.f.game / LEGACY).write_bytes(b"legacy backup")
            before = snapshot(self.f.game)
            self.f.run(self.shell, "uninstall")
            self.assertEqual(snapshot(self.f.game), before)

    def test_legacy_backup_blocks_install(self):
        self.seed_original()
        (self.f.game / LEGACY).write_bytes(b"legacy backup")
        self.assert_rejected_unchanged()

    def test_upgrade_keeps_first_backup(self):
        self.seed_original()
        before = snapshot(self.f.game)
        self.f.run(self.shell)
        self.f.set_release(b"new release 2", b"[mod]\nquality=2\n")
        self.f.run(self.shell)
        self.assertEqual((self.f.game / DLL).read_bytes(), b"new release 2")
        self.f.run(self.shell, "uninstall")
        self.assertEqual(snapshot(self.f.game), before)

    def test_game_update_preserves_overlay_and_uninstall(self):
        self.seed_original()
        self.f.run(self.shell)
        (self.f.game / "sinking_star.exe").write_bytes(b"updated executable")
        (self.f.game / "shaders.package").write_bytes(b"updated shader archive")
        self.assertEqual((self.f.game / DLL).read_bytes(), NEW_DLL)
        self.f.run(self.shell, "uninstall")
        self.assertEqual((self.f.game / DLL).read_bytes(), OLD_DLL)
        self.assertEqual((self.f.game / "sinking_star.exe").read_bytes(), b"updated executable")
        self.assertEqual((self.f.game / "shaders.package").read_bytes(), b"updated shader archive")

    def test_reinstall_after_missing_proxy_retains_user_ini(self):
        self.f.run(self.shell)
        edited = b"[mod]\nquality=custom\n"
        (self.f.game / INI).write_bytes(edited)
        (self.f.game / DLL).unlink()
        self.f.set_release(b"new release 2", b"[mod]\nquality=2\n")
        self.f.run(self.shell, preset="auto")
        self.assertEqual((self.f.game / DLL).read_bytes(), b"new release 2")
        self.assertEqual((self.f.game / INI).read_bytes(), edited)
        self.f.run(self.shell, "uninstall")
        self.assertFalse((self.f.game / DLL).exists())
        self.assertEqual((self.f.game / INI).read_bytes(), edited)

    def test_steam_restored_exact_original_then_reinstall(self):
        self.seed_original()
        original = snapshot(self.f.game)
        self.f.run(self.shell)
        (self.f.game / DLL).write_bytes(OLD_DLL)
        self.f.run(self.shell)
        self.assertEqual((self.f.game / DLL).read_bytes(), NEW_DLL)
        self.f.run(self.shell, "uninstall")
        self.assertEqual(snapshot(self.f.game), original)

    def test_uninstall_with_missing_proxy_or_already_restored_original(self):
        for original in (None, OLD_DLL):
            with self.subTest(original=original):
                if original:
                    (self.f.game / DLL).write_bytes(original)
                before = snapshot(self.f.game)
                self.f.run(self.shell)
                if original:
                    (self.f.game / DLL).write_bytes(original)
                else:
                    (self.f.game / DLL).unlink()
                self.f.run(self.shell, "uninstall")
                self.assertEqual(snapshot(self.f.game), before)
                self.f.run(self.shell, "uninstall")
                self.assertEqual(snapshot(self.f.game), before)

    def test_explicit_wrong_directory_never_autodetects(self):
        before = snapshot(self.f.game)
        wrong = self.f.root / "not the game"
        wrong.mkdir()
        self.f.run(self.shell, game=wrong, success=False)
        self.assertEqual(snapshot(self.f.game), before)
        self.assertEqual(snapshot(wrong), {})

    def test_modified_proxy_is_not_overwritten_or_uninstalled(self):
        self.seed_original()
        self.f.run(self.shell)
        (self.f.game / DLL).write_bytes(b"different mod")
        before = snapshot(self.f.game)
        self.f.run(self.shell, "uninstall", success=False)
        self.assertEqual(snapshot(self.f.game), before)
        self.assert_rejected_unchanged()

    def test_corrupted_backup_blocks_uninstall(self):
        self.seed_original()
        self.f.run(self.shell)
        (self.f.game / STATE / "original.dxgi.dll").write_bytes(b"bad backup")
        before = snapshot(self.f.game)
        self.f.run(self.shell, "uninstall", success=False)
        self.assertEqual(snapshot(self.f.game), before)

    def test_preserve_changed_mod_config_without_original(self):
        before = snapshot(self.f.game)
        self.f.run(self.shell)
        changed_ini = b"[mod]\nquality=3\n"
        (self.f.game / INI).write_bytes(changed_ini)
        self.f.run(self.shell, "uninstall")
        self.assertEqual(snapshot(self.f.game), before | {INI: changed_ini})
        self.f.run(self.shell, "uninstall")
        self.assertEqual(snapshot(self.f.game), before | {INI: changed_ini})

    def test_changed_config_with_original_refuses_uninstall(self):
        self.seed_original()
        self.f.run(self.shell)
        (self.f.game / INI).write_bytes(b"changed settings")
        before = snapshot(self.f.game)
        self.f.run(self.shell, "uninstall", success=False)
        self.assertEqual(snapshot(self.f.game), before)

    def test_latest_pins_all_downloads_and_clean_uninstall(self):
        before = snapshot(self.f.game)
        result = self.f.run(self.shell, tag="latest")
        if self.shell != "bash":
            print(next(line for line in result.stdout.splitlines() if "FIXTURE_HASH_READY:" in line))
        urls = self.f.log.read_text().splitlines()
        self.assertIn(f"https://github.com/{REPO}/releases/download/{TAG}/dxgi.dll", urls)
        self.assertIn(f"https://github.com/{REPO}/releases/download/{TAG}/SHA256SUMS.txt", urls)
        self.assertIn(f"https://raw.githubusercontent.com/{REPO}/{TAG}/configs/presets/balanced_fsr4_q.ini", urls)
        self.assertFalse(any("/main/" in url or "/latest/download/" in url for url in urls))
        self.f.run(self.shell, "uninstall")
        self.assertEqual(snapshot(self.f.game), before)


@unittest.skipUnless(BASH, "Bash not available (POSIX required)")
class BashTests(InstallerCases, unittest.TestCase):
    shell = "bash"


@unittest.skipUnless(PWSH, "PowerShell not available")
class PowerShellTests(InstallerCases, unittest.TestCase):
    shell = "powershell"


@unittest.skipUnless(BASH and PWSH, "Both installers required")
class CrossInstallerTests(unittest.TestCase):
    def test_state_is_compatible_in_both_directions(self):
        for a,b in (("bash","powershell"),("powershell","bash")):
            with self.subTest(install=a), tempfile.TemporaryDirectory() as directory:
                f = Fixture(Path(directory))
                (f.game / DLL).write_bytes(OLD_DLL)
                (f.game / INI).write_bytes(OLD_INI)
                before = snapshot(f.game)
                f.run(a)
                f.run(b, "uninstall")
                self.assertEqual(snapshot(f.game), before)
                f.run(b, "uninstall")
                self.assertEqual(snapshot(f.game), before)
