"use strict";

const { execFile } = require("node:child_process");
const { readFileSync } = require("node:fs");
const { createInterface } = require("node:readline");
const { basename } = require("node:path");
const { promisify } = require("node:util");

const execute = promisify(execFile);
const input = createInterface({ input: process.stdin });
const ownerPid = Number(process.env.WISPR_FLOW_MEDIA_PARENT_PID);
const flowBinary = normalize(basename(process.env.WISPR_FLOW_MEDIA_BINARY ?? ""));
let active = null;
let lastMediaState = null;
let queue = Promise.resolve();
let pollTimer = null;
let closing = false;

function normalize(value) {
  return String(value).toLowerCase().replace(/[^a-z0-9]/g, "");
}

function send(message) {
  process.stdout.write(`${JSON.stringify(message)}\n`);
}

function enqueue(operation) {
  const result = queue.then(operation, operation);
  queue = result.catch(() => {});
  return result;
}

async function run(command, args, timeout = 1200) {
  const { stdout } = await execute(command, args, {
    encoding: "utf8",
    maxBuffer: 1024 * 1024,
    timeout,
  });
  return stdout;
}

async function listPlayers() {
  const output = await run("gdbus", [
    "call",
    "--session",
    "--dest",
    "org.freedesktop.DBus",
    "--object-path",
    "/org/freedesktop/DBus",
    "--method",
    "org.freedesktop.DBus.ListNames",
  ]);
  return [...output.matchAll(/'([^']+)'/g)]
    .map((match) => match[1])
    .filter((name) => /^org\.mpris\.MediaPlayer2\.[A-Za-z0-9_.-]+$/.test(name));
}

async function getProperty(service, iface, property) {
  try {
    return await run("gdbus", [
      "call",
      "--session",
      "--dest",
      service,
      "--object-path",
      "/org/mpris/MediaPlayer2",
      "--method",
      "org.freedesktop.DBus.Properties.Get",
      iface,
      property,
    ]);
  } catch {
    return null;
  }
}

async function getNameOwner(service) {
  try {
    const output = await run("gdbus", [
      "call",
      "--session",
      "--dest",
      "org.freedesktop.DBus",
      "--object-path",
      "/org/freedesktop/DBus",
      "--method",
      "org.freedesktop.DBus.GetNameOwner",
      service,
    ]);
    return stringValue(output);
  } catch {
    return null;
  }
}

function stringValue(output) {
  return output?.match(/<\s*'([^']*)'\s*>/)?.[1] ??
    output?.match(/\(\s*'([^']*)'/)?.[1] ??
    null;
}

function booleanValue(output) {
  return output !== null && /\btrue\b/i.test(output);
}

async function inspectPlayer(service, details = false) {
  const [statusOutput, pauseOutput, desktopEntryOutput, identityOutput, owner] =
    await Promise.all([
      getProperty(service, "org.mpris.MediaPlayer2.Player", "PlaybackStatus"),
      getProperty(service, "org.mpris.MediaPlayer2.Player", "CanPause"),
      details
        ? getProperty(service, "org.mpris.MediaPlayer2", "DesktopEntry")
        : Promise.resolve(null),
      details
        ? getProperty(service, "org.mpris.MediaPlayer2", "Identity")
        : Promise.resolve(null),
      details ? getNameOwner(service) : Promise.resolve(null),
    ]);
  const status = stringValue(statusOutput);
  if (!status) return null;
  return {
    service,
    status,
    canPause: booleanValue(pauseOutput),
    desktopEntry: stringValue(desktopEntryOutput) ?? "",
    identity: stringValue(identityOutput) ?? "",
    owner,
  };
}

async function mediaSnapshot(details = false) {
  let names;
  try {
    names = await listPlayers();
  } catch {
    return { known: false, players: [] };
  }
  const players = await Promise.all(
    names.map((service) => inspectPlayer(service, details)),
  );
  return { known: true, players: players.filter(Boolean) };
}

function mediaPayload(snapshot) {
  return {
    isKnownMediaPlaying: snapshot.known,
    isMediaPausable: snapshot.players.some(
      (player) => player.status === "Playing" && player.canPause,
    ),
    isMediaPlaying: snapshot.players.some(
      (player) => player.status === "Playing",
    ),
  };
}

function reportMedia(snapshot, force = false) {
  const payload = mediaPayload(snapshot);
  if (
    force ||
    !lastMediaState ||
    Object.keys(payload).some((key) => payload[key] !== lastMediaState[key])
  ) {
    lastMediaState = payload;
    send({ type: "media-state", payload });
  }
  return payload;
}

