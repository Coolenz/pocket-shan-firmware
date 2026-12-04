const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { setTimeout: delay } = require('node:timers/promises');
const test = require('node:test');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '..', 'web', 'memo.js'), 'utf8');
const preference = 'zhihu-audio-memo-auto';
const jobKey = (entry) => `${preference}:${JSON.stringify([entry.deviceId, entry.id, entry.digest])}`;
const memoKey = (digest, emotion, color) => JSON.stringify([digest, emotion ?? null, color ?? null]);

function recording(id) {
  return { id, deviceId: 'toy-a', digest: id.toString(16).padStart(64, '0'), name: `clip-${id}.opus`,
    blob: new Blob([`audio ${id}`], { type: 'audio/ogg' }), emotion: 2, emotionColor: 'A9CBB0' };
}

async function until(predicate) {
  for (let attempt = 0; attempt < 60; ++attempt) {
    if (predicate()) return;
    await delay(5);
  }
  assert.fail('Automatic memo workflow did not finish');
}

function setup({ settings = new Map(), entries = [], hostname = 'localhost', busyOnce = false,
  linked = new Map(), locks, clock, atomic = false, loseAtomicResponse = false,
  beforeGeneration = async () => {}, beforeSave = async () => {} } = {}) {
  const archive = new Map(entries.map((entry) => [entry.id, entry]));
  const elements = new Map();
  const requests = [];
  const saved = [];
  const listeners = new Map();
  const localStorage = {
    get length() { return settings.size; },
    key: (index) => [...settings.keys()][index],
    getItem: (key) => settings.get(key),
    setItem: (key, value) => settings.set(key, value),
    removeItem: (key) => settings.delete(key),
  };
  function el(id) {
    if (!elements.has(id)) {
      elements.set(id, { hidden: true, disabled: false, textContent: '', checked: false, value: '',
        addEventListener(event, listener) { this[event] = listener; } });
    }
    return elements.get(id);
  }
  function response(status, data) {
    return { status, ok: status >= 200 && status < 300, json: async () => data };
  }
  const ctx = vm.createContext({ URLSearchParams, localStorage, location: { hostname, pathname: '/s3/' },
    navigator: { locks },
    window: {
      addEventListener: (event, listener) => listeners.set(event, listener),
      removeEventListener: (event) => listeners.delete(event),
    },
    setTimeout: clock?.set ?? ((callback) => setTimeout(callback, 0)),
    clearTimeout: clock?.clear ?? clearTimeout,
    zhihuAudioArchive: { audioArchive: { async get(device, id, digest) {
      const entry = archive.get(id);
      if (entry?.deviceId === device && entry?.digest === digest) return entry;
    } } },
    async fetch(relative, options = {}) {
      const url = new URL(relative, 'http://localhost');
      const method = options.method ?? 'GET';
      const emotion = url.searchParams.has('emotion') ? Number(url.searchParams.get('emotion')) : null;
      const color = url.searchParams.get('emotion_color');
      requests.push({ path: url.pathname, method, search: url.searchParams });
      if (url.pathname === '/api/memo' && method === 'GET') {
        return response(200, { available: true, library: true, recording_memos: true, recording_emotion_color: true,
          atomic_recording_memos: atomic });
      }
      if (url.pathname === '/api/memos/by-recording') {
        const memo = linked.get(memoKey(url.searchParams.get('sha256'), emotion, color));
        return memo ? response(200, { memo }) : response(404, {});
      }
      if (url.pathname === '/api/memo' && method === 'POST') {
        if (await beforeGeneration() === 429) return response(429, { error: 'busy' });
        if (busyOnce) { busyOnce = false; return response(429, { error: 'busy' }); }
        const digest = url.searchParams.get('sha256');
        if (atomic && digest) {
          const name = url.searchParams.get('name');
          assert.equal(options.body, entries.find((entry) => entry.digest === digest)?.blob);
          const memo = { id: `note-${linked.size + 1}`, title: name, source: name,
            emotion, emotion_color: color,
            markdown: `# ${name}\n`, updated_at: '2026-12-01T01:00:00.000000+00:00' };
          linked.set(memoKey(digest, emotion, color), memo);
          if (loseAtomicResponse) throw new Error('Connection lost after the server saved the memo');
          return response(201, { memo });
        }
        return response(200, { markdown: `# ${url.searchParams.get('name')}\n` });
      }
      if (url.pathname === '/api/memos' && method === 'POST') {
        await beforeSave();
        const draft = JSON.parse(options.body);
        const memo = { ...draft, id: `note-${linked.size + 1}`, updated_at: '2026-12-01T01:00:00.000000+00:00' };
        linked.set(memoKey(draft.recording_sha256, draft.emotion, draft.emotion_color), memo);
        return response(201, { memo });
      }
      throw new Error(`Unexpected memo request ${method} ${relative}`);
    } });
  vm.runInContext(source, ctx);
  const panel = ctx.zhihuRecordingMemo.createRecordingMemo({ el, onSaved: (memo) => saved.push(memo) });
  return { panel, saved, el, requests, emit: (event, data) => listeners.get(event)?.(data),
    storeRecording(entry) { archive.set(entry.id, entry); panel.recordingArchived(entry); } };
}

