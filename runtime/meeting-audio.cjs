"use strict";

const { app, ipcMain } = require("electron");
const { execFile, spawn } = require("node:child_process");
const { promisify } = require("node:util");

const execute = promisify(execFile);
const START = "whsprflow:meeting-audio:start";
const STOP = "whsprflow:meeting-audio:stop";
const CHUNK = "whsprflow:meeting-audio:chunk";
const ERROR = "whsprflow:meeting-audio:error";
const ACK = "whsprflow:meeting-audio:ack";
const FAIL = "whsprflow:meeting-audio:fail";
const SESSION_ID = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i;
const SAMPLE_RATE = 48_000;
const FRAME_BYTES = 1_920; // 20 ms, mono, signed 16-bit PCM.
const MAX_PENDING_BYTES = SAMPLE_RATE * 2 * 2;
const MAX_IN_FLIGHT_FRAMES = 8;
const START_TIMEOUT_MS = 4_000;
const ACK_TIMEOUT_MS = 2_000;

async function defaultMonitor() {
  const { stdout: sinkOutput } = await execute(
    "pactl",
    ["get-default-sink"],
    { timeout: 1_500, maxBuffer: 64 * 1024 },
  );
  const sink = sinkOutput.trim();
  if (
    !sink ||
    /^auto_null(?:_\d+)?$/.test(sink) ||
    /[\r\n]/.test(sink) ||
    !/^[A-Za-z0-9_.:-]+$/.test(sink)
  ) {
    throw new Error("PulseAudio has no usable default output device");
  }

  const monitor = `${sink}.monitor`;
  const { stdout: sourceOutput } = await execute(
    "pactl",
    ["list", "short", "sources"],
    { timeout: 1_500, maxBuffer: 256 * 1024 },
  );
  const sources = new Set(
    sourceOutput
      .split("\n")
      .map((line) => line.trim().split(/\s+/)[1])
      .filter(Boolean),
  );
  if (!sources.has(monitor)) {
    throw new Error("The default output has no PulseAudio monitor source");
  }
  return monitor;
}

