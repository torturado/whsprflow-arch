#!/usr/bin/env python3
"""Adapt the Wispr Flow main bundle (.webpack/main/index.js) to Linux.

Every patch is anchored on string literals and on webpack's deterministic
export names, never on minifier-assigned local aliases or module ids, so the
same patch set keeps applying across Wispr releases. Each anchor must match
exactly the expected number of times; otherwise the patch is reported by name
and nothing is written.

Usage:
  patch-bundle.py BUNDLE [--app-dir APP]          patch bundle in place
  patch-bundle.py --check BUNDLE [--app-dir APP]  report whether patches apply
"""

import argparse
import os
import re
import stat
import sys
import tempfile
from pathlib import Path
from typing import NamedTuple

ID = r"[\w$]+"
ELECTRON_APP = 'require("electron").app'
USER_DATA = f'{ELECTRON_APP}.getPath("userData")'
# Linux-only preference: with "Show Flow Bar at all times" off, also hide the
# Flow Bar while dictating.
HIDE_WHILE_DICTATING = "whsprflowHideFlowBarWhileDictating"


class Patch(NamedTuple):
    name: str
    pattern: str
    replacement: str
    expected: int = 1


PATCHES = [
    Patch(
        # Wispr's own Linux code paths, behind the platform module's isLinux
        # flag, need Wispr's native Linux helper and resources, which the
        # Windows package does not ship. This package brings its own Linux
        # layer (runtime/), so the flag stays false and Linux takes the code
        # paths the patches below adapt.
        "package-linux-layer-replaces-native-paths",
        rf'(const {ID}="darwin"===process\.platform,{ID}="win32"===process\.platform,{ID}=)"linux"===process\.platform',
        r"\1!1",
    ),
    Patch(
        # The Hub is transparent only on macOS, where vibrancy paints it.
        # Its options nest one level of braces before show.
        "opaque-hub-window",
        rf'(title:"Flow Hub",(?:[^{{}}]|\{{[^{{}}]*\}})*?show:!1,)transparent:{ID}\.tD,',
        r'\1transparent:!1,backgroundColor:"#ffffff",',
    ),
    Patch(
        "focusable-hub-window",
        r'(title:"Flow Hub",.{0,700}?\}),focusable:[^,{}]+\}',
        r"\1,focusable:!0}",
    ),
    Patch(
        # Windows draws its own title bar; Linux needs the compositor frame.
        "framed-hub-window",
        rf"(Object\.assign\({ID},\{{)frame:!1(,autoHideMenuBar:!0\}}\);const {ID}=new {ID}\.BrowserWindow\()",
        r"\1frame:!0\2",
    ),
    Patch(
        "show-hub-when-ready",
        rf'(({ID})\.once\("ready-to-show",\(\)=>\{{)({ID}\.RA\.prefs\?\.isUpdating)',
        r"\1\2.show();\3",
    ),
    Patch(
        # Windows keeps the SQLite store in %APPDATA%\Flow; Linux keeps all
        # state in Electron's userData directory.
        "flow-data-in-user-data",
        rf'(const {ID}=){ID}\.H8\?{ID}\(\)\.join\(process\.env\.APPDATA\|\|"","Flow"\):'
        rf'{ID}\(\)\.join\({ID}\(\)\.homedir\(\),"Library","Application Support","Flow"\)',
        rf"\1{USER_DATA}",
    ),
    Patch(
        "app-support-in-user-data",
        rf'(=)\({ID}\?{ID}\(\)\.join\({ID}\(\)\.homedir\(\),"AppData","Roaming","Wispr Flow","session\.json"\):'
        rf'{ID}\(\)\.join\({ID}\?{ID}:{ID},"session\.json"\),'
        rf'{ID}\?{ID}\(\)\.join\(process\.env\.APPDATA\|\|"","Wispr Flow"\):{ID}\?{ID}:{ID}\)',
        rf"\1{USER_DATA}",
    ),
    Patch(
        "linux-helper-path",
        rf"(=\(\)=>\{{)(if\({ID}\.tD\)\{{if\({ID}\.ty\.isHelperProcessRunningManually\))",
        r'\1if("linux"===process.platform)return require("path").join(process.resourcesPath,"linux-helper-launcher");\2',
    ),
    Patch(
        # The Linux helper forwards requests to the main process over an IPC
        # channel, and needs the session environment (display, D-Bus).
        "linux-helper-ipc",
        rf'(({ID})\.RA\.helper\.process=\(0,{ID}\.spawn\)\({ID},\{{stdio:\["pipe","pipe","pipe","pipe")'
        rf"\],env:({ID}\(\))\}}\),\2\.RA\.helper\.generation\+=1",
        rf'\1,"ipc"],env:{{...process.env,...\3}}}}),\2.RA.helper.generation+=1,'
        rf'{ELECTRON_APP}.emit("wispr-linux-helper-created",\2.RA.helper.process)',
    ),
    Patch(
        # Login callbacks arrive in argv on Linux, as on Windows, not via
        # macOS open-url. Covers a cold start and a second instance.
        "linux-deeplink-argv",
        rf'({ID}\.H8)(\|\|{ID}\.ig\)\{{const {ID}={ID}\((?:process\.argv|{ID})\.find\({ID}=>{ID}\.startsWith\("wispr-flow:"\))',
        r'\1||"linux"===process.platform\2',
        expected=2,
    ),
    Patch(
        # Wayland ignores client positioning, so the Linux layer needs the
        # status overlay and the bounds the app computed for it. The anchor
        # ends with the statement that creates the window, not with whatever
        # statement Wispr places after it.
        "status-window-created-event",
        rf"(({ID})={ID}\({ID}\),({ID})=new {ID}\.BrowserWindow\(\{{\.\.\.\2,show:!1,[^;]*?"
        rf'title:"Flow Status Indicator"[^;]*?\}}\);)',
        rf'\1{ELECTRON_APP}.emit("wispr-linux-status-window-created",\3,\2);',
    ),
    Patch(
        # Electron reports a zero screen cursor on this Wayland backend. Read
        # Hyprland's cursor position at display cadence for the alpha hit test.
        "status-alpha-catch-rect-poll",
        rf'(({ID})&&!\2\.isDestroyed\(\)&&\({ID}\.ig\?{ID}\(\):{ID}=\(0,{ID}\.Bi\)\(\2)(\)\))',
        r'\1,void 0,16\3',
    ),
    Patch(
        # Hovering the meeting pill maps a translucent outline of where the
        # notepad will open. Wayland neither lets the client place it nor
        # honours focusable:false, so it lands away from the notepad and takes
        # keyboard focus from the app in use on every hover. Treat every
        # request as a hide there; X11 keeps the outline.
        "no-wayland-meeting-expand-preview",
        rf"(\.SetExpandPreview,!1,\({ID},({ID})\)=>\{{if\()(!\2\.visible)(\)return void {ID}\(\);)",
        r'\1\3||"linux"===process.platform&&Boolean(process.env.WAYLAND_DISPLAY)'
        r'&&!process.argv.includes("--ozone-platform=x11")\4',
    ),
    Patch(
        # Notetaker silence auto-end only counts speech. An in-person meeting
        # (a calendar event without a conference link, Wispr's own
        # "in_person" rule) has no remote party, so speech means the
        # microphone; the system monitor would otherwise reset the silence
        # timer with whatever the user plays, such as song lyrics. The session
        # also remembers whether any counted speech was ever transcribed.
        "notetaker-silence-counts-meeting-speech",
        rf"(tickSilence\(({ID}),({ID})\)\{{)",
        r"\1{const whsprflowMicFinalAt=\2.micClient.lastFinalTimestamp(),"
        r"whsprflowFinal=null===\2.knownMeetingPlatform&&\2.calendarRowResolved&&!\2.calendarHadConferenceUrl"
        r"?null!==whsprflowMicFinalAt&&whsprflowMicFinalAt>(\2.silenceLastTickAt??\2.startedAt)"
        r":\3.finalThisTick;"
        r"\2.whsprflowSpeechSeen=!0===\2.whsprflowSpeechSeen||whsprflowFinal;"
        r"\3={...\3,finalThisTick:whsprflowFinal}}",
    ),
    Patch(
        # Wispr arms the silence auto-end only after the first transcribed
        # speech, so a session that stays silent from its start, such as an
        # auto-started class where nobody talks, records until its length
        # cap. Arm it after the same 10 minutes of silence either way; the
        # "Is the meeting still going?" prompt still lets the user keep it.
        "notetaker-silence-auto-end-without-speech",
        rf"(blockReason:{ID},finalThisTick:{ID}\.finalThisTick,hadAnyFinal:)null!==this\.lastAnyFinalAt\({ID}\)(\}}\))",
        r"\1!0\2",
    ),
    Patch(
        # A silence auto-end in a session where nobody ever spoke discards the
        # recording instead of saving and processing silence.
        "notetaker-silence-discards-speechless-meeting",
        rf'(finalizeSilenceStop\(({ID})\)\{{.{{0,600}}?)(this\.noteAutoStop\("silence",)',
        r"\1\2.whsprflowDiscardSilent=!0!==\2.whsprflowSpeechSeen,\3",
    ),
    Patch(
        # Treat it as an empty session at close, so Wispr's own discard path
        # deletes the meeting and its audio, unless the user wrote notes. A
        # final accepted after the last silence tick, including one drained
        # during the stop, stays flagged in the tick window because a stopping
        # session no longer ticks, so that speech still keeps the session.
        "notetaker-speechless-meeting-is-empty",
        rf"(recordingCloseFacts\(({ID})\)\{{.{{0,500}}?isEmpty:)",
        r"\1!0===\2.whsprflowDiscardSilent&&!\2.watchdogs.mic.finalsInTickWindow"
        r"&&!(\2.watchdogs.system.finalsInTickWindow&&!(null===\2.knownMeetingPlatform&&\2.calendarRowResolved"
        r"&&!\2.calendarHadConferenceUrl))||",
    ),
    Patch(
        # Loading prefs keeps only the keys of the defaults, so the setting
        # that hides the Flow Bar during dictation needs a default to persist.
        "flow-bar-hidden-while-dictating-default",
        r"(hideFlowBarPermanently:!1,)",
        rf"\1{HIDE_WHILE_DICTATING}:!1,",
    ),
]