function deferred() {
  let resolve;
  const promise = new Promise((success) => { resolve = success; });
  return { promise, resolve };
}

function heldTimers() {
  const pending = new Set();
  return {
    pending,
    set(callback) { pending.add(callback); return callback; },
    clear(callback) { pending.delete(callback); },
  };
}

const generationRequests = (tab) => tab.requests.filter(({ path, method }) => path === '/api/memo' && method === 'POST');

test('clearing a transient recording keeps its memo visible while generation and saving finish', async () => {
  const recordingInFlight = recording(81);
  const generation = deferred();
  const save = deferred();
  const tab = setup({ beforeGeneration: () => generation.promise, beforeSave: () => save.promise });
  const clip = tab.panel.createClip(recordingInFlight);
  tab.panel.setRecording(clip);
  const generate = tab.el('audio-memo-generate');
  await until(() => !generate.hidden && !generate.disabled);
  const generated = generate.click();
  await until(() => generationRequests(tab).length === 1);

  tab.panel.clearRecording(clip.key);
  assert.equal(tab.el('audio-memo-panel').hidden, false);
  assert.equal(tab.el('audio-memo-source').textContent, clip.name);
  assert.match(tab.el('audio-memo-status').textContent, /正在生成/);

  generation.resolve();
  await until(() => tab.requests.some(({ path, method }) => path === '/api/memos' && method === 'POST'));
  tab.panel.clearRecording(clip.key);
  assert.equal(tab.el('audio-memo-editor').value, `# ${clip.name}\n`);
  save.resolve();
  await generated;
  assert.equal(tab.saved[0].recording_sha256, recordingInFlight.digest);
  assert.equal(tab.el('audio-memo-editor').value, `# ${clip.name}\n`);
  assert.equal(tab.el('audio-memo-status').textContent, '已保存到本机纪要。');

  tab.panel.clearRecording(clip.key);
  assert.equal(tab.el('audio-memo-panel').hidden, true);
});

test('archive memo is recovered after losing the response to a single server save', async () => {
  const clip = recording(23);
  const settings = new Map([[preference, 'on'], [jobKey(clip), '1']]);
  const linked = new Map();
  const first = setup({ settings, linked, entries: [clip], clock: heldTimers(), atomic: true,
    loseAtomicResponse: true });
  await until(() => first.el('audio-memo-auto-status').textContent.includes('暂未完成'));
  assert.equal(settings.has(jobKey(clip)), true);
  assert.equal(generationRequests(first)[0].search.get('sha256'), clip.digest);
  assert.equal(first.requests.some(({ path }) => path === '/api/memos'), false);

  const restored = setup({ settings, linked, entries: [clip], atomic: true });
  await until(() => !settings.has(jobKey(clip)));
  assert.equal(generationRequests(restored).length, 0);
  restored.panel.setRecording({ ...clip, key: 'open-clip', file: { emotion: clip.emotion, emotionColor: clip.emotionColor } });
  await until(() => restored.el('audio-memo-editor').value === `# ${clip.name}\n`);
  assert.equal(restored.el('audio-memo-status').textContent, '已保存到本机纪要。');
});

