#!/usr/bin/env bash

# Start an assembled runtime with a throwaway profile, then check the Linux
# helper lifecycle and the X11 paste clipboard restore end to end.
# Usage: runtime-smoke.sh RUNTIME_DIR

set -Eeuo pipefail

runtime="$(realpath -e -- "${1:?Uso: runtime-smoke.sh RUNTIME_DIR}")"
root="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
wayland_display="${WISPR_RUNTIME_SMOKE_WAYLAND_DISPLAY:-}"
wayland_runtime_dir="${WISPR_RUNTIME_SMOKE_WAYLAND_RUNTIME_DIR:-}"
keep_artifacts="${KEEP_RUNTIME_SMOKE:-0}"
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
	if [[ $keep_artifacts == 1 ]]; then
		printf 'Runtime smoke artifacts: %s\n' "$tmp"
	else
		rm -rf -- "$tmp"
	fi
}
trap cleanup EXIT

fail() {
	printf 'FAIL: %s\n' "$*" >&2
	[[ -f $tmp/app.log ]] && grep -v '^Debugger\|debugging$' "$tmp/app.log" | tail -n 40 >&2
	exit 1
}

for cmd in dbus-run-session node python3; do
	command -v "$cmd" >/dev/null 2>&1 || fail "falta $cmd"
done

port="$(python3 -c 'import socket; s=socket.socket(); s.bind(("127.0.0.1",0)); print(s.getsockname()[1])')"
endpoint="http://127.0.0.1:$port"
mkdir -p "$tmp/home" "$tmp/profile"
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

if [[ -n $wayland_display ]]; then
	[[ -n $wayland_runtime_dir && -S "$wayland_runtime_dir/$wayland_display" ]] \
		|| fail 'Wayland requiere un socket privado indicado en WISPR_RUNTIME_SMOKE_WAYLAND_RUNTIME_DIR'
	app_env=(env -i PATH="$PATH" HOME="$tmp/home" GIO_USE_VFS=local
		WAYLAND_DISPLAY="$wayland_display" XDG_RUNTIME_DIR="$wayland_runtime_dir"
		WISPR_FLOW_USER_DATA_DIR="$tmp/profile")
	ozone_args=(--ozone-platform=wayland)
else
	command -v Xvfb >/dev/null 2>&1 || fail 'falta Xvfb'
	mkdir -p "$tmp/runtime"
	chmod 0700 "$tmp/runtime"
	Xvfb -displayfd 3 -screen 0 1440x1000x24 -nolisten tcp 3>"$tmp/display" 2>/dev/null &
	xvfb_pid=$!
	for _ in {1..50}; do [[ -s $tmp/display ]] && break; sleep 0.1; done
	[[ -s $tmp/display ]] || fail 'Xvfb no arranco'
	display=":$(< "$tmp/display")"
	app_env=(env -i PATH="$PATH" HOME="$tmp/home" DISPLAY="$display" GIO_USE_VFS=local
		XDG_RUNTIME_DIR="$tmp/runtime" WISPR_FLOW_USER_DATA_DIR="$tmp/profile")
	ozone_args=(--ozone-platform=x11)
fi
# Unprivileged user namespaces are often unavailable to CI containers, so the
# Chromium sandbox is disabled for this throwaway profile only.
"${app_env[@]}" setsid dbus-run-session --config-file="$tmp/bus.conf" -- \
	"$runtime/wispr-flow" "${ozone_args[@]}" --no-sandbox \
	--inspect="127.0.0.1:$port" > "$tmp/app.log" 2>&1 &
app_pid=$!

state='(()=>{const {BrowserWindow}=process.mainModule.require("electron");
const linux=process.mainModule.children.find(m=>m.exports.linuxIntegration).exports.linuxIntegration;
return {helperReady:linux.getState().helper?.ready===true,
helperPid:linux.getState().helper?.process?.pid,
windows:BrowserWindow.getAllWindows().map(w=>w.getTitle())}})()'
ready=''
deadline=$((SECONDS + 90))
while ((SECONDS < deadline)); do
	kill -0 "$app_pid" 2>/dev/null || fail 'Electron termino durante el arranque'
	if result="$(timeout 5 node "$root/tests/inspect-main.mjs" "$endpoint" "$state" 2>/dev/null)" \
			&& [[ $result == *'"helperReady":true'* ]] \
			&& grep -qE '"(Wispr Flow|Flow Hub|Hub)"' <<< "$result" \
			&& grep -qE '"(Flow Status Indicator|Status)"' <<< "$result"; then
		ready="$result"
		break
	fi
	sleep 1
