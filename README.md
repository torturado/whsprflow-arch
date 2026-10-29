# Wispr Flow en Arch Linux / Hyprland

Este proyecto construye **Wispr Flow** para Linux a partir del paquete oficial de
Windows. No es una reimplementacion de Whisper ni usa Wine: conserva el cliente
Electron, el login, la cuenta y los servicios cloud de Wispr, y sustituye solo la
integracion Win32 por una capa Linux de codigo abierto.

Es un fork de [kukapu/whsprflow-arch](https://github.com/kukapu/whsprflow-arch).
Mantiene su instalador, su paquete AUR y su integracion con Hyprland, y cambia
la parte que interactua con el sistema:

- **Sin grupo `input` ni reglas udev.** Los atajos globales se registran en el
  portal `GlobalShortcuts` y como binds temporales de Hyprland; el pegado usa el
  protocolo de teclado virtual de Wayland (`wtype`) y `wl-copy`. Ningun proceso
  necesita leer `/dev/input` ni escribir en `/dev/uinput`.
- **Indicador de dictado corregido en Hyprland.** Una regla de ventana aplicada
  en tiempo de ejecucion quita blur, sombra y borde, lo fija en todos los
  escritorios, lo coloca donde la app lo calcula y deja pasar los clics a las
  ventanas de debajo. No modifica tu configuracion.
- **Escalado de texto de GNOME.** Chromium multiplicaba la escala de Wayland por
  `text-scaling-factor` y el compositor recortaba las ventanas. La app ignora ese
  factor solo en su proceso principal; el navegador que abre para el login
  conserva tus ajustes.
- **Parches independientes de la version.** `scripts/patch-bundle.py` se ancla en
  literales y en los nombres de exportacion deterministas de webpack, no en
  alias minificados, y localiza los modulos por lo que exportan.
- **Actualizacion automatica.** Un workflow diario detecta nuevas versiones de
  Wispr, construye y prueba el paquete y publica una release solo si todo pasa.

El repositorio no redistribuye el cliente propietario. Tanto `install.sh` como
el PKGBUILD lo descargan del CDN oficial de Wispr y exigen su SHA-256, fijado en
`sources.env`. Las releases tampoco lo contienen.

Wispr no publica ni soporta oficialmente una version Linux. El resultado es un
port comunitario y puede romperse con una futura actualizacion del servicio.

## Requisitos

- Arch Linux x86_64 actualizado.
- Hyprland >= 0.55 con configuracion Lua (`hyprland.lua`), como en Omarchy 4.
  Los atajos y la regla del indicador usan `hyprctl eval`.
- `xdg-desktop-portal-hyprland` funcionando en la sesion.
- Acceso a `sudo` solo para instalar paquetes de Arch y copiar la app en `/opt`.
- Conexion a Internet y unos 2.5 GB libres durante la construccion.
- Una cuenta de Wispr.

En X11 tambien funciona (atajos con `XGrabKey` y pegado con XTest), aunque la
ruta probada a diario es Hyprland.

## Instalacion desde el repositorio

```bash
git clone https://github.com/torturado/whsprflow-arch.git
cd whsprflow-arch
./tests/smoke.sh     # debe terminar con "Smoke tests OK"
./install.sh         # o ./install.sh --user para instalar en ~/.local/share
wispr-flow --setup
wispr-flow --doctor
```

No ejecutes el instalador ni la app con `sudo`; el script lo pide solo cuando
hace falta. El instalador:

- instala las dependencias de Arch (incluidos `asar`, `wtype` y `wl-clipboard`);
- descarga el cliente oficial, Electron y el modulo SQLite, y verifica sus SHA-256;
- aplica los parches Linux y compila los dos helpers nativos de `runtime/`;
- instala la app en `/opt/wispr-flow` y el comando `/usr/local/bin/wispr-flow`;
- registra `wispr-flow.desktop` y el callback de login `wispr-flow:`;
- en Hyprland, instala reglas reversibles para que Flow Hub sea flotante y centrado.

Las descargas verificadas quedan en `~/.cache/whsprflow-arch`.

### Si vienes de kukapu/whsprflow-arch

Desinstala primero esa version desde su repositorio con `./uninstall.sh` (sin
`--purge`). Es la que retira su regla udev y, si la anadio, tu pertenencia al
grupo `input`; este fork ya no la necesita. Tu cuenta y preferencias en
`~/.config/Wispr Flow/` se conservan.

## Paquete AUR

Cada release adjunta el `PKGBUILD`, el `.SRCINFO` y un archivo con todos los
ficheros del paquete. Los scripts de soporte son fuentes locales del paquete con
su SHA-256, asi que lo que se construye es exactamente lo que probo CI:

```bash
tar -xzf whsprflow-arch-aur-*.tar.gz
cd whsprflow-arch
makepkg -si
wispr-flow --setup
```

El paquete se llama `whsprflow-arch`, se instala en `/opt/whsprflow-arch` y entra
en conflicto con cualquier otro que provea `wispr-flow`. Todavia no esta
publicado en el AUR.

## Primer inicio

1. Abre Wispr Flow desde el menu o con `wispr-flow`.
2. Inicia sesion: el navegador vuelve a la app mediante el enlace `wispr-flow:`.
3. Acepta los atajos globales si el portal te lo pide.
4. Pon el foco en un campo de texto y dicta.

| Atajo inicial | Accion |
|---|---|
| Ctrl + Alt + Espacio | Empezar o terminar el dictado |
| Ctrl + Alt + D | Mantener pulsado para dictar |
| Ctrl + Alt + V | Pegar la ultima transcripcion |
| Ctrl + Alt + C | Copiar la ultima transcripcion |

Puedes cambiarlos en los ajustes de la app. Un atajo necesita al menos una tecla
que no sea modificadora: los binds del compositor no admiten combinaciones como
`Ctrl+Shift` solas, y la app avisa si encuentra una. Si un atajo ya esta ocupado
en Hyprland, se omite y tambien se avisa.

Al pegar se usa `Ctrl+V`, o `Ctrl+Shift+V` si la ventana activa es un terminal
conocido (Alacritty, Ghostty, Kitty, Foot, WezTerm, Warp...). En Wayland la
transcripcion queda en el portapapeles.

El perfil, la sesion y las preferencias se guardan en `~/.config/Wispr Flow/`.
No compartas ese directorio ni `~/.cache/wispr-flow/launcher.log`.

## Comandos

```bash
wispr-flow --setup          # callback de login y reglas de Hyprland del usuario
wispr-flow --doctor         # diagnostico de la instalacion y de la sesion
wispr-flow --show           # trae Flow Hub al workspace actual
wispr-flow --hide           # envia Flow Hub a special:wispr-flow
wispr-flow --background     # inicia y deja Flow listo sin Hub visible
wispr-flow --status         # procesos principal y helper
wispr-flow --stop           # cierre limpio de esta instalacion
wispr-flow --autostart on|off|status
wispr-flow --hyprland-rules on|off
wispr-flow --logs
```

`WISPR_FLOW_BACKEND=wayland|x11` fuerza el backend y `WISPR_DISABLE_GPU=1`
desactiva la aceleracion grafica. `--stop` identifica los procesos por la ruta
exacta de su ejecutable; no usa `pkill` por nombre.

## Como funciona

- `scripts/patch-bundle.py` adapta el bundle principal: ventana Hub opaca, con
  marco y enfocable; datos en el directorio de usuario de Electron; callbacks de
  login por `argv`; omite la comprobacion de macOS "mover a Aplicaciones"; lanza
  el helper Linux con un canal IPC; y exporta lo que necesita la capa Linux.
  Cada ancla debe coincidir el numero exacto de veces o el script falla
  nombrando el parche y no escribe nada.
- `runtime/main.cjs` pasa a ser el punto de entrada y carga el bundle parcheado.
- `runtime/platform.cjs` implementa en el proceso principal el contrato del
  helper de Windows: atajos, pegado, informacion de la app activa, permisos y
  la integracion del indicador con Hyprland.
- `runtime/helper.cjs` mantiene el protocolo original del helper sobre
  stdin/fd 3 y reenvia cada peticion al proceso principal.
- `runtime/wayland-shortcuts.c` registra los atajos en el portal y los empareja
  con binds Lua de Hyprland que emiten pulsacion y liberacion.
- `runtime/x11-input.c` cubre X11: ventana activa, liberacion de atajos y pegado.

`docs/helper-contract.md` inventaria el contrato IPC del helper y compara su
cobertura con otros ports.

## Actualizacion automatica

`.github/workflows/update.yml` se ejecuta a diario:

1. `scripts/update-sources.py` lee el feed oficial de Wispr, descarga el NUPKG,
   lo verifica contra el SHA-1 y el tamano publicados, calcula su SHA-256 y lee
   la version de Electron del ejecutable de Windows para usar la misma. Si Wispr
   republica una version con otro contenido, la vuelve a fijar y sube `pkgrel`.
2. `scripts/aur-package.py sync` actualiza el PKGBUILD y `.SRCINFO`.
3. `scripts/ci-build.sh` construye el paquete con `makepkg` en un contenedor
   Arch limpio y ejecuta su `check()`, `namcap` (cualquier error bloquea, salvo
   los binarios bajo `/opt`) y `tests/runtime-smoke.sh`, que arranca la app sin
   pantalla y comprueba helper, ventanas, atajos, todas las migraciones de la
   base de datos y el cierre limpio.
4. Solo si todo pasa, y solo en `main`: commit, etiqueta `v<version>-<pkgrel>`
   y release.

El cliente de Wispr no es codigo de confianza, asi que el job que lo construye
y lo arranca tiene un token de solo lectura y no publica nada. Fija los pines
antes de ejecutar nada y solo pasa esos valores; un segundo job parte de un
checkout limpio, los valida y publica con los scripts del repositorio. Si una
publicacion se queda a medias, la siguiente ejecucion la completa.

Si algo falla, abre o actualiza una issue con la etiqueta `update-failure` y no
publica nada; la siguiente ejecucion correcta en `main` la cierra. `ci.yml`
repite los pasos 2 y 3 en cada push y pull request.

## Seguridad

El helper no necesita permisos especiales: los atajos pasan por el portal y el
compositor, y el pegado por el protocolo de teclado virtual, que solo permite
escribir en la ventana con el foco. La app conserva el sandbox de Chromium en
las instalaciones del sistema; las instalaciones `--user` dependen de los user
namespaces del kernel.

## Limitaciones conocidas

- El indicador de dictado no admite clics en Wayland: deja pasar el raton para
  no bloquear el centro de la pantalla.
- La musica se puede pausar desde Ajustes > Experimental o silenciar desde
  Ajustes > Sistema mientras dictas. Las llamadas identificadas con rol de
  comunicacion no se silencian y el audio se restaura al terminar el dictado.
- AT-SPI aporta el contexto y la seleccion del campo enfocado cuando la app lo
  expone; Chromium y Electron pueden requerir accesibilidad activada por proceso.
- El flujo manual de Notetaker puede capturar el microfono y el audio de salida
  del sistema mediante el monitor de PipeWire-Pulse/PulseAudio. Requiere que la
  sesion tenga una salida predeterminada con su fuente `.monitor`, y los paquetes
  `pactl` y `parec`. El audio pasa por el grafo existente de Wispr; las puertas de
  cuenta, empresa, permisos y consentimiento siguen vigentes.
- Linux no ofrece la deteccion nativa de reuniones por navegador/microfono, el
  auto-stop ligado a la llamada, la atribucion de hablantes por aplicacion ni la
  integracion de consentimiento con el chat de la reunion. Usa el flujo manual
  de Notetaker y sigue el aviso de consentimiento de Wispr. Consulta
  `docs/helper-contract.md`.
- En GNOME o KDE el pegado puede no funcionar, porque dependen del protocolo de
  teclado virtual.

## Desinstalar

```bash
./uninstall.sh
./uninstall.sh --purge  # tambien borra sesion local, preferencias y cache
```

## Fuentes

- Cliente oficial: <https://dl.wisprflow.com/wispr-flow/win32/x64/RELEASES>
- Proyecto original: <https://github.com/kukapu/whsprflow-arch>
- Port Linux de referencia: <https://github.com/wispr-flow-linux/wispr-flow-linux>
- Modulo SQLite: <https://github.com/wispr-flow-linux/native-modules>
