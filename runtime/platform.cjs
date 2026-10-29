const {
  app,
  clipboard,
  globalShortcut,
  systemPreferences,
} = require("electron");
const { execFile, execFileSync, spawn } = require("node:child_process");
const { createConnection } = require("node:net");
const { createInterface } = require("node:readline");
const { promisify } = require("node:util");
const { join } = require("node:path");
const os = require("node:os");
const execute = promisify(execFile);
// Must match the installed wispr-flow.desktop; see linux-main.cjs.
const appId = "wispr-flow";
const pause = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

const keyNames = new Map([
  [8, "BackSpace"],
  [9, "Tab"],
  [13, "Return"],
  [27, "Escape"],
  [32, "space"],
  [33, "Page_Up"],
  [34, "Page_Down"],
  [35, "End"],
  [36, "Home"],
  [37, "Left"],
  [38, "Up"],
  [39, "Right"],
  [40, "Down"],
  [46, "Delete"],
  [91, "Super"],
  [92, "Super"],
  [160, "Shift"],
  [161, "Shift"],
  [162, "Control"],
  [163, "Control"],
  [164, "Alt"],
  [165, "Alt"],
]);

function accelerator(shortcut) {
  const names = shortcut.split("+").map((part) => {
    const code = Number(part);
    if (keyNames.has(code)) return keyNames.get(code);
    if (code >= 48 && code <= 90) return String.fromCharCode(code);
    if (code >= 112 && code <= 135) return `F${code - 111}`;
    return null;
  });
  if (names.some((name) => name === null)) return null;
  // Compositor bindings and Electron accelerators both need a non-modifier key.
  if (
    names.every((name) => ["Shift", "Control", "Alt", "Super"].includes(name))
  )
    return null;
  const aliases = {
    space: "Space",
    Return: "Return",
    BackSpace: "Backspace",
    Page_Up: "PageUp",
    Page_Down: "PageDown",
  };
  return [...new Set(names)].map((name) => aliases[name] ?? name).join("+");
}

// Terminals paste with Ctrl+Shift+V.
const terminalClasses = new Set([
  "alacritty",
  "com.mitchellh.ghostty",
  "dev.warp.warp",
  "foot",
  "kitty",
  "org.wezfurlong.wezterm",
  "urxvt",
  "xterm",
]);

const ideApplicationClasses = new Set([
  "code",
  "code - insiders",
  "code - oss",
  "codium",
  "com.microsoft.vscode",
  "com.todesktop.230313mzl4w4u92",
  "cursor",
  "vscodium",
]);

function isTerminal(windowClass) {
  const name = windowClass.toLowerCase();
  return terminalClasses.has(name) || name.includes("terminal");
}

function keycode(input) {
  const fixed = {
    ControlLeft: 162,
    ControlRight: 163,
    AltLeft: 164,
    AltRight: 165,
    ShiftLeft: 160,
    ShiftRight: 161,
    MetaLeft: 91,
    MetaRight: 92,
    Space: 32,
    Escape: 27,
    Enter: 13,
    Tab: 9,
    Backspace: 8,
    Delete: 46,
    ArrowLeft: 37,
    ArrowUp: 38,
    ArrowRight: 39,
    ArrowDown: 40,
  };
  if (fixed[input.code]) return fixed[input.code];
  if (/^Key[A-Z]$/.test(input.code)) return input.code.charCodeAt(3);
  if (/^Digit[0-9]$/.test(input.code)) return input.code.charCodeAt(5);
  if (/^F\d+$/.test(input.code)) return 111 + Number(input.code.slice(1));
  return null;
}