function install(integration) {
  if (process.platform !== "linux") return;

  const sessions = new Map();
  const senderSessions = new WeakMap();

  function hubContents() {
    const window = integration.getState()?.hubWindow;
    if (!window || window.isDestroyed()) return null;
    const contents = window.webContents;
    return contents && !contents.isDestroyed() ? contents : null;
  }

  function assertHubSender(event) {
    if (
      event.sender !== hubContents() ||
      event.senderFrame !== event.sender.mainFrame
    ) {
      throw new Error("Meeting audio is only available to the Flow Hub");
    }
  }

  function sessionFor(sender, sessionId) {
    const session = sessions.get(sessionId);
    return session?.sender === sender ? session : null;
  }

  function sendError(session, message) {
    if (session.sender.isDestroyed()) return;
    try {
      session.sender.send(ERROR, session.id, message.slice(0, 300));
    } catch {
      // The renderer may be closing while the PulseAudio stream fails.
    }
  }

  function stopChild(child) {
    if (!child || child.exitCode !== null || child.signalCode !== null) return;
    child.kill("SIGTERM");
    const killTimer = setTimeout(() => {
      if (child.exitCode === null && child.signalCode === null)
        child.kill("SIGKILL");
    }, 1_000);
    killTimer.unref();
  }

  function finish(session, reason) {
    if (session.stopping) return;
    session.stopping = true;
    clearTimeout(session.startTimer);
    clearTimeout(session.ackTimer);
    clearTimeout(session.monitorCheckTimer);
    sessions.delete(session.id);
    senderSessions.delete(session.sender);
    session.sender.removeListener("destroyed", session.onDestroyed);
    session.sender.removeListener("render-process-gone", session.onRendererGone);
    session.sender.removeListener("did-start-navigation", session.onNavigation);
    stopChild(session.capture);
    stopChild(session.watcher);
    if (!session.started) {
      session.rejectStart?.(
        new Error(reason ?? "Meeting audio capture stopped before audio started"),
      );
    }
  }

  function fail(session, error) {
    if (session.stopping) return;
    const message = error instanceof Error ? error.message : String(error);
    sendError(session, message);
    finish(session, message);
  }

  function armAckTimeout(session) {
    clearTimeout(session.ackTimer);
    if (session.inFlight.size === 0) return;
    session.ackTimer = setTimeout(
      () => fail(session, "The meeting audio renderer stopped consuming audio"),
      ACK_TIMEOUT_MS,
    );
  }

  function flush(session) {
    if (session.stopping) return;
    while (
      session.pending.length >= FRAME_BYTES &&
      session.inFlight.size < MAX_IN_FLIGHT_FRAMES
    ) {
      const frame = session.pending.subarray(0, FRAME_BYTES);
      session.pending = session.pending.subarray(FRAME_BYTES);
      const sequence = ++session.sequence;
      session.inFlight.add(sequence);
      try {
        session.sender.send(CHUNK, session.id, sequence, Uint8Array.from(frame));
      } catch (error) {
        fail(session, error);
        return;
      }
      session.firstFrameSent = true;
    }

    if (session.inFlight.size >= MAX_IN_FLIGHT_FRAMES) session.capture.stdout.pause();
    else session.capture.stdout.resume();
    armAckTimeout(session);
  }

  function scheduleMonitorCheck(session) {
    if (session.monitorCheckTimer || session.stopping) return;
    session.monitorCheckTimer = setTimeout(async () => {
      session.monitorCheckTimer = null;
      try {
        const current = await defaultMonitor();
        if (current !== session.monitor) {
          throw new Error("The default output monitor changed during meeting audio capture");
        }
      } catch (error) {
        fail(session, new Error(`System audio source disappeared: ${error.message}`));
      }
    }, 150);
  }

  async function start(event, sessionId) {
    assertHubSender(event);
    if (typeof sessionId !== "string" || !SESSION_ID.test(sessionId)) {
      throw new Error("Invalid meeting audio session id");
    }
    if (senderSessions.has(event.sender)) {
      throw new Error("A meeting audio capture is already active in Flow Hub");
    }
    let resolveStart;
    let rejectStart;
    const started = new Promise((resolve, reject) => {
      resolveStart = resolve;
      rejectStart = reject;
    });
    started.catch(() => {});
    const session = {
      id: sessionId,
      monitor: null,
      sender: event.sender,
      pending: Buffer.alloc(0),
      sequence: 0,
      inFlight: new Set(),
      started: false,
      firstFrameSent: false,
      stopping: false,
      resolveStart,
      rejectStart,
      capture: null,
      watcher: null,
      startTimer: null,
      ackTimer: null,
      monitorCheckTimer: null,
      watcherBuffer: "",
    };
    session.onDestroyed = () => finish(session);
    session.onRendererGone = () => finish(session);
    session.onNavigation = (_event, _url, isInPlace, isMainFrame) => {
      if (isMainFrame && !isInPlace) finish(session);
    };
    sessions.set(session.id, session);
    senderSessions.set(session.sender, session.id);
    session.sender.once("destroyed", session.onDestroyed);
    session.sender.once("render-process-gone", session.onRendererGone);
    session.sender.on("did-start-navigation", session.onNavigation);

    try {
      // Reserve the session before the asynchronous preflight so stop, quit,
      // navigation and another start cannot leave a capture behind.
      session.monitor = await defaultMonitor();
      if (session.stopping) return started;
      assertHubSender(event);
      session.watcher = spawn("pactl", ["subscribe"], {
        env: { ...process.env, LC_ALL: "C" },
        stdio: ["ignore", "pipe", "ignore"],
      });
      session.watcher.stdout.setEncoding("utf8");
      session.watcher.stdout.on("data", (chunk) => {
        session.watcherBuffer += chunk;
        if (session.watcherBuffer.length > 16_384) {
          session.watcherBuffer = session.watcherBuffer.slice(-8_192);
        }
        for (let end; (end = session.watcherBuffer.indexOf("\n")) !== -1; ) {
          const line = session.watcherBuffer.slice(0, end);
          session.watcherBuffer = session.watcherBuffer.slice(end + 1);
          if (/ on (?:source|sink|server) #/.test(line))
            scheduleMonitorCheck(session);
        }
      });
      session.watcher.once("error", (error) => fail(session, error));
      session.watcher.once("close", (code, signal) => {
        if (!session.stopping) {
          fail(session, new Error(`PulseAudio monitor watcher exited (${code ?? signal})`));
        }
      });

      session.capture = spawn(
        "parec",
        [
          "--raw",
          "--format=s16le",
          `--rate=${SAMPLE_RATE}`,
          "--channels=1",
          `--device=${session.monitor}`,
          "--latency-msec=20",
        ],
        { stdio: ["ignore", "pipe", "pipe"] },
      );
      session.capture.stdout.on("data", (chunk) => {
        if (session.stopping) return;
        session.pending = session.pending.length
          ? Buffer.concat([session.pending, chunk])
          : Buffer.from(chunk);
        if (session.pending.length > MAX_PENDING_BYTES) {
          fail(session, new Error("Meeting audio exceeded the bounded PCM queue"));
          return;
        }
        flush(session);
      });
      session.capture.stderr.setEncoding("utf8");
      session.capture.stderr.on("data", (chunk) => {
        session.captureError = `${session.captureError ?? ""}${chunk}`.slice(-1_000);
      });
      session.capture.once("error", (error) => fail(session, error));
      session.capture.once("close", (code, signal) => {
        if (!session.stopping) {
          const detail = session.captureError?.trim();
          fail(
            session,
            new Error(
              detail || `PulseAudio monitor capture exited (${code ?? signal})`,
            ),
          );
        }
      });
      session.startTimer = setTimeout(
        () => fail(session, new Error("PulseAudio monitor produced no audio")),
        START_TIMEOUT_MS,
      );
    } catch (error) {
      finish(session);
      throw error;
    }

    return started;
  }

  ipcMain.handle(START, start);
  ipcMain.handle(STOP, (event, sessionId) => {
    assertHubSender(event);
    const session = sessionFor(event.sender, sessionId);
    if (!session) return false;
    finish(session);
    return true;
  });
  ipcMain.on(ACK, (event, sessionId, sequence) => {
    try {
      assertHubSender(event);
    } catch {
      return;
    }
    const session = sessionFor(event.sender, sessionId);
    if (!session || !Number.isSafeInteger(sequence) || !session.inFlight.delete(sequence))
      return;
    if (!session.started && session.firstFrameSent) {
      session.started = true;
      clearTimeout(session.startTimer);
      session.resolveStart();
    }
    flush(session);
  });
  ipcMain.on(FAIL, (event, sessionId, sequence, message) => {
    try {
      assertHubSender(event);
    } catch {
      return;
    }
    const session = sessionFor(event.sender, sessionId);
    if (!session || !session.inFlight.has(sequence)) return;
    fail(session, new Error(`Meeting audio renderer failed: ${String(message).slice(0, 200)}`));
  });

  app.once("before-quit", () => {
    for (const session of sessions.values()) finish(session);
  });
}

module.exports = { install };
