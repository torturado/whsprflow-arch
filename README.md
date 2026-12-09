# Wispr Flow en Arch Linux / Hyprland

> [!IMPORTANT]
> **Proyecto archivado.** Wispr publica su propia version de Wispr Flow para
> Linux (AppImage firmado, en vista previa), con integracion para Hyprland y
> Omarchy. Este repositorio ya no se mantiene ni publica releases. Para
> instalar la version oficial:
>
> ```bash
> curl -fsSL https://dl.wisprflow.com/linux-preview/install.sh | bash
> ```
>
> Si tienes instalada esta version, quitala antes con `./uninstall.sh` (sin
> `--purge`: la version oficial usa el mismo `~/.config/Wispr Flow/`, asi que
> conservas la sesion, las preferencias y el historial).

Este proyecto construye **Wispr Flow** para Linux a partir del paquete oficial de
Windows. No es una reimplementacion de Whisper ni usa Wine: conserva el cliente
Electron, el login, la cuenta y los servicios cloud de Wispr, y sustituye solo la
integracion Win32 por una capa Linux de codigo abierto.

Es un fork de [kukapu/whsprflow-arch](https://github.com/kukapu/whsprflow-arch).
Mantiene su instalador, su paquete AUR y su integracion con Hyprland, y cambia
la parte que interactua con el sistema:

- **Sin grupo `input` ni reglas udev.** Los atajos globales se registran en el
  portal `GlobalShortcuts` y como binds temporales de Hyprland; en X11, los
  atajos contextuales se observan con XRecord y llegan tambien a la ventana
  enfocada. En Hyprland, el atajo de pegar lo envia el propio compositor
  (`send_shortcut`); en otros compositores Wayland, el protocolo de teclado
  virtual (`wtype`). Ningun proceso necesita leer `/dev/input` ni escribir en
  `/dev/uinput`.
- **Indicador de dictado corregido en Hyprland.** Una regla de ventana aplicada
  en tiempo de ejecucion quita blur, sombra y borde, lo fija en todos los
  escritorios y lo coloca donde la app lo calcula. Cancelar y Detener responden
  en `input:follow_mouse=1` y `3` sin quitar el foco de teclado ni la seleccion
  del editor. En modo 1, Hyprland usa temporalmente el modo 3 mientras el
  puntero esta sobre uno de esos controles y restaura el modo 1 al salir. El
  cambio es solo en memoria; no escribe en tu configuracion. El helper restaura
  el modo 1 si el proceso principal se cierra de forma inesperada.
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

El resultado es un port comunitario, independiente de la version Linux oficial
de Wispr, y puede romperse con una futura actualizacion del servicio.

## Compatibilidad y progreso

Referencia: **Wispr Flow 1.6.1337**, revisada el **4 de noviembre de 2026**.
La tabla refleja el codigo integrado en `main`. Es un seguimiento manual de
funciones; no expresa un porcentaje de paridad con macOS o Windows.
El objetivo principal es Arch x86_64 con Hyprland; el pegado Wayland depende
del protocolo de teclado virtual y puede no funcionar en GNOME o KDE.

| Estado | Significado |
|---|---|
| ✅ Implementada | La integracion Linux esta en `main`; la columna de verificacion indica hasta donde se ha probado. |
| 🟡 Parcial | Hay soporte, con limitaciones conocidas o partes del flujo pendientes. |
| ⬜ Pendiente | Falta la integracion Linux o hay una limitacion de plataforma. |
| 🔎 Sin verificar | Se conserva la funcion del cliente oficial, sin una validacion especifica de extremo a extremo en Linux. |

### Dictado y escritorio

| Funcion | Estado | Verificacion y trabajo pendiente |
|---|---|---|
| Flow Hub, preferencias y datos locales | ✅ Implementada | CI arranca el cliente, comprueba ventanas, migraciones y cierre limpio. |
| Microfono y dictado | ✅ Implementada | Se conserva la ruta de audio y ASR de Wispr. CI no valida una transcripcion autenticada. |
| Atajo para iniciar y terminar el dictado | ✅ Implementada | [Issue #13](https://github.com/torturado/whsprflow-arch/issues/13): en Hyprland 0.57 anidado, con layout es y us, cada pulsación de Ctrl+Alt+Espacio produce una señal `Activated` del portal y sus `KeypressEvent` de pulsación y liberación en fd 3. XGrabKey en X11. En el escritorio (Hyprland 0.57, `input:follow_mouse=1`, layout us intl) y con una cuenta, el atajo inicia y termina un dictado cuya transcripción llega a Kitty. |
| Mantener pulsado para dictar (PTT) | ✅ Implementada | [Issue #13](https://github.com/torturado/whsprflow-arch/issues/13): soltando D→Alt→Ctrl, Ctrl→Alt→D y Alt→D→Ctrl, el cliente recibe las tres liberaciones y no queda ninguna tecla retenida en el compositor. Un pegado que llega con Ctrl+Alt aún pulsados entra como Ctrl+V y no dispara Ctrl+Alt+V. En el escritorio, con una cuenta y en los tres órdenes, la transcripción llega a una ventana GTK3 con `PasteOutcome` `true`, y al terminar no queda ninguna tecla retenida. |
| Pegado y resultado de insercion | ✅ Implementada | [Issue #13](https://github.com/torturado/whsprflow-arch/issues/13): ASCII, acentos, emoji, varias líneas y 10 000 caracteres llegan idénticos (sha256) con es y us a GTK3, GTK4, Qt6, Chromium, Helium, Zen, T3 Code y, por XWayland, a GTK3, Qt6, Chromium y Zen. En Wayland, `PasteOutcome` es `false` si ninguna app lee el portapapeles en el segundo siguiente al atajo, y el cliente muestra su aviso. XTest en X11, sin esa comprobación. |
| Pegado en terminales | ✅ Implementada | [Issue #13](https://github.com/torturado/whsprflow-arch/issues/13): Ctrl+Shift+V llega idéntico a Alacritty, Ghostty, Kitty, Foot, Ptyxis, Konsole, GNOME Console y tmux dentro de Foot. Konsole pide confirmación antes de pegar 10 000 caracteres. Un terminal cuyo atajo de pegar no es Ctrl+Shift+V recibe `^V` y `PasteOutcome` es `false`. |
| Sonidos de inicio y fin | ✅ Implementada | Eventos del helper comprobados con el cliente; respetan la preferencia de sonidos. |
| Indicador flotante de dictado | ✅ Implementada | [Issue #8](https://github.com/torturado/whsprflow-arch/issues/8): en Hyprland 0.56.2 anidado dentro de KWin virtual, los clics nativos llegan a Cancelar y Detener en `input:follow_mouse=1` y `3`. En modo 1, el proceso principal cambia temporalmente a modo 3 mientras el puntero está sobre un control y vuelve a modo 1 al salir, ocultar el indicador, recargar la configuración o cerrar Flow. Una preparación de recuperación que vence mantiene los clics en paso y se reintenta mientras el indicador siga visible. Un helper separado restaura el modo 1 si el proceso principal cae. La prueba conserva el foco de teclado, la selección y el widget enfocado del editor durante la pulsación y la liberación; `PasteText` llega a ese mismo editor inmediatamente después del clic. También comprueba el paso transparente de clics, los cambios en caliente 1↔3, el modo 2 sin captura, el cambio por hover entre dos apps, el ciclo de hide/show, la recarga y la recuperación tras cierre y caída. Usa un perfil desconectado y un fixture local; no valida una cuenta, una transcripción ni operaciones cloud. Otros modos y compositores no están verificados. |
| Ocultar la Flow Bar también al dictar | ✅ Implementada | Ajuste exclusivo de Linux. En Ajustes → System, con «Show Flow Bar at all times» desactivado, aparece «Hide while dictating»: durante el dictado, el procesado y Polish la barra queda en el mismo estado oculto que en reposo. Los sonidos y los atajos siguen funcionando. La barra vuelve a mostrarse ante un error y durante una reunión de Notetaker, porque lleva sus controles y la pregunta «¿La reunión sigue en curso?». La preferencia se guarda en el perfil local y no se sincroniza. En Xvfb, con el runtime construido y un perfil desechable: el interruptor guarda la preferencia desde el Hub y se conserva al reiniciar; con estados de dictado, de error y de reunión enviados al indicador, la barra queda con opacidad 0 al escuchar, procesar y en Polish, y se ve con un error y en una reunión. El inicio de sesión se simuló; no se verificó con una cuenta ni con un dictado real. |
| Cancelar con Esc y registrar el Undo de Polish desde otra app | ✅ Implementada | Esc cancela solo durante dictado activo o Polish/diff; Ctrl+Z llega a la ventana externa y el cliente marca solo el registro de Polish de la cuenta actual durante 40 s. El cliente oficial comprobó la cancelacion y el cambio del registro local con fixtures en X11; Ctrl+Z sintetico no genero eventos duplicados. Un portal D-Bus privado comprobo el reenvio de una activacion inactiva, la recursividad y la limpieza de binds. No se verifico una cuenta, una transcripcion/Polish cloud ni un compositor Wayland real; Flow no deshace texto arbitrario. |
| Tecla Fn como atajo | ⬜ Pendiente | El firmware suele ocultarla a Linux. Se sustituyen los valores iniciales por Ctrl+Alt; no hay soporte general de Fn. |

### Contexto y edicion

| Funcion | Estado | Verificacion y trabajo pendiente |
|---|---|---|
| Identidad de la app activa | ✅ Implementada | Hyprland y X11 aportan app, ventana y PID; se informa al iniciar el dictado. |
| Contexto del campo y posicion del cursor | ✅ Implementada | [Issue #9](https://github.com/torturado/whsprflow-arch/issues/9): matriz en Xvfb con el helper nativo. Caret, selección y texto correctos en Chromium (`input`, `textarea` y `contenteditable` con párrafos), VS Code, Zen/Firefox, GTK3, GTK4 y Qt6, también con el campo bajo 1200 mensajes. Contraseñas, campos de solo lectura, botones y terminales devuelven «sin contexto». Requiere `useAxContext` y que la app exponga AT-SPI; Chromium y Electron (T3 Code, VS Code) solo lo hacen con `ACCESSIBILITY_ENABLED=1` y `--force-renderer-accessibility` (ver [Accesibilidad de las apps](#accesibilidad-de-las-apps)). Si la app no está en el bus o no expone su contenido web, o si el bus no acepta conexiones, el log lo indica una vez por app. Detalle en [docs/helper-contract.md](docs/helper-contract.md#44-contexto-del-campo-por-aplicación). No se verificó con una cuenta ni en Wayland de extremo a extremo. |
| Lectura del texto seleccionado | 🟡 Parcial | AT-SPI, sin modificar el portapapeles. Se rechazan selecciones de mas de 10 000 caracteres. Chromium devuelve el texto real de una selección entre párrafos de un `contenteditable`; falta cobertura del modo selección en el resto de aplicaciones. |
| Polish y comandos sobre una seleccion | 🟡 Parcial | Lectura de seleccion y respuesta de pegado implementadas. Falta validar seleccion → transformacion → sustitucion con una cuenta. |
| URL y contexto de la pestaña del navegador | ✅ Implementada | AT-SPI obtiene la URL HTTP(S) del documento superior asociado a la pestaña seleccionada; Chromium en Xvfb valida pestañas, dos ventanas, foco en iframe/barra de direcciones y texto/selección; Zen valida iframe y el caso seguro → `data:` → seguro. El cliente 1.6.1297 acepta los tres mensajes. Requiere `useAxContext` y árbol accesible. |
| Contexto especializado de IDE | ✅ Implementada | VS Code real en Xvfb valida archivo activo, codigo enfocado, cambio de ventana/archivo y preferencia desactivada; el helper envia `CursorContextUpdate` por fd 3 y el cliente oficial 1.6.1297 lo acepta y extrae simbolos de codigo. Requiere `useAxContext` y accesibilidad de VS Code. |
| Aprender palabras a partir de correcciones | ✅ Implementada | Con `useAxContext` y `shouldAutoLearnWords` activos, AT-SPI sigue el tramo pegado y emite `UpdateEditedText` tras una corrección. Xvfb/Chromium comprueba el `pasteId`, el consumidor oficial del cliente y el historial local; con cualquiera de las preferencias desactivada no se emite. La app enfocada debe exponer su campo: en Electron 43 bajo Xvfb, sin `--force-renderer-accessibility` no se observa nada, y con `ACCESSIBILITY_ENABLED=1` y la opción el helper emite la corrección. También en editores enriquecidos como el de T3 Code, donde el texto llega a un párrafo dentro del campo. El log indica si la app no expone el campo o no informa del texto pegado. El cliente solo añade al diccionario las palabras que acepta su clasificador en la nube. No se verificó la incorporación al diccionario ni la sincronización con una cuenta autenticada. |

### Audio y reuniones

| Funcion | Estado | Verificacion y trabajo pendiente |
|---|---|---|
| Pausar musica al dictar y restaurarla | ✅ Implementada | MPRIS probado con reproductor privado, fallos transitorios y cambios manuales observados. Requiere un reproductor compatible. |
| Silenciar otras apps al dictar y restaurarlas | ✅ Implementada | PipeWire-Pulse privado probado; excluye Flow y streams con rol de comunicacion. |
| Notetaker iniciado manualmente | ✅ Implementada | Integrado mediante [PR #2](https://github.com/torturado/whsprflow-arch/pull/2), con CI y revision aprobados. Falta probar una reunion autenticada y su resultado en el servidor. |
| Captura del audio del sistema para reuniones | ✅ Implementada | PCM real comprobado en un servidor de audio privado y limpieza comprobada. Requiere `pactl`, `parec` y un monitor de salida predeterminada. |
| Detectar reuniones automaticamente | ⬜ Pendiente | Sin deteccion por navegador, llamada nativa o uso del microfono. |
| Detener Notetaker al terminar la llamada | ⬜ Pendiente | No hay seguimiento nativo del ciclo de vida de la llamada; usar el control manual. |
| Terminar Notetaker tras un silencio prolongado | ✅ Implementada | Con «terminar automáticamente» activado, tras 10 minutos sin habla transcrita Flow pregunta «¿La reunión sigue en curso?» y, si nadie responde en 30 s, termina la grabación. Si en toda la sesión no se transcribió habla, la descarta en vez de guardarla, salvo que tenga notas. En un evento de calendario sin enlace de videollamada (presencial) solo cuenta el micrófono, así que la música del equipo no mantiene viva una clase en silencio. Lógica comprobada con los métodos parcheados y relojes simulados; no se verificó con una cuenta ni con una reunión real. |
| Identificar hablantes mediante la app de reuniones | ⬜ Pendiente | Sin eventos nativos de hablante o fuente; no presupone el resultado de la diarizacion del servidor. |
| Publicar el aviso de consentimiento en el chat | ⬜ Pendiente | Sin integracion con el chat de la reunion. Las pantallas y puertas de consentimiento de Wispr se conservan. |
| Vincular y colocar ventanas de reuniones | ⬜ Pendiente | Sin integracion nativa con la ventana de Zoom, Meet o Teams. |
| Avisos nativos de codec y recuperacion de dispositivos | 🟡 Parcial | El renderer conserva sus eventos de dispositivos; faltan las notificaciones nativas de interrupcion y cambios Bluetooth. |

### Cliente oficial y servicios cloud

| Funcion | Estado | Verificacion y trabajo pendiente |
|---|---|---|
| Login, cuenta y suscripcion | 🔎 Sin verificar | Callback `wispr-flow:` integrado; falta repetir el flujo autenticado completo con esta version. |
| Historial y sincronizacion | 🔎 Sin verificar | Se conserva la implementacion oficial; falta validar lectura, escritura y sincronizacion con una cuenta. |
| Diccionario manual | 🔎 Sin verificar | Se conserva la interfaz oficial; falta comprobar que las palabras guardadas se aplican al dictado. |
| Idiomas y formato automatico del texto | 🔎 Sin verificar | Dependen del cliente y los servicios de Wispr; falta una comprobacion por funcion e idioma. |
| Extensiones nativas, paneles flotantes y dispositivos BLE | ⬜ Pendiente | Sin implementacion Linux; algunas son exclusivas de macOS y no forman parte de la paridad con Windows. |

**Siguiente validacion:** Polish sobre una seleccion y una reunion manual de
principio a fin. Las pruebas de
audio privado y el arranque de CI no verifican esos recorridos autenticados.

Al cambiar una funcion, actualizar su estado, la evidencia y el trabajo pendiente
en esta tabla, junto con la fecha y la version de referencia. El inventario tecnico
del protocolo y las limitaciones por toolkit estan en
[docs/helper-contract.md](docs/helper-contract.md); sus recuentos de mensajes no
equivalen a un porcentaje de funciones compatibles.

## Requisitos

- Arch Linux x86_64 actualizado.
- Hyprland >= 0.55 con configuracion Lua (`hyprland.lua`), como en Omarchy 4.
  Los atajos y la regla del indicador usan `hyprctl eval`.
- `xdg-desktop-portal-hyprland` funcionando en la sesion.
- Acceso a `sudo` solo para instalar paquetes de Arch y copiar la app en `/opt`.
- Conexion a Internet y unos 2.5 GB libres durante la construccion.
- Una cuenta de Wispr.

En X11 tambien funciona: los atajos normales usan `XGrabKey`, las combinaciones
contextuales se observan con XRecord y el pegado usa XTest. La ruta probada a
diario es Hyprland.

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

- instala las dependencias de Arch (incluidos `asar`, `wayland-protocols`, `wtype` y `wl-clipboard`);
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
conocido (Alacritty, Ghostty, Kitty, Foot, Ptyxis, Konsole, GNOME Console,
WezTerm, Warp...). Si tu terminal
pega con otro atajo, Flow no puede pegar en el y muestra su aviso de pegado
fallido.

En Wayland la transcripcion sustituye al contenido del portapapeles y se queda
alli; no se restaura lo que habia antes. Se ofrece solo como texto plano, asi
que el formato enriquecido de algunas transcripciones no llega a la app. Un
gestor de portapapeles guarda tambien cada transcripcion en su historial.

El perfil, la sesion y las preferencias se guardan en `~/.config/Wispr Flow/`.
No compartas ese directorio ni `~/.cache/wispr-flow/launcher.log`.

## Accesibilidad de las apps

El contexto del campo, Polish sobre una selección, la URL del navegador, el
contexto de IDE y el aprendizaje de palabras a partir de tus correcciones leen la
app enfocada por AT-SPI. Flow no activa la accesibilidad de otras apps ni cambia
ajustes globales; cada toolkit la expone de una forma:

| Apps | Qué necesitan |
|---|---|
| GTK3 y GTK4 | Nada. |
| Qt 6 | `QT_LINUX_ACCESSIBILITY_ALWAYS_ON=1` |
| Firefox y Zen | `GNOME_ACCESSIBILITY=1` |
| Chromium y apps Electron (T3 Code, VS Code, Slack, Discord, Obsidian, Signal, Helium…) | `ACCESSIBILITY_ENABLED=1` **y** `--force-renderer-accessibility`. VS Code también necesita `"editor.accessibilitySupport": "on"`. |

En Chromium y Electron hacen falta las dos cosas. La variable, o
`org.a11y.Status.IsEnabled` en la sesión, hace que la ventana aparezca en el bus
de accesibilidad. La opción expone el contenido web, donde están los campos de
texto. Cualquiera de las dos sola no basta, y la app solo las lee al arrancar.
La opción aumenta el uso de CPU y memoria en páginas o conversaciones largas, así
que conviene activarla solo en las apps donde dictas.

Para una app que abres desde el menú, copia su `.desktop` a
`~/.local/share/applications/` (si no está ya ahí) y cambia su línea `Exec`:

```ini
Exec=env ACCESSIBILITY_ENABLED=1 /ruta/a/T3-Code.AppImage --force-renderer-accessibility %U
```

Después cierra la app por completo y vuelve a abrirla. `wispr-flow --doctor`
comprueba el bus de accesibilidad y las preferencias `useAxContext` y
`shouldAutoLearnWords`. Cuando una app no expone el campo, `wispr-flow --logs`
lo indica con una línea `AT-SPI:` que nombra la app y lo que le falta.

## Comandos

```bash
wispr-flow --setup          # callback de login y reglas de Hyprland del usuario
wispr-flow --doctor         # diagnostico de la instalacion, la sesion y la accesibilidad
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
  el helper Linux con un canal IPC; y expone la vigencia nativa del registro de
  Polish para habilitar su accion Undo solo durante su ventana permitida.
  Cada ancla debe coincidir el numero exacto de veces o el script falla
  nombrando el parche y no escribe nada.
- `runtime/main.cjs` pasa a ser el punto de entrada y carga el bundle parcheado.
- `runtime/platform.cjs` implementa en el proceso principal el contrato del
  helper de Windows: atajos, pegado, informacion de la app activa, permisos y
  la integracion del indicador con Hyprland.
- `runtime/helper.cjs` mantiene el protocolo original del helper sobre
  stdin/fd 3 y reenvia cada peticion al proceso principal.
- `runtime/wayland-shortcuts.c` registra los atajos en el portal y los empareja
  con binds Lua de Hyprland; los binds contextuales no consumen la pulsacion.
- `runtime/wayland-clipboard.c` pone la transcripcion en el portapapeles con
  `ext-data-control-v1` y avisa cuando una app la lee, que es como se sabe si
  el pegado llego.
- `runtime/x11-input.c` consulta la ventana activa, pega, libera atajos y
  observa con XRecord las combinaciones contextuales sin capturar la entrada original.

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
compositor, y el pegado por el compositor o el protocolo de teclado virtual,
que solo escriben en la ventana con el foco. La app conserva el sandbox de Chromium en
las instalaciones del sistema; las instalaciones `--user` dependen de los user
namespaces del kernel.

## Limitaciones conocidas

- El control por raton del indicador se ha probado en Hyprland 0.56.2, en una
  sesion privada anidada dentro de KWin virtual. En modo 1, el proceso cambia
  temporalmente el valor en memoria a 3 mientras el puntero permanece sobre un
  control; vuelve a 1 al salir o cerrar el indicador. Un cambio observable a
  modo 2 durante esa anulacion se conserva. Si el usuario fija modo 3 mientras
  la anulacion ya tiene ese mismo valor, solo se distingue cuando Hyprland emite
  una recarga de configuracion; sin ese evento, el proceso no puede saber que el
  valor 3 paso a ser una preferencia del usuario y puede restaurar 1 al salir.
  Otros valores de `input:follow_mouse` y compositores Wayland no estan verificados.
- La musica se puede pausar desde Ajustes > Experimental o silenciar desde
  Ajustes > Sistema mientras dictas. Las llamadas identificadas con rol de
  comunicacion no se silencian y el audio se restaura al terminar el dictado.
- AT-SPI aporta el contexto y la seleccion del campo enfocado cuando la app lo
  expone; Chromium, Electron, Qt y Firefox necesitan que se active al iniciarlas
  (ver [Accesibilidad de las apps](#accesibilidad-de-las-apps)).
- Un segundo `at-spi-bus-launcher` con el mismo `XDG_RUNTIME_DIR`, por ejemplo
  el de una prueba con un D-Bus propio, sustituye el socket
  `$XDG_RUNTIME_DIR/at-spi/bus_N`. El bus del escritorio sigue en marcha pero
  deja de aceptar conexiones nuevas, y Flow pierde el contexto y el aprendizaje
  en todas las apps. `wispr-flow --doctor` lo detecta; se arregla con
  `systemctl --user restart at-spi-dbus-bus.service` y volviendo a abrir las apps.
- La URL del navegador tambien requiere `useAxContext` y que el navegador exponga
  AT-SPI. El helper vincula el documento con la pestaña seleccionada y exige que
  el documento este visible; el foco retenido por un documento oculto no puede
  seleccionarlo. Chromium se comprobo en Xvfb con cambio de pestañas y ventanas,
  foco en un iframe y en la barra de direcciones, y lectura de texto/seleccion.
  Zen se comprobo con foco en iframe y con una pestaña `data:` activa mientras
  la pestaña HTTP oculta conservaba un campo enfocado: la URL fue vacia, y al
  volver a la pestaña segura reaparecio la URL HTTP. Solo se devuelven URL
  HTTP(S); ante un arbol inaccesible, una app sin pestañas de navegador o un
  esquema distinto, el contexto queda vacio.
- El contexto de codigo requiere `useAxContext` y accesibilidad de VS Code activa
  con AT-SPI. La prueba de VS Code uso `editor.accessibilitySupport: on` y
  `--force-renderer-accessibility`.
  Solo se envia el archivo de la pestaña seleccionada que contiene el editor
  enfocado y hasta 6000 caracteres alrededor del cursor. No se envia ante una
  app o ventana distinta, pestañas ambiguas, campos privados o protegidos,
  metadatos de atributos excesivos, un arbol AT-SPI incompleto o un timeout.
  El foco de Quick Access no produjo contexto. Se verifico con VS Code en Xvfb;
  Cursor, VSCodium y la comprobacion
  Wayland conservan la ruta de soporte, pero no se probaron aqui.
- La ruta Hyprland comprueba PID y direccion de ventana antes y despues de leer
  AT-SPI. No se pudo verificar en una sesion Wayland aislada: Hyprland 0.56.2 con
  Aquamarine 0.15.1 fallo al crear el backend headless porque no habia un
  asignador DRM disponible (`Cannot open backend: no allocator available`). No
  se uso la sesion grafica activa.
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
  teclado virtual. Fuera de Hyprland, `wtype` sube su propio keymap para cada
  atajo: GTK3, las apps XWayland y algunos terminales ignoran ese Ctrl+V, y un
  modificador que el usuario mantiene pulsado se suma al atajo.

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
