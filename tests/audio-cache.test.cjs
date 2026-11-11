const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs/promises');
const os = require('node:os');
const path = require('node:path');
const { KEEP_RECENT_MS, pruneAudioCache } = require('../audio-cache.cjs');

async function makeCache(files) {
  const directory = await fs.mkdtemp(path.join(os.tmpdir(), 'compas-cache-'));
  for (const { name, size, ageMs } of files) {
    const filePath = path.join(directory, name);
    await fs.writeFile(filePath, Buffer.alloc(size));
    const time = new Date(Date.now() - ageMs);
    await fs.utimes(filePath, time, time);
  }
  return directory;
}

test('removes the least recently used files until the cache fits', async () => {
  const hour = 60 * 60 * 1000;
  const directory = await makeCache([
    { name: 'old.cmpcache', size: 400, ageMs: 5 * hour },
    { name: 'older.p2.t1000000.cmpcache', size: 400, ageMs: 9 * hour },
    { name: 'recent.cmpcache', size: 400, ageMs: hour },
    { name: 'notes.txt', size: 5000, ageMs: 9 * hour }
  ]);
  const result = await pruneAudioCache(directory, { limitBytes: 900 });
  const left = (await fs.readdir(directory)).sort();
  assert.deepEqual(left, ['notes.txt', 'old.cmpcache', 'recent.cmpcache']);
  assert.equal(result.removed, 1);
  assert.equal(result.totalBytes, 800);
  await fs.rm(directory, { recursive: true, force: true });
});

test('keeps files of songs that are loaded right now, even over the limit', async () => {
  const directory = await makeCache([
    { name: 'playing.cmpcache', size: 1000, ageMs: KEEP_RECENT_MS / 2 },
    { name: 'next.cmpcache', size: 1000, ageMs: KEEP_RECENT_MS / 4 }
  ]);
  const result = await pruneAudioCache(directory, { limitBytes: 100 });
  assert.equal(result.removed, 0);
  assert.equal((await fs.readdir(directory)).length, 2);
  await fs.rm(directory, { recursive: true, force: true });
});

test('removes interrupted writes and ignores a missing folder', async () => {
  const directory = await makeCache([
    { name: 'a.cmpcache.123.tmp', size: 10, ageMs: 2 * 60 * 60 * 1000 },
    { name: 'b.cmpcache.456.tmp', size: 10, ageMs: 1000 }
  ]);
  await pruneAudioCache(directory);
  assert.deepEqual(await fs.readdir(directory), ['b.cmpcache.456.tmp']);
  await fs.rm(directory, { recursive: true, force: true });
  assert.deepEqual(await pruneAudioCache(path.join(directory, 'missing')), { removed: 0, freedBytes: 0, totalBytes: 0 });
});
