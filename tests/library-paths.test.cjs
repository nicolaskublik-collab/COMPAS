const test = require('node:test');
const assert = require('node:assert/strict');
const fs = require('node:fs/promises');
const os = require('node:os');
const path = require('node:path');
const { isGuideTrackName, findMissingTracks, relocateTracks, trailingMatch } = require('../library-paths.cjs');

test('click and spoken guide stems are detected by name', () => {
  for (const name of ['Click', 'click track', 'CLICK_TRACK', '01 Guía', 'Guide', 'Cues', 'Count In', 'Claqueta', 'Metrónomo']) {
    assert.equal(isGuideTrackName(name), true, name);
  }
});

test('music and sung guides keep following the key', () => {
  for (const name of ['Bass', 'Cuerdas', 'Drums', 'Voz guía', 'Guide Vocal', 'Lead Vox', 'Clicky Synth', 'Coros']) {
    assert.equal(isGuideTrackName(name), false, name);
  }
});

test('trailing path segments are compared case-insensitively', () => {
  assert.equal(trailingMatch('D:\\Multis\\Song A\\Click.wav', 'E:\\Backup\\multis\\song a\\click.WAV'), 3);
  assert.equal(trailingMatch('D:\\Multis\\Song A\\Click.wav', 'E:\\Backup\\Song B\\Click.wav'), 1);
});

async function makeTree(root, files) {
  for (const file of files) {
    const fullPath = path.join(root, ...file.split('/'));
    await fs.mkdir(path.dirname(fullPath), { recursive: true });
    await fs.writeFile(fullPath, '');
  }
}

test('moved stems are found again, keeping each song in its own folder', async () => {
  const root = await fs.mkdtemp(path.join(os.tmpdir(), 'compas-relocate-'));
  try {
    await makeTree(root, [
      'Multis/Song A/Click.wav', 'Multis/Song A/Bass.wav',
      'Multis/Song B/Click.wav', 'Multis/Song B/Keys.wav',
      'Renamed/Click.wav', 'Renamed/Pad.wav'
    ]);
    const missing = [
      { songId: 'a', songName: 'Song A', trackId: '1', trackName: 'Click', path: 'D:\\Old\\Multis\\Song A\\Click.wav' },
      { songId: 'a', songName: 'Song A', trackId: '2', trackName: 'Bass', path: 'D:\\Old\\Multis\\Song A\\Bass.wav' },
      { songId: 'b', songName: 'Song B', trackId: '3', trackName: 'Click', path: 'D:\\Old\\Multis\\Song B\\Click.wav' },
      // The folder of song C was renamed: its click is ambiguous by name, but its pad is not.
      { songId: 'c', songName: 'Song C', trackId: '4', trackName: 'Click', path: 'D:\\Old\\Song C\\Click.wav' },
      { songId: 'c', songName: 'Song C', trackId: '5', trackName: 'Pad', path: 'D:\\Old\\Song C\\Pad.wav' },
      { songId: 'c', songName: 'Song C', trackId: '6', trackName: 'Gone', path: 'D:\\Old\\Song C\\Gone.wav' }
    ];
    const { updates, unresolved } = await relocateTracks(missing, root);
    assert.equal(updates.get('a:1'), path.join(root, 'Multis', 'Song A', 'Click.wav'));
    assert.equal(updates.get('a:2'), path.join(root, 'Multis', 'Song A', 'Bass.wav'));
    assert.equal(updates.get('b:3'), path.join(root, 'Multis', 'Song B', 'Click.wav'));
    assert.equal(updates.get('c:5'), path.join(root, 'Renamed', 'Pad.wav'));
    assert.equal(updates.get('c:4'), path.join(root, 'Renamed', 'Click.wav'));
    assert.deepEqual(unresolved.map((track) => track.trackId), ['6']);
  } finally {
    await fs.rm(root, { recursive: true, force: true });
  }
});

test('missing tracks are listed without touching existing files', async () => {
  const root = await fs.mkdtemp(path.join(os.tmpdir(), 'compas-missing-'));
  try {
    await makeTree(root, ['Song/Bass.wav']);
    const library = {
      songs: [{
        id: 's', name: 'Song',
        tracks: [
          { id: '1', name: 'Bass', path: path.join(root, 'Song', 'Bass.wav') },
          { id: '2', name: 'Drums', path: path.join(root, 'Song', 'Drums.wav') }
        ]
      }],
      setlists: []
    };
    const missing = await findMissingTracks(library);
    assert.deepEqual(missing.map((track) => track.trackId), ['2']);
    assert.equal((await fs.readdir(path.join(root, 'Song'))).length, 1);
  } finally {
    await fs.rm(root, { recursive: true, force: true });
  }
});

test('tracks from a Windows library are found on any system, accents included', async () => {
  const root = await fs.mkdtemp(path.join(os.tmpdir(), 'compas-mac-'));
  try {
    const folder = path.join(root, 'Tomalo');
    await fs.mkdir(folder);
    await fs.writeFile(path.join(folder, 'Guía.wav'.normalize('NFD')), '');
    const { updates } = await relocateTracks([{ songId: 's', trackId: 't', path: 'C:\\Users\\a\\Tomalo\\Guía.wav' }], root);
    assert.equal(updates.get('s:t').normalize('NFC').endsWith('Guía.wav'), true);
  } finally {
    await fs.rm(root, { recursive: true, force: true });
  }
});