HUB_PRELOAD_PATCHES = [
    Patch(
        "linux-meeting-audio-platform-capability",
        rf"(platform:\{{os:process\.platform,arch:process\.arch,isWindows:{ID},isMacOS:{ID},)",
        r'\1supportsLinuxMeetingSystemAudio:"linux"===process.platform,',
    ),
    Patch(
        "linux-meeting-audio-preload-api",
        # Insert after the platform object closes, so platform flags Wispr adds
        # at its end do not move the anchor.
        rf"(\}},)(paths:\{{appSupportDir:{ID},logDir:{ID}\}})",
        r'\1meetingAudio:(()=>{const {ipcRenderer}=require("electron");return {start:sessionId=>ipcRenderer.invoke("whsprflow:meeting-audio:start",sessionId),stop:sessionId=>ipcRenderer.invoke("whsprflow:meeting-audio:stop",sessionId),subscribe:(sessionId,onChunk,onError)=>{if("function"!==typeof onChunk||"function"!==typeof onError)throw new TypeError("Meeting audio listeners are required");const chunkListener=(_event,id,sequence,bytes)=>{if(id!==sessionId)return;try{onChunk(bytes);ipcRenderer.send("whsprflow:meeting-audio:ack",id,sequence)}catch(error){ipcRenderer.send("whsprflow:meeting-audio:fail",id,sequence,String(error?.message??error))}},errorListener=(_event,id,message)=>{if(id===sessionId)try{onError(String(message))}catch{}};ipcRenderer.on("whsprflow:meeting-audio:chunk",chunkListener),ipcRenderer.on("whsprflow:meeting-audio:error",errorListener);return()=>{ipcRenderer.removeListener("whsprflow:meeting-audio:chunk",chunkListener),ipcRenderer.removeListener("whsprflow:meeting-audio:error",errorListener)}}}})(),\2',
    ),
]