test('successful atomic generation uses the saved memo version for subsequent editing', async () => {
  const clip = recording(24);
  const settings = new Map([[preference, 'on'], [jobKey(clip), '1']]);
  const tab = setup({ settings, entries: [clip], atomic: true });
  await until(() => tab.saved.length === 1 && !settings.has(jobKey(clip)));
  assert.equal(tab.saved[0].emotion_color, clip.emotionColor);
  assert.equal(tab.saved[0].updated_at, '2026-12-01T01:00:00.000000+00:00');
  assert.equal(tab.requests.some(({ path }) => path === '/api/memos'), false);
});

test('successful generation from stale metadata cannot clear an updated job for the same archived audio', async () => {
  const first = { ...recording(25), emotion: undefined, emotionColor: undefined };
  const corrected = { ...first, emotion: 3, emotionColor: 'ABCDEF' };
  const settings = new Map([[preference, 'on']]);
  const gate = deferred();
  let firstRequest = true;
  const tab = setup({ settings, entries: [first], atomic: true, beforeGeneration() {
    if (!firstRequest) return;
    firstRequest = false;
    return gate.promise;
  } });
  await until(() => !tab.el('audio-memo-auto-control').hidden);
  tab.storeRecording(first);
  await until(() => generationRequests(tab).length === 1);
  const marker = settings.get(jobKey(first));
  tab.storeRecording(corrected);
  assert.notEqual(settings.get(jobKey(first)), marker);
  gate.resolve();
  await until(() => tab.saved.length === 2 && !settings.has(jobKey(first)));
  assert.deepEqual(tab.saved.map(({ emotion, emotion_color }) => [emotion, emotion_color]), [[null, null], [3, 'ABCDEF']]);
});

test('opt-in memo jobs run in archive order and keep each recording color', async () => {
  const first = recording(1);
  const second = { ...recording(2), emotionColor: '3A6DAB' };
  const { panel, requests, saved, el } = setup({ entries: [first, second], busyOnce: true });
  await until(() => !el('audio-memo-auto-control').hidden);
  assert.equal(el('audio-memo-auto').checked, false);
  panel.recordingArchived(first);
  assert.equal(requests.some(({ method }) => method === 'POST'), false);
  el('audio-memo-auto').checked = true;
  el('audio-memo-auto').change();
  panel.recordingArchived(first);
  panel.recordingArchived(second);
  panel.recordingArchived(first);
  await until(() => saved.length === 2);
  assert.deepEqual(saved.map(({ recording_sha256, emotion_color }) => [recording_sha256, emotion_color]),
    [[first.digest, first.emotionColor], [second.digest, second.emotionColor]]);
  assert.deepEqual(requests.filter(({ path, method }) => path === '/api/memo' && method === 'POST')
    .map(({ search }) => search.get('name')), [first.name, first.name, second.name]);
});

test('saved job references reconnect to the exact archive on reload and missing audio does not stall the queue', async () => {
  const first = recording(1);
  const second = recording(2);
  const settings = new Map([[preference, 'on'], [jobKey(first), '1'], [jobKey(second), '1']]);
  const { requests, saved, el } = setup({ settings, entries: [second] });
  await until(() => saved.length === 1 && !settings.has(jobKey(second)));
  assert.equal(el('audio-memo-auto').checked, true);
  assert.equal(settings.has(jobKey(first)), false);
  assert.deepEqual(requests.filter(({ path, method }) => path === '/api/memo' && method === 'POST')
    .map(({ search }) => search.get('name')), [second.name]);
  assert.equal(saved[0].recording_sha256, second.digest);
});

test('a transport error retains the pending reference and reload resumes the exact recording', async () => {
  const clip = recording(7);
  const settings = new Map([[preference, 'on'], [jobKey(clip), '1']]);
  const clock = heldTimers();
  const offline = setup({ settings, entries: [clip], clock,
    async beforeGeneration() { throw new TypeError('Failed to fetch'); } });
  await until(() => clock.pending.size === 1);
  assert.match(offline.el('audio-memo-auto-status').textContent, /待办已保留/);
  assert.equal(settings.has(jobKey(clip)), true);
  assert.equal(generationRequests(offline).length, 1);

  const reloaded = setup({ settings, entries: [clip] });
  await until(() => reloaded.saved.length === 1 && !settings.has(jobKey(clip)));
  assert.equal(reloaded.saved[0].recording_sha256, clip.digest);
});

