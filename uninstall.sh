#!/usr/bin/env bash

set -Eeuo pipefail

readonly INSTALL_MARKER='.whsprflow-arch-install'
readonly INSTALL_MARKER_VALUE='whsprflow-arch-v1'

case "${1:-}" in
	'') purge=false ;;
	--purge) purge=true ;;
	*) printf 'Uso: %s [--purge]\n' "$0" >&2; exit 2 ;;
esac

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
user_bin="$HOME/.local/bin/wispr-flow"
user_configurer="$HOME/.local/bin/wispr-flow-configure"
user_root="${WISPR_FLOW_INSTALL_ROOT:-${XDG_DATA_HOME:-$HOME/.local/share}/whsprflow-arch/app}"
user_root="$(realpath -m -- "$user_root")"
cleanup_failed=false

die() {
	printf 'ERROR: %s\n' "$*" >&2
	exit 1
}

wrapper_owned() {
	local wrapper="$1"
	[[ -f $wrapper ]] && grep -qF 'WISPR_FLOW_ARCH_WRAPPER=1' "$wrapper"
}

root_owned() {
	local root="$1" allow_legacy="$2"
	[[ -e $root ]] || return 0
	[[ $root == /* && $root != / && $root != "$HOME" && ! -L $root ]] || return 1
	if [[ -f $root/$INSTALL_MARKER ]] \
			&& [[ $(< "$root/$INSTALL_MARKER") == "$INSTALL_MARKER_VALUE" ]]; then
		return 0
	fi
	$allow_legacy
}

stop_install() {
	local root="$1"
	[[ -x $root/usr/lib/wispr-flow/wispr-flow ]] || return 0
	WISPR_FLOW_INSTALL_ROOT="$root" "$script_dir/bin/wispr-flow" --stop
}

system_owned=false
user_owned=false
wrapper_owned /usr/local/bin/wispr-flow && system_owned=true
wrapper_owned "$user_bin" && user_owned=true

# Stop every owned installation before removing executable paths.
if $system_owned; then
	stop_install /opt/wispr-flow || die 'No se pudo detener la instalacion de sistema.'
fi
if $user_owned && [[ $user_root != /opt/wispr-flow ]]; then
	stop_install "$user_root" || die 'No se pudo detener la instalacion de usuario.'
fi

configurer="$script_dir/bin/wispr-flow-configure"
if [[ -x $configurer ]]; then
	if ! WISPR_FLOW_SKIP_HYPR_RELOAD=1 "$configurer" autostart off; then
		printf 'AVISO: no se pudo retirar el autostart gestionado.\n' >&2
		cleanup_failed=true
	fi
	if ! "$configurer" hyprland-rules off; then
		printf 'AVISO: no se pudieron retirar las reglas Hyprland gestionadas.\n' >&2
		cleanup_failed=true
	fi
else
	printf 'AVISO: falta %s; no se limpia la integracion Hyprland.\n' "$configurer" >&2
	cleanup_failed=true
fi

if $system_owned; then
	root_owned /opt/wispr-flow true \
		|| die '/opt/wispr-flow no pertenece de forma verificable a whsprflow-arch.'
	sudo rm -f /usr/local/bin/wispr-flow /usr/local/bin/wispr-flow-configure
	sudo rm -rf /opt/wispr-flow
fi

if $user_owned; then
	allow_legacy=true
	[[ -n ${WISPR_FLOW_INSTALL_ROOT:-} ]] && allow_legacy=false
	root_owned "$user_root" "$allow_legacy" \
		|| die "$user_root no pertenece de forma verificable a whsprflow-arch."
	rm -f "$user_bin" "$user_configurer"
	rm -rf "$user_root"
fi

rm -f "${XDG_DATA_HOME:-$HOME/.local/share}/applications/wispr-flow.desktop"
rm -f "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/scalable/apps/wispr-flow.svg"
command -v update-desktop-database >/dev/null 2>&1 \
	&& update-desktop-database "${XDG_DATA_HOME:-$HOME/.local/share}/applications"

if $purge; then
	rm -rf "${XDG_CONFIG_HOME:-$HOME/.config}/Wispr Flow"
	rm -rf "${XDG_CACHE_HOME:-$HOME/.cache}/whsprflow-arch"
	rm -rf "${XDG_CACHE_HOME:-$HOME/.cache}/wispr-flow"
fi

printf 'Wispr Flow desinstalado.\n'
printf 'Usa --purge para borrar tambien cuenta local, preferencias, logs y descargas.\n'
if $cleanup_failed; then
	exit 1
fi