HUB_MEETING_AUDIO_HELPER = r'''window.__whsprflowLinuxMeetingAudioStream??=async function(){
  const api=window.electron?.meetingAudio;
  if(!window.electron?.platform?.supportsLinuxMeetingSystemAudio||!api)
    throw new Error("Linux meeting audio capture is unavailable");
  const sessionId=crypto.randomUUID();
  const sampleRate=48000;
  const audioContext=new AudioContext({sampleRate,latencyHint:"interactive"});
  const destination=audioContext.createMediaStreamDestination();
  const processor=audioContext.createScriptProcessor(1024,0,1);
  const silentGain=audioContext.createGain();
  const ring=new Float32Array(sampleRate*2);
  let read=0,write=0,size=0,stopped=false,unsubscribe=()=>{};
  const track=destination.stream.getAudioTracks()[0];
  const originalStop=track.stop.bind(track);
  const cleanup=()=>{
    if(stopped)return;
    stopped=true;
    unsubscribe();
    Promise.resolve(api.stop(sessionId)).catch(()=>{});
    processor.onaudioprocess=null;
    processor.disconnect();
    silentGain.disconnect();
    if(audioContext.state!=="closed")audioContext.close().catch(()=>{});
  };
  const stopTrack=()=>{cleanup();originalStop()};
  try{Object.defineProperty(track,"stop",{configurable:true,value:stopTrack})}
  catch{track.addEventListener("ended",cleanup,{once:true})}
  processor.onaudioprocess=event=>{
    const output=event.outputBuffer.getChannelData(0);
    for(let index=0;index<output.length;index++){
      if(size){output[index]=ring[read];read=(read+1)%ring.length;size--}
      else output[index]=0;
    }
  };
  processor.connect(destination);
  silentGain.gain.value=0;
  processor.connect(silentGain);
  silentGain.connect(audioContext.destination);
  try{
    unsubscribe=api.subscribe(sessionId,pcm=>{
      const bytes=Uint8Array.from(pcm);
      if(bytes.byteLength%2)throw new Error("Invalid PulseAudio PCM frame");
      const samples=bytes.byteLength/2;
      if(samples>ring.length-size)throw new Error("Meeting audio renderer queue is full");
      const view=new DataView(bytes.buffer,bytes.byteOffset,bytes.byteLength);
      for(let index=0;index<samples;index++){
        ring[write]=view.getInt16(index*2,true)/32768;
        write=(write+1)%ring.length;
      }
      size+=samples;
    },message=>{
      console.error("Linux meeting audio capture stopped:",message);
      stopTrack();
      track.dispatchEvent(new Event("ended"));
    });
    await audioContext.resume();
    if(audioContext.state!=="running")throw new Error("Meeting audio context did not start");
    await api.start(sessionId);
    return destination.stream;
  }catch(error){
    stopTrack();
    throw error;
  }
};'''

