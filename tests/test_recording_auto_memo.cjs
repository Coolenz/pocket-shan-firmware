const assert = require('node:assert/strict');
const { webcrypto } = require('node:crypto');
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
  linked = new Map(), locks, clock, atomic = false, loseAtomicResponse = false, pathname = '/s3/',
  allowDiscard = true, blockStorageWrites = false, session = new Map(), available = true,
  beforeCapabilities = async () => {}, beforeGeneration = async () => {}, beforeSave = async () => {},
  beforeLookup = async () => {} } = {}) {
  const archive = new Map(entries.map((entry) => [entry.id, entry]));
  const elements = new Map();
  const requests = [];
  const saved = [];
  const listeners = new Map();
  const memoCopies = new Map();
  const localStorage = {
    get length() { return settings.size; },
    key: (index) => [...settings.keys()][index],
    getItem: (key) => settings.get(key),
    setItem(key, value) {
      if (blockStorageWrites) throw new Error('Quota exceeded');
      settings.set(key, String(value));
    },
    removeItem: (key) => settings.delete(key),
  };
  const sessionStorage = {
    getItem: (key) => session.get(key) ?? null,
    setItem: (key, value) => session.set(key, String(value)),
    removeItem: (key) => session.delete(key),
  };
  function el(id) {
    if (!elements.has(id)) {
      elements.set(id, { hidden: true, disabled: false, textContent: '', checked: false, value: '', children: [],
        replaceChildren(...children) { this.children = children; },
        addEventListener(event, listener) { this[event] = listener; } });
    }
    return elements.get(id);
  }
  function response(status, data) {
    return { status, ok: status >= 200 && status < 300, json: async () => data };
  }
  function confirm() { return allowDiscard; }
  const ctx = vm.createContext({ URLSearchParams, AbortSignal, localStorage, sessionStorage, location: { hostname, pathname },
    crypto: webcrypto, confirm,
    Option: class Option { constructor(text, value) { this.textContent = text; this.value = value; } },
    document: { createElement() { return { textContent: '', value: '' }; } },
    navigator: { locks },
    window: {
      confirm,
      addEventListener(event, listener) {
        if (!listeners.has(event)) listeners.set(event, new Set());
        listeners.get(event).add(listener);
      },
      removeEventListener: (event, listener) => listeners.get(event)?.delete(listener),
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
      requests.push({ path: url.pathname, method, search: url.searchParams, headers: options.headers });
      if (url.pathname === '/api/memo' && method === 'GET') {
        const failure = await beforeCapabilities();
        if (failure) return response(failure, {});
        return response(200, { available, library: available, recording_memos: available, recording_emotion_color: available,
          atomic_recording_memos: atomic });
      }
      if (url.pathname === '/api/memos/by-recording') {
        const memo = linked.get(memoKey(url.searchParams.get('sha256'), emotion, color));
        const failure = await beforeLookup();
        if (failure) return response(failure, {});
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
        const memo = { ...draft, id: `note-${linked.size + memoCopies.size + 1}`,
          updated_at: '2026-12-01T01:00:00.000000+00:00' };
        if (draft.recording_sha256) linked.set(memoKey(draft.recording_sha256, draft.emotion, draft.emotion_color), memo);
        else memoCopies.set(memo.id, memo);
        return response(201, { memo });
      }
      if (url.pathname.startsWith('/api/memos/') && (method === 'PUT' || method === 'GET')) {
        const id = decodeURIComponent(url.pathname.slice('/api/memos/'.length));
        const linkedEntry = Array.from(linked).find(([, memo]) => memo.id === id);
        const previous = linkedEntry?.[1] ?? memoCopies.get(id);
        if (!previous) return response(404, {});
        if (method === 'GET') return response(200, { memo: previous });
        await beforeSave();
        if (options.headers['If-Match'] !== `"${previous.updated_at}"`) return response(412, {});
        const memo = { ...previous, ...JSON.parse(options.body), updated_at: '2026-12-01T01:00:01.000000+00:00' };
        if (linkedEntry) linked.set(linkedEntry[0], memo);
        else memoCopies.set(id, memo);
        return response(200, { memo });
      }
      throw new Error(`Unexpected memo request ${method} ${relative}`);
    } });
  vm.runInContext(source, ctx);
  const panel = ctx.zhihuRecordingMemo.createRecordingMemo({ el, memoPath: pathname, onSaved: (memo) => saved.push(memo) });
  return { panel, saved, el, requests,
    emit(event, data) { for (const listener of listeners.get(event) ?? []) listener(data); },
    hasListener(event) { return Boolean(listeners.get(event)?.size); },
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

function memoFor(clip) {
  const memo = { id: `memo-${clip.id}`, title: '录音纪要', source: clip.name, emotion: clip.emotion,
    emotion_color: clip.emotionColor, markdown: '# 服务端纪要\n', updated_at: '2026-12-01T01:00:00.000000+00:00' };
  const key = memoKey(clip.digest, clip.emotion, clip.emotionColor);
  return { memo, key, linked: new Map([[key, memo]]) };
}

test('late memo service recovery looks up only the current recording and does not start transcription', async () => {
  const first = recording(1);
  const second = recording(2);
  const { memo, linked } = memoFor(second);
  const firstResponse = deferred();
  const retryResponse = deferred();
  let checks = 0;
  const tab = setup({ linked, beforeCapabilities: () => ++checks === 1 ? firstResponse.promise : retryResponse.promise });
  tab.panel.setRecording(tab.panel.createClip(first));
  assert.equal(checks, 1, 'selection joins the initial request');
  firstResponse.resolve(503);
  await delay(0);
  assert.equal(tab.el('audio-memo-panel').hidden, true);

  tab.emit('focus');
  tab.panel.setRecording(tab.panel.createClip(second));
  tab.emit('online');
  assert.equal(checks, 2, 'the service check is shared after focus, selection and network recovery');
  retryResponse.resolve();
  await until(() => tab.el('audio-memo-editor').value === memo.markdown);
  assert.equal(tab.el('audio-memo-source').textContent, second.name);
  assert.deepEqual(tab.requests.filter(({ path }) => path === '/api/memos/by-recording')
    .map(({ search }) => search.get('sha256')), [second.digest]);
  assert.deepEqual(generationRequests(tab), []);
});

test('network recovery retries the failed memo lookup after service capabilities were already loaded', async () => {
  const clip = recording(3);
  const { memo, linked } = memoFor(clip);
  let lookups = 0;
  const tab = setup({ linked, beforeLookup: async () => ++lookups === 1 ? 503 : undefined });
  tab.panel.setRecording(tab.panel.createClip(clip));
  await until(() => tab.el('audio-memo-status').textContent.includes('查找纪要失败'));
  tab.emit('online');
  tab.emit('focus');
  await until(() => tab.el('audio-memo-editor').value === memo.markdown);
  assert.equal(lookups, 2);
  assert.equal(tab.requests.filter(({ path }) => path === '/api/memo').length, 1);
  assert.deepEqual(generationRequests(tab), []);
});

async function openMemo(tab, recording) {
  tab.panel.setRecording(tab.panel.createClip(recording));
  await until(() => !tab.el('audio-memo-auto-control').hidden && !tab.el('audio-memo-result').hidden &&
    !tab.el('audio-memo-status').textContent.includes('正在查找'));
  return tab.el('audio-memo-editor');
}

function edit(editor, text) {
  editor.value = text;
  editor.input();
}

test('an edited recording draft survives opening the other local page and clears after saving', async () => {
  const clip = recording(91);
  const settings = new Map();
  const { memo, linked } = memoFor(clip);
  const writer = setup({ settings, linked, pathname: '/' });
  await openMemo(writer, clip);
  edit(writer.el('audio-memo-editor'), '# 在主页面写的草稿');
  assert.equal(writer.hasListener('beforeunload'), false);
  assert.equal(writer.el('audio-memo-status').textContent, '草稿已保存在此浏览器。');

  const diagnostics = setup({ settings, linked });
  assert.equal((await openMemo(diagnostics, clip)).value, '# 在主页面写的草稿');
  assert.equal(diagnostics.el('audio-memo-source').textContent, clip.name);
  assert.equal(diagnostics.el('audio-memo-archive').disabled, false);
  diagnostics.el('audio-memo-archive').click();
  await until(() => diagnostics.el('audio-memo-status').textContent === '已保存到本机纪要。');
  const update = diagnostics.requests.find(({ method }) => method === 'PUT');
  assert.equal(update.path, `/api/memos/${memo.id}`);
  assert.equal(update.headers['If-Match'], `"${memo.updated_at}"`);

  const reopened = setup({ settings, linked });
  assert.equal((await openMemo(reopened, clip)).value, '# 在主页面写的草稿');
  assert.equal(reopened.el('audio-memo-discard').hidden, true);
  assert.equal(reopened.el('audio-memo-archive').disabled, true);
});

test('a draft from a stale version survives concurrent saves and can be discarded explicitly', async () => {
  const clip = recording(92);
  const settings = new Map();
  const { memo, key, linked } = memoFor(clip);
  const writer = setup({ settings, linked });
  edit(await openMemo(writer, clip), '# 当前未保存的修改');
  linked.set(key, { ...memo, markdown: '# 另一页保存的版本', updated_at: '2026-12-01T01:00:02.000000+00:00' });

  const reopened = setup({ settings, linked });
  const editor = await openMemo(reopened, clip);
  assert.equal(editor.value, '# 当前未保存的修改');
  if (reopened.el('audio-memo-copy').hidden) {
    reopened.el('audio-memo-archive').click();
    await until(() => !reopened.el('audio-memo-copy').hidden);
    const update = reopened.requests.find(({ method }) => method === 'PUT');
    assert.equal(update.headers['If-Match'], `"${memo.updated_at}"`);
  }
  assert.equal(linked.get(key).markdown, '# 另一页保存的版本');
  assert.equal(reopened.el('audio-memo-discard').hidden, false);
  reopened.el('audio-memo-discard').click();
  await until(() => editor.value === '# 另一页保存的版本');
  assert.equal((await openMemo(setup({ settings, linked }), clip)).value, '# 另一页保存的版本');
});

test('a local draft uses the complete recording identity and warns when its persistence fails', async () => {
  const clip = recording(93);
  const settings = new Map();
  const { linked } = memoFor(clip);
  const writer = setup({ settings, linked });
  edit(await openMemo(writer, clip), '# 只有原录音来源可以恢复');

  for (const different of [{ ...clip, deviceId: 'toy-b' }, { ...clip, id: 193 },
    { ...clip, digest: recording(94).digest }, { ...clip, emotionColor: '123456' }, { ...clip, emotion: 0 }]) {
    const alternate = memoFor(different);
    const reader = setup({ settings, linked: alternate.linked });
    assert.equal((await openMemo(reader, different)).value, alternate.memo.markdown);
  }

  const unwritable = setup({ linked, blockStorageWrites: true });
  const editor = await openMemo(unwritable, clip);
  edit(editor, '# 存储已满，仍可复制的修改');
  assert.equal(editor.value, '# 存储已满，仍可复制的修改');
  assert.equal(unwritable.hasListener('beforeunload'), true);
  assert.equal(unwritable.el('audio-memo-save').disabled, false);
  assert.equal(unwritable.el('audio-memo-status').textContent, '无法在此浏览器保存草稿，可下载 Markdown。');
});

test('two tabs can recover separate edits for the same recording', async () => {
  const clip = recording(95);
  const settings = new Map();
  const { linked } = memoFor(clip);
  const first = setup({ settings, linked });
  const second = setup({ settings, linked });
  const firstEditor = await openMemo(first, clip);
  const secondEditor = await openMemo(second, clip);
  edit(firstEditor, '# 主页面的编辑');
  edit(secondEditor, '# 联调页的编辑');

  const reopened = setup({ settings, linked });
  const editor = await openMemo(reopened, clip);
  const selector = reopened.el('audio-memo-draft-select');
  assert.equal(reopened.el('audio-memo-draft-choices').hidden, false);
  assert.equal(selector.children.length, 2);
  const initial = editor.value;
  selector.value = selector.children.find(({ value }) => value !== selector.value).value;
  selector.change();
  await until(() => editor.value !== initial && !reopened.el('audio-memo-status').textContent.includes('正在查找'));
  assert.deepEqual(new Set([initial, editor.value]), new Set(['# 主页面的编辑', '# 联调页的编辑']));
  reopened.el('audio-memo-discard').click();
  await until(() => editor.value === initial);
  assert.equal(reopened.el('audio-memo-draft-choices').hidden, true);
});

test('recovery acknowledges an identical memo that the service already saved', async () => {
  const clip = recording(96);
  const settings = new Map();
  const { memo, key, linked } = memoFor(clip);
  const original = setup({ settings, linked });
  edit(await openMemo(original, clip), '# 修改已保存，网页此前未收到确认');
  linked.set(key, { ...memo, markdown: '# 修改已保存，网页此前未收到确认',
    updated_at: '2026-12-01T01:00:03.000000+00:00' });
  const reopened = setup({ settings, linked });
  assert.equal((await openMemo(reopened, clip)).value, '# 修改已保存，网页此前未收到确认');
  assert.equal(reopened.el('audio-memo-discard').hidden, true);
  assert.equal(reopened.el('audio-memo-copy').hidden, true);
  assert.equal(reopened.el('audio-memo-status').textContent, '已保存到本机纪要。');
});

test('an earlier lookup cannot mark a just-saved draft as conflicting', async () => {
  const clip = recording(97);
  const settings = new Map();
  const { memo, key, linked } = memoFor(clip);
  const writer = setup({ settings, linked });
  edit(await openMemo(writer, clip), '# 可保存的恢复稿');

  const lookup = deferred();
  const reopened = setup({ settings, linked, beforeLookup: () => lookup.promise });
  reopened.panel.setRecording(reopened.panel.createClip(clip));
  await until(() => !reopened.el('audio-memo-auto-control').hidden &&
    reopened.el('audio-memo-status').textContent.includes('正在查找'));
  assert.equal(reopened.el('audio-memo-editor').value, '# 可保存的恢复稿');
  reopened.el('audio-memo-archive').click();
  await until(() => linked.get(key).updated_at !== memo.updated_at);
  lookup.resolve();
  await until(() => reopened.el('audio-memo-status').textContent === '已保存到本机纪要。');
  assert.equal(reopened.el('audio-memo-editor').value, '# 可保存的恢复稿');
  assert.equal(reopened.el('audio-memo-copy').hidden, true);
});

test('a draft from earlier recording metadata can be selected explicitly and uses its original memo', async () => {
  const clip = recording(98);
  const corrected = { ...clip, emotion: 0, emotionColor: 'ABCDEF' };
  const settings = new Map();
  const { memo, key, linked } = memoFor(clip);
  const latest = memoFor(corrected);
  linked.set(latest.key, { ...latest.memo, id: 'corrected-note', markdown: '# 已更新情绪的纪要' });
  const writer = setup({ settings, linked });
  edit(await openMemo(writer, clip), '# 原来情绪下的编辑');

  const reopened = setup({ settings, linked });
  const editor = await openMemo(reopened, corrected);
  assert.equal(editor.value, '# 已更新情绪的纪要');
  assert.equal(reopened.el('audio-memo-draft-choices').hidden, false);
  const selector = reopened.el('audio-memo-draft-select');
  const choice = selector.children.find(({ value }) => value);
  assert.match(choice.textContent, /情绪|色值|信息/);
  selector.value = choice.value;
  selector.change();
  await until(() => editor.value === '# 原来情绪下的编辑' &&
    !reopened.el('audio-memo-status').textContent.includes('正在查找'));
  reopened.el('audio-memo-archive').click();
  await until(() => linked.get(key).markdown === '# 原来情绪下的编辑');
  const update = reopened.requests.find(({ method }) => method === 'PUT');
  assert.equal(update.path, `/api/memos/${memo.id}`);
  assert.equal(update.headers['If-Match'], `"${memo.updated_at}"`);
  assert.equal(linked.get(key).emotion_color, clip.emotionColor);
  assert.equal(linked.get(latest.key).markdown, '# 已更新情绪的纪要');
});

test('an older draft can still be exported when no memo service is available', async () => {
  const clip = recording(99);
  const corrected = { ...clip, emotionColor: 'FEDCBA' };
  const settings = new Map();
  const { linked } = memoFor(clip);
  const writer = setup({ settings, linked });
  edit(await openMemo(writer, clip), '# 无服务时也可以恢复');

  const offline = setup({ settings, available: false });
  offline.panel.setRecording(offline.panel.createClip(corrected));
  const selector = offline.el('audio-memo-draft-select');
  await until(() => !offline.el('audio-memo-draft-choices').hidden);
  assert.equal(offline.el('audio-memo-panel').hidden, false);
  assert.equal(offline.el('audio-memo-result').hidden, true);
  selector.value = selector.children.find(({ value }) => value).value;
  selector.change();
  assert.equal(offline.el('audio-memo-result').hidden, false);
  assert.equal(offline.el('audio-memo-editor').value, '# 无服务时也可以恢复');
  assert.equal(offline.el('audio-memo-save').disabled, false);
  assert.ok(!offline.requests.some(({ method }) => method !== 'GET'));
});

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
