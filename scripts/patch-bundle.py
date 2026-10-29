#!/usr/bin/env python3
"""Adapt the Wispr Flow main bundle (.webpack/main/index.js) to Linux.

Every patch is anchored on string literals and on webpack's deterministic
export names, never on minifier-assigned local aliases or module ids, so the
same patch set keeps applying across Wispr releases. Each anchor must match
exactly the expected number of times; otherwise the patch is reported by name
and nothing is written.

Usage:
  patch-bundle.py BUNDLE          patch BUNDLE in place
  patch-bundle.py --check BUNDLE  only report whether every patch applies
"""

import argparse
import re
import sys
from pathlib import Path
from typing import NamedTuple

ID = r"[\w$]+"
ELECTRON_APP = 'require("electron").app'
USER_DATA = f'{ELECTRON_APP}.getPath("userData")'


class Patch(NamedTuple):
    name: str
    pattern: str
    replacement: str
    expected: int = 1
    # The patch is required only when the bundle contains this literal, for
    # code that does not exist in every release.
    only_if: str | None = None


PATCHES = [
    Patch(
        # The macOS "move to Applications" check returns early only on
        # Windows; on Linux it would inspect a bundle path that never exists.
        "skip-macos-install-location-check",
        rf"(=(?:async)?\(\)=>\{{if\(){ID}\.H8(\)return!1;const {ID}={ID}\.app\.getAppPath\(\)[,;])"
        r"(?=.{0,900}?App is not in the Applications folder)",
        r'\1"darwin"!==process.platform\2',
        only_if="App is not in the Applications folder",
    ),
    Patch(
        # The Hub is transparent only on macOS, where vibrancy paints it.
        "opaque-hub-window",
        rf'(title:"Flow Hub",[^{{}}]*?show:!1,)transparent:{ID}\.tD,',
        r'\1transparent:!1,backgroundColor:"#ffffff",',
    ),
    Patch(
        "focusable-hub-window",
        r'(title:"Flow Hub",.{0,700}?\}),focusable:!1\}',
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
        rf'{ID}\(\)\.join\({ID}\(\)\.homedir\(\),"Library","Application Support","Wispr Flow","session\.json"\),'
        rf'{ID}\?{ID}\(\)\.join\(process\.env\.APPDATA\|\|"","Wispr Flow"\):'
        rf'{ID}\(\)\.join\({ID}\(\)\.homedir\(\),"Library","Application Support","Wispr Flow"\)\)',
        rf"\1{USER_DATA}",
    ),
    Patch(
        "linux-helper-path",
        rf"(=\(\)=>)({ID}\.tD\?{ID}\.ty\.isHelperProcessRunningManually\?)",
        r'\1"linux"===process.platform?require("path").join(process.resourcesPath,"linux-helper-launcher"):\2',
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
        rf'({ID}\.H8)(\)\{{const {ID}={ID}\((?:process\.argv|{ID})\.find\({ID}=>{ID}\.startsWith\("wispr-flow:"\))',
        r'\1||"linux"===process.platform\2',
        expected=2,
    ),
    Patch(
        # Wayland ignores client positioning, so the Linux layer needs the
        # status overlay and the bounds the app computed for it.
        "status-window-created-event",
        rf"(({ID})={ID}\({ID}\),({ID})=new {ID}\.BrowserWindow\(\{{\.\.\.\2,show:!1,[^;]*?"
        rf'title:"Flow Status Indicator"[^;]*?\}}\);let {ID};)',
        rf'\1{ELECTRON_APP}.emit("wispr-linux-status-window-created",\3,\2);',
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
}

MODULE_HEAD = re.compile(r'(?<![\w$.])(\d+)\(([\w$]+),([\w$]+),([\w$]+)\)\{"use strict";')
WEBPACK_REQUIRE = re.compile(
    r"function ([\w$]+)\(e\)\{var ([\w$]+)=[\w$]+\[e\];if\(void 0!==\2\)return \2\.exports"
)
ENTRY_EXPORTS = re.compile(r"module\.exports=\{\}(?=\}\)\(\);\s*(?://# sourceMappingURL=\S+\s*)?$)")


def modules(source):
    heads = list(MODULE_HEAD.finditer(source))
    for index, head in enumerate(heads):
        declaration = re.compile(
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
        f"updatePreferences:e=>{module['preferences']}.xB(e),"
        f"notifyError:e=>{module['ipc']}.Bn({module['state']}.RA.hubWindow,"
        f'{module["channels"]}.tv.ShowToast,{{message:e,type:"error",timeoutMs:8000}})'
        "}}"
    )
    return ENTRY_EXPORTS.sub(integration, source)


def patch(source):
    errors = []
    for item in PATCHES:
        if item.only_if is not None and item.only_if not in source:
            continue
        regex = re.compile(item.pattern, re.S)
        count = len(regex.findall(source))
        if count != item.expected:
            errors.append(f"patch '{item.name}': expected {item.expected} match(es), found {count}")
            continue
        source = regex.sub(item.replacement, source)
    return export_integration(source, errors), errors


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("--check", action="store_true", help="report without writing")
    parser.add_argument("bundle", type=Path)
    args = parser.parse_args()
    source = args.bundle.read_text(encoding="utf-8", errors="surrogateescape")
    patched, errors = patch(source)
    for error in errors:
        print(f"ERROR: {error}", file=sys.stderr)
    if errors:
        print("Linux patches do not apply; the bundle was left untouched.", file=sys.stderr)
        return 1
    if not args.check:
        args.bundle.write_text(patched, encoding="utf-8", errors="surrogateescape")
    print(f"Linux patches apply to {args.bundle}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
