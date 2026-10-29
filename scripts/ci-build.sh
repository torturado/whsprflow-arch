#!/usr/bin/env bash

# Build the AUR package exactly as it would be published and test the result.
# Runs as an unprivileged user with the package dependencies installed.
# Usage: ci-build.sh STAGE_DIR    (SRCDEST may point to a download cache)

set -Eeuo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
stage="${1:?Uso: ci-build.sh STAGE_DIR}"
[[ ! -e $stage ]] || { printf 'ERROR: %s ya existe.\n' "$stage" >&2; exit 1; }

python3 "$root/scripts/aur-package.py" check
python3 "$root/scripts/aur-package.py" stage "$stage"
cd "$stage"
cmp -s <(makepkg --printsrcinfo) .SRCINFO \
	|| { printf 'ERROR: .SRCINFO no coincide con el PKGBUILD.\n' >&2; exit 1; }

# makepkg downloads every source, verifies each checksum and runs check().
makepkg --cleanbuild --force --nodeps --noconfirm
"$root/tests/runtime-smoke.sh" "$stage/src/runtime"
# namcap prints its errors but exits 0. An application payload under /opt is
# the one expected error for a prebuilt Electron app.
if command -v namcap >/dev/null 2>&1; then
	report="$(namcap PKGBUILD ./*.pkg.tar.zst)"
	printf '%s\n' "$report"
	if grep ' E: ' <<< "$report" | grep -vF "E: ELF files outside of a valid path ('opt/')"; then
		printf 'ERROR: namcap informo de errores en el paquete.\n' >&2
		exit 1
	fi
fi
