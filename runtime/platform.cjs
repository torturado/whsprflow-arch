const {
  app,
  clipboard,
  globalShortcut,
  systemPreferences,
} = require("electron");
const { execFile, execFileSync, spawn } = require("node:child_process");
const { readFileSync } = require("node:fs");
const { createConnection } = require("node:net");
const { createInterface } = require("node:readline");
const { promisify } = require("node:util");
const { join } = require("node:path");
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
const contextualOnlyActions = new Set([
  "dismiss",
  "paste_event",
  "copy_event",
  "undo",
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
  "org.gnome.console",
  "org.gnome.ptyxis",
  "org.kde.konsole",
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
  const hyprlandWayland =
    Boolean(process.env.HYPRLAND_INSTANCE_SIGNATURE) &&
    Boolean(process.env.WAYLAND_DISPLAY) &&
    process.env.WISPR_FLOW_BACKEND !== "x11" &&
    process.env.ELECTRON_OZONE_PLATFORM_HINT !== "x11" &&
    !process.argv.includes("--ozone-platform=x11");
  const resources = process.resourcesPath;
  const x11Input = join(resources, "bin/linux-x11-input");
  const atspiText = join(resources, "bin/linux-atspi-text");
  const waylandInput = "wtype";
  const waylandClipboard = "wl-copy";
  const waylandClipboardSource = join(resources, "bin/linux-wayland-clipboard");
  const waylandShortcuts = join(resources, "bin/linux-wayland-shortcuts");
  let helper = null;
  let helperClosing = false;
  let portal = null;
  let flowFetchEnabled = false;
  let helperIntervalsRunning = false;
  let clipboardPoll = null;
  let clipboardHasBaseline = false;
  let lastClipboardText = null;
  let clipboardWritesInProgress = 0;
  let editObservation = null;
  let shuttingDown = false;
  let shortcutsReady = false;
  let regularShortcutSignature = "";
  let contextualShortcutSignature = "";
  let registrationQueue = Promise.resolve();
  // Pastes and synthetic keys share the clipboard and the keyboard, so each
  // one finishes, including the clipboard restore, before the next starts.
  let inputQueue = Promise.resolve();
  let keyIndex = 0;
  const registered = new Set();
  const portalRegistered = new Set();
  const contextualRegistered = new Set();
  const pressed = new Set();
  const contextualDown = new Map();
  const replayingPortalShortcuts = new Set();
  const x11WatcherBindings = new Map();
  const x11SuppressionWaiters = new Map();
  let x11Watcher = null;
  let contextualPortal = null;
  let contextualStatePoll = null;
  let dictationShortcutWindow = false;
  let contextualStateSignature = "";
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
  const shouldObserveEditedText = () => {
    const prefs = integration.getState().prefs?.user;
    return prefs?.useAxContext === true && prefs?.shouldAutoLearnWords === true;
  };
  // Without these, field context and correction learning stay empty with no
  // visible cause; each one is logged once per application process. The
  // native helper reports the process on X11, where activeApp() has none.
  const accessibilityIssues = {
    bus: "the accessibility bus does not accept connections; run wispr-flow --doctor",
    application:
      "is not on the accessibility bus; start Chromium and Electron apps with ACCESSIBILITY_ENABLED=1 and Qt apps with QT_LINUX_ACCESSIBILITY_ALWAYS_ON=1",
    "web-content":
      "exposes no web content; start it with --force-renderer-accessibility",
    "paste-not-observed":
      "did not report the pasted text, so its corrections cannot be followed",
    "ambiguous-edit":
      "reported an edit that could not be separated from the pasted text",
  };
  const reportedAccessibilityIssues = new Set();
  function reportAccessibilityIssue(reason, processId) {
    if (!Object.hasOwn(accessibilityIssues, reason)) return;
    const pid = Number.isSafeInteger(processId) && processId > 0 ? processId : null;
    const key = reason === "bus" ? reason : `${reason}:${pid}`;
    if (reportedAccessibilityIssues.has(key)) return;
    reportedAccessibilityIssues.add(key);
    if (reason === "bus") {
      console.error(`AT-SPI: ${accessibilityIssues.bus}`);
      return;
    }
    let name = "the focused application";
    if (pid !== null) {
      try {
        name = `${readFileSync(`/proc/${pid}/comm`, "utf8").trim()} (pid ${pid})`;
      } catch {
        name = `pid ${pid}`;
      }
    }
    console.error(`AT-SPI: ${name} ${accessibilityIssues[reason]}`);
  }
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
    // During a paste this read would count as the target app reading it.
    if (clipboardWritesInProgress > 0) return;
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
    dictationShortcutWindow = false;
    stopContextualStateMonitor();
    releasePressedKeys();
    stopClipboardMonitor();
    stopEditedTextObservation();
    shutdownMediaService();
    void stopX11Watcher();
  });

  function stopEditedTextObservation(observation = editObservation, cancel = true) {
    if (observation === null) return;
    if (editObservation === observation) editObservation = null;
    if (observation.focusTimer !== null) clearInterval(observation.focusTimer);
    if (!cancel || observation.child.exitCode !== null || observation.child.killed)
      return;
    try {
      if (observation.child.stdin.writable)
        observation.child.stdin.write("cancel\n");
    } catch {}
    const terminate = setTimeout(() => {
      if (observation.child.exitCode === null) observation.child.kill("SIGTERM");
    }, 250);
    terminate.unref();
  }

  function finishEditedTextObservation(observation = editObservation) {
    if (observation === null || editObservation !== observation) return;
    if (!shouldObserveEditedText() || !observation.child.stdin.writable) {
      stopEditedTextObservation(observation);
      return;
    }
    if (observation.focusTimer !== null) {
      clearInterval(observation.focusTimer);
      observation.focusTimer = null;
    }
    observation.finalizing = true;
    try {
      observation.child.stdin.write("finish\n");
    } catch {
      stopEditedTextObservation(observation);
    }
  }

  async function startEditedTextObservation(text, target, pasteId) {
    stopEditedTextObservation();
    if (
      !shouldObserveEditedText() ||
      typeof text !== "string" ||
      text.length === 0 ||
      text.includes("\0") ||
      [...text].length > 4000
    )
      return null;

    const isHyprland = Boolean(process.env.HYPRLAND_INSTANCE_SIGNATURE);
    const processId = isHyprland ? target.processId : 0;
    const windowId = isHyprland ? "" : target.windowId;
    if (
      (isHyprland && (!Number.isSafeInteger(processId) || processId <= 0 || !target.address)) ||
      (!isHyprland && (typeof windowId !== "string" || !/^\d+$/.test(windowId)))
    )
      return null;

    let child;
    try {
      child = spawn(atspiText, ["observe", String(processId), windowId], {
        stdio: ["pipe", "pipe", "ignore"],
      });
    } catch {
      return null;
    }
    const observation = {
      child,
      pasteId,
      target,
      ready: false,
      completed: false,
      finalizing: false,
      focusTimer: null,
      checkingFocus: false,
    };
    editObservation = observation;
    let output = "";
    let resolveReady;
    const ready = new Promise((resolve) => {
      resolveReady = resolve;
    });
    child.stdout.setEncoding("utf8");
    child.stdout.on("data", (chunk) => {
      output += chunk;
      for (let end; (end = output.indexOf("\n")) !== -1; ) {
        const line = output.slice(0, end);
        output = output.slice(end + 1);
        let message;
        try {
          message = JSON.parse(line);
        } catch {
          continue;
        }
        if (message.type === "ready") {
          observation.ready = true;
          resolveReady(true);
        } else if (
          message.type === "unavailable" ||
          message.type === "finished"
        ) {
          reportAccessibilityIssue(
            message.reason,
            message.processId ?? target.processId,
          );
        } else if (
          message.type === "update" &&
          typeof message.pastedText === "string" &&
          typeof message.editedText === "string" &&
          !observation.completed
        ) {
          observation.completed = true;
          if (editObservation === observation && shouldObserveEditedText())
            event("UpdateEditedText", {
              pasteId: observation.pasteId,
              pastedText: message.pastedText,
              editedText: message.editedText,
            });
          stopEditedTextObservation(observation, false);
        }
      }
    });
    child.once("error", () => resolveReady(false));
    child.stdin.on("error", () => resolveReady(false));
    child.once("close", () => {
      resolveReady(false);
      stopEditedTextObservation(observation, false);
    });
    // Observation is optional; a broken pipe must not fail or skip the paste.
    try {
      child.stdin.write(`${Buffer.from(text, "utf8").toString("base64")}\n`);
    } catch {
      stopEditedTextObservation(observation);
      return null;
    }
    const readyTimeout = setTimeout(() => resolveReady(false), 500);
    const isReady = await ready;
    clearTimeout(readyTimeout);
    if (!isReady || editObservation !== observation) {
      stopEditedTextObservation(observation);
      return null;
    }
    return observation;
  }

  function beginEditedTextObservation(observation) {
    if (observation === null || editObservation !== observation) return;
    if (!shouldObserveEditedText() || !observation.child.stdin.writable) {
      stopEditedTextObservation(observation);
      return;
    }
    try {
      observation.child.stdin.write("begin\n");
    } catch {
      stopEditedTextObservation(observation);
    }
  }

  function armEditedTextObservation(observation) {
    if (observation === null || editObservation !== observation) return;
    if (!shouldObserveEditedText() || !observation.child.stdin.writable) {
      stopEditedTextObservation(observation);
      return;
    }
    try {
      observation.child.stdin.write("arm\n");
    } catch {
      stopEditedTextObservation(observation);
      return;
    }
    const checkFocus = async () => {
      if (
        observation.checkingFocus ||
        editObservation !== observation ||
        observation.completed ||
        observation.finalizing
      )
        return;
      observation.checkingFocus = true;
      try {
        if (!shouldObserveEditedText()) {
          stopEditedTextObservation(observation);
          return;
        }
        const current = await activeApp();
        const sameTarget = process.env.HYPRLAND_INSTANCE_SIGNATURE
          ? current.processId === observation.target.processId &&
            current.address === observation.target.address
          : current.windowId === observation.target.windowId;
        if (!sameTarget) stopEditedTextObservation(observation);
      } catch {
        stopEditedTextObservation(observation);
      } finally {
        observation.checkingFocus = false;
      }
    };
    observation.focusTimer = setInterval(checkFocus, 250);
    checkFocus();
  }

  function emitKeys(codes, release) {
    for (const code of release ? [...codes].reverse() : codes) {
      if (pressed.has(code) === !release) continue;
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
    // Leaves room for the helper's 200 ms focused-field search in long
    // Chromium pages; the app waits up to 3 s for these replies.
    const { stdout } = await execute(atspiText, args, {
      encoding: "utf8",
      maxBuffer: 256 * 1024,
      timeout: 300,
      killSignal: "SIGKILL",
    });
    const value = JSON.parse(stdout);
    reportAccessibilityIssue(value.unavailableReason, value.processId ?? processId);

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
    contextualDown.clear();
  }

  function configuredCodes(shortcut) {
    const codes = shortcut.split("+").map(Number);
    if (codes.length === 0 || codes.some((code) => !Number.isSafeInteger(code)))
      return null;
    return codes;
  }

  function contextualState() {
    const state = integration.getDictationState();
    const appState = integration.getState();
    const dismiss =
      !helperClosing &&
      ((dictationShortcutWindow &&
        ["initializing", "listening"].includes(state.status)) ||
        integration.isPolishRunning() ||
        Boolean(appState.isContextMenuOpen));
    const deadline = integration.getPolishUndoDeadline();
    const undo =
      !helperClosing &&
      helper?.connected === true &&
      typeof deadline === "number" &&
      Number.isFinite(deadline) &&
      deadline > Date.now();
    return { dismiss, undo, undoDeadline: undo ? deadline : null };
  }

  function contextualShortcuts(state) {
    if (helper?.connected !== true || helperClosing || shuttingDown) return [];

    const preferences = integration.getState().prefs;
    const userShortcuts = preferences?.user.shortcuts ?? {};
    const effective = preferences?.cache.splitKeybinds ?? [];
    const regularBindings = new Set(
      effective
        .filter(
          ({ value }) =>
            !["dismiss", "paste_event", "copy_event", "undo"].includes(value),
        )
        .map(({ shortcut }) => accelerator(shortcut.join("+")))
        .filter((binding) => binding !== null),
    );
    const result = [];
    const used = new Set();

    function add(action, shortcut, index = 0) {
      const codes = Array.isArray(shortcut)
        ? shortcut
        : configuredCodes(shortcut);
      const binding = codes && accelerator(codes.join("+"));
      if (
        !codes ||
        codes.some((code) => !Number.isSafeInteger(code)) ||
        !binding
      )
        return;
      if (regularBindings.has(binding) || used.has(binding)) {
        integration.notifyError(
          `El atajo ${binding} ya está en uso. Cámbialo en Ajustes.`,
        );
        return;
      }
      used.add(binding);
      result.push({
        id: `context-${action}-${index}`,
        action,
        codes,
        binding,
      });
    }

    if (state.dismiss) {
      const configuredDismiss = Object.entries(userShortcuts).find(
        ([, action]) => action === "dismiss",
      )?.[0];
      add("dismiss", configuredDismiss ?? "27");
    }
    if (state.undo) {
      effective
        .filter(({ value }) => value === "undo")
        .forEach(({ shortcut }, index) => add("undo", shortcut, index));
    }
    return result;
  }

  function contextStateSignature(state) {
    return JSON.stringify({ dismiss: state.dismiss, undo: state.undo });
  }

  function emitContextualKeys(id, codes, release) {
    if (release) {
      contextualDown.delete(id);
      const stillDown = new Set([...contextualDown.values()].flat());
      emitKeys(
        codes.filter((code) => !stillDown.has(code)),
        true,
      );
      return;
    }
    contextualDown.set(id, codes);
    emitKeys(codes, false);
  }

  function releaseContextualKeys() {
    for (const [id, codes] of [...contextualDown])
      emitContextualKeys(id, codes, true);
  }

  function contextualActionActive(action) {
    const state = contextualState();
    return action === "dismiss" ? state.dismiss : action === "undo" && state.undo;
  }

  function replayPortalShortcut(id, codes) {
    if (!process.env.WAYLAND_DISPLAY || process.env.HYPRLAND_INSTANCE_SIGNATURE)
      return;
    replayingPortalShortcuts.add(id);
    serializeInput(() => simulateShortcut(codes))
      .catch((error) => integration.notifyError(error.message))
      .finally(() => {
        replayingPortalShortcuts.delete(id);
        monitorContextualState();
      });
  }

  function forwardContextualShortcut(id, shortcut, release) {
    if (release) {
      const codes = contextualDown.get(id);
      if (codes) emitContextualKeys(id, codes, true);
      monitorContextualState();
      return;
    }
    if (contextualDown.has(id)) return;
    if (!contextualActionActive(shortcut.action)) {
      // A portal binding can remain active briefly while Flow unregisters it.
      // Its activation consumes the native key, so replay it without sending
      // an inactive shortcut into the client's keyboard handler.
      replayPortalShortcut(id, shortcut.codes);
      return;
    }
    emitContextualKeys(id, shortcut.codes, false);
    monitorContextualState();

    replayPortalShortcut(id, shortcut.codes);
  }

  function x11ShortcutForCodes(codes) {
    const normalized = [...codes].sort((left, right) => left - right);
    for (const [id, shortcut] of x11WatcherBindings) {
      const watched = [...shortcut.codes].sort((left, right) => left - right);
      if (
        normalized.length === watched.length &&
        normalized.every((code, index) => code === watched[index])
      )
        return id;
    }
    return null;
  }

  function waitForX11Suppression(id, phase, command, message) {
    if (!x11Watcher?.stdin.writable)
      return Promise.reject(new Error("X11 shortcut observer is not available"));
    return new Promise((resolve, reject) => {
      const timeout = setTimeout(() => {
        const pending = x11SuppressionWaiters.get(id);
        if (pending) {
          delete pending[phase];
          if (Object.keys(pending).length === 0)
            x11SuppressionWaiters.delete(id);
        }
        reject(new Error(message));
      }, 1000);
      const pending = x11SuppressionWaiters.get(id) ?? {};
      pending[phase] = {
        resolve: () => {
          clearTimeout(timeout);
          delete pending[phase];
          if (Object.keys(pending).length === 0)
            x11SuppressionWaiters.delete(id);
          resolve();
        },
        reject: (error) => {
          clearTimeout(timeout);
          delete pending[phase];
          if (Object.keys(pending).length === 0)
            x11SuppressionWaiters.delete(id);
          reject(error);
        },
      };
      x11SuppressionWaiters.set(id, pending);
      if (!x11Watcher.stdin.write(`${command}\t${id}\n`)) {
        pending[phase].reject(
          new Error("X11 shortcut observer stopped during synthetic-key suppression"),
        );
      }
    });
  }

  async function suppressSyntheticX11Shortcut(codes) {
    const id = x11ShortcutForCodes(codes);
    if (!id || !x11Watcher?.stdin.writable) return null;
    await execute(x11Input, ["wait"], { timeout: 2500 });
    await waitForX11Suppression(
      id,
      "armed",
      "ignore",
      "X11 shortcut observer did not arm synthetic-key suppression",
    );
    return id;
  }

  async function clearSyntheticX11Shortcut(id) {
    if (!id || !x11Watcher?.stdin.writable) return;
    try {
      await waitForX11Suppression(
        id,
        "cleared",
        "clear",
        "X11 shortcut observer did not clear synthetic-key suppression",
      );
    } catch (error) {
      console.error(error.message);
    }
  }

  async function executeX11Input(codes, args, options) {
    const suppressionId = await suppressSyntheticX11Shortcut(codes);
    try {
      await execute(x11Input, args, options);
    } finally {
      await clearSyntheticX11Shortcut(suppressionId);
    }
  }

  async function simulateShortcut(codes) {
    const modifierCodes = new Map([
      [160, "Shift"],
      [161, "Shift"],
      [162, "Control"],
      [163, "Control"],
      [164, "Alt"],
      [165, "Alt"],
      [91, "Super"],
      [92, "Super"],
    ]);
    const keycode = codes.find((code) => !modifierCodes.has(code));
    if (keycode === undefined)
      throw new Error("El atajo contextual necesita una tecla principal.");
    const flags = codes
      .map((code) => modifierCodes.get(code))
      .filter((modifier) => modifier !== undefined);
    await simulateKey({ keycode, flags });
  }

  function startX11Watcher(shortcuts) {
    if (shortcuts.length === 0) return Promise.resolve();
    const args = ["watch"];
    const byId = new Map();
    for (const shortcut of shortcuts) {
      args.push(shortcut.id, shortcut.codes.join(","));
      byId.set(shortcut.id, shortcut);
    }
    const child = spawn(x11Input, args, {
      stdio: ["pipe", "pipe", "pipe"],
    });
    child.stdin.on("error", () => {});
    x11Watcher = child;
    x11WatcherBindings.clear();
    for (const [id, shortcut] of byId) x11WatcherBindings.set(id, shortcut);
    let childReady = false;
    createInterface({ input: child.stdout }).on("line", (line) => {
      if (x11Watcher !== child) return;
      const [type, id] = line.split("\t");
      if (type === "armed" || type === "cleared") {
        const phase = type;
        x11SuppressionWaiters.get(id)?.[phase]?.resolve();
        return;
      }
      if (type === "ready") {
        childReady = true;
        return;
      }
      const shortcut = byId.get(id);
      if (shortcut && (type === "press" || type === "release"))
        forwardContextualShortcut(id, shortcut, type === "release");
    });
    child.stderr.on("data", (data) =>
      console.error(data.toString().trim()),
    );
    child.on("error", (error) =>
      console.error(`X11 shortcut observer failed: ${error.message}`),
    );
    child.once("close", () => {
      if (x11Watcher !== child) return;
      x11Watcher = null;
      x11WatcherBindings.clear();
      for (const pending of x11SuppressionWaiters.values())
        for (const waiter of Object.values(pending))
          waiter.reject(new Error("X11 shortcut observer stopped during synthetic-key suppression"));
      x11SuppressionWaiters.clear();
      releaseContextualKeys();
      if (!shuttingDown) {
        contextualShortcutSignature = "";
        setTimeout(
          () =>
            registerShortcuts().catch((error) =>
              console.error(`Linux shortcut recovery failed: ${error.message}`),
            ),
          5000,
        );
      }
    });
    return new Promise((resolve, reject) => {
      const timeout = setTimeout(() => {
        child.kill();
        reject(new Error("X11 shortcut observer did not become ready"));
      }, 1000);
      child.stdout.once("data", (data) => {
        if (data.toString("utf8").startsWith("ready\n")) {
          clearTimeout(timeout);
          resolve();
        }
      });
      child.once("close", (code) => {
        clearTimeout(timeout);
        if (!childReady) reject(new Error(`X11 shortcut observer exited before readiness (${code})`));
      });
      timeout.unref?.();
    });
  }

  async function stopX11Watcher() {
    const previous = x11Watcher;
    if (!previous) return;
    x11Watcher = null;
    for (const pending of x11SuppressionWaiters.values())
      for (const waiter of Object.values(pending))
        waiter.reject(new Error("X11 shortcut observer stopped during synthetic-key suppression"));
    x11SuppressionWaiters.clear();
    x11WatcherBindings.clear();
    releaseContextualKeys();
    await new Promise((resolve) => {
      const timeout = setTimeout(() => previous.kill("SIGKILL"), 1000);
      previous.once("close", () => {
        clearTimeout(timeout);
        resolve();
      });
      if (previous.stdin.writable) previous.stdin.end("stop\n");
      else previous.kill();
      timeout.unref?.();
    });
  }

  function monitorContextualState() {
    if (shuttingDown || helper?.connected !== true) return;
    if (contextualStatePoll) return;
    contextualStatePoll = setInterval(() => {
      if (shuttingDown || helper?.connected !== true) {
        clearInterval(contextualStatePoll);
        contextualStatePoll = null;
        return;
      }
      const state = contextualState();
      const signature = contextStateSignature(state);
      if (signature !== contextualStateSignature) {
        contextualStateSignature = signature;
        registerShortcuts().catch((error) =>
          console.error(`Linux shortcut refresh failed: ${error.message}`),
        );
      }
    }, 100);
    contextualStatePoll.unref?.();
  }

  function monitorShortcutTriggeredPolish() {
    monitorContextualState();
  }

  function stopContextualStateMonitor() {
    if (contextualStatePoll) clearInterval(contextualStatePoll);
    contextualStatePoll = null;
  }

  function registerShortcuts() {
    registrationQueue = registrationQueue.then(
      configureShortcuts,
      configureShortcuts,
    );
    return registrationQueue;
  }

  function startWaylandPortal(shortcuts, specialShortcuts, contextualOnly) {
    const bindings = new Map();
    const contextualBindings = new Map(
      contextualOnly
        ? specialShortcuts.map((shortcut) => [shortcut.id, shortcut])
        : [],
    );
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
    const existingBinding = (binding) => {
      const parts = binding.split("+");
      const mask = parts.reduce(
        (total, part) =>
          total | { Shift: 1, Control: 4, Alt: 8, Super: 64 }[part],
        0,
      );
      const key = parts.find(
        (part) => !["Shift", "Control", "Alt", "Super"].includes(part),
      );
      return existing.some(
        (entry) =>
          entry.modmask === mask &&
          entry.key?.toLowerCase() === key?.toLowerCase(),
      );
    };
    const addBinding = (id, binding, description, codes, passthrough) => {
      if (hyprland && existingBinding(binding)) {
        integration.notifyError(
          `El atajo ${binding} ya está en uso. Cámbialo en Ajustes.`,
        );
        return false;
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
      bindings.set(id, codes);
      args.push(id, trigger, description, passthrough ? "passthrough" : "-");
      return true;
    };

    if (!contextualOnly) {
      for (const [shortcut, action] of Object.entries(shortcuts)) {
        if (contextualOnlyActions.has(action)) continue;
        const binding = accelerator(shortcut);
        if (!binding) continue;
        const codes = configuredCodes(shortcut);
        if (!codes) continue;
        addBinding(
          shortcut,
          binding,
          descriptions[action] ?? `Wispr Flow: ${action}`,
          codes,
          false,
        );
      }
    } else {
      for (const shortcut of specialShortcuts)
        addBinding(
          shortcut.id,
          shortcut.binding,
          shortcut.action === "dismiss"
            ? "Cancel dictation"
            : "Undo last Polish insertion",
          shortcut.codes,
          true,
        );
    }

    const child = spawn(waylandShortcuts, args, {
      stdio: ["ignore", "pipe", "pipe"],
      env: {
        ...process.env,
        ...(hyprland ? { WISPR_FLOW_HYPRLAND_BINDINGS: "1" } : {}),
      },
    });
    if (contextualOnly) contextualPortal = child;
    else portal = child;
    let childReady = false;
    createInterface({ input: child.stdout }).on("line", (line) => {
      if ((contextualOnly ? contextualPortal : portal) !== child) return;
      const [type, id] = line.split("\t");
      if (type === "bound")
        (contextualOnly ? contextualRegistered : portalRegistered).add(id);
      if (type === "ready") {
        childReady = true;
        shortcutsReady =
          portalRegistered.size > 0 || contextualRegistered.size > 0;
        console.log(
          `Wayland ${contextualOnly ? "contextual " : ""}shortcuts registered: ${
            contextualOnly ? contextualRegistered.size : portalRegistered.size
          }`,
        );
      }
      const contextual = contextualBindings.get(id);
      if (contextual && (type === "press" || type === "release")) {
        if (type !== "press" || !replayingPortalShortcuts.has(id))
          forwardContextualShortcut(id, contextual, type === "release");
        return;
      }
      const codes = bindings.get(id);
      if (codes && (type === "press" || type === "release")) {
        emitKeys(codes, type === "release");
        if (type === "press") monitorShortcutTriggeredPolish();
      }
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
      if ((contextualOnly ? contextualPortal : portal) !== child) return;
      if (contextualOnly) {
        contextualPortal = null;
        for (const id of contextualBindings.keys())
          contextualRegistered.delete(id);
        releaseContextualKeys();
      } else {
        portal = null;
        portalRegistered.clear();
        releasePressedKeys();
      }
      shortcutsReady =
        portalRegistered.size > 0 || contextualRegistered.size > 0;
      // Re-register after an unexpected exit of a service that had worked;
      // one that never registered (for example, a denied permission) would
      // only fail again.
      if (childReady) {
        if (contextualOnly) contextualShortcutSignature = "";
        else regularShortcutSignature = "";
        setTimeout(
          () =>
            registerShortcuts().catch((error) =>
              console.error(`Linux shortcut recovery failed: ${error.message}`),
            ),
          5000,
        );
      }
    });
  }

  async function stopWaylandPortal(contextualOnly) {
    const previous = contextualOnly ? contextualPortal : portal;
    if (!previous) return;
    if (contextualOnly) {
      contextualPortal = null;
      releaseContextualKeys();
    } else {
      portal = null;
      releasePressedKeys();
    }
    await new Promise((resolve) => {
      previous.once("close", resolve);
      previous.kill();
    });
    (contextualOnly ? contextualRegistered : portalRegistered).clear();
    shortcutsReady =
      portalRegistered.size > 0 || contextualRegistered.size > 0;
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
    const context = contextualState();
    const specialShortcuts = contextualShortcuts(context);
    if (context.dismiss || context.undo) monitorContextualState();
    const regularSignature = JSON.stringify(shortcuts);
    const contextualSignature = JSON.stringify(specialShortcuts);
    const wayland = Boolean(process.env.WAYLAND_DISPLAY);
    const refreshContextual =
      contextualSignature !== contextualShortcutSignature ||
      (wayland && specialShortcuts.length > 0 && !contextualPortal) ||
      (wayland && specialShortcuts.length === 0 && contextualPortal !== null);
    const refreshRegular =
      regularSignature !== regularShortcutSignature ||
      (wayland ? !portal : !shortcutsReady && !x11Watcher);
    if (
      !refreshRegular &&
      !refreshContextual &&
      (shortcutsReady || portal || contextualPortal || x11Watcher)
    )
      return;
    regularShortcutSignature = regularSignature;
    contextualShortcutSignature = contextualSignature;
    contextualStateSignature = contextStateSignature(context);
    if (
      Object.entries(shortcuts).some(
        ([shortcut, action]) =>
          !contextualOnlyActions.has(action) &&
          !accelerator(shortcut),
      )
    ) {
      integration.notifyError(
        "Algún atajo solo usa modificadores o teclas que Linux no admite. Cámbialo en Ajustes.",
      );
    }
    if (wayland) {
      if (refreshRegular) {
        if (portal) await stopWaylandPortal(false);
        portalRegistered.clear();
        startWaylandPortal(shortcuts, specialShortcuts, false);
      }
      if (refreshContextual) {
        if (contextualPortal) await stopWaylandPortal(true);
        contextualRegistered.clear();
        if (specialShortcuts.length > 0)
          startWaylandPortal(shortcuts, specialShortcuts, true);
      }
      return;
    }
    if (refreshRegular) {
      for (const shortcut of registered) globalShortcut.unregister(shortcut);
      registered.clear();
      releasePressedKeys();
    }
    if (refreshRegular || refreshContextual) await stopX11Watcher();
    shortcutsReady = false;
    if (refreshRegular) {
      for (const [shortcut, action] of Object.entries(shortcuts)) {
        if (contextualOnlyActions.has(action)) continue;
        const binding = accelerator(shortcut);
        if (!binding) continue;
        const bound = globalShortcut.register(binding, async () => {
          const codes = shortcut.split("+").map(Number);
          if (codes.every((code) => pressed.has(code))) return;
          emitKeys(codes, false);
          monitorShortcutTriggeredPolish();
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
            await execute(x11Input, ["release", ...symbols], {
              timeout: 245000,
            });
          } catch (error) {
            console.error(`Linux shortcut release failed: ${error.message}`);
          } finally {
            emitKeys(codes, true);
          }
        });
        if (bound) registered.add(binding);
        else console.error(`Linux shortcut could not be registered: ${binding}`);
      }
    }
    if ((refreshRegular || refreshContextual) && specialShortcuts.length > 0)
      await startX11Watcher(specialShortcuts);
    shortcutsReady = registered.size > 0 || x11Watcher !== null;
    if (refreshRegular)
      console.log(`Linux shortcuts registered: ${[...registered].join(", ")}`);
  }

  // wtype uploads a keymap of its own for each chord. GTK3, XWayland clients
  // and terminals that bind shortcuts by keycode do not apply it to that
  // chord, and Hyprland merges its modifiers with keys the user still holds,
  // so Ctrl+V arrives as Ctrl+Alt+V after push-to-talk. Hyprland sends the
  // chord with the keyboard's own keymap and only the requested modifiers.
  async function sendHyprlandShortcut(modifiers, key) {
    const mods = modifiers
      .map(
        (modifier) =>
          ({ ctrl: "CTRL", shift: "SHIFT", alt: "ALT", logo: "SUPER" })[
            modifier
          ],
      )
      .join(" ");
    const keysym = key.length === 1 ? key.toLowerCase() : key;
    const { stdout } = await execute(
      "hyprctl",
      [
        "dispatch",
        `hl.dsp.send_shortcut({ mods = "${mods}", key = "${keysym}" })`,
      ],
      { timeout: 3000 },
    );
    if (!stdout.startsWith("ok"))
      throw new Error(`Hyprland could not send ${key}: ${stdout.trim()}`);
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
    if (process.env.HYPRLAND_INSTANCE_SIGNATURE && process.env.WAYLAND_DISPLAY) {
      await sendHyprlandShortcut(modifiers, name);
    } else if (process.env.WAYLAND_DISPLAY) {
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
      const codes = [
        ...payload.flags.map((flag) =>
          ({
            ctrl: 162,
            control: 162,
            shift: 160,
            alt: 164,
            option: 164,
            super: 91,
            cmd: 91,
            command: 91,
          })[flag.toLowerCase()],
        ),
        payload.keycode,
      ];
      await executeX11Input(
        codes,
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

  // Owns the Wayland clipboard with a paste's text and records when apps read
  // it, as performance.now() times, and whether another client has since
  // taken the clipboard. Rejects when the compositor offers no data-control
  // protocol.
  function offerWaylandClipboard(text) {
    return new Promise((resolve, reject) => {
      const source = { reads: [], replaced: false };
      const { reads } = source;
      const child = spawn(waylandClipboardSource, [], {
        stdio: ["pipe", "pipe", "ignore"],
      });
      const timer = setTimeout(() => {
        child.kill();
        reject(new Error("The Wayland clipboard did not become ready"));
      }, 1000);
      createInterface({ input: child.stdout }).on("line", (line) => {
        if (line === "sent") reads.push(performance.now());
        else if (line === "ready") {
          clearTimeout(timer);
          resolve(source);
        }
      });
      child.once("error", (error) => {
        clearTimeout(timer);
        reject(error);
      });
      child.once("exit", (code) => {
        source.replaced = true;
        clearTimeout(timer);
        reject(new Error(`The Wayland clipboard exited with code ${code}`));
      });
      child.stdin.on("error", () => {});
      child.stdin.end(text);
    });
  }

  // A paste that reaches its target reads the clipboard, as with delayed
  // rendering on Windows. Clipboard managers read a new selection at once, so
  // the chord waits until those reads stop and only later ones count.
  async function settleClipboardReads({ reads }) {
    for (let checks = 0; checks < 10; checks++) {
      const count = reads.length;
      await pause(30);
      if (reads.length === count) return;
    }
  }

  // A manager that takes over the clipboard (wl-clip-persist) serves the
  // paste itself, so the paste can no longer be confirmed either way.
  async function clipboardReadSince(source, since) {
    const deadline = performance.now() + 1000;
    while (!source.reads.some((time) => time >= since)) {
      if (source.replaced) return true;
      if (performance.now() >= deadline) return false;
      await pause(10);
    }
    return true;
  }

  async function paste(payload) {
    const start = performance.now();
    stopEditedTextObservation();
    const previous = {
      text: clipboard.readText(),
      html: clipboard.readHTML(),
      rtf: clipboard.readRTF(),
      image: clipboard.readImage(),
    };
    // Polling during paste would mistake the app's temporary text, or the
    // clipboard restore, for a user copy.
    clipboardWritesInProgress += 1;
    let editObserver = null;
    try {
      const target = await activeApp();
      const terminal = isTerminal(target.bundleId);
      if (!payload.htmlText)
        editObserver = await startEditedTextObservation(
          payload.text,
          target,
          payload.pasteId,
        );
      clipboard.write({
        text: payload.text,
        ...(payload.htmlText ? { html: payload.htmlText } : {}),
      });
      let clipboardSource = null;
      let chordSent = 0;
      if (process.env.WAYLAND_DISPLAY) {
        // A background Wayland client cannot claim wl_data_device's selection
        // without an input serial. The data-control protocol needs none, so
        // the real clipboard is ready before the paste keystroke.
        try {
          clipboardSource = await offerWaylandClipboard(payload.text);
          await settleClipboardReads(clipboardSource);
        } catch (error) {
          console.error(`${error.message}; pasting without confirmation`);
          copyWaylandText(payload.text);
        }
        beginEditedTextObservation(editObserver);
        const modifiers = terminal ? ["ctrl", "shift"] : ["ctrl"];
        chordSent = performance.now();
        if (process.env.HYPRLAND_INSTANCE_SIGNATURE)
          await sendHyprlandShortcut(modifiers, "v");
        else
          await execute(
            waylandInput,
            [
              ...modifiers.flatMap((modifier) => ["-M", modifier]),
              "-k",
              "v",
              ...[...modifiers].reverse().flatMap((modifier) => ["-m", modifier]),
            ],
            { timeout: 3000 },
          );
      } else {
        beginEditedTextObservation(editObserver);
        await executeX11Input(
          [162, ...(terminal ? [160] : []), 86],
          terminal ? ["key", "Control_L", "Shift_L", "v"] : ["paste"],
          { timeout: 3000 },
        );
      }
      // X11, compositors without data-control and clipboard managers that take
      // over the clipboard cannot confirm the paste.
      const reached =
        clipboardSource === null ||
        (await clipboardReadSince(clipboardSource, chordSent));
      event("PasteOutcome", {
        pasteId: payload.pasteId,
        success: reached,
        ...(reached
          ? {}
          : { reason: "No application read the clipboard after the paste" }),
        timeElapsedMs: performance.now() - start,
      });
      if (reached) armEditedTextObservation(editObserver);
      else stopEditedTextObservation(editObserver);
      if (!process.env.WAYLAND_DISPLAY) {
        await pause(400);
        if (clipboard.readText() === payload.text) clipboard.write(previous);
      }
    } catch (error) {
      stopEditedTextObservation(editObserver);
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
        // The client only uses this for analytics and stops polling on
        // "missing", so no hardware or OS details leave the machine from here.
        return response("DeviceInfo", { status: "missing" });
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
        dictationShortcutWindow = false;
        monitorContextualState();
        registerShortcuts().catch((error) =>
          console.error(`Linux shortcut refresh failed: ${error.message}`),
        );
        stopMediaForDictation();
        playSound("PlayDictationStopSound");
        return { ACK: true };
      case "DictationStart": {
        finishEditedTextObservation();
        dictationShortcutWindow = true;
        monitorContextualState();
        registerShortcuts().catch((error) =>
          console.error(`Linux shortcut refresh failed: ${error.message}`),
        );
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
        monitorShortcutTriggeredPolish();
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
        helperClosing = true;
        dictationShortcutWindow = false;
        stopContextualStateMonitor();
        releasePressedKeys();
        void stopX11Watcher();
        registerShortcuts().catch((error) =>
          console.error(`Linux shortcut refresh failed: ${error.message}`),
        );
        stopClipboardMonitor();
        stopEditedTextObservation();
        stopMediaForDictation();
        setTimeout(() => send({ type: "shutdown" }), 50);
        return { ACK: true };
      default:
        throw new Error(`Linux helper does not support ${type}`);
    }
  }

  app.on("wispr-linux-helper-created", (child) => {
    helper = child;
    helperClosing = false;
    flowFetchEnabled = false;
    helperIntervalsRunning = false;
    stopClipboardMonitor();
    monitorContextualState();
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
      stopEditedTextObservation();
      resetClipboardMonitorForHelper(child);
      if (helper === child) {
        helper = null;
        helperClosing = true;
        dictationShortcutWindow = false;
        stopContextualStateMonitor();
        releaseContextualKeys();
        contextualStateSignature = "";
        void stopX11Watcher();
        registerShortcuts().catch((error) =>
          console.error(`Linux shortcut cleanup failed: ${error.message}`),
        );
      }
    });
    child.once("disconnect", () => {
      resetClipboardMonitorForHelper(child);
      if (helper !== child) return;
      helperClosing = true;
      dictationShortcutWindow = false;
      stopContextualStateMonitor();
      releasePressedKeys();
      contextualStateSignature = "";
      void stopX11Watcher();
      registerShortcuts().catch((error) =>
        console.error(`Linux shortcut cleanup failed: ${error.message}`),
      );
    });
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
    dictationShortcutWindow = false;
    stopContextualStateMonitor();
    releasePressedKeys();
    void stopX11Watcher();
    if (!process.env.WAYLAND_DISPLAY) {
      for (const shortcut of registered) globalShortcut.unregister(shortcut);
    }
    const closing = portal;
    portal = null;
    closing?.kill();
    const closingContextual = contextualPortal;
    contextualPortal = null;
    closingContextual?.kill();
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
    let statusCompositorBounds = null;
    let statusCursorPosition = null;
    let statusCursorPollWindow = null;
    let statusCursorPollTimer = null;
    let statusCursorPollGeneration = 0;
    let statusCursorPollFailed = false;
    let statusMouseIgnored = true;
    let statusPointerInputSupported = false;
    let statusPointerFollowMouseMode = null;
    let statusPointerInputModeGeneration = 0;
    let statusPointerFollowMouseOverride = null;
    let statusPointerRecoveryRequestId = 0;
    let statusPointerRecoveryPending = null;
    let statusPointerRecoveryReady = false;
    let statusPointerRecoveryAttempted = false;
    let statusPointerRecoveryTimer = null;
    let statusPointerRecoveryWindow = null;
    let statusPointerRecoveryFailureReported = false;
    let statusPointerRecoveryChild = null;
    let statusPointerInteractive = false;
    let statusPointerApplied = null;
    let statusPointerClientAddress = null;
    let reportedStatusPointerInputSupported = null;
    let reportedStatusPointerInteractive = null;
    let statusPlacement = Promise.resolve();
    let statusGeometryGeneration = 0;
    let statusGeometryQueryGeneration = 0;
    let statusCompositorBoundsRefresh = null;
    const invalidateStatusCompositorBounds = () => {
      statusGeometryGeneration += 1;
      statusCompositorBounds = null;
    };
    const statusCompositorBoundsMatchWindow = (window) => {
      if (!statusCompositorBounds) return false;
      const bounds = window.getBounds();
      return (
        bounds.width === statusCompositorBounds.width &&
        bounds.height === statusCompositorBounds.height
      );
    };
    const refreshStatusCompositorBounds = (window) => {
      if (statusCompositorBoundsRefresh) return statusCompositorBoundsRefresh;
      const generation = statusGeometryGeneration;
      const queryGeneration = ++statusGeometryQueryGeneration;
      const refresh = execute("hyprctl", ["-j", "clients"], {
        timeout: 1000,
      })
        .then(({ stdout }) => {
          if (
            statusGeometryGeneration !== generation ||
            statusGeometryQueryGeneration !== queryGeneration ||
            statusWindow !== window ||
            window.isDestroyed() ||
            !window.isVisible()
          )
            return;
          const client = JSON.parse(stdout).find(
            (entry) =>
              entry.pid === process.pid &&
              statusTitles.includes(entry.initialTitle),
          );
          if (
            !client ||
            !Array.isArray(client.at) ||
            client.at.length < 2 ||
            !client.at.every(Number.isFinite) ||
            !Array.isArray(client.size) ||
            client.size.length < 2 ||
            !client.size.every(Number.isFinite)
          )
            return;
          statusCompositorBounds = {
            x: client.at[0],
            y: client.at[1],
            width: client.size[0],
            height: client.size[1],
          };
          const bounds = statusBounds;
          if (
            bounds &&
            statusCompositorBoundsMatchWindow(window) &&
            (client.at[0] !== Math.round(bounds.x) ||
              client.at[1] !== Math.round(bounds.y) ||
              !client.floating ||
              !client.pinned)
          )
            // The accepted refresh may have superseded a placement query.
            // Retry once the compositor reports the requested size so polling
            // can stop without leaving the indicator at its old position.
            placeStatusWindow();
        })
        .catch(() => {})
        .finally(() => {
          if (statusCompositorBoundsRefresh === refresh)
            statusCompositorBoundsRefresh = null;
        });
      statusCompositorBoundsRefresh = refresh;
      return refresh;
    };
    const readStatusPointerFollowMouseMode = () => {
      const option = JSON.parse(
        execFileSync("hyprctl", ["-j", "getoption", "input:follow_mouse"], {
          encoding: "utf8",
          timeout: 1000,
        }),
      );
      if (!Number.isInteger(option.int))
        throw new Error("Hyprland returned an invalid follow_mouse mode");
      return option.int;
    };
    const statusPointerRecoverySendFailed = (child, message) => {
      if (helper !== child || statusPointerRecoveryChild !== child) return;
      if (
        message.type === "status-pointer-follow-mouse-prepare" &&
        statusPointerRecoveryPending !== message.requestId
      )
        return;
      if (statusPointerRecoveryTimer)
        clearTimeout(statusPointerRecoveryTimer);
      statusPointerRecoveryTimer = null;
      statusPointerRecoveryReady = false;
      statusPointerRecoveryPending = null;
      statusPointerRecoveryAttempted = false;
      statusPointerApplied = null;
      if (message.type === "status-pointer-follow-mouse-prepare") {
        reportStatusPointerRecoveryUnavailable();
        scheduleStatusPointerRecoveryRetry(
          statusPointerRecoveryWindow,
          child,
        );
        return;
      }
      if (
        message.type !== "status-pointer-follow-mouse-activate" &&
        statusPointerFollowMouseOverride === null
      )
        return;
      statusPointerInputSupported = false;
      statusPointerInteractive = false;
      const window = statusWindow;
      if (
        window &&
        !window.isDestroyed() &&
        window.isVisible()
      )
        applyStatusPointerRouting(window, false);
    };
    const sendStatusPointerRecoveryMessage = (message) => {
      const child = statusPointerRecoveryChild;
      let sent = false;
      if (helper === child && child?.connected && child.killed !== true) {
        try {
          sent =
            child.send(message, (error) => {
              if (error) statusPointerRecoverySendFailed(child, message);
            }) !== false;
        } catch (error) {
          if (
            error?.code !== "EPIPE" &&
            error?.code !== "ERR_IPC_CHANNEL_CLOSED"
          )
            throw error;
        }
      }
      if (sent) return true;
      statusPointerRecoveryReady = false;
      statusPointerRecoveryPending = null;
      statusPointerRecoveryAttempted = false;
      statusPointerApplied = null;
      return false;
    };
    const clearStatusPointerRecovery = () => {
      if (statusPointerRecoveryTimer)
        clearTimeout(statusPointerRecoveryTimer);
      statusPointerRecoveryTimer = null;
      statusPointerRecoveryPending = null;
      statusPointerRecoveryReady = false;
      statusPointerRecoveryAttempted = false;
      statusPointerRecoveryWindow = null;
      statusPointerRecoveryFailureReported = false;
      sendStatusPointerRecoveryMessage({
        type: "status-pointer-follow-mouse-clear",
      });
    };
    const reportStatusPointerRecoveryUnavailable = () => {
      if (statusPointerRecoveryFailureReported) return;
      statusPointerRecoveryFailureReported = true;
      console.error(
        "Hyprland status controls remain pass-through because crash recovery was not ready",
      );
    };
    // Let the helper's own one-second hyprctl timeout finish before retrying.
    const scheduleStatusPointerRecoveryRetry = (window, child) => {
      if (statusPointerRecoveryTimer)
        clearTimeout(statusPointerRecoveryTimer);
      const timer = setTimeout(() => {
        if (statusPointerRecoveryTimer !== timer) return;
        statusPointerRecoveryTimer = null;
        if (
          statusPointerRecoveryChild !== child ||
          helper !== child ||
          !child.connected ||
          child.killed === true ||
          statusPointerRecoveryWindow !== window ||
          statusWindow !== window ||
          window.isDestroyed() ||
          !window.isVisible() ||
          statusPointerFollowMouseMode !== 1 ||
          statusPointerRecoveryPending !== null ||
          statusPointerRecoveryReady
        )
          return;
        statusPointerRecoveryAttempted = false;
        requestStatusPointerRecovery();
      }, 1000);
      statusPointerRecoveryTimer = timer;
      timer.unref?.();
    };
    const requestStatusPointerRecovery = () => {
      const window = statusWindow;
      const child = statusPointerRecoveryChild;
      if (
        !window ||
        window.isDestroyed() ||
        !window.isVisible() ||
        !child ||
        helper !== child ||
        !child.connected ||
        child.killed === true ||
        statusPointerRecoveryReady ||
        statusPointerRecoveryPending !== null ||
        statusPointerRecoveryAttempted
      )
        return;
      const requestId = ++statusPointerRecoveryRequestId;
      statusPointerRecoveryPending = requestId;
      statusPointerRecoveryAttempted = true;
      statusPointerRecoveryWindow = window;
      if (!sendStatusPointerRecoveryMessage({
        type: "status-pointer-follow-mouse-prepare",
        requestId,
        originalMode: 1,
      })) {
        reportStatusPointerRecoveryUnavailable();
        scheduleStatusPointerRecoveryRetry(window, child);
        return;
      }
      const timer = setTimeout(() => {
        if (
          statusPointerRecoveryTimer !== timer ||
          statusPointerRecoveryPending !== requestId
        )
          return;
        statusPointerRecoveryPending = null;
        statusPointerRecoveryTimer = null;
        if (
          statusPointerRecoveryChild === child &&
          helper === child &&
          child.connected &&
          statusPointerRecoveryWindow === window &&
          statusWindow === window &&
          !window.isDestroyed() &&
          window.isVisible() &&
          statusPointerFollowMouseMode === 1
        ) {
          reportStatusPointerRecoveryUnavailable();
          scheduleStatusPointerRecoveryRetry(window, child);
        } else {
          statusPointerRecoveryAttempted = false;
        }
      }, 1000);
      statusPointerRecoveryTimer = timer;
      timer.unref?.();
    };
    const setStatusPointerInputSupported = (supported) => {
      const changed = statusPointerInputSupported !== supported;
      if (changed) {
        statusPointerInputSupported = supported;
        statusPointerApplied = null;
      }
      if (
        statusWindow &&
        reportedStatusPointerInputSupported !== statusPointerInputSupported
      ) {
        reportedStatusPointerInputSupported = statusPointerInputSupported;
        console.info(
          `Hyprland status indicator mouse controls ${statusPointerInputSupported ? "available for input:follow_mouse=1 and 3" : "disabled for this input:follow_mouse mode"}`,
        );
      }
      return changed;
    };
    const statusPointerRecoveryAvailable = () =>
      statusPointerRecoveryReady &&
      statusPointerRecoveryChild?.connected === true &&
      statusPointerRecoveryChild.killed !== true &&
      helper === statusPointerRecoveryChild;
    const trackStatusPointerInputMode = (actualMode) => {
      statusPointerInputModeGeneration += 1;
      if (!Number.isInteger(actualMode))
        return setStatusPointerInputSupported(false);

      let mode = actualMode;
      let overrideReleased = false;
      if (statusPointerFollowMouseOverride !== null) {
        if (actualMode === 3) mode = statusPointerFollowMouseOverride;
        else {
          // An observed mode change away from the temporary value belongs to
          // the user; stop claiming ownership so teardown cannot overwrite it.
          statusPointerFollowMouseOverride = null;
          statusPointerApplied = null;
          overrideReleased = true;
        }
      }
      const modeChanged = statusPointerFollowMouseMode !== mode;
      if (modeChanged) {
        statusPointerFollowMouseMode = mode;
        statusPointerApplied = null;
      }
      if (mode === 1) requestStatusPointerRecovery();
      else if (
        statusPointerRecoveryReady ||
        statusPointerRecoveryPending !== null ||
        statusPointerRecoveryAttempted ||
        statusPointerRecoveryTimer !== null
      )
        clearStatusPointerRecovery();
      const supported =
        mode === 3 || (mode === 1 && statusPointerRecoveryAvailable());
      return (
        setStatusPointerInputSupported(supported) ||
        modeChanged ||
        overrideReleased
      );
    };
    const restoreStatusPointerFollowMouseOverride = () => {
      statusPointerInputModeGeneration += 1;
      const originalMode = statusPointerFollowMouseOverride;
      if (originalMode === null) {
        sendStatusPointerRecoveryMessage({
          type: "status-pointer-follow-mouse-clear",
        });
        return true;
      }
      try {
        const actualMode = readStatusPointerFollowMouseMode();
        if (actualMode === 3) {
          const output = execFileSync(
            "hyprctl",
            [
              "eval",
              `if hl.get_config("input:follow_mouse") == 3 then hl.config({input={follow_mouse=${originalMode}}}) end`,
            ],
            { encoding: "utf8", timeout: 1000 },
          );
          if (!output.startsWith("ok")) throw new Error(output.trim());
        }
        const restoredMode = readStatusPointerFollowMouseMode();
        if (restoredMode === 3) return false;
        statusPointerFollowMouseOverride = null;
        sendStatusPointerRecoveryMessage({
          type: "status-pointer-follow-mouse-clear",
        });
        statusPointerFollowMouseMode = restoredMode;
        statusPointerApplied = null;
        return true;
      } catch (error) {
        console.error(
          `Hyprland status follow_mouse restoration failed: ${error.message}`,
        );
        return false;
      }
    };
    const refreshStatusPointerInputSupport = async (window, generation) => {
      const modeGeneration = statusPointerInputModeGeneration;
      let actualMode = null;
      try {
        const { stdout } = await execute(
          "hyprctl",
          ["-j", "getoption", "input:follow_mouse"],
          { timeout: 1000 },
        );
        const option = JSON.parse(stdout);
        if (Number.isInteger(option.int)) actualMode = option.int;
      } catch {
        actualMode = null;
      }
      if (
        statusCursorPollGeneration !== generation ||
        statusCursorPollWindow !== window ||
        window.isDestroyed() ||
        !window.isVisible() ||
        statusPointerInputModeGeneration !== modeGeneration
      )
        return;
      // A getoption process can complete after our synchronous mode switch.
      // While we own the mode-3 override, verify an apparent mode-1 result
      // before it can clear that ownership.
      if (statusPointerFollowMouseOverride !== null && actualMode === 1) {
        try {
          actualMode = readStatusPointerFollowMouseMode();
        } catch {
          actualMode = null;
        }
      }
      if (statusPointerInputModeGeneration !== modeGeneration) return;
      const modeChanged = trackStatusPointerInputMode(actualMode);
      if (!modeChanged) return;
      const interactive = statusPointerShouldBeInteractive();
      statusPointerInteractive = interactive;
      if (!applyStatusPointerRouting(window, interactive))
        placeStatusWindow();
    };
    const stopStatusCursorPolling = () => {
      statusCursorPollGeneration += 1;
      if (statusCursorPollTimer) clearTimeout(statusCursorPollTimer);
      statusCursorPollTimer = null;
      statusCursorPollWindow = null;
      statusCursorPosition = null;
    };
    const pollStatusCursor = async (window, generation) => {
      const isCurrentPoll = () =>
        statusCursorPollGeneration === generation &&
        statusCursorPollWindow === window &&
        !window.isDestroyed() &&
        window.isVisible();
      if (!isCurrentPoll()) return;
      try {
        const [{ stdout }] = await Promise.all([
          execute("hyprctl", ["-j", "cursorpos"], { timeout: 1000 }),
          refreshStatusPointerInputSupport(window, generation),
          !statusCompositorBoundsMatchWindow(window) &&
            refreshStatusCompositorBounds(window),
        ]);
        if (!isCurrentPoll()) return;
        const point = JSON.parse(stdout);
        if (!Number.isFinite(point.x) || !Number.isFinite(point.y))
          throw new Error("Hyprland returned invalid cursor coordinates");
        statusCursorPosition = { x: point.x, y: point.y };
        statusCursorPollFailed = false;
      } catch (error) {
        if (!isCurrentPoll()) return;
        statusCursorPosition = null;
        if (!statusCursorPollFailed) {
          statusCursorPollFailed = true;
          console.error(`Hyprland status cursor query failed: ${error.message}`);
        }
      }
      if (isCurrentPoll())
        statusCursorPollTimer = setTimeout(
          () => void pollStatusCursor(window, generation),
          32,
        );
    };
    const startStatusCursorPolling = (window) => {
      if (!hyprlandWayland || statusCursorPollWindow === window) return;
      stopStatusCursorPolling();
      statusCursorPollWindow = window;
      statusCursorPollFailed = false;
      void pollStatusCursor(window, statusCursorPollGeneration);
    };
    // Registered synchronously so the rule exists before the overlay maps.
    // Hyprland hit-tests the status window's rectangle. Keep it out of that
    // hit-test until Flow's alpha catch-rect poll marks a control interactive.
    const statusPointerWindowAvailable = (window) =>
      hyprlandWayland &&
      Boolean(window) &&
      statusWindow === window &&
      !window.isDestroyed() &&
      !window.isFocusable();
    const supportsStatusPointerInput = () => {
      try {
        trackStatusPointerInputMode(readStatusPointerFollowMouseMode());
        return statusPointerInputSupported;
      } catch {
        trackStatusPointerInputMode(null);
        return false;
      }
    };
    const canUseStatusPointerInput = () =>
      statusPointerWindowAvailable(statusWindow) &&
      supportsStatusPointerInput();
    const statusPointerShouldBeInteractive = () =>
      statusPointerInputSupported &&
      (statusPointerFollowMouseMode !== 1 ||
        statusPointerRecoveryAvailable()) &&
      !statusMouseIgnored &&
      integration.getState().systemState === "active";
    const configureStatusRule = () => {
      const supported = Boolean(canUseStatusPointerInput());
      setStatusPointerInputSupported(supported);
      statusPointerInteractive = statusPointerShouldBeInteractive();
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
    const statusPointerRecoveryUnavailable = (child) => {
      if (statusPointerRecoveryChild !== child) return;
      statusPointerRecoveryChild = null;
      clearStatusPointerRecovery();
      restoreStatusPointerFollowMouseOverride();
      try {
        trackStatusPointerInputMode(readStatusPointerFollowMouseMode());
      } catch {
        trackStatusPointerInputMode(null);
      }
      const interactive = statusPointerShouldBeInteractive();
      statusPointerInteractive = interactive;
      if (
        statusWindow &&
        !statusWindow.isDestroyed() &&
        statusWindow.isVisible() &&
        !applyStatusPointerRouting(statusWindow, interactive)
      )
        placeStatusWindow();
    };
    app.on("wispr-linux-helper-created", (child) => {
      statusPointerRecoveryChild = child;
      clearStatusPointerRecovery();
      statusPointerApplied = null;
      child.on("message", (message) => {
        if (
          message.type !== "status-pointer-follow-mouse-prepared" ||
          message.requestId !== statusPointerRecoveryPending ||
          statusPointerRecoveryChild !== child ||
          helper !== child ||
          statusPointerRecoveryWindow !== statusWindow ||
          !statusWindow ||
          statusWindow.isDestroyed() ||
          !statusWindow.isVisible()
        )
          return;
        if (statusPointerRecoveryTimer)
          clearTimeout(statusPointerRecoveryTimer);
        statusPointerRecoveryTimer = null;
        statusPointerRecoveryPending = null;
        statusPointerRecoveryReady = message.ready === true;
        if (statusPointerRecoveryReady) {
          statusPointerRecoveryAttempted = false;
          statusPointerRecoveryFailureReported = false;
          void refreshStatusPointerInputSupport(
            statusPointerRecoveryWindow,
            statusCursorPollGeneration,
          );
        } else {
          reportStatusPointerRecoveryUnavailable();
          scheduleStatusPointerRecoveryRetry(statusPointerRecoveryWindow, child);
        }
      });
      child.once("disconnect", () =>
        statusPointerRecoveryUnavailable(child),
      );
      child.once("close", () => statusPointerRecoveryUnavailable(child));
      if (statusPointerFollowMouseMode === 1) requestStatusPointerRecovery();
    });
    const cleanupStatusPointerRecovery = () => {
      if (restoreStatusPointerFollowMouseOverride())
        clearStatusPointerRecovery();
    };
    app.once("before-quit", cleanupStatusPointerRecovery);
    app.once("will-quit", cleanupStatusPointerRecovery);
    process.once("exit", cleanupStatusPointerRecovery);
    const applyStatusPointerRouting = (window, interactive) => {
      const address = statusPointerClientAddress;
      if (
        !hyprlandWayland ||
        !address ||
        statusWindow !== window ||
        window.isDestroyed() ||
        !window.isVisible()
      )
        return false;

      if (interactive) {
        try {
          trackStatusPointerInputMode(readStatusPointerFollowMouseMode());
        } catch {
          trackStatusPointerInputMode(null);
        }
        if (!statusPointerInputSupported) return false;
      }

      const useSeparatePointerMode =
        interactive && statusPointerFollowMouseMode === 1;
      if (useSeparatePointerMode && !statusPointerRecoveryAvailable())
        return false;
      if (
        useSeparatePointerMode ||
        (!interactive && statusPointerFollowMouseOverride !== null)
      )
        statusPointerInputModeGeneration += 1;
      if (useSeparatePointerMode && statusPointerFollowMouseOverride === null) {
        // Hyprland's mode 1 refocuses on a press, even for no_follow_mouse
        // windows. Arm the helper before temporarily switching this control
        // interaction to mode 3 so a main-process crash can restore mode 1.
        statusPointerFollowMouseOverride = 1;
        if (
          !sendStatusPointerRecoveryMessage({
            type: "status-pointer-follow-mouse-activate",
          })
        ) {
          statusPointerFollowMouseOverride = null;
          statusPointerInputSupported = false;
          statusPointerInteractive = false;
          return applyStatusPointerRouting(window, false);
        }
      }

      const target = `window="address:${address}"`;
      const actions = [];
      if (useSeparatePointerMode) {
        actions.push(
          'if hl.get_config("input:follow_mouse") == 1 then hl.config({input={follow_mouse=3}}) end',
          `if hl.get_config("input:follow_mouse") == 3 then hl.dispatch(hl.dsp.window.set_prop({prop="no_focus",value="0",${target}})) end`,
        );
      } else {
        actions.push(
          `hl.dispatch(hl.dsp.window.set_prop({prop="no_focus",value="${interactive ? "0" : "1"}",${target}}))`,
        );
      }
      if (!interactive && statusPointerFollowMouseOverride !== null)
        actions.push(
          `if hl.get_config("input:follow_mouse") == 3 then hl.config({input={follow_mouse=${statusPointerFollowMouseOverride}}}) end`,
        );
      // Query and refresh in the same compositor turn so movement between
      // Flow's alpha poll and this transition cannot leave the old surface as
      // the pointer target. Mode 1 is restored only after no_focus is active.
      actions.push("hl.dispatch(hl.dsp.cursor.move(hl.get_cursor_pos()))");
      try {
        const output = execFileSync("hyprctl", ["eval", actions.join(";")], {
          encoding: "utf8",
          timeout: 1000,
        });
        if (!output.startsWith("ok")) throw new Error(output.trim());
        if (useSeparatePointerMode) {
          if (readStatusPointerFollowMouseMode() !== 3) {
            statusPointerFollowMouseOverride = null;
            sendStatusPointerRecoveryMessage({
              type: "status-pointer-follow-mouse-clear",
            });
            statusPointerApplied = null;
            return false;
          }
        } else if (
          !interactive &&
          statusPointerFollowMouseOverride !== null
        ) {
          const restoredMode = readStatusPointerFollowMouseMode();
          if (restoredMode === 3) {
            statusPointerApplied = null;
            return false;
          }
          statusPointerFollowMouseOverride = null;
          sendStatusPointerRecoveryMessage({
            type: "status-pointer-follow-mouse-clear",
          });
          statusPointerFollowMouseMode = restoredMode;
        }
        statusPointerApplied = interactive;
        if (reportedStatusPointerInteractive !== interactive) {
          reportedStatusPointerInteractive = interactive;
          console.info(
            `Hyprland status indicator pointer routing ${interactive ? "enabled for Flow's reported controls" : "passed through to the underlying window"}`,
          );
        }
        return true;
      } catch (error) {
        statusPointerApplied = null;
        if (useSeparatePointerMode)
          restoreStatusPointerFollowMouseOverride();
        console.error(`Hyprland status pointer routing failed: ${error.message}`);
        return false;
      }
    };
    const placeStatusWindow = () => {
      const window = statusWindow;
      const bounds = statusBounds;
      const geometryGeneration = statusGeometryGeneration;
      statusPlacement = statusPlacement
        .then(async () => {
          if (
            !bounds ||
            !window ||
            window.isDestroyed() ||
            !window.isVisible()
          )
            return;
          const queryGeneration = ++statusGeometryQueryGeneration;
          const { stdout } = await execute("hyprctl", ["-j", "clients"], {
            timeout: 1000,
          });
          if (
            statusWindow !== window ||
            statusBounds !== bounds ||
            statusGeometryGeneration !== geometryGeneration ||
            statusGeometryQueryGeneration !== queryGeneration ||
            window.isDestroyed() ||
            !window.isVisible()
          )
            return;
          const client = JSON.parse(stdout).find(
            (entry) =>
              entry.pid === process.pid &&
              statusTitles.includes(entry.initialTitle),
          );
          if (
            !client ||
            !Array.isArray(client.at) ||
            client.at.length < 2 ||
            !client.at.every(Number.isFinite) ||
            !Array.isArray(client.size) ||
            client.size.length < 2 ||
            !client.size.every(Number.isFinite)
          ) {
            statusCompositorBounds = null;
            return;
          }
          statusCompositorBounds = {
            x: client.at[0],
            y: client.at[1],
            width: client.size[0],
            height: client.size[1],
          };
          if (statusPointerClientAddress !== client.address) {
            statusPointerClientAddress = client.address;
            statusPointerApplied = null;
          }
          if (statusPointerApplied !== statusPointerInteractive)
            applyStatusPointerRouting(window, statusPointerInteractive);
          const x = Math.round(bounds.x);
          const y = Math.round(bounds.y);
          // Toggling floating mode drops the pin and recentres the window, so
          // both are restored along with the position.
          const address = `window="address:${client.address}"`;
          const actions = [
            !client.floating &&
              `hl.dsp.window.float({action="enable",${address}})`,
            !client.pinned && `hl.dsp.window.pin({action="enable",${address}})`,
            (client.at[0] !== x || client.at[1] !== y) &&
              `hl.dsp.window.move({x=${x},y=${y},${address}})`,
          ].filter(Boolean);
          if (actions.length === 0) return;
          const moving = client.at[0] !== x || client.at[1] !== y;
          const { stdout: result } = await execute(
            "hyprctl",
            [
              "eval",
              actions.map((action) => `hl.dispatch(${action})`).join(";"),
            ],
            { timeout: 1000 },
          );
          if (!result.startsWith("ok")) throw new Error(result.trim());
          if (
            statusWindow !== window ||
            statusBounds !== bounds ||
            statusGeometryGeneration !== geometryGeneration ||
            window.isDestroyed() ||
            !window.isVisible()
          )
            return;
          if (moving) {
            statusCompositorBounds = {
              ...statusCompositorBounds,
              x,
              y,
            };
          }
        })
        .catch((error) =>
          console.error(`Hyprland status placement failed: ${error.message}`),
        );
    };
    configureStatusRule();
    app.on("wispr-linux-status-window-created", (window, bounds) => {
      if (statusWindow !== window) stopStatusCursorPolling();
      statusWindow = window;
      statusBounds = bounds;
      invalidateStatusCompositorBounds();
      statusCursorPosition = null;
      statusMouseIgnored = true;
      statusPointerInputSupported = false;
      statusPointerInteractive = false;
      statusPointerApplied = null;
      statusPointerClientAddress = null;
      reportedStatusPointerInputSupported = null;
      reportedStatusPointerInteractive = null;
      // Reapply after creation so Hyprland refreshes the rule against the
      // mapped indicator instead of missing it during startup.
      configureStatusRule();
      window.__wisprFlowStatusCursor = () => {
        if (
          statusWindow !== window ||
          window.isDestroyed() ||
          !statusCursorPosition ||
          !statusCompositorBounds
        )
          return { x: -1, y: -1 };
        const electronBounds = window.getBounds();
        if (
          !Number.isFinite(electronBounds.x) ||
          !Number.isFinite(electronBounds.y) ||
          electronBounds.width !== statusCompositorBounds.width ||
          electronBounds.height !== statusCompositorBounds.height
        )
          return { x: -1, y: -1 };
        // Electron can report a zero Wayland origin while Hyprland has the mapped bounds.
        return {
          x:
            statusCursorPosition.x -
            statusCompositorBounds.x +
            electronBounds.x,
          y:
            statusCursorPosition.y -
            statusCompositorBounds.y +
            electronBounds.y,
        };
      };
      const originalSetIgnoreMouseEvents =
        window.setIgnoreMouseEvents.bind(window);
      window.setIgnoreMouseEvents = (ignore, ...args) => {
        // Electron applies Wayland input-region changes on a later surface
        // commit. Hyprland's no_focus rule already controls this window's hit
        // testing, so keep the gate in one compositor instead of racing that
        // asynchronous commit against pointer-focus refresh.
        if (statusWindow !== window || !hyprlandWayland) {
          originalSetIgnoreMouseEvents(ignore, ...args);
          if (statusWindow !== window) return;
        }
        statusMouseIgnored = Boolean(ignore);
        const interactive = statusPointerShouldBeInteractive();
        if (statusPointerInteractive === interactive) return;
        statusPointerInteractive = interactive;
        applyStatusPointerRouting(window, interactive);
        placeStatusWindow();
      };
      for (const method of ["setBounds", "setContentBounds"]) {
        const original = window[method].bind(window);
        window[method] = (next, ...rest) => {
          original(next, ...rest);
          if (statusWindow !== window) return;
          statusBounds = { ...statusBounds, ...next };
          invalidateStatusCompositorBounds();
          placeStatusWindow();
        };
      }
      window.on("resize", () => {
        if (statusWindow !== window) return;
        invalidateStatusCompositorBounds();
        void refreshStatusCompositorBounds(window);
      });
      window.on("hide", () => {
        if (statusWindow !== window) return;
        stopStatusCursorPolling();
        invalidateStatusCompositorBounds();
        statusMouseIgnored = true;
        statusPointerInteractive = false;
        statusPointerApplied = null;
        if (restoreStatusPointerFollowMouseOverride())
          clearStatusPointerRecovery();
      });
      window.on("show", () => {
        invalidateStatusCompositorBounds();
        startStatusCursorPolling(window);
        placeStatusWindow();
      });
      if (window.isVisible()) startStatusCursorPolling(window);
      window.on("closed", () => {
        if (statusWindow !== window) return;
        if (restoreStatusPointerFollowMouseOverride())
          clearStatusPointerRecovery();
        stopStatusCursorPolling();
        statusWindow = null;
        statusBounds = null;
        invalidateStatusCompositorBounds();
        statusPointerInputSupported = false;
        statusPointerInteractive = false;
        statusPointerApplied = null;
        statusPointerClientAddress = null;
      });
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
        statusPointerInputModeGeneration += 1;
        clearStatusPointerRecovery();
        if (statusPointerFollowMouseOverride !== null) {
          statusPointerFollowMouseOverride = null;
        }
        statusPointerFollowMouseMode = null;
        statusPointerApplied = null;
        configureStatusRule();
        placeStatusWindow();
        regularShortcutSignature = "";
        contextualShortcutSignature = "";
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
