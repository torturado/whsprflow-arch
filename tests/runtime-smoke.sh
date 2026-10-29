#!/usr/bin/env bash

# Start an assembled runtime with a throwaway profile and isolated clipboard,
# then check the Linux helper lifecycle and clipboard event path end to end.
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
	if [[ -n $wayland_display ]] && command -v wl-copy >/dev/null 2>&1; then
		env -i PATH="$PATH" HOME="$tmp/home" \
			WAYLAND_DISPLAY="$wayland_display" XDG_RUNTIME_DIR="$wayland_runtime_dir" \
			wl-copy --clear >/dev/null 2>&1
	fi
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
	command -v wl-copy >/dev/null 2>&1 || fail 'falta wl-copy para la prueba Wayland'
	[[ -n $wayland_runtime_dir && -S "$wayland_runtime_dir/$wayland_display" ]] \
		|| fail 'Wayland requiere un socket privado indicado en WISPR_RUNTIME_SMOKE_WAYLAND_RUNTIME_DIR'
	app_env=(env -i PATH="$PATH" HOME="$tmp/home" GIO_USE_VFS=local
		WAYLAND_DISPLAY="$wayland_display" XDG_RUNTIME_DIR="$wayland_runtime_dir"
		WISPR_FLOW_USER_DATA_DIR="$tmp/profile")
	ozone_args=(--ozone-platform=wayland)
	clipboard_env=(env -i PATH="$PATH" HOME="$tmp/home"
		WAYLAND_DISPLAY="$wayland_display" XDG_RUNTIME_DIR="$wayland_runtime_dir")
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

install_clipboard_event_spy() {
	inspect_main '(()=>{const linux=process.mainModule.children.find(m=>m.exports.linuxIntegration).exports.linuxIntegration;
const child=linux.getState().helper?.process;if(!child)throw Error("No helper process");
process.__flowFetchClipboardSpy??={children:new WeakSet(),texts:[],frames:[],acks:[]};
if(!process.__flowFetchClipboardSpy.children.has(child)){const send=child.send.bind(child);
child.send=(message,...args)=>{if(message?.type==="event"&&message.name==="ClipboardChanged")
process.__flowFetchClipboardSpy.texts.push(message.body?.payload?.text);return send(message,...args)};
const spy=process.__flowFetchClipboardSpy;
function captureFrames(key,chunk){let buffer=(spy[key+"Buffer"]||"")+chunk.toString("utf8");
for(let end;(end=buffer.indexOf("|"))!==-1;){const frame=buffer.slice(0,end);buffer=buffer.slice(end+1);
try{const message=JSON.parse(frame.replaceAll("+2","|").replaceAll("+1","+"));
if(key==="frames"&&message.HelperAPIRequest?.ClipboardChanged){const request=message.HelperAPIRequest;
spy.frames.push({uuid:request.uuid,text:request.ClipboardChanged.payload?.text})}
if(key==="acks"&&message.HelperAPIResponse?.ACK===true)spy.acks.push(message.HelperAPIResponse.uuid)}catch{}}
spy[key+"Buffer"]=buffer}
if(!child.stdio[3])throw Error("Helper fd 3 stream is unavailable");
child.stdio[3].on("data",chunk=>captureFrames("frames",chunk));
const write=child.stdin.write.bind(child.stdin);
child.stdin.write=(chunk,...args)=>{captureFrames("acks",Buffer.isBuffer(chunk)?chunk:Buffer.from(String(chunk)));
return write(chunk,...args)};
process.__flowFetchClipboardSpy.children.add(child)}return child.pid})()' >/dev/null
}

clipboard_events() {
	inspect_main 'process.__flowFetchClipboardSpy?.texts??[]'
}

clipboard_transport() {
	inspect_main '({frames:process.__flowFetchClipboardSpy?.frames??[],acks:process.__flowFetchClipboardSpy?.acks??[]})'
}