done
[[ -n $ready ]] || fail "el helper Linux no quedo listo: ${result:-sin respuesta}"
printf 'Estado: %s\n' "$ready"
grep -qE '"(Wispr Flow|Flow Hub|Hub)"' <<< "$ready" || fail 'no existe la ventana Flow Hub'
grep -qE '"(Flow Status Indicator|Status)"' <<< "$ready" || fail 'no existe el indicador de estado'

if [[ -n $wayland_display ]]; then
	# The private Sway compositor has no XDG Desktop Portal; X11 CI verifies
	# actual shortcut registration while this run checks the Wayland app path.
	for _ in {1..20}; do
		grep -Eq 'Wayland shortcuts registered: |Wayland shortcut registration:' "$tmp/app.log" && break
		sleep 0.5
	done
	shortcut_log="$(grep -E 'Wayland shortcuts registered: |Wayland shortcut registration:' "$tmp/app.log" | tail -n 1 || true)"
	[[ -n $shortcut_log ]] || fail 'no se intento registrar atajos Wayland'
	printf '%s\n' "$shortcut_log"
else
	for _ in {1..20}; do
		grep -q 'Linux shortcuts registered: ' "$tmp/app.log" && break
		sleep 0.5
	done
	registered="$(grep -o 'Linux shortcuts registered: .*' "$tmp/app.log" | tail -n 1 || true)"
	[[ $registered == *Control+Alt+Space* && $registered == *Control+Alt+D* ]] \
		|| fail "atajos globales sin registrar: ${registered:-ninguno}"
	printf '%s\n' "$registered"
fi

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

inspect_main() {
	timeout 10 node "$root/tests/inspect-main.mjs" "$endpoint" "$1"
}

# Sends PasteText through the helper's own fd framing, as Wispr does.
send_paste_text() {
	local request_json
	request_json="$(python3 - "$1" <<'PY'
import json
import sys
import uuid

payload = {"pasteId": str(uuid.uuid4()), "text": sys.argv[1]}
print(json.dumps({"uuid": str(uuid.uuid4()), "PasteText": {"payload": payload}}, separators=(",", ":")))
PY
)"
	local request_base64
	request_base64="$(printf '%s' "$request_json" | base64 | tr -d '\n')"
	inspect_main "(()=>{const linux=process.mainModule.children.find(m=>m.exports.linuxIntegration).exports.linuxIntegration;
const child=linux.getState().helper?.process;if(!child?.connected)throw Error('Helper IPC is disconnected');
const request=JSON.parse(Buffer.from('$request_base64','base64').toString('utf8'));
const frame=JSON.stringify({HelperAPIRequest:request}).replaceAll('+','+1').replaceAll('|','+2')+'|';
return child.stdin.write(frame)})()" >/dev/null
}

old_helper_pid="$(inspect_main 'process.mainModule.children.find(m=>m.exports.linuxIntegration).exports.linuxIntegration.getState().helper?.process?.pid')"
inspect_main '(()=>{const child=process.mainModule.children.find(m=>m.exports.linuxIntegration).exports.linuxIntegration.getState().helper?.process;
if(!child)throw Error("No helper process to restart");child.kill("SIGKILL");return true})()' >/dev/null
new_helper=''
for _ in {1..90}; do
	new_helper="$(inspect_main '(()=>{const helper=process.mainModule.children.find(m=>m.exports.linuxIntegration).exports.linuxIntegration.getState().helper;
return {ready:helper?.ready===true,pid:helper?.process?.pid}})()' 2>/dev/null || true)"
	if [[ $new_helper == *'"ready":true'* && $new_helper != *"\"pid\":$old_helper_pid"* ]]; then break; fi
	sleep 1
done
[[ $new_helper == *'"ready":true'* && $new_helper != *"\"pid\":$old_helper_pid"* ]] \
	|| fail "el helper no se reinicio: ${new_helper:-sin respuesta}"
printf 'Helper reiniciado: %s\n' "$new_helper"

if [[ -z $wayland_display ]]; then
	# The X11 paste path temporarily replaces the clipboard and then restores it.
	inspect_main "(()=>{process.mainModule.require('electron').clipboard.writeText('runtime smoke restore baseline');return true})()" >/dev/null
	send_paste_text 'runtime smoke own paste'
	sleep 1.5
	clipboard_after_paste="$(inspect_main "process.mainModule.require('electron').clipboard.readText()")"
	[[ $clipboard_after_paste == '"runtime smoke restore baseline"' ]] \
		|| fail "PasteText no restauro el portapapeles anterior: $clipboard_after_paste"
	printf 'PasteText restauro el portapapeles anterior\n'
fi

"${app_env[@]}" "$runtime/wispr-flow" "${ozone_args[@]}" --no-sandbox --quit-app \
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
