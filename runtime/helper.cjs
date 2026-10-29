// Preserve the application's native-helper framing on stdin/fd 3. Native Linux
// operations run in the parent, where Electron owns shortcuts and the clipboard.
const { createWriteStream } = require("node:fs");
const output = createWriteStream(null, { fd: 3, autoClose: false });
let input = "";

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
process.on("disconnect", () => process.exit(0));
process.stdin.on("end", () => process.exit(0));
