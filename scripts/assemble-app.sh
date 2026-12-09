#!/usr/bin/env bash

set -Eeuo pipefail
IFS=$'\n\t'

script_dir="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

usage() {
	cat <<'EOF'
Uso: assemble-app.sh --version VERSION --nupkg FILE --electron-zip FILE \
  --sqlite FILE --output-dir DIR [--asar-bin COMMAND]

Ensamblado aislado, sin descargas ni instalacion del sistema.

  --version VERSION     Version esperada dentro de app.asar.
  --nupkg FILE          NUPKG oficial de Wispr Flow.
  --electron-zip FILE   ZIP oficial de Electron para Linux x86_64.
  --sqlite FILE         Modulo node_sqlite3 Linux x86_64.
  --output-dir DIR      Runtime directo de salida; no debe existir.
  --asar-bin COMMAND    Ejecutable asar (por defecto: asar).
  -h, --help            Muestra esta ayuda.
EOF
}

die() {
	printf 'ERROR: %s\n' "$*" >&2
	exit 1
}

usage_error() {
	printf 'ERROR: %s\n' "$*" >&2
	usage >&2
	exit 2
}

info() {
	printf '\n==> %s\n' "$*"
}

set_once() {
	local name="$1" value="$2"
	[[ -z ${!name} ]] || usage_error "$3 se indico mas de una vez."
	[[ -n $value ]] || usage_error "$3 necesita un valor."
	printf -v "$name" '%s' "$value"
}

version=''
nupkg=''
electron_zip=''
sqlite_bin=''
output_dir=''
asar_bin='asar'
asar_seen=false

while (($#)); do
	case "$1" in
		--version|--nupkg|--electron-zip|--sqlite|--output-dir|--asar-bin)
			(($# >= 2)) || usage_error "$1 necesita un valor."
			flag="$1"
			value="$2"
			case "$flag" in
				--version) set_once version "$value" "$flag" ;;
				--nupkg) set_once nupkg "$value" "$flag" ;;
				--electron-zip) set_once electron_zip "$value" "$flag" ;;
				--sqlite) set_once sqlite_bin "$value" "$flag" ;;
				--output-dir) set_once output_dir "$value" "$flag" ;;
				--asar-bin)
					$asar_seen && usage_error "$flag se indico mas de una vez."
					[[ -n $value ]] || usage_error "$flag necesita un valor."
					asar_bin="$value"
					asar_seen=true
					;;
			esac
			shift 2
			;;
		-h|--help)
			usage
			exit 0
			;;
		*) usage_error "Opcion desconocida: $1" ;;
	esac
done

[[ -n $version ]] || usage_error 'Falta --version.'
[[ -n $nupkg ]] || usage_error 'Falta --nupkg.'
[[ -n $electron_zip ]] || usage_error 'Falta --electron-zip.'
[[ -n $sqlite_bin ]] || usage_error 'Falta --sqlite.'
[[ -n $output_dir ]] || usage_error 'Falta --output-dir.'

[[ $version =~ ^[0-9]+([.][0-9]+)*([+-][0-9A-Za-z.-]+)?$ ]] \
	|| die "Version invalida: $version"

