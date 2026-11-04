#!/usr/bin/env bash

set -Eeuo pipefail

root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT

mkdir -p "$tmp/fake-bin"
cat > "$tmp/fake-bin/uwsm-app" <<'EOF'
#!/usr/bin/env bash
exit 0
EOF
chmod +x "$tmp/fake-bin/uwsm-app"
export PATH="$tmp/fake-bin:$PATH"

# A negated command never trips errexit, so absence checks fail explicitly.
absent() {
	if grep -q "$@"; then
		printf 'ERROR: coincidencia inesperada: %s\n' "$*" >&2
		exit 1
	fi
}

for script in "$root/install.sh" "$root/uninstall.sh" "$root/bin/wispr-flow" \
	"$root/bin/wispr-flow-configure" "$root/scripts/assemble-app.sh" \
	"$root/runtime/helper-launcher" "$root/tests/runtime-smoke.sh"; do
	bash -n "$script"
done
for module in "$root/runtime/main.cjs" "$root/runtime/platform.cjs" \
	"$root/runtime/helper.cjs" "$root/runtime/media.cjs" \
	"$root/runtime/meeting-audio.cjs" \
	"$root/tests/inspect-main.mjs"; do
	node --check "$module"
done
python3 -m py_compile "$root/scripts/patch-bundle.py" "$root/scripts/aur-package.py" \
	"$root/scripts/update-sources.py"

# shellcheck source=sources.env
source "$root/sources.env"
[[ $WISPR_VERSION =~ ^[0-9]+(\.[0-9]+)+$ && $ELECTRON_VERSION =~ ^[0-9]+(\.[0-9]+)+$ ]]
for pin in "$WISPR_NUPKG_SHA256" "$ELECTRON_SHA256" "$SQLITE_SHA256"; do
	[[ $pin =~ ^[0-9a-f]{64}$ ]]
done

