// Preserve the application's native-helper framing on stdin/fd 3. Native Linux
// operations run in the parent, where Electron owns shortcuts and the clipboard.
const { execFileSync } = require("node:child_process");
const { createWriteStream } = require("node:fs");
const output = createWriteStream(null, { fd: 3, autoClose: false });
let input = "";
let followMouseOverride = null;

function restoreFollowMouseOverride() {
  if (
    !followMouseOverride ||
    !followMouseOverride.active ||
    !process.env.HYPRLAND_INSTANCE_SIGNATURE ||
    !process.env.WAYLAND_DISPLAY
  )
    return;

  const originalMode = followMouseOverride.originalMode;
  followMouseOverride = null;
  try {
    execFileSync(
      "hyprctl",
      [
        "eval",
        `if hl.get_config("input:follow_mouse") == 3 then hl.config({input={follow_mouse=${originalMode}}}) end`,
      ],
      { encoding: "utf8", timeout: 1000 },
    );
  } catch (error) {
    process.stderr.write(
      `Linux helper could not restore Hyprland input:follow_mouse: ${error.message}\n`,
    );
  }
}

function write(message) {
  const encoded = JSON.stringify(message)
    .replaceAll("+", "+1")
    .replaceAll("|", "+2");
  if (!output.write(`${encoded}|`)) process.stdin.pause();
}

output.on("drain", () => process.stdin.resume());
output.on("error", () => process.exit(1));
process.stdin.setEncoding("utf8");
process.stdin.on("data", (chunk) => {
  input += chunk;
  for (let end; (end = input.indexOf("|")) !== -1; ) {
    const frame = input.slice(0, end);
    input = input.slice(end + 1);
    try {
      const message = JSON.parse(
        frame.replaceAll("+2", "|").replaceAll("+1", "+"),
      );
      if (message.HelperAPIRequest) {
        process.send({ type: "request", request: message.HelperAPIRequest });
      }
    } catch (error) {
      process.stderr.write(`Linux helper: ${error.message}\n`);
    }
  }
  if (input.length > 100000) {
    process.stderr.write("Linux helper: oversized IPC frame\n");
    process.exit(1);
  }
});
process.on("message", (message) => {
  if (message.type === "status-pointer-follow-mouse-prepare") {
    let ready = false;
    try {
      const stdout = execFileSync(
        "hyprctl",
        ["-j", "getoption", "input:follow_mouse"],
        { encoding: "utf8", timeout: 1000 },
      );
      const mode = JSON.parse(stdout).int;
      ready =
        process.env.HYPRLAND_INSTANCE_SIGNATURE !== undefined &&
        process.env.WAYLAND_DISPLAY !== undefined &&
        message.originalMode === 1 &&
        mode === message.originalMode;
    } catch {}
    followMouseOverride = ready
      ? { originalMode: message.originalMode, active: false }
      : null;
    process.send({
      type: "status-pointer-follow-mouse-prepared",
      requestId: message.requestId,
      ready,
    });
    return;
  }
  if (message.type === "status-pointer-follow-mouse-activate") {
    if (followMouseOverride) followMouseOverride.active = true;
    return;
  }
  if (message.type === "status-pointer-follow-mouse-clear") {
    if (followMouseOverride) followMouseOverride.active = false;
    return;
  }
  if (message.type === "response")
    write({ HelperAPIResponse: message.response });
  if (message.type === "event") {
    write({
      HelperAPIRequest: {
        uuid: crypto.randomUUID(),
        [message.name]: message.body,
      },
    });
  }
  if (message.type === "shutdown") output.end(() => process.exit(0));
});
process.on("disconnect", () => {
  restoreFollowMouseOverride();
  process.exit(0);
});
process.stdin.on("end", () => {
  restoreFollowMouseOverride();
  process.exit(0);
});
process.once("SIGTERM", () => {
  restoreFollowMouseOverride();
  process.exit(0);
});
process.once("exit", restoreFollowMouseOverride);
