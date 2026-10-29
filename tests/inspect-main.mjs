// Evaluate an expression in the Electron main process through its inspector.
// Usage: node inspect-main.mjs http://127.0.0.1:PORT 'expression'
// Prints the JSON value; exits non-zero when the expression throws.
const [endpoint, expression] = process.argv.slice(2);
const targets = await (await fetch(`${endpoint}/json/list`)).json();
const url = targets[0]?.webSocketDebuggerUrl;
if (!url) throw new Error("No Electron main-process inspector target");

const socket = new WebSocket(url);
const timer = setTimeout(() => {
  console.error("Inspector request timed out");
  process.exit(1);
}, 10000);
await new Promise((resolve, reject) => {
  socket.addEventListener("open", resolve, { once: true });
  socket.addEventListener("error", reject, { once: true });
});
const reply = new Promise((resolve) =>
  socket.addEventListener("message", (event) => {
    const message = JSON.parse(event.data);
    if (message.id === 1) resolve(message);
  }),
);
socket.send(
  JSON.stringify({
    id: 1,
    method: "Runtime.evaluate",
    params: { expression, returnByValue: true, awaitPromise: true },
  }),
);
const { result, error } = await reply;
clearTimeout(timer);
socket.close();
if (error || result.exceptionDetails) {
  console.error(JSON.stringify(error ?? result.exceptionDetails));
  process.exit(1);
}
console.log(JSON.stringify(result.result.value));