send_helper_request() {
	local request_type="$1"
	local request_value="${2:-}"
	local request_json
	request_json="$(python3 - "$request_type" "$request_value" <<'PY'
import json
import sys
import uuid

request_type, value = sys.argv[1:]
request = {"uuid": str(uuid.uuid4())}
if request_type == "UpdateFeatureFlags":
    names = [
        "enabled-flag", "disabled-flag", "payload-flag", "kill-orphan",
        "kill-detached-helper", "disable-clipboard-restore", "skip-url-search",
        "cursor-integration", "failed-paste-notification",
        "focus-change-detector-enabled", "focus-change-detector-app-change",
        "multi-keybind-service", "windows-key-up-simulation", "shift-insert",
        "is-audio-interruption-monitoring-enabled", "flow-fetch", "ble-mic-ring",
        "coding-cli-detection", "extension-system", "tap-watchdog",
    ]
    flags = {name: {"enabled": False} for name in names}
    flags["flow-fetch"]["enabled"] = value == "true"
    flags["payload-flag"] = {
        "enabled": False,
        "payload": {
            "answer": 0,
            "company": "",
            "success": False,
            "nested": {"layer": 0, "nested": {"lastLayer": False, "firstLayer": False}},
        },
    }
    request[request_type] = {"payload": {"featureFlags": flags}}
elif request_type == "PasteText":
    request[request_type] = {"payload": {"pasteId": str(uuid.uuid4()), "text": value}}
else:
    request[request_type] = True
print(json.dumps(request, separators=(",", ":")))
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

set_clipboard_text() {
	local text="$1"
	if [[ -n $wayland_display ]]; then
		printf '%s' "$text" | "${clipboard_env[@]}" wl-copy --type 'text/plain;charset=utf-8'
	else
		local encoded
		encoded="$(printf '%s' "$text" | base64 | tr -d '\n')"
		inspect_main "(()=>{const {clipboard}=process.mainModule.require('electron');
clipboard.writeText(Buffer.from('$encoded','base64').toString('utf8'));return true})()" >/dev/null
	fi
}

set_clipboard_url() {
	local url="$1"
	if [[ -n $wayland_display ]]; then
		set_clipboard_text "$url"
	else
		local encoded
		encoded="$(printf '%s' "$url" | base64 | tr -d '\n')"
		inspect_main "(()=>{const {clipboard}=process.mainModule.require('electron');
const text=Buffer.from('$encoded','base64').toString('utf8');
clipboard.write({text,html:'<a href=\"'+text+'\">FlowFetch runtime smoke</a>'});return true})()" >/dev/null
	fi
}

set_clipboard_image() {
	local image_base64='iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+j6AAAAABJRU5ErkJggg=='
	if [[ -n $wayland_display ]]; then
		printf '%s' "$image_base64" | base64 -d | "${clipboard_env[@]}" wl-copy --type image/png
	else
		inspect_main "(()=>{const {clipboard,nativeImage}=process.mainModule.require('electron');
clipboard.write({image:nativeImage.createFromDataURL('data:image/png;base64,$image_base64')});return true})()" >/dev/null
	fi
}

set_clipboard_html() {
	local html='<html><body><p>rich content without plain text</p></body></html>'
	if [[ -n $wayland_display ]]; then
		printf '%s' "$html" | "${clipboard_env[@]}" wl-copy --type text/html
	else
		local encoded
		encoded="$(printf '%s' "$html" | base64 | tr -d '\n')"
		inspect_main "(()=>{const {clipboard}=process.mainModule.require('electron');
clipboard.writeHTML(Buffer.from('$encoded','base64').toString('utf8'));return true})()" >/dev/null
	fi
}

clear_clipboard() {
	if [[ -n $wayland_display ]]; then
		"${clipboard_env[@]}" wl-copy --clear
	else
		inspect_main "(()=>{process.mainModule.require('electron').clipboard.clear();return true})()" >/dev/null
	fi
}

wait_for_event_count() {
	local expected="$1"
	local latest=''
	for _ in {1..40}; do
		latest="$(clipboard_events)"
		[[ $(python3 -c 'import json,sys; print(len(json.loads(sys.argv[1])))' "$latest") == "$expected" ]] && return 0
		sleep 0.25
	done
	return 1
}

assert_event_count() {
	local expected="$1"
	local actual
	actual="$(clipboard_events)"
	[[ $(python3 -c 'import json,sys; print(len(json.loads(sys.argv[1])))' "$actual") == "$expected" ]] \
		|| fail "ClipboardChanged eventos: se esperaban $expected, se recibieron $actual"
}

wait_for_original_ack() {
	local url="$1"
	local transport=''
	for _ in {1..40}; do
		transport="$(clipboard_transport)"
		if python3 -c 'import json,sys; d=json.loads(sys.argv[1]); a=set(d["acks"]); raise SystemExit(not any(f["text"] == sys.argv[2] and f["uuid"] in a for f in d["frames"]))' \
			"$transport" "$url" >/dev/null 2>&1; then
			return 0
		fi
		sleep 0.25
	done
	return 1
}

install_clipboard_event_spy
if [[ -n $wayland_display ]]; then
	inspect_main '(()=>{const {BrowserWindow}=process.mainModule.require("electron");
BrowserWindow.getAllWindows().forEach(window=>window.hide());
return BrowserWindow.getAllWindows().some(window=>window.isFocused())})()' | grep -q false \
		|| fail 'Flow mantiene el foco durante la prueba Wayland'
