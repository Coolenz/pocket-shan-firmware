const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { setImmediate } = require('node:timers/promises');
const { test } = require('node:test');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '..', 'web', 'history.js'), 'utf8');

function createHistory(now = 10000, timers = { setTimeout, clearTimeout }) {
  class Clock extends Date {
    static now() { return now; }
  }
  return vm.runInNewContext(source + '\nglobalThis.zhihuDeviceHistory', { Date: Clock, ...timers });
}

function createStore() {
  return createHistory().store;
}

test('exports one CSV format for both pages with blank unavailable pressure and one preset column', () => {
  const records = [
    { kind: 'emotion', timestampMs: 3, emotion: 2 },
    { kind: 'breath', timestampMs: 2, valid: true, peakPa: 0, preset: 0 },
    { kind: 'breath', timestampMs: 1, valid: false, peakPa: null },
  ];
  const csv = createHistory().formatObservationCsv(records, ['焦虑', '开心', '平静', '疲惫']);
  assert.equal(csv, '\uFEFF记录时间,事件,情绪,呼吸判定,峰值Pa,节拍\r\n' +
    '1970-01-01T00:00:00.003Z,情绪,平静,,,\r\n' +
    '1970-01-01T00:00:00.002Z,呼吸,,有效,0,默认 4–2–6\r\n' +
    '1970-01-01T00:00:00.001Z,呼吸,,未达阈值,,未记录\r\n');
});

