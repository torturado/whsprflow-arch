#!/usr/bin/env bash

# Start an assembled runtime on a private X server with a throwaway profile and
# check the Linux layer end to end: the patched bundle boots, every bundled
# migration runs, the Linux helper answers the app, the Hub and the status
# overlay exist, global shortcuts register, and --quit-app exits cleanly.
# Usage: runtime-smoke.sh RUNTIME_DIR

set -Eeuo pipefail

runtime="$(realpath -e -- "${1:?Uso: runtime-smoke.sh RUNTIME_DIR}")"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
[[ -r $runtime/resources/linux-media.cjs ]] || {
	printf 'FAIL: falta resources/linux-media.cjs\n' >&2
	exit 1
}
[[ -r $runtime/resources/linux-meeting-audio.cjs ]] || {
	printf 'FAIL: falta resources/linux-meeting-audio.cjs\n' >&2
	exit 1
}
tmp="$(mktemp -d)"
xvfb_pid=''
app_pid=''

# The app runs in its own session, so its whole process group (Electron, the
# helper and the private bus) is stopped together.
cleanup() {
	set +e
	if [[ -n $app_pid ]]; then
		kill -- "-$app_pid" 2>/dev/null
		for _ in {1..50}; do
			kill -0 -- "-$app_pid" 2>/dev/null || break
			sleep 0.1
		done
		kill -KILL -- "-$app_pid" 2>/dev/null
	fi
	[[ -n $xvfb_pid ]] && kill "$xvfb_pid" 2>/dev/null
	wait 2>/dev/null
	rm -rf -- "$tmp"
}
trap cleanup EXIT

fail() {
	printf 'FAIL: %s\n' "$*" >&2
	[[ -f $tmp/app.log ]] && grep -v '^Debugger\|debugging$' "$tmp/app.log" | tail -n 40 >&2
	exit 1
}

for cmd in Xvfb dbus-run-session node python3; do
	command -v "$cmd" >/dev/null 2>&1 || fail "falta $cmd"
done

Xvfb -displayfd 3 -screen 0 1440x1000x24 -nolisten tcp 3>"$tmp/display" 2>/dev/null &
xvfb_pid=$!
for _ in {1..50}; do [[ -s $tmp/display ]] && break; sleep 0.1; done
[[ -s $tmp/display ]] || fail 'Xvfb no arranco'
display=":$(< "$tmp/display")"
port="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')"
endpoint="http://127.0.0.1:$port"
mkdir -p "$tmp/home" "$tmp/profile" "$tmp/runtime"
chmod 0700 "$tmp/runtime"
# A private session bus without service directories, so nothing from the
# desktop (portals, gvfs) is activated into the throwaway runtime directory.
cat > "$tmp/bus.conf" <<'CONF'
<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:tmpdir=/tmp</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
CONF

app_env=(env -i PATH="$PATH" HOME="$tmp/home" DISPLAY="$display" GIO_USE_VFS=local
	XDG_RUNTIME_DIR="$tmp/runtime" WISPR_FLOW_USER_DATA_DIR="$tmp/profile")
# Unprivileged user namespaces are often unavailable to CI containers, so the
# Chromium sandbox is disabled for this throwaway profile only.
"${app_env[@]}" setsid dbus-run-session --config-file="$tmp/bus.conf" -- \
	"$runtime/wispr-flow" --ozone-platform=x11 --no-sandbox \
	--inspect="127.0.0.1:$port" > "$tmp/app.log" 2>&1 &
app_pid=$!

state='(()=>{const {BrowserWindow}=process.mainModule.require("electron");
const linux=process.mainModule.children.find(m=>m.exports.linuxIntegration).exports.linuxIntegration;
return {helperReady:linux.getState().helper?.ready===true,
windows:BrowserWindow.getAllWindows().map(w=>w.getTitle())}})()'
ready=''
deadline=$((SECONDS + 90))
while ((SECONDS < deadline)); do
	kill -0 "$app_pid" 2>/dev/null || fail 'Electron termino durante el arranque'
	if result="$(timeout 5 node "$root/tests/inspect-main.mjs" "$endpoint" "$state" 2>/dev/null)" \
			&& [[ $result == *'"helperReady":true'* ]]; then
		ready="$result"
		break
	fi
	sleep 1
done
[[ -n $ready ]] || fail "el helper Linux no quedo listo: ${result:-sin respuesta}"
printf 'Estado: %s\n' "$ready"
grep -qE '"(Wispr Flow|Flow Hub|Hub)"' <<< "$ready" || fail 'no existe la ventana Flow Hub'
grep -qE '"(Flow Status Indicator|Status)"' <<< "$ready" || fail 'no existe el indicador de estado'

for _ in {1..20}; do
	grep -q 'Linux shortcuts registered: ' "$tmp/app.log" && break
	sleep 0.5
done
registered="$(grep -o 'Linux shortcuts registered: .*' "$tmp/app.log" | tail -n 1)"
[[ $registered == *Control+Alt+Space* && $registered == *Control+Alt+D* ]] \
	|| fail "atajos globales sin registrar: ${registered:-ninguno}"
printf '%s\n' "$registered"

expected="$(find "$runtime/resources/migrations" -maxdepth 1 -name '*.js' | wc -l)"
applied="$(python3 - "$tmp/profile" <<'PY'
import sqlite3, sys
from pathlib import Path
database = next(Path(sys.argv[1]).rglob("flow.sqlite"))
with sqlite3.connect(f"file:{database}?mode=ro", uri=True) as connection:
    print(connection.execute("SELECT COUNT(*) FROM SequelizeMeta").fetchone()[0])
PY
)"
((applied == expected)) || fail "migraciones aplicadas $applied de $expected"
printf 'Migraciones: %s de %s\n' "$applied" "$expected"

"${app_env[@]}" "$runtime/wispr-flow" --ozone-platform=x11 --no-sandbox --quit-app \
	>/dev/null 2>&1 || true
for _ in {1..40}; do
	kill -0 "$app_pid" 2>/dev/null || break
	sleep 0.5
done
if kill -0 "$app_pid" 2>/dev/null; then
	fail 'la aplicacion no termino con --quit-app'
fi
wait "$app_pid" && status=0 || status=$?
app_pid=''
((status == 0)) || fail "la aplicacion termino con codigo $status"
printf 'Runtime smoke OK\n'
