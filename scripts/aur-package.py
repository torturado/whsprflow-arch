#!/usr/bin/env python3
"""Keep packaging/aur/PKGBUILD in step with sources.env and the repository.

The AUR package ships the support scripts as local sources, so its checksums
must match the repository files exactly.

Usage:
  aur-package.py sync         rewrite pkgver, pins and checksums in PKGBUILD
  aur-package.py check        fail if PKGBUILD is out of date
  aur-package.py stage DIR    copy the AUR repository contents into DIR
"""

import hashlib
import re
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
AUR = ROOT / "packaging/aur"
PKGBUILD = AUR / "PKGBUILD"

# AUR source name -> repository path, in PKGBUILD source order.
LOCAL_SOURCES = {
    "assemble-app.sh": "scripts/assemble-app.sh",
    "patch-bundle.py": "scripts/patch-bundle.py",
    "main.cjs": "runtime/main.cjs",
    "platform.cjs": "runtime/platform.cjs",
    "helper.cjs": "runtime/helper.cjs",
    "media.cjs": "runtime/media.cjs",
    "meeting-audio.cjs": "runtime/meeting-audio.cjs",
    "helper-launcher": "runtime/helper-launcher",
    "x11-input.c": "runtime/x11-input.c",
    "wayland-shortcuts.c": "runtime/wayland-shortcuts.c",
    "wayland-clipboard.c": "runtime/wayland-clipboard.c",
    "atspi-text.c": "runtime/atspi-text.c",
    "wispr-flow": "bin/wispr-flow",
    "wispr-flow-configure": "bin/wispr-flow-configure",
    "wispr-flow.desktop": "packaging/aur/wispr-flow.desktop",
    "LICENSE": "LICENSE",
}
# Files of the AUR repository that are not makepkg sources.
AUR_FILES = ["PKGBUILD", ".SRCINFO", "whsprflow-arch.install", "REUSE.toml", "LICENSES/0BSD.txt"]
REMOTE_PINS = ["WISPR_NUPKG_SHA256", "ELECTRON_SHA256", "SQLITE_SHA256"]


def pins():
    values = dict(re.findall(r"^([A-Z0-9_]+)='([^']*)'$", (ROOT / "sources.env").read_text(), re.M))
    missing = {"WISPR_VERSION", "ELECTRON_VERSION", *REMOTE_PINS} - values.keys()
    if missing:
        sys.exit(f"sources.env lacks {', '.join(sorted(missing))}")
    return values


def sha256(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def expected_pkgbuild(text):
    values = pins()
    current = re.search(r"^pkgver=(\S+)$", text, re.M).group(1)
    release = int(re.search(r"^pkgrel=(\d+)$", text, re.M).group(1))
    pinned_nupkg = re.search(r"^sha256sums=\(\n  '([^']*)'", text, re.M).group(1)
    text = re.sub(r"^pkgver=\S+$", f"pkgver={values['WISPR_VERSION']}", text, flags=re.M)
    # A new Wispr version restarts pkgrel; the same version republished by
    # Wispr with different bytes is a new package release.
    if current != values["WISPR_VERSION"]:
        release = 1
    elif pinned_nupkg != values["WISPR_NUPKG_SHA256"]:
        release += 1
    text = re.sub(r"^pkgrel=\S+$", f"pkgrel={release}", text, flags=re.M)
    text = re.sub(
        r"^_electron_version=\S+$", f"_electron_version={values['ELECTRON_VERSION']}", text, flags=re.M
    )
    sums = [values[name] for name in REMOTE_PINS]
    sums += [sha256(ROOT / path) for path in LOCAL_SOURCES.values()]
    block = "sha256sums=(\n" + "".join(f"  '{value}'\n" for value in sums) + ")"
    text, count = re.subn(r"^sha256sums=\(\n(?:  '[^']*'\n)*\)", block, text, flags=re.M)
    if count != 1:
        sys.exit("PKGBUILD has no sha256sums array in the expected format")
    return text


def main():
    if len(sys.argv) < 2:
        sys.exit(__doc__)
    command = sys.argv[1]
    current = PKGBUILD.read_text()
    if command == "sync" and len(sys.argv) == 2:
        PKGBUILD.write_text(expected_pkgbuild(current))
    elif command == "check" and len(sys.argv) == 2:
        if expected_pkgbuild(current) != current:
            sys.exit("PKGBUILD is out of date; run scripts/aur-package.py sync")
    elif command == "stage" and len(sys.argv) == 3:
        destination = Path(sys.argv[2])
        destination.mkdir(parents=True, exist_ok=True)
        for name, path in LOCAL_SOURCES.items():
            shutil.copy2(ROOT / path, destination / name)
        for name in AUR_FILES:
            (destination / name).parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(AUR / name, destination / name)
    else:
        sys.exit(__doc__)


if __name__ == "__main__":
    main()
