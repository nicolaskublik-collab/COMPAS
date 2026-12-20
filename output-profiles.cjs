// Output profiles: which physical outputs carry the music, the click and the spoken guide on
// a given interface. Routes use the same numbers as tracks: 0 and up is one mono output,
// -2 and down is a stereo pair (-2 = outputs 1-2).
const CLICK_WORDS = /\b(?:click|clicks|clic|metronomo|metronome|claqueta)\d*\b/;
const GUIDE_WORDS = /\b(?:guia|guias|guide|guides|cue|cues|count|countin|conteo)\d*\b/;
const ROLES = ['music', 'click', 'guide'];

// Sung guides ("Voz guía") count as guide here: they follow the key, but belong in the ears.
function trackRole(name) {
  const normalized = String(name).normalize('NFD').replace(/[\u0300-\u036f]/g, '').toLowerCase().replace(/[_.\-]+/g, ' ');
  if (GUIDE_WORDS.test(normalized)) return 'guide';
  return CLICK_WORDS.test(normalized) ? 'click' : 'music';
}

function routeExists(route, outputChannels) {
  if (!Number.isInteger(route) || route === -1) return false;
  return route >= 0 ? route < outputChannels : -route - 1 < outputChannels;
}

function validateProfile(profile) {
  if (!profile || typeof profile.id !== 'string' || profile.id.length === 0 || profile.id.length > 60
    || typeof profile.name !== 'string' || profile.name.trim().length === 0 || profile.name.length > 60
    || !['asio', 'wasapi', 'core'].includes(profile.api)
    || typeof profile.deviceName !== 'string' || profile.deviceName.length === 0 || profile.deviceName.length > 300
    || !Number.isInteger(profile.outputChannels) || profile.outputChannels < 2 || profile.outputChannels > 64
    || !ROLES.every((role) => routeExists(profile.routes?.[role], profile.outputChannels))) {
    throw new Error('El perfil de salidas no es válido.');
  }
  return {
    id: profile.id,
    name: profile.name.trim(),
    api: profile.api,
    deviceName: profile.deviceName,
    outputChannels: profile.outputChannels,
    routes: { music: profile.routes.music, click: profile.routes.click, guide: profile.routes.guide }
  };
}

function validateProfiles(profiles, activeId) {
  if (!Array.isArray(profiles) || profiles.length > 30 || typeof activeId !== 'string') {
    throw new Error('Los perfiles de salidas tienen un formato inválido.');
  }
  const ids = new Set(profiles.map((profile) => validateProfile(profile).id));
  if (ids.size !== profiles.length || (activeId !== '' && !ids.has(activeId))) {
    throw new Error('Hay un perfil de salidas duplicado o inexistente.');
  }
}

// Returns the songs with the routes of a profile. With previousRoutes, only what was still on
// the previous profile moves, so an output chosen by hand for one track is respected.
function applyRoutes(songs, routes, previousRoutes = null) {
  const move = (current, role) => (!previousRoutes || current === previousRoutes[role] ? routes[role] : current);
  return songs.map((song) => ({
    ...song,
    metronome: { ...song.metronome, outputChannel: move(song.metronome.outputChannel, 'click') },
    tracks: song.tracks.map((track) => ({ ...track, outputChannel: move(track.outputChannel, trackRole(track.name)) }))
  }));
}

module.exports = { trackRole, routeExists, validateProfile, validateProfiles, applyRoutes };