output_dir="$(realpath -m -- "$output_dir")"
[[ $output_dir == /* && $output_dir != / ]] || die "Directorio de salida inseguro: $output_dir"
[[ ! -e $output_dir && ! -L $output_dir ]] || die "El directorio de salida ya existe: $output_dir"
output_parent="$(dirname -- "$output_dir")"
[[ -d $output_parent && -w $output_parent ]] \
	|| die "El padre del directorio de salida no existe o no es escribible: $output_parent"

for cmd in cc file grep install node od pkg-config python3 realpath tr unzip wayland-scanner; do
	command -v "$cmd" >/dev/null 2>&1 || die "Falta la dependencia de build '$cmd'."
done
asar_cmd="$(command -v "$asar_bin" 2>/dev/null)" \
	|| die "No se encontro el ejecutable asar: $asar_bin"
[[ -x $asar_cmd ]] || die "El ejecutable asar no se puede ejecutar: $asar_cmd"
asar_cmd="$(realpath -e -- "$asar_cmd")"

canonical_file() {
	local path="$1" label="$2"
	[[ -f $path && -r $path ]] || die "$label no es un archivo legible: $path"
	realpath -e -- "$path"
}

nupkg="$(canonical_file "$nupkg" 'El NUPKG')"
electron_zip="$(canonical_file "$electron_zip" 'El ZIP de Electron')"
sqlite_bin="$(canonical_file "$sqlite_bin" 'El modulo SQLite')"
for support_file in main.cjs platform.cjs helper.cjs meeting-audio.cjs helper-launcher \
	x11-input.c wayland-shortcuts.c wayland-clipboard.c atspi-text.c media.cjs; do
	[[ -f $script_dir/runtime/$support_file ]] \
		|| die "Falta runtime/$support_file."
done
[[ -f $script_dir/scripts/patch-bundle.py ]] || die 'Falta scripts/patch-bundle.py.'

unzip -tq "$nupkg" >/dev/null || die 'El NUPKG no es un ZIP valido.'
unzip -tq "$electron_zip" >/dev/null || die 'El artefacto de Electron no es un ZIP valido.'
grep -q 'ELF 64-bit.*x86-64' < <(file "$sqlite_bin") \
	|| die 'El modulo SQLite no es un ELF Linux x86_64.'

work_dir="$(mktemp -d "$output_parent/.assemble-app.XXXXXX")"
cleanup() {
	rm -rf -- "$work_dir"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' HUP TERM

# Keep every subprocess away from the invoking user's real home and caches.
mkdir -p "$work_dir/home" "$work_dir/config" "$work_dir/cache" \
	"$work_dir/nupkg" "$work_dir/app" "$work_dir/runtime"
export HOME="$work_dir/home"
export XDG_CONFIG_HOME="$work_dir/config"
export XDG_CACHE_HOME="$work_dir/cache"

"$asar_cmd" --version >/dev/null \
	|| die "No se pudo ejecutar asar: $asar_cmd"

info 'Extrayendo el cliente oficial y Electron Linux'
unzip -q "$nupkg" -d "$work_dir/nupkg"
unzip -q "$electron_zip" -d "$work_dir/runtime"

resources_src="$work_dir/nupkg/lib/net45/resources"
[[ -f $resources_src/app.asar ]] || die 'El NUPKG no contiene resources/app.asar.'
for resource_dir in assets migrations; do
	[[ -d $resources_src/$resource_dir ]] \
		|| die "El NUPKG no contiene resources/$resource_dir."
done
for electron_file in electron chrome-sandbox icudtl.dat resources.pak version; do
	[[ -f $work_dir/runtime/$electron_file ]] \
		|| die "El ZIP de Electron no contiene $electron_file."
done

info 'Desempaquetando y adaptando el cliente a Linux'
"$asar_cmd" extract "$resources_src/app.asar" "$work_dir/app"

[[ -f $work_dir/app/package.json ]] || die 'app.asar no contiene package.json.'
actual_version="$(node -e 'process.stdout.write(require(process.argv[1]).version)' \
	"$work_dir/app/package.json")"
[[ $actual_version == "$version" ]] \
	|| die "Version inesperada dentro de app.asar: $actual_version"

main_bundle="$work_dir/app/.webpack/main/index.js"
[[ -f $main_bundle ]] || die 'app.asar no contiene el bundle principal esperado.'
python3 "$script_dir/scripts/patch-bundle.py" --app-dir "$work_dir/app" "$main_bundle"

# The Linux layer becomes the entry point and loads the patched bundle.
install -m 0644 "$script_dir/runtime/main.cjs" "$work_dir/app/linux-main.cjs"
install -m 0644 "$script_dir/runtime/platform.cjs" "$work_dir/app/linux-platform.cjs"
# shellcheck disable=SC2016 # JavaScript source, expanded by Node.
node -e '
	const fs = require("node:fs");
	const file = process.argv[1];
	const metadata = JSON.parse(fs.readFileSync(file, "utf8"));
	metadata.main = "linux-main.cjs";
	fs.writeFileSync(file, `${JSON.stringify(metadata, null, 2)}\n`);
' "$work_dir/app/package.json"

native_dir="$work_dir/app/.webpack/main/native_modules/build/Release"
mkdir -p "$native_dir"
install -m 0755 "$sqlite_bin" "$native_dir/node_sqlite3.node"
[[ $(od -An -N4 -tx1 "$native_dir/node_sqlite3.node" | tr -d ' \n') == 7f454c46 ]] \
	|| die 'El modulo SQLite no conserva la cabecera ELF esperada.'
rm -f "$work_dir/app/.webpack/main/native_modules/lib"/crypt32-*.node

for script in "$main_bundle" "$work_dir/app/linux-main.cjs" \
	"$work_dir/app/linux-platform.cjs" "$script_dir/runtime/media.cjs" \
	"$script_dir/runtime/meeting-audio.cjs" \
	"$work_dir/app/.webpack/renderer/hub/preload.js"; do
	node --check "$script"
done
for renderer in "$work_dir"/app/.webpack/renderer/*/index.js; do
	[[ -f $renderer ]] && node --check "$renderer"
done

resources_dst="$work_dir/runtime/resources"
rm -f "$resources_dst/default_app.asar"
cp -a "$resources_src/assets" "$resources_dst/assets"
cp -a "$resources_src/migrations" "$resources_dst/migrations"
for extra in ax-inspect-lib.mjs ax-inspect-server.mjs ax-inspect.mjs; do
	[[ -f $resources_src/$extra ]] && cp "$resources_src/$extra" "$resources_dst/$extra"
done

"$asar_cmd" pack "$work_dir/app" "$resources_dst/app.asar" --unpack '*.node'
"$asar_cmd" list "$resources_dst/app.asar" > "$work_dir/asar-files.txt"
grep -qx '/linux-main.cjs' "$work_dir/asar-files.txt" \
	|| die 'El ASAR final no contiene la capa Linux.'
if grep -q 'crypt32-' "$work_dir/asar-files.txt"; then
	die 'El ASAR final todavia referencia modulos crypt32 exclusivos de Windows.'
fi

info 'Compilando los helpers nativos Linux'
install -m 0644 "$script_dir/runtime/helper.cjs" "$resources_dst/linux-helper.cjs"
install -m 0644 "$script_dir/runtime/media.cjs" "$resources_dst/linux-media.cjs"
install -m 0644 "$script_dir/runtime/meeting-audio.cjs" \
	"$resources_dst/linux-meeting-audio.cjs"
install -m 0755 "$script_dir/runtime/helper-launcher" "$resources_dst/linux-helper-launcher"
mkdir -p "$resources_dst/bin"
cc -O2 -Wall -Wextra -Werror "$script_dir/runtime/x11-input.c" \
	-o "$resources_dst/bin/linux-x11-input" -lX11 -lXtst
IFS=' ' read -ra gio_flags <<< "$(pkg-config --cflags --libs gio-2.0)"
cc -O2 -Wall -Wextra -Werror "$script_dir/runtime/wayland-shortcuts.c" \
	-o "$resources_dst/bin/linux-wayland-shortcuts" "${gio_flags[@]}"
data_control_xml="$(pkg-config --variable=pkgdatadir wayland-protocols)/staging/ext-data-control/ext-data-control-v1.xml"
[[ -r $data_control_xml ]] || die 'Falta ext-data-control-v1.xml; instala wayland-protocols.'
wayland-scanner client-header "$data_control_xml" "$work_dir/ext-data-control-v1-client-protocol.h"
wayland-scanner private-code "$data_control_xml" "$work_dir/ext-data-control-v1-protocol.c"
IFS=' ' read -ra wayland_flags <<< "$(pkg-config --cflags --libs wayland-client)"
cc -O2 -Wall -Wextra -Werror -I"$work_dir" "$script_dir/runtime/wayland-clipboard.c" \
	"$work_dir/ext-data-control-v1-protocol.c" \
	-o "$resources_dst/bin/linux-wayland-clipboard" "${wayland_flags[@]}"
IFS=' ' read -ra atspi_flags <<< "$(pkg-config --cflags --libs atspi-2 gobject-2.0 x11)"
cc -O2 -Wall -Wextra -Werror "$script_dir/runtime/atspi-text.c" \
	-o "$resources_dst/bin/linux-atspi-text" "${atspi_flags[@]}"

mv "$work_dir/runtime/electron" "$work_dir/runtime/wispr-flow"
chmod 0755 "$work_dir/runtime/wispr-flow"
printf '%s\n' "$version" > "$work_dir/runtime/app-version"

info 'Verificando el runtime ensamblado'
for runtime_file in \
	"$work_dir/runtime/wispr-flow" \
	"$work_dir/runtime/chrome-sandbox" \
	"$resources_dst/app.asar" \
	"$resources_dst/app.asar.unpacked/.webpack/main/native_modules/build/Release/node_sqlite3.node" \
	"$resources_dst/linux-helper.cjs" \
	"$resources_dst/linux-media.cjs" \
	"$resources_dst/linux-meeting-audio.cjs" \
	"$resources_dst/linux-helper-launcher" \
	"$resources_dst/bin/linux-x11-input" \
	"$resources_dst/bin/linux-wayland-shortcuts" \
	"$resources_dst/bin/linux-wayland-clipboard" \
	"$resources_dst/bin/linux-atspi-text" \
	"$work_dir/runtime/app-version"
do
	[[ -f $runtime_file ]] || die "El runtime final esta incompleto: $runtime_file"
done
[[ -x $work_dir/runtime/wispr-flow ]] || die 'El binario Electron final no es ejecutable.'
[[ ! -e $work_dir/runtime/electron ]] || die 'El binario Electron no fue renombrado.'
[[ $(< "$work_dir/runtime/app-version") == "$version" ]] || die 'app-version es incorrecto.'
cmp -s "$sqlite_bin" \
	"$resources_dst/app.asar.unpacked/.webpack/main/native_modules/build/Release/node_sqlite3.node" \
	|| die 'El SQLite final no coincide con el input verificado.'

# The work directory is on the output filesystem, so this final rename publishes
# the already-verified runtime atomically and leaves no partial output on error.
mv -- "$work_dir/runtime" "$output_dir"
printf '\nRuntime ensamblado: %s\n' "$output_dir"