aur_dir="$root/packaging/aur"
pkgbuild="$aur_dir/PKGBUILD"
bash -n "$pkgbuild"
bash -n "$aur_dir/whsprflow-arch.install"
python3 "$root/scripts/aur-package.py" check
bash -c '
	set -Eeuo pipefail
	CARCH=x86_64
	source "$1"
	[[ $pkgname == whsprflow-arch ]]
	[[ $pkgver == "$2" ]]
	[[ $_electron_version == "$3" ]]
	[[ ${arch[*]} == x86_64 ]]
	[[ ${provides[*]} == "wispr-flow=$2" ]]
	[[ ${conflicts[*]} == wispr-flow ]]
	[[ -z ${replaces+x} ]]
	[[ ${options[*]} == "!strip !debug" ]]
	[[ $install == whsprflow-arch.install ]]
	[[ ${#source[@]} -eq ${#sha256sums[@]} ]]
	[[ ${noextract[*]} == "WisprFlow-$2-full.nupkg electron-v$3-linux-x64.zip" ]]
	for dependency in hyprland libpulse wl-clipboard wtype xdg-desktop-portal-hyprland; do
		[[ " ${depends[*]} " == *" $dependency "* ]]
	done
	for dependency in asar gcc nodejs pkgconf python unzip; do
		[[ " ${makedepends[*]} " == *" $dependency "* ]]
	done
' _ "$pkgbuild" "$WISPR_VERSION" "$ELECTRON_VERSION"

pkg_functions="$(bash -c 'source "$1"; declare -f prepare build check package' _ "$pkgbuild")"
if grep -Eiq '(^|[^[:alnum:]_])(sudo|pacman|curl|wget|usermod|udevadm)([^[:alnum:]_]|$)|git[[:space:]]+clone|/usr/local|/home/|\$\{?HOME' \
		<<< "$(bash -c 'source "$1"; declare -f prepare build package' _ "$pkgbuild")"; then
	printf 'ERROR: el PKGBUILD contiene una operacion prohibida.\n' >&2
	exit 1
fi
grep -qF -- '--asar-bin /usr/bin/asar' <<< "$pkg_functions"
absent -rE 'uinput|udev|usermod|input group' "$root/install.sh" "$root/uninstall.sh" \
	"$root/bin" "$aur_dir/PKGBUILD"

if command -v desktop-file-validate >/dev/null 2>&1; then
	desktop-file-validate "$aur_dir/wispr-flow.desktop"
fi

if command -v makepkg >/dev/null 2>&1; then
	srcinfo="$(cd "$aur_dir" && makepkg --printsrcinfo)"
	cmp -s <(printf '%s\n' "$srcinfo") "$aur_dir/.SRCINFO"
	grep -qxF 'pkgname = whsprflow-arch' <<< "$srcinfo"
fi

python3 - "$root/REUSE.toml" "$aur_dir/REUSE.toml" <<'PY'
import pathlib
import sys
import tomllib

for value in sys.argv[1:]:
    data = tomllib.loads(pathlib.Path(value).read_text())
    assert data["version"] == 1
    assert data["annotations"]
PY
cmp "$root/LICENSE" "$root/LICENSES/0BSD.txt"
cmp "$root/LICENSE" "$aur_dir/LICENSES/0BSD.txt"

python3 "$root/scripts/aur-package.py" stage "$tmp/aur"
for name in PKGBUILD .SRCINFO whsprflow-arch.install assemble-app.sh patch-bundle.py \
	platform.cjs wayland-shortcuts.c wayland-clipboard.c atspi-text.c media.cjs meeting-audio.cjs wispr-flow LICENSE; do
	[[ -f $tmp/aur/$name ]]
done

assembler="$root/scripts/assemble-app.sh"
[[ -x $assembler ]]
assembler_help="$($assembler --help)"
for flag in --version --nupkg --electron-zip --sqlite --output-dir --asar-bin; do
	grep -q -- "$flag" <<< "$assembler_help"
done
grep -qF 'por defecto: asar' <<< "$assembler_help"

assembler_home="$tmp/assembler-home"
if HOME="$assembler_home" "$assembler" >/dev/null 2>&1; then
	printf 'ERROR: el ensamblador debe rechazar flags requeridos ausentes.\n' >&2
	exit 1
fi
[[ ! -e $assembler_home ]]
if "$assembler" --version >/dev/null 2>&1; then
	printf 'ERROR: un flag del ensamblador sin valor debe fallar.\n' >&2
	exit 1
fi

mkdir "$tmp/existing-runtime"
if "$assembler" \
		--version 1.0.0 \
		--nupkg /dev/null \
		--electron-zip /dev/null \
		--sqlite /dev/null \
		--output-dir "$tmp/existing-runtime" \
		--asar-bin /bin/true >"$tmp/assembler.out" 2>"$tmp/assembler.err"; then
	printf 'ERROR: el ensamblador debe rechazar un output existente.\n' >&2
	exit 1
fi
grep -qF 'directorio de salida ya existe' "$tmp/assembler.err"
grep -qF 'scripts/assemble-app.sh' "$root/install.sh"
grep -qF -- '--asar-bin /usr/bin/asar' "$root/install.sh"
grep -qF '/opt/whsprflow-arch/usr/lib/wispr-flow/wispr-flow' "$root/bin/wispr-flow"

mkdir -p "$tmp/config/hypr"
printf '# test hyprland config\n' > "$tmp/config/hypr/hyprland.conf"
printf '# test autostart config\n' > "$tmp/config/hypr/autostart.conf"

HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules on
grep -qxF '# >>> whsprflow-arch rules >>>' "$tmp/config/hypr/hyprland.conf"
grep -qF 'match:class ^wispr-flow$, match:title ^((Flow )?Hub|Wispr Flow)$' "$tmp/config/hypr/wispr-flow.conf"

HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	"$root/bin/wispr-flow-configure" autostart on
HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	"$root/bin/wispr-flow-configure" autostart status
grep -qxF 'exec-once = uwsm-app -- wispr-flow --background' "$tmp/config/hypr/autostart.conf"

HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	"$root/bin/wispr-flow-configure" autostart off
HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules off
absent -F 'whsprflow-arch' "$tmp/config/hypr/hyprland.conf"
[[ ! -e $tmp/config/hypr/wispr-flow.conf ]]

printf '# before\n%s\n# user setting\n' '# >>> whsprflow-arch rules >>>' \
	> "$tmp/config/hypr/hyprland.conf"
cp "$tmp/config/hypr/hyprland.conf" "$tmp/malformed.expected"
if HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules off 2>/dev/null; then
	printf 'ERROR: un bloque gestionado incompleto debe rechazarse.\n' >&2
	exit 1
fi
cmp "$tmp/malformed.expected" "$tmp/config/hypr/hyprland.conf"

rm -f "$tmp/config/hypr/hyprland.conf"
printf '# symlinked config\n' > "$tmp/config/hypr/hyprland.real.conf"
ln -s hyprland.real.conf "$tmp/config/hypr/hyprland.conf"
HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules on
[[ -L $tmp/config/hypr/hyprland.conf ]]
HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules off
[[ -L $tmp/config/hypr/hyprland.conf ]]
absent -F 'whsprflow-arch' "$tmp/config/hypr/hyprland.real.conf"

printf '# user-owned rules\n' > "$tmp/config/hypr/wispr-flow.conf"
cp "$tmp/config/hypr/wispr-flow.conf" "$tmp/rules.expected"
if HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules on 2>/dev/null; then
	printf 'ERROR: las reglas ajenas no deben sobrescribirse.\n' >&2
	exit 1
fi
cmp "$tmp/rules.expected" "$tmp/config/hypr/wispr-flow.conf"
rm "$tmp/config/hypr/wispr-flow.conf"

printf '# autostart\n' > "$tmp/config/hypr/autostart.conf"
HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	"$root/bin/wispr-flow-configure" autostart on
rm "$tmp/config/hypr/hyprland.conf"
HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	"$root/bin/wispr-flow-configure" autostart off
absent -F 'whsprflow-arch' "$tmp/config/hypr/autostart.conf"

printf '%s\n' '-- entrada lua de prueba' > "$tmp/config/hypr/hyprland.lua"

HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules on
grep -qxF -- '-- >>> whsprflow-arch rules >>>' "$tmp/config/hypr/hyprland.lua"
grep -qF "dofile(\"$tmp/config/hypr/wispr-flow.lua\")" "$tmp/config/hypr/hyprland.lua"
grep -qF 'match = { class = "^wispr-flow$", title = "^((Flow )?Hub|Wispr Flow)$" }' \
	"$tmp/config/hypr/wispr-flow.lua"
grep -qF 'size = { 1350, 850 }' "$tmp/config/hypr/wispr-flow.lua"
absent -F 'Status' "$tmp/config/hypr/wispr-flow.lua"

HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules check

HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules off
absent -F 'whsprflow-arch' "$tmp/config/hypr/hyprland.lua"
[[ ! -e $tmp/config/hypr/wispr-flow.lua ]]

cat > "$tmp/config/hypr/hyprland.conf" <<'EOF'
# >>> whsprflow-arch rules >>>
source = wispr-flow.conf
# <<< whsprflow-arch rules <<<
EOF
printf '%s\n' '# Managed by whsprflow-arch. Only the real Flow Hub is affected.' \
	'windowrule = float on, match:class ^wispr-flow$, match:title ^(Flow )?Hub$' \
	> "$tmp/config/hypr/wispr-flow.conf"
HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules on
absent -F 'whsprflow-arch' "$tmp/config/hypr/hyprland.conf"
[[ ! -e $tmp/config/hypr/wispr-flow.conf ]]
[[ -f $tmp/config/hypr/wispr-flow.lua ]]

HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	"$root/bin/wispr-flow-configure" autostart on
grep -qF 'hl.exec_cmd("uwsm-app -- wispr-flow --background")' "$tmp/config/hypr/hyprland.lua"
HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	"$root/bin/wispr-flow-configure" autostart status
HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	"$root/bin/wispr-flow-configure" autostart off
absent -F 'whsprflow-arch autostart' "$tmp/config/hypr/hyprland.lua"
grep -qxF -- '-- >>> whsprflow-arch rules >>>' "$tmp/config/hypr/hyprland.lua"

HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules off
absent -F 'whsprflow-arch' "$tmp/config/hypr/hyprland.lua"

printf '%s\n' '-- reglas propias del usuario' > "$tmp/config/hypr/wispr-flow.lua"
if HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
		"$root/bin/wispr-flow-configure" hyprland-rules on 2>/dev/null; then
	printf 'ERROR: las reglas Lua ajenas no deben sobrescribirse.\n' >&2
	exit 1
fi
grep -qxF -- '-- reglas propias del usuario' "$tmp/config/hypr/wispr-flow.lua"
rm -f "$tmp/config/hypr/wispr-flow.lua" "$tmp/config/hypr/hyprland.lua" \
	"$tmp/config/hypr/hyprland.conf"

mkdir -p "$tmp/app/usr/lib/wispr-flow/resources" "$tmp/home"
cat > "$tmp/app/usr/lib/wispr-flow/wispr-flow" <<'EOF'
#!/usr/bin/env bash
printf 'node=%s\nargs=%s\n' "${ELECTRON_RUN_AS_NODE-unset}" "$*" > "${WISPR_TEST_OUTPUT:?}"
EOF
chmod +x "$tmp/app/usr/lib/wispr-flow/wispr-flow"
cat > "$tmp/fake-bin/hyprctl" <<'EOF'
#!/usr/bin/env bash
[[ ${WISPR_TEST_HYPR_OFFLINE:-0} == 1 ]] && exit 1
case "$1" in
	clients) printf '[{"class":"wispr-flow","title":"Hub","address":"0x123","workspace":{"id":1,"name":"1"}}]\n' ;;
	dispatch) printf 'dispatch rejected\n' >&2; exit 1 ;;
	*) printf '{}\n' ;;
