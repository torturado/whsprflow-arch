#!/usr/bin/env python3
"""Pin the latest Wispr Flow release in sources.env.

Reads Wispr's Squirrel feed, downloads the newest full NUPKG into CACHE_DIR,
verifies it against the SHA-1 and size the feed publishes, and records both
digests. A release Wispr republishes under the same version is pinned again.
The Electron version is read from the Windows executable inside the NUPKG, so
the Linux runtime always matches the one Wispr ships; its SHA-256 comes from
the SHASUMS256.txt that Electron publishes with each release.

Usage: update-sources.py CACHE_DIR
Prints KEY=VALUE lines (changed, version, previous) for CI.
"""

import hashlib
import re
import sys
import urllib.request
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
SOURCES = ROOT / "sources.env"
FEED = "https://dl.wisprflow.com/wispr-flow/win32/x64/RELEASES"
NUPKG_URL = "https://dl.wisprflow.com/wispr-flow/win32/x64/{name}"
ELECTRON_SUMS = "https://github.com/electron/electron/releases/download/v{version}/SHASUMS256.txt"
EXECUTABLE = "lib/net45/Wispr Flow.exe"
# Wispr's CDN rejects urllib's default user agent.
HEADERS = {"User-Agent": "whsprflow-arch-updater"}


def open_url(url):
    return urllib.request.urlopen(urllib.request.Request(url, headers=HEADERS), timeout=60)


def fetch(url):
    with open_url(url) as response:
        return response.read().decode()


def version_key(version):
    return tuple(int(part) for part in version.split("."))


def latest_release():
    releases = re.findall(
        r"^([0-9A-Fa-f]{40}) (WisprFlow-([0-9.]+)-full\.nupkg) (\d+)$", fetch(FEED), re.M
    )
    if not releases:
        sys.exit("The Wispr release feed lists no full package")
    sha1, name, version, size = max(releases, key=lambda release: version_key(release[2]))
    return version, name, sha1.lower(), int(size)


def digests(path):
    sha1, sha256 = hashlib.sha1(), hashlib.sha256()
    with path.open("rb") as stream:
        while chunk := stream.read(1 << 20):
            sha1.update(chunk)
            sha256.update(chunk)
    return sha1.hexdigest(), sha256.hexdigest()


def download(url, path, sha1, size):
    """Return the SHA-256 of the verified package, reusing a cached copy."""
    if path.exists() and path.stat().st_size == size:
        cached_sha1, sha256 = digests(path)
        if cached_sha1 == sha1:
            return sha256
    partial = path.with_suffix(".part")
    with open_url(url) as response, partial.open("wb") as output:
        while chunk := response.read(1 << 20):
            output.write(chunk)
    downloaded_sha1, sha256 = digests(partial)
    if partial.stat().st_size != size or downloaded_sha1 != sha1:
        partial.unlink()
        sys.exit(f"{path.name} does not match the size and SHA-1 published by Wispr")
    partial.rename(path)
    return sha256


def electron_version(nupkg):
    pattern = re.compile(rb"Electron/(\d+\.\d+\.\d+)")
    found = set()
    with zipfile.ZipFile(nupkg) as archive, archive.open(EXECUTABLE) as executable:
        tail = b""
        while chunk := executable.read(1 << 20):
            found.update(pattern.findall(tail + chunk))
            tail = chunk[-64:]
    if len(found) != 1:
        sys.exit(f"Expected one Electron version in {EXECUTABLE}, found {sorted(found)}")
    return found.pop().decode()


def electron_sha256(version):
    name = f"electron-v{version}-linux-x64.zip"
    match = re.search(rf"^([0-9a-f]{{64}}) \*?{re.escape(name)}$", fetch(ELECTRON_SUMS.format(version=version)), re.M)
    if not match:
        sys.exit(f"Electron {version} publishes no checksum for {name}")
    return match.group(1)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    cache = Path(sys.argv[1])
    cache.mkdir(parents=True, exist_ok=True)
    text = SOURCES.read_text()
    current = dict(re.findall(r"^([A-Z0-9_]+)='([^']*)'$", text, re.M))
    version, name, sha1, size = latest_release()
    pinned = version_key(current["WISPR_VERSION"])
    # An older feed entry (a rollback) never replaces a newer pin; the same
    # version with a different digest is a republished package.
    if version_key(version) < pinned or (
        version_key(version) == pinned and sha1 == current.get("WISPR_NUPKG_SHA1")
    ):
        print(f"changed=false\nversion={current['WISPR_VERSION']}")
        return
    nupkg = cache / name
    updated = {
        "WISPR_VERSION": version,
        "WISPR_NUPKG_SHA1": sha1,
        "WISPR_NUPKG_SHA256": download(NUPKG_URL.format(name=name), nupkg, sha1, size),
        "ELECTRON_VERSION": electron_version(nupkg),
    }
    if updated["ELECTRON_VERSION"] == current["ELECTRON_VERSION"]:
        updated["ELECTRON_SHA256"] = current["ELECTRON_SHA256"]
    else:
        updated["ELECTRON_SHA256"] = electron_sha256(updated["ELECTRON_VERSION"])
    for key, value in updated.items():
        text, count = re.subn(rf"^{key}='[^']*'$", f"{key}='{value}'", text, flags=re.M)
        if count != 1:
            sys.exit(f"sources.env has no single {key} assignment")
    SOURCES.write_text(text)
    print(f"changed=true\nversion={version}\nprevious={current['WISPR_VERSION']}")


if __name__ == "__main__":
    main()
