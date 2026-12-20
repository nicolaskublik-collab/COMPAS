// Helpers for track files on disk: guide/click detection by name, missing-file checks and
// relocation of moved stems. They only read the file system; nothing is created or deleted.
const fs = require('node:fs/promises');
const path = require('node:path');

const GUIDE_WORDS = /\b(?:click|clicks|clic|metronomo|metronome|guia|guias|guide|guides|cue|cues|count|countin|conteo|claqueta)\b/;
const SUNG_WORDS = /\b(?:vox|vocal|vocals|voz|voces|voice|lead|bgv|coro|coros)\b/;

function normalizeName(value) {
  return value.normalize('NFD').replace(/[̀-ͯ]/g, '').toLowerCase().replace(/[_.\-]+/g, ' ');
}

// Click and spoken-guide stems keep their pitch when the song is transposed. A sung guide
// ("Voz guía", "Guide Vocal") is music and still follows the key.
function isGuideTrackName(name) {
  if (typeof name !== 'string') return false;
  const normalized = normalizeName(name);
  return GUIDE_WORDS.test(normalized) && !SUNG_WORDS.test(normalized);
}

async function isExistingFile(filePath) {
  try {
    return (await fs.stat(filePath)).isFile();
  } catch (error) {
    if (['ENOENT', 'ENOTDIR', 'EINVAL'].includes(error.code)) return false;
    throw error;
  }
}

async function findMissingTracks(library, songIds = null) {
  const missing = [];
  for (const song of library.songs) {
    if (songIds && !songIds.has(song.id)) continue;
    for (const track of song.tracks) {
      if (!(await isExistingFile(track.path))) {
        missing.push({ songId: song.id, songName: song.name, trackId: track.id, trackName: track.name, path: track.path });
      }
    }
  }
  return missing;
}

async function indexAudioFiles(rootDirectory, wantedNames, { maxDepth = 8, maxEntries = 200000 } = {}) {
  const found = new Map();
  const queue = [{ directory: rootDirectory, depth: 0 }];
  let visited = 0;
  while (queue.length > 0) {
    const { directory, depth } = queue.shift();
    let entries;
    try {
      entries = await fs.readdir(directory, { withFileTypes: true });
    } catch {
      continue;
    }
    for (const entry of entries) {
      visited += 1;
      if (visited > maxEntries) return found;
      const fullPath = path.join(directory, entry.name);
      if (entry.isDirectory()) {
        if (depth < maxDepth && !entry.name.startsWith('$') && entry.name !== 'System Volume Information') {
          queue.push({ directory: fullPath, depth: depth + 1 });
        }
      } else if (entry.isFile()) {
        const key = comparable(entry.name);
        if (!wantedNames.has(key)) continue;
        if (!found.has(key)) found.set(key, []);
        found.get(key).push(fullPath);
      }
    }
  }
  return found;
}

// Libraries travel between Windows and Mac: either slash separates folders, and accents
// compare equal however each system stores them.
function comparable(name) {
  return name.normalize('NFC').toLowerCase();
}

function pathSegments(filePath) {
  return filePath.split(/[\\/]+/).filter(Boolean).map(comparable).reverse();
}

function baseKey(filePath) {
  return pathSegments(filePath)[0] ?? '';
}

function directoryKey(filePath) {
  return pathSegments(filePath).slice(1).reverse().join('/');
}

// How many trailing path segments (file name, folder, parent folder…) two paths share.
function trailingMatch(originalPath, candidatePath) {
  const original = pathSegments(originalPath);
  const candidate = pathSegments(candidatePath);
  let score = 0;
  while (score < original.length && score < candidate.length && original[score] === candidate[score]) score += 1;
  return score;
}

// Finds the new location of each missing track inside rootDirectory, matching by file name and
// then by the closest folder structure. Tracks that were in the same folder are kept together.
async function relocateTracks(missingTracks, rootDirectory) {
  const wantedNames = new Set(missingTracks.map((track) => baseKey(track.path)));
  const index = await indexAudioFiles(rootDirectory, wantedNames);
  const updates = new Map();
  const ambiguous = [];
  const chosenDirectories = new Map();
  const groupKey = (track) => `${track.songId}\u0000${directoryKey(track.path)}`;

  for (const track of missingTracks) {
    const candidates = index.get(baseKey(track.path)) ?? [];
    if (candidates.length === 0) continue;
    const scored = candidates
      .map((candidate) => ({ candidate, score: trailingMatch(track.path, candidate) }))
      .sort((first, second) => second.score - first.score);
    if (scored.length > 1 && scored[0].score === scored[1].score) {
      ambiguous.push({ track, candidates: scored.filter((item) => item.score === scored[0].score).map((item) => item.candidate) });
      continue;
    }
    updates.set(`${track.songId}:${track.trackId}`, scored[0].candidate);
    chosenDirectories.set(groupKey(track), directoryKey(scored[0].candidate));
  }

  for (const { track, candidates } of ambiguous) {
    const directory = chosenDirectories.get(groupKey(track));
    const match = directory && candidates.find((candidate) => directoryKey(candidate) === directory);
    if (match) updates.set(`${track.songId}:${track.trackId}`, match);
  }

  const unresolved = missingTracks.filter((track) => !updates.has(`${track.songId}:${track.trackId}`));
  return { updates, unresolved };
}

module.exports = { isGuideTrackName, findMissingTracks, relocateTracks, trailingMatch };