esac
EOF
chmod +x "$tmp/fake-bin/hyprctl"

cat > "$tmp/fake-bin/xdg-mime" <<'EOF'
#!/usr/bin/env bash
set -Eeuo pipefail
case "${1:-}" in
	default)
		[[ $# -eq 3 ]]
		[[ $2 == wispr-flow.desktop ]]
		[[ $3 == x-scheme-handler/wispr-flow ]]
		printf '%s\n' "$2" > "${WISPR_TEST_XDG_DIR:?}/default"
		;;
	query)
		[[ ${2:-} == default ]]
		[[ ${3:-} == x-scheme-handler/wispr-flow ]]
		[[ -f ${WISPR_TEST_XDG_DIR:?}/default ]] && cat "$WISPR_TEST_XDG_DIR/default"
		;;
	*) exit 2 ;;
esac
EOF
cat > "$tmp/fake-bin/sudo" <<'EOF'
#!/usr/bin/env bash
printf 'sudo called\n' > "${WISPR_TEST_XDG_DIR:?}/sudo-called"
exit 99
EOF
chmod +x "$tmp/fake-bin/xdg-mime" "$tmp/fake-bin/sudo"


mkdir -p "$tmp/xdg-state"
printf '# setup Hyprland config\n' > "$tmp/config/hypr/hyprland.conf"
PATH="$tmp/fake-bin:$PATH" HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	XDG_CURRENT_DESKTOP=Hyprland HYPRLAND_INSTANCE_SIGNATURE=test \
	WISPR_FLOW_INSTALL_ROOT="$tmp/app" WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	WISPR_TEST_XDG_DIR="$tmp/xdg-state" \
	"$root/bin/wispr-flow" --setup
