# Contrato IPC app ↔ helper nativo (Wispr Flow 1.6.1264)

Las filas `UpdateFeatureFlags`, `StartAllIntervals`/`StopAllIntervals`,
`ClipboardChanged`, `GetActiveAppInfo`, `GetAppInfo`, `DictationStart`,
`AppInfoUpdate` y `UpdateEditedText` se revalidaron contra Wispr Flow 1.6.1297
el 29 de octubre de 2026. El resto del inventario mantiene la referencia
indicada en cada sección.

Inventario del contrato entre el proceso principal de Electron de Wispr Flow
1.6.1264 y su helper nativo (en Windows, `Release/Wispr Flow Helper.exe`, .NET),
junto con su grado de cobertura en tres helpers de Linux:

- **A**: el helper de este fork, con lógica en `runtime/platform.cjs` dentro del
  proceso principal y el puente de framing en `runtime/helper.cjs`. El ensamblado
  los instala como `linux-platform.cjs` y `resources/linux-helper.cjs`.
- **B**: [`wispr-flow-linux/helper`](https://github.com/wispr-flow-linux/helper)
  (Rust) @ `fa93fcf31d9ee7a9591a8dce1852f815d1b0dec5`.
- **kukapu (referencia histórica)**: `kukapu/whsprflow-arch` @
  `3feadbdeea975cfd232d03212f9c0d709e51998f` usa B (con
  `patches/helper/terminal-paste.patch` y `patches/helper/uinput.rs`) y los parches
  de bundle del port @ `6fb43cd809f8319a9e05da4b4e7a2d3264c126ab`. **Esos parches
  apuntan a 1.6.957, no a 1.6.1264** (ver §4.3). Este fork ya no usa esos parches
  ni el helper B: incluye A y su propio `scripts/patch-bundle.py`.

Todo lo que no se ha leído directamente en el código está marcado como
**(inferido)**.

---

## 1. Método

### 1.1 Fuentes y obtención reproducible

El bundle y los binarios se inspeccionan como datos de sólo lectura; no se ejecutan.
Para reconstruir las fuentes desde una máquina nueva, elige un directorio de trabajo
`WORK` y descarga el NUPKG oficial. `RELEASES` publica el SHA-1 y el tamaño de cada
archivo:

```sh
set -euo pipefail
WORK="$(mktemp -d)"
VERSION=1.6.1264
BASE=https://dl.wisprflow.com/wispr-flow/win32/x64
NUPKG="WisprFlow-${VERSION}-full.nupkg"
mkdir -p "$WORK/nupkg"
curl -fL "$BASE/RELEASES" -o "$WORK/RELEASES"
MATCH=$(awk -v name="$NUPKG" '$2 == name { print; count++ } END { if (count != 1) exit 1 }' "$WORK/RELEASES")
read -r EXPECTED_SHA1 RELEASE_FILENAME EXPECTED_SIZE <<<"$MATCH"
test "$RELEASE_FILENAME" = "$NUPKG"
curl -fL "$BASE/$NUPKG" -o "$WORK/$NUPKG"
test "$(wc -c < "$WORK/$NUPKG")" -eq "$EXPECTED_SIZE"
(cd "$WORK" && printf '%s  %s\n' "$EXPECTED_SHA1" "$NUPKG" | sha1sum -c -)
unzip -q "$WORK/$NUPKG" 'lib/net45/resources/app.asar' 'lib/net45/resources/Release/Wispr Flow Helper.exe' -d "$WORK/nupkg"
npx --yes @electron/asar@4.3.1 extract "$WORK/nupkg/lib/net45/resources/app.asar" "$WORK/pristine"
```

Obtén también las revisiones de referencia:

```sh
git clone https://github.com/wispr-flow-linux/helper.git "$WORK/helper"
git -C "$WORK/helper" checkout --detach fa93fcf31d9ee7a9591a8dce1852f815d1b0dec5
git clone https://github.com/kukapu/whsprflow-arch.git "$WORK/kukapu"
git -C "$WORK/kukapu" checkout --detach 3feadbdeea975cfd232d03212f9c0d709e51998f
git clone https://github.com/wispr-flow-linux/wispr-flow-linux.git "$WORK/port"
git -C "$WORK/port" checkout --detach 6fb43cd809f8319a9e05da4b4e7a2d3264c126ab
```

| Fuente | Ruta reproducible |
|---|---|
| Bundle principal 1.6.1264 | `$WORK/pristine/.webpack/main/index.js` |
| Renderer hub 1.6.1264 | `$WORK/pristine/.webpack/renderer/hub/index.js` |
| Helper de Windows 1.6.1264 (PE32+ .NET; sólo se extraen cadenas) | `$WORK/nupkg/lib/net45/resources/Release/Wispr Flow Helper.exe` |
| Helper A (fuente de este repositorio) | `runtime/platform.cjs`, `runtime/helper.cjs` |
| Helper B | `$WORK/helper/src` |
| Kukapu y parches del port que usaba | `$WORK/kukapu` y `$WORK/port` |

Las citas al bundle usan **anclas literales** (subcadenas que se pueden buscar con
`grep -F`), no offsets, porque los offsets cambian entre versiones.

### 1.2 Contrato de transporte (leído del bundle)

- La app escribe en `stdin` del helper; el helper responde por el **fd 3**.
- Framing: `JSON.stringify(msg, null, 2)`, escape `+`→`+1` y luego `|`→`+2`, delimitador
  `|` (ancla: `escapeMessage(e){return e.replaceAll(Ke,`). La app no envía mensajes de
  más de 100 000 caracteres (`e.length>1e5`).
- Sobres: `{HelperAPIRequest:{uuid,<Tipo>:{payload}|true}}` y
  `{HelperAPIResponse:{uuid,<Tipo>:…}}`. En ambos sentidos se usa
  `HelperAPIRequest` para *iniciar* un intercambio; el helper también emite
  `HelperAPIRequest` (eventos) y la app los responde con `{uuid,ACK:true}`.
- **Validación estricta.** Todo mensaje entrante pasa por el conversor quicktype
  (`static toHelperAPI(e){return W(JSON.parse(e),G("HelperAPI"),P)}`). Los
  objetos son `additional:!1`, así que **una clave desconocida, un tipo incorrecto
  o un valor fuera de un enum invalida el mensaje entero**; la app lo registra como
  `Failed to parse HelperAPI message` y lo descarta. Si era una respuesta, la
  petición queda pendiente hasta su timeout. En los eventos
  `PlayDictationStartSound` y `PlayDictationStopSound` el cuerpo debe ser el booleano
  literal `true`; `{payload:true}` no cumple el esquema.
- Cliente de peticiones (`async function y(e,t,n,r)` en el módulo `26181`): cada
  wrapper declara un extractor (`e=>e.TextBoxInfo?.payload`) y un valor por defecto.
  Si la respuesta no contiene el campo esperado (p. ej. un `ACK` genérico), se usa el
  default (`missing_response`); si hay error o timeout se usa el default, salvo con
  `propagateError`.
- Timeout por defecto **3000 ms** (`static defaultRequestTimeoutMs=3e3`).
- Keepalive: si pasan 2 s sin ninguna respuesta del helper, la app envía `IsReady`;
  a los 15 s sin respuestas mata y relanza el helper
  (`KEEPALIVE_PING_THRESHOLD_MS=2e3`, `KEEPALIVE_RELAUNCH_THRESHOLD_MS=15e3`).
- `HelperAPIError.payload.type` es un enum con un único valor: `"SOME_ERROR_TYPES"`
  (`HelperAPIErrorType:["SOME_ERROR_TYPES"]`). `params.code="NO_HANDLER_REGISTERED"`
  es el código que usa el helper de Windows para tipos desconocidos.
- Los mensajes helper→app sin handler en la app se registran como
  `No handler found for request type` y **no reciben respuesta**.

### 1.3 Extracción reproducible

Guarda los dos scripts siguientes **fuera** del directorio del bundle y ejecútalos
con `python3 -I` (sólo leen texto; no evalúan nada del bundle).

`inventory.py`: tipos del esquema, mapa de handlers y sitios de envío.

```python
# Usage: python3 -I inventory.py <.webpack/main/index.js>
import re,sys
s=open(sys.argv[1],encoding='utf-8').read()
def props(name):
    i=s.find(name+':Q([');j=i+len(name)+4;d=1;k=j
    while d:
        d+={'[':1,']':-1}.get(s[k],0);k+=1
    return [m for m in re.findall(r'\{json:"([^"]+)"',s[j:k-1]) if m not in('uuid','sentryTrace','sentryBaggage')]
req=props('HelperAPIRequest'); resp=props('HelperAPIResponse')
a=s.find('=new Map([["TextBoxInfo"'); b=s.find(']]);',a)
handled=re.findall(r'\["([A-Z][A-Za-z]*)",(?:async )?e=>',s[a:b])
m=s.find('"use strict";n.r(t),n.d(t,{activateRunningApp:'); me=s.find('},48399(e,t,n){',m)
mod=s[m:me]
sent={}
for t in re.findall(r'sendHelperRequest\)\("([A-Za-z]+)"',s): sent.setdefault(t,set()).add('sendHelperRequest')
for t in re.findall(r'\by\("([A-Za-z]+)"',mod): sent.setdefault(t,set()).add('wrapper y()')
for t in re.findall(r'\bue\("([A-Za-z]+)"',mod): sent.setdefault(t,set()).add('wrapper ue()')
for t in re.findall(r'sendRequest(?:Async)?\(\{uuid:crypto\.randomUUID\(\),([A-Za-z]+):',s): sent.setdefault(t,set()).add('sendRequestAsync literal')
for t in re.findall(r'\{uuid:crypto\.randomUUID\(\),([A-Za-z]+):!0\}',mod): sent.setdefault(t,set()).add('sendRequest literal')
print('schema HelperAPIRequest types:',len(req)); print('schema HelperAPIResponse types:',len(resp))
print('handler map (helper->app):',len(handled)); print('app->helper sent:',len(sent))
for t in sorted(sent): print('  SENT',t,sorted(sent[t]))
print('schema request types neither sent nor handled:',[t for t in req if t not in sent and t not in handled])
print('handled:',handled)
```

En otra versión hay que revisar dos anclas: el nombre del módulo de wrappers
(`activateRunningApp:` como primera exportación) y el módulo que le sigue
(`48399(e,t,n){`). Comprobaciones complementarias:

```sh
MAIN="$WORK/pristine/.webpack/main/index.js"
grep -o 'sendHelperRequest)("[A-Za-z]*"' "$MAIN" | sort | uniq -c        # 18 tipos / 45 sitios
grep -o 'sendHelperRequest)([^"][^,)]\{0,40\}' "$MAIN"              # debe salir vacío (no hay envíos con tipo dinámico)
grep -ob '\["[A-Z][A-Za-z]*",\(async \)?e=>' "$MAIN"                 # entradas del mapa de handlers
grep -o 'HelperAPIErrorType:\[[^]]*\]' "$MAIN"
# Contexto de un sitio (300 caracteres antes y 150 después):
python3 -I -c 'import re,sys;s=open(sys.argv[1]).read();[print(s[m.start()-300:m.end()+150],"\n---") for m in re.finditer(sys.argv[2],s)]' "$MAIN" 'sendHelperRequest\)\("DictationStart"' 
```

Helper de Windows (sólo cadenas; no se ejecuta):

```sh
HELPER_WIN="$WORK/nupkg/lib/net45/resources/Release/Wispr Flow Helper.exe"
strings -a -n 6 "$HELPER_WIN"  > "$WORK/helper-ascii.txt"     # nombres de métodos/tipos .NET
strings -a -el -n 6 "$HELPER_WIN" > "$WORK/helper-utf16.txt"  # literales (logs)
python3 -I -c 'import re,sys;s=open(sys.argv[1],encoding="latin1").read();print("\n".join(sorted(set(re.findall(r"Send[A-Z][A-Za-z]*?Request",s)))))' "$WORK/helper-ascii.txt" # 26 emisores helper->app explícitos
python3 -I -c 'import re,sys;s=open(sys.argv[1],encoding="latin1").read();print("\n".join(sorted(set(re.findall(r"[A-Za-z]*?Handler",s)))))' "$WORK/helper-ascii.txt" # handlers app->helper
grep -n 'Playing dictation start sound' "$WORK/helper-utf16.txt"
```

`schema_validate.py`: parsea el literal `const V={…}` del esquema (análisis de
texto puro) y valida mensajes de ejemplo con las mismas reglas que `W()` (enums
estrictos y rechazo de claves adicionales). Se usó para validar las formas de los
mensajes que emiten A y B (§2.3).

```python
# Usage: python3 -I schema_validate.py <index.js> <cases.json>   |   ... <index.js> --dump <TypeName>...
import json,re,sys
src=open(sys.argv[1],encoding='utf-8').read()
start=src.find('const V={HelperAPI:Q(')+len('const V=')
class P:
    def __init__(s,t,i): s.t=t; s.i=i
    def ws(s):
        while s.t[s.i] in ' \n\t': s.i+=1
    def peek(s,x): s.ws(); return s.t.startswith(x,s.i)
    def eat(s,x):
        s.ws()
        if not s.t.startswith(x,s.i): raise SyntaxError(f'expected {x!r} at {s.i}')
        s.i+=len(x)
    def ident(s):
        s.ws(); m=re.compile(r'[A-Za-z_$][\w$]*').match(s.t,s.i); s.i=m.end(); return m.group(0)
    def string(s):
        s.ws(); m=re.compile(r'"((?:[^"\\]|\\.)*)"').match(s.t,s.i); s.i=m.end(); return json.loads('"'+m.group(1)+'"')
    def value(s):
        s.ws(); t=s.t
        if t.startswith('void 0',s.i): s.i+=6; return ('undef',)
        if t.startswith('!0',s.i): s.i+=2; return ('lit',True)
        if t.startswith('!1',s.i): s.i+=2; return ('lit',False)
        if t[s.i]=='"': return ('lit',s.string())
        if t[s.i]=='[':
            s.eat('['); out=[]
            while not s.peek(']'):
                out.append(s.value())
                if s.peek(','): s.eat(',')
            s.eat(']'); return ('arr',out)
        if t[s.i]=='{':
            s.eat('{'); out={}
            while not s.peek('}'):
                k=s.ident(); s.eat(':'); out[k]=s.value()
                if s.peek(','): s.eat(',')
            s.eat('}'); return ('obj',out)
        m=re.compile(r'-?\d+(?:\.\d+)?(?:e\d+)?').match(t,s.i)
        if m: s.i=m.end(); return ('lit',float(m.group(0)))
        name=s.ident()
        if name=='null': return ('lit',None)
        if name=='Date': return ('date',)
        s.eat('('); args=[]
        while not s.peek(')'):
            args.append(s.value())
            if s.peek(','): s.eat(',')
        s.eat(')'); return ('call',name,args)
V=P(src,start).value()[1]
def conv(v):
    k=v[0]
    if k=='call':
        n,a=v[1],v[2]
        if n=='G': return {'ref':a[0][1]}
        if n=='j': return {'union':[conv(x) for x in a]}
        if n=='U': return {'array':conv(a[0])}
        if n=='Q': return {'props':{pp[1]['json'][1]:conv(pp[1]['typ']) for pp in a[0][1]},'additional':conv(a[1])}
        if n=='H': return {'props':{},'additional':conv(a[0])}
        raise ValueError(n)
    return {'undef':'UNDEF','lit':v[-1],'date':'DATE'}.get(k) if k!='arr' else {'enum':[x[1] for x in v[1]]}
S={name:conv(t) for name,t in V.items()}
UND=object()
def jt(x): return 'undefined' if x is UND else 'boolean' if isinstance(x,bool) else 'number' if isinstance(x,(int,float)) else 'string' if isinstance(x,str) else 'object'
def check(val,typ,path):
    while isinstance(typ,dict) and 'ref' in typ: typ=S[typ['ref']]
    if typ=='any' or typ=='DATE': return []
    if typ is None: return [] if val is None else [f'{path}: expected null']
    if typ is False: return [f'{path}: unexpected key']
    if typ=='UNDEF': return [] if val is UND else [f'{path}: expected undefined']
    if isinstance(typ,dict) and 'enum' in typ: return [] if val in typ['enum'] else [f'{path}: {val!r} not in enum']
    if isinstance(typ,dict) and 'union' in typ:
        return [] if any(not check(val,m,path) for m in typ['union']) else [f'{path}: no union member matches']
    if isinstance(typ,dict) and 'array' in typ:
        return [f'{path}: expected array'] if not isinstance(val,list) else [e for i,x in enumerate(val) for e in check(x,typ['array'],f'{path}[{i}]')]
    if isinstance(typ,dict) and 'props' in typ:
        if not isinstance(val,dict): return [f'{path}: expected object']
        errs=[e for k,t in typ['props'].items() for e in check(val.get(k,UND),t,f'{path}.{k}')]
        return errs+[e for k in val if k not in typ['props'] for e in check(val[k],typ['additional'],f'{path}.{k}')]
    return [] if jt(val)==jt(typ) else [f'{path}: expected {jt(typ)} got {jt(val)}']
if sys.argv[2]=='--dump':
    for n in sys.argv[3:]: print(n,json.dumps(S[n]))
else:
    for name,msg in json.load(open(sys.argv[2])).items():
        e=check(msg,{'ref':'HelperAPI'},'$'); print('OK  ' if not e else 'FAIL',name,e[:3])
```

### 1.4 Resultados globales

| Medida | Valor |
|---|---|
| Claves de `HelperAPIRequest` en el esquema (sin `uuid`/`sentryTrace`/`sentryBaggage`) | 104 |
| Claves de `HelperAPIResponse` (sin `uuid`) | 29 |
| Tipos app→helper que **la app envía de verdad** | **53** |
| Entradas del mapa de handlers helper→app (`Fe=new Map([...])`) | **48** (reproducido con `inventory.py`; lista completa en §3) |
| Tipos del esquema ni enviados ni manejados | 3: `FireHaptic`, `StoreFocusedAppAndElement`, `FocusStoredAppAndElement` (heredados; la app no envía los dos últimos; el helper de Windows conserva handlers con esos nombres y `FireHapticHandler`) |

Puertas de plataforma en el main: `tD` = macOS y `H8` = Windows. Evidencia:
`platform:d.H8?"windows":d.tD?"macos":"unknown"` y `r.tD?"Command":"Control"`. En Linux ambas son falsas y muchas ramas, como
`"darwin"!==t&&"win32"!==t` → `return null`, ni siquiera envían la petición. La
columna «¿Linux?» de §2 refleja esas puertas en el bundle **sin parchear**. Los
parches `mac-gates.sh` y `linux-renderer-treat-as-windows.sh` del port fijado para la
versión histórica de kukapu pueden cambiar algunas puertas (inferido); este fork
actual usa `scripts/patch-bundle.py`.

### 1.5 Lectura del helper de Windows (referencia de paridad)

- Emisores explícitos helper→app (`Send…Request`): 26 tipos. AppInfoUpdate
  (también vía `SendAppChangeNotificationRequest`), AppContextUpdate,
  AudioCodecChanged, ConsentChatMessageOutcome, CursorContextUpdate,
  DictatedTextVerification, GetDictatedTextPosition, HardwareInfoUpdate,
  HolderClickObserved, IsMediaPlayingUpdate, KeypressEvent, MeetingSpeakerChange,
  MeetingSpeakerSourceReport, MeetingWindowBindReport, MicrophoneHoldersChanged,
  NativeCallSnapshotCompleted, PasteAnalytics, PasteBlocked, PasteOutcome,
  **PlayDictationStartSound**, **PlayDictationStopSound**, TabStripRowChanged,
  TeamsMeetingAudioChanged, TextBoxInfo (`SendTextboxInfoRequest`), UpdateEditedText.
- **Sonidos de dictado.** En 1.6.1264 la app sólo los reproduce cuando el helper
  envía `PlayDictationStartSound`/`PlayDictationStopSound`. Son las únicas
  apariciones de `Y6.PlayDictationSt*Sound` en el main, y el hub los reproduce con
  `cy.playDictationStartSound()` si `enableSounds`. El helper de Windows contiene los
  métodos `DictationStartHandler`, `PlayDictationStartAndMute`,
  `UnmuteAndPlayDictationStop` (con `WaitForCodec` y `ProceedWithSound`),
  `MuteAllAppSessions`, `UnmuteAllAppSessions` e `IsMuteAudioEnabled`, y las cadenas
  `"Playing dictation start sound and silencing media"`, `"Waiting for codec to
  stabilize"` y `"Failed to read prefs when checking if mute audio is enabled"`.
  **(inferido de los nombres de símbolo)**: al recibir `DictationStart`, el helper de
  Windows emite `PlayDictationStartSound` y silencia las sesiones de audio de otras
  apps si la preferencia `shouldMuteAudio` está activa (por defecto `c.H8`, es decir,
  activa en Windows). Al recibir `DictationStop` (que la app también envía al
  descartar el dictado), espera a que el códec Bluetooth se estabilice, restaura el
  audio y emite `PlayDictationStopSound`. No se dispara al pulsar el atajo, sino con
  `DictationStart`/`DictationStop`.
- Handlers con nombre para 37 de los 53 tipos enviados (lista en la columna «Win» de
  §2). Sin handler con nombre: BLE, paneles web flotantes, Focus Mode,
  `SetAccessibilityGuidance`, `GetSystemSettingsWindowBounds`, `SetAccessibilityTreeCapture`,
  `SetInputEventCapture`, `GetSlackHuddleState`, estado y permiso de audio del sistema,
  `DisableGranolaVoiceTyping`, `SetMicrophoneHoldersMonitor` y `SetTabStripMonitor`.
  Las dos últimas tienen tipos de payload en el modelo, así que quizá las atiende otra
  ruta (inferido). El resto **se trata como funcionalidad solo de macOS (inferido)** y
  no cuenta como hueco frente a Windows.

---

## 2. Peticiones app → helper (53)

Leyenda de estados: **impl** = implementado; **stub** = responde datos fijos,
«unsupported» o un `ACK` sin hacer el trabajo (si la app esperaba un tipo concreto,
acaba usando su default); **ausente** = sin handler (A responde `HelperAPIError`, y
la app usa el default o registra el fallo).

- **A**: `runtime/platform.cjs`; las peticiones se despachan en el `switch` de
  `handle()`. Los tipos no listados caen en `default` y lanzan un error; el listener
  `wispr-linux-helper-created` lo convierte en
  `HelperAPIError{type:"SOME_ERROR_TYPES"}`. Esa respuesta es válida y la app falla
  rápido.
- **B**: `src/main.rs`, con `handle_request` en :134–293. Los tipos no listados caen
  en `other => ACK` (:289–292).
- **kukapu histórico** = B @ `fa93fcf31d9ee7a9591a8dce1852f815d1b0dec5` (`scripts/build-helper.sh:5`) más
  `terminal-paste.patch`, que en `PasteText` usa Ctrl+Shift+V en terminales bajo
  Hyprland, y `uinput.rs`, que ya no restaura los modificadores físicos.

En el esquema 1.6.1297, `AppInfo` requiere `appName`, `bundleId` y `url`;
`ActiveAppInfo` requiere esos mismos campos y permite `windowTitle`; el payload de
`AppInfoUpdate` requiere los tres primeros y permite `windowTitle`. La implementación
Linux envía esos campos y conserva el `ACK` de `DictationStart`.

| Tipo | Dónde lo envía la app (ancla) → funcionalidad | Respuesta esperada → default si falta / timeout | ¿Linux? | Win | A | B (= kukapu histórico salvo nota) |
|---|---|---|---|---|---|---|
| IsReady | `checkIfHelperServiceIsReady` en el arranque (1 s y luego 10 s); keepalive cada 2 s de silencio | `ACK` (+`HelperLaunchTiming`, `TapState` opcionales) → `{ready:false}`; sin respuestas durante 15 s, relanzamiento | sí | sí | impl: `handle()`, caso `IsReady` | impl :147 |
| UpdateShortcuts | 7 sitios: cambios de atajos, arranque (`sendHelperRequest)("UpdateShortcuts")`) | fire-and-forget | sí | sí | impl: `configureShortcuts()` registra atajos portal/Hyprland/X11 | stub (ACK; B captura todas las teclas por evdev/XInput2 y no lo necesita) |
| UpdateFeatureFlags | `updateHelperFeatureFlags` (arranque y cambio de flags) | fire-and-forget | sí | sí | impl: `handle()` activa FlowFetch solo si `payload.featureFlags["flow-fetch"].enabled === true`; inicia el sondeo si los intervalos están activos | stub |
| StartAccessibilityServices | arranque y login (`ei.RA.helper.ready?((0,bi.sendHelperRequest)("StartAccessibilityServices")`) | fire-and-forget | sí | sí | stub: caso `StartAccessibilityServices` | stub :238 |
| StartAllIntervals / StopAllIntervals | `startHelperIntervalsRequest` / `stopHelperIntervalsRequest` (estado activo o suspendido del sistema) | `ACK` → `false`; 10 s | sí | sí | impl: la transición a activo crea un timer y toma el portapapeles actual como baseline; un inicio duplicado no crea otro timer. Stop limpia el timer y el baseline | stub (ACK) |
| HelperAppShutdown | `sendHelperShutdownRequest` (salida) | `ACK` | sí | sí | impl: caso `HelperAppShutdown` | impl :279 |
| CheckStaleKeys | servicio de teclado: limpieza de teclas «pegadas» (`CheckStaleKeys:{payload:{keycodes:e}}},500)`) | `StaleKeysResponse`; 500 ms; si falla, se conservan las teclas | sí | sí | impl: caso `CheckStaleKeys` (set `pressed`) | impl :260 (EVIOCGKEY/QueryKeymap) |
| DictationStart | inicio de dictado (`sendHelperRequest)("DictationStart",{includeOffscreen`) | fire-and-forget. **En Windows dispara el sonido de inicio, el silencio de medios y el push `TextBoxInfo`** | sí | sí | impl: caso `DictationStart` emite `AppInfoUpdate` con app, bundle y URL accesible, `TextBoxInfo`, sonido si está habilitado y refresco de medios | stub (ACK) |
| RecordingStarted | renderer confirma que el micro está activo (`sendHelperRequest)("RecordingStarted")`) | fire-and-forget | sí | sí | stub: caso `RecordingStarted` | stub |
| DictationStop | fin (`Ue(I._W.Stopping)…sendHelperRequest)("DictationStop")`) y descarte (`currentTranscriptionTask.abort()),(0,G.sendHelperRequest)("DictationStop")`) | fire-and-forget. **En Windows: restaurar audio y sonido de fin (inferido)** | sí | sí | impl: caso `DictationStop` restaura medios y emite el sonido si está habilitado | stub |
| PasteText | `pasteTextAndRelaunchHelperIfNeeded` (12 sitios: dictado, Polish, extensiones) | cualquier respuesta; con `propagateError`, un fallo solo se registra en el log. **La app espera además un evento `PasteOutcome`** (§3) | sí | sí | impl: caso `PasteText`; `paste()` emite `PasteOutcome`. En Hyprland el atajo de pegar se envía con `hl.dsp.send_shortcut`; en Wayland, `success` indica si alguna app leyó el portapapeles después del atajo (§4.1, punto 3) | impl :161, **sin `PasteOutcome`**. kukapu histórico: Ctrl+Shift+V en terminales Hyprland |
| CancelPaste | cancelar el pegado con renderizado diferido del portapapeles (`[CancelPaste] Sending CancelPaste`) | fire-and-forget | sí | sí | stub: caso `CancelPaste` (A no usa renderizado diferido) | stub |
| SimulateKeyPress | 13 sitios: Enter tras pegar («press enter», stacked messages, anillo BLE, EnterRebind), ↑/← para mover el cursor tras pegar, Backspace (Polish en Slack), Ctrl+Z, Ctrl+A y Ctrl+Shift+Home (Polish), y reenvío desde el renderer | fire-and-forget | sí | sí | impl: caso `SimulateKeyPress` (`simulateKey()`: `send_shortcut` en Hyprland, wtype en otros compositores Wayland, XTest en X11) | impl :172 (uinput/XTEST) |
| GetActiveAppInfo | 12 sitios: lista de bloqueo al iniciar y al pegar (`Deny-list start gate`, `Deny-list paste gate`), snooze de la burbuja, reuniones | `ActiveAppInfo` → `{appName:"unknown",bundleId:"",url:""}`; `windowTitle` opcional; **300 ms** | sí | sí | impl: caso `GetActiveAppInfo`; `url` viene de AT-SPI si `useAxContext` está activo y la pestaña es accesible | impl :189 (X11 `_NET_*`, KWin, extensión GNOME o AT-SPI; `url:""`) |
| GetAppInfo | extensiones `getAppInfo`, post-onboarding (`(0,G.getAppInfo)().then(e=>{const t=e.bundleId`) | `AppInfo` → `appName`, `bundleId` y `url` | sí | sí | impl: caso `GetAppInfo`; `url` viene de AT-SPI si `useAxContext` está activo y la pestaña es accesible | impl :193 |
| GetTextBoxInfo | extensiones `pasteText` (**si `couldNotGetTextBoxInfo\|\|!isEditable`, no se pega y se muestra la notificación de «void dictation»**), extensiones `getTextBoxInfo`, Polish (texto corto, editable) | `TextBoxInfo` → `{accessibilityIsFunctioning,couldNotGetTextBoxInfo,isEditable,contents,beforeText,afterText,selectedText}` | sí | sí | impl: AT-SPI, condicionado por `prefs.user.useAxContext` | stub (ACK → default) |
| GetSelectedTextViaCopy | Polish/comandos sobre la selección (`getSelectedTextViaCopy)(l.Zd.Slack)`) y búsqueda por voz con la selección (`No selected text, trying to get it via copy`) | `SelectedTextViaCopy` → `{afterText,beforeText,contents,selectedText}`; request `copyMode` opcional (`"slack"`) | sí | sí | impl: selección AT-SPI de la app enfocada; sin copy-probe | impl :217 (AT-SPI `atspi_sel.rs`, sin copy-probe) |
| SetFocusChangeDetectorState | sólo cuando una extensión se suscribe a cambios de campo (`subscribeTextBoxChange`) | fire-and-forget | sí (sólo con extensiones) | sí | ausente | impl :244 (activa la emisión de `AppInfoUpdate`) |
| GetDeviceInfo | analítica (fabricante y modelo) tras cada (re)lanzamiento del helper | `DeviceInfo` → `{status:"pending"}`; hasta 6 sondeos y luego `error` | sí | sí | stub: caso `GetDeviceInfo` (`status:"missing"`, sin datos del equipo; el cliente deja de sondear) | stub (ACK → 6 sondeos → error) |
| GetHardwareInfo | promo de ratón (`connectedMice`), log de dispositivos de audio; clamshell sólo en macOS | `HardwareInfo` → `{isClamshellMode:false,hasAppleFnKey:true}` | sí | sí | stub: caso `GetHardwareInfo` | stub (ACK → default `hasAppleFnKey:true`, que sólo se lee en macOS) |
| GetMicrophoneHolders | telemetría ante `NotReadableError` del micrófono (todas las plataformas); detección de reuniones (sólo darwin/win32) | `MicrophoneHolders` → `{holders:[],deviceInUse:false,detectionMethod:"unsupported"}` | parcial (sólo telemetría) | sí | stub: caso `GetMicrophoneHolders` | stub (ACK → default) |
| SetMicrophoneHoldersMonitor | detección automática de reuniones (`"darwin"!==process.platform&&"win32"!==process.platform\|\|null===u`) | `MicrophoneHoldersMonitorStatus` → `{subscribed:false,supported:false}` | no | ¿? | stub: caso `SetMicrophoneHoldersMonitor` | stub |
| GetMicrophonePrivacyStatus | sólo Windows (`lr.H8&&(0,bi.getMicrophonePrivacyStatus)`) | default «habilitado» | no | sí | impl: caso `GetMicrophonePrivacyStatus` | stub |
| GetAccessibilityStatus | sólo macOS (`"darwin"===e&&!await…getAccessibilityStatus`, `m.tD?await…`) | default `false` | no | sí | impl: caso `GetAccessibilityStatus` | impl :230 (`true`) |
| RequestAccessibilityPermission | flujo de permisos (rama `m.tD`) y acción de notificación `EnableAccessibility` | fire-and-forget | raro | sí | impl: caso `RequestAccessibilityPermission` (vuelve a registrar atajos) | stub :238 |
| GetSystemAudioStatus / RequestSystemAudioPermission | permisos de audio del sistema, sólo `process_tap` (macOS ≥ 14) | default `{authorized:false}` | no | no | stub: caso `GetSystemAudioStatus` / ausente: `RequestSystemAudioPermission` | stub / stub |
| GetRunningApps | reuniones (`focusOrOpenConference`, SplitScreen) y renderer (`w.tD?…getRunningApps()`) | `RunningApps.apps` → `[]` | no (puertas darwin/win32) | sí | ausente | impl :201 |
| ActivateRunningApp | reuniones: traer la app de la reunión al frente | `ACK` → `false` | no (inferido) | sí | ausente | stub (**el ACK se lee como éxito**) |
| PositionBrowserWindow | grabadora de reuniones en pantalla dividida | `BrowserWindowPositioned` → `{browserAnchored:false,retryable:true}` | no (inferido) | sí | ausente | stub |
| GetMeetingTabScan / SetTabStripMonitor / BrowserLeaveProof | detección de reuniones en pestañas del navegador | defaults «unsupported»; 1 s / 3 s / 400 ms | no (puertas darwin/win32) | sí / ¿? / sí | ausente | stub |
| GetConferenceEndState (incluye `controlConferenceWindowMonitor`) | detección del fin de una reunión | `ConferenceEndState` → `unsupported`; 1,5 s | no (mayoría de puertas darwin/win32) | sí | ausente | stub |
| GetNativeCallSnapshot / SetNativeDropWitness | llamadas nativas (Zoom/Teams) | defaults «unsupported» | no | sí | ausente | stub |
| StartSpeakerPolling / StopSpeakerPolling | nombres de los hablantes en una reunión | fire-and-forget | no (puertas darwin/win32) | sí | ausente | stub |
| PostConsentChatMessage / CancelConsentChatMessage | publicar el aviso de consentimiento en el chat de la reunión | fire-and-forget | no (inferido) | sí | ausente | stub |
| GetSlackHuddleState | huddles de Slack (`if("darwin"!==process.platform)return e`) | — | no | no | ausente | stub |
| SetAccessibilityGuidance / GetSystemSettingsWindowBounds | guía de permisos de accesibilidad en macOS (inferido) | `ACK`→`false` / `null` | no (inferido) | no | ausente | stub |
| SetAccessibilityTreeCapture / SetInputEventCapture | extensiones (`if("darwin"!==process.platform)return`) | fire-and-forget | no | no | ausente | stub |
| Show/HideFloatingWebPanel, EvaluateFloatingWebPanelJS | «dynamic island» de las extensiones | fire-and-forget | sí, si hay extensiones (sin puerta visible) | no (solo macOS, inferido) | ausente | stub |
| SetFocusMode | atajo `ToggleFocusMode` y preferencias (`focusModeEnabled`) | fire-and-forget | sí (sin puerta visible) | no (solo macOS, inferido) | ausente | stub |
| BleStartPairing / BleSetPairedDevice | anillo BLE (flag `ble-mic-ring`) | `ACK` → `false`; 35 s / 3 s | sí, si hay flag | no | ausente | stub (**el ACK se lee como «emparejado iniciado»**) |
| DisableGranolaVoiceTyping | conflicto con la tecla Fn de Granola (`xs.tD?await…`) | — | no | no | ausente | stub |

Fuera del inventario de 53 peticiones de la app, `handle()` todavía tiene el caso
`GetTapState`, que no existe en el esquema, y un ACK para `AudioCodecChanged`, que es
un tipo helper→app. A no implementa `StoreFocusedAppAndElement` ni
`FocusStoredAppAndElement`; la app 1.6.1264 nunca envía esas peticiones.

### 2.1 Recuento app→helper (53 tipos)

| Helper | impl | stub | ausente |
|---|---|---|---|
| A | 18 (incluye dos parciales) | 8 | 27 |
| B | 11 | 42 (todo `ACK`) | 0 |
| kukapu histórico (B parcheado) | 11 | 42 | 0 |
| Windows (referencia, handler con nombre) | 37 | — | 16 sin handler con nombre (en su mayoría solo macOS, inferido) |

- **A impl**: IsReady, UpdateShortcuts, CheckStaleKeys, DictationStart (parcial),
  DictationStop (parcial: medios y sonido), PasteText, SimulateKeyPress, GetActiveAppInfo,
  GetAppInfo, GetTextBoxInfo, GetSelectedTextViaCopy,
  GetMicrophonePrivacyStatus, GetAccessibilityStatus, RequestAccessibilityPermission
  y HelperAppShutdown; UpdateFeatureFlags, StartAllIntervals y StopAllIntervals
  controlan el monitor de FlowFetch.
- **A stub**: StartAccessibilityServices, RecordingStarted, CancelPaste, GetDeviceInfo,
  GetHardwareInfo, GetMicrophoneHolders, SetMicrophoneHoldersMonitor y
  GetSystemAudioStatus.
- **B impl**: IsReady, PasteText, SimulateKeyPress, GetActiveAppInfo, GetAppInfo,
  GetRunningApps, GetSelectedTextViaCopy, GetAccessibilityStatus,
  SetFocusChangeDetectorState, CheckStaleKeys y HelperAppShutdown.

### 2.2 Relevancia real en Linux sin parchear

De los 53 tipos, los que el bundle sin parchear puede enviar en Linux son unos 29:
las filas con «¿Linux?» = sí, parcial o raro. Varios dependen de extensiones, flags o
errores del micrófono. Los demás quedan bloqueados por las puertas `darwin`/`win32`
(en parte inferido). Por eso que A responda con error a 27 tipos apenas se nota en
el uso real: las excepciones visibles son `SetFocusMode`, los paneles flotantes de
las extensiones y el BLE (estos tres últimos son solo de macOS también en Windows).

### 2.3 Validación de formas contra el esquema (`schema_validate.py`)

Se validaron todas las respuestas y eventos que emiten A y B:

- **A**: todos válidos, `HelperAPIError{type:"SOME_ERROR_TYPES"}` y los eventos de
  sonido con cuerpo booleano `true` incluidos. El objeto `{payload:true}` no es válido
  para esos eventos.
- Las respuestas `TextBoxInfo` y `SelectedTextViaCopy`, el evento `TextBoxInfo` y las
  variantes de request de `GetSelectedTextViaCopy` con y sin `copyMode` pasaron
  `schema_validate.py` contra los bundles 1.6.1209 y 1.6.1297.
- **B**: todos válidos **excepto `HelperAPIError`**. `proto.rs:152–157` emite
  `"type": ""`, que no pertenece al enum `HelperAPIErrorType`, y la app descarta el
  mensaje. Consecuencia: cuando B falla un `PasteText`, un `SimulateKeyPress` o un
  `GetActiveAppInfo`, la petición no falla rápido, sino que agota su timeout (3 s,
  o 300 ms en el caso de `GetActiveAppInfo`).
- Los `KeypressEvent` de B incluyen `inputType:"keyboard"`, que es válido (campo
  opcional).

---

## 3. Mensajes helper → app (mapa de handlers, 48)

Todos los handlers responden `{uuid,ACK:true}` salvo `GetDictatedTextPosition`, que
devuelve `DictatedTextPosition{beforeText,afterText}`. «Win» indica si el helper de
Windows tiene un `Send<Tipo>Request` explícito (**sí**), sólo el tipo en su modelo
(**modelo**) o nada (**no**).

| # | Tipo | Qué hace la app (comportamiento visible) | Win | A | B | kukapu histórico |
|---|---|---|---|---|---|---|
| 1 | TextBoxInfo | Fija `textboxContents` del dictado en curso: before, after, selected, contents y editable. **Se envía al ASR como `before_text`/`after_text`/`selected_text`**; también decide los espacios en los bordes, la firma de email y la corrección de la afinidad del caret, y se retransmite a las extensiones | sí | impl: push tras `AppInfoUpdate` en `DictationStart`, con contexto AT-SPI del campo enfocado y editable | ausente | ausente |
| 2 | KeypressEvent | Alimenta el servicio de teclado: PTT, manos libres, todos los atajos y el grabador de atajos | sí | impl: `emitKeys()` para atajos registrados y combinaciones contextuales activas, más listener `before-input-event` de `install()` durante grabación/tecla pulsada | impl `capture/mod.rs:82–95` (todas las teclas por evdev/XInput2) | = B |
| 3 | AppInfoUpdate | App, bundle y URL en primer plano. **Es la única fuente de `appName`/`appBundleID` del dictado** (`M.appName=""` en el reset); determina `appType` (estilo por tipo de app, formato Email/Slack, contexto IDE) y lo propaga al hub, al status y a gRPC `updateAppInfo` | sí | impl: `handle()`, caso `DictationStart`, con URL AT-SPI cuando `useAxContext` está activo | impl condicionado: `atspi_app.rs:115`, `kwin.rs:96`, `gnome.rs:103`, **sólo tras `SetFocusChangeDetectorState{active:true}`** (estado inicial `false`: `atspi_app.rs:170`, `kwin.rs:238`, `gnome.rs:173`) | = B |
| 4 | PlayDictationStartSound | El hub reproduce el sonido de inicio si `enableSounds` | sí | impl: `playSound()` desde el caso `DictationStart`, cuerpo `true` sólo si `prefs.user.enableSounds !== false` | ausente | emulado en el main de kukapu en 1.6.957 (`linux-runtime-fixes.sh:156–175`); **no aplica a 1.6.1264** |
| 5 | PlayDictationStopSound | Ídem, sonido de fin | sí | impl: `playSound()` desde el caso `DictationStop`, cuerpo `true` sólo si `prefs.user.enableSounds !== false` | ausente | ídem (`linux-runtime-fixes.sh:192–212`) |
| 6 | UpdateEditedText | Ediciones del usuario tras pegar: métricas y **aprendizaje automático de palabras del diccionario** (`shouldAutoLearnWords`) | sí | impl: AT-SPI sigue el tramo insertado por un `PasteText` correcto; emite el evento con su `pasteId` y el texto corregido para el handler y los consumidores oficiales | ausente | ausente |
| 7 | DictatedTextVerification | Verificación de la inserción (telemetría) | sí | ausente | ausente | ausente |
| 8 | DockInfoUpdate | Visibilidad del Dock → recolocación (macOS) | modelo | ausente | ausente | ausente |
| 9 | HardwareInfoUpdate | Clamshell y ratones conectados (promo de ratón, avisos de AirPods) | sí | ausente | ausente | ausente |
| 10 | IsMediaPlayingUpdate | `media:isPlaying` → `isMediaPausable` en el hub: informa si hay reproducción y si algún reproductor permite pausa | sí | impl: `runtime/media.cjs` consulta MPRIS durante el dictado con control multimedia activo; refresca al iniciar y restaurar | ausente | ausente |
| 11 | SuggestSelectTextbox | Si no hubo `PasteOutcome` correcto, muestra la notificación de pegado fallido con el texto | modelo | ausente | ausente | ausente |
| 12 | AudioCodecChanged | Notificación «SuggestWiredMic» (auricular BT en HFP) | sí | ausente | ausente | ausente |
| 13 | AppContextUpdate | `nearestTexts`, `conversationId` y `elementDescription`: contexto AX para el ASR | sí | ausente | ausente | ausente |
| 14 | AppContextHTML | HTML AX del contexto | no | ausente | ausente | ausente |
| 15 | CursorContextUpdate | Nombres de archivo y textarea de Cursor/VS Code → vocabulario de código | sí | impl: AT-SPI solo para la pestaña seleccionada y el editor enfocado; el handler oficial cachea los nombres y analiza el código | ausente | ausente |
| 16 | GetDictatedTextPosition | El helper pregunta y la app calcula before/after del texto dictado | sí | ausente | ausente | ausente |
| 17 | PasteOutcome | **Al tener éxito ejecuta `K.X3`**, que mueve el cursor y pulsa Enter tras pegar (comando «press enter»). Al fallar, muestra la notificación de pegado fallido. Además: el resultado de Polish (sin `PasteOutcome`, Polish acaba en «Textbox is not editable»), la finalización del onboarding y las métricas | sí | impl: `paste()` emite el resultado de éxito o error | **ausente** | ausente |
| 18 | ConsentChatMessageOutcome | Resultado del aviso de consentimiento en reuniones | sí | ausente | ausente | ausente |
| 19 | PasteBlocked | Notificación «PasteBlocked» | sí | ausente | ausente | ausente |
| 20 | PasteAnalytics | Telemetría del portapapeles | sí | ausente | ausente | ausente |
| 21 | TrackAnalyticsEvent | Telemetría y errores del helper | modelo | ausente | ausente | ausente |
| 22 | AudioInterruptionEvent | Hub `handleNativeAudioInterruption` (recuperar el micro al perder el dispositivo) | modelo | ausente | ausente | ausente |
| 23 | FocusModeBlocked | Notificación «You’re in a Flow state — Blocking X» | modelo | ausente | ausente | ausente |
| 24–27 | BLEAudioData, BLEControl, BLEConnectionState, BlePairResult | Anillo BLE: audio, control, conexión y emparejado | no / modelo | ausente | ausente | ausente |
| 28 | ClipboardChanged | El handler `ClipboardChanged` entrega `payload.text` al consumidor FlowFetch; este requiere su flag oficial y conserva sus filtros de privacidad | modelo | impl: sondeo de texto cada 250 ms mientras `flow-fetch` y los intervalos estén activos; emite el texto URL original por fd 3. La prueba comprueba el frame y el `HelperAPIResponse` ACK con el mismo UUID | ausente | ausente |
| 29–30 | MeetingSpeakerChange, MeetingSpeakerSourceReport | Hablantes en la reunión (notetaker) | sí | ausente | ausente | ausente |
| 31 | AccessibilityWalkTelemetry | Métricas de recorridos AX | modelo | ausente | ausente | ausente |
| 32–35 | GoogleMeetAudioDeviceChanged, GoogleMeetMicrophoneMuteChanged, ZoomMeetingAudioChanged, TeamsMeetingAudioChanged | Estado del micro y de los dispositivos en la reunión | modelo/sí | ausente | ausente | ausente |
| 36 | MeetingWindowBindReport | Vínculo con la ventana de la reunión | sí | ausente | ausente | ausente |
| 37 | FloatingWebPanelEvent | Mensajes de «store» de la dynamic island de las extensiones | modelo | ausente | ausente | ausente |
| 38 | TapRecoveryEvent | Watchdog del hook de teclado; expulsa las teclas obsoletas | modelo | ausente | ausente | ausente |
| 39 | SecureInputStatus | Secure input de macOS | modelo | ausente | ausente | ausente |
| 40 | MicrophoneHoldersChanged | Detección de reuniones por el uso del micro | sí | ausente | ausente | ausente |
| 41–42 | AccessibilityTreeHTML, InputEvent | Árbol AX y eventos de entrada para las extensiones (macOS) | no / modelo | ausente | ausente | ausente |
| 43 | TabStripRowChanged | Pestañas del navegador (reuniones) | sí | ausente | ausente | ausente |
| 44–46 | NativeCallSnapshotCompleted, NativeDropWitnessReport, HolderClickObserved | Llamadas nativas (reuniones) | sí/modelo/sí | ausente | ausente | ausente |
| 47–48 | FnFallbackEvent, FnListenerReport | Tecla Fn de Apple (macOS) | modelo | ausente | ausente | ausente |

La prueba Xvfb valida el ciclo de vida y el pegado propio; la ejecución Sway
privada valida una copia externa sin foco. En ambas se correlaciona el frame
`ClipboardChanged` de fd 3 con el `HelperAPIResponse` ACK del handler original.
Las solicitudes de control del helper se envían por el framing real para probar
las puertas locales; no se modifica la cuenta ni el flag del servidor. El perfil
anónimo no inicializó el consumidor FlowFetch por ese flag, así que la prueba no
afirma que haya creado una fila `Links` ni que haya sincronizado datos cloud. El
Sway privado no ofrece XDG Desktop Portal: la prueba Wayland cubre el
portapapeles sin foco, mientras que el registro real de atajos se comprueba por
separado en X11.

### 3.1 Recuento helper→app (48 tipos)

| Helper | impl | emulado en el main | ausente |
|---|---|---|---|
| A | 9 (KeypressEvent, AppInfoUpdate, TextBoxInfo al recibir DictationStart, PasteOutcome, los dos sonidos cuando están habilitados, IsMediaPlayingUpdate, ClipboardChanged y UpdateEditedText) | 0 | 39 |
| B | 2 (KeypressEvent, AppInfoUpdate condicionado) | 0 | 46 |
| kukapu histórico | 2 (de B) | 2 sonidos en 1.6.957; **0 en 1.6.1264** | 46 |
| Windows (referencia) | 26 con emisor explícito | — | — |

Los dos eventos emulados por el main de kukapu no los enviaba el helper B. En una
ejecución en vivo de A con sonidos habilitados, la app registró `Received request to
play dictation start sound`; el puente registró `PlayDictationStartSound handled` y
 `PlayDictationStopSound handled`, sin errores de esquema.

---

## 4. Huecos visibles para el usuario de Linux (por prioridad)

Esfuerzo: S ≤ 1 día, M de unos días, L ≥ 1 semana. Las funciones de macOS (BLE, Focus
Mode, tecla Fn, paneles flotantes, Secure Input, Dock, captura AX para las
extensiones, Granola y Slack huddle) **no** están en la lista: el helper de Windows
tampoco las implementa (inferido, §1.5).

### 4.1 Lista priorizada

1. **Sonidos de inicio y fin de dictado (resuelto en A; ausente en B).** Kukapu
   emulaba los sonidos en el main sólo para 1.6.957.
   - *Estado*: A emite `PlayDictationStartSound` al manejar `DictationStart` y
     `PlayDictationStopSound` al manejar `DictationStop`, si
     `prefs.user.enableSounds !== false`. El cuerpo de cada evento es el booleano
     `true`, como exige el esquema; la forma `{payload:true}` se rechaza. La app
     reproduce ambos sonidos sin necesitar un parche de bundle.
   - *Subhueco resuelto en A*: el watcher de medios silencia streams ajenos a Flow
     cuando `shouldMuteAudio` está activo y pausa los reproductores MPRIS cuando
     `shouldPauseAudio` está activo. Omite streams de comunicación y restaura los
     cambios al terminar el dictado o cerrar la app (§4.1, punto 7).
   - *Riesgo*: `DictationStop` también se envía al descartar, por lo que el sonido de
     fin se reproduce al cancelar si los sonidos están habilitados; Windows se
     comporta igual (inferido).

2. **Contexto del campo de texto** (`TextBoxInfo` push y `GetTextBoxInfo`; resuelto
   en A).
   - *Contrato*: al recibir `DictationStart`, el helper de Windows envía el evento
     `TextBoxInfo`; la app lo usa para el contexto del ASR, el espaciado y la
     elegibilidad de `pasteText`. A envía el mismo evento después de `AppInfoUpdate`
     y responde además a `GetTextBoxInfo`. El objeto contiene
     `accessibilityIsFunctioning`, `couldNotGetTextBoxInfo`, `isEditable`, `contents`,
     `beforeText`, `afterText` y `selectedText`.
   - *Mecanismo*: `runtime/atspi-text.c` usa libatspi sobre D-Bus. En Hyprland se
     obtiene el PID de `hyprctl -j activewindow`; en X11, de `_NET_ACTIVE_WINDOW` y
     `_NET_WM_PID`. Primero pide a cada ventana de la app, con la interfaz
     Collection, los objetos con estado `FOCUSED` (una sola llamada, hasta 200 ms).
     Si varias ventanas tienen un campo enfocado, gana la ventana `ACTIVE`; si sigue
     habiendo más de uno, no devuelve contexto. Si la app no implementa Collection o
     no devuelve ningún campo (Qt solo busca bajo la ventana), recorre el árbol hasta
     500 objetos y 40 niveles. Del campo enfocado y editable lee caret, texto y
     selección; la selección 0 se usa solo si `GetNSelections` es mayor que 0 y no
     está vacía. Si el campo contiene objetos incrustados (U+FFFC, como los párrafos
     de un `contenteditable`), sustituye cada uno por el texto de su hijo, separa los
     bloques con salto de línea y traslada caret y selección al hijo; este aplanado se
     limita a 100 objetos, 20 niveles y 20 000 caracteres, y por encima no devuelve
     contexto; tampoco lo devuelve si algún hijo tiene rol o atributos de
     contraseña, protección o privacidad. Firefox responde a la primera petición de un cliente con el campo
     vacío y sin caret, y a veces sin el caret del padre aunque el párrafo hijo sí
     lo tenga: el helper repite la lectura hasta 5 veces cada 10 ms mientras el
     campo esté vacío con caret −1, y usa el caret del hijo cuando el padre no lo
     conoce. `beforeText`, `afterText` y
     `contents` se limitan a 500 caracteres; se rechazan selecciones mayores de 10 000,
     sin devolver texto parcial. La lectura falla
     cerrada para roles o atributos de contraseña, protección o privacidad. En Wayland se comprueba el PID antes y
     después de la lectura; nunca se lee una selección global que pudiera pertenecer a
     otra ventana.
   - *Privacidad y latencia*: el bundle define `useAxContext: true` por defecto en
     1.6.1209 y 1.6.1297, y la lectura sólo se activa mientras
     `prefs.user.useAxContext` siga activo. Las llamadas AT-SPI tienen timeout de
     75 ms, salvo la búsqueda por Collection (200 ms), y el proceso nativo se mata a
     los 300 ms; la app espera hasta 3 s la respuesta y el evento de `DictationStart`
     no bloquea el dictado. El helper desactiva la caché de libatspi
     (`ATSPI_NO_CACHE=1`): sin ello, la descarga inicial del árbol (`GetItems`) en
     páginas largas de Chromium retrasaba las llamadas siguientes más allá del timeout.
     En Hyprland cada comprobación de foco tiene 50 ms. En Chromium (§4.4) el helper
     tardó de 7 a 94 ms, y hasta 196 ms con 1200 mensajes y un `contenteditable` de
     90 párrafos; ante timeout o error se emite la forma «could not get» y el
     dictado continúa. No se habilita ni persiste ningún ajuste global de accesibilidad.
   - *Cobertura*: ver la matriz de §4.4.

2a. **Contexto de código de Cursor y VS Code** (`CursorContextUpdate`, resuelto en A).
   - *Contrato*: el payload oficial contiene `fileNames`, `textAreaContents` y
     `screenReaderMode` opcional. Su handler agrega los nombres a
     `appContext.vsCodeFileNames`, el código a `appContext.nearestTexts`, registra
     el modo de lector de pantalla y extrae nombres de funciones, clases y
     variables para `appContext.vsCodeVariableNames`. El contexto de código se
     consume al preparar la solicitud de dictado.
   - *Mecanismo*: `runtime/atspi-text.c` solo acepta las clases de aplicación de
     VS Code/Cursor admitidas, recorre el árbol AT-SPI de la ventana activa hasta
     500 objetos y 40 niveles, y relaciona un único campo editable enfocado con
     la única pestaña seleccionada que tenga el mismo nombre de archivo. Lee
     hasta 6000 caracteres alrededor del cursor. No extrae texto de pestañas,
     barras laterales ni otros controles. El payload se emite solo si ambas
     colecciones contienen exactamente un elemento.
   - *Privacidad y límites*: requiere `prefs.user.useAxContext`. Campos con rol o
     atributos password, protected o private, más de 64 atributos o un valor de
     atributo mayor de 4 KiB, foco ambiguo, pestaña ambigua, árbol incompleto,
     cambio de ventana o timeout producen contexto vacío. Los nombres de archivo
     se limitan a 512 caracteres; el proceso nativo vence a los 250 ms y las
     llamadas AT-SPI tienen timeout de 75 ms. No se persiste ni activa accesibilidad
     global. VS Code puede requerir
     `editor.accessibilitySupport: on` o modo lector de pantalla.
   - *Verificación*: VS Code 1.144 real bajo Xvfb expuso el archivo seleccionado
     y el texto del editor. La ejecución integrada verificó el frame fd 3,
     `ACK` del handler oficial 1.6.1297, `appContext` y símbolos extraídos; el
     runtime base no emitió el evento. También se comprobó el cambio de ventana
     y archivo activo, el foco de Quick Access dentro de VS Code sin contexto,
     un campo password enfocado que se rechazó, `useAxContext=false` y foco en
     Chromium sin emisión del evento. No se probaron Cursor, VSCodium ni Wayland
     de extremo a extremo.

3. **`PasteOutcome` y el error mal formado en B.** Afecta a B y kukapu; A está
   cubierto.
   - *Qué se pierde*: el comando de voz «press enter» y el movimiento del cursor tras
     pegar (dependen de `PasteOutcome.success`); la notificación de pegado fallido con
     el texto en el portapapeles; Polish da por fallido un pegado correcto («Textbox is
     not editable»). Además, los errores de B (`type:""`) se descartan y las
     peticiones esperan hasta su timeout.
   - *Mecanismo*: emitir `PasteOutcome{pasteId,success,timeElapsedMs,reason?}` después
     de `PasteText` y usar `type:"SOME_ERROR_TYPES"` en `proto::error`.
   - *Esfuerzo*: S. *Riesgo*: bajo.
   - *En A*: en Windows, `success` significa que la app destino pidió los datos
     del portapapeles con renderizado diferido. En Wayland, `linux-wayland-clipboard`
     toma el portapapeles con `ext-data-control-v1` y avisa de cada lectura. Las
     lecturas inmediatas de los gestores de portapapeles terminan antes del atajo;
     si nadie lee el portapapeles en el segundo siguiente, `success` es `false` y el
     cliente muestra su aviso de pegado fallido. X11, los compositores sin
     `ext-data-control-v1` y los gestores que se quedan con el portapapeles
     (`wl-clip-persist`) no permiten confirmarlo y responden `success:true`.

4. **Identidad de la app durante el dictado en B; URL del navegador (resuelta en A).**
   - *Qué se pierde en B*: `appName` y `appBundleID` quedan vacíos en cada dictado
     (`AppInfoUpdate` sólo se emite tras `SetFocusChangeDetectorState`, que la app
     sólo envía si hay extensiones suscritas). Se pierden el estilo por tipo de app,
     el formato Email/Slack, el contexto IDE/Slack y la detección de la app de Flow en
     el onboarding.
   - *Mecanismo de URL en A*: `runtime/atspi-text.c` busca el documento superior
     dentro de la ventana AT-SPI activa y lee `DocURL`, `URI` o `URL`. Requiere una
     lista de pestañas AT-SPI fuera del documento y no toma la URL de iframes. La
     identidad se resuelve antes de validar el esquema: acepta un documento bajo
     la pestaña seleccionada o, si hay una sola seleccionada, un documento único
     cuyo URI coincide o cuyo título coincide con el de la pestaña. Se permite que
     el nombre de pestaña añada un sufijo separado por espacio, como hace Chromium.
     El foco de un descendiente sólo cuenta si el documento raíz también está visible;
     si ninguna regla produce un candidato único, queda `""`. No se repite la
     búsqueda después de validar la URL: si el documento seleccionado carece de URL
     o usa un esquema distinto, no se escoge otro documento. Solo permite HTTP(S), sin
     credenciales en la autoridad. En X11 comprueba la misma ventana y PID antes
     y después; Hyprland comprueba `address` y PID antes y después mediante
     `hyprctl`.
   - *Privacidad y límites*: `GetAppInfo`, `GetActiveAppInfo` y `AppInfoUpdate` sólo
     reciben la URL si `prefs.user.useAxContext` está activo. El recorrido del árbol
     se limita a 256 objetos, 40 niveles y 100 ms; las llamadas AT-SPI tienen timeout
     de 75 ms y el proceso se mata a los 150 ms. No se usa el portapapeles ni se
     sintetizan atajos en la barra de direcciones.
   - *Verificación*: el cliente oficial 1.6.1297 bajo Xvfb/X11 aceptó `AppInfo`,
     `ActiveAppInfo` y el `ACK` de `DictationStart`; `AppInfoUpdate` guardó la URL
     en `persistentAppContext.lastAppURL` y no generó errores de parseo. El
     escenario Chromium verificó cambio de pestaña y ventana, iframe enfocado,
     barra de direcciones, texto/selección y rechazo de `data:`. Zen verificó
     `HTTP → data: → HTTP`; con la pestaña `data:` seleccionada, el árbol retuvo un
     campo enfocado en el documento HTTP oculto (`showing=0`) y la URL fue `""`.
     El runtime base respondió `""` para las URL de navegador. `useAxContext=false`
     también produjo URL vacía.
   - *Wayland*: PID y dirección de ventana están comprobados en el código, pero
     no se obtuvo una prueba E2E. Hyprland 0.56.2/Aquamarine 0.15.1, arrancado con
     config y runtime XDG privados, no pudo crear su backend headless: el registro
     dice `Cannot open backend: no allocator available`. No se usó la sesión
     gráfica activa.
   - *Esfuerzo y riesgo*: medio; depende de que el navegador exponga el árbol AT-SPI
     y puede devolver URL vacía si la búsqueda vence su límite.

5. **Texto seleccionado** (`GetSelectedTextViaCopy`; resuelto en A).
   - *Contrato*: el bundle usa la petición para Polish y comandos sobre la selección;
     `copyMode` es opcional y su único valor del esquema es `"slack"`. La respuesta
     `SelectedTextViaCopy` contiene `afterText`, `beforeText`, `contents` y
     `selectedText`.
   - *Mecanismo y privacidad*: A lee `Text.GetSelection` en el objeto enfocado de la
     aplicación enfocada, con el mismo control de PID, exclusión de contraseñas,
     preferencia `useAxContext` y límite de 150 ms que `GetTextBoxInfo`. No se usa
     copy-probe: leer directamente la selección evita cambiar el portapapeles y que un
     gestor de historial conserve texto sensible. Si AT-SPI no entrega una selección,
     responde con cadenas vacías. No se simulan teclas en terminales.

6. **Acciones contextuales del teclado fuera de la ventana de Flow.**
   - *Contrato oficial*: `dismiss` usa el atajo de esa accion en las preferencias,
     o Escape si no hay uno configurado. Su handler nativo llama a
     `cancelPolishIfRunning()`, cierra el diff/aviso aplicable y envia
     `UserActionEscape` al estado de dictado. Se registra solo durante los estados
     `initializing`/`listening`, mientras Polish se ejecuta o con abierto el
     contexto del diff.
   - *Contrato oficial de Undo*: `prefs.cache.splitKeybinds` contiene los atajos
     efectivos despues de combinar los valores oficiales y los del usuario. Su
     Ctrl+Z predeterminado se asigna a `d.D.Undo`; el handler llama a
     `handlePolishUndo()`. Ese handler solo marca `polishUndone` para el registro
     activo del mismo propietario de autenticacion, mientras la insercion tenga
     menos de 40 segundos. La tecla fisica tambien llega al editor enfocado; el
     port solo ejecuta este registro nativo de Polish y nunca sintetiza Ctrl+Z
     para deshacer texto arbitrario.
   - *Mecanismo Linux*: X11 observa unicamente las combinaciones contextuales
     activas con XRecord, sin agarrar ni consumir los eventos; envia sus eventos
     de pulsacion y liberacion como `KeypressEvent` mientras la tecla fisica
     sigue llegando a la ventana enfocada. Hyprland instala temporalmente binds
     `non_consuming` para las mismas ventanas de estado. Los otros compositores
     usan XDG GlobalShortcuts y reenvian el evento a la ventana enfocada mediante
     `wtype`, porque el portal entrega activaciones globales. Si queda activo un
     bind del portal despues de que la accion contextual termina, se reenvia la
     tecla sin emitir un `KeypressEvent` al cliente. Se evita volver a procesar
     una activacion causada por la propia reproduccion. Los conflictos con
     atajos propios se comprueban contra `prefs.cache.splitKeybinds`; los binds
     existentes de Hyprland tambien se respetan.
   - *Ciclo de vida*: los binds se eliminan al salir del estado elegible, cambiar
     los atajos, desconectar el helper, cerrar su proceso o salir de Flow. En X11
     se suprimen en el observador los eventos de XTest que el propio helper
     sintetiza para una combinacion contextual. X11 espera a que se suelten los
     modificadores fisicos antes de armar esta supresion y la desarma al terminar
     la secuencia sintetizada.
   - *Verificacion*: Xvfb demuestra que el observador no existia en la revision
     base, que Ctrl+Z y Escape siguen llegando a una ventana X11 externa cuando
     tiene el foco, y que la parada y tres reinicios no dejan un observador activo.
     En el cliente oficial 1.6.1297, un fixture local de dictado recibio la tecla
     Escape por fd 3, ejecuto el handler original y paso a `dismissed` con una
     peticion `DictationStop`. Un registro local de Polish valido para el fixture
     paso por `handlePolishUndo()` y se guardo como `polishUndone=true`; el Ctrl+Z
     tambien llego a la ventana X11 externa enfocada. El Ctrl+Z sintetizado por
     el helper llego una vez a esa ventana y no produjo eventos para el handler ni cambio
     el registro. La cuenta quedo desconectada y el onboarding incompleto: el
     propietario y el stub de telemetria existen solo en el runtime instrumentado,
     sin inicio de sesion, transcripcion ni resultado de Polish cloud.

     Un cliente real de `linux-wayland-shortcuts` bajo un portal D-Bus privado
     comprobo que una activacion de Escape obsoleta, ya inactiva, se reenvia una
     sola vez con `wtype`, no llega como `KeypressEvent` y no se reproduce de
     nuevo cuando el fixture genera otra activacion. El mismo fixture comprobo
     una cancelacion local activa y la limpieza del bind. `wtype` fue un stub de
     prueba: no hubo compositor ni entrega a una aplicacion Wayland. `sway` y
     `weston` no estaban instalados; Hyprland headless fallo con `Cannot open
     backend: no allocator available`. No se uso la sesion grafica activa.

7. **Silenciar o pausar media al dictar (resuelto en A).**
   - *Preferencias*: `shouldMuteAudio` tiene por defecto el valor de
     `process.platform === "win32"` (Windows: activo; Linux y macOS: inactivo);
     `shouldPauseAudio` es falso en todas las plataformas. «Mute all audio while
     dictating» aparece en Ajustes > System y «Pause music while dictating» en
     Ajustes > Experimental. Ninguna fila tiene una puerta por sistema operativo;
     la página Experimental depende de la elegibilidad de la cuenta. Si ambas
     preferencias quedan activas, el bundle apaga `shouldMuteAudio`.
   - *Contrato*: `DictationStart.payload` contiene `includeOffscreen` y
     `captureMarkerContext` (booleanos opcionales); `DictationStop` es el booleano
     `true` y también se envía al cancelar. `UpdateFeatureFlags` no incluye opciones
     de silencio ni pausa. `IsMediaPlayingUpdate.payload` exige
     `isMediaPlaying` y permite `isKnownMediaPlaying` e `isMediaPausable` opcionales;
     A envía los tres booleanos. El hub consume el evento `media:isPlaying` y guarda
     `isMediaPausable`.
   - *Mecanismo*: `runtime/media.cjs` consulta reproductores MPRIS con `gdbus`, y
     silencia sink inputs con `pactl` cuando la preferencia correspondiente está
     activa. Publica la primera instantánea y los cambios de estado; vuelve a
     publicar al iniciar y restaurar el dictado. No requiere `playerctl` ni paquetes
     nuevos: `gdbus` viene de `glib2` y `pactl` de `libpulse`.
   - *Exclusiones y restauración*: omite los streams de Wispr Flow y los que tengan
     rol `communication`, `phone` o `call`; también omite la pausa MPRIS cuando el
     reproductor coincide con un stream de comunicación. Sólo restaura streams y
     reproductores que cambió y cuyo estado siga siendo el que dejó. `DictationStop`
     (incluida la cancelación), el cierre del helper o la app restauran el estado; si
     el proceso principal muere, el cierre de su pipe de control activa la misma
     restauración en el watcher separado. Los fallos transitorios conservan el
     estado pendiente y se reintentan; un cambio manual observado cede el control
     al usuario. No se sondean reproductores fuera del dictado, salvo restauraciones
     pendientes. Las pausas asíncronas se reconcilian durante hasta 10 segundos.
   - *Verificación*: CI completo en Arch y reproducción en PipeWire-Pulse/MPRIS
     privados: silencio, pausa, fin del dictado y cierre del pipe principal.
     Comprobaciones aisladas cubren errores transitorios y cambios manuales.
   - *Limitación*: la pausa requiere un reproductor MPRIS compatible. El mute cubre
     streams de reproducción visibles por PulseAudio/PipeWire-Pulse.

8. **Aprendizaje de palabras por ediciones** (`UpdateEditedText`; resuelto en A).
   - *Qué se pierde en B*: el helper no informa de las correcciones y el cliente no
     puede actualizar el historial ni ejecutar su ruta de aprendizaje automático.
   - *Mecanismo en A*: si `useAxContext` y `shouldAutoLearnWords` están activos,
     antes de un pegado de texto plano se fija el campo AT-SPI enfocado y su caret
     o selección. En un editor enriquecido (`contenteditable`) el texto del campo
     muestra cada bloque como U+FFFC y Chromium notifica el pegado y las
     ediciones en el bloque, no en el campo. Por eso se sigue el caret hasta el
     bloque que lo contiene; si el bloque no conoce su caret, como el párrafo
     vacío de Chromium, se toma su inicio. Se escucha
     `object:text-changed:insert` y `:delete` sólo en ese objeto, y el foco se
     sigue comprobando en el campo. La inserción debe coincidir con el texto de
     `PasteText`, su posición inicial y el `pasteId`; el seguimiento del tramo usa
     offsets de caracteres Unicode. El navegador guarda los espacios finales o
     repetidos de un `contenteditable` como U+00A0, así que la comparación los
     trata como espacios y el texto editado se envía con espacios normales. Tras el `PasteOutcome` correcto, una edición del tramo emite
     `UpdateEditedText` y el handler oficial consume la observación registrada.
     No se consulta el portapapeles para inferir cambios. Los campos de contraseña
     se rechazan al empezar y antes de leer el tramo.
   - *Límites y ciclo de vida*: el cliente limita la entrada a 4.000 caracteres
     Unicode; el helper nativo rechaza textos de más de 10.000. La observación dura
     como máximo 12 segundos y termina tras un segundo sin ediciones, al perder el
     foco o al empezar otro dictado. Un pegado fallido o reemplazado, el cierre del
     helper y las preferencias desactivadas cancelan la observación. Sólo se
     observan campos que exponen texto editable por AT-SPI; los pegados con HTML no
     se siguen. AT-SPI no expone límites de transacción ni intención del usuario:
     mientras siga activo un reemplazo, las inserciones contiguas al final se
     consideran parte de la revisión aunque incluyan espacios. Un texto añadido en
     esa posición antes del límite de inactividad es indistinguible de la
     continuación del reemplazo; una edición discontinua vuelve ambiguo el tramo y
     suprime la actualización.
   - *Verificación*: el cliente 1.6.1297 en Xvfb/X11 aceptó el evento fd 3 con un
     `pasteId` conocido; el callback terminal de un solo uso recibió `pastedText` y
     `editedText`, el cliente respondió ACK para ese UUID y el consumidor oficial
     persistió `editedText` en el historial local. Un campo Chromium aislado probó
     reemplazos completos de frases mediante teclas separadas, cadencia lenta,
     offsets Unicode, una interrupción discontinua tras un espacio, foco cambiado,
     texto sin cambios, inserción fallida, cancelación y el límite antes del
     dictado siguiente. Las dos preferencias desactivadas evitaron emitir el evento.
     La ejecución no estaba autenticada: no afirma que una palabra aprendida se
     añadiera al diccionario ni que se sincronizara con el servicio.
   - *Qué hace el cliente con la corrección* (bundle 1.6.1337): el handler guarda
     la observación del `pasteId`; para un dictado llama a
     `updateHistoryAndDictionary`, que escribe `History.editedText`. Si
     `shouldAutoLearnWords` está activo, alinea el texto pegado con el editado y
     toma sustituciones de hasta 4 palabras. Descarta las palabras vacías, las que
     ya están en el diccionario y las contracciones, y envía como máximo 4
     candidatas a `AriaWebClient.extractEditedWords`. Solo las que acepta ese
     clasificador en la nube entran en `Dictionary` con `source` `USER_EDITS`.
     `contentObservationEndReason` y `editDistanceToDictated` solo alimentan
     métricas y no intervienen en el aprendizaje; el helper no los envía. El campo
     `History.editedTextStatus` no lo usa el proceso principal, así que
     `NOT_EXTRACTED` no indica si llegó una corrección.
   - *Diagnóstico*: `observe` escribe `{"type":"unavailable","reason":…}` cuando
     no puede seguir el campo (`bus`, `application` o `web-content`, ver §4.4) y
     `{"type":"finished","reason":…}` cuando la app no informa del texto pegado
     (`paste-not-observed`) o la edición no se distingue del pegado
     (`ambiguous-edit`). Ninguno lleva texto del campo. `platform.cjs` escribe en
     el log una línea `AT-SPI:` por causa y proceso, y no reenvía nada al cliente.
   - *Verificación de punta a punta* (4 de noviembre de 2026): el runtime
     montado por `ci-build.sh`, con este helper, en Xvfb con un bus AT-SPI y un
     `XDG_RUNTIME_DIR` propios. Una app Electron 43 recibe el `PasteText` por
     XTest y corrige una palabra con `execCommand('insertText')`. Con
     `ACCESSIBILITY_ENABLED=1` y `--force-renderer-accessibility`, el cliente
     recibe `UpdateEditedText` con el texto corregido. Sin la opción, el log
     indica `exposes no web content`; sin la variable, `is not on the
     accessibility bus`. En ninguno de los dos casos se emite el evento.
   - *Editores enriquecidos*: en T3 Code el foco está en un `entry` cuyo texto es
     un solo U+FFFC, con un `paragraph` dentro; el pegado y la escritura llegan
     al párrafo, que conserva su objeto AT-SPI durante el mensaje. El helper
     anterior escuchaba solo el `entry` y terminaba con `paste-not-observed`.
     Con un `contenteditable` de un párrafo vacío en Electron 43 bajo Xvfb, el
     helper anterior da `paste-not-observed` y este emite la corrección; un
     `textarea` sigue emitiéndola igual.
   - *Esfuerzo y riesgo*: M; limitado al campo enfocado y al tramo pegado, pero
     requiere que la aplicación objetivo exponga el texto mediante AT-SPI.

9. **Notetaker manual y audio de reuniones**: captura de micrófono y salida del
   sistema dentro del flujo existente de Wispr.
   - *Mecanismo*: el Hub usa `getUserMedia` para el micrófono y sustituye sus dos
     adquisiciones de `getDisplayMedia` por un puente Linux cuando la capacidad
     compartida `supportsLinuxMeetingSystemAudio` está activa. En el proceso main,
     `pactl` resuelve la fuente monitor de la salida predeterminada y `parec` entrega
     PCM mono s16le a 48 kHz. La capa Linux lo convierte en un `MediaStream` que entra
     en el grafo de audio/ASR existente. El puente acepta IPC sólo del `webContents`
     del Hub, limita la cola, espera datos antes de anunciar el inicio y detiene los
     procesos si el consumidor se atasca, la fuente cambia/desaparece o el renderer
     se cierra. No carga módulos Pulse ni cambia el enrutamiento del usuario.
   - *Acceso*: se conservan las puertas de Wispr para cuenta, empresa, servidor,
     plan, cuotas, permisos de micrófono y consentimiento. No se habilitan flags de
     servidor ni se simula `process.platform`. El handler nativo
     `setDisplayMediaRequestHandler` sigue sin instalarse en Linux; el puente usa el
     monitor Pulse/PipeWire y no ese loopback de Electron.
   - *Limitaciones*: la detección nativa por uso del micrófono o por navegador, el
     auto-stop ligado a la llamada, la atribución de hablantes por aplicación y la
     integración con el chat de consentimiento no están implementados. `GetMicrophoneHolders`
     y `SetMicrophoneHoldersMonitor` siguen informando que no hay soporte. El flujo
     manual conserva las pantallas y el texto de consentimiento de Notetaker de Wispr.
   - *Requisitos*: `pactl`, `parec` y una salida predeterminada con fuente monitor
     disponible (PipeWire-Pulse o PulseAudio). Si el monitor no existe o no produce
     PCM, la captura falla en vez de entregar una pista vacía.

10. **Avisos de audio** (`AudioCodecChanged`, `AudioInterruptionEvent`).
    - *Qué se pierde*: la sugerencia de usar un micro con cable con auriculares BT en
      HFP y la recuperación nativa al desconectarse el dispositivo (el renderer tiene
      sus propios eventos `devicechange`).
    - *Mecanismo*: eventos de PipeWire o WirePlumber (`pactl subscribe`, perfiles BlueZ).
    - *Esfuerzo*: M. *Riesgo*: bajo. *Valor*: bajo.

11. **Diagnóstico y analítica** (`GetDeviceInfo` en B, `PasteAnalytics`,
    `PasteBlocked`, `TrackAnalyticsEvent`, `HardwareInfoUpdate`).
    - *Qué se pierde*: sólo telemetría y la promo de ratón. B provoca 6 sondeos
      inútiles de `GetDeviceInfo` en cada arranque.
    - *Decisión en A*: no se implementa, por privacidad. `GetDeviceInfo` responde
      `{status:"missing"}`, el valor que el cliente usa en sus pruebas E2E: termina
      el sondeo y los eventos de analítica no reciben fabricante, modelo ni
      versión del sistema desde el helper. El registro del dispositivo de la cuenta
      sigue usando los valores por defecto del cliente (`process.platform` y
      `os.release()`). Los demás eventos de esta lista no se emiten.

### 4.2 Tecla Fn

En Linux, la tecla Fn casi nunca llega al sistema operativo, porque la gestiona el
firmware del teclado, y no puede implementarse de forma general. `configureShortcuts()`
sustituye los atajos por defecto que usan Fn (`"-1"`) por Ctrl+Alt+…. B no lo hace
(inferido): con B, un atajo PTT por defecto que use Fn no se dispara y el usuario
tiene que reasignarlo.

### 4.3 Estado de los parches de kukapu en 1.6.1264

Los puntos de esta sección describen la implementación histórica de kukapu
@ `3feadbdeea975cfd232d03212f9c0d709e51998f` y el port fijado en §1.1. Este fork ya
no usa esos parches ni B: instala A y adapta su bundle con `scripts/patch-bundle.py`.

- `linux-runtime-fixes.sh` detecta la variante del bundle con tres anclas de inicio
  (`:53–76`). Ninguna existe en 1.6.1264: hay 0 coincidencias. El ancla equivalente
  es ahora `(0,se.ui)(!0)})(e),e===I.SB.BLE&&Ue(I._W.Listening),` y la de stop,
  `Ue(I._W.Stopping);`. El script aborta con «cannot determine bundle flavour», de
  modo que en 1.6.1264 **el script no aplica emulación de sonidos ni los ajustes de la ventana Status**
  hasta portarlo.
- El ancla de `helper-env-fallback.sh` (`sentryDSN:<m>.kL,environment:…`) aparece una
  vez en 1.6.1264. El literal que usa `helper-resolver-fallback.sh` («Helper service
  script path not found») también existe; no se verificó la regex completa.
- En este fork, A ya emite los dos eventos de sonido desde los casos
  `DictationStart` y `DictationStop` de `handle()`; la antigua recomendación de
  parchear el main para emularlos queda obsoleta. Sigue abierto el silencio de otras
  sesiones de audio que se infiere del helper de Windows (los puntos 1 y 7 de §4.1).

### 4.4 Contexto del campo por aplicación

Matriz del [issue #9](https://github.com/torturado/whsprflow-arch/issues/9),
revisada el 3 de noviembre de 2026 con `runtime/atspi-text.c` compilado desde este
repositorio. Cada app se ejecutó en una sesión privada (D-Bus propio, Xvfb y bus
AT-SPI aislados) y se consultó con `linux-atspi-text context <pid>` y
`linux-atspi-text selection <pid>`. El caret o la selección se colocaron desde la
app (CDP en Chromium, la URL del fixture en Zen, `-g archivo:línea:columna` en
VS Code y la API del toolkit en GTK y Qt). En Chromium también se pulsó
`ArrowRight` como evento de teclado real. El fixture HTML contiene un `input`, un
`textarea`, un `contenteditable` con dos párrafos, un campo de contraseña, uno de
solo lectura y un botón; las variantes largas anteponen 300, 600 o 1200 mensajes
con secciones y listas y anidan el campo en 6 u 8 grupos.

| App y versión | Configuración de la prueba | Campos verificados | Resultado |
|---|---|---|---|
| Chromium 156 (`--app`) | `ACCESSIBILITY_ENABLED=1` y `--force-renderer-accessibility` | `input`, `textarea`, `contenteditable` (caret, selección entre párrafos), `ArrowRight` real, 300 y 1200 mensajes | Correcto. Con 1200 mensajes, 17 de 18 lecturas fueron correctas (40–94 ms); la primera tras cargar la página excedió el timeout y no devolvió contexto. |
| VS Code 1.144 (Electron) | Lo anterior y `editor.accessibilitySupport: on`, sin chat | Editor en línea 1 y 2 | Correcto. |
| Zen 1.24b (Firefox) | `GNOME_ACCESSIBILITY=1` | `input`, `textarea`, `contenteditable`, selección entre párrafos, 600 mensajes | Correcto. En la primera lectura tras cargar la página, Firefox a veces aún no expone la selección entre párrafos: el helper devuelve solo el caret o «sin contexto» (2 a 3 de cada 6 sesiones, igual que el helper anterior). |
| GTK4 4.24 | Ninguno | `GtkEntry` (caret, selección), `GtkTextView` multilínea | Correcto. |
| GTK3 3.24 | Ninguno; la ventana necesita el foco de teclado | `GtkEntry`, `GtkTextView` | Correcto. |
| Qt 6.12 (PySide6 6.12) | `QT_LINUX_ACCESSIBILITY_ALWAYS_ON=1` | `QLineEdit`, `QPlainTextEdit` | Correcto. |
| Ghostty, Alacritty | No exponen un campo de texto | Terminal | «Sin contexto», sin error. |

Casos que deben fallar de forma segura, todos con `couldNotGetTextBoxInfo: true`:
`input type=password` en Chromium y Zen, `GtkPasswordEntry`, `GtkEntry` de GTK3
con visibilidad desactivada, `QLineEdit` en modo contraseña, `input readonly`,
un botón enfocado, un `contenteditable` de 100, 120 o 250 párrafos (por encima del
límite de aplanado), un `contenteditable` con un párrafo `class="private"` o con
más de 20 000 caracteres en total, y una app sin árbol accesible. Una `GtkEntry` de GTK4 con visibilidad desactivada
solo expone los caracteres de máscara; el helper no lee el secreto, pero
devuelve esa máscara como texto.

El helper anterior a este cambio fallaba en la misma matriz:

- Situaba el caret al principio del campo en Chromium, VS Code, Zen y
  `QPlainTextEdit`, porque usaba la selección 0 aunque no hubiera ninguna.
- Devolvía U+FFFC en lugar del texto de un `contenteditable`, también en el modo
  selección que usa Polish.
- Con el campo bajo 300 mensajes o más no encontraba el campo enfocado.

*Activación en Chromium y Electron.* Según `ui/accessibility/platform/atk_util_auralinux.cc`
y `content/browser/accessibility/browser_accessibility_state_impl_auralinux.cc`
de Chromium, la ventana se registra en el bus si `ACCESSIBILITY_ENABLED`,
`GNOME_ACCESSIBILITY` o `QT_ACCESSIBILITY` valen `1`. Si no hay ninguna, decide
`org.a11y.Status.IsEnabled`, y solo cuando esa llamada falla, la clave
`toolkit-accessibility` de GSettings. El contenido web completo solo se activa
con `--force-renderer-accessibility` o si Chromium encuentra un proceso `orca`.
Las pruebas, en sesiones aisladas con Xvfb, lo confirman en todas las filas con
Chromium 156.0.8078.79 y, en las filas sin nada, con `ACCESSIBILITY_ENABLED=1` y
con las dos combinaciones completas, con Electron 43.8.6:

| Arranque | Ventana en el bus | Campo de texto legible |
|---|---|---|
| Sin nada | No | No |
| `--force-renderer-accessibility` | No | No |
| `IsEnabled=true` antes de abrir la app | Sí | No |
| `ACCESSIBILITY_ENABLED=1` | Sí | No |
| `ACCESSIBILITY_ENABLED=1` o `IsEnabled=true`, más `--force-renderer-accessibility` | Sí | Sí |

Activar `IsEnabled` con la app ya abierta no la registra. Suscribirse a eventos
AT-SPI o recorrer el árbol varias veces tampoco activa el contenido web. En
at-spi2-core 2.62, cambiar `toolkit-accessibility` no modifica `IsEnabled`.

*Causa en la salida del helper.* Cuando no hay contexto por una configuración que
el usuario puede corregir, `context` y `selection` añaden `unavailableReason` y
`processId` al JSON. `platform.cjs` los quita antes de responder al cliente:

| `unavailableReason` | Cuándo |
|---|---|
| `bus` | `atspi_init()` falla: el bus de accesibilidad no acepta conexiones. |
| `application` | Ninguna aplicación del bus tiene el PID enfocado. |
| `web-content` | La aplicación es `Chromium` (toolkit de Chromium y Electron) y todas sus ventanas responden por Collection que no tienen ningún `document-web`. Un error o un timeout dejan la causa sin indicar. |

Un botón o un terminal enfocados, un campo de contraseña o Chromium con
contenido web y el foco fuera de un campo no producen causa. Se comprobó con GTK3
y con Chromium con `--force-renderer-accessibility` y el foco en un botón.

*Bus de accesibilidad inaccesible.* `at-spi-bus-launcher` crea
`$XDG_RUNTIME_DIR/at-spi/bus_N`, con N el número de `DISPLAY`. Una sesión de prueba
con un D-Bus propio que conserva el `XDG_RUNTIME_DIR` del escritorio arranca otro
lanzador. Ese lanzador sustituye el fichero del socket y, al terminar, deja la
ruta sin nadie detrás: el bus del escritorio sigue en marcha, pero ningún cliente
nuevo puede conectarse, y en todas las apps el helper responde `bus`. Se
reprodujo en aislamiento y se recuperó reiniciando el lanzador;
`wispr-flow --doctor` lo detecta con una llamada `GetId` a la dirección
anunciada. Por eso las sesiones de prueba de este documento usan también un
`XDG_RUNTIME_DIR` propio.

*Limitaciones.* La accesibilidad de Chromium y Electron no está activa por defecto.
En un escritorio donde nadie la ha pedido, apps como T3 Code, Helium, Signal o
VS Code no se registran en el bus AT-SPI y el helper responde «sin contexto», como
el stub de 1.6.1264; Flow pega igualmente y el log indica la causa una vez por
proceso. No se verificó una cuenta autenticada,
la transcripción con este contexto ni Wayland de extremo a extremo, y no se probó
T3 Code: su compositor se representó con el `contenteditable` del fixture.

## 5. Entrada del indicador flotante en Hyprland

La integración Linux del cliente 1.6.1337 controla la ventana `Status` desde
`runtime/platform.cjs`. Mantiene la regla `no_focus` mientras el puntero está
fuera de una región interactiva y habilita el hit test de Hyprland cuando Flow
informa de los controles Cancelar o Detener.

Hyprland 0.56.2 no aplica `no_follow_mouse` a la ruta de refoco de un clic en
`input:follow_mouse=1`: al pulsar llama a `refocus()`. El modo 3 omite ese
refoco. Por eso, cuando el usuario conserva el modo 1, el proceso principal
prepara una restauración en el helper y cambia el valor de Hyprland en memoria
a 3 mientras Flow informa que el puntero está sobre un control. Al salir de la
región, el proceso activa primero `no_focus` y restaura el valor original. No
escribe archivos de configuración. El modo 3 configurado por el usuario sigue
funcionando directamente; los demás modos conservan el paso de clics y no
habilitan controles.

El proceso habilita los controles del modo 1 solo después de que el helper
confirma que puede restaurar el modo ante una caída y mientras ese mismo helper
sigue conectado y no ha comenzado su terminación. Una disponibilidad antigua
no habilita los controles durante la sustitución del proceso. La petición lleva
un ID y queda asociada al helper y a la ventana `Status` visible; una respuesta
tardía, de un helper reemplazado o de una ventana que se ocultó se descarta. Si
la preparación vence o falla, el indicador permanece en paso y la app reintenta
con una pausa de un segundo. Solo puede haber una petición de preparación
pendiente; su timeout y la pausa antes del siguiente intento comparten un único
temporizador. Ocultar/cerrar el indicador, cambiar de modo, recargar la
configuración, reemplazar/desconectar el helper o salir cancela la espera y
limpia el estado de recuperación.
Si IPC se cierra entre la comprobación del helper y el envío, la app invalida
esa preparación y mantiene el indicador en paso hasta que el helper vigente la
confirme de nuevo.

Si la app observa un cambio externo a modo 2 mientras mantiene su anulación,
libera la propiedad del valor y deja el modo 2 intacto. Una recarga de
configuración también libera la anulación antes de leer el nuevo valor. Si el
usuario vuelve a fijar el modo 3 mientras la app ya lo tiene temporalmente en
3, ambos casos son indistinguibles por el valor actual; se detecta cuando
Hyprland emite `configreloaded>>`, pero sin ese evento la limpieza puede
restaurar el modo 1 anterior.

La ruta de restauración también cubre hide/show, cierre de la ventana, recarga
de configuración, salida normal, desconexión del helper y caída del proceso
principal. Si el proceso principal desaparece durante la interacción, el helper
restaura el modo 1 al perder su canal IPC. También lo hace al recibir `SIGTERM`:
el cliente 1.6.1337 puede enviar esa señal y retirar inmediatamente los
listeners del proceso anterior al reemplazar el helper, antes de lanzar el
nuevo. El helper y la app solo restauran si Hyprland sigue en el modo 3 de la
anulación.

En Hyprland 0.56.2 anidado dentro de KWin virtual, la verificación con un
puntero Wayland nativo confirmó Cancelar y Detener, el IPC original, el foco y
la selección de un editor externo durante pulsación y liberación, el pegado
inmediato mediante `PasteText`, el hover entre dos aplicaciones, el cambio en
caliente 1↔3, el paso de clics transparentes y el modo 2 sin captura. La misma
sesión comprobó resize/move, hide/show, recarga y restauración tras salida y
caída. Otros compositores y los demás valores de `input:follow_mouse` no se han
verificado.