async function listSinkInputs() {
  try {
    const output = await run("pactl", ["-f", "json", "list", "sink-inputs"]);
    const streams = JSON.parse(output);
    return Array.isArray(streams) ? streams : null;
  } catch {
    return null;
  }
}

function streamProperties(stream) {
  return stream?.properties && typeof stream.properties === "object"
    ? stream.properties
    : {};
}

function streamIdentity(stream) {
  const index = Number(stream?.index);
  if (!Number.isInteger(index)) return null;
  const properties = streamProperties(stream);
  const identity = {
    index,
    pid: properties["application.process.id"] ?? "",
    binary: properties["application.process.binary"] ?? "",
    appId: properties["application.id"] ?? "",
    appName: properties["application.name"] ?? "",
  };
  if (!identity.pid && !identity.binary && !identity.appId && !identity.appName)
    return null;
  return JSON.stringify(identity);
}

function isMuted(stream) {
  return stream?.mute === true || stream?.mute === "yes";
}

function isCommunicationStream(stream) {
  return ["communication", "phone", "call"].includes(
    String(streamProperties(stream)["media.role"] ?? "").toLowerCase(),
  );
}

function processParent(pid) {
  try {
    const stat = readFileSync(`/proc/${pid}/stat`, "utf8");
    const endOfCommand = stat.lastIndexOf(")");
    return Number(stat.slice(endOfCommand + 2).split(" ")[1]);
  } catch {
    return null;
  }
}

function isFlowProcess(pid) {
  if (!Number.isInteger(pid) || pid <= 0) return false;
  const appPid = active?.ownerPid ?? ownerPid;
  let current = pid;
  for (let depth = 0; depth < 32 && current > 1; depth += 1) {
    if (current === appPid) return true;
    const parent = processParent(current);
    if (!parent || parent === current) break;
    current = parent;
  }
  return false;
}

function isFlowStream(stream) {
  const properties = streamProperties(stream);
  const pid = Number(properties["application.process.id"]);
  if (isFlowProcess(pid)) return true;
  const binary = normalize(basename(properties["application.process.binary"] ?? ""));
  const appId = normalize(properties["application.id"] ?? "");
  const appName = normalize(properties["application.name"] ?? "");
  return (
    (flowBinary && flowBinary !== "electron" && binary === flowBinary) ||
    [appId, appName].some((value) => value === "wisprflow")
  );
}

async function setStreamMuted(stream, muted) {
  await run("pactl", ["set-sink-input-mute", String(stream.index), muted ? "1" : "0"]);
}

async function muteNewStreams() {
  if (!active?.recording || !active.muteAudio) return;
  const streams = await listSinkInputs();
  if (!streams) return;
  for (const stream of streams) {
    const identity = streamIdentity(stream);
    if (!identity) continue;
    if (active.seenStreams.has(identity)) {
      // Once the user unmutes a stream, leave both its state and any later
      // manual mute alone for the rest of this dictation.
      if (!isMuted(stream)) active.muted.delete(identity);
      continue;
    }
    if (isMuted(stream) || isCommunicationStream(stream) || isFlowStream(stream))
      continue;
    try {
      await setStreamMuted(stream, true);
      active.seenStreams.add(identity);
      active.muted.set(identity, stream.index);
    } catch {
      // The stream may have disappeared between the list and mute requests.
    }
  }
}

function tokens(values) {
  return values
    .flatMap((value) => String(value).toLowerCase().split(/[^a-z0-9]+/))
    .filter((value) => value.length >= 3);
}

function playerHasCommunicationStream(player, streams) {
  const playerTokens = new Set(
    tokens([
      player.service.split(".").at(-1),
      player.desktopEntry,
      player.identity,
    ]),
  );
  if (!playerTokens.size) return false;
  return streams.some((stream) => {
    if (!isCommunicationStream(stream)) return false;
    const properties = streamProperties(stream);
    return tokens([
      properties["application.process.binary"],
      properties["application.id"],
      properties["application.name"],
    ]).some((token) => playerTokens.has(token));
  });
}

async function pausePlayers(snapshot, streams) {
  if (!active?.pauseAudio) return;
  for (const player of snapshot.players) {
    if (
      player.status !== "Playing" ||
      !player.canPause ||
      !player.owner ||
      playerHasCommunicationStream(player, streams)
    )
      continue;
    try {
      if ((await getNameOwner(player.service)) !== player.owner) continue;
      await run("gdbus", [
        "call",
        "--session",
        "--dest",
        player.service,
        "--object-path",
        "/org/mpris/MediaPlayer2",
        "--method",
        "org.mpris.MediaPlayer2.Player.Pause",
      ]);
      // Some players acknowledge Pause before their status changes. Keep
      // ownership until that transition is observed, including after stop.
      active.paused.set(player.service, {
        owner: player.owner,
        confirmed: false,
        deadline: Date.now() + 10000,
      });
    } catch {
      // The player may have exited or stopped accepting control.
    }
  }
}