test('names both history exports by their distinct device and local date with safe filenames', () => {
  const { observationCsvFilename } = createHistory(new Date(2026, 11, 5, 0, 1).getTime());
  const id = 'see/山+A==';
  const details = observationCsvFilename(id, false);
  assert.equal(details, 'liukanshan-observations-see~2f~~5c71~~2b~A~3d~~3d~-2026-12-05.csv');
  assert.equal(observationCsvFilename(id, true), details.replace('-observations-', '-daily-'));
  assert.notEqual(observationCsvFilename('see-山+A==', false), details);
  assert.notEqual(observationCsvFilename('see~2f~山+A==', false), details);
  assert.doesNotMatch(details, /[<>:"/\\|?*]/);
});

test('records changes, keeps observed time order, and separates devices when IndexedDB is unavailable', async () => {
  const observations = createStore();
  assert.equal(await observations.recentDevice(), null);
  await observations.noteDeviceName('s3-a', '  看山 A  ');
  await observations.noteDeviceName('unobserved', '尚无记录');
  assert.deepEqual(structuredClone(await observations.devices()), []);
  assert.equal(await observations.noteEmotion('s3-a', 1, 20), true);
  assert.equal(await observations.noteEmotion('s3-a', 1, 22), false);
  assert.equal(await observations.noteEmotion('s3-a', 3, 21), false);
  assert.equal(await observations.noteEmotion('s3-b', 2, 15), true);
  assert.equal(await observations.recentDevice(), 's3-a');
  assert.equal(await observations.noteEmotion('s3-a', 3, 24), true);
  await observations.noteDeviceName('s3-a', ' ');
  assert.deepEqual(structuredClone(await observations.devices()), [
    { id: 's3-a', name: '看山 A', lastSeenAt: 24 },
    { id: 's3-b', name: '', lastSeenAt: 15 },
  ]);
  const summary = structuredClone(await observations.summary('s3-a'));
  assert.deepEqual(summary, {
    persistent: false,
    breathCount: 0,
    validBreathCount: 0,
    breathPresets: Array.from({ length: 4 }, () => ({ total: 0, valid: 0 })),
    daily: [],
    events: [
      { kind: 'emotion', timestampMs: 24, emotion: 3 },
      { kind: 'emotion', timestampMs: 20, emotion: 1 },
    ],
  });
});

test('uses unsigned 32-bit per-boot cursors and stores unavailable pressure as null', async () => {
  const observations = createStore();
  const midnight = new Date(2026, 11, 5).getTime();
  const highSequence = { sequence: 0xffffffff, valid: true, peakPa: 42, timestampMs: midnight + 30 };
  assert.equal(await observations.noteBreath('s3-a', 'boot-1', highSequence), true);
  assert.equal(await observations.noteBreath('s3-a', 'boot-1', highSequence), false);
  assert.equal(await observations.noteBreath('s3-a', 'boot-1', { ...highSequence, sequence: 0 }), false);
  assert.equal(await observations.noteBreath('s3-a', 'boot-1', { ...highSequence, sequence: 0x100000000 }), false);
  assert.equal(await observations.noteBreath('s3-a', 'boot-2', {
    sequence: 1, valid: false, peakPa: -32768, timestampMs: midnight + 29,
  }), true);
  assert.equal(await observations.noteBreath('s3-b', 'boot-1', highSequence), true);
  const summary = structuredClone(await observations.summary('s3-a'));
  assert.deepEqual(summary, {
    persistent: false,
    breathCount: 2,
    validBreathCount: 1,
    breathPresets: [{ total: 0, valid: 0 }, { total: 0, valid: 0 }, { total: 0, valid: 0 }, { total: 2, valid: 1 }],
    daily: [{
      date: '2026-12-05', total: 2, valid: 1,
      presets: [{ total: 0, valid: 0 }, { total: 0, valid: 0 }, { total: 0, valid: 0 }, { total: 2, valid: 1 }],
    }],
    events: [
      { kind: 'breath', timestampMs: midnight + 30, valid: true, peakPa: 42 },
      { kind: 'breath', timestampMs: midnight + 29, valid: false, peakPa: null },
    ],
  });
  assert.equal(await observations.recentDevice(), 's3-b');
});

test('aggregates completed local days and presets across midnight, replay and duplicates', async () => {
  const observations = createStore();
  const midnight = new Date(2026, 11, 5).getTime();
  const late = { sequence: 4, timestampMs: midnight + 1, valid: false, preset: 2 };
  const early = { sequence: 3, timestampMs: midnight - 1, valid: true, preset: 1 };
  assert.equal(await observations.noteBreath('s3-a', 'boot', late), true);
  assert.equal(await observations.noteBreath('s3-a', 'boot', early), true);
  assert.equal(await observations.noteBreath('s3-a', 'boot', { ...early, timestampMs: midnight + 2 }), false);
  assert.equal(await observations.noteBreath('s3-b', 'boot', early), true);
  assert.equal(await observations.noteBreath('s3-a', 'next-boot', { ...early, preset: undefined }), true);
  assert.equal(await observations.noteEmotion('s3-a', 3, midnight + 3), true);
  const { daily } = structuredClone(await observations.summary('s3-a'));
  assert.deepEqual(daily, [
    {
      date: '2026-12-05', total: 1, valid: 0,
      presets: [{ total: 0, valid: 0 }, { total: 0, valid: 0 }, { total: 1, valid: 0 }, { total: 0, valid: 0 }],
    },
    {
      date: '2026-12-04', total: 2, valid: 2,
      presets: [{ total: 0, valid: 0 }, { total: 1, valid: 1 }, { total: 0, valid: 0 }, { total: 1, valid: 1 }],
    },
  ]);
  const otherDay = (await observations.summary('s3-b')).daily[0];
  assert.equal(otherDay.total, 1);
  otherDay.presets[1].total = 99;
  assert.equal((await observations.summary('s3-b')).daily[0].presets[1].total, 1);
});

test('accepts missed breaths arriving after live reports without recounting overlap or old packets', async () => {
  const observations = createStore();
  const note = (sequence, valid = true) => observations.noteBreath('s3-a', 'boot', {
    sequence, valid, timestampMs: sequence,
  });
  assert.equal(await note(180), true);
  assert.equal(await note(179, false), true);
  assert.equal(await note(53), true);
  assert.equal(await note(179, true), false);
  assert.equal(await note(52), true);
  assert.equal(await note(181), true);
  assert.equal(await note(53), false);
  assert.equal(await note(54), true);

  const summary = structuredClone(await observations.summary('s3-a'));
  assert.equal(summary.breathCount, 6);
  assert.equal(summary.validBreathCount, 5);
  assert.deepEqual(summary.events.map(({ timestampMs }) => timestampMs), [181, 180, 179, 54, 53, 52]);
});

test('retains 3000 records and 24 summary items without reducing counts or resetting cursors', async () => {
  const { store: observations, observationDetailLimit, formatDailyObservationCsv } = createHistory();
  const firstDay = new Date(2026, 11, 4).getTime();
  const secondDay = new Date(2026, 11, 5).getTime();
  for (let i = 1; i <= 3002; i++) {
    assert.equal(await observations.noteBreath('s3-a', 'boot', {
      sequence: i, valid: i % 2 === 0, peakPa: 80, timestampMs: (i <= 2 ? firstDay : secondDay) + i, preset: i % 3,
    }), true);
  }
  assert.equal(await observations.noteBreath('s3-a', 'boot', {
    sequence: 1, valid: true, peakPa: 80, timestampMs: 3003,
  }), false);
  const records = await observations.records('s3-a');
  assert.equal(records.length, observationDetailLimit);
  assert.equal(records[0].timestampMs, secondDay + 3002);
  assert.equal(records.at(-1).timestampMs, secondDay + 3);
  records[0].timestampMs = 0;
  const summary = await observations.summary('s3-a');
  assert.equal(summary.events.length, 24);
  assert.equal(summary.events[0].timestampMs, secondDay + 3002);
  assert.equal(summary.breathCount, 3002);
  assert.equal(summary.validBreathCount, 1501);
  assert.deepEqual(structuredClone(summary.breathPresets), [
    { total: 1000, valid: 500 }, { total: 1001, valid: 500 }, { total: 1001, valid: 501 }, { total: 0, valid: 0 },
  ]);
  assert.deepEqual(Array.from(summary.daily, ({ date, total, valid }) => [date, total, valid]), [
    ['2026-12-05', 3000, 1500], ['2026-12-04', 2, 1],
  ]);
  assert.equal(formatDailyObservationCsv(summary.daily), '\uFEFF日期,呼吸次数,有效次数,有效率\r\n' +
    '2026-12-05,3000,1500,50%\r\n2026-12-04,2,1,50%\r\n');
});

const bootNonce = [0x01, 0x20, 0x43, 0x65, 0x87, 0xa9, 0xcb, 0xed];
const bootKey = '0120436587a9cbed';

function packet(size, boot = bootNonce) {
  const data = new DataView(new ArrayBuffer(size + 4), 2, size);
  data.setUint8(0, 1);
  boot.forEach((value, index) => data.setUint8(index + 2, value));
  return data;
}

function replayPacket(latest, records, boot) {
  const data = packet(14 + records.length * 11, boot);
  data.setUint8(1, records.length);
  data.setUint32(10, latest, true);
  records.forEach(({ sequence, flags = 3, pressure = 25, age = 0 }, index) => {
    const offset = 14 + 11 * index;
    data.setUint32(offset, sequence, true);
    data.setUint8(offset + 4, flags);
    data.setInt16(offset + 5, pressure, true);
    data.setUint32(offset + 7, age, true);
  });
  return data;
}

function retainedPacket(latest, records) {
  const data = new DataView(new ArrayBuffer(10 + records.length * 23), 2, 6 + records.length * 23);
  data.setUint8(0, 1);
  data.setUint8(1, records.length);
  data.setUint32(2, latest, true);
  records.forEach(({ cursor, boot = bootNonce, sequence, flags = 3, pressure = 25, epoch = 0 }, index) => {
    const offset = 6 + 23 * index;
    data.setUint32(offset, cursor, true);
    boot.forEach((value, i) => data.setUint8(offset + 4 + i, value));
    data.setUint32(offset + 12, sequence, true);
    data.setUint8(offset + 16, flags);
    data.setInt16(offset + 17, pressure, true);
    data.setUint32(offset + 19, epoch, true);
  });
  return data;
}

test('retained replay preserves exact boot identity, old gaps and unknown completion time', async () => {
  const epoch = Math.floor(new Date(2026, 11, 5, 12).getTime() / 1000);
  const now = (epoch + 120) * 1000;
  const history = createHistory(now);
  const makeRequest = history.createRetainedBreathQuery(0x65213409);
  const request = new DataView(makeRequest.buffer);
  assert.equal(request.byteLength, 9);
  assert.equal(request.getUint8(0), 1);
  assert.equal(request.getUint32(1, true), 0x65213409);
  assert.equal(request.getUint32(5, true), epoch + 120);
  const store = history.store;
  const record = (boot, breath) => store.noteBreath('s3', boot, breath);
  assert.equal(await record(bootKey, { sequence: 999, valid: true, timestampMs: now }), true);
  const otherBoot = [9, 8, 7, 6, 5, 4, 3, 2];
  const reads = [];
  const readPage = async (cursor) => {
    reads.push(cursor);
    if (!cursor) return retainedPacket(12, [
      { cursor: 10, sequence: 4, flags: 5, pressure: -32768 },
      { cursor: 11, sequence: 4, boot: otherBoot, epoch, pressure: 65 },
    ]);
    return retainedPacket(13, [
      { cursor: 12, sequence: 5, epoch, pressure: 66 },
      { cursor: 13, sequence: 6, epoch, pressure: 67 },
    ]);
  };
  assert.equal(await history.replayRetainedBreaths(readPage, record), true);
  assert.deepEqual(reads, [0, 11]);
  assert.equal(await history.replayRetainedBreaths(readPage, record), false);
  const summary = await store.summary('s3');
  assert.equal(summary.breathCount, 4);
  assert.equal(summary.validBreathCount, 3);
  assert.equal(summary.daily[0].total, 3);
  assert.equal(summary.events.find(({ peakPa }) => peakPa === 65).timestampMs, epoch * 1000);
  assert.equal(summary.events.some(({ peakPa }) => peakPa === 67), false);
  const unknown = summary.events.find(({ completionTimeUnknown }) => completionTimeUnknown);
  assert.equal(unknown.timestampMs, now);
  assert.equal(unknown.peakPa, null);
  assert.match(history.formatObservationCsv([unknown], []), /\r\n,呼吸,,未达阈值,,默认 4–2–6\r\n/);
});

test('archived UTC corrects both live and current-boot estimates across midnight exactly once', async () => {
  const midnight = new Date(2026, 11, 5).getTime();
  const completedAt = midnight - 1000;
  const receivedAt = midnight + 400;
  const history = createHistory(receivedAt);
  const note = (boot, breath) => history.store.noteBreath('s3-midnight', boot, breath);
  const live = packet(16);
  live.setUint8(1, 23);
  live.setUint32(10, 1, true);
  live.setInt16(14, 42, true);
  const { bootKey: boot, breath } = history.readBreathObservation(live);
  assert.equal(await note(boot, breath), true);
  assert.equal(await history.replayBreathObservations(() => replayPacket(2, [
    { sequence: 2, age: 200, flags: 13, pressure: 17 },
  ]), note), true);
  assert.equal(await note(boot, { sequence: 3, timestampMs: receivedAt, valid: true, preset: 0 }), true);
  const before = await history.store.summary('s3-midnight');
  assert.deepEqual(Array.from(before.daily, ({ date, total }) => [date, total]), [['2026-12-05', 3]]);

  const archive = (epoch) => history.replayRetainedBreaths(() => retainedPacket(3, [
    { cursor: 1, sequence: 1, epoch, flags: 13, pressure: 91 },
    { cursor: 2, sequence: 2, epoch, flags: 23, pressure: 92 },
    { cursor: 3, sequence: 3, epoch, flags: 1 },
  ]), note);
  assert.equal(await archive(0), false);
  assert.equal(await archive(completedAt / 1000), true);
  assert.equal(await archive((midnight - 2000) / 1000), false);
  assert.equal(await note(boot, breath), false);
  const after = await history.store.summary('s3-midnight');
  assert.equal(after.breathCount, 3);
  assert.equal(after.validBreathCount, 2);
  assert.deepEqual(after.breathPresets, before.breathPresets);
  assert.deepEqual(structuredClone(after.daily), [
    { date: '2026-12-05', total: 1, valid: 1,
      presets: [{ total: 1, valid: 1 }, { total: 0, valid: 0 }, { total: 0, valid: 0 }, { total: 0, valid: 0 }] },
    { date: '2026-12-04', total: 2, valid: 1,
      presets: [{ total: 0, valid: 0 }, { total: 1, valid: 0 }, { total: 1, valid: 1 }, { total: 0, valid: 0 }] },
  ]);
  const csv = history.formatObservationCsv(after.events);
  assert.ok(csv.includes(`${new Date(completedAt).toISOString()},呼吸,,有效,42,箱式 4–4–4–4`));
  assert.ok(csv.includes(`${new Date(completedAt).toISOString()},呼吸,,未达阈值,17,矩形 4–6`));
});

test('archived UTC repairs an estimated day even after the detail was pruned', async () => {
  const midnight = new Date(2026, 11, 5).getTime();
  const later = new Date(2026, 11, 6).getTime();
  const { store, observationDetailLimit, replayRetainedBreaths } = createHistory(midnight + 400);
  const note = (boot, breath) => store.noteBreath('s3-pruned', boot, breath);
  await note(bootKey, { sequence: 1, timestampMs: midnight + 400, valid: true, preset: 2, completionTimeSource: 'estimate' });
  for (let i = 1; i <= observationDetailLimit; ++i) {
    await note('other-boot', { sequence: i, timestampMs: later + i, valid: false });
  }
  assert.equal((await store.records('s3-pruned')).at(-1).timestampMs, later + 1);
  const before = await store.summary('s3-pruned');
  const archive = () => retainedPacket(1, [{ cursor: 1, sequence: 1, epoch: midnight / 1000 - 1, flags: 1 }]);
  assert.equal(await replayRetainedBreaths(archive, note), true);
  assert.equal(await replayRetainedBreaths(archive, note), false);
  const after = await store.summary('s3-pruned');
  assert.equal(after.breathCount, observationDetailLimit + 1);
  assert.equal(after.validBreathCount, 1);
  assert.deepEqual(after.breathPresets, before.breathPresets);
  assert.deepEqual(Array.from(after.daily, ({ date, total, valid }) => [date, total, valid]), [
    ['2026-12-06', observationDetailLimit, 0], ['2026-12-04', 1, 1],
  ]);
  assert.deepEqual(structuredClone(after.daily[1].presets[2]), { total: 1, valid: 1 });
  assert.equal((await store.records('s3-pruned')).at(-1).timestampMs, later + 1);
});

test('correction metadata is bounded across device boots and a cached estimate remains correctable', async () => {
  const midnight = new Date(2026, 11, 5).getTime();
  const history = createHistory(midnight + 400);
  const note = (boot, breath) => history.store.noteBreath('s3-bounded', boot, breath);
  await note(bootKey, { sequence: 1, timestampMs: midnight + 1000, valid: false, completionTimeUnknown: true });
  await history.replayBreathObservations(() => replayPacket(1, [{ sequence: 1, age: 200 }]), note);
  const archive = (sequence) => history.replayRetainedBreaths(() => retainedPacket(1, [
    { cursor: 1, sequence, epoch: midnight / 1000 - 1 },
  ]), note);
  assert.equal(await archive(1), true);
  assert.equal(await archive(1), false);

  for (let i = 0; i < 513; ++i) {
    await note(i < 2 ? bootKey : 'other-boot', {
      sequence: i < 2 ? i + 2 : i, timestampMs: midnight + 2000 + i, valid: true, completionTimeSource: 'estimate',
    });
  }
  assert.equal(await archive(2), false);
  assert.equal(await archive(3), true);
  const after = await history.store.summary('s3-bounded');
  assert.equal(after.breathCount, 514);
  assert.deepEqual(Array.from(after.daily, ({ date, total, valid }) => [date, total, valid]), [
    ['2026-12-05', 512, 512], ['2026-12-04', 2, 1],
  ]);
});

test('retained page validation and cancellation leave incomplete or disordered pages uncounted', async () => {
  const history = createHistory();
  const responses = [
    retainedPacket(4, [{ cursor: 2, sequence: 1 }, { cursor: 2, sequence: 2 }]),
    retainedPacket(4, [{ cursor: 5, sequence: 1 }]),
    retainedPacket(4, [{ cursor: 3, sequence: 1, flags: 0 }]),
  ];
  for (const response of responses) {
    assert.equal(await history.replayRetainedBreaths(async () => response, () => assert.fail('invalid record accepted')), false);
  }
  let active = true;
  const count = await history.replayRetainedBreaths(async () => {
    active = false;
    return retainedPacket(4, [{ cursor: 3, sequence: 1 }]);
  }, () => assert.fail('late record accepted'), () => active);
  assert.equal(count, false);
  let pages = 0;
  await history.replayRetainedBreaths(async (cursor) => {
    pages++;
    return retainedPacket(100, [{ cursor: cursor + 1, sequence: cursor + 1 }]);
  }, () => true);
  assert.equal(pages, 33);
});

test('retained backfill retries the failed cursor and preserves the first snapshot through a manual retry', async () => {
  const pending = new Map();
  const history = createHistory(10000, {
    setTimeout(callback, delay) { pending.set(callback, delay); return callback; },
    clearTimeout(callback) { pending.delete(callback); },
  });
  async function fire(delay) {
    const callback = [...pending].find(([, milliseconds]) => milliseconds === delay)?.[0];
    assert.ok(callback, `expected ${delay} ms retry`);
    pending.delete(callback);
    callback();
    await setImmediate();
  }
  let serviceReady = false;
  const reads = [];
  const states = [];
  const saved = [];
  const backfill = history.createRetainedBreathBackfill({
    isActive: () => true,
    onStatus: (state) => states.push(state),
    onBreath: (boot, breath) => { saved.push([boot, breath.sequence]); return true; },
    async readPage(cursor) {
      reads.push(cursor);
      if (!cursor) return retainedPacket(2, [{ cursor: 1, sequence: 1 }]);
      if (!serviceReady) throw new Error('One page is temporarily unavailable');
      return retainedPacket(3, [{ cursor: 2, sequence: 2 }, { cursor: 3, sequence: 3 }]);
    },
  });
  await backfill.start();
  assert.deepEqual(reads, [0, 1]);
  assert.deepEqual(saved, [[bootKey, 1]]);
  assert.deepEqual(states, ['reading', 'retrying']);
  await fire(500);
  await fire(1500);
  assert.deepEqual(reads, [0, 1, 1, 1]);
  assert.equal(states.at(-1), 'failed');
  assert.equal(pending.size, 0);
  serviceReady = true;
  await backfill.retry();
  assert.deepEqual(reads, [0, 1, 1, 1, 1]);
  assert.equal(states.at(-1), 'idle');
  assert.deepEqual(saved, [[bootKey, 1], [bootKey, 2]]);
});

test('stopping retained backfill cancels pending retries and their callbacks', async () => {
  const pending = new Set();
  const history = createHistory(10000, {
    setTimeout(callback) { pending.add(callback); return callback; },
    clearTimeout(callback) { pending.delete(callback); },
  });
  let reads = 0;
  const states = [];
  const backfill = history.createRetainedBreathBackfill({
    isActive: () => true,
    onStatus: (state) => states.push(state),
    onBreath: () => assert.fail('nothing was received'),
    async readPage() { reads++; throw new Error('Link unavailable'); },
  });
  await backfill.start();
  const [pendingRetry] = pending;
  assert.ok(pendingRetry);
  backfill.stop();
  assert.equal(pending.size, 0);
  pendingRetry();
  await backfill.retry();
  assert.equal(reads, 1);
  assert.deepEqual(states, ['reading', 'retrying']);
});

test('reads a live observation from a sliced DataView and rejects invalid or empty packets', () => {
  const { readBreathObservation } = createHistory();
  const data = packet(16);
  data.setUint8(1, 3);
  data.setUint32(10, 0xf1234567, true);
  data.setInt16(14, -47, true);
  assert.deepEqual(structuredClone(readBreathObservation(data, 1234)), {
    bootKey, breath: { sequence: 0xf1234567, valid: true, peakPa: -47, timestampMs: 1234, completionTimeSource: 'estimate' },
  });
  data.setUint8(1, 1);
  data.setInt16(14, -32768, true);
  assert.deepEqual(structuredClone(readBreathObservation(data)), {
    bootKey, breath: { sequence: 0xf1234567, valid: false, peakPa: null, timestampMs: 10000, completionTimeSource: 'estimate' },
  });
  data.setUint8(1, 0);
  assert.equal(readBreathObservation(data), undefined);
  data.setUint8(1, 3);
  data.setUint32(10, 0, true);
  assert.equal(readBreathObservation(data), undefined);
  data.setUint8(0, 2);
  data.setUint32(10, 5, true);
  assert.equal(readBreathObservation(data), undefined);
  assert.equal(readBreathObservation(packet(15)), undefined);
  assert.equal(readBreathObservation(undefined), undefined);
  assert.equal(readBreathObservation(new Uint8Array(16)), undefined);
});

test('decodes only marked supported guide presets from a live report', () => {
  const { guidePresetNames, readBreathObservation } = createHistory();
  assert.deepEqual([...guidePresetNames], ['默认 4–2–6', '矩形 4–6', '箱式 4–4–4–4']);
  const data = packet(16);
  data.setUint32(10, 14, true);
  for (const [flags, preset] of [[7, 0], [13, 1], [23, 2], [19, undefined], [31, undefined]]) {
    data.setUint8(1, flags);
    const { breath } = readBreathObservation(data);
    assert.equal(breath.preset, preset);
    assert.equal(Object.hasOwn(breath, 'preset'), preset !== undefined);
    assert.equal(breath.valid, Boolean(flags & 2));
  }
});

test('replays missed breaths with age conversion and deduplicates a live overlap', async () => {
  const { store, replayBreathObservations } = createHistory();
  await store.noteBreath('s3', bootKey, { sequence: 3, valid: true, peakPa: 44, timestampMs: 9998 });
  const pages = [
    replayPacket(4, [{ sequence: 1, age: 10500 }, { sequence: 2, age: 500, flags: 1, pressure: -32768 }]),
    replayPacket(5, [{ sequence: 3, age: 40 }, { sequence: 4, age: 0xffffffff }, { sequence: 5 }]),
  ];
  const requests = [];
  const changed = await replayBreathObservations((after) => {
    requests.push(after);
    return pages.shift();
  }, (key, breath) => store.noteBreath('s3', key, breath));
  assert.equal(changed, true);
  assert.deepEqual(requests, [0, 2]);
  const summary = await store.summary('s3');
  assert.equal(summary.breathCount, 4);
  assert.equal(summary.validBreathCount, 3);
  assert.equal(summary.daily.length, 1);
  assert.equal(summary.daily[0].total, 2);
  assert.equal(summary.daily[0].valid, 1);
  assert.deepEqual(structuredClone(summary.events), [
    { kind: 'breath', timestampMs: 10000, valid: true, peakPa: 25, completionTimeUnknown: true },
    { kind: 'breath', timestampMs: 9998, valid: true, peakPa: 44 },
    { kind: 'breath', timestampMs: 9500, valid: false, peakPa: null },
    { kind: 'breath', timestampMs: 0, valid: true, peakPa: 25, completionTimeUnknown: true },
  ]);
});

test('counts a cached observation with no completion day only in all-time history', async () => {
  const { store, readBreathObservation } = createHistory();
  const data = packet(16);
  data.setUint8(1, 3);
  data.setUint32(10, 1, true);
  data.setInt16(14, 41, true);
  const { bootKey, breath } = readBreathObservation(data, 10000, { cached: true });
  assert.equal(await store.noteBreath('s3', bootKey, breath), true);
  const summary = structuredClone(await store.summary('s3'));
  assert.equal(summary.breathCount, 1);
  assert.deepEqual(summary.daily, []);
  assert.deepEqual(summary.events, [{ kind: 'breath', timestampMs: 10000, valid: true, peakPa: 41, completionTimeUnknown: true }]);
});

test('fills an unknown completion day from a later replay exactly once', async () => {
  const receivedAt = new Date(2026, 11, 5, 0, 0, 1).getTime();
  const { store, readBreathObservation, replayBreathObservations, formatObservationCsv } = createHistory(receivedAt);
  const data = packet(16);
  data.setUint8(1, 23);
  data.setUint32(10, 1, true);
  data.setInt16(14, 41, true);
  const { bootKey, breath } = readBreathObservation(data, receivedAt, { cached: true });
  assert.equal(await store.noteBreath('s3', bootKey, breath), true);
  const before = await store.summary('s3');
  const csv = formatObservationCsv(before.events);
  assert.equal(before.daily.length, 0);
  assert.match(csv, /\r\n,呼吸,,有效,41,箱式 4–4–4–4\r\n/);

  const page = replayPacket(1, [{ sequence: 1, age: 2000, flags: 13 }]);
  const replay = (deviceId) => replayBreathObservations(() => page,
    (key, observation) => store.noteBreath(deviceId, key, observation));
  assert.equal(await replay('s3'), true);
  assert.equal(await replay('s3'), false);
  assert.equal(await store.noteBreath('s3', bootKey, breath), false);
  const after = await store.summary('s3');
  assert.equal(after.breathCount, 1);
  assert.equal(after.validBreathCount, 1);
  assert.deepEqual(after.breathPresets, before.breathPresets);
  assert.deepEqual(structuredClone(after.events), [
    { kind: 'breath', timestampMs: receivedAt - 2000, valid: true, peakPa: 41, preset: 2 },
  ]);
  assert.ok(formatObservationCsv(after.events).includes(`${new Date(receivedAt - 2000).toISOString()},呼吸,,有效,41,`));
  assert.deepEqual(structuredClone(after.daily), [{
    date: '2026-12-04', total: 1, valid: 1,
    presets: [{ total: 0, valid: 0 }, { total: 0, valid: 0 }, { total: 1, valid: 1 }, { total: 0, valid: 0 }],
  }]);

  assert.equal(await replay('replay-first'), true);
  assert.equal(await store.noteBreath('replay-first', bootKey, breath), false);
  const replayFirst = await store.summary('replay-first');
  assert.equal(replayFirst.daily[0].date, '2026-12-04');
  assert.equal(replayFirst.daily[0].total, 1);
  assert.equal(replayFirst.daily[0].presets[1].total, 1);
});

test('tracks distinct presets across live and replay without counting a duplicate or tagging older breaths', async () => {
  const { store, replayBreathObservations } = createHistory();
  await store.noteBreath('s3', bootKey, { sequence: 3, valid: true, timestampMs: 9998, preset: 2 });
  await store.noteBreath('s3', bootKey, { sequence: 4, valid: true, timestampMs: 10000, preset: '1' });
  const page = replayPacket(5, [
    { sequence: 1, age: 800, flags: 7 },
    { sequence: 2, age: 600, flags: 13 },
    { sequence: 3, age: 300, flags: 23 },
    { sequence: 4, age: 200, flags: 3 },
    { sequence: 5, age: 100, flags: 29 },
  ]);
  assert.equal(await replayBreathObservations(() => page, (key, breath) => store.noteBreath('s3', key, breath)), true);
  const summary = await store.summary('s3');
  assert.equal(summary.breathCount, 5);
  assert.equal(summary.validBreathCount, 3);
  assert.deepEqual(structuredClone(summary.breathPresets), [
    { total: 1, valid: 1 }, { total: 1, valid: 0 }, { total: 1, valid: 1 }, { total: 2, valid: 1 },
  ]);
  const records = await store.records('s3');
  assert.deepEqual(Array.from(records, ({ preset }) => preset), [undefined, 2, undefined, 1, 0]);
});

test('discards malformed, stale, and different-boot replay responses', async () => {
  const { replayBreathObservations } = createHistory();
  const received = [];
  const record = (key, breath) => received.push([key, breath.sequence]) > 0;
  const outOfOrder = replayPacket(3, [{ sequence: 2 }, { sequence: 1 }]);
  assert.equal(await replayBreathObservations(() => outOfOrder, record), false);
  assert.equal(await replayBreathObservations(() => undefined, record), false);
  let active = true;
  assert.equal(await replayBreathObservations(() => {
    active = false;
    return replayPacket(1, [{ sequence: 1 }]);
  }, record, () => active), false);
  assert.deepEqual(received, []);

  const first = replayPacket(2, [{ sequence: 1 }]);
  const rebooted = replayPacket(3, [{ sequence: 2 }], [...bootNonce.slice(0, 7), 22]);
  assert.equal(await replayBreathObservations((after) => after ? rebooted : first, record), true);
  assert.deepEqual(received, [[bootKey, 1]]);
});

test('bounds a replay to eight pages even while more records are available', async () => {
  const { replayBreathObservations } = createHistory();
  const requests = [];
  const received = [];
  await replayBreathObservations((after) => {
    requests.push(after);
    const records = Array.from({ length: 8 }, (_, index) => ({ sequence: after + index + 1 }));
    return replayPacket(100, records);
  }, (_, breath) => { received.push(breath.sequence); });
  assert.deepEqual(requests, [0, 8, 16, 24, 32, 40, 48, 56]);
  assert.deepEqual(received, Array.from({ length: 64 }, (_, index) => index + 1));
});

function liveEntry(sequence, key = bootKey) {
  return {bootKey: key, breath: {sequence, valid: true, timestampMs: 10000}};
}

function replayTimers() {
  const pending = new Map();
  return {
    pending,
    setTimeout(callback, delay) { pending.set(callback, delay); return callback; },
    clearTimeout(callback) { pending.delete(callback); },
    async fire(delay) {
      const callback = [...pending].find(([, milliseconds]) => milliseconds === delay)?.[0];
      assert.ok(callback, `expected ${delay} ms replay retry`);
      pending.delete(callback);
      callback();
      await setImmediate();
    },
  };
}

test('repairs a failed initial replay with no later live report and deduplicates the cached tail', async () => {
  const timers = replayTimers();
  const { createBreathHistorySync, store } = createHistory(10000, timers);
  const requests = [];
  const refreshes = [];
  const sync = createBreathHistorySync({
    isActive: () => true,
    onBreath: (key, breath) => store.noteBreath('s3', key, breath),
    onReplay: (changed) => refreshes.push(changed),
  });
  await sync.observe(liveEntry(3));
  await sync.start((after) => {
    requests.push(after);
    if (requests.length === 1) throw new Error('Read temporarily unavailable');
    return replayPacket(3, [1, 2, 3].map((sequence) => ({ sequence })));
  });
  await sync.observe(liveEntry(3));
  assert.deepEqual(requests, [0]);
  assert.equal((await store.summary('s3')).breathCount, 1);

  await timers.fire(500);
  assert.deepEqual(requests, [0, 0]);
  assert.equal((await store.summary('s3')).breathCount, 3);
  assert.deepEqual(refreshes, [true]);
  assert.equal(timers.pending.size, 0);
});

test('resumes a partial replay at the saved sequence with at most two automatic retries', async () => {
  const timers = replayTimers();
  const { createBreathHistorySync, store } = createHistory(10000, timers);
  const requests = [];
  let ready = false;
  const sync = createBreathHistorySync({
    isActive: () => true,
    onBreath: (key, breath) => store.noteBreath('s3', key, breath),
  });
  const readPage = (after) => {
    requests.push(after);
    if (after === 0) return replayPacket(4, [{ sequence: 1 }, { sequence: 2 }]);
    if (!ready) throw new Error('Read temporarily unavailable');
    return replayPacket(5, [3, 4, 5].map((sequence) => ({ sequence })));
  };
  await sync.start(readPage);
  assert.equal((await store.summary('s3')).breathCount, 2);
  await timers.fire(500);
  await timers.fire(1500);
  assert.deepEqual(requests, [0, 2, 2, 2]);
  assert.equal(timers.pending.size, 0);

  ready = true;
  await sync.observe(liveEntry(5));
  await sync.start(readPage);
  assert.deepEqual(requests, [0, 2, 2, 2, 2]);
  assert.equal(timers.pending.size, 0);
  assert.equal((await store.summary('s3')).breathCount, 5);
});

test('a scheduled replay cannot read after disconnect or continue under a different boot', async () => {
  for (const replaceBoot of [false, true]) {
    const timers = replayTimers();
    const history = createHistory(10000, timers);
    const nextNonce = [...bootNonce.slice(0, 7), 22];
    const nextKey = '0120436587a9cb16';
    const requests = [];
    let active = true;
    const sync = history.createBreathHistorySync({
      isActive: () => active,
      onBreath: (key, breath) => history.store.noteBreath('s3', key, breath),
    });
    const readPage = (after) => {
      requests.push(after);
      if (requests.length === 1) throw new Error('Read temporarily unavailable');
      return replayPacket(2, [{ sequence: 1 }, { sequence: 2 }], nextNonce);
    };
    await sync.observe(liveEntry(1));
    await sync.start(readPage);

    if (replaceBoot) {
      const [oldCallback] = timers.pending.keys();
      assert.ok(oldCallback);
      await sync.observe(liveEntry(2, nextKey));
      await sync.start(readPage);
      assert.equal(timers.pending.size, 0);
      oldCallback();
      await setImmediate();
      assert.deepEqual(requests, [0, 0]);
      assert.equal((await history.store.summary('s3')).breathCount, 3);
    } else {
      active = false;
      await timers.fire(500);
      assert.deepEqual(requests, [0]);
      assert.equal((await history.store.summary('s3')).breathCount, 1);
    }
    assert.equal(timers.pending.size, 0);
  }
});

test('merges live gaps received during a replay and skips gaps that page already filled', async () => {
  const { createBreathHistorySync, store } = createHistory();
  const requests = [];
  let finishPage;
  const sync = createBreathHistorySync({
    isActive: () => true,
    onBreath: (key, breath) => store.noteBreath('s3', key, breath),
  });
  const readPage = (after) => {
    requests.push(after);
    if (after === 0) return replayPacket(1, [{sequence: 1}]);
    return new Promise((resolve) => { finishPage = resolve; });
  };
  await sync.start(readPage);
  await sync.observe(liveEntry(3));
  await sync.observe(liveEntry(5));
  assert.deepEqual(requests, [0, 1]);
  finishPage(replayPacket(5, [2, 3, 4, 5].map((sequence) => ({sequence}))));
  await sync.start(readPage);
  assert.deepEqual(requests, [0, 1]);
  assert.equal((await store.summary('s3')).breathCount, 5);
});

test('retries a failed gap on the next new live report and ignores a late prior-boot page', async () => {
  const { createBreathHistorySync, store } = createHistory();
  const requests = [];
  const nextNonce = [...bootNonce.slice(0, 7), 22];
  const nextKey = '0120436587a9cb16';
  let finishPage;
  const sync = createBreathHistorySync({
    isActive: () => true,
    onBreath: (key, breath) => store.noteBreath('s3', key, breath),
  });
  const readPage = (after) => {
    requests.push(after);
    if (requests.length === 1) return replayPacket(1, [{sequence: 1}]);
    if (requests.length === 2) throw new Error('interrupted');
    if (requests.length === 3) return new Promise((resolve) => { finishPage = resolve; });
    return replayPacket(2, [{sequence: 1}, {sequence: 2}], nextNonce);
  };
  await sync.start(readPage);
  await sync.observe(liveEntry(3));
  await sync.start(readPage);
  assert.deepEqual(requests, [0, 1]);
  await sync.observe(liveEntry(3));
  assert.deepEqual(requests, [0, 1]);
  await sync.observe(liveEntry(4));
  assert.deepEqual(requests, [0, 1, 1]);
  await sync.observe(liveEntry(2, nextKey));
  finishPage(replayPacket(4, [{sequence: 2}, {sequence: 3}, {sequence: 4}]));
  await sync.start(readPage);
  assert.deepEqual(requests, [0, 1, 1, 0]);
  assert.equal((await store.summary('s3')).breathCount, 5);
});
