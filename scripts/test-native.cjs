// Runs every self-test built into the native audio engine and stops at the first failure.
const path = require('node:path');
const { spawnSync } = require('node:child_process');

const engine = path.resolve(__dirname, '..', 'native', 'build', 'Release',
  process.platform === 'win32' ? 'compas-audio.exe' : 'compas-audio');
const tests = [
  'pitch',
  'pitch-alignment',
  'tempo-sync',
  'tempo-sync-opt-in',
  'shared-tempo-ratio',
  'pitch-protection',
  'click-routing',
  'route-fallback',
  'transition-fade',
  'dual-deck-crossfade',
  'song-swap',
  'loop-crossfade',
  'declick',
  'watchdog',
  'output-tone',
  'tempo-reference',
  'track-cache',
  'transposed-cache',
  'pad',
  'pad-transport'
];

for (const test of tests) {
  const result = spawnSync(engine, [`--test-${test}`], { encoding: 'utf8', windowsHide: true });
  if (result.error) {
    console.error(`No se pudo ejecutar el motor de audio: ${result.error.message}`);
    process.exit(1);
  }
  const output = (result.stdout || '').trim();
  console.log(`${result.status === 0 ? 'ok  ' : 'FAIL'} ${test} ${output}`);
  if (result.status !== 0) process.exit(result.status ?? 1);
}
