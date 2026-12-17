const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs/promises');
const os = require('node:os');
const path = require('node:path');
const { JsonStore, keepValid } = require('../json-store.cjs');

const parse = (value) => {
  if (typeof value.n !== 'number') throw new Error('invalid');
  return value;
};

async function withStore(run) {
  const root = await fs.mkdtemp(path.join(os.tmpdir(), 'compas-store-'));
  try {
    await run(new JsonStore(path.join(root, 'data.json')), root);
  } finally {
    await fs.rm(root, { recursive: true, force: true });
  }
}

test('many saves at once end with the last one, readable', () => withStore(async (store) => {
  await Promise.all(Array.from({ length: 100 }, (_, n) => store.save({ n })));
  assert.deepEqual(await store.load(parse), { value: { n: 99 }, source: 'file' });
}));

test('a damaged file is recovered from the backup and kept aside', () => withStore(async (store, root) => {
  await store.save({ n: 7 });
  await store.load(parse);
  await fs.writeFile(store.filePath, '{"n": 8');
  assert.deepEqual(await store.load(parse), { value: { n: 7 }, source: 'backup' });
  assert.equal((await fs.readdir(root)).some((name) => name.includes('.danado-')), true);
}));

test('without a backup the app still opens, and a first run is not reported as damage', () => withStore(async (store) => {
  assert.deepEqual(await store.load(parse), { value: undefined, source: 'new' });
  await fs.writeFile(store.filePath, 'x');
  assert.deepEqual(await store.load(parse), { value: undefined, source: 'reset' });
}));

test('only the unknown entries are discarded', () => {
  const check = (items) => { if (items.includes('bad')) throw new Error('bad'); };
  assert.deepEqual(keepValid(['a', 'bad', 'b'], check), ['a', 'b']);
  assert.deepEqual(keepValid(undefined, check), []);
});
