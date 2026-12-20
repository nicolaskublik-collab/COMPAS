// Opens the packaged Mac app for a few seconds: it must stay open, show its window and create
// its data, and its engine must answer.
const fs = require('node:fs');
const os = require('node:os');
const path = require('node:path');
const { spawn, execFileSync } = require('node:child_process');

// Shown by GitHub as an annotation, readable without opening the log.
function fail(message) {
  console.log(`::error::${String(message).replace(/\s*\n\s*/g, ' | ')}`);
  process.exit(1);
}
process.on('uncaughtException', (error) => fail(error.stack));
process.on('unhandledRejection', (error) => fail(error.stack));

const contents = path.resolve(__dirname, '..', 'dist', 'mac', 'Compas.app', 'Contents');
const engine = path.join(contents, 'Resources', 'native', 'compas-audio');
console.log('Interfaces:', execFileSync(engine, ['--list-devices', 'core'], { encoding: 'utf8' }).trim());
console.log(execFileSync('otool', ['-L', engine], { encoding: 'utf8' }));

const userData = fs.mkdtempSync(path.join(os.tmpdir(), 'compas-smoke-'));
const app = spawn(path.join(contents, 'MacOS', 'Compas'), [`--user-data-dir=${userData}`, '--remote-debugging-port=9333'], { stdio: ['ignore', 'pipe', 'pipe'] });
let output = '';
for (const stream of [app.stdout, app.stderr]) stream.on('data', (data) => { output += data; });
app.once('exit', (code) => fail(`The app closed by itself (${code}). ${output.slice(-1500)}`));
setTimeout(async () => {
  const pages = await (await fetch('http://127.0.0.1:9333/json')).json();
  const page = pages.find((item) => item.url.includes('index.html'));
  if (!page) throw new Error(`The window did not open: ${JSON.stringify(pages)} ${output.slice(-1500)}`);
  const socket = new WebSocket(page.webSocketDebuggerUrl);
  await new Promise((resolve) => { socket.onopen = resolve; });
  const answer = new Promise((resolve) => { socket.onmessage = (event) => resolve(JSON.parse(event.data)); });
  const expression = `JSON.stringify({ status: document.querySelector('#status-message').textContent,
    api: document.querySelector('#setup-api').value, assistant: document.querySelector('#setup-dialog').open,
    devices: document.querySelector('#setup-device').options.length, setup: document.querySelector('#setup-status').textContent })`;
  socket.send(JSON.stringify({ id: 1, method: 'Runtime.evaluate', params: { expression } }));
  const state = JSON.parse((await answer).result.result.value);
  console.log(`::notice::${JSON.stringify(state)}`);
  console.log(state, fs.readdirSync(userData).filter((name) => name.endsWith('.json')));
  if (state.api !== 'core' || !state.assistant || /No se pud/.test(state.status + state.setup)) throw new Error(`The app did not start correctly: ${JSON.stringify(state)}`);
  app.removeAllListeners('exit');
  app.kill();
  process.exit(0);
}, 12000);
