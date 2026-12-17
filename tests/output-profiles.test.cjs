const test = require('node:test');
const assert = require('node:assert/strict');
const { trackRole, routeExists, validateProfile, validateProfiles, applyRoutes } = require('../output-profiles.cjs');

const song = {
  metronome: { outputChannel: -1 },
  tracks: ['Drums', 'Click', 'Guía', 'Voz guía', 'Lead Vox'].map((name) => ({ name, outputChannel: -1 }))
};
const routesOf = (songs) => songs[0].tracks.map((track) => track.outputChannel);

test('tracks are sorted into music, click and guide by name', () => {
  for (const name of ['Click', 'CLICK_TRACK', 'Metrónomo', 'click2']) assert.equal(trackRole(name), 'click', name);
  for (const name of ['Guía', '01 Guide', 'Cues', 'Voz guía', 'Count In']) assert.equal(trackRole(name), 'guide', name);
  for (const name of ['Bass', 'Drums', 'Lead Vox', 'Clicky Synth']) assert.equal(trackRole(name), 'music', name);
});

test('only outputs that the interface has are accepted', () => {
  assert.deepEqual([0, 3, 4, -2, -4, -5, -1].map((route) => routeExists(route, 4)), [true, true, false, true, true, false, false]);
  const profile = { id: 'a', name: 'Iglesia', api: 'asio', deviceName: 'UMC ASIO Driver', outputChannels: 4, routes: { music: -2, click: 2, guide: 3 } };
  assert.equal(validateProfile(profile).name, 'Iglesia');
  assert.throws(() => validateProfile({ ...profile, outputChannels: 2 }));
  assert.throws(() => validateProfiles([profile], 'missing'));
});

test('changing interface moves what followed the profile and respects manual outputs', () => {
  const church = { music: -2, click: 2, guide: 3 };
  const home = { music: 0, click: 1, guide: 1 };
  const atChurch = applyRoutes([song], church);
  assert.deepEqual(routesOf(atChurch), [-2, 2, 3, 3, -2]);
  assert.equal(atChurch[0].metronome.outputChannel, 2);
  atChurch[0].tracks[0].outputChannel = -4;
  const atHome = applyRoutes(atChurch, home, church);
  assert.deepEqual(routesOf(atHome), [-4, 1, 1, 1, 0]);
  assert.deepEqual(routesOf(applyRoutes(atHome, church, home)), [-4, 2, 3, 3, -2]);
});