test('a failed note save retries saving the generated draft without repeating transcription', async () => {
  const clip = recording(8);
  const settings = new Map([[preference, 'on'], [jobKey(clip), '1']]);
  const clock = heldTimers();
  let maySave = false;
  const tab = setup({ settings, entries: [clip], clock,
    async beforeSave() { if (!maySave) throw new Error('Temporary disk failure'); } });
  await until(() => clock.pending.size === 1);
  assert.equal(settings.has(jobKey(clip)), true);
  assert.equal(generationRequests(tab).length, 1);
  assert.equal(tab.saved.length, 0);

  maySave = true;
  tab.emit('focus');
  await until(() => tab.saved.length === 1 && !settings.has(jobKey(clip)));
  assert.equal(generationRequests(tab).length, 1);
  assert.equal(tab.requests.filter(({ path, method }) => path === '/api/memos' && method === 'POST').length, 2);
});

test('two tabs serialize the shared recording and a waiting tab does not re-transcribe it', async () => {
  const clip = recording(9);
  const settings = new Map([[preference, 'on'], [jobKey(clip), '1']]);
  const linked = new Map();
  const gate = deferred();
  let current = Promise.resolve();
  const lockNames = [];
  const locks = { request(name, run) {
    lockNames.push(name);
    const request = current.then(run);
    current = request.catch(() => {});
    return request;
  } };
  const first = setup({ settings, entries: [clip], linked, locks, beforeGeneration: () => gate.promise });
  await until(() => generationRequests(first).length === 1);
  const second = setup({ settings, entries: [clip], linked, locks });
  await until(() => lockNames.length === 2);
  assert.equal(generationRequests(second).length, 0);
  assert.equal(settings.has(jobKey(clip)), true);
  gate.resolve();
  await current;
  assert.equal(first.saved.length, 1);
  assert.equal(generationRequests(second).length, 0);
  assert.equal(settings.has(jobKey(clip)), false);
});

test('persistent service busy without a browser lock preserves the shared queue entry', async () => {
  const clip = recording(10);
  const settings = new Map([[preference, 'on'], [jobKey(clip), '1']]);
  const clock = heldTimers();
  const tab = setup({ settings, entries: [clip], clock, beforeGeneration: async () => 429 });
  await until(() => clock.pending.size === 1);
  const firstRetry = [...clock.pending][0];
  clock.clear(firstRetry);
  firstRetry();
  await until(() => generationRequests(tab).length === 2 && clock.pending.size === 1);
  assert.equal(settings.has(jobKey(clip)), true);
  assert.equal(tab.saved.length, 0);
  assert.match(tab.el('audio-memo-auto-status').textContent, /待办已保留/);
  tab.el('audio-memo-auto').checked = false;
  tab.el('audio-memo-auto').change();
  assert.equal(clock.pending.size, 0);
  assert.equal(settings.has(jobKey(clip)), false);
});

test('disabling automation in another tab cancels work waiting for the origin lock', async () => {
  const clip = recording(11);
  const settings = new Map([[preference, 'on'], [jobKey(clip), '1']]);
  const held = deferred();
  let waiting;
  const locks = { request(_name, run) {
    waiting = held.promise.then(run);
    return waiting;
  } };
  const first = setup({ settings, entries: [clip], locks });
  await until(() => waiting);
  const second = setup({ settings, entries: [clip], locks });
  second.el('audio-memo-auto').checked = false;
  second.el('audio-memo-auto').change();
  first.emit('storage', { key: preference, newValue: 'off' });
  assert.equal(first.el('audio-memo-auto').checked, false);
  assert.equal(settings.has(jobKey(clip)), false);
  held.resolve();
  await waiting;
  assert.equal(generationRequests(first).length, 0);
  assert.equal(generationRequests(second).length, 0);
});

test('a remotely served page never queues recording memos', async () => {
  const clip = recording(1);
  const settings = new Map([[preference, 'on']]);
  const { el, panel, requests } = setup({ settings, entries: [clip], hostname: 'example.test' });
  el('audio-memo-auto').checked = true;
  panel.recordingArchived(clip);
  await delay(5);
  assert.deepEqual(requests, []);
  assert.equal(settings.has(jobKey(clip)), false);
});
