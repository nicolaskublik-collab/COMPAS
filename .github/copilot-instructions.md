# Compas project instructions

Compas is a local Electron multitrack player for Windows. The UI is plain HTML, CSS, and JavaScript; `main.cjs` owns Electron IPC and local library persistence; `native/src/audio_engine.cpp` uses RtAudio, miniaudio, and Signalsmith Stretch for playback, routing, pitch, and tempo sync.

## Development

- Install dependencies with `npm ci`.
- Run `npm run check` for JavaScript syntax and a native MSVC build.
- Run `npm run test:native` for the engine self-tests (pitch, tempo, routing, transitions, loops, de-click, cache) and `npm run test:js` for the library helpers.
- Run `npm start` to rebuild and launch the app.
- Run `npm run dist:win` to produce the Windows x64 installer.
- Keep saved songs, audio paths, and user settings in the existing local user-data storage; never add user audio or library data to the repository.

## Audio behavior

- Song BPM is the shared tempo for the native click and the track tempo analyzer.
- Tempo sync is opt-in per song (`song.tempoSync`, off by default): stems of a multitrack already share one tempo. When it is on, compute one ratio for the whole song and apply it to every track, protected guides included. Never stretch tracks with individual ratios: they drift apart. Do not silently substitute sample-rate playback speed changes.
- "DSP canción" (`pitchEnabled`) only protects a track from the key change, not from the shared tempo ratio. Tracks named like click/guide/cues are imported with it off.
- The engine loads songs on its loader thread; the command loop must keep answering pause/stop/seek while a song loads. New songs reach the audio callback through `SongSwap` so tracks, position and click change together at a buffer boundary. Loops and pause/stop/seek fades run inside the callback.
- While a song plays, choosing another one in the UI puts it in waiting ("en espera") and sends `prepare`; Space starts it. Do not switch songs immediately on arrows or numbers.
- A route the connected interface cannot play falls back to the master (`safeRoute`); the saved route is kept for the original interface.
- Keep the native click as a per-song channel strip in the mixer and preserve per-song click, pitch, and setlist settings.

## Licensing and distribution

- The project is GPL-3.0-only. Preserve dependency notices and source licenses under `native/vendor`.
- The extracted Steinberg ASIO SDK in `native/vendor/asiosdk` is intentionally excluded from version control and builds; do not add it to commits or releases.
- `native/build` and `dist` are generated artifacts. GitHub Actions builds the installer and attaches it to version-tagged Releases.