HUB_BUNDLE_PATCHES = [
    Patch(
        "linux-meeting-audio-stream-adapter",
        r"^(\(\(\)=>\{)",
        r"\1" + HUB_MEETING_AUDIO_HELPER,
    ),
    Patch(
        "linux-meeting-audio-capture-sites",
        r"navigator\.mediaDevices\.getDisplayMedia\(\{audio:!0,video:!1\}\)",
        '(window.electron.platform.supportsLinuxMeetingSystemAudio?window.__whsprflowLinuxMeetingAudioStream():navigator.mediaDevices.getDisplayMedia({audio:!0,video:!1}))',
        expected=2,
    ),
    Patch(
        # Settings > System: below "Show Flow Bar at all times", and only while
        # it is off, offer to keep the bar hidden during dictation as well. The
        # page's shared switch handler rejects keys outside Wispr's list, so
        # the switch saves through the page's own prefs updater, the nearest
        # one destructured before the launch-at-login switch.
        "flow-bar-hidden-while-dictating-setting",
        rf'(\{{prefs:({ID}),updateUserPrefs:({ID})\}}=(?:(?!updateUserPrefs:).){{0,10000}}?'
        rf'\{{type:"switch",label:{ID}\("settings_system_launch_at_login"\),checked:\2\.user\.openAtLogin,[^{{}}]*\}},'
        rf'\{{type:"switch",id:"showFlowBar",.{{0,600}}?coachmark:\{{[^{{}}]*\}}\}},)',
        rf'\1...!0===\2.user.hideFlowBarPermanently?[{{type:"switch",id:"{HIDE_WHILE_DICTATING}",'
        r'label:"Hide while dictating",'
        r'description:"Keep the Flow Bar hidden while you dictate too. It still shows errors and meetings.",'
        rf'checked:!0===\2.user.{HIDE_WHILE_DICTATING},'
        rf'onSwitchChange:e=>\3({{{HIDE_WHILE_DICTATING}:e}})}}]:[],',
    ),
]