function install(integration) {
  const resources = process.resourcesPath;
  const x11Input = join(resources, "bin/linux-x11-input");
  const atspiText = join(resources, "bin/linux-atspi-text");
  const waylandInput = "wtype";
  const waylandClipboard = "wl-copy";
  const waylandShortcuts = join(resources, "bin/linux-wayland-shortcuts");
  let helper = null;
  let portal = null;
  let flowFetchEnabled = false;
  let helperIntervalsRunning = false;
  let clipboardPoll = null;
  let clipboardHasBaseline = false;
  let lastClipboardText = null;
  let clipboardWritesInProgress = 0;
  let shuttingDown = false;
  let shortcutsReady = false;
  let shortcutSignature = "";
  let registrationQueue = Promise.resolve();
  // Pastes and synthetic keys share the clipboard and the keyboard, so each
  // one finishes, including the clipboard restore, before the next starts.
  let inputQueue = Promise.resolve();
  let keyIndex = 0;
  const registered = new Set();
  const pressed = new Set();
  const metadataKeys = new Set(["uuid", "sentryTrace", "sentryBaggage"]);
  const send = (message) => {
    if (helper?.connected) helper.send(message);
  };
  const event = (name, payload) =>
    send({ type: "event", name, body: { payload } });
  const shouldRunClipboardMonitor = () =>
    flowFetchEnabled &&
    helperIntervalsRunning &&
    !shuttingDown &&
    helper?.connected === true;
  function readClipboardText() {
    try {
      return clipboard.readText();
    } catch {
      return null;
    }
  }
  function clipboardUrl(text) {
    if (
      (!text.startsWith("http://") && !text.startsWith("https://")) ||
      /[\r\n]/.test(text)
    )
      return null;
    try {
      const url = new URL(text);
      if (url.protocol !== "http:" && url.protocol !== "https:") return null;
      return text;
    } catch {
      return null;
    }
  }
  function observeClipboardText(text) {
    if (!clipboardHasBaseline) {
      lastClipboardText = text;
      clipboardHasBaseline = true;
      return;
    }
    if (text === lastClipboardText) return;
    lastClipboardText = text;
    if (clipboardWritesInProgress > 0 || !text) return;
    const url = clipboardUrl(text);
    if (url) event("ClipboardChanged", { text: url });
  }
  function seedClipboardBaseline() {
    const text = readClipboardText();
    clipboardHasBaseline = text !== null;
    lastClipboardText = text;
  }
  function pollClipboard() {
    if (!shouldRunClipboardMonitor()) {
      stopClipboardMonitor();
      return;
    }
    const text = readClipboardText();
    if (text !== null) observeClipboardText(text);
  }
  function startClipboardMonitor() {
    if (!shouldRunClipboardMonitor()) return;
    if (clipboardPoll) return;
    seedClipboardBaseline();
    clipboardPoll = setInterval(pollClipboard, 250);
    clipboardPoll.unref?.();
  }
  function stopClipboardMonitor() {
    if (clipboardPoll) clearInterval(clipboardPoll);
    clipboardPoll = null;
    clipboardHasBaseline = false;
    lastClipboardText = null;
  }
  function refreshClipboardMonitor() {
    if (shouldRunClipboardMonitor()) startClipboardMonitor();
    else stopClipboardMonitor();
  }
  function resetClipboardMonitorForHelper(child) {
    if (helper !== child) return;
    flowFetchEnabled = false;
    helperIntervalsRunning = false;
    stopClipboardMonitor();
  }
  let mediaProcess = null;
  let mediaBuffer = "";
  let mediaState = null;
  function startMediaService() {
    if (mediaProcess) return;
    let child;
    try {
      child = spawn(process.execPath, [join(resources, "linux-media.cjs")], {
        detached: true,
        env: {
          ...process.env,
          ELECTRON_RUN_AS_NODE: "1",
          WISPR_FLOW_MEDIA_PARENT_PID: String(process.pid),
          WISPR_FLOW_MEDIA_BINARY: process.execPath,
        },
        stdio: ["pipe", "pipe", "ignore"],
      });
    } catch (error) {
      console.error(`Linux media service failed to start: ${error.message}`);
      return;
    }
    mediaProcess = child;
    child.unref();
    child.stdin.on("error", () => {});
    child.stdout.setEncoding("utf8");
    child.stdout.on("data", (chunk) => {
      mediaBuffer += chunk;
      for (let end; (end = mediaBuffer.indexOf("\n")) !== -1; ) {
        const line = mediaBuffer.slice(0, end);
        mediaBuffer = mediaBuffer.slice(end + 1);
        try {
          const message = JSON.parse(line);
          const payload = message.payload;
          if (
            message.type === "media-state" &&
            typeof payload?.isKnownMediaPlaying === "boolean" &&
            typeof payload?.isMediaPausable === "boolean" &&
            typeof payload?.isMediaPlaying === "boolean"
          ) {
            mediaState = {
              isKnownMediaPlaying: payload.isKnownMediaPlaying,
              isMediaPausable: payload.isMediaPausable,
              isMediaPlaying: payload.isMediaPlaying,
            };
            event("IsMediaPlayingUpdate", mediaState);
          }
        } catch {
          console.error("Linux media service sent an invalid event");
        }
      }
    });
    child.once("error", (error) => {
      if (mediaProcess === child) mediaProcess = null;
      console.error(`Linux media service failed: ${error.message}`);
    });
    child.once("close", () => {
      if (mediaProcess === child) mediaProcess = null;
    });
  }
  function sendMediaCommand(command) {
    if (!mediaProcess?.stdin.writable || mediaProcess.stdin.destroyed) return;
    mediaProcess.stdin.write(`${JSON.stringify(command)}\n`);
  }
  function startMediaForDictation() {
    const user = integration.getState().prefs?.user;
    if (user?.shouldMuteAudio !== true && user?.shouldPauseAudio !== true) return;
    startMediaService();
    if (mediaState) event("IsMediaPlayingUpdate", mediaState);
    sendMediaCommand({
      type: "start",
      muteAudio: user?.shouldMuteAudio === true,
      pauseAudio: user?.shouldPauseAudio === true,
      ownerPid: process.pid,
    });
  }
  function stopMediaForDictation() {
    sendMediaCommand({ type: "stop" });
  }
  function shutdownMediaService() {
    if (!mediaProcess?.stdin.writable || mediaProcess.stdin.destroyed) return;
    sendMediaCommand({ type: "shutdown" });
    mediaProcess.stdin.end();
  }
  // The Windows helper asks the app to play the dictation cues; the app plays
  // them in the Hub without consulting the sound preference itself. These two
  // messages carry a bare boolean instead of a payload object.
  const playSound = (name) => {
    if (integration.getState().prefs?.user.enableSounds !== false)
      send({ type: "event", name, body: true });
  };
  app.once("before-quit", () => {
    shuttingDown = true;
    stopClipboardMonitor();
    shutdownMediaService();
  });

  function emitKeys(codes, release) {
    for (const code of release ? [...codes].reverse() : codes) {
      if (release) pressed.delete(code);
      else pressed.add(code);
      event("KeypressEvent", {
        eventType: release ? "key_event_release" : "key_event_press",
        key: code,
        index: ++keyIndex,
      });
    }
  }

  async function activeApp() {
    if (process.env.HYPRLAND_INSTANCE_SIGNATURE) {
      const { stdout } = await execute("hyprctl", ["-j", "activewindow"], {
        timeout: 1000,
      });
      const window = JSON.parse(stdout);
      return {
        appName: window.class ?? "",
        bundleId: window.class ?? "",
        url: "",
        windowTitle: window.title ?? "",
        address: window.address,
        processId: Number.isSafeInteger(window.pid) ? window.pid : undefined,
      };
    }
    const { stdout } = await execute(x11Input, ["active"], { timeout: 1000 });
    const [name, title, windowId] = stdout.split("\0");
    return {
      appName: name,
      bundleId: name,
      url: "",
      windowTitle: title,
      windowId,
    };
  }

  function serializeInput(operation) {
    const result = inputQueue.then(operation);
    inputQueue = result.catch(() => {});
    return result;
  }

  function unavailableTextBoxInfo(accessibilityIsFunctioning = false) {
    return {
      accessibilityIsFunctioning,
      afterText: "",
      beforeText: "",
      contents: "",
      couldNotGetTextBoxInfo: true,
      isEditable: false,
      selectedText: "",
    };
  }

  function emptySelectedText() {
    return { afterText: "", beforeText: "", contents: "", selectedText: "" };
  }

  async function focusedWaylandProcessId() {
    try {
      const { stdout } = await execute("hyprctl", ["-j", "activewindow"], {
        timeout: 50,
      });
      const pid = JSON.parse(stdout).pid;
      return Number.isSafeInteger(pid) && pid > 0 ? pid : null;
    } catch {
      return null;
    }
  }

  async function focusedWaylandWindow() {
    try {
      const { stdout } = await execute("hyprctl", ["-j", "activewindow"], {
        timeout: 50,
      });
      const window = JSON.parse(stdout);
      if (
        !Number.isSafeInteger(window.pid) ||
        window.pid <= 0 ||
        typeof window.address !== "string" ||
        !window.address
      )
        return null;
      return { address: window.address, processId: window.pid };
    } catch {
      return null;
    }
  }

  async function readAtspiUrl(info) {
    if (!integration.getState().prefs?.user?.useAxContext) return "";

    const isHyprland = Boolean(process.env.HYPRLAND_INSTANCE_SIGNATURE);
    let args = ["url"];
    if (isHyprland) {
      if (
        !Number.isSafeInteger(info.processId) ||
        info.processId <= 0 ||
        typeof info.address !== "string" ||
        !info.address
      )
        return "";
      const focused = await focusedWaylandWindow();
      if (
        focused?.processId !== info.processId ||
        focused.address !== info.address
      )
        return "";
      args = ["url", String(info.processId), ""];
    } else {
      if (typeof info.windowId !== "string" || !/^\d+$/.test(info.windowId))
        return "";
      args = ["url", "", info.windowId];
    }

    try {
      const { stdout } = await execute(atspiText, args, {
        encoding: "utf8",
        maxBuffer: 256 * 1024,
        timeout: 150,
        killSignal: "SIGKILL",
      });
      const value = JSON.parse(stdout);
      if (typeof value.url !== "string") return "";
      if (isHyprland) {
        const focused = await focusedWaylandWindow();
        if (
          focused?.processId !== info.processId ||
          focused.address !== info.address
        )
          return "";
      }
      return value.url;
    } catch {
      return "";
    }
  }

  async function readAtspiIdeContext(info) {
    if (!integration.getState().prefs?.user?.useAxContext) return null;

    const isHyprland = Boolean(process.env.HYPRLAND_INSTANCE_SIGNATURE);
    let args = ["ide"];
    if (isHyprland) {
      if (
        !Number.isSafeInteger(info.processId) ||
        info.processId <= 0 ||
        typeof info.address !== "string" ||
        !info.address
      )
        return null;
      const focused = await focusedWaylandWindow();
      if (
        focused?.processId !== info.processId ||
        focused.address !== info.address
      )
        return null;
      args.push(String(info.processId));
    } else {
      if (typeof info.windowId !== "string" || !/^\d+$/.test(info.windowId))
        return null;
      args.push("", info.windowId);
    }

    try {
      const { stdout } = await execute(atspiText, args, {
        encoding: "utf8",
        maxBuffer: 256 * 1024,
        timeout: 250,
        killSignal: "SIGKILL",
      });
      const value = JSON.parse(stdout);
      if (
        !Array.isArray(value.fileNames) ||
        !Array.isArray(value.textAreaContents) ||
        value.fileNames.length !== 1 ||
        value.textAreaContents.length !== 1 ||
        typeof value.fileNames[0] !== "string" ||
        Array.from(value.fileNames[0]).length > 512 ||
        typeof value.textAreaContents[0] !== "string" ||
        Array.from(value.textAreaContents[0]).length > 6000 ||
        (value.screenReaderMode !== undefined &&
          typeof value.screenReaderMode !== "boolean")
      )
        return null;

      if (isHyprland) {
        const focused = await focusedWaylandWindow();
        if (
          focused?.processId !== info.processId ||
          focused.address !== info.address
        )
          return null;
      }
      return {
        fileNames: value.fileNames,
        textAreaContents: value.textAreaContents,
        ...(value.screenReaderMode === true ? { screenReaderMode: true } : {}),
      };
    } catch {
      return null;
    }
  }

  async function readAtspiText(mode, expectedProcessId) {
    if (!integration.getState().prefs?.user?.useAxContext) return null;

    const isHyprland = Boolean(process.env.HYPRLAND_INSTANCE_SIGNATURE);
    let processId = expectedProcessId;
    if (isHyprland && !Number.isSafeInteger(processId))
      processId = await focusedWaylandProcessId();
    if (isHyprland && (!Number.isSafeInteger(processId) || processId <= 0))
      return null;

    const args = [mode];
    if (isHyprland) args.push(String(processId));
    const { stdout } = await execute(atspiText, args, {
      encoding: "utf8",
      maxBuffer: 256 * 1024,
      timeout: 150,
      killSignal: "SIGKILL",
    });
    const value = JSON.parse(stdout);

    if (isHyprland && (await focusedWaylandProcessId()) !== processId) return null;

    const stringFields = ["afterText", "beforeText", "contents", "selectedText"];
    if (stringFields.some((field) => typeof value[field] !== "string")) return null;
    if (mode === "selection")
      return {
        afterText: value.afterText,
        beforeText: value.beforeText,
        contents: value.contents,
        selectedText: value.selectedText,
      };
    if (
      typeof value.accessibilityIsFunctioning !== "boolean" ||
      typeof value.couldNotGetTextBoxInfo !== "boolean" ||
      typeof value.isEditable !== "boolean"
    )
      return null;
    return {
      accessibilityIsFunctioning: value.accessibilityIsFunctioning,
      afterText: value.afterText,
      beforeText: value.beforeText,
      contents: value.contents,
      couldNotGetTextBoxInfo: value.couldNotGetTextBoxInfo,
      isEditable: value.isEditable,
      selectedText: value.selectedText,
    };
  }

  async function getTextBoxInfo(expectedProcessId) {
    try {
      return (
        (await readAtspiText("context", expectedProcessId)) ??
        unavailableTextBoxInfo()
      );
    } catch {
      return unavailableTextBoxInfo();
    }
  }

  async function getSelectedText(copyMode) {
    if (copyMode !== undefined && copyMode !== "slack")
      return emptySelectedText();
    try {
      return (await readAtspiText("selection")) ?? emptySelectedText();
    } catch {
      return emptySelectedText();
    }
  }

  // A shortcut service that goes away never reports its key-ups; without
  // them the app would keep recording and report the keys as still held.
  function releasePressedKeys() {
    if (pressed.size) emitKeys([...pressed], true);
  }

  function registerShortcuts() {
    registrationQueue = registrationQueue.then(
      configureShortcuts,
      configureShortcuts,
    );
    return registrationQueue;
  }

  async function configureShortcuts() {
    const state = integration.getState();
    let shortcuts = state.prefs?.user.shortcuts ?? {};
    // Upstream defaults bind the Mac Fn key, which has no Linux accelerator.
    if (
      Object.keys(shortcuts).some((shortcut) =>
        shortcut.split("+").includes("-1"),
      )
    ) {
      shortcuts = {
        "162+164+68": "ptt",
        "162+164+32": "popo",
        "162+164+86": "paste_last_text",
        "162+164+67": "copy_last_text",
      };
      integration.updatePreferences({ shortcuts });
    }
    if (!Object.values(shortcuts).includes("ptt")) {
      shortcuts = { ...shortcuts, "162+164+68": "ptt" };
      integration.updatePreferences({ shortcuts });
    }
    const signature = JSON.stringify(shortcuts);
    if (signature === shortcutSignature && (shortcutsReady || portal)) return;
    shortcutSignature = signature;
    if (
      Object.entries(shortcuts).some(
        ([shortcut, action]) =>
          !["dismiss", "paste_event", "copy_event", "undo"].includes(action) &&
          !accelerator(shortcut),
      )
    ) {
      integration.notifyError(
        "Algún atajo solo usa modificadores o teclas que Linux no admite. Cámbialo en Ajustes.",
      );
    }
    shortcutsReady = false;
    if (!process.env.WAYLAND_DISPLAY) {
      for (const shortcut of registered) globalShortcut.unregister(shortcut);
    }
    registered.clear();
    if (portal) {
      const previous = portal;
      portal = null;
      releasePressedKeys();
      await new Promise((resolve) => {
        previous.once("close", resolve);
        previous.kill();
      });
    }
    if (process.env.WAYLAND_DISPLAY) {
      const bindings = new Map();
      const args = [appId];
      const hyprland = Boolean(process.env.HYPRLAND_INSTANCE_SIGNATURE);
      const existing = hyprland
        ? JSON.parse(
            execFileSync("hyprctl", ["-j", "binds"], {
              encoding: "utf8",
              timeout: 1000,
            }),
          )
        : [];
      const descriptions = {
        ptt: "Hold to dictate",
        popo: "Start or stop dictation",
        paste_last_text: "Paste the last transcript",
        copy_last_text: "Copy the last transcript",
      };
      for (const [shortcut, action] of Object.entries(shortcuts)) {
        if (["dismiss", "paste_event", "copy_event", "undo"].includes(action))
          continue;
        const binding = accelerator(shortcut);
        if (!binding) continue;
        const parts = binding.split("+");
        const mask = parts.reduce(
          (total, part) =>
            total | { Shift: 1, Control: 4, Alt: 8, Super: 64 }[part],
          0,
        );
        const key = parts.find(
          (part) => !["Shift", "Control", "Alt", "Super"].includes(part),
        );
        if (
          existing.some(
            (entry) =>
              entry.modmask === mask &&
              entry.key?.toLowerCase() === key?.toLowerCase(),
          )
        ) {
          integration.notifyError(
            `El atajo ${binding} ya está en uso. Cámbialo en Ajustes.`,
          );
          continue;
        }
        const trigger = binding
          .split("+")
          .map(
            (part) =>
              ({ Control: "CTRL", Alt: "ALT", Shift: "SHIFT", Super: "LOGO" })[
                part
              ] ?? part,
          )
          .join("+");
        bindings.set(shortcut, shortcut.split("+").map(Number));
        args.push(
          shortcut,
          trigger,
          descriptions[action] ?? `Wispr Flow: ${action}`,
        );
      }
      const child = spawn(waylandShortcuts, args, {
        stdio: ["ignore", "pipe", "pipe"],
        env: {
          ...process.env,
          ...(hyprland ? { WISPR_FLOW_HYPRLAND_BINDINGS: "1" } : {}),
        },
      });
      portal = child;
      let childReady = false;
      createInterface({ input: child.stdout }).on("line", (line) => {
        if (portal !== child) return;
        const [type, id] = line.split("\t");
        if (type === "bound") registered.add(id);
        if (type === "ready") {
          childReady = true;
          shortcutsReady = registered.size > 0;
          console.log(`Wayland shortcuts registered: ${registered.size}`);
        }
        const codes = bindings.get(id);
        if (codes && (type === "press" || type === "release"))
          emitKeys(codes, type === "release");
        if (type === "release" && shortcuts[id] === "copy_last_text") {
          const text = integration.getState().lastTranscription;
          if (text) {
            try {
              copyWaylandText(text);
            } catch (error) {
              integration.notifyError(error.message);
            }
          }
        }
      });
      child.stderr.on("data", (data) => console.error(data.toString().trim()));
      child.on("error", (error) =>
        console.error(`Wayland shortcut service failed: ${error.message}`),
      );
      child.once("close", () => {
        if (portal !== child) return;
        portal = null;
        shortcutsReady = false;
        releasePressedKeys();
        // Re-register after an unexpected exit of a service that had worked;
        // one that never registered (for example, a denied permission) would
        // only fail again.
        if (childReady) {
          shortcutSignature = "";
          setTimeout(
            () =>
              registerShortcuts().catch((error) =>
                console.error(
                  `Linux shortcut recovery failed: ${error.message}`,
                ),
              ),
            5000,
          );
        }
      });
      return;
    }
    for (const [shortcut, action] of Object.entries(shortcuts)) {
      if (["dismiss", "paste_event", "copy_event", "undo"].includes(action))
        continue;
      const binding = accelerator(shortcut);
      if (!binding) continue;
      const bound = globalShortcut.register(binding, async () => {
        const codes = shortcut.split("+").map(Number);
        if (codes.every((code) => pressed.has(code))) return;
        emitKeys(codes, false);
        const symbols = binding.split("+").map(
          (key) =>
            ({
              Control: "Control_L",
              Alt: "Alt_L",
              Shift: "Shift_L",
              Super: "Super_L",
              Space: "space",
            })[key] ?? key,
        );
        try {
          await execute(x11Input, ["release", ...symbols], { timeout: 245000 });
        } catch (error) {
          console.error(`Linux shortcut release failed: ${error.message}`);
        } finally {
          emitKeys(codes, true);
        }
      });
      if (bound) registered.add(binding);
      else console.error(`Linux shortcut could not be registered: ${binding}`);
    }
    shortcutsReady = registered.size > 0;
    console.log(`Linux shortcuts registered: ${[...registered].join(", ")}`);
  }

  async function simulateKey(payload) {
    const name =
      keyNames.get(payload.keycode) ??
      (payload.keycode >= 48 && payload.keycode <= 90
        ? String.fromCharCode(payload.keycode)
        : null);
    if (!name) throw new Error(`Unsupported Linux keycode: ${payload.keycode}`);
    const modifiers = payload.flags.map((flag) => {
      const modifier = {
        ctrl: "ctrl",
        control: "ctrl",
        shift: "shift",
        alt: "alt",
        option: "alt",
        super: "logo",
        cmd: "logo",
        command: "logo",
      }[flag.toLowerCase()];
      if (!modifier) throw new Error(`Unsupported Linux key modifier: ${flag}`);
      return modifier;
    });
    if (process.env.WAYLAND_DISPLAY) {
      await execute(
        waylandInput,
        [
          ...modifiers.flatMap((modifier) => ["-M", modifier]),
          "-k",
          name,
          ...[...modifiers].reverse().flatMap((modifier) => ["-m", modifier]),
        ],
        { timeout: 3000 },
      );
    } else {
      await execute(
        x11Input,
        [
          "key",
          ...modifiers.map(
            (modifier) =>
              ({
                ctrl: "Control_L",
                shift: "Shift_L",
                alt: "Alt_L",
                logo: "Super_L",
              })[modifier],
          ),
          name,
        ],
        { timeout: 3000 },
      );
    }
  }

  async function paste(payload) {
    const start = performance.now();
    const previous = {
      text: clipboard.readText(),
      html: clipboard.readHTML(),
      rtf: clipboard.readRTF(),
      image: clipboard.readImage(),
    };
    // Polling during paste would mistake the app's temporary text, or the
    // clipboard restore, for a user copy.
    clipboardWritesInProgress += 1;
    try {
      const target = await activeApp();
      const terminal = isTerminal(target.bundleId);
      clipboard.write({
        text: payload.text,
        ...(payload.htmlText ? { html: payload.htmlText } : {}),
      });
      if (process.env.WAYLAND_DISPLAY) {
        // A background Wayland client cannot claim wl_data_device's selection
        // without an input serial. wl-copy uses the compositor's data-control
        // protocol, so the real clipboard is ready before the paste keystroke.
        copyWaylandText(payload.text);
        await execute(
          waylandInput,
          [
            "-M",
            "ctrl",
            ...(terminal ? ["-M", "shift"] : []),
            "-k",
            "v",
            ...(terminal ? ["-m", "shift"] : []),
            "-m",
            "ctrl",
          ],
          { timeout: 3000 },
        );
      } else {
        await execute(
          x11Input,
          terminal ? ["key", "Control_L", "Shift_L", "v"] : ["paste"],
          { timeout: 3000 },
        );
      }
      event("PasteOutcome", {
        pasteId: payload.pasteId,
        success: true,
        timeElapsedMs: performance.now() - start,
      });
      if (!process.env.WAYLAND_DISPLAY) {
        await pause(400);
        if (clipboard.readText() === payload.text) clipboard.write(previous);
      }
    } catch (error) {
      event("PasteOutcome", {
        pasteId: payload.pasteId,
        success: false,
        reason: error.message,
        timeElapsedMs: performance.now() - start,
      });
      throw error;
    } finally {
      const currentText = readClipboardText();
      clipboardHasBaseline = currentText !== null;
      lastClipboardText = currentText;
      clipboardWritesInProgress -= 1;
    }
  }

  function copyWaylandText(text) {
    execFileSync(waylandClipboard, ["--type", "text/plain;charset=utf-8"], {
      input: text,
      timeout: 1000,
      stdio: ["pipe", "ignore", "ignore"],
    });
  }

  async function handle(request) {
    const type = Object.keys(request).find((name) => !metadataKeys.has(name));
    const payload = request[type]?.payload;
    const response = (name, value) => ({ [name]: { payload: value } });
    switch (type) {
      case "IsReady":
        return {
          ACK: true,
          TapState: { payload: { tapEnabled: shortcutsReady } },
        };
      case "GetAccessibilityStatus":
        return response("AccessibilityStatus", { status: shortcutsReady });
      case "RequestAccessibilityPermission":
        await registerShortcuts();
        return { ACK: true };
      case "GetTapState":
        return response("TapState", { tapEnabled: shortcutsReady });
      case "GetMicrophonePrivacyStatus": {
        const status = systemPreferences.getMediaAccessStatus("microphone");
        return response("MicrophonePrivacyStatus", {
          desktopAppAccessEnabled: status !== "denied",
          microphoneAccessEnabled: status !== "denied",
        });
      }
      case "GetHardwareInfo":
        return response("HardwareInfo", {
          hasAppleFnKey: false,
          isClamshellMode: false,
        });
      case "GetDeviceInfo":
        return response("DeviceInfo", {
          status: "partial",
          osName: "Linux",
          osVersion: os.release(),
          model: os.machine(),
        });
      case "GetActiveAppInfo":
      case "GetAppInfo": {
        const info = await activeApp();
        const url = await readAtspiUrl(info);
        return response(
          type === "GetAppInfo" ? "AppInfo" : "ActiveAppInfo",
          type === "GetAppInfo"
            ? { appName: info.appName, bundleId: info.bundleId, url }
            : {
                appName: info.appName,
                bundleId: info.bundleId,
                url,
                windowTitle: info.windowTitle,
              },
        );
      }
      case "GetTextBoxInfo":
        return response("TextBoxInfo", await getTextBoxInfo());
      case "GetSelectedTextViaCopy":
        return response(
          "SelectedTextViaCopy",
          await getSelectedText(payload?.copyMode),
        );
      case "CheckStaleKeys":
        return response("StaleKeysResponse", {
          staleKeys: payload.keycodes.filter((key) => !pressed.has(key)),
        });
      case "UpdateShortcuts":
        await registerShortcuts();
        return { ACK: true };
      case "StartAllIntervals":
        helperIntervalsRunning = true;
        refreshClipboardMonitor();
        return { ACK: true };
      case "StopAllIntervals":
        helperIntervalsRunning = false;
        refreshClipboardMonitor();
        return { ACK: true };
      case "UpdateFeatureFlags":
        flowFetchEnabled = payload?.featureFlags?.["flow-fetch"]?.enabled === true;
        refreshClipboardMonitor();
        return { ACK: true };
      case "StartAccessibilityServices":
      case "AudioCodecChanged":
      case "CancelPaste":
      case "RecordingStarted":
        return { ACK: true };
      case "DictationStop":
        stopMediaForDictation();
        playSound("PlayDictationStopSound");
        return { ACK: true };
      case "DictationStart": {
        startMediaForDictation();
        playSound("PlayDictationStartSound");
        const info = await activeApp();
        const url = await readAtspiUrl(info);
        event("AppInfoUpdate", {
          appName: info.appName,
          bundleId: info.bundleId,
          url,
          windowTitle: info.windowTitle,
        });
        event("TextBoxInfo", await getTextBoxInfo(info.processId));
        if (
          typeof info.bundleId === "string" &&
          ideApplicationClasses.has(info.bundleId.toLowerCase())
        ) {
          const ideContext = await readAtspiIdeContext(info);
          if (ideContext) event("CursorContextUpdate", ideContext);
        }
        return { ACK: true };
      }
      case "PasteText":
        await serializeInput(() => paste(payload));
        return { ACK: true };
      case "SimulateKeyPress":
        await serializeInput(() => simulateKey(payload));
        return { ACK: true };
      case "GetSystemAudioStatus":
        return response("SystemAudioStatus", {
          authorized: false,
          determined: true,
        });
      case "SetMicrophoneHoldersMonitor":
        return response("MicrophoneHoldersMonitorStatus", {
          subscribed: false,
          supported: false,
        });
      case "GetMicrophoneHolders":
        return response("MicrophoneHolders", {
          deviceInUse: false,
          detectionMethod: "unsupported",
          holders: [],
        });
      case "HelperAppShutdown":
        helperIntervalsRunning = false;
        stopClipboardMonitor();
        stopMediaForDictation();
        setTimeout(() => send({ type: "shutdown" }), 50);
        return { ACK: true };
      default:
        throw new Error(`Linux helper does not support ${type}`);
    }
  }

  app.on("wispr-linux-helper-created", (child) => {
    helper = child;
    flowFetchEnabled = false;
    helperIntervalsRunning = false;
    stopClipboardMonitor();
    keyIndex = 0;
    pressed.clear();
    child.on("message", async (message) => {
      if (message.type !== "request" || !message.request) return;
      const request = message.request;
      let response;
      try {
        response = await handle(request);
      } catch (error) {
        response = {
          HelperAPIError: {
            payload: { type: "SOME_ERROR_TYPES", description: error.message },
          },
        };
      }
      if (child.connected)
        child.send({
          type: "response",
          response: { uuid: request.uuid, ...response },
        });
    });
    child.once("close", () => {
      stopMediaForDictation();
      resetClipboardMonitorForHelper(child);
      if (helper === child) helper = null;
    });
    child.once("disconnect", () => resetClipboardMonitorForHelper(child));
  });

  app.on("web-contents-created", (_event, contents) => {
    contents.on("before-input-event", (_event, input) => {
      const code = keycode(input);
      if (code === null || input.isAutoRepeat) return;
      if (!integration.getState().isRecordingKeybind && !pressed.has(code))
        return;
      emitKeys([code], input.type === "keyUp");
    });
  });
  app.once("will-quit", () => {
    if (!process.env.WAYLAND_DISPLAY) {
      for (const shortcut of registered) globalShortcut.unregister(shortcut);
    }
    const closing = portal;
    portal = null;
    closing?.kill();
  });
  if (process.env.HYPRLAND_INSTANCE_SIGNATURE) {
    // The status overlay is a large transparent window. Hyprland would blur
    // and decorate its whole rectangle and ignore Electron's position, so it
    // gets a dedicated rule and is moved to the bounds the app requests.
    // Electron's title is replaced by the page title after the first map,
    // and Hyprland records the current title again on every remap.
    const statusTitles = ["Flow Status Indicator", "Status"];
    let statusWindow = null;
    let statusBounds = null;
    let statusPlacement = Promise.resolve();
    // Registered synchronously so the rule exists before the overlay maps.
    // Hyprland hit-tests windows by their rectangle, ignoring the transparent
    // input region, so only no_focus lets clicks reach the windows below.
    const configureStatusRule = () => {
      try {
        const output = execFileSync(
          "hyprctl",
          [
            "eval",
            `hl.window_rule({name="wispr_flow_status",match={class="^${appId}$",title="^(${statusTitles.join("|")})$"},float=true,pin=true,no_focus=true,no_follow_mouse=true,no_shortcuts_inhibit=true,no_blur=true,no_shadow=true,no_dim=true,no_anim=true,decorate=false,border_size=0,rounding=0})`,
          ],
          { encoding: "utf8", timeout: 1000 },
        );
        if (!output.startsWith("ok")) throw new Error(output.trim());
      } catch (error) {
        console.error(`Hyprland status rule failed: ${error.message}`);
      }
    };
    const placeStatusWindow = () => {
      statusPlacement = statusPlacement
        .then(async () => {
          if (!statusBounds || !statusWindow?.isVisible()) return;
          const { stdout } = await execute("hyprctl", ["-j", "clients"], {
            timeout: 1000,
          });
          const client = JSON.parse(stdout).find(
            (entry) =>
              entry.pid === process.pid &&
              statusTitles.includes(entry.initialTitle),
          );
          if (!client) return;
          const x = Math.round(statusBounds.x);
          const y = Math.round(statusBounds.y);
          // Toggling floating mode drops the pin and recentres the window, so
          // both are restored along with the position.
          const window = `window="address:${client.address}"`;
          const actions = [
            !client.floating &&
              `hl.dsp.window.float({action="enable",${window}})`,
            !client.pinned && `hl.dsp.window.pin({action="enable",${window}})`,
            (client.at[0] !== x || client.at[1] !== y) &&
              `hl.dsp.window.move({x=${x},y=${y},${window}})`,
          ].filter(Boolean);
          if (actions.length === 0) return;
          const { stdout: result } = await execute(
            "hyprctl",
            [
              "eval",
              actions.map((action) => `hl.dispatch(${action})`).join(";"),
            ],
            { timeout: 1000 },
          );
          if (!result.startsWith("ok")) throw new Error(result.trim());
        })
        .catch((error) =>
          console.error(`Hyprland status placement failed: ${error.message}`),
        );
    };
    configureStatusRule();
    app.on("wispr-linux-status-window-created", (window, bounds) => {
      statusWindow = window;
      statusBounds = bounds;
      for (const method of ["setBounds", "setContentBounds"]) {
        const original = window[method].bind(window);
        window[method] = (next, ...rest) => {
          original(next, ...rest);
          if (statusWindow !== window) return;
          statusBounds = { ...statusBounds, ...next };
          placeStatusWindow();
        };
      }
      window.on("show", placeStatusWindow);
    });

    const socket = createConnection(
      join(
        process.env.XDG_RUNTIME_DIR,
        "hypr",
        process.env.HYPRLAND_INSTANCE_SIGNATURE,
        ".socket2.sock",
      ),
    );
    createInterface({ input: socket }).on("line", (line) => {
      if (/^(openwindow|changefloatingmode|pin)>>/.test(line))
        placeStatusWindow();
      if (line.startsWith("configreloaded>>")) {
        configureStatusRule();
        shortcutSignature = "";
        registerShortcuts().catch((error) =>
          console.error(`Linux shortcut refresh failed: ${error.message}`),
        );
      }
    });
    socket.on("error", (error) =>
      console.error(`Hyprland event connection failed: ${error.message}`),
    );
    app.once("will-quit", () => socket.destroy());
  }
}

module.exports = { install };
