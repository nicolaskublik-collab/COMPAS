const fs = require('node:fs/promises');

// A JSON file that survives power cuts and simultaneous saves: writes run one at a time,
// reach the disk before replacing the file, and the last version that opened correctly is
// kept next to it as a backup.
class JsonStore {
  constructor(filePath) {
    this.filePath = filePath;
    this.backupPath = `${filePath}.bak`;
    this.queue = Promise.resolve();
  }

  // parse turns the file's contents into a valid value or throws. Returns { value, source }
  // with source 'file', 'backup' (the file was damaged), 'reset' (both were) or 'new'.
  async load(parse) {
    const main = await this.#read(this.filePath, parse);
    if (main.value !== undefined) {
      await fs.copyFile(this.filePath, this.backupPath).catch(() => {});
      return { value: main.value, source: 'file' };
    }
    const backup = await this.#read(this.backupPath, parse);
    if (main.damaged) {
      // Never overwrite a file that could not be read: it may still be repaired by hand.
      await fs.rename(this.filePath, `${this.filePath}.danado-${Date.now()}`);
    }
    if (backup.value !== undefined) return { value: backup.value, source: 'backup' };
    return { value: undefined, source: main.damaged || backup.damaged ? 'reset' : 'new' };
  }

  save(value) {
    const contents = JSON.stringify(value, null, 2);
    const write = this.queue.then(async () => {
      const temporaryPath = `${this.filePath}.tmp`;
      const handle = await fs.open(temporaryPath, 'w');
      try {
        await handle.writeFile(contents, 'utf8');
        await handle.sync();
      } finally {
        await handle.close();
      }
      await fs.rename(temporaryPath, this.filePath);
    });
    this.queue = write.catch(() => {});
    return write;
  }

  async #read(filePath, parse) {
    let contents;
    try {
      contents = await fs.readFile(filePath, 'utf8');
    } catch (error) {
      if (error.code === 'ENOENT') return { damaged: false };
      throw error;
    }
    try {
      return { value: await parse(JSON.parse(contents)), damaged: false };
    } catch {
      return { damaged: true };
    }
  }
}

// Keeps the entries that pass the check together with the ones already accepted.
function keepValid(entries, check) {
  const accepted = [];
  for (const entry of Array.isArray(entries) ? entries : []) {
    try {
      check([...accepted, entry]);
      accepted.push(entry);
    } catch {
      // Written by another version of the app: ignored instead of blocking the start.
    }
  }
  return accepted;
}

module.exports = { JsonStore, keepValid };
