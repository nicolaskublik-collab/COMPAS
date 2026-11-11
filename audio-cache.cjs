// Size limit for the engine's audio cache. The engine writes one file per track and per key or
// tempo version; this removes the least recently used ones. It only touches files inside the
// app's own cache folder, never the user's audio.
const fs = require('node:fs/promises');
const path = require('node:path');

const AUDIO_CACHE_LIMIT_BYTES = 12 * 1024 ** 3;
// Files used or written in the last minutes belong to songs that are loaded or loading.
const KEEP_RECENT_MS = 10 * 60 * 1000;
// Leftovers from a write that was interrupted (the app was closed while loading).
const STALE_TEMPORARY_MS = 60 * 60 * 1000;

async function pruneAudioCache(directory, { limitBytes = AUDIO_CACHE_LIMIT_BYTES, now = Date.now() } = {}) {
  let names;
  try {
    names = await fs.readdir(directory);
  } catch (error) {
    if (error.code === 'ENOENT') return { removed: 0, freedBytes: 0, totalBytes: 0 };
    throw error;
  }
  const files = [];
  let removed = 0;
  let freedBytes = 0;
  for (const name of names) {
    const isCache = name.endsWith('.cmpcache');
    const isTemporary = name.endsWith('.tmp');
    if (!isCache && !isTemporary) continue;
    const filePath = path.join(directory, name);
    let stat;
    try {
      stat = await fs.stat(filePath);
    } catch {
      continue;
    }
    if (!stat.isFile()) continue;
    if (isTemporary) {
      if (now - stat.mtimeMs > STALE_TEMPORARY_MS && await removeFile(filePath)) {
        removed += 1;
        freedBytes += stat.size;
      }
      continue;
    }
    files.push({ filePath, size: stat.size, usedAt: stat.mtimeMs });
  }

  let totalBytes = files.reduce((sum, file) => sum + file.size, 0);
  files.sort((first, second) => first.usedAt - second.usedAt);
  for (const file of files) {
    if (totalBytes <= limitBytes) break;
    if (now - file.usedAt < KEEP_RECENT_MS) break;
    if (!await removeFile(file.filePath)) continue;
    totalBytes -= file.size;
    removed += 1;
    freedBytes += file.size;
  }
  return { removed, freedBytes, totalBytes };
}

async function removeFile(filePath) {
  try {
    await fs.unlink(filePath);
    return true;
  } catch {
    // In use or already gone: try again next time.
    return false;
  }
}

module.exports = { AUDIO_CACHE_LIMIT_BYTES, KEEP_RECENT_MS, pruneAudioCache };