grep -qxF 'wispr-flow.desktop' "$tmp/xdg-state/default"
grep -qxF '# >>> whsprflow-arch rules >>>' "$tmp/config/hypr/hyprland.conf"
[[ ! -e $tmp/xdg-state/sudo-called ]]
[[ ! -e "$tmp/config/Wispr Flow/config.json" ]]

mkdir -p "$tmp/gnome-config" "$tmp/gnome-home" "$tmp/gnome-xdg-state"
PATH="$tmp/fake-bin:$PATH" HOME="$tmp/gnome-home" \
	XDG_CONFIG_HOME="$tmp/gnome-config" XDG_CURRENT_DESKTOP=GNOME \
	HYPRLAND_INSTANCE_SIGNATURE='' WISPR_FLOW_INSTALL_ROOT="$tmp/app" \
	WISPR_TEST_XDG_DIR="$tmp/gnome-xdg-state" \
	"$root/bin/wispr-flow" --setup
[[ ! -e $tmp/gnome-config/hypr/wispr-flow.conf ]]
[[ ! -e $tmp/gnome-xdg-state/sudo-called ]]

printf '# offline Hyprland config\n' > "$tmp/config/hypr/hyprland.conf"
PATH="$tmp/fake-bin:$PATH" HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	WISPR_TEST_HYPR_OFFLINE=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules on
PATH="$tmp/fake-bin:$PATH" HOME="$tmp/home" XDG_CONFIG_HOME="$tmp/config" \
	WISPR_FLOW_SKIP_HYPR_RELOAD=1 \
	"$root/bin/wispr-flow-configure" hyprland-rules off

if PATH="$tmp/fake-bin:$PATH" HOME="$tmp/home" WISPR_FLOW_INSTALL_ROOT="$tmp/app" \
	"$root/bin/wispr-flow" --hide 2>/dev/null; then
	printf 'ERROR: --hide debe propagar un fallo de hyprctl.\n' >&2
	exit 1
fi

status_output="$(HOME="$tmp/home" WISPR_FLOW_INSTALL_ROOT="$tmp/app" "$root/bin/wispr-flow" --status)"
grep -qxF 'Electron principal: 0' <<< "$status_output"
grep -qxF 'Helper: 0' <<< "$status_output"

# The launcher picks the session backend and never lets Electron run as Node.
launch() {
	env -u WAYLAND_DISPLAY -u DISPLAY HOME="$tmp/home" ELECTRON_RUN_AS_NODE=1 \
		WISPR_FLOW_INSTALL_ROOT="$tmp/app" WISPR_TEST_OUTPUT="$tmp/electron.out" "$@" \
		"$root/bin/wispr-flow"
}
launch WAYLAND_DISPLAY=wayland-test DISPLAY=:9
grep -qxF 'node=unset' "$tmp/electron.out"
grep -qxF 'args=--ozone-platform=wayland' "$tmp/electron.out"
launch DISPLAY=:9
grep -qxF 'args=--ozone-platform=x11' "$tmp/electron.out"
launch WAYLAND_DISPLAY=wayland-test WISPR_FLOW_BACKEND=x11 WISPR_DISABLE_GPU=1
grep -qxF 'args=--ozone-platform=x11 --disable-gpu' "$tmp/electron.out"
if launch 2>/dev/null; then
	printf 'ERROR: el lanzador debe fallar sin sesion grafica.\n' >&2
	exit 1
fi

printf 'Smoke tests OK\n'