STATUS_BUNDLE_PATCHES = [
    Patch(
        # The bar animates and hit-tests from its effective state, so hiding
        # it there keeps dictation, sounds and the shortcuts running with the
        # bar faded out and clicks passing through. Errors and the meeting
        # pill stay visible: the pill carries the meeting controls and the
        # "Meeting still going?" prompt. The prefs are the nearest ones
        # destructured before the bar's state.
        "flow-bar-hidden-while-dictating",
        rf"(\{{prefs:({ID}),updateUserPrefs:{ID}\}}=(?:(?!updateUserPrefs:).){{0,8000}}?"
        rf"effectiveIndicatorState:({ID})\}}=\(0,{ID}\.useMemo\)\(\(\)=>)"
        rf"({ID}\(\{{indicatorState:{ID},meetingPhase:{ID}\}}\))(,\[{ID},{ID})(\]\))"
        rf"((?:(?!useMemo).){{0,800}}?\3===({ID})\.fw\.HIDDEN\))",
        rf"\1(whsprflowBar=>!0===\2.user.hideFlowBarPermanently&&!0===\2.user.{HIDE_WHILE_DICTATING}"
        r"&&!whsprflowBar.isMeetingCollapsed&&!whsprflowBar.showMeetingChrome"
        r"&&whsprflowBar.effectiveIndicatorState!==\8.fw.ERROR"
        r"?{...whsprflowBar,effectiveIndicatorState:\8.fw.HIDDEN}:whsprflowBar)(\4)"
        rf"\5,\2.user.hideFlowBarPermanently,\2.user.{HIDE_WHILE_DICTATING}\6\7",
    ),
]

# Modules the Linux layer reads at run time, located by the exports they
# declare (webpack's deterministic names) and a literal in their body.
MODULES = {
    "state": ({"RA", "ty"}, "isHelperProcessRunningManually"),
    "dictation": ({"ZZ"}, "statusLastUpdatedTime"),
    "preferences": ({"xB"}, "splitKeybinds"),
    "ipc": ({"Bn"}, None),
    "channels": ({"tv"}, "ShowToast"),
    "polish": ({"handlePolishUndo", "isPolishRunning"}, "Undo detected within"),
}

MODULE_HEAD = re.compile(r'(?<![\w$.])(\d+)\(([\w$]+),([\w$]+),([\w$]+)\)\{"use strict";')
WEBPACK_REQUIRE = re.compile(
    r"function ([\w$]+)\(e\)\{var ([\w$]+)=[\w$]+\[e\];if\(void 0!==\2\)return \2\.exports"
)
ENTRY_EXPORTS = re.compile(r"module\.exports=\{\}(?=\}\)\(\);\s*(?://# sourceMappingURL=\S+\s*)?$)")
POLISH_UNDO_GUARD = re.compile(
    rf"(?P<handler>{ID})=async\(\)=>\{{const (?P<owner>{ID})=\(0,(?P<owner_module>{ID})\.(?P<owner_getter>{ID})\)\(\);"
    rf"if\(!(?P<record>{ID})\|\|!(?P<started>{ID})\|\|(?P=owner)!==(?P<record_owner>{ID})\|\|!\(0,(?P<valid_module>{ID})\.(?P<valid_getter>{ID})\)\((?P=owner)\)\)return;"
    rf"const (?P<elapsed>{ID})=Date\.now\(\)-(?P=started)\.getTime\(\);"
    rf"if\((?P=elapsed)>(?P<limit_module>{ID})\.(?P<limit>{ID})\)return;const"
)


def modules(source):
    heads = list(MODULE_HEAD.finditer(source))
    for index, head in enumerate(heads):
        declaration = re.compile(
            rf"(?:{re.escape(head.group(4))}\.r\({re.escape(head.group(3))}\),)?"
            rf"{re.escape(head.group(4))}\.d\({re.escape(head.group(3))},\{{([^}}]*)\}}\)"
        ).match(source, head.end())
        if declaration:
            end = heads[index + 1].start() if index + 1 < len(heads) else len(source)
            names = {item.split(":")[0] for item in declaration.group(1).split(",")}
            yield head.group(1), names, source[head.start():end]


