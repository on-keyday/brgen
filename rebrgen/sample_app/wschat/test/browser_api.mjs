// The WebSocket API of a browser (Node 22 has the same one): what web/index.html does.
// usage: node test/browser_api.mjs PORT
const port = process.argv[2];
const url = `ws://127.0.0.1:${port}/chat`;
function open() {
  return new Promise((resolve, reject) => {
    const ws = new WebSocket(url);
    ws.got = [];
    ws.onmessage = (e) => ws.got.push(e.data);
    ws.onopen = () => resolve(ws);
    ws.onerror = () => reject(new Error("error"));
  });
}
const until = (f) => new Promise((resolve, reject) => {
  const t = setTimeout(() => reject(new Error("timeout")), 5000);
  const i = setInterval(() => { if (f()) { clearInterval(i); clearTimeout(t); resolve(); } }, 10);
});
const a = await open(), b = await open();
const text = "こんにちは " + "x".repeat(1000);
a.send(text);
await until(() => b.got.some((m) => m.endsWith(": " + text)));
const big = "y".repeat(60000); // a 16 bit length, masked by the runtime
b.send(big);
await until(() => a.got.some((m) => m.endsWith(": " + big)));
const closed = new Promise((resolve) => { a.onclose = (e) => resolve(e); });
a.close(1000, "bye");
const e = await closed;
if (e.code !== 1000 || !e.wasClean) throw new Error(`close ${e.code} ${e.wasClean}`);
b.close();
console.log("browser api: ok");