fi

# UpdateFeatureFlags and the interval requests below enter through the actual
# helper framing. The temporary profile has no account, and these messages do
# not change a server-side flag or any stored preference.
send_helper_request UpdateFeatureFlags false
send_helper_request StartAllIntervals
sleep 0.5
set_clipboard_url 'https://example.org/flowfetch-preexisting'
sleep 1
assert_event_count 0

send_helper_request UpdateFeatureFlags true
send_helper_request StartAllIntervals
sleep 1
assert_event_count 0

set_clipboard_text 'copied words, not a URL'
sleep 0.75
assert_event_count 0
clear_clipboard
sleep 0.75
assert_event_count 0
set_clipboard_image
sleep 0.75
assert_event_count 0
set_clipboard_html
sleep 0.75
assert_event_count 0

first_url='https://example.org/flowfetch-first'
set_clipboard_url "$first_url"
wait_for_event_count 1 || fail 'una URL copiada no produjo ClipboardChanged'
assert_event_count 1
events="$(clipboard_events)"
[[ $events == *"$first_url"* ]] || fail "ClipboardChanged no conservó el texto original: $events"
wait_for_original_ack "$first_url" \
	|| fail 'ClipboardChanged no completo el framing fd3 ni recibio ACK de Wispr'
transport="$(clipboard_transport)"
sleep 1
assert_event_count 1
printf 'ClipboardChanged externo y ACK original: %s\n' "$transport"

# An active consumer should persist one Link row for this URL. The fresh
# anonymous profile may not receive the FlowFetch server flag, so registry
# verification is conditional on the pinned client actually initializing it.
if grep -q 'Initializing Flow Fetch monitor' "$tmp/app.log" && [[ -z $wayland_display ]]; then
	link_copy_count="$(python3 - "$tmp/profile" "$first_url" <<'PY'
import sqlite3, sys
from pathlib import Path
database = next(Path(sys.argv[1]).rglob("flow.sqlite"))
with sqlite3.connect(f"file:{database}?mode=ro", uri=True) as connection:
    row = connection.execute("SELECT copyCount FROM Links WHERE url = ?", (sys.argv[2],)).fetchone()
print(row[0] if row else "absent")
PY
)"
	[[ $link_copy_count == 1 ]] || fail "FlowFetch no registro una URL copiada: $link_copy_count"
	printf 'Registro FlowFetch: %s, copyCount=%s\n' "$first_url" "$link_copy_count"
else
	printf 'Registro FlowFetch: no verificable; flag de servidor desactivado en perfil anonimo\n'
fi

send_helper_request StopAllIntervals
set_clipboard_url 'https://example.org/flowfetch-suspended'
sleep 1
assert_event_count 1
send_helper_request StartAllIntervals
sleep 1
assert_event_count 1
set_clipboard_url 'https://example.org/flowfetch-resumed'
wait_for_event_count 2 || fail 'no se reanudo la deteccion tras StartAllIntervals'

send_helper_request UpdateFeatureFlags false
set_clipboard_url 'https://example.org/flowfetch-disabled-again'
sleep 1
assert_event_count 2
send_helper_request UpdateFeatureFlags true
sleep 1
assert_event_count 2
set_clipboard_url 'https://example.org/flowfetch-reenabled'
wait_for_event_count 3 || fail 'no se reanudo la deteccion tras habilitar flow-fetch'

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
install_clipboard_event_spy
set_clipboard_url 'https://example.org/flowfetch-after-restart-baseline'
sleep 0.75
assert_event_count 3
send_helper_request UpdateFeatureFlags true
send_helper_request StartAllIntervals
sleep 0.75
assert_event_count 3
set_clipboard_url 'https://example.org/flowfetch-after-restart'
wait_for_event_count 4 || fail 'no se restablecio ClipboardChanged tras reiniciar el helper'

if [[ -z $wayland_display ]]; then
	# The X11 paste path temporarily replaces and then restores this URL. Neither
	# clipboard state is a user copy, including when the URL is a valid one.
	send_helper_request UpdateFeatureFlags false
	set_clipboard_url 'https://example.org/flowfetch-restore-baseline'
	send_helper_request UpdateFeatureFlags true
	sleep 0.75
	send_helper_request PasteText 'https://example.org/flowfetch-own-paste'
	sleep 1.5
	assert_event_count 4
	clipboard_after_paste="$(inspect_main "process.mainModule.require('electron').clipboard.readText()")"
	[[ $clipboard_after_paste == '"https://example.org/flowfetch-restore-baseline"' ]] \
		|| fail "PasteText no restauro el portapapeles anterior: $clipboard_after_paste"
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