def export_integration(source, errors):
    available = list(modules(source))
    module = {}
    for name, (exports, literal) in MODULES.items():
        matches = [
            module_id
            for module_id, names, body in available
            if exports <= names and (literal is None or literal in body)
        ]
        if len(matches) != 1:
            errors.append(f"module '{name}': expected 1 match, found {len(matches)}")
        else:
            module[name] = matches[0]
    requires = WEBPACK_REQUIRE.findall(source)
    exports = ENTRY_EXPORTS.findall(source)
    if len(requires) != 1 or len(exports) != 1:
        errors.append(
            f"patch 'linux-integration-export': found {len(requires)} webpack require(s) "
            f"and {len(exports)} entry export(s), expected 1 of each"
        )
    if errors:
        return source
    module = {name: f"{requires[0][0]}({module_id})" for name, module_id in module.items()}
    integration = (
        "module.exports={linuxIntegration:{"
        f"getState:()=>{module['state']}.RA,"
        f"getDictationState:()=>{module['dictation']}.ZZ,"
        f"getPolishUndoDeadline:()=>{module['polish']}.getPolishUndoDeadline(),"
        f"isPolishRunning:()=>{module['polish']}.isPolishRunning(),"
        f"updatePreferences:e=>{module['preferences']}.xB(e),"
        f"notifyError:e=>{module['ipc']}.Bn({module['state']}.RA.hubWindow,"
        f'{module["channels"]}.tv.ShowToast,{{message:e,type:"error",timeoutMs:8000}})'
        "}}"
    )
    return ENTRY_EXPORTS.sub(integration, source)


def expose_polish_undo_deadline(source, errors):
    matches = [
        body
        for _module_id, exports, body in modules(source)
        if {"handlePolishUndo"} <= exports and "Undo detected within" in body
    ]
    if len(matches) != 1:
        errors.append(f"module 'polish': expected 1 undo handler, found {len(matches)}")
        return source

    body = matches[0]
    guard_matches = list(POLISH_UNDO_GUARD.finditer(body))
    if len(guard_matches) != 1:
        errors.append(
            f"patch 'linux-polish-undo-deadline': expected 1 native guard, found {len(guard_matches)}"
        )
        return source
    guard = guard_matches[0]
    names = guard.groupdict()
    if names["owner_module"] != names["valid_module"]:
        errors.append("patch 'linux-polish-undo-deadline': owner checks use different modules")
        return source

    export = re.compile(rf"handlePolishUndo:\(\)=>({ID})")
    exported = list(export.finditer(body))
    if len(exported) != 1 or exported[0].group(1) != names["handler"]:
        errors.append("patch 'linux-polish-undo-deadline': exported undo handler does not match its guard")
        return source
    if "getPolishUndoDeadline:" in body:
        errors.append("patch 'linux-polish-undo-deadline': deadline export already exists")
        return source

    module = names["owner_module"]
    deadline = (
        f"getPolishUndoDeadline=()=>{{const {names['owner']}=(0,{module}.{names['owner_getter']})();"
        f"if(!{names['record']}||!{names['started']}||{names['owner']}!=={names['record_owner']}||"
        f"!(0,{module}.{names['valid_getter']})({names['owner']}))return null;"
        f"const {names['elapsed']}=Date.now()-{names['started']}.getTime();"
        f"if({names['elapsed']}>{names['limit_module']}.{names['limit']})return null;"
        f"return Date.now()+Math.max(0,{names['limit_module']}.{names['limit']}-{names['elapsed']})}},"
    )
    body = body[: guard.start()] + deadline + body[guard.start() :]
    body, count = export.subn(
        lambda match: f"handlePolishUndo:()=>{match.group(1)},getPolishUndoDeadline:()=>getPolishUndoDeadline",
        body,
        count=1,
    )
    if count != 1:
        errors.append("patch 'linux-polish-undo-deadline': could not export the native guard")
        return source
    return source.replace(matches[0], body, 1)