async function startDictation(command) {
  if (active && !active.recording) await restoreMedia();
  if (active || closing) return;
  if (command.muteAudio !== true && command.pauseAudio !== true) return;
  active = {
    recording: true,
    muteAudio: command.muteAudio === true,
    pauseAudio: command.pauseAudio === true,
    ownerPid: Number(command.ownerPid) || ownerPid,
    muted: new Map(),
    seenStreams: new Set(),
    paused: new Map(),
  };
  const snapshot = await mediaSnapshot(true);
  reportMedia(snapshot, true);
  const streams = active.pauseAudio ? await listSinkInputs() : [];
  await pausePlayers(snapshot, streams ?? []);
  await muteNewStreams();
  schedulePoll();
}

async function reconcilePlayers() {
  if (!active) return;
  for (const [service, state] of active.paused) {
    const status = stringValue(
      await getProperty(service, "org.mpris.MediaPlayer2.Player", "PlaybackStatus"),
    );
    if (status === "Paused") state.confirmed = true;
    else if (status && (state.confirmed || status === "Stopped"))
      active.paused.delete(service);
  }
}

async function restoreMedia() {
  const session = active;
  if (!session) return;
  session.recording = false;

  const streams = session.muted.size ? await listSinkInputs() : [];
  if (streams) {
    for (const [identity, index] of session.muted) {
      const stream = streams.find((candidate) => streamIdentity(candidate) === identity);
      if (!stream || !isMuted(stream)) {
        session.muted.delete(identity);
        continue;
      }
      try {
        await setStreamMuted({ ...stream, index }, false);
        session.muted.delete(identity);
      } catch {
        // Retain ownership so a transient server failure can be retried.
      }
    }
  }

  for (const [service, state] of session.paused) {
    const owner = await getNameOwner(service);
    if (owner === null) {
      // A missing owner may be a transient bus failure. Only discard a
      // player when a successful name listing proves it has disappeared.
      try {
        if (!(await listPlayers()).includes(service)) session.paused.delete(service);
      } catch {}
      continue;
    }
    if (owner !== state.owner) {
      session.paused.delete(service);
      continue;
    }
    const status = stringValue(
      await getProperty(service, "org.mpris.MediaPlayer2.Player", "PlaybackStatus"),
    );
    if (!status) continue;
    if (status !== "Paused") {
      if (state.confirmed || status === "Stopped" || Date.now() >= state.deadline)
        session.paused.delete(service);
      continue;
    }
    try {
      await run("gdbus", [
        "call",
        "--session",
        "--dest",
        service,
        "--object-path",
        "/org/mpris/MediaPlayer2",
        "--method",
        "org.mpris.MediaPlayer2.Player.Play",
      ]);
      session.paused.delete(service);
    } catch {
      // Retry instead of losing the only record of what Flow paused.
    }
  }

  if (!session.muted.size && !session.paused.size) {
    active = null;
    clearTimeout(pollTimer);
    pollTimer = null;
    reportMedia(await mediaSnapshot(), true);
    if (closing) process.stdout.end();
  } else schedulePoll();
}

function schedulePoll() {
  if (pollTimer || !active) return;
  pollTimer = setTimeout(() => {
    pollTimer = null;
    enqueue(poll).catch(() => {});
  }, 500);
}

async function poll() {
  if (!active) return;
  try {
    if (active.recording) {
      reportMedia(await mediaSnapshot());
      await reconcilePlayers();
      await muteNewStreams();
    } else await restoreMedia();
  } finally {
    schedulePoll();
  }
}

async function shutdown() {
  closing = true;
  await restoreMedia();
  if (!active) process.stdout.end();
}

async function handle(command) {
  if (command.type === "start") return startDictation(command);
  if (command.type === "stop") return restoreMedia();
  if (command.type === "shutdown") return shutdown();
}

input.on("line", (line) => {
  let command;
  try {
    command = JSON.parse(line);
  } catch {
    return;
  }
  enqueue(() => handle(command)).catch(() => {});
});

input.on("close", () => {
  enqueue(shutdown).catch(() => {});
});

process.stdout.on("error", () => {});