def patch_status_alpha_cursor(source, errors):
    anchor = "ignoreMouseEventsWhenNotInAlphaRegion took"
    if source.count(anchor) != 1:
        errors.append(
            "patch 'status-alpha-wayland-cursor': expected one alpha-poll module, "
            f"found {source.count(anchor)}"
        )
        return source

    anchor_offset = source.index(anchor)
    module_pattern = re.compile(r"(?:^|[},])\d+\(e,t,n\)\{")
    starts = list(module_pattern.finditer(source[:anchor_offset]))
    end_match = module_pattern.search(source, anchor_offset)
    if not starts or not end_match:
        errors.append(
            "patch 'status-alpha-wayland-cursor': could not isolate the alpha-poll module"
        )
        return source

    start = starts[-1].start()
    end = end_match.start()
    module = source[start:end]
    export = re.search(rf"Bi:\(\)=>({ID})", module)
    if not export:
        errors.append(
            "patch 'status-alpha-wayland-cursor': alpha-poll export was not found"
        )
        return source

    window_match = re.search(
        rf"(?:^|[,;]){re.escape(export.group(1))}=\(({ID}),[^)]*\)=>", module
    )
    if not window_match:
        errors.append(
            "patch 'status-alpha-wayland-cursor': alpha-poll window parameter was not found"
        )
        return source

    window = window_match.group(1)
    cursor_pattern = re.compile(rf"({ID})\.screen\.getCursorScreenPoint\(\)")
    if len(list(cursor_pattern.finditer(module))) != 2:
        errors.append(
            "patch 'status-alpha-wayland-cursor': expected two global cursor reads"
        )
        return source

    module = cursor_pattern.sub(
        lambda match: (
            f"{window}.__wisprFlowStatusCursor?.()??"
            f"{match.group(1)}.screen.getCursorScreenPoint()"
        ),
        module,
    )
    return source[:start] + module + source[end:]


def patch(source):
    errors = []
    for item in PATCHES:
        regex = re.compile(item.pattern, re.S)
        count = len(regex.findall(source))
        if count != item.expected:
            errors.append(f"patch '{item.name}': expected {item.expected} match(es), found {count}")
            continue
        source = regex.sub(lambda match: match.expand(item.replacement), source)
    source = patch_status_alpha_cursor(source, errors)
    source = expose_polish_undo_deadline(source, errors)
    return export_integration(source, errors), errors


def patch_sources(source, patches, errors):
    for item in patches:
        regex = re.compile(item.pattern, re.S)
        count = len(regex.findall(source))
        if count != item.expected:
            errors.append(f"patch '{item.name}': expected {item.expected} match(es), found {count}")
            continue
        source = regex.sub(lambda match: match.expand(item.replacement), source)
    return source


def patch_application(bundle, app_dir):
    errors = []
    patched_bundle, bundle_errors = patch(bundle.read_text(encoding="utf-8", errors="surrogateescape"))
    errors.extend(bundle_errors)
    patched_files = {bundle: patched_bundle}
    preload = app_dir / ".webpack/renderer/hub/preload.js"
    hub = app_dir / ".webpack/renderer/hub/index.js"
    status = app_dir / ".webpack/renderer/status/index.js"
    for path, patches in (
        (preload, HUB_PRELOAD_PATCHES),
        (hub, HUB_BUNDLE_PATCHES),
        (status, STATUS_BUNDLE_PATCHES),
    ):
        if not path.is_file():
            errors.append(f"patch input '{path}': file is missing")
            continue
        source = path.read_text(encoding="utf-8", errors="surrogateescape")
        patched = patch_sources(source, patches, errors)
        patched_files[path] = patched
    return patched_files, errors


def write_atomically(files):
    staged = []
    try:
        for path, content in files.items():
            mode = stat.S_IMODE(path.stat().st_mode)
            descriptor, temporary = tempfile.mkstemp(prefix=f".{path.name}.", dir=path.parent)
            with os.fdopen(descriptor, "w", encoding="utf-8", errors="surrogateescape") as stream:
                stream.write(content)
                stream.flush()
                os.fsync(stream.fileno())
            os.chmod(temporary, mode)
            staged.append((Path(temporary), path))
        for temporary, path in staged:
            os.replace(temporary, path)
    finally:
        for temporary, _path in staged:
            temporary.unlink(missing_ok=True)


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--check", action="store_true", help="report without writing")
    parser.add_argument(
        "--app-dir",
        type=Path,
        help="also patch the Hub preload and renderer bundles in this extracted app",
    )
    parser.add_argument("bundle", type=Path)
    args = parser.parse_args()
    if args.app_dir:
        files, errors = patch_application(args.bundle, args.app_dir)
        patched = files.get(args.bundle)
    else:
        source = args.bundle.read_text(encoding="utf-8", errors="surrogateescape")
        patched, errors = patch(source)
    for error in errors:
        print(f"ERROR: {error}", file=sys.stderr)
    if errors:
        print("Linux patches do not apply; no files were changed.", file=sys.stderr)
        return 1
    if not args.check:
        if args.app_dir:
            write_atomically({path: content for path, content in files.items() if content is not None})
        else:
            write_atomically({args.bundle: patched})
    print(f"Linux patches apply to {args.bundle}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
