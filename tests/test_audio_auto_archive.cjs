const assert = require('node:assert/strict');
const { createHash, webcrypto } = require('node:crypto');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const test = require('node:test');
const { setTimeout: wait } = require('node:timers/promises');
const { createContext, runInContext } = require('node:vm');

const audioScript = readFileSync(join(__dirname, '../web/audio.js'), 'utf8');
const memoScript = readFileSync(join(__dirname, '../web/memo.js'), 'utf8');
const { createRecordingClip } = runInContext(`${memoScript}\nzhihuRecordingMemo`, createContext({}));
const view = (buffer) => new DataView(buffer.buffer, buffer.byteOffset, buffer.byteLength);

function clipDigestResponse(id, file, digest = createHash('sha256').update(file).digest()) {
  const data = new Uint8Array(49).subarray(4, 45);
  const response = view(data);
  response.setUint8(0, 1);
  response.setUint32(1, id, true);
  response.setUint32(5, file.length, true);
  data.set(digest, 9);
  return response;
}

function oggPage(body, sequence, flags) {
  const segmentCount = Math.floor(body.length / 255) + 1;
  const page = Buffer.alloc(27 + segmentCount + body.length);
  page.write('OggS');
  page[5] = flags;
  page.writeUInt32LE(42, 14);
  page.writeUInt32LE(sequence, 18);
  page[26] = segmentCount;
  page.fill(255, 27, 26 + segmentCount);
  page[26 + segmentCount] = body.length % 255;
  body.copy(page, 27 + segmentCount);
  let crc = 0;
  for (const byte of page) {
    crc ^= byte << 24;
    for (let i = 0; i < 8; ++i) crc = (crc << 1) ^ ((crc >>> 31) * 0x04c11db7);
  }
  page.writeUInt32LE(crc >>> 0, 22);
  return page;
}

function recording(marker, stableLead = 0, markerOffset) {
  const header = Buffer.alloc(19);
  header.write('OpusHead');
  const audio = Buffer.alloc(8855, markerOffset === undefined ? marker : 0x4d);
  if (markerOffset !== undefined) audio[markerOffset] = marker;
  return Buffer.concat([
    oggPage(header, 0, 2),
    oggPage(Buffer.from('OpusTags'), 1, 0),
    ...(stableLead ? [oggPage(Buffer.alloc(stableLead, 0x4d), 2, 0)] : []),
    oggPage(audio, stableLead ? 3 : 2, 4),
  ]);
}

class Control {
  value = '';
  options = [];
  listeners = new Map();
  addEventListener(type, listener) { this.listeners.set(type, listener); }
  removeEventListener(type) { this.listeners.delete(type); }
  emit(type) { return this.listeners.get(type)?.({ target: this }); }
  replaceChildren(...options) {
    this.options = options;
    this.value = String(options[0]?.value ?? '');
  }
  removeAttribute(name) { delete this[name]; }
  load() {}
  async startNotifications() {}
}

async function until(condition, message) {
  for (let attempt = 0; attempt < 200; ++attempt) {
    if (condition()) return;
    await wait(5);
  }
  assert.fail(message);
}

function deferred() {
  let resolve;
  const promise = new Promise((done) => { resolve = done; });
  return { promise, resolve };
}

function controlledTimers() {
  const pending = new Map();
  return {
    pending,
    set(callback, delay) { pending.set(callback, delay); return callback; },
    clear(callback) { pending.delete(callback); },
    fire(delay) {
      const callback = [...pending].find(([, time]) => time === delay)?.[0];
      assert.ok(callback, `no timer registered for ${delay} ms`);
      pending.delete(callback);
      callback();
    },
  };
}

function checkpointFixture({ failAppend = false, beforeRemove } = {}) {
  const saved = new Map();
  const attempts = [];
  const removals = [];
  const keyFor = ({ deviceId, id, bytes }) => JSON.stringify([deviceId, id, bytes]);
  return {
    attempts, removals,
    async get(key) { return saved.get(keyFor(key)); },
    async append(key, token, offset, chunk) {
      attempts.push({ token, offset, length: chunk.length });
      if (failAppend) throw new Error('Checkpoint quota exceeded');
      assert.equal(typeof token, 'string');
      assert.ok(token);
      assert.ok(chunk instanceof Uint8Array);
      assert.ok(chunk.length && offset + chunk.length <= key.bytes);
      const id = keyFor(key);
      const previous = saved.get(id);
      if (previous ? previous.token !== token || previous.received !== offset : offset !== 0) return false;
      saved.set(id, { token, received: offset + chunk.length, blob: new Blob([previous?.blob ?? '', chunk]) });
      return true;
    },
    async remove(key, token) {
      if (beforeRemove) await beforeRemove(key, token);
      const id = keyFor(key);
      if (saved.get(id)?.token !== token) return false;
      removals.push(token);
      return saved.delete(id);
    },
  };
}

function makePanel({ saveToArchive = async () => {}, failReceipt = false, archiveUnavailable = false,
  checkpoints, autoReceive = true, recordingColors = false, onArchived = () => {}, timers,
  onCommand = async () => {}, readDeletion = async () => undefined, beforeArchiveRead = () => {},
  beforeArchiveAttempt = () => {}, beforeRemovedDigests = () => {}, getFreeBytes = () => 1024 ** 2,
  hashRecording, usbCapture = () => false, archive = [], receiptStorage = new Map(),
  browserStorage = new Map(), locks, storageAccess } = {}) {
  const controls = new Map();
  const el = (id) => {
    if (!controls.has(id)) controls.set(id, new Control());
    return controls.get(id);
  };
  el('audio-auto-receive').checked = true;
  el('audio-record').disabled = true;
  const files = new Map();
  const colors = new Map();
  const receipts = new Set();
  const receiptCommands = [];
  const receiptReads = [];
  const writes = [];
  const commands = [];
  const archiveReads = [];
  const archiveAttempts = [];
  const digestQueries = [];
  const removalMarkers = new Set();
  const removalLocks = new Set();
  const removalKey = (deviceId, id, digest) => JSON.stringify([deviceId, id, digest]);
  const windows = [];
  const streamTokens = [];
  const streamStops = [];
  const reads = [];
  const setupLookups = [];
  const statusRequests = [];
  const statusSubscriptions = [];
  let statusReads = 0;
  let forcedDisconnects = 0;
  let deletionStatus;
  const directoryReads = [];
  const directoryCursors = [];
  const metadataReads = [];
  const memoSelections = [];
  const previews = new Map();
  let gatt = Promise.resolve();
  let status;
  let nextUrl = 0;

  function enqueueGatt(operation) {
    const queued = gatt.then(operation);
    gatt = queued.catch(() => {});
    return queued;
  }

  async function writeCommand(packet) {
    const fields = Array.from(packet);
    commands.push(fields);
    await onCommand(fields);
  }

  const context = createContext({
    AbortController, DOMException, ArrayBuffer, Blob, DataView, Uint8Array, setTimeout: timers?.set ?? setTimeout,
    clearTimeout: timers?.clear ?? clearTimeout, el,
    crypto: hashRecording
      ? { randomUUID: webcrypto.randomUUID.bind(webcrypto), subtle: { digest: hashRecording } }
      : webcrypto,
    characteristic: (id) => id,
    packet: (...fields) => Uint8Array.of(1, ...fields),
    async send(packet) {
      await enqueueGatt(() => writeCommand(packet));
      return true;
    },
    moods: ['焦虑', '开心', '平静', '疲惫'],
    document: { createElement: () => new Control() },
    navigator: locks && { locks },
    localStorage: {
      getItem: (key) => browserStorage.get(key) ?? (key === 'zhihu-audio-auto-receive' && !autoReceive ? 'off' : null),
      setItem: (key, value) => browserStorage.set(key, String(value)),
    },
    sessionStorage: receiptStorage && {
      getItem: (key) => receiptStorage.get(key) ?? null,
      setItem: (key, value) => receiptStorage.set(key, String(value)),
      removeItem: (key) => receiptStorage.delete(key),
    },
    Option: class { constructor(_label, value) { this.value = value; } },
    URL: {
      createObjectURL(blob) {
        const url = `blob:mock-${++nextUrl}`;
        previews.set(url, blob);
        return url;
      },
      revokeObjectURL(url) { previews.delete(url); },
    },
    enqueueGatt,
    recordingMemo: {
      createClip: createRecordingClip,
      setRecording(clip) { memoSelections.push(clip); },
      clearRecording() {},
      recordingArchived(clip) { onArchived(clip, writes); },
    },
    audioLibrary: { refresh() {} },
    audioCheckpoints: checkpoints,
    audioArchive: {
      async get(deviceId, id, digest) {
        archiveReads.push([deviceId, id, digest]);
        await beforeArchiveRead(deviceId, id, digest);
        if (archiveUnavailable) throw new Error('IndexedDB unavailable');
        return archive.find((entry) => entry.deviceId === deviceId && entry.id === id &&
          (!digest || entry.digest === digest));
      },
      async list() { return [...archive]; },
      async removedDigests(deviceId, id) {
        await beforeRemovedDigests(deviceId, id);
        return [...removalMarkers].map((key) => JSON.parse(key)).filter(([device, clipId]) =>
          device === deviceId && clipId === id).map(([, , digest]) => digest);
      },
      async withRemovalLock(deviceId, id, digest, operation) {
        const key = removalKey(deviceId, id, digest);
        if (removalLocks.has(key)) throw Object.assign(new Error('Recording is locked'), { name: 'RecordingRemovalBusyError' });
        removalLocks.add(key);
        try {
          return await operation();
        } finally {
          removalLocks.delete(key);
        }
      },
      async put(entry, { automatic } = {}) {
        const key = removalKey(entry.deviceId, entry.id, entry.digest);
        archiveAttempts.push({ id: entry.id, digest: entry.digest, automatic });
        await beforeArchiveAttempt(entry, automatic);
        if (automatic && removalMarkers.has(key)) return null;
        writes.push(['ARCHIVE START', entry.id]);
        if (archiveUnavailable) throw new Error('IndexedDB unavailable');
        await saveToArchive(entry);
        const stored = archive.findIndex((saved) => saved.deviceId === entry.deviceId && saved.id === entry.id &&
          saved.digest === entry.digest);
        if (stored === -1) archive.push(entry);
        else archive[stored] = entry;
        if (automatic === false) removalMarkers.delete(key);
        writes.push(['ARCHIVE COMMIT', entry.id]);
      },
    },
  });
  const panel = runInContext(`${audioScript}\naudioPanel`, context);

  function snapshot(extraFlags = 0, extended = Boolean(storageAccess)) {
    const data = new DataView(new ArrayBuffer(extended ? 20 : 16));
    const { mode = 0, reclaimBefore = 0, physicalDelete = true } = storageAccess?.() ?? {};
    data.setUint8(0, 1);
    const policy = extended ? ((mode & 3) << 3) | ((mode & 4) << 4) : 8 | 16 | ((recordingColors || storageAccess) ? 64 : 0);
    data.setUint8(1, 1 | policy | (physicalDelete ? 32 : 0) | (usbCapture() ? 128 : 0) | extraFlags);
    data.setUint16(2, files.size, true);
    data.setUint32(4, getFreeBytes(), true);
    data.setUint32(8, Math.max(0, ...files.keys()), true);
    if (extended) data.setUint32(16, reclaimBefore, true);
    return data;
  }

  function disconnect(resumeDownload = true) {
    if (context.session) context.session.device.gatt.connected = false;
    panel.disconnect(resumeDownload);
    context.session = undefined;
  }

  async function connect({ interruptAt, legacy = false, failStreamSubscription = false,
    failStatusSubscription = false, raceInitialStatus = false, interruptMetadata = false,
    metadataUnavailable = () => false, missingStreamChunk = () => false, failStreamStop = false,
    sendStreamWindow = (_id, _offset, emitChunks) => emitChunks(),
    blockUnavailable = () => false, directoryUnavailable = () => false,
    directoryMarker, directoryPage = (entries) => entries, transferMailbox = {}, afterTransferWrite,
    lookupError = () => undefined, readStatus = (value) => value, dispatchReadEvent = false, clipDigest,
    deviceId = 'S3' } = {}) {
    const shouldInterrupt = typeof interruptAt === 'function' ? interruptAt : (offset) => offset === interruptAt;
    const gatt = { connected: true, disconnect() { ++forcedDisconnects; disconnect(); } };
    const current = { device: { id: deviceId, gatt }, command: { writeValueWithResponse: writeCommand } };
    context.session = current;
    function statusCharacteristic(number) {
      const control = new Control();
      const extended = number === 0x13;
      control.readValue = async () => {
        statusReads++;
        statusRequests.push(number);
        const initial = snapshot(0, extended);
        if (raceInitialStatus) {
          control.value = snapshot(0, extended);
          control.emit('characteristicvaluechanged');
          initial.setUint8(1, initial.getUint8(1) | 2);
        }
        const data = await readStatus(initial, number);
        if (dispatchReadEvent) {
          control.value = data;
          control.emit('characteristicvaluechanged');
        }
        return data;
      };
      control.startNotifications = async () => {
        statusSubscriptions.push(number);
        if (failStatusSubscription) throw new Error('Cannot subscribe to status');
      };
      return control;
    }
    const legacyStatus = statusCharacteristic(5);
    status = storageAccess ? statusCharacteristic(0x13) : legacyStatus;
    const transfer = new Control();
    transfer.writeValueWithResponse = async (bytes) => {
      const request = bytes instanceof DataView ? bytes : view(bytes);
      if (request.getUint8(0) === 4) receiptCommands.push(request.getUint32(1, true));
      if (request.getUint8(0) === 7) {
        assert.equal(request.byteLength, 5);
        digestQueries.push(request.getUint32(1, true));
        if (!clipDigest) throw new Error('Firmware does not support clip digests');
      }
      transferMailbox.request = request;
      if (afterTransferWrite) await afterTransferWrite(request);
    };
    transfer.readValue = async () => {
      const request = transferMailbox.request;
      const code = request.getUint8(0);
      if (code === 1 || code === 8) {
        const byId = code === 8;
        assert.equal(request.byteLength, byId ? 5 : 3);
        const cursor = byId ? request.getUint32(1, true) : request.getUint16(1, true);
        const requests = byId ? directoryCursors : directoryReads;
        requests.push(cursor);
        if (await directoryUnavailable(cursor, requests.length)) throw new Error('Directory temporarily unavailable');
        const entries = [...files];
        const selected = byId ? entries.filter(([id]) => id > cursor).sort(([a], [b]) => a - b).slice(0, 64) :
          entries.slice(cursor, cursor + 64);
        const page = await directoryPage(selected, cursor, code);
        if (page instanceof DataView) return page;
        const data = new DataView(new ArrayBuffer(8 * page.length));
        let offset = 0;
        for (const [id, file] of page) {
          data.setUint32(offset, id, true);
          data.setUint32(offset + 4, file.length, true);
          offset += 8;
        }
        return data;
      }
      const id = request.getUint32(1, true);
      if (code === 7) return clipDigest(id, files.get(id));
      if (code === 2) {
        const offset = request.getUint32(5, true);
        reads.push([id, offset]);
        if (legacy && shouldInterrupt(offset, reads.length)) disconnect();
        if (blockUnavailable(id, offset)) throw new Error('Audio block temporarily unavailable');
        return view(files.get(id).subarray(offset, offset + 512));
      }
      if (code === 3 || code === 6) {
        assert.equal(request.byteLength, 5);
        assert.equal(code, recordingColors || storageAccess ? 6 : 3);
        metadataReads.push([id, code]);
        if (interruptMetadata) {
          disconnect();
          throw new Error('Metadata link disconnected');
        }
        if (metadataUnavailable(id)) throw new Error('Metadata read failed');
        const color = colors.get(id);
        if (color === null) return view(new Uint8Array(0));
        const data = new DataView(new ArrayBuffer(code === 6 && color ? 12 : 9));
        data.setUint32(0, 60000, true);
        data.setUint32(4, 48000, true);
        data.setUint8(8, 3);
        if (data.byteLength === 12) {
          color.forEach((channel, index) => data.setUint8(9 + index, channel));
        }
        return data;
      }
      if (code === 5) {
        receiptReads.push(id);
        return view(Uint8Array.of(Number(receipts.has(id))));
      }
      assert.equal(code, 4);
      assert.equal(request.getUint32(5, true), files.get(id).length);
      writes.push(['ACK', id]);
      if (typeof failReceipt === 'function' ? failReceipt(id) : failReceipt) throw new Error('No delivery acknowledgement');
      receipts.add(id);
      return view(Uint8Array.of(1));
    };
    const stream = new Control();
    if (failStreamSubscription) stream.startNotifications = async () => { throw new Error('Cannot subscribe to stream'); };
    stream.stopNotifications = async () => {
      streamStops.push(true);
      if (failStreamStop) throw new Error('Cannot unsubscribe from stream');
    };
    stream.writeValueWithResponse = async (request) => {
      const id = request.getUint32(1, true);
      const offset = request.getUint32(5, true);
      const token = request.getUint16(9, true);
      windows.push([id, offset]);
      streamTokens.push(token);
      await sendStreamWindow(id, offset, () => {
        const page = files.get(id).subarray(offset, offset + 4096);
        for (let cursor = 0; cursor < page.length; cursor += 180) {
          if (cursor === 180 && missingStreamChunk(id, offset)) continue;
          const payload = page.subarray(cursor, cursor + 180);
          const bytes = new Uint8Array(payload.length + 4);
          const response = view(bytes);
          response.setUint16(0, token, true);
          response.setUint16(2, cursor, true);
          bytes.set(payload, 4);
          stream.value = response;
          stream.emit('characteristicvaluechanged');
          if (shouldInterrupt(offset, windows.length)) {
            disconnect();
            break;
          }
        }
      });
    };
    const deletion = new Control();
    deletion.readValue = readDeletion;
    deletionStatus = deletion;
    const characteristics = new Map([[5, legacyStatus], [6, transfer], [9, deletion]]);
    if (storageAccess) characteristics.set(0x13, status);
    if (!legacy) characteristics.set(7, stream);
    if (directoryMarker !== undefined) {
      const marker = new Control();
      marker.readValue = typeof directoryMarker === 'function' ? directoryMarker : async () => directoryMarker;
      marker.startNotifications = async () => assert.fail('The directory capability has no notifications');
      characteristics.set(0x14, marker);
    }
    await panel.connect({ async getCharacteristic(id) {
      setupLookups.push(id);
      const failure = lookupError(id);
      if (failure) throw failure;
      return characteristics.get(id);
    } }, current);
  }

  return {
    archive, archiveReads, archiveAttempts, colors, commands, connect, disconnect, digestQueries, directoryReads, directoryCursors,
    el, enqueueGatt, files,
    metadataReads, receipts, receiptCommands, receiptReads,
    markRemoved: (...key) => removalMarkers.add(removalKey(...key)),
    isMarkedRemoved: (...key) => removalMarkers.has(removalKey(...key)),
    withRemovalLock: context.audioArchive.withRemovalLock,
    isRemovalLocked: (...key) => removalLocks.has(removalKey(...key)),
    memoSelections, reads, setupLookups, statusRequests, statusSubscriptions, windows, streamTokens, streamStops, writes,
    get statusReads() { return statusReads; },
    get forcedDisconnects() { return forcedDisconnects; },
    notify(extraFlags) { status.value = snapshot(extraFlags); status.emit('characteristicvaluechanged'); },
    notifyDeletion(value) { deletionStatus.value = value; deletionStatus.emit('characteristicvaluechanged'); },
    hint(recording) { panel.setRecordingHint(recording); },
    hasStatusListener() { return status.listeners.has('characteristicvaluechanged'); },
    preview() { return previews.get(el('audio-save').href); },
  };
}

test('recording telemetry recovers a physical start and missed automatic save without sending commands', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers, autoReceive: false });
  let flags = 0;
  let transientReadError = false;
  await panel.connect({ dispatchReadEvent: true, readStatus(data) {
    if (transientReadError) {
      transientReadError = false;
      throw new Error('Could not read the recording status');
    }
    data.setUint8(1, data.getUint8(1) | flags);
    return data;
  } });
  const record = panel.el('audio-record');
  const stop = panel.el('audio-stop');
  const message = panel.el('audio-status');
  panel.hint(false);
  assert.equal(timers.pending.size, 0, 'idle telemetry should not trigger a read');

  flags = 2;
  transientReadError = true;
  panel.hint(true);
  panel.hint(true);
  assert.equal(timers.pending.size, 1, 'duplicate telemetry must share a single debounce');
  timers.fire(250);
  await until(() => [...timers.pending.values()].includes(500), 'transient read failure did not retry');
  timers.fire(500);
  await until(() => !stop.disabled, '0005 readback did not recover the physical recording');
  assert.equal(record.disabled, true);
  assert.equal(message.textContent, '正在板上录音…');
  assert.equal(timers.pending.size, 0);

  flags = 4;
  panel.hint(false);
  timers.fire(250);
  await until(() => [...timers.pending.values()].includes(500), 'saving must not end the readback');
  assert.equal(message.textContent, '正在保存录音…');
  assert.equal(record.disabled, true);
  assert.equal(stop.disabled, true);
  flags = 0;
  panel.files.set(71, recording(0xba));
  timers.fire(500);
  await until(() => panel.el('audio-clips').value === '71', 'new catalog was not loaded after automatic save');
  assert.equal(record.disabled, false);
  assert.equal(stop.disabled, true);
  assert.equal(timers.pending.size, 0);
  assert.deepEqual(panel.commands, []);
});

test('a short recording ending during a stale read still checks the catalog', async () => {
  const timers = controlledTimers();
  const stale = deferred();
  const panel = makePanel({ timers, autoReceive: false });
  let holdRead = false;
  await panel.connect({ dispatchReadEvent: true, async readStatus(data) {
    if (holdRead) {
      holdRead = false;
      await stale.promise;
      data.setUint8(1, data.getUint8(1) | 2);
    }
    return data;
  } });
  panel.hint(false);
  panel.hint(true);
  holdRead = true;
  timers.fire(250);
  await until(() => panel.statusReads === 2, 'active read never entered the queue');

  panel.files.set(72, recording(0xbb));
  panel.hint(false);
  stale.resolve();
  await panel.enqueueGatt(() => {});
  assert.equal(panel.el('audio-stop').disabled, true, 'an older read cannot reintroduce the recording');
  assert.equal(timers.pending.size, 1, 'the terminal edge still requires a fresh catalog snapshot');
  timers.fire(250);
  await until(() => panel.el('audio-clips').value === '72', 'the short recording did not enter the catalog');
  assert.equal(panel.statusReads, 3);
  assert.equal(timers.pending.size, 0);
  assert.deepEqual(panel.commands, []);
});

test('recording telemetry readback is bounded and canceled by matching notifications or disconnect', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers, autoReceive: false });
  await panel.connect();
  panel.hint(false);
  panel.hint(true);
  for (const [delay, next] of [[250, 500], [500, 1500], [1500, undefined]]) {
    assert.equal(timers.pending.size, 1);
    timers.fire(delay);
    await panel.enqueueGatt(() => {});
    await until(() => ([...timers.pending.values()][0] === next), 'deadline budget was not advanced');
  }
  panel.hint(true);
  panel.hint(true);
  assert.equal(timers.pending.size, 0, 'recurring telemetry cannot restart an exhausted readback');
  assert.equal(panel.statusReads, 4);
  panel.hint(false);
  assert.equal(timers.pending.size, 1);
  panel.notify();
  assert.equal(timers.pending.size, 0, 'a fresh matching notification should cancel the debounce');
  panel.hint(true);
  assert.equal(timers.pending.size, 1);
  panel.disconnect();
  assert.equal(timers.pending.size, 0);
  await panel.connect();
  assert.equal(timers.pending.size, 0, 'the old heartbeat may not carry into the new link');
  assert.equal(panel.statusReads, 5);
  assert.deepEqual(panel.commands, []);
});

test('recording controls recover with status reads when start and stop notifications are lost', async () => {
  const timers = controlledTimers();
  let recordingState = 0;
  let staleStartRead = true;
  let failStartRead = true;
  const panel = makePanel({ timers, onCommand: async ([, opcode]) => {
    recordingState = opcode === 9 ? 2 : 2 | 4;
  } });
  await panel.connect({ dispatchReadEvent: true, readStatus(data) {
    if (recordingState === 2) {
      if (staleStartRead) {
        staleStartRead = false;
        return data;
      }
      if (failStartRead) {
        failStartRead = false;
        throw new Error('Status read temporarily unavailable');
      }
    }
    data.setUint8(1, data.getUint8(1) | recordingState);
    if (recordingState & 4) recordingState = 0;
    return data;
  } });
  const record = panel.el('audio-record');
  const stop = panel.el('audio-stop');
  const message = panel.el('audio-status');
  panel.el('audio-seconds').valueAsNumber = 10;
  await record.emit('click');
  assert.equal(record.disabled, true);
  assert.equal(stop.disabled, true);
  await record.emit('click');
  assert.deepEqual(panel.commands, [[1, 9, 10, 0]]);

  timers.fire(150);
  await until(() => [...timers.pending.values()].includes(500), 'idle status did not queue a retry');
  assert.equal(record.disabled, true);
  assert.equal(stop.disabled, true);
  assert.match(message.textContent, /等待设备确认/);
  timers.fire(500);
  await until(() => [...timers.pending.values()].includes(1500), 'failed status read did not queue a retry');
  timers.fire(1500);
  await until(() => !stop.disabled, 'readable active status did not enable Stop');
  assert.equal(timers.pending.size, 0);
  assert.equal(message.textContent, '正在板上录音…');

  await stop.emit('click');
  timers.fire(150);
  await until(() => [...timers.pending.values()].includes(500), 'saving status did not queue a retry');
  assert.equal(message.textContent, '正在保存录音…');
  assert.equal(record.disabled, true);
  assert.equal(stop.disabled, true);
  timers.fire(500);
  await until(() => !record.disabled, 'readable idle status did not enable Record');
  assert.equal(stop.disabled, true);
  assert.equal(timers.pending.size, 0);
  assert.deepEqual(panel.commands, [[1, 9, 10, 0], [1, 13]]);
});

test('a real recording notification wins over an in-flight stale read event', async () => {
  const timers = controlledTimers();
  const read = deferred();
  let holdStatus = false;
  const panel = makePanel({ timers });
  await panel.connect({ dispatchReadEvent: true, async readStatus(data) {
    if (holdStatus) await read.promise;
    return data;
  } });
  const record = panel.el('audio-record');
  const stop = panel.el('audio-stop');
  const message = panel.el('audio-status');
  panel.el('audio-seconds').valueAsNumber = 10;
  await record.emit('click');
  holdStatus = true;
  timers.fire(150);
  await until(() => panel.statusReads === 2, 'recording status read did not start');
  panel.notify(2);
  read.resolve();
  await until(() => !stop.disabled, 'new notification did not take precedence over stale idle read');
  assert.equal(record.disabled, true);
  assert.equal(message.textContent, '正在板上录音…');
  assert.equal(timers.pending.size, 0);
});

test('an overdue recording read can still reunite controls with the same device when no newer command was sent', async () => {
  const timers = controlledTimers();
  const read = deferred();
  let holdStatus = false;
  const panel = makePanel({ timers });
  await panel.connect({ dispatchReadEvent: true, async readStatus(data) {
    if (holdStatus) {
      await read.promise;
      data.setUint8(1, data.getUint8(1) | 2);
    }
    return data;
  } });
  const record = panel.el('audio-record');
  const stop = panel.el('audio-stop');
  const message = panel.el('audio-status');
  panel.el('audio-seconds').valueAsNumber = 10;
  await record.emit('click');
  holdStatus = true;
  timers.fire(150);
  await until(() => panel.statusReads === 2, 'recording status read did not start');
  timers.fire(2500);
  assert.equal(record.disabled, false);
  assert.equal(stop.disabled, true);
  assert.match(message.textContent, /未确认开始录音/);
  read.resolve();
  await panel.enqueueGatt(() => {});
  assert.equal(record.disabled, true);
  assert.equal(stop.disabled, false);
  assert.equal(message.textContent, '正在板上录音…');
  assert.equal(timers.pending.size, 0);
  assert.deepEqual(panel.commands, [[1, 9, 10, 0]]);
});

test('stop works during an older download and an old write cannot affect the next recording', async () => {
  const archiveGate = deferred();
  const stopAck = deferred();
  const timers = controlledTimers();
  const panel = makePanel({ timers, saveToArchive: (entry) => entry.id === 1 ? archiveGate.promise : undefined,
    onCommand: async ([, opcode]) => { if (opcode === 13) await stopAck.promise; } });
  const first = recording(0x31);
  const second = recording(0x63);
  panel.files.set(1, first);
  await panel.connect();
  await until(() => panel.writes.some(([event]) => event === 'ARCHIVE START'), 'older clip did not reach storage');

  const stop = panel.el('audio-stop');
  const record = panel.el('audio-record');
  const status = panel.el('audio-status');
  panel.notify(2);
  assert.equal(stop.disabled, false, 'old clip storage blocked stop for the active recording');
  const oldStop = stop.emit('click');
  await until(() => panel.commands.length === 1, 'the stop command did not reach the device');
  panel.notify(2);
  assert.equal(stop.disabled, true);
  await stop.emit('click');
  assert.deepEqual(panel.commands, [[1, 13]]);

  panel.notify(2 | 4);
  panel.notify();
  assert.equal(record.disabled, true, 'finishing the stop released the older transfer lock');
  panel.notify(2);
  assert.equal(stop.disabled, false);
  stopAck.resolve();
  await oldStop;
  assert.equal(status.textContent, '正在板上录音…');
  assert.equal(stop.disabled, false);
  assert.equal(timers.pending.size, 0);

  await stop.emit('click');
  panel.notify(2);
  assert.equal(stop.disabled, true);
  await stop.emit('click');
  assert.deepEqual(panel.commands, [[1, 13], [1, 13]]);
  timers.fire(2500);
  assert.equal(stop.disabled, false);
  assert.match(status.textContent, /未确认停止录音/);
  await stop.emit('click');
  assert.equal(stop.disabled, true);
  assert.deepEqual(panel.commands, [[1, 13], [1, 13], [1, 13]]);
  panel.notify(2 | 4);
  assert.equal(stop.disabled, true);
  assert.ok([...timers.pending.values()].includes(2500), 'saving lost its status confirmation window');

  panel.files.set(2, second);
  panel.notify();
  assert.equal(timers.pending.size, 0);
  assert.equal(record.disabled, true, 'the old download must own the lock until it actually finishes');
  archiveGate.resolve();
  await until(() => panel.receipts.has(1) && panel.receipts.has(2), 'both clips did not archive and acknowledge');
  for (const [id, original] of [[1, first], [2, second]]) {
    assert.deepEqual(Buffer.from(await panel.archive.find((entry) => entry.id === id).blob.arrayBuffer()), original);
  }
  panel.el('audio-seconds').valueAsNumber = 10;
  await until(() => !record.disabled, 'ordinary recording controls did not recover');
  await record.emit('click');
  panel.notify(2);
  await stop.emit('click');
  panel.notify();
  assert.deepEqual(panel.commands.slice(-2), [[1, 9, 10, 0], [1, 13]]);
  assert.equal(timers.pending.size, 0);
});

test('a queued stop is discarded if device status ends that recording before the write', async () => {
  const panel = makePanel({ timers: controlledTimers() });
  await panel.connect();
  const gatt = deferred();
  const heldOperation = panel.enqueueGatt(() => gatt.promise);
  panel.notify(2);
  const stop = panel.el('audio-stop');
  const oldStop = stop.emit('click');
  panel.notify(2 | 4);
  panel.notify();
  panel.notify(2);
  gatt.resolve();
  await Promise.all([heldOperation, oldStop]);
  assert.deepEqual(panel.commands, []);
  assert.equal(stop.disabled, false);
  await stop.emit('click');
  assert.deepEqual(panel.commands, [[1, 13]]);
  panel.disconnect();
});

test('recovers the save result when a physical stop preempts a queued web stop', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  await panel.connect({ dispatchReadEvent: true });
  const gatt = deferred();
  const heldOperation = panel.enqueueGatt(() => gatt.promise);
  panel.notify(2);
  const record = panel.el('audio-record');
  const stop = panel.el('audio-stop');
  const waiting = stop.emit('click');
  panel.notify(2 | 4);
  assert.equal(panel.el('audio-status').textContent, '正在保存录音…');
  gatt.resolve();
  await Promise.all([heldOperation, waiting]);
  assert.deepEqual(panel.commands, []);
  assert.equal(record.disabled, true);
  assert.ok([...timers.pending.values()].includes(150), 'saving stopped status recovery');
  timers.fire(150);
  await until(() => !record.disabled, 'readback did not recover the missing final notification');
  assert.deepEqual(panel.commands, []);
  assert.equal(stop.disabled, true);
  assert.equal(timers.pending.size, 0);
});

test('a newer saved recording cancels a queued stop when the intermediate status was missed', async () => {
  const panel = makePanel({ timers: controlledTimers() });
  await panel.connect();
  const gatt = deferred();
  const heldOperation = panel.enqueueGatt(() => gatt.promise);
  panel.notify(2);
  const stop = panel.el('audio-stop');
  const oldStop = stop.emit('click');
  panel.files.set(1, recording(0x31));
  panel.notify(2);
  gatt.resolve();
  await Promise.all([heldOperation, oldStop]);
  assert.deepEqual(panel.commands, []);
  assert.equal(stop.disabled, false);
  await stop.emit('click');
  assert.deepEqual(panel.commands, [[1, 13]]);
  panel.disconnect();
});

test('a transient directory read recovers on the same link without another status notification', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  panel.files.set(7, recording(0x44));
  await panel.connect({ directoryUnavailable: (_, attempt) => attempt === 1 });
  const status = panel.el('audio-directory-status');
  await until(() => !status.hidden && timers.pending.size === 1, 'first directory failure did not schedule recovery');
  assert.match(status.textContent, /正在重试/);
  assert.equal(panel.el('audio-download').disabled, true);
  assert.deepEqual(panel.directoryReads, [0]);
  timers.fire(500);
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 7), 'directory retry did not resume receive');
  assert.deepEqual(panel.directoryReads, [0, 0]);
  assert.ok(status.hidden);
  assert.ok(panel.el('audio-directory-retry').hidden);
});

test('bounded directory retries retain an old list and manual refresh resumes the queue', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  let unavailable = false;
  panel.files.set(7, recording(0x44));
  await panel.connect({ directoryUnavailable: () => unavailable });
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 7), 'initial directory was not received');
  unavailable = true;
  panel.files.set(8, recording(0x54));
  panel.notify();
  await until(() => [...timers.pending.values()].includes(500), 'first directory retry did not queue');
  const clips = panel.el('audio-clips');
  const status = panel.el('audio-directory-status');
  const reload = panel.el('audio-directory-retry');
  assert.deepEqual(clips.options.map(({ value }) => value), ['7']);
  assert.ok(clips.disabled && panel.el('audio-download').disabled);
  assert.match(status.textContent, /已保留上次列表/);
  panel.notify();
  assert.equal(panel.directoryReads.length, 2);
  timers.fire(500);
  await until(() => [...timers.pending.values()].includes(1500), 'second directory retry did not queue');
  timers.fire(1500);
  await until(() => !reload.disabled, 'failed directory did not offer manual refresh');
  assert.match(status.textContent, /可以重试读取/);
  panel.notify();
  await wait(20);
  assert.equal(panel.directoryReads.length, 4);
  assert.equal(timers.pending.size, 0);
  assert.equal(panel.archive.length, 1);

  unavailable = false;
  reload.emit('click');
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 8), 'manual refresh did not continue receive');
  assert.deepEqual(clips.options.map(({ value }) => value), ['8', '7']);
  assert.ok(status.hidden && reload.hidden);
});

test('a delayed directory retry cannot act after the BLE link is disconnected', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  panel.files.set(2, recording(0x55));
  await panel.connect({ directoryUnavailable: () => true });
  await until(() => timers.pending.size === 1, 'directory retry did not queue');
  const [oldCallback] = timers.pending.keys();
  panel.disconnect();
  assert.equal(timers.pending.size, 0);
  oldCallback();
  assert.deepEqual(panel.directoryReads, [0]);
  await panel.connect();
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 2), 'new connection did not recover');
});

test('the cursor directory stays complete when the board enumerates files in a different order on each page', async () => {
  const panel = makePanel({ autoReceive: false });
  const ids = Array.from({ length: 130 }, (_, index) => 2 + 3 * index);
  const content = Buffer.of(1);
  for (const id of ids) panel.files.set(id, content);
  await panel.connect({
    directoryMarker: view(Uint8Array.of(1)),
    directoryPage(entries) {
      const reversed = [...panel.files].reverse();
      panel.files.clear();
      for (const [id, file] of reversed) panel.files.set(id, file);
      return entries;
    },
  });
  const clips = panel.el('audio-clips');
  await until(() => clips.options.length === ids.length, 'cursor pages did not publish the complete directory');
  assert.deepEqual(clips.options.map(({ value }) => Number(value)), ids.toReversed());
  assert.deepEqual(panel.directoryCursors, [0, ids[63], ids[127]]);
  assert.deepEqual(panel.directoryReads, []);
  assert.deepEqual(panel.statusSubscriptions, [5]);
});

test('the cursor directory probes beyond a full page unless the last ID is the maximum', async (t) => {
  for (const lastId of [64, 0xffffffff]) {
    await t.test(String(lastId), async () => {
      const panel = makePanel({ autoReceive: false });
      const content = Buffer.of(1);
      for (let id = 1; id < 64; id++) panel.files.set(id, content);
      panel.files.set(lastId, content);
      await panel.connect({ directoryMarker: view(Uint8Array.of(1)) });
      const clips = panel.el('audio-clips');
      await until(() => clips.options.length === 64, 'full cursor page did not publish');
      assert.equal(clips.value, String(lastId));
      assert.deepEqual(panel.directoryCursors, lastId === 64 ? [0, 64] : [0]);
    });
  }
});

test('bad cursor pages are never published or silently retried with offsets', async (t) => {
  const cases = [
    ['repeated', (page, first) => first, /游标递增/],
    ['truncated tail', () => [], /状态不一致/],
    ['malformed frame', () => new DataView(new ArrayBuffer(9)), /长度有误/],
    ['wrong latest ID', ([entry]) => [[entry[0] + 1, entry[1]]], /状态不一致/],
    ['invalid file length', ([entry]) => [[entry[0], Buffer.alloc(0)]], /编号或长度有误/],
  ];
  for (const [name, invalidPage, expectedError] of cases) {
    await t.test(name, async () => {
      const timers = controlledTimers();
      const panel = makePanel({ timers, autoReceive: false });
      const content = Buffer.of(1);
      for (let id = 1; id <= 65; id++) panel.files.set(id, content);
      let valid = false;
      let first;
      await panel.connect({
        directoryMarker: view(Uint8Array.of(1)),
        directoryPage(entries, after) {
          if (!after) first = entries;
          return valid || !after ? entries : invalidPage(entries, first);
        },
      });
      const clips = panel.el('audio-clips');
      await until(() => [...timers.pending.values()].includes(500), 'bad catalog did not schedule a retry');
      assert.match(panel.el('audio-directory-status').textContent, expectedError);
      assert.equal(clips.value, '');
      assert.deepEqual(panel.directoryCursors, [0, 64]);

      valid = true;
      timers.fire(500);
      await until(() => clips.options.length === 65, 'valid catalog was not published after retry');
      assert.deepEqual(panel.directoryCursors, [0, 64, 0, 64]);
      assert.deepEqual(panel.directoryReads, []);
    });
  }
});

test('a catalog status change during a cursor read restarts the directory at zero', async () => {
  const panel = makePanel({ autoReceive: false });
  const content = Buffer.of(1);
  for (let id = 1; id <= 65; id++) panel.files.set(id, content);
  const pendingPage = deferred();
  await panel.connect({
    directoryMarker: view(Uint8Array.of(1)),
    async directoryPage(entries, after) {
      if (after === 64) await pendingPage.promise;
      return entries;
    },
  });
  await until(() => panel.directoryCursors.length === 2, 'the second cursor page was not requested');
  panel.files.delete(1);
  panel.files.set(66, content);
  panel.notify();
  pendingPage.resolve();
  const clips = panel.el('audio-clips');
  await until(() => clips.value === '66', 'refreshed catalog was not published');
  assert.deepEqual(clips.options.map(({ value }) => Number(value)), Array.from({ length: 65 }, (_, index) => 66 - index));
  assert.deepEqual(panel.directoryCursors, [0, 64, 0, 65]);
});

function boardLockFixture() {
  const tails = new Map();
  return {
    tab() {
      const requests = [];
      return {
        requests,
        request(name, { signal }, operation) {
          const result = Promise.withResolvers();
          const abort = () => result.reject(signal.reason);
          if (signal?.aborted) abort();
          else signal?.addEventListener('abort', abort, { once: true });
          const entered = (tails.get(name) ?? Promise.resolve()).then(async () => {
            if (signal?.aborted) return;
            signal?.removeEventListener('abort', abort);
            try { result.resolve(await operation({ name })); }
            catch (error) { result.reject(error); }
          });
          tails.set(name, entered);
          void entered.then(() => {
            if (tails.get(name) === entered) tails.delete(name);
          });
          requests.push({ name, result: result.promise, signal });
          return result.promise;
        },
      };
    },
  };
}

function chooseBoardRecording(panel, id) {
  const clips = panel.el('audio-clips');
  clips.value = String(id);
  clips.emit('change');
}

test('two tabs archive the matching metadata when the board has only one 0006 response slot', async (t) => {
  const boardLocks = boardLockFixture();
  const first = makePanel({ autoReceive: false, recordingColors: true, locks: boardLocks.tab() });
  const otherLocks = boardLocks.tab();
  const other = makePanel({ autoReceive: false, recordingColors: true, locks: otherLocks });
  const transferMailbox = {};
  const release = deferred();
  let firstWriteHeld = false;
  let hold = false;
  let otherWrites = 0;
  t.after(() => { release.resolve(); first.disconnect(); other.disconnect(); });
  const audio = recording(0x71);
  const infoHasColor = (panel, color) => !panel.el('audio-clip-info').hidden &&
    panel.el('audio-clip-info').textContent.includes(color);
  const options = { deviceId: 'metadata-shared-board', legacy: true, transferMailbox, clipDigest: clipDigestResponse,
    readStatus(value) { value.setUint8(1, value.getUint8(1) & ~16); return value; } };
  for (const panel of [first, other]) {
    panel.files.set(7, audio);
    panel.files.set(8, recording(0x72));
    panel.colors.set(7, [0x11, 0x22, 0x33]);
    panel.colors.set(8, [0xa1, 0xb2, 0xc3]);
  }
  await first.connect({ ...options, afterTransferWrite(request) {
    if (!hold || request.getUint8(0) !== 6 || request.getUint32(1, true) !== 7) return;
    firstWriteHeld = true;
    return release.promise;
  } });
  await until(() => infoHasColor(first, '#A1B2C3'), 'the first tab did not load its initial metadata');
  await other.connect({ ...options, afterTransferWrite() { otherWrites++; } });
  await until(() => infoHasColor(other, '#A1B2C3'), 'the other tab did not load its initial metadata');
  chooseBoardRecording(other, 7);
  await until(() => infoHasColor(other, '#112233'), 'the other tab did not select clip 7');

  hold = true;
  chooseBoardRecording(first, 7);
  await until(() => firstWriteHeld, 'the first tab did not write its request');
  const priorRequests = otherLocks.requests.length;
  const priorWrites = otherWrites;
  chooseBoardRecording(other, 8);
  await until(() => otherLocks.requests.length > priorRequests || otherWrites > priorWrites,
    'the other tab did not attempt a competing request');
  release.resolve();
  await until(() => !first.el('audio-clip-info').hidden && infoHasColor(other, '#A1B2C3'), 'the clients did not read their replies');
  await first.el('audio-download').emit('click');
  assert.equal(first.archive[0]?.id, 7);
  assert.deepEqual(Buffer.from(await first.archive[0].blob.arrayBuffer()), audio);
  assert.equal(first.archive[0].emotionColor, '112233', 'clip 7 must never be archived with the other clip’s valid color reply');
  assert.ok(infoHasColor(first, '#112233'));
});

test('disconnecting a tab while it waits for the board reply lock never writes its queued request', async (t) => {
  const boardLocks = boardLockFixture();
  const first = makePanel({ autoReceive: false, recordingColors: true, locks: boardLocks.tab() });
  const otherLocks = boardLocks.tab();
  const other = makePanel({ autoReceive: false, recordingColors: true, locks: otherLocks });
  const transferMailbox = {};
  const release = deferred();
  const holding = deferred();
  const options = { deviceId: 'canceled-shared-audio', transferMailbox, legacy: true };
  let staleWrites = 0;
  t.after(() => { release.resolve(); first.disconnect(); other.disconnect(); });
  for (const panel of [first, other]) {
    panel.files.set(7, recording(0x73));
    panel.files.set(8, recording(0x74));
  }
  await first.connect({ ...options, afterTransferWrite(request) {
    if (request.getUint8(0) === 6 && request.getUint32(1, true) === 7) {
      holding.resolve();
      return release.promise;
    }
  } });
  await until(() => first.metadataReads.length === 1 && first.receiptReads.length === 1, 'the first tab is not ready');
  await other.connect({ ...options, afterTransferWrite(request) {
    if (request.getUint8(0) === 6 && request.getUint32(1, true) === 7) staleWrites++;
  } });
  await until(() => other.metadataReads.length === 1 && other.receiptReads.length === 1, 'the other tab is not ready');
  chooseBoardRecording(first, 7);
  await holding.promise;

  const priorRequests = otherLocks.requests.length;
  chooseBoardRecording(other, 7);
  await until(() => otherLocks.requests.length > priorRequests || staleWrites > 0, 'the next request did not enter the lock queue');
  assert.equal(staleWrites, 0);
  const waiting = otherLocks.requests.at(-1);
  const canceled = assert.rejects(waiting.result, /蓝牙连接已断开/);
  other.disconnect();
  await canceled;
  assert.equal(waiting.signal.aborted, true);
  release.resolve();
  await until(() => first.metadataReads.length === 2 && first.receiptReads.length === 2, 'the active tab did not finish');
  assert.equal(staleWrites, 0, 'the canceled request must remain absent after the lock is released');
});

test('same-board tabs wait for a complete streaming window and use different notification tokens', async (t) => {
  for (const holdWrite of [false, true]) {
    await t.test(holdWrite ? 'write response after failed notifications' : 'window notifications after a successful write', async (t) => {
      const boardLocks = boardLockFixture();
      const browserStorage = new Map();
      const firstLocks = boardLocks.tab();
      const otherLocks = boardLocks.tab();
      const first = makePanel({ autoReceive: false, browserStorage, locks: firstLocks });
      const other = makePanel({ autoReceive: false, browserStorage, locks: otherLocks });
      let firstWindow = true;
      let skipChunk = false;
      let releaseWindow;
      t.after(() => { releaseWindow?.(); first.disconnect(); other.disconnect(); });
      const deviceId = 'shared-stream-board';
      const audio7 = recording(0x75);
      const audio8 = recording(0x76);
      for (const panel of [first, other]) {
        panel.files.set(7, audio7);
        panel.files.set(8, audio8);
      }
      await first.connect({ deviceId, clipDigest: clipDigestResponse, missingStreamChunk: () => skipChunk,
        sendStreamWindow(_id, _offset, emitChunks) {
          if (!firstWindow) return emitChunks();
          firstWindow = false;
          if (!holdWrite) {
            releaseWindow = emitChunks;
            return;
          }
          skipChunk = true;
          emitChunks();
          skipChunk = false;
          const write = deferred();
          releaseWindow = write.resolve;
          return write.promise;
        },
      });
      await other.connect({ deviceId, clipDigest: clipDigestResponse });
      await until(() => !first.el('audio-download').disabled && !other.el('audio-download').disabled,
        'the boards did not finish loading');
      chooseBoardRecording(first, 7);
      const firstDownload = first.el('audio-download').emit('click');
      await until(() => releaseWindow, 'the first window was not requested');
      const streamLock = firstLocks.requests.at(-1)?.name;
      const previous = otherLocks.requests.length;
      const otherDownload = other.el('audio-download').emit('click');
      await until(() => otherLocks.requests.slice(previous).some(({ name }) => name === streamLock) || other.windows.length,
        'the other tab did not reach its streaming request');
      // Waiting for notifications must leave the first tab's GATT queue available.
      if (!holdWrite) await first.enqueueGatt(async () => {});
      const prematureWindows = other.windows.slice();
      releaseWindow();
      releaseWindow = undefined;
      await Promise.all([firstDownload, otherDownload]);
      assert.deepEqual(prematureWindows, [], 'the next client must wait for notifications and the native write to settle');
      assert.equal(first.windows.filter(([, offset]) => offset === 0).length, holdWrite ? 2 : 1);
      const tokens = [...first.streamTokens, ...other.streamTokens];
      assert.equal(new Set(tokens).size, tokens.length, 'tokens are distinct across both clients on the same device');
      assert.deepEqual(Buffer.from(await first.archive[0].blob.arrayBuffer()), audio7);
      assert.deepEqual(Buffer.from(await other.archive[0].blob.arrayBuffer()), audio8);
    });
  }
});

test('an unrecognized cursor marker keeps offset pagination and rejects a repeated legacy ID', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers, autoReceive: false });
  const content = Buffer.of(1);
  for (let id = 1; id <= 65; id++) panel.files.set(id, content);
  let valid = false;
  await panel.connect({
    directoryMarker: view(Uint8Array.of(2)),
    directoryPage: (entries, offset) => valid || !offset ? entries : [[64, content]],
  });
  const clips = panel.el('audio-clips');
  await until(() => [...timers.pending.values()].includes(500), 'invalid legacy catalog did not retry');
  assert.match(panel.el('audio-directory-status').textContent, /重复编号/);
  assert.equal(clips.value, '');
  valid = true;
  timers.fire(500);
  await until(() => clips.options.length === 65, 'valid legacy catalog was not published');
  assert.deepEqual(panel.directoryReads, [0, 64, 0, 64]);
  assert.deepEqual(panel.directoryCursors, []);
});

test('an unavailable stream subscription falls back to queued block reads', async () => {
  const panel = makePanel();
  panel.files.set(1, recording(0x11));
  await panel.connect({ failStreamSubscription: true });
  await until(() => panel.writes.some(([kind]) => kind === 'ACK'), 'legacy reads did not complete');
  assert.equal(panel.windows.length, 0);
  assert.ok(panel.reads.length > 1);
});

test('a streaming window starts its deadline at the GATT write and accepts chunks before the ACK', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers, autoReceive: false });
  const file = recording(0x29);
  const queueHead = deferred();
  const queueStarted = deferred();
  const notifications = deferred();
  const notificationsSent = deferred();
  const acknowledgment = deferred();
  panel.files.set(7, file);
  await panel.connect({
    clipDigest(id, content) {
      void panel.enqueueGatt(async () => {
        queueStarted.resolve();
        await queueHead.promise;
      });
      return clipDigestResponse(id, content);
    },
    async sendStreamWindow(_id, offset, emitChunks) {
      if (!offset) await notifications.promise;
      emitChunks();
      if (!offset) {
        notificationsSent.resolve();
        await acknowledgment.promise;
      }
    },
  });
  await until(() => !panel.el('audio-download').disabled, 'download did not become available');
  const download = panel.el('audio-download').emit('click');
  await queueStarted.promise;
  await wait(0);
  assert.deepEqual(panel.windows, []);
  assert.ok(![...timers.pending.values()].includes(8000), 'time in the queue cannot use the window budget');
  queueHead.resolve();
  await until(() => panel.windows.length === 1, 'window write did not reach the head of the queue');
  assert.ok([...timers.pending.values()].includes(8000), 'deadline starts before the native write');
  notifications.resolve();
  await notificationsSent.promise;
  assert.deepEqual(panel.windows, [[7, 0]], 'ACK is still required before the next window');
  acknowledgment.resolve();
  await download;
  assert.deepEqual(panel.windows, [[7, 0], [7, 4096], [7, 8192]]);
  assert.deepEqual(panel.reads, []);
  assert.equal(panel.streamStops.length, 0);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), file);
});

test('a live streaming window with no packets still times out and falls back at its last complete offset', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  const file = recording(0x2a);
  panel.files.set(7, file);
  await panel.connect({ sendStreamWindow(_id, offset, emitChunks) { if (!offset) emitChunks(); } });
  for (let attempt = 0; attempt < 3; ++attempt) {
    await until(() => panel.windows.length === 2 + attempt, 'next streaming attempt did not start');
    timers.fire(8000);
  }
  await until(() => panel.receipts.has(7), 'block fallback did not complete the recording');
  assert.deepEqual(panel.windows, [[7, 0], [7, 4096], [7, 4096], [7, 4096]]);
  assert.deepEqual(panel.reads[0], [7, 4096]);
  assert.equal(panel.streamStops.length, 1);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), file);
});

test('failed streaming windows fall back from their complete prefix and retry stream on a new link', async () => {
  const checkpoints = checkpointFixture();
  const panel = makePanel({ checkpoints });
  const first = recording(0x21);
  const second = recording(0x22);
  panel.files.set(7, first);
  await panel.connect({ missingStreamChunk: (id, offset) => id === 7 && offset === 4096, failStreamStop: true });
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 7), 'block fallback did not finish');
  assert.deepEqual(panel.windows, [[7, 0], [7, 4096], [7, 4096], [7, 4096]]);
  assert.equal(panel.streamStops.length, 1);
  assert.deepEqual(panel.reads[0], [7, 4096]);
  assert.deepEqual(checkpoints.attempts.slice(0, 1).map(({ offset, length }) => [offset, length]), [[0, 4096]]);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), first);

  panel.files.set(8, second);
  panel.notify();
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 8), 'same link did not continue over block reads');
  assert.equal(panel.windows.length, 4);
  assert.equal(panel.streamStops.length, 1);
  assert.deepEqual(panel.reads.find(([id]) => id === 8), [8, 0]);
  assert.deepEqual(Buffer.from(await panel.archive.find(({ id }) => id === 8).blob.arrayBuffer()), second);

  panel.disconnect();
  panel.files.set(9, recording(0x23));
  await panel.connect();
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 9), 'new link did not restart streaming');
  assert.deepEqual(panel.windows.slice(4), [[9, 0], [9, 4096], [9, 8192]]);
});

test('a newer recording status notification takes precedence over the initial read', async () => {
  const panel = makePanel();
  panel.files.set(2, recording(0x22));
  await panel.connect({ raceInitialStatus: true, dispatchReadEvent: true });
  await until(() => panel.writes.some(([kind]) => kind === 'ACK'), 'stale recording status blocked auto receive');
});

test('reconnect retries both required audio characteristics and archives the recording once', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  await panel.connect();
  assert.equal(panel.el('audio-record').disabled, false);
  panel.disconnect();

  const initialLookups = panel.setupLookups.length;
  const original = recording(0x74);
  panel.files.set(7, original);
  const transient = new Set([5, 6]);
  const connecting = panel.connect({ lookupError: (id) => transient.delete(id)
    ? new DOMException('Audio characteristic temporarily unavailable', 'NetworkError') : undefined });
  await until(() => timers.pending.size === 1, '0005 retry did not queue');
  assert.equal(panel.el('audio-record').disabled, true);
  assert.deepEqual(panel.setupLookups.slice(initialLookups), [0x13, 5]);
  timers.fire(500);
  await until(() => timers.pending.size === 1, '0006 retry did not queue');
  assert.deepEqual(panel.setupLookups.slice(initialLookups), [0x13, 5, 5, 6]);
  timers.fire(500);
  await connecting;
  await until(() => panel.receipts.has(7), 'the restored audio link did not acknowledge the recording');
  assert.deepEqual(panel.setupLookups.slice(initialLookups), [0x13, 5, 5, 6, 6, 7, 9, 0x14]);
  assert.deepEqual(panel.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), original);
  assert.equal(panel.el('audio-record').disabled, false);
});

test('audio setup retries a failed status read and rejects a malformed frame before becoming ready', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  let reads = 0;
  const connecting = panel.connect({ readStatus(value) {
    ++reads;
    if (reads === 1) throw new DOMException('Status temporarily unavailable', 'NetworkError');
    return reads === 2 ? new DataView(new ArrayBuffer(1)) : value;
  } });
  await until(() => timers.pending.size === 1, 'failed status read did not queue recovery');
  timers.fire(500);
  await until(() => timers.pending.size === 1, 'malformed status did not queue recovery');
  assert.equal(panel.el('audio-record').disabled, true);
  timers.fire(1500);
  await connecting;
  assert.equal(panel.statusReads, 3);
  assert.equal(panel.el('audio-record').disabled, false);
  assert.equal(timers.pending.size, 0);
});

test('optional lookup failures keep block downloads and leave board deletion disabled', async () => {
  const panel = makePanel();
  const original = recording(0x68);
  panel.files.set(4, original);
  await panel.connect({ lookupError: (id) => [7, 9].includes(id)
    ? new DOMException('Optional audio characteristic temporarily unavailable', 'NetworkError') : undefined });
  await until(() => panel.receipts.has(4), 'optional controls prevented a block download');
  assert.deepEqual(panel.setupLookups, [0x13, 5, 6, 7, 9, 0x14]);
  assert.deepEqual(panel.statusSubscriptions, [5], 'legacy status is the only subscription when 0013 is absent');
  assert.deepEqual(panel.windows, []);
  assert.deepEqual(panel.reads[0], [4, 0]);
  assert.deepEqual(panel.writes, [['ARCHIVE START', 4], ['ARCHIVE COMMIT', 4], ['ACK', 4]]);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), original);
  assert.equal(panel.el('audio-delete').hidden, true);
  assert.equal(panel.el('audio-record').disabled, false);
});

test('a valid status notification during setup supersedes a failed pending read', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  const read = Promise.withResolvers();
  const connecting = panel.connect({ readStatus: () => read.promise });
  await until(() => panel.statusReads === 1, 'waiting for the first status read');
  panel.notify();
  read.reject(new DOMException('Status read interrupted', 'NetworkError'));
  await connecting;
  assert.equal(panel.el('audio-record').disabled, false);
  assert.equal(timers.pending.size, 0);
});

test('explicitly missing audio stays hidden and an old lookup cannot outlive its link', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  await panel.connect({ lookupError: () => new DOMException('Audio transfer absent', 'NotFoundError') });
  assert.deepEqual(panel.setupLookups, [0x13, 5]);
  assert.equal(panel.el('audio-storage').hidden, true);
  assert.equal(timers.pending.size, 0);
  panel.disconnect();

  const stale = panel.connect({ lookupError: () => new DOMException('Audio lookup interrupted', 'NetworkError') });
  await until(() => timers.pending.size === 1, 'old lookup did not queue recovery');
  panel.disconnect();
  await stale;
  assert.deepEqual(panel.setupLookups, [0x13, 5, 0x13]);
  assert.equal(timers.pending.size, 0);
  await panel.connect();
  assert.deepEqual(panel.setupLookups, [0x13, 5, 0x13, 0x13, 5, 6, 7, 9, 0x14]);
  assert.equal(panel.el('audio-record').disabled, false);
});

test('atomic audio status is the only provider and lets a read-only clip download before a deferred receipt', async () => {
  let mode = 1;
  const panel = makePanel({ autoReceive: false, storageAccess: () => ({ mode }) });
  const content = recording(0x29);
  panel.files.set(7, content);
  await panel.connect({ clipDigest: clipDigestResponse });
  const download = panel.el('audio-download');
  await until(() => download.disabled === false, 'the read-only directory became available');
  assert.deepEqual(panel.setupLookups, [0x13, 6, 7, 9, 0x14]);
  assert.deepEqual(panel.statusRequests, [0x13]);
  assert.deepEqual(panel.statusSubscriptions, [0x13]);
  assert.match(panel.el('audio-status').textContent, /录音区只读，可下载已有录音/);
  assert.equal(panel.el('audio-seconds').disabled, true);
  assert.equal(panel.el('audio-record').disabled, true);

  await download.emit('click');
  assert.equal(download.textContent, '检查录音区写入状态');
  assert.deepEqual(panel.receiptCommands, []);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), content);
  const windows = panel.windows.slice();
  mode = 0;
  panel.notify();
  panel.notify();
  await until(() => panel.receipts.has(7) && !download.disabled, 'writes resumed and the deferred receipt was sent');
  assert.equal(panel.el('audio-record').disabled, false);
  assert.deepEqual(panel.receiptCommands, [7]);
  assert.deepEqual(panel.windows, windows, 'receipt recovery does not download the recording again');
});

test('an unverified 0013 falls back to a readable snapshot without subscribing to or trusting 0005 for writes', async () => {
  const timers = controlledTimers();
  let mode = 7;
  let directoryUnavailable = true;
  const panel = makePanel({ timers, autoReceive: false, storageAccess: () => ({ mode }) });
  panel.files.set(7, recording(0x2a));
  const connecting = panel.connect({ directoryUnavailable: () => directoryUnavailable });
  for (const delay of [500, 1500]) {
    await until(() => timers.pending.size === 1, 'invalid 0013 did not schedule an initial retry');
    timers.fire(delay);
  }
  await connecting;
  for (const delay of [500, 1500]) {
    await until(() => [...timers.pending.values()].includes(delay), 'the readable directory did not retry');
    timers.fire(delay);
  }
  const retry = panel.el('audio-directory-retry');
  await until(() => !retry.disabled, 'the directory should offer a manual retry');
  directoryUnavailable = false;
  retry.emit('click');
  const download = panel.el('audio-download');
  await until(() => download.disabled === false, 'the legacy catalog did not become available');
  assert.deepEqual(panel.statusRequests, [0x13, 0x13, 0x13, 5, 0x13, 5]);
  assert.deepEqual(panel.statusSubscriptions, [0x13]);
  assert.match(panel.el('audio-status').textContent, /无法核对录音区写入状态/);
  assert.equal(panel.el('audio-record').disabled, true);
  await download.emit('click');
  assert.deepEqual(panel.receiptCommands, []);
  assert.equal(panel.archive.length, 1);

  mode = 0;
  panel.notify();
  await until(() => panel.receipts.has(7) && !download.disabled, 'valid 0013 did not permit the pending receipt');
  assert.deepEqual(panel.receiptCommands, [7]);
  assert.equal(panel.el('audio-record').disabled, false);
});

test('storage recovery only permits approved cleanup below the exclusive reclaim cutoff', async () => {
  let access = { mode: 2, reclaimBefore: 7 };
  let busy = false;
  const panel = makePanel({ autoReceive: false, storageAccess: () => access, usbCapture: () => busy });
  for (const id of [6, 7, 8]) {
    panel.files.set(id, recording(id));
    panel.receipts.add(id);
  }
  await panel.connect();
  const clips = panel.el('audio-clips');
  const download = panel.el('audio-download');
  const remove = panel.el('audio-delete');
  await until(() => !download.disabled, 'the reclaim-only catalog became available');
  assert.equal(remove.disabled, true, 'a board receipt alone does not establish a local copy');
  for (const id of [8, 7, 6]) {
    clips.value = String(id);
    clips.emit('change');
    await download.emit('click');
    assert.equal(remove.disabled, id >= 7);
  }
  assert.equal(panel.archive.length, 3);
  assert.deepEqual(panel.receiptCommands, [], 'prior receipts are not written again');

  busy = true;
  panel.notify();
  assert.equal(remove.disabled, true, 'USB capture also blocks the eligible reclamation');
  busy = false;
  for (const mode of [1, 3, 4, 6]) {
    access = { mode };
    panel.notify();
    assert.equal(panel.el('audio-record').disabled, true);
    assert.equal(remove.disabled, true);
  }
  access = { mode: 5 };
  panel.notify();
  assert.equal(panel.el('audio-record').disabled, true);
  assert.equal(remove.disabled, false, 'exhausted IDs do not prevent ordinary approved cleanup');
});

test('sequence protection and exhausted IDs still permit verified delivery receipts', async (t) => {
  for (const mode of [4, 5]) {
    await t.test(`mode ${mode}`, async () => {
      const panel = makePanel({ autoReceive: false, storageAccess: () => ({ mode }) });
      panel.files.set(7, recording(0x2b));
      await panel.connect();
      const download = panel.el('audio-download');
      await until(() => !download.disabled, 'the directory became available');
      await download.emit('click');
      assert.deepEqual(panel.receiptCommands, [7]);
      assert.equal(panel.el('audio-record').disabled, true);
      assert.equal(panel.el('audio-delete').disabled, mode === 4);
    });
  }
});

test('reclaim-only mode acknowledges older recordings but defers receipts at or above its cutoff', async () => {
  let access = { mode: 2, reclaimBefore: 8 };
  const panel = makePanel({ storageAccess: () => access });
  for (const id of [7, 8, 9]) panel.files.set(id, recording(id));
  await panel.connect({ clipDigest: clipDigestResponse });
  const download = panel.el('audio-download');
  await until(() => panel.archive.length === 3 && !download.disabled, 'the reclaim-mode recordings did not archive');
  assert.deepEqual(panel.receiptCommands, [7]);
  assert.equal(panel.el('audio-record').disabled, true);
  const windows = panel.windows.slice();

  const clips = panel.el('audio-clips');
  clips.value = '8';
  clips.emit('change');
  assert.equal(download.textContent, '检查录音区写入状态');
  await download.emit('click');
  assert.deepEqual(panel.receiptCommands, [7], 'manual receipt check still honors the exclusive cutoff');

  access = { mode: 0 };
  panel.notify();
  await until(() => panel.receipts.size === 3 && !download.disabled, 'the newer receipts did not resume');
  assert.deepEqual(panel.receiptCommands, [7, 9, 8]);
  assert.deepEqual(panel.windows, windows);
});

test('a rejected reclaim-mode receipt remains retryable and does not immediately resend', async () => {
  let access = { mode: 2, reclaimBefore: 8 };
  let fail = true;
  const panel = makePanel({ storageAccess: () => access, failReceipt: () => fail });
  panel.files.set(7, recording(0x2d));
  await panel.connect({ clipDigest: clipDigestResponse });
  const download = panel.el('audio-download');
  await until(() => panel.receiptCommands.length === 1 && !download.disabled, 'the first receipt did not settle');
  panel.notify();
  await panel.enqueueGatt(async () => {});
  assert.deepEqual(panel.receiptCommands, [7]);
  assert.equal(download.textContent, '重试设备确认');
  await download.emit('click');
  assert.deepEqual(panel.receiptCommands, [7, 7], 'the user may explicitly retry while reclaiming');

  fail = false;
  access = { mode: 0 };
  panel.notify();
  await until(() => panel.receipts.has(7) && !download.disabled, 'the receipt did not resume once normal writes returned');
  assert.deepEqual(panel.receiptCommands, [7, 7, 7]);
  assert.equal(panel.archiveAttempts.length, 1);
});

test('a storage mode change stops a queued recording request and a receipt waiting to write', async () => {
  let mode = 0;
  const verifyArchive = deferred();
  let verifying = false;
  const panel = makePanel({ autoReceive: false, storageAccess: () => ({ mode }), beforeArchiveRead: async (_device, _id, digest) => {
    if (!digest || verifying) return;
    verifying = true;
    await verifyArchive.promise;
  } });
  panel.files.set(7, recording(0x2c));
  await panel.connect();
  await until(() => panel.el('audio-record').disabled === false, 'the record command became available');
  panel.el('audio-seconds').valueAsNumber = 10;

  const gatt = deferred();
  void panel.enqueueGatt(() => gatt.promise);
  const starting = panel.el('audio-record').emit('click');
  mode = 1;
  panel.notify();
  gatt.resolve();
  await starting;
  assert.deepEqual(panel.commands, []);

  mode = 0;
  panel.notify();
  const download = panel.el('audio-download');
  const receiving = download.emit('click');
  await until(() => verifying, 'the receipt was not waiting on the exact local archive');
  mode = 3;
  panel.notify();
  verifyArchive.resolve();
  await receiving;
  assert.deepEqual(panel.receiptCommands, []);
  assert.equal(download.textContent, '检查录音区写入状态');
  mode = 0;
  panel.notify();
  await until(() => panel.receipts.has(7) && !download.disabled, 'the receipt did not resume after recovery');
  assert.deepEqual(panel.receiptCommands, [7]);
});

test('accepts only whole-second recording durations from 1 through 60 before sending BLE', async () => {
  const panel = makePanel();
  await panel.connect();
  const duration = panel.el('audio-seconds');
  const record = panel.el('audio-record');
  await until(() => record.disabled === false, 'recording never became available');

  duration.max = '600'; // A stale HTML page can keep the old limit until it reloads.
  for (const value of [0, 1.5, 61, 600, NaN]) {
    duration.valueAsNumber = value;
    await record.emit('click');
    assert.match(panel.el('audio-status').textContent, /1–60 秒的整数/);
  }
  assert.deepEqual(panel.commands, []);

  for (const value of [1, 60]) {
    duration.valueAsNumber = value;
    await record.emit('click');
    panel.notify(2);
    panel.notify();
  }
  assert.deepEqual(panel.commands, [[1, 9, 1, 0], [1, 9, 60, 0]]);
});

test('current board capacity limits recording duration without blocking download and cleanup', async () => {
  let freeBytes = 8800;
  const panel = makePanel({ autoReceive: false, getFreeBytes: () => freeBytes });
  panel.files.set(7, recording(0x43));
  await panel.connect();
  const duration = panel.el('audio-seconds');
  const record = panel.el('audio-record');
  const download = panel.el('audio-download');
  const status = panel.el('audio-status');
  await until(() => !download.disabled, 'existing audio did not become ready');

  duration.value = '10';
  duration.valueAsNumber = 10;
  assert.equal(duration.max, '2');
  assert.match(status.textContent, /最多可录 2 秒/);
  await record.emit('click');
  assert.deepEqual(panel.commands, []);
  assert.match(status.textContent, /请缩短时长/);
  assert.equal(duration.value, '10');

  duration.value = '2';
  duration.valueAsNumber = 2;
  await record.emit('click');
  assert.deepEqual(panel.commands, [[1, 9, 2, 0]]);
  panel.notify(2);
  freeBytes = 4399;
  panel.notify();
  assert.equal(record.disabled, true);
  assert.equal(duration.disabled, false);
  assert.match(status.textContent, /剩余空间不足 1 秒/);
  assert.equal(download.disabled, false);
  await download.emit('click');
  assert.equal(panel.el('audio-delete').disabled, false);
  assert.equal(panel.archive[0].id, 7);

  freeBytes = 264000;
  panel.notify();
  assert.equal(duration.max, '60');
  assert.equal(duration.value, '2');
  assert.equal(record.disabled, false);
});

test('USB microphone use blocks only new board recordings until the reservation ends', async () => {
  const panel = makePanel({ autoReceive: false });
  panel.files.set(7, recording(0x44));
  await panel.connect();
  const record = panel.el('audio-record');
  const download = panel.el('audio-download');
  const status = panel.el('audio-status');
  await until(() => !record.disabled && !download.disabled, 'record controls and existing audio did not become ready');

  panel.notify(128);
  assert.equal(record.disabled, true);
  assert.equal(download.disabled, false);
  assert.match(status.textContent, /正在通过 USB 录制原声/);
  await record.emit('click');
  assert.deepEqual(panel.commands, []);

  panel.notify();
  assert.equal(record.disabled, false);
  assert.equal(download.disabled, false);
  assert.match(status.textContent, /1 段录音/);
});

test('an empty board recovers from a missing USB completion notification on the same link', async (t) => {
  for (const provider of [5, 0x13]) {
    await t.test(provider === 5 ? '0005 legacy status' : '0013 atomic status', async () => {
      const timers = controlledTimers();
      let busy = provider !== 5;
      const panel = makePanel({ autoReceive: false, timers, usbCapture: () => busy,
        storageAccess: provider === 5 ? undefined : () => ({ mode: 0 }) });
      await panel.connect({ dispatchReadEvent: true });
      if (!busy) {
        busy = true;
        panel.notify();
      }
      panel.hint(false);
      const record = panel.el('audio-record');
      const download = panel.el('audio-download');
      const retry = panel.el('audio-directory-retry');
      assert.equal(record.disabled, true);
      assert.equal(download.disabled, true);
      assert.equal(retry.hidden, false);
      assert.equal(retry.textContent, '检查 USB 录音状态');
      assert.deepEqual(panel.statusRequests, [provider]);

      busy = false;
      panel.hint(false);
      timers.fire(12000);
      await until(() => !record.disabled, 'readback should release the board recording controls');
      assert.equal(download.disabled, true);
      assert.equal(retry.hidden, true);
      assert.deepEqual(panel.statusRequests, [provider, provider]);
      assert.deepEqual(panel.commands, []);
      assert.deepEqual(panel.receiptCommands, []);
      assert.equal(timers.pending.size, 0);
    });
  }
});

test('USB readback is bounded and manual status checking remains usable with no clips', async () => {
  const timers = controlledTimers();
  let busy = true;
  let failRead = false;
  const panel = makePanel({ autoReceive: false, timers, usbCapture: () => busy });
  await panel.connect({ readStatus(value) {
    if (failRead) throw new Error('Radio busy');
    return value;
  } });
  failRead = true;
  const retry = panel.el('audio-directory-retry');
  const record = panel.el('audio-record');
  for (const delay of [12000, 5000, 10000]) {
    await until(() => [...timers.pending.values()].includes(delay), 'the expected readback was not scheduled');
    timers.fire(delay);
    await until(() => !retry.disabled, 'the previous check did not settle');
    assert.equal(record.disabled, true, 'a failed read must keep recording gated');
  }
  assert.equal(timers.pending.size, 0, 'status failures must not create a polling loop');
  assert.match(panel.el('audio-status').textContent, /暂时无法核对 USB 原声录音状态/);
  assert.equal(retry.textContent, '检查 USB 录音状态');
  assert.deepEqual(panel.statusRequests, [5, 5, 5, 5]);
  failRead = false;
  await retry.emit('click');
  assert.equal(record.disabled, true, 'a valid busy read also keeps recording gated');
  assert.equal(timers.pending.size, 0, 'manual checks do not restart automatic polling');
  busy = false;
  await retry.emit('click');
  assert.equal(record.disabled, false);
  assert.equal(retry.hidden, true);
  assert.deepEqual(panel.statusRequests, [5, 5, 5, 5, 5, 5]);
  assert.deepEqual(panel.commands, []);
});

test('USB notifications supersede an in-flight check and disconnect cancels any later check', async () => {
  const timers = controlledTimers();
  let busy = true;
  let hold = false;
  const finishCheck = deferred();
  const panel = makePanel({ autoReceive: false, timers, usbCapture: () => busy });
  await panel.connect({ async readStatus(value) {
    if (hold) await finishCheck.promise;
    return value;
  } });
  hold = true;
  timers.fire(12000);
  await until(() => panel.statusReads === 2, 'the USB readback did not start');
  busy = false;
  panel.notify();
  finishCheck.resolve();
  const record = panel.el('audio-record');
  await until(() => !record.disabled, 'newer notification did not clear the busy flag');
  assert.equal(timers.pending.size, 0);

  busy = true;
  panel.notify();
  const [oldTimer] = timers.pending.keys();
  panel.disconnect();
  assert.equal(timers.pending.size, 0);
  busy = false;
  await panel.connect();
  await oldTimer();
  assert.equal(record.disabled, false);
  assert.equal(panel.statusReads, 3);
  assert.deepEqual(panel.commands, []);
});

test('an abandoned USB upgrade with no final notification releases an empty recording panel', async () => {
  const timers = controlledTimers();
  let mode = 0;
  const panel = makePanel({ autoReceive: false, timers, storageAccess: () => ({ mode }) });
  await panel.connect({ dispatchReadEvent: true });
  const record = panel.el('audio-record');
  const retry = panel.el('audio-directory-retry');
  assert.equal(record.disabled, false);

  mode = 6;
  panel.notify();
  assert.equal(record.disabled, true);
  assert.equal(retry.hidden, false);
  assert.equal(retry.textContent, '检查录音区写入状态');
  assert.match(panel.el('audio-status').textContent, /正在准备 USB 固件升级/);

  mode = 0;
  timers.fire(12000);
  await until(() => !record.disabled, 'the same-link 0013 readback should release the recording controls');
  assert.equal(retry.hidden, true);
  assert.deepEqual(panel.statusRequests, [0x13, 0x13]);
  assert.deepEqual(panel.commands, []);
  assert.deepEqual(panel.receiptCommands, []);
  assert.equal(timers.pending.size, 0);
});

test('unverified OTA release keeps the manual check until a valid storage restriction arrives', async () => {
  const timers = controlledTimers();
  let mode = 6;
  let failed = false;
  const panel = makePanel({ autoReceive: false, timers, storageAccess: () => ({ mode }) });
  await panel.connect({ readStatus(value) {
    if (failed) throw new Error('Radio busy');
    return value;
  } });
  const retry = panel.el('audio-directory-retry');
  const record = panel.el('audio-record');
  mode = 7;
  timers.fire(12000);
  await until(() => !retry.disabled, 'the malformed status must leave the manual check active');
  assert.equal(retry.hidden, false);
  assert.equal(record.disabled, true);

  failed = true;
  for (const delay of [5000, 10000]) {
    await until(() => [...timers.pending.values()].includes(delay), 'status recovery did not schedule the bounded retry');
    timers.fire(delay);
    await until(() => !retry.disabled, 'the failed status check should finish');
  }
  assert.equal(timers.pending.size, 0);
  assert.match(panel.el('audio-status').textContent, /暂时无法核对 USB 固件升级占用/);
  assert.equal(record.disabled, true);

  failed = false;
  mode = 1;
  await retry.emit('click');
  assert.equal(retry.hidden, true);
  assert.equal(record.disabled, true, 'ending OTA does not override a new read-only mode');
  assert.match(panel.el('audio-status').textContent, /录音区只读/);
  assert.deepEqual(panel.statusRequests, Array(5).fill(0x13));
  assert.deepEqual(panel.commands, []);
  assert.deepEqual(panel.receiptCommands, []);
  assert.equal(timers.pending.size, 0, 'persistent read-only mode must not restart OTA polling');
});

test('a late OTA readback and its old timer cannot release a replacement link', async () => {
  const timers = controlledTimers();
  let mode = 6;
  let held = false;
  const release = deferred();
  const panel = makePanel({ autoReceive: false, timers, storageAccess: () => ({ mode }) });
  await panel.connect({ dispatchReadEvent: true, async readStatus(value) {
    if (held) await release.promise;
    return value;
  } });
  const [oldTimer] = timers.pending.keys();
  const retry = panel.el('audio-directory-retry');
  mode = 0;
  held = true;
  const pending = retry.emit('click');
  await until(() => panel.statusReads === 2, 'the old link should have started reading the writable status');
  panel.disconnect();
  assert.equal(timers.pending.size, 0);

  mode = 1;
  const connected = panel.connect();
  release.resolve();
  await Promise.all([pending, connected]);
  await oldTimer();
  assert.equal(panel.el('audio-record').disabled, true);
  assert.match(panel.el('audio-status').textContent, /录音区只读/);
  assert.equal(retry.hidden, true);
  assert.deepEqual(panel.statusRequests, [0x13, 0x13, 0x13]);
  assert.deepEqual(panel.commands, []);
  assert.equal(timers.pending.size, 0);
});

test('failed setup removes its event listeners before a later connection', async () => {
  const timers = controlledTimers();
  const panel = makePanel({ timers });
  const failed = assert.rejects(panel.connect({ failStatusSubscription: true }), /Cannot subscribe to status/);
  await until(() => timers.pending.size === 1, 'subscription retries did not start');
  timers.fire(500);
  await until(() => timers.pending.size === 1, 'subscription did not get its final retry');
  timers.fire(1500);
  await failed;
  assert.equal(panel.hasStatusListener(), false);
  assert.equal(panel.el('audio-storage').hidden, true);
  panel.files.set(3, recording(0x33));
  panel.notify();
  assert.deepEqual(panel.reads, []);
  await panel.connect();
  await until(() => panel.writes.some(([kind]) => kind === 'ACK'), 'a failed link prevented reconnect');
});

test('receives initial and newly listed recordings, committing bytes before ACK', async () => {
  const commit = deferred();
  const panel = makePanel({ saveToArchive: () => commit.promise });
  const original = recording(0xb2);
  panel.files.set(7, original);
  await panel.connect();
  try {
    await until(() => panel.writes.length > 0, 'initial recording never reached the archive');
    assert.deepEqual(panel.writes, [['ARCHIVE START', 7]]);
    assert.equal(panel.el('audio-delete').disabled, true);
  } finally {
    commit.resolve();
  }
  await until(() => panel.writes.length === 3, 'device was never acknowledged');
  assert.deepEqual(panel.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
  const [entry] = panel.archive;
  assert.equal(entry.digest, createHash('sha256').update(original).digest('hex'));
  assert.equal(entry.emotion, 3);
  assert.equal(entry.emotionColor, undefined);
  assert.ok(panel.metadataReads.some(([id, opcode]) => id === 7 && opcode === 3));
  assert.deepEqual(Buffer.from(await entry.blob.arrayBuffer()), original);

  panel.files.set(8, recording(0xa1));
  panel.notify();
  await until(() => panel.writes.length === 6, 'new recording never archived');
  assert.deepEqual(panel.writes.slice(3), [['ARCHIVE START', 8], ['ARCHIVE COMMIT', 8], ['ACK', 8]]);
  assert.equal(panel.windows.filter(([id, offset]) => id === 7 && offset === 0).length, 1);
});

test('a matching board digest skips audio I/O and only manual download restores the recording', async () => {
  const archived = [];
  const panel = makePanel({ onArchived: (clip) => archived.push(clip.id) });
  const original = recording(0xa1);
  const digest = createHash('sha256').update(original).digest('hex');
  panel.markRemoved('S3', 8, digest);
  panel.files.set(8, original);
  panel.files.set(7, original);
  await panel.connect({ clipDigest: clipDigestResponse });
  await until(() => panel.receipts.has(7), 'a following clip still downloads and receives an ACK');
  assert.deepEqual(panel.digestQueries, [8, 7], 'the removed ID checks its marker and the other ID checks download integrity');
  assert.deepEqual(panel.archiveAttempts.map(({ id }) => id), [7]);
  assert.deepEqual(panel.windows.map(([id]) => id), [7, 7, 7]);
  assert.deepEqual(panel.reads, []);
  assert.deepEqual(panel.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
  assert.deepEqual(archived, [7]);
  assert.deepEqual(panel.memoSelections.map(({ id }) => id), [7]);

  const clips = panel.el('audio-clips');
  clips.value = '8';
  clips.emit('change');
  const download = panel.el('audio-download');
  await until(() => !download.disabled, 'the removed recording is still available for manual download');
  await download.emit('click');
  assert.deepEqual(panel.digestQueries, [8, 7, 8], 'manual recovery queries a new expected digest for its download');
  assert.equal(panel.isMarkedRemoved('S3', 8, digest), false);
  assert.equal(panel.receipts.has(8), true);
  assert.ok(panel.windows.some(([id, offset]) => id === 8 && offset === 0));
  assert.deepEqual(Buffer.from(await panel.archive.find(({ id }) => id === 8).blob.arrayBuffer()), original);
});

test('missing, malformed, different, or unsupported board digests fall back to the entire recording', async (t) => {
  const original = recording(0xa2);
  const replacement = recording(0xa3);
  const removed = createHash('sha256').update(original).digest();
  const replacementDigest = createHash('sha256').update(replacement).digest('hex');
  const invalidVersion = (id, file) => {
    const result = clipDigestResponse(id, file, removed);
    result.setUint8(0, 2);
    return result;
  };
  for (const [label, clipDigest] of [
    ['empty reply', () => view(new Uint8Array(0))],
    ['truncated reply', () => view(new Uint8Array(40))],
    ['wrong version', invalidVersion],
    ['wrong ID', (id, file) => clipDigestResponse(id + 1, file, removed)],
    ['wrong size', (id, file) => clipDigestResponse(id, file.subarray(1), removed)],
    ['different digest for the same ID and size', clipDigestResponse],
    ['legacy write rejection', undefined],
  ]) {
    await t.test(label, async () => {
      const panel = makePanel();
      panel.markRemoved('S3', 8, removed.toString('hex'));
      panel.files.set(8, replacement);
      await panel.connect({ clipDigest });
      await until(() => panel.receipts.has(8), 'changed or uncertain content must complete a verified download');
      assert.deepEqual(panel.digestQueries, [8]);
      assert.deepEqual(panel.windows, [[8, 0], [8, 4096], [8, 8192]]);
      assert.deepEqual(panel.archiveAttempts, [{ id: 8, digest: replacementDigest, automatic: true }]);
      assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), replacement);
      assert.equal(panel.isMarkedRemoved('S3', 8, removed.toString('hex')), true);
    });
  }
});

test('valid Ogg audio with a different board digest is never offered, stored or acknowledged', async (t) => {
  for (const automatic of [true, false]) {
    await t.test(automatic ? 'automatic download' : 'manual download', async () => {
      const checkpoints = checkpointFixture();
      const archived = [];
      const panel = makePanel({ checkpoints, autoReceive: automatic, onArchived: (clip) => archived.push(clip.id) });
      const original = recording(0x4b);
      const claimed = recording(0x4c);
      const key = { deviceId: 'S3', id: 8, bytes: original.length };
      panel.files.set(8, original);
      await panel.connect({ clipDigest(id) {
        assert.deepEqual(panel.windows, []);
        assert.deepEqual(panel.reads, []);
        return clipDigestResponse(id, claimed);
      } });
      const download = panel.el('audio-download');
      if (!automatic) {
        await until(() => !download.disabled, 'manual download is available');
        await download.emit('click');
      }
      await until(() => !download.disabled && /SHA-256 摘要不一致/.test(panel.el('audio-transfer-status').textContent),
        'the exact digest mismatch is reported');
      assert.deepEqual(panel.digestQueries, [8]);
      assert.deepEqual(panel.windows, [[8, 0], [8, 4096], [8, 8192]], 'a fresh download does not retry');
      assert.equal(await checkpoints.get(key), undefined);
      assert.equal(panel.el('audio-preview').hidden, true);
      assert.equal(panel.el('audio-save').hidden, true);
      assert.equal(panel.preview(), undefined);
      assert.deepEqual(panel.archiveAttempts, []);
      assert.deepEqual(panel.writes, []);
      assert.deepEqual(panel.memoSelections, []);
      assert.deepEqual(archived, []);
    });
  }
});

test('a digest mismatch on a valid resumed recording starts at zero once', async (t) => {
  function withDifferentMiddlePage(marker) {
    const head = Buffer.alloc(19);
    head.write('OpusHead');
    return Buffer.concat([
      oggPage(head, 0, 2),
      oggPage(Buffer.from('OpusTags'), 1, 0),
      oggPage(Buffer.alloc(1000, 0x40), 2, 0),
      oggPage(Buffer.alloc(1800, marker), 3, 0),
      oggPage(Buffer.alloc(8000, 0x41), 4, 4),
    ]);
  }
  const original = withDifferentMiddlePage(0x4d);
  const replacement = withDifferentMiddlePage(0x4e);
  assert.deepEqual(original.subarray(0, 512), replacement.subarray(0, 512));
  assert.deepEqual(original.subarray(3584, 4096), replacement.subarray(3584, 4096));
  assert.deepEqual(Buffer.concat([original.subarray(0, 4096), replacement.subarray(4096)]), original,
    'the old leading window and the device tail assemble a valid but different Ogg file');
  const key = { deviceId: 'S3', id: 8, bytes: original.length };
  for (const corrected of [true, false]) {
    await t.test(corrected ? 'full retry verifies' : 'full retry still fails', async () => {
      const checkpoints = checkpointFixture();
      await checkpoints.append(key, 'old-page', 0, original.subarray(0, 4096));
      const panel = makePanel({ checkpoints });
      panel.files.set(8, corrected ? replacement : original);
      await panel.connect({ clipDigest: (id) => clipDigestResponse(id, replacement) });
      if (corrected) {
        await until(() => panel.receipts.has(8), 'the correct full reread is saved');
        assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), replacement);
        assert.equal(panel.archive[0].digest, createHash('sha256').update(replacement).digest('hex'));
      } else {
        await until(() => /SHA-256 摘要不一致/.test(panel.el('audio-transfer-status').textContent),
          'the repeated digest mismatch is reported');
        assert.equal(panel.preview(), undefined);
        assert.deepEqual(panel.archiveAttempts, []);
        assert.deepEqual(panel.writes, []);
      }
      assert.deepEqual(panel.digestQueries, [8], 'one expected digest covers both attempts');
      assert.deepEqual(panel.windows, [[8, 4096], [8, 8192], [8, 0], [8, 4096], [8, 8192]]);
      assert.equal(await checkpoints.get(key), undefined);
      assert.equal(checkpoints.removals[0], 'old-page');
      assert.equal(checkpoints.removals.length, 2, 'both the old checkpoint and the retry progress are reclaimed');
    });
  }
});

test('a legacy board that rejects the digest query still downloads verified Ogg audio', async () => {
  const panel = makePanel();
  const original = recording(0x4f);
  panel.files.set(8, original);
  await panel.connect({ legacy: true });
  await until(() => panel.receipts.has(8), 'the legacy fallback verifies and saves the complete audio');
  assert.deepEqual(panel.digestQueries, [8]);
  assert.ok(panel.reads.length);
  assert.equal(panel.reads[0][1], 0);
  assert.equal(panel.archive[0].digest, createHash('sha256').update(original).digest('hex'));
  assert.deepEqual(Buffer.from(await panel.preview().arrayBuffer()), original);
});

test('a digest calculation from a disconnected recording cannot publish over the newer link', async () => {
  const waiting = deferred();
  const finishOld = deferred();
  let digests = 0;
  const panel = makePanel({ async hashRecording(name, bytes) {
    if (++digests === 1) {
      waiting.resolve();
      await finishOld.promise;
      assert.equal(name, 'SHA-256');
      return createHash('sha256').update(bytes).digest();
    }
    return webcrypto.subtle.digest(name, bytes);
  } });
  panel.files.set(8, recording(0x50));
  await panel.connect({ clipDigest: clipDigestResponse });
  await waiting.promise;
  assert.equal(panel.preview(), undefined);
  try {
    panel.disconnect();
    panel.files.delete(8);
    panel.files.set(9, recording(0x51));
    await panel.connect({ clipDigest: clipDigestResponse });
    await until(() => panel.receipts.has(9), 'the newer download can finish while the old digest is blocked');
    const preview = panel.preview();
    finishOld.resolve();
    await wait(0);
    assert.equal(panel.preview(), preview);
    assert.equal(panel.hasStatusListener(), true);
    assert.deepEqual(panel.archiveAttempts.map(({ id }) => id), [9]);
    assert.deepEqual(panel.writes, [['ARCHIVE START', 9], ['ARCHIVE COMMIT', 9], ['ACK', 9]]);
  } finally {
    finishOld.resolve();
  }
});

test('disconnect during marker lookup or digest read cannot start another operation on the old link', async (t) => {
  for (const phase of ['marker lookup', 'digest read']) {
    await t.test(phase, async () => {
      const waiting = deferred();
      const unblock = deferred();
      async function pause() {
        waiting.resolve();
        await unblock.promise;
      }
      const panel = makePanel({ beforeRemovedDigests: phase === 'marker lookup' ? pause : undefined });
      const original = recording(0xa4);
      panel.markRemoved('S3', 8, createHash('sha256').update(original).digest('hex'));
      panel.files.set(8, original);
      await panel.connect({ async clipDigest(id, file) {
        if (phase === 'digest read') await pause();
        return clipDigestResponse(id, file);
      } });
      await waiting.promise;
      panel.disconnect();
      unblock.resolve();
      await wait(0);
      assert.deepEqual(panel.digestQueries, phase === 'digest read' ? [8] : []);
      assert.deepEqual(panel.windows, []);
      assert.deepEqual(panel.reads, []);
      assert.deepEqual(panel.writes, []);
    });
  }
});

test('a resumed automatic download rechecks the board digest before requesting more audio', async () => {
  const checkpoints = checkpointFixture();
  const panel = makePanel({ checkpoints });
  const original = recording(0xa5);
  const key = { deviceId: 'S3', id: 8, bytes: original.length };
  panel.files.set(8, original);
  await panel.connect({ interruptAt: 4096 });
  await until(() => panel.windows.length === 2, 'initial automatic transfer is interrupted after a window');
  const firstLinkWindows = [...panel.windows];
  const saved = await checkpoints.get(key);
  assert.equal(saved?.received, 4096, 'the interrupted link left a durable checkpoint');
  panel.markRemoved('S3', 8, createHash('sha256').update(original).digest('hex'));
  await panel.connect({ clipDigest: clipDigestResponse });
  await until(() => /可手动下载恢复/.test(panel.el('audio-transfer-status').textContent),
    'the reopened link skips the recording by its board digest');
  assert.deepEqual(panel.digestQueries, [8, 8]);
  assert.deepEqual(panel.windows, firstLinkWindows);
  assert.deepEqual(panel.reads, []);
  assert.deepEqual(panel.writes, []);
  assert.equal(await checkpoints.get(key), undefined);
  assert.deepEqual(checkpoints.removals, [saved.token]);
  assert.equal(panel.hasStatusListener(), true, 'the new connection remains active after checkpoint cleanup');
});

test('a board digest match cannot remove a checkpoint it did not adopt', async () => {
  const checkpoints = checkpointFixture();
  const panel = makePanel({ checkpoints });
  const original = recording(0xa6);
  const key = { deviceId: 'S3', id: 8, bytes: original.length };
  await checkpoints.append(key, 'another-page', 0, original.subarray(0, 4096));
  panel.files.set(8, original);
  panel.markRemoved('S3', 8, createHash('sha256').update(original).digest('hex'));
  await panel.connect({ clipDigest: clipDigestResponse });
  await until(() => /可手动下载恢复/.test(panel.el('audio-transfer-status').textContent),
    'the recording is skipped without downloading audio');
  assert.deepEqual(panel.windows, []);
  assert.deepEqual(panel.reads, []);
  assert.deepEqual(checkpoints.removals, []);
  assert.equal((await checkpoints.get(key))?.token, 'another-page');
});

test('a delayed checkpoint cleanup after a digest match leaves the latest link and preview in place', async () => {
  const removing = deferred();
  const finishRemoval = deferred();
  const checkpoints = checkpointFixture({ async beforeRemove({ id }) {
    if (id === 8) {
      removing.resolve();
      await finishRemoval.promise;
    }
  } });
  const panel = makePanel({ checkpoints });
  const original = recording(0xa7);
  const key = { deviceId: 'S3', id: 8, bytes: original.length };
  panel.files.set(8, original);
  await panel.connect({ interruptAt: 4096 });
  await until(() => panel.windows.length === 2, 'first link disconnects after writing its checkpoint');
  const saved = await checkpoints.get(key);
  assert.equal(saved?.received, 4096);
  panel.markRemoved('S3', 8, createHash('sha256').update(original).digest('hex'));
  await panel.connect({ clipDigest: clipDigestResponse });
  await removing.promise;

  try {
    panel.disconnect();
    panel.files.delete(8);
    panel.files.set(9, recording(0xa8));
    await panel.connect();
    await until(() => panel.receipts.has(9), 'latest link archives and acknowledges its recording');
    const preview = panel.preview();
    assert.ok(preview);
    finishRemoval.resolve();
    await until(() => checkpoints.removals.includes(saved.token), 'old token is reclaimed');
    assert.equal(await checkpoints.get(key), undefined);
    assert.equal(panel.preview(), preview);
    assert.equal(panel.hasStatusListener(), true);
    assert.doesNotMatch(panel.el('audio-transfer-status').textContent, /可手动下载恢复/);
  } finally {
    finishRemoval.resolve();
  }
});

test('automatic receipt skips a marked recording, removes its checkpoint, and continues the queue', async () => {
  const checkpoints = checkpointFixture();
  const emitted = [];
  const panel = makePanel({ checkpoints, onArchived: (clip) => emitted.push(clip.id) });
  const original = recording(0xdf);
  const digest = createHash('sha256').update(original).digest('hex');
  const key = { deviceId: 'S3', id: 8, bytes: original.length };
  panel.markRemoved('S3', 8, digest);
  panel.files.set(8, original);
  panel.files.set(7, recording(0xe0));
  await panel.connect();
  await until(() => panel.receipts.has(7), 'another recording must be accepted after the marked clip');
  assert.deepEqual(panel.archiveAttempts.map(({ id, automatic }) => [id, automatic]), [[8, true], [7, true]]);
  assert.equal(panel.archiveAttempts[0].digest, digest);
  assert.deepEqual(panel.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
  assert.deepEqual(emitted, [7]);
  assert.deepEqual(panel.memoSelections.map(({ id }) => id), [7]);
  assert.equal(await checkpoints.get(key), undefined);
  assert.ok(checkpoints.removals.length);
});

test('a user can restore a skipped recording without retaining its automatic preview or saving action', async () => {
  const panel = makePanel();
  const original = recording(0xe1);
  const digest = createHash('sha256').update(original).digest('hex');
  panel.markRemoved('S3', 7, digest);
  panel.files.set(7, original);
  await panel.connect();
  const download = panel.el('audio-download');
  await until(() => !download.disabled && /可手动下载恢复/.test(panel.el('audio-transfer-status').textContent),
    'automatic receipt must finish without saving');
  assert.equal(panel.el('audio-preview').hidden, true);
  assert.equal(panel.el('audio-save').hidden, true);
  assert.equal(panel.preview(), undefined);
  assert.equal(download.textContent, '蓝牙下载');
  assert.deepEqual(panel.writes, []);
  assert.deepEqual(panel.memoSelections, []);

  await download.emit('click');
  assert.deepEqual(panel.archiveAttempts.map(({ automatic }) => automatic), [true, false]);
  assert.equal(panel.isMarkedRemoved('S3', 7, digest), false);
  assert.equal(panel.receipts.has(7), true);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), original);
});

test('a marked checkpoint with matching sample regions cannot hide a different board recording', async () => {
  const checkpoints = checkpointFixture();
  const panel = makePanel({ checkpoints });
  const original = recording(0xe2, 3500, 3000);
  const replacement = recording(0xe3, 3500, 3000);
  const originalDigest = createHash('sha256').update(original).digest('hex');
  const replacementDigest = createHash('sha256').update(replacement).digest('hex');
  assert.equal(original.length, replacement.length);
  assert.deepEqual(original.subarray(0, 512), replacement.subarray(0, 512));
  assert.deepEqual(original.subarray(-512), replacement.subarray(-512));
  const key = { deviceId: 'S3', id: 7, bytes: original.length };
  await checkpoints.append(key, 'old-link', 0, original);
  panel.markRemoved('S3', 7, originalDigest);
  panel.files.set(7, replacement);
  await panel.connect();
  await until(() => panel.receipts.has(7), 'the different board recording must be archived');
  assert.deepEqual(panel.archiveAttempts.map(({ digest, automatic }) => [digest, automatic]),
    [[originalDigest, true], [replacementDigest, true]]);
  assert.equal(panel.windows[0][1], 0);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), replacement);
  assert.equal(panel.isMarkedRemoved('S3', 7, originalDigest), true);
  assert.equal(await checkpoints.get(key), undefined);
});

test('an old automatic skip cannot clear a new link preview or its adopted checkpoint', async () => {
  const checkpoints = checkpointFixture();
  const old = deferred();
  const reopened = deferred();
  let attempts = 0;
  const panel = makePanel({ checkpoints, beforeArchiveAttempt() {
    return [old.promise, reopened.promise][attempts++];
  } });
  const original = recording(0xe4);
  const digest = createHash('sha256').update(original).digest('hex');
  const key = { deviceId: 'S3', id: 7, bytes: original.length };
  panel.markRemoved('S3', 7, digest);
  panel.files.set(7, original);
  await panel.connect();
  await until(() => attempts === 1, 'old download must be awaiting the archive decision');
  const previous = await checkpoints.get(key);
  assert.equal(previous?.received, original.length);
  panel.disconnect();
  await panel.connect();
  await until(() => attempts === 2, 'new link must have adopted the checkpoint');
  const preview = panel.preview();
  assert.ok(preview);
  old.resolve();
  await wait(0);
  assert.equal((await checkpoints.get(key))?.token, previous.token);
  assert.equal(panel.preview(), preview);
  reopened.resolve();
  await until(() => !panel.el('audio-download').disabled && /可手动下载恢复/.test(panel.el('audio-transfer-status').textContent),
    'the new link must perform and then skip its own full verification');
  assert.equal(attempts, 3);
  assert.equal(panel.preview(), undefined);
  assert.equal(await checkpoints.get(key), undefined);
  assert.deepEqual(panel.writes, []);
});

test('retrying a completed automatic transfer for missing metadata is an explicit manual restore', async () => {
  const panel = makePanel({ recordingColors: true });
  const original = recording(0xe4);
  const digest = createHash('sha256').update(original).digest('hex');
  panel.markRemoved('S3', 7, digest);
  panel.files.set(7, original);
  panel.colors.set(7, [13, 14, 15]);
  let metadataMissing = true;
  await panel.connect({ metadataUnavailable: () => metadataMissing });
  const download = panel.el('audio-download');
  await until(() => !download.disabled && download.textContent === '重试保存到本机', 'completed download must offer a retry');
  assert.deepEqual(panel.archiveAttempts, []);
  const windows = [...panel.windows];
  metadataMissing = false;
  await download.emit('click');
  assert.deepEqual(panel.archiveAttempts, [{ id: 7, digest, automatic: false }]);
  assert.deepEqual(panel.windows, windows);
  assert.equal(panel.receipts.has(7), true);
});

test('archives the recording color and passes it to the memo without changing the audio', async () => {
  const panel = makePanel({ recordingColors: true });
  const original = recording(0x89);
  panel.files.set(1, original);
  panel.colors.set(1, [17, 170, 9]);
  panel.files.set(2, recording(0x9a));
  panel.colors.set(2, [0, 0, 0]);
  panel.files.set(3, recording(0xab));
  panel.files.set(4, recording(0xbc));
  panel.colors.set(4, null);
  await panel.connect();
  await until(() => panel.writes.filter(([kind]) => kind === 'ACK').length === 4,
    'not all recordings with current and historical metadata were archived');

  const files = new Map(panel.archive.map((entry) => [entry.id, entry]));
  assert.deepEqual([...files].sort(([a], [b]) => a - b).map(([id, entry]) => [id, entry.emotion, entry.emotionColor]),
    [[1, 3, '11AA09'], [2, 3, '000000'], [3, 3, undefined], [4, undefined, undefined]]);
  assert.equal(files.get(1).digest, createHash('sha256').update(original).digest('hex'));
  assert.deepEqual(Buffer.from(await files.get(1).blob.arrayBuffer()), original);
  assert.equal(new Map(panel.memoSelections.map(({ id, file }) => [id, file.emotionColor])).get(1), '11AA09');
  assert.ok(panel.metadataReads.every(([, opcode]) => opcode === 6));
  for (const id of files.keys()) {
    assert.ok(panel.writes.findIndex(([kind, clip]) => kind === 'ARCHIVE COMMIT' && clip === id) <
      panel.writes.findIndex(([kind, clip]) => kind === 'ACK' && clip === id));
  }
});

test('repairs a previously acknowledged recording when its numeric mood becomes available without a color', async (t) => {
  for (const recordingColors of [false, true]) {
    await t.test(recordingColors ? 'color-capable device returns nine-byte metadata' : 'legacy mood metadata', async () => {
      const emitted = [];
      const panel = makePanel({ recordingColors, onArchived: (clip) => emitted.push(clip) });
      const original = recording(0xbd);
      const digest = createHash('sha256').update(original).digest('hex');
      const id = 1;
      panel.files.set(id, original);
      panel.receipts.add(id);
      panel.archive.push({ deviceId: 'S3', id, digest, bytes: original.length, blob: new Blob([original]) });

      await panel.connect();
      await until(() => emitted.length === 1, 'valid mood metadata did not update the archived recording');
      assert.equal(panel.archive.length, 1);
      assert.equal(panel.archive[0].digest, digest);
      assert.equal(panel.archive[0].emotion, 3);
      assert.equal(panel.archive[0].emotionColor, undefined);
      assert.deepEqual({ ...emitted[0].file }, { emotion: 3, emotionColor: undefined });
      assert.equal(emitted[0].key, JSON.stringify(['S3', id, digest, 3, null]));
      assert.deepEqual(panel.writes, [['ARCHIVE START', id], ['ARCHIVE COMMIT', id]]);
      panel.disconnect();
    });
  }
});

test('downloads the original profile when BLE disconnects during the first metadata read', async () => {
  const panel = makePanel({ recordingColors: true });
  panel.files.set(1, recording(0x5e));
  panel.colors.set(1, [8, 151, 190]);
  await panel.connect({ interruptMetadata: true });
  await until(() => panel.metadataReads.length > 0, 'the first connection never requested the profile');
  assert.deepEqual(panel.writes, []);
  await panel.connect();
  await until(() => panel.writes.some(([kind]) => kind === 'ACK'), 'reconnection never archived and acknowledged');
  assert.deepEqual(panel.metadataReads[0], [1, 6]);
  assert.ok(panel.metadataReads.length > 1);
  assert.equal(panel.archive[0].emotionColor, '0897BE');
  assert.equal(panel.memoSelections.at(-1).file.emotionColor, '0897BE');
});

test('receives the next clip while a completed clip waits for metadata, and retries without re-downloading', async () => {
  const panel = makePanel({ recordingColors: true });
  const original = recording(0xf4);
  panel.files.set(1, original);
  panel.colors.set(1, [40, 96, 200]);
  let unavailable = true;
  await panel.connect({ metadataUnavailable: (id) => id === 1 && unavailable });
  const download = panel.el('audio-download');
  await until(() => !download.disabled && download.textContent === '重试保存到本机',
    'the downloaded recording never offered a retry');
  assert.deepEqual(panel.writes, []);
  assert.equal(panel.memoSelections.length, 0);
  assert.deepEqual(Buffer.from(await panel.preview().arrayBuffer()), original);
  const receivedWindows = [...panel.windows];

  panel.files.set(2, recording(0xa2));
  panel.notify();
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 2),
    'the next clip did not finish while the first clip waited for metadata');
  assert.deepEqual(panel.archive.map(({ id }) => id), [2]);
  const selectedClip = panel.el('audio-clips');
  selectedClip.value = '1';
  selectedClip.emit('change');
  assert.equal(download.textContent, '重试保存到本机');
  assert.deepEqual(Buffer.from(await panel.preview().arrayBuffer()), original);

  unavailable = false;
  await download.emit('click');
  assert.ok(panel.writes.some(([kind, id]) => kind === 'ACK' && id === 1));
  assert.deepEqual(panel.windows.filter(([id]) => id === 1), receivedWindows);
  assert.equal(panel.archive.find(({ id }) => id === 1).emotionColor, '2860C8');
});

test('uses the stored recording color to look up, generate and save the memo', async () => {
  const panel = makePanel({ recordingColors: true });
  const original = recording(0x24);
  panel.files.set(1, original);
  panel.colors.set(1, [0, 0, 0]);
  await panel.connect();
  await until(() => panel.archive.length === 1, 'recording was not archived before opening the memo');
  const [clip] = panel.memoSelections;
  const requests = [];
  const json = (status, body) => ({ status, ok: status < 400, async json() { return body; } });
  const context = createContext({
    AbortSignal,
    el: panel.el,
    location: { hostname: 'localhost', pathname: '/s3/' },
    window: new Control(),
    URLSearchParams,
    async fetch(path, options) {
      const url = new URL(path, 'http://localhost');
      requests.push({ url, options });
      if (url.pathname === '/api/memos/by-recording') return json(404);
      if (url.pathname === '/api/memo') {
        if (options.method === 'POST') return json(200, { markdown: '# 录音纪要' });
        return json(200, { available: true, library: true, recording_memos: true, recording_emotion_color: true });
      }
      assert.equal(url.pathname, '/api/memos');
      return json(201, { memo: { ...JSON.parse(options.body), id: 'saved-clip' } });
    },
  });
  const memo = runInContext(`${memoScript}\nrecordingMemo`, context);
  memo.setRecording(clip);
  const generate = panel.el('audio-memo-generate');
  await until(() => generate.hidden === false && generate.disabled === false, 'memo generation did not become available');
  await generate.emit('click');
  await until(() => requests.some(({ url }) => url.pathname === '/api/memos'), 'the generated memo was not saved');

  const lookups = requests.filter(({ url }) => url.pathname === '/api/memos/by-recording');
  assert.ok(lookups.length);
  for (const { url } of lookups) {
    assert.equal(url.searchParams.get('sha256'), clip.digest);
    assert.equal(url.searchParams.get('emotion'), '3');
    assert.equal(url.searchParams.get('emotion_color'), '000000');
  }
  const generated = requests.find(({ url, options }) => url.pathname === '/api/memo' && options.method === 'POST');
  assert.equal(generated.url.searchParams.get('emotion_color'), '000000');
  assert.deepEqual(Buffer.from(await generated.options.body.arrayBuffer()), original);
  const saved = requests.find(({ url }) => url.pathname === '/api/memos');
  assert.equal(JSON.parse(saved.options.body).emotion_color, '000000');
});

test('resumes an interrupted automatic receive from a complete verified window', async () => {
  const panel = makePanel();
  const original = recording(0xad);
  panel.files.set(7, original);
  await panel.connect({ interruptAt: 4096 });
  await until(() => panel.windows.length === 2, 'download did not reach the interruption');
  assert.equal(panel.el('audio-progress').value, 4096);
  assert.deepEqual(panel.writes, []);
  assert.deepEqual(panel.reads, []);
  assert.deepEqual(panel.streamStops, []);
  await panel.connect();
  await until(() => panel.writes.length === 3, 'reconnect did not archive and acknowledge');
  assert.deepEqual(panel.windows, [[7, 0], [7, 4096], [7, 4096], [7, 8192]]);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), original);
});

test('disabling automatic receive keeps the interrupted checkpoint idle after reconnect', async (t) => {
  for (const resumeBy of ['manual download', 'enable automatic receive']) {
    await t.test(resumeBy, async () => {
      const checkpoints = checkpointFixture();
      const panel = makePanel({ checkpoints });
      const original = recording(0xad);
      const key = { deviceId: 'S3', id: 7, bytes: original.length };
      panel.files.set(7, original);
      await panel.connect({ interruptAt: 4096 });
      await until(() => panel.windows.length === 2, 'automatic download did not reach the interruption');
      assert.deepEqual(panel.windows, [[7, 0], [7, 4096]]);
      assert.equal((await checkpoints.get(key))?.received, 4096);

      const automatic = panel.el('audio-auto-receive');
      automatic.checked = false;
      automatic.emit('change');
      await panel.connect();
      const download = panel.el('audio-download');
      await until(() => !download.disabled, 'paused automatic download was not available after reconnect');
      await panel.enqueueGatt(async () => {});
      assert.deepEqual(panel.windows, [[7, 0], [7, 4096]], 'reconnect must respect the disabled setting');
      assert.deepEqual(panel.reads, [], 'no checkpoint checks read audio while auto receive is off');
      assert.deepEqual(panel.writes, [], 'reconnect must not save or acknowledge the deferred recording');
      assert.equal((await checkpoints.get(key))?.received, 4096);
      assert.equal(download.textContent, '继续下载');

      if (resumeBy === 'manual download') {
        await download.emit('click');
      } else {
        automatic.checked = true;
        automatic.emit('change');
      }
      await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 7),
        'explicitly resumed recording was not acknowledged');
      assert.deepEqual(panel.windows, [[7, 0], [7, 4096], [7, 4096], [7, 8192]]);
      assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), original);
      assert.equal(await checkpoints.get(key), undefined);
    });
  }
});

test('changing automatic receive during reconnect checks preserves the same pending download', async () => {
  const opened = deferred();
  const release = deferred();
  let hold = false;
  const panel = makePanel({ beforeRemovedDigests: async () => {
    if (hold) {
      opened.resolve();
      await release.promise;
    }
  } });
  panel.files.set(7, recording(0xad));
  await panel.connect({ interruptAt: 4096 });
  await until(() => panel.windows.length === 2, 'automatic download did not reach the interruption');
  hold = true;
  await panel.connect();
  await opened.promise;

  const automatic = panel.el('audio-auto-receive');
  automatic.checked = false;
  automatic.emit('change');
  hold = false;
  release.resolve();
  await until(() => !panel.el('audio-download').disabled, 'deferred download did not return to waiting');
  assert.deepEqual(panel.windows, [[7, 0], [7, 4096]]);
  assert.deepEqual(panel.writes, []);
  automatic.checked = true;
  automatic.emit('change');
  await until(() => panel.writes.length === 3, 'released download did not archive');
  assert.deepEqual(panel.windows, [[7, 0], [7, 4096], [7, 4096], [7, 8192]]);
  assert.deepEqual(panel.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
});

test('restarts a requested manual download when the link dropped before its first byte', async () => {
  const panel = makePanel({ autoReceive: false });
  const original = recording(0xad);
  panel.files.set(7, original);
  await panel.connect({ legacy: true, interruptAt: 0 });
  const download = panel.el('audio-download');
  await until(() => !download.disabled, 'manual download was not ready');
  await download.emit('click');
  assert.deepEqual(panel.reads, [[7, 0]]);
  assert.equal(panel.el('audio-progress').value, 0);
  assert.match(panel.el('audio-transfer-status').textContent, /重连后继续下载/);
  assert.deepEqual(panel.archive, []);

  panel.files.set(8, recording(0xe2));
  await panel.connect({ legacy: true });
  await until(() => panel.writes.some(([kind]) => kind === 'ACK'), 'reconnect did not restart the requested download');
  assert.deepEqual(panel.reads.slice(0, 3), [[7, 0], [7, 0], [7, 512]]);
  assert.deepEqual(panel.archive.map(({ id }) => id), [7]);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), original);
  assert.equal(panel.el('audio-auto-receive').checked, false);
});

test('a deliberately paused manual download lets a different recording receive automatically', async (t) => {
  for (const offset of [0, 4096]) {
    await t.test(`resume from ${offset}`, async () => {
      const panel = makePanel({ autoReceive: false, checkpoints: checkpointFixture({ failAppend: true }) });
      const original = recording(0x67);
      panel.files.set(7, original);
      await panel.connect({ interruptAt: offset });
      const download = panel.el('audio-download');
      await until(() => !download.disabled, 'manual download was not ready');
      await download.emit('click');
      assert.equal(panel.el('audio-progress').value, offset);
      panel.disconnect(false);

      const automatic = panel.el('audio-auto-receive');
      automatic.checked = true;
      automatic.emit('change');
      panel.files.set(8, recording(0x91));
      const requestsBeforeReconnect = panel.windows.length;
      await panel.connect();
      await until(() => panel.writes.some(([operation, id]) => operation === 'ACK' && id === 8),
        'the other recording was not received automatically');
      assert.deepEqual(panel.windows.slice(requestsBeforeReconnect).map(([id]) => id), [8, 8, 8]);
      assert.deepEqual(panel.archive.map(({ id }) => id), [8]);

      const clips = panel.el('audio-clips');
      clips.value = '7';
      clips.emit('change');
      await until(() => !download.disabled && download.textContent === '继续下载', 'paused recording could not be selected');
      assert.equal(panel.el('audio-progress').value, offset);
      await download.emit('click');
      assert.equal(panel.windows.findLast(([id]) => id === 7)?.[1], 8192);
      const manualRequests = panel.windows.slice(requestsBeforeReconnect).filter(([id]) => id === 7);
      assert.equal(manualRequests[0]?.[1], offset);
      assert.deepEqual(Buffer.from(await panel.archive.find(({ id }) => id === 7).blob.arrayBuffer()), original);
    });
  }
});

test('a partial same-link read failure lets subsequent clips archive and preserves manual resume', async (t) => {
  for (const failAppend of [false, true]) {
    await t.test(failAppend ? 'in-memory fallback' : 'durable checkpoint', async () => {
      const checkpoints = checkpointFixture({ failAppend });
      const panel = makePanel({ checkpoints });
      const original = recording(0x72);
      let unavailable = true;
      panel.files.set(7, original);
      await panel.connect({ legacy: true, blockUnavailable: (id, offset) => unavailable && id === 7 && offset === 4096 });
      const download = panel.el('audio-download');
      await until(() => !download.disabled && download.textContent === '继续下载', 'partial recording did not offer resume');
      const key = { deviceId: 'S3', id: 7, bytes: original.length };
      assert.equal((await checkpoints.get(key))?.received, failAppend ? undefined : 4096);
      const reads = panel.reads.filter(([id]) => id === 7).length;

      panel.files.set(8, recording(0x98));
      panel.notify();
      await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 8),
        'newly listed clip did not finish on the same link');
      const automatic = panel.el('audio-auto-receive');
      automatic.emit('change');
      await until(() => !download.disabled, 'automatic scans did not settle');
      assert.equal(panel.reads.filter(([id]) => id === 7).length, reads, 'paused clip must not be retried automatically');
      assert.deepEqual(panel.archive.map(({ id }) => id), [8]);

      const selectedClip = panel.el('audio-clips');
      selectedClip.value = '7';
      selectedClip.emit('change');
      assert.equal(download.textContent, '继续下载');
      assert.equal(panel.el('audio-progress').value, 4096);
      unavailable = false;
      await download.emit('click');
      const resumed = panel.reads.filter(([id]) => id === 7).slice(reads);
      assert.deepEqual(resumed.slice(0, 3), [[7, 0], [7, 3584], [7, 4096]]);
      assert.deepEqual(panel.writes.filter(([kind]) => kind === 'ACK'), [['ACK', 8], ['ACK', 7]]);
      assert.deepEqual(Buffer.from(await panel.archive.find(({ id }) => id === 7).blob.arrayBuffer()), original);
      assert.equal(await checkpoints.get(key), undefined);
    });
  }
});

test('a fresh page resumes after the last persisted complete window', async () => {
  const checkpoints = checkpointFixture();
  const original = recording(0x35);
  const key = { deviceId: 'S3', id: 7, bytes: original.length };
  const abandoned = makePanel({ checkpoints });
  abandoned.files.set(7, original);
  await abandoned.connect({ interruptAt: 4096 });
  await until(() => abandoned.windows.length === 2, 'the first page did not receive the interrupted window');
  const saved = await checkpoints.get(key);
  assert.equal(saved?.received, 4096);
  assert.deepEqual(Buffer.from(await saved.blob.arrayBuffer()), original.subarray(0, 4096));
  assert.deepEqual(checkpoints.attempts.map(({ offset, length }) => [offset, length]), [[0, 4096]]);
  assert.deepEqual(abandoned.writes, []);

  const reopened = makePanel({ checkpoints });
  reopened.files.set(7, original);
  await reopened.connect();
  await until(() => reopened.writes.length === 3 && checkpoints.removals.length, 'the fresh page did not finish the saved download');
  assert.ok(reopened.reads.some(([id, offset]) => id === 7 && offset === 0));
  assert.ok(reopened.reads.some(([id, offset]) => id === 7 && offset > 0 && offset + 512 >= 4096));
  assert.deepEqual(reopened.windows, [[7, 4096], [7, 8192]]);
  assert.deepEqual(reopened.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
  assert.deepEqual(Buffer.from(await reopened.archive[0].blob.arrayBuffer()), original);
  assert.equal(reopened.el('audio-delete').disabled, true);
  assert.equal(await checkpoints.get(key), undefined);
  assert.deepEqual(checkpoints.removals, [saved.token]);
});

test('a mismatched cached tail restarts the reused device recording ID from the beginning', async () => {
  const checkpoints = checkpointFixture();
  const original = recording(0x31, 3500);
  const replacement = recording(0x32, 3500);
  assert.equal(original.length, replacement.length);
  assert.deepEqual(original.subarray(0, 512), replacement.subarray(0, 512));
  assert.notDeepEqual(original.subarray(4064, 4096), replacement.subarray(4064, 4096));
  const key = { deviceId: 'S3', id: 7, bytes: original.length };
  const abandoned = makePanel({ checkpoints });
  abandoned.files.set(7, original);
  await abandoned.connect({ interruptAt: 4096 });
  await until(() => abandoned.windows.length === 2, 'the original checkpoint was not reached');
  const previous = await checkpoints.get(key);
  assert.equal(previous?.received, 4096);

  const reopened = makePanel({ checkpoints });
  reopened.files.set(7, replacement);
  await reopened.connect();
  await until(() => reopened.writes.length === 3 && checkpoints.removals.length >= 2,
    'the replacement clip was not archived and acknowledged');
  assert.deepEqual(reopened.windows[0], [7, 0]);
  assert.equal(checkpoints.removals[0], previous.token);
  assert.notEqual(checkpoints.attempts[1].token, previous.token);
  assert.deepEqual(Buffer.from(await reopened.archive[0].blob.arrayBuffer()), replacement);
  assert.equal(await checkpoints.get(key), undefined);
});

test('manual downloads from legacy GATT transfer accumulate and resume a checkpoint', async () => {
  const checkpoints = checkpointFixture();
  const original = recording(0x39);
  const key = { deviceId: 'S3', id: 7, bytes: original.length };
  const abandoned = makePanel({ checkpoints, autoReceive: false });
  abandoned.files.set(7, original);
  await abandoned.connect({ legacy: true, interruptAt: 4096 });
  await until(() => !abandoned.el('audio-download').disabled, 'legacy manual download was not available');
  await abandoned.el('audio-download').emit('click');
  assert.equal((await checkpoints.get(key))?.received, 4096);
  assert.deepEqual(checkpoints.attempts.map(({ offset, length }) => [offset, length]), [[0, 4096]]);

  const reopened = makePanel({ checkpoints, autoReceive: false });
  reopened.files.set(7, original);
  await reopened.connect({ legacy: true });
  await until(() => !reopened.el('audio-download').disabled, 'legacy manual resume was not available');
  assert.deepEqual(reopened.reads, []);
  await reopened.el('audio-download').emit('click');
  assert.deepEqual(reopened.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
  assert.equal(reopened.reads[0][1], 0);
  assert.ok(reopened.reads[1][1] > 0 && reopened.reads[1][1] < 4096);
  assert.ok(reopened.reads.slice(2).every(([id, offset]) => id === 7 && offset >= 4096));
  assert.deepEqual(Buffer.from(await reopened.archive[0].blob.arrayBuffer()), original);
});

test('checkpoint write failure still permits verified archive and acknowledgement', async () => {
  const checkpoints = checkpointFixture({ failAppend: true });
  const panel = makePanel({ checkpoints });
  const original = recording(0x99);
  panel.files.set(7, original);
  await panel.connect();
  await until(() => panel.writes.length === 3, 'checkpoint quota failure interrupted a normal download');
  assert.ok(checkpoints.attempts.length);
  assert.deepEqual(panel.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
  assert.deepEqual(Buffer.from(await panel.archive[0].blob.arrayBuffer()), original);
  assert.equal(await checkpoints.get({ deviceId: 'S3', id: 7, bytes: original.length }), undefined);
});

test('a bad combined Ogg file restarts once and records a new checkpoint', async () => {
  const checkpoints = checkpointFixture();
  const original = recording(0x61, 1000, 4550);
  const replacement = recording(0x62, 1000, 4550);
  const key = { deviceId: 'S3', id: 7, bytes: original.length };
  assert.equal(original.length, replacement.length);
  assert.deepEqual(original.subarray(0, 512), replacement.subarray(0, 512));
  assert.deepEqual(original.subarray(3584, 4096), replacement.subarray(3584, 4096));
  assert.notDeepEqual(original.subarray(512, 3584), replacement.subarray(512, 3584));
  const abandoned = makePanel({ checkpoints });
  abandoned.files.set(7, original);
  await abandoned.connect({ interruptAt: 4096 });
  await until(() => abandoned.windows.length === 2, 'initial download did not reach its first checkpoint');
  const previous = await checkpoints.get(key);
  assert.equal(previous?.received, 4096);

  const retries = makePanel({ checkpoints });
  retries.files.set(7, replacement);
  await retries.connect({ interruptAt: (offset, request) => offset === 4096 && request >= 4 });
  await until(() => retries.windows.length === 4, 'checkpoint became unusable without a retry');
  assert.deepEqual(retries.windows, [[7, 4096], [7, 8192], [7, 0], [7, 4096]]);
  assert.deepEqual(retries.writes, []);
  const recovered = await checkpoints.get(key);
  assert.equal(recovered?.received, 4096);
  assert.notEqual(recovered?.token, previous.token);
  assert.deepEqual(checkpoints.removals, [previous.token]);
  assert.deepEqual(Buffer.from(await recovered.blob.arrayBuffer()), replacement.subarray(0, 4096));

  const completed = makePanel({ checkpoints });
  completed.files.set(7, replacement);
  await completed.connect();
  await until(() => completed.writes.length === 3, 'the corrected checkpoint did not finish');
  assert.deepEqual(completed.windows, [[7, 4096], [7, 8192]]);
  assert.deepEqual(Buffer.from(await completed.archive[0].blob.arrayBuffer()), replacement);
});

test('a fresh page archives a complete checkpoint without requesting a data window', async () => {
  const checkpoints = checkpointFixture();
  const original = recording(0x42);
  const key = { deviceId: 'S3', id: 7, bytes: original.length };
  const abandoned = makePanel({ checkpoints, saveToArchive: async () => { throw new Error('Archive quota exceeded'); } });
  abandoned.files.set(7, original);
  await abandoned.connect();
  await until(() => abandoned.writes.length === 1 && !abandoned.el('audio-download').disabled,
    'the archive failure did not preserve the completed file');
  const saved = await checkpoints.get(key);
  assert.equal(saved?.received, original.length);
  assert.deepEqual(Buffer.from(await saved.blob.arrayBuffer()), original);
  assert.deepEqual(abandoned.writes, [['ARCHIVE START', 7]]);

  const reopened = makePanel({ checkpoints });
  reopened.files.set(7, original);
  await reopened.connect();
  await until(() => reopened.writes.length === 3 && checkpoints.removals.length, 'completed checkpoint was not archived');
  assert.deepEqual(reopened.windows, []);
  assert.deepEqual(reopened.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
  assert.deepEqual(Buffer.from(await reopened.archive[0].blob.arrayBuffer()), original);
  assert.equal(await checkpoints.get(key), undefined);
});

test('storage and acknowledgement failures both leave a manual export', async () => {
  for (const failure of ['storage', 'receipt']) {
    const panel = makePanel(failure === 'storage'
      ? { saveToArchive: async () => { throw new Error('Quota exceeded'); } }
      : { failReceipt: true });
    const original = recording(0xcc);
    panel.files.set(7, original);
    await panel.connect();
    await until(() => panel.writes.length > 0 && !panel.el('audio-download').disabled,
      `${failure} did not end with a manual retry`);
    assert.deepEqual(panel.writes, failure === 'storage'
      ? [['ARCHIVE START', 7]] : [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
    assert.equal(panel.el('audio-delete').disabled, true);
    assert.equal(panel.el('audio-save').hidden, false);
    assert.deepEqual(Buffer.from(await panel.preview().arrayBuffer()), original);
  }
});

test('reports the exact archived clip only after commit even when the BLE link has closed', async () => {
  const committing = deferred();
  const release = deferred();
  const emitted = [];
  const original = recording(0x83);
  const panel = makePanel({
    async saveToArchive() {
      committing.resolve();
      await release.promise;
    },
    onArchived(clip, writes) { emitted.push({ clip, writes: [...writes] }); },
  });
  panel.files.set(9, original);
  await panel.connect();
  await committing.promise;
  assert.deepEqual(emitted, []);
  panel.disconnect();
  release.resolve();
  await until(() => emitted.length === 1, 'the committed archive did not report its memo input');
  const { clip, writes } = emitted[0];
  assert.deepEqual(writes, [['ARCHIVE START', 9], ['ARCHIVE COMMIT', 9]]);
  assert.equal(clip.deviceId, 'S3');
  assert.equal(clip.id, 9);
  assert.equal(clip.digest, createHash('sha256').update(original).digest('hex'));
  assert.equal(clip.archiveKey, JSON.stringify(['S3', 9, clip.digest]));
  assert.equal(clip.key, JSON.stringify(['S3', 9, clip.digest, 3, null]));
  assert.deepEqual(Buffer.from(await clip.blob.arrayBuffer()), original);
});

test('one failed acknowledgement does not block new or older clips and remains retryable without downloading again', async () => {
  let fail = true;
  const panel = makePanel({ failReceipt: (id) => id === 8 && fail });
  panel.files.set(7, recording(0xa1));
  panel.files.set(8, recording(0xa2));
  await panel.connect();
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 8), 'initial ACK did not run');
  panel.files.set(9, recording(0xa3));
  panel.notify();
  await until(() => panel.writes.some(([kind, id]) => kind === 'ACK' && id === 9) &&
    panel.writes.some(([kind, id]) => kind === 'ACK' && id === 7) && !panel.el('audio-download').disabled,
  'the failed ACK blocked other recordings');
  assert.deepEqual(panel.archive.map(({ id }) => id).sort(), [7, 8, 9]);
  assert.equal(panel.writes.filter(([kind, id]) => kind === 'ACK' && id === 8).length, 1);
  const select = panel.el('audio-clips');
  const failedOption = select.options.find(({ value }) => Number(value) === 8);
  assert.match(failedOption.textContent, /待设备确认/);
  select.value = '8';
  select.emit('change');
  await until(() => /待设备确认/.test(panel.el('audio-clip-info').textContent), 'retry state was not shown');
  assert.equal(panel.el('audio-download').textContent, '重试设备确认');
  assert.equal(panel.el('audio-delete').disabled, true);

  const windows = panel.windows.length;
  const reads = panel.reads.length;
  fail = false;
  await panel.el('audio-download').emit('click');
  assert.equal(panel.windows.length, windows);
  assert.equal(panel.reads.length, reads);
  assert.deepEqual(panel.writes.at(-1), ['ACK', 8]);
  assert.doesNotMatch(failedOption.textContent, /待设备确认/);
  assert.equal(panel.el('audio-delete').disabled, false);
});

test('USB capture defers every pending receipt and confirms them when 0005 readback reports idle', async () => {
  const timers = controlledTimers();
  let busy = true;
  const panel = makePanel({ timers, usbCapture: () => busy });
  const recordings = new Map([[7, recording(0x31)], [8, recording(0x32)]]);
  for (const [id, bytes] of recordings) panel.files.set(id, bytes);
  await panel.connect();
  const download = panel.el('audio-download');
  await until(() => panel.archive.length === 2 && !download.disabled, 'BLE did not finish both downloads during USB capture');
  assert.deepEqual(panel.receiptCommands, [], 'no receipt write during active USB capture');
  assert.match(panel.el('audio-transfer-status').textContent, /USB.*结束后/);
  assert.equal(download.textContent, '检查 USB 录音状态');
  assert.equal(panel.el('audio-delete').disabled, true);
  for (const { id, blob } of panel.archive) {
    assert.deepEqual(Buffer.from(await blob.arrayBuffer()), recordings.get(id));
  }
  const windows = panel.windows.slice();
  const reads = panel.reads.slice();

  // Receipt recovery must finish already archived recordings even with automatic receive disabled.
  const automatic = panel.el('audio-auto-receive');
  automatic.checked = false;
  automatic.emit('change');
  busy = false;
  timers.fire(12000);
  await until(() => panel.receipts.size === 2 && !download.disabled, 'the released USB capture did not flush the receipts');
  panel.notify();
  panel.notify();
  await panel.enqueueGatt(async () => {});
  assert.deepEqual(panel.receiptCommands.slice().sort(), [7, 8]);
  assert.deepEqual(panel.windows, windows);
  assert.deepEqual(panel.reads, reads);
  assert.equal(panel.archive.length, 2);
});

async function deferUsbReceipt(panel, content) {
  panel.files.set(7, content);
  await panel.connect({ clipDigest: clipDigestResponse });
  const download = panel.el('audio-download');
  await until(() => download.disabled === false, 'recording was not available during USB capture');
  await download.emit('click');
  assert.equal(download.textContent, '检查 USB 录音状态');
  assert.equal(panel.archive.length, 1);
  assert.deepEqual(panel.receiptCommands, []);
  panel.disconnect();
}

test('a USB-deferred receipt survives reconnect and reload without fetching any audio again', async (t) => {
  for (const reloaded of [false, true]) {
    await t.test(reloaded ? 'same-tab reload with Auto off' : 'reconnect with Auto on and storage unavailable', async () => {
      let busy = true;
      const receiptStorage = reloaded ? new Map() : null;
      const options = { autoReceive: false, usbCapture: () => busy, receiptStorage };
      const first = makePanel(options);
      const content = recording(0x41);
      await deferUsbReceipt(first, content);
      let next = first;
      if (reloaded) {
        const unrelated = recording(0x42);
        first.archive.push({ deviceId: 'S3', id: 6, bytes: unrelated.length,
          digest: createHash('sha256').update(unrelated).digest('hex'), blob: new Blob([unrelated]) });
        next = makePanel({ ...options, archive: first.archive });
        next.files.set(6, unrelated);
        next.files.set(7, content);
      } else {
        next.el('audio-auto-receive').checked = true;
        next.el('audio-auto-receive').emit('change');
      }
      const windows = next.windows.slice();
      const reads = next.reads.slice();
      const attempts = next.archiveAttempts.length;
      const queries = next.digestQueries.length;

      await next.connect({ clipDigest: clipDigestResponse });
      const download = next.el('audio-download');
      await until(() => !download.disabled && download.textContent === '检查 USB 录音状态', 'the deferred receipt was not restored');
      assert.deepEqual(next.receiptCommands, [], 'the new link still respects active USB capture');
      busy = false;
      next.notify();
      next.notify();
      await until(() => next.receipts.has(7) && !download.disabled, 'the restored receipt was not sent after USB capture');
      assert.deepEqual(next.receiptCommands, [7]);
      assert.deepEqual(next.digestQueries.slice(queries), [7], 'only the previously deferred recording needs identity verification');
      assert.deepEqual(next.windows, windows);
      assert.deepEqual(next.reads, reads);
      assert.equal(next.archiveAttempts.length, attempts);
      assert.equal(next.el('audio-delete').disabled, true, 'a receipt alone does not authorize board deletion');
      if (receiptStorage) assert.equal(receiptStorage.size, 0);
    });
  }
});

test('USB receipt recovery verifies the original board fingerprint and the exact local archive', async (t) => {
  for (const changed of ['board', 'fingerprint', 'local archive', 'legacy firmware']) {
    await t.test(changed, async () => {
      let busy = true;
      const receiptStorage = new Map();
      const panel = makePanel({ autoReceive: false, usbCapture: () => busy, receiptStorage });
      const content = recording(0x43);
      await deferUsbReceipt(panel, content);
      busy = false;
      if (changed === 'local archive') panel.archive.splice(0);
      if (changed === 'fingerprint') panel.files.set(7, recording(0x44));
      const windows = panel.windows.slice();
      const queries = panel.digestQueries.length;
      await panel.connect({ deviceId: changed === 'board' ? 'Other-S3' : 'S3',
        clipDigest: changed === 'legacy firmware' ? undefined : clipDigestResponse });
      const download = panel.el('audio-download');
      await until(() => download.disabled === false && download.textContent === '蓝牙下载', 'ordinary manual download did not remain available');
      assert.deepEqual(panel.digestQueries.slice(queries), changed === 'board' ? [] : [7]);
      assert.deepEqual(panel.receiptCommands, []);
      assert.deepEqual(panel.windows, windows);
      assert.equal(receiptStorage.size, changed === 'legacy firmware' || changed === 'board' ? 1 : 0);
      if (changed === 'legacy firmware') {
        await download.emit('click');
        assert.deepEqual(panel.windows.slice(windows.length), [[7, 0], [7, 4096], [7, 8192]]);
        assert.deepEqual(panel.receiptCommands, [7]);
        assert.equal(receiptStorage.size, 0);
      }
    });
  }
});

test('a USB-deferred receipt that the board already applied is not written again after reconnect', async () => {
  let busy = true;
  const receiptStorage = new Map();
  const panel = makePanel({ autoReceive: false, usbCapture: () => busy, receiptStorage });
  await deferUsbReceipt(panel, recording(0x45));
  busy = false;
  panel.receipts.add(7);
  const windows = panel.windows.slice();
  const queries = panel.digestQueries.length;
  await panel.connect({ clipDigest: clipDigestResponse });
  await until(() => receiptStorage.size === 0 && !panel.el('audio-download').disabled, 'the applied receipt was not resolved');
  assert.deepEqual(panel.receiptCommands, []);
  assert.deepEqual(panel.windows, windows);
  assert.deepEqual(panel.digestQueries.slice(queries), [7]);
});

test('the pending receipt button reads status when the USB completion notification is missing', async () => {
  let busy = true;
  const panel = makePanel({ usbCapture: () => busy });
  panel.files.set(7, recording(0x36));
  await panel.connect();
  const download = panel.el('audio-download');
  await until(() => !download.disabled && panel.archive.length === 1, 'archived USB-period clip was not available');
  const windows = panel.windows.slice();
  const statusReads = panel.statusReads;

  await download.emit('click');
  assert.deepEqual(panel.receiptCommands, []);
  assert.equal(panel.statusReads, statusReads + 1);
  assert.equal(download.textContent, '检查 USB 录音状态');
  busy = false;
  await download.emit('click');
  assert.equal(panel.statusReads, statusReads + 2);
  assert.deepEqual(panel.receiptCommands, [7]);
  assert.deepEqual(panel.windows, windows);
  assert.equal(panel.receipts.has(7), true);
});

test('a failed USB-deferred receipt is left for manual retry on the same connection', async () => {
  let busy = true;
  let fail = true;
  const panel = makePanel({ usbCapture: () => busy, failReceipt: (id) => id === 7 && fail });
  panel.files.set(7, recording(0x37));
  panel.files.set(8, recording(0x47));
  await panel.connect();
  const download = panel.el('audio-download');
  await until(() => !download.disabled && panel.archive.length === 2, 'recordings were not saved during USB capture');
  const clips = panel.el('audio-clips');
  clips.value = '7';
  clips.emit('change');
  const windows = panel.windows.slice();
  busy = false;
  panel.notify();
  await until(() => panel.receiptCommands.length === 2 && !download.disabled, 'each deferred receipt did not try once');
  panel.notify();
  panel.notify();
  await panel.enqueueGatt(async () => {});
  assert.deepEqual(panel.receiptCommands.slice().sort(), [7, 8]);
  assert.equal(panel.receipts.has(8), true);
  assert.match(panel.el('audio-transfer-status').textContent, /设备确认未完成/);
  assert.equal(download.textContent, '重试设备确认');
  fail = false;
  await download.emit('click');
  assert.deepEqual(panel.receiptCommands.slice().sort(), [7, 7, 8]);
  assert.deepEqual(panel.windows, windows);
  assert.equal(panel.receipts.has(7), true);
});

test('USB completion does not acknowledge a recording removed from the local archive while waiting', async () => {
  let busy = true;
  const panel = makePanel({ usbCapture: () => busy });
  panel.files.set(7, recording(0x38));
  await panel.connect();
  const download = panel.el('audio-download');
  await until(() => !download.disabled && panel.archive.length === 1, 'recording was not saved during USB capture');
  const windows = panel.windows.slice();
  const [{ deviceId, id, digest }] = panel.archive.splice(0);
  panel.markRemoved(deviceId, id, digest);
  busy = false;
  panel.notify();
  await until(() => download.textContent === '蓝牙下载' && !download.disabled, 'missing local copy remained pending');
  assert.deepEqual(panel.receiptCommands, []);
  assert.deepEqual(panel.windows, windows);
  assert.equal(panel.el('audio-delete').disabled, true);
});

test('a USB capture starting during local receipt verification still defers the write', async () => {
  let busy = false;
  let verifying = false;
  const release = deferred();
  const panel = makePanel({ usbCapture: () => busy, beforeArchiveRead: async (_deviceId, _id, digest) => {
    if (!digest || verifying) return;
    verifying = true;
    await release.promise;
  } });
  panel.files.set(7, recording(0x39));
  await panel.connect();
  await until(() => verifying, 'download never reached the local verification');
  busy = true;
  panel.notify();
  release.resolve();
  const download = panel.el('audio-download');
  await until(() => !download.disabled, 'waiting receipt should leave the panel usable');
  assert.deepEqual(panel.receiptCommands, []);
  const windows = panel.windows.slice();
  busy = false;
  panel.notify();
  await until(() => panel.receipts.has(7), 'receipt did not resume after USB capture');
  assert.deepEqual(panel.receiptCommands, [7]);
  assert.deepEqual(panel.windows, windows);
});

test('a reconnect verifies an unacknowledged recording again before retrying the device receipt', async () => {
  let fail = true;
  const panel = makePanel({ failReceipt: () => fail });
  panel.files.set(7, recording(0xbb));
  await panel.connect();
  await until(() => panel.el('audio-download').textContent === '重试设备确认' &&
    !panel.el('audio-download').disabled, 'failed ACK was not marked');
  assert.equal(panel.el('audio-delete').disabled, true);
  panel.disconnect();
  fail = false;
  await panel.connect();
  await until(() => !panel.el('audio-delete').disabled, 'reconnect did not revalidate and acknowledge the saved clip');
  assert.deepEqual(panel.windows, [[7, 0], [7, 4096], [7, 8192], [7, 0], [7, 4096], [7, 8192]]);
  assert.equal(panel.writes.filter(([kind]) => kind === 'ACK').length, 2);
});

test('a pending acknowledgement cannot be retried after its local file is removed', async () => {
  const panel = makePanel({ failReceipt: true });
  panel.files.set(7, recording(0xbb));
  await panel.connect();
  await until(() => panel.el('audio-download').textContent === '重试设备确认' &&
    !panel.el('audio-download').disabled, 'failed ACK was not marked');
  panel.archive.length = 0;
  await panel.el('audio-download').emit('click');
  assert.equal(panel.writes.filter(([kind]) => kind === 'ACK').length, 1);
  assert.equal(panel.el('audio-download').textContent, '蓝牙下载');
  assert.match(panel.el('audio-transfer-status').textContent, /请重新下载/);
  assert.equal(panel.el('audio-delete').disabled, true);
});

test('a competing local removal lock defers the first board receipt until a retry', async () => {
  const gate = deferred();
  let removal;
  const panel = makePanel({ onArchived(clip) {
    removal = panel.withRemovalLock('S3', clip.id, clip.digest, () => gate.promise);
  } });
  panel.files.set(7, recording(0xe6));
  await panel.connect();
  const download = panel.el('audio-download');
  await until(() => !download.disabled && /另一个操作/.test(panel.el('audio-transfer-status').textContent),
    'concurrent local removal must postpone the initial receipt');
  assert.equal(download.textContent, '重试设备确认');
  assert.equal(panel.receipts.has(7), false);
  gate.resolve();
  await removal;
  await download.emit('click');
  assert.deepEqual(panel.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7], ['ACK', 7]]);
  assert.equal(panel.receipts.has(7), true);
});

test('the first board receipt rechecks the exact archive before writing', async () => {
  const panel = makePanel({ onArchived() { panel.archive.length = 0; } });
  panel.files.set(7, recording(0xe7));
  await panel.connect();
  const download = panel.el('audio-download');
  await until(() => !download.disabled && /无法确认本机录音/.test(panel.el('audio-transfer-status').textContent),
    'an archive removed before the first receipt must be detected');
  assert.deepEqual(panel.writes, [['ARCHIVE START', 7], ['ARCHIVE COMMIT', 7]]);
  assert.equal(panel.receipts.has(7), false);
  assert.equal(download.textContent, '蓝牙下载');
});

test('unavailable IndexedDB stops automatic receive and permits manual export without ACK', async () => {
  const panel = makePanel({ archiveUnavailable: true });
  const original = recording(0xbc);
  panel.files.set(7, original);
  await panel.connect();
  await until(() => /录音库不可用/.test(panel.el('audio-transfer-status').textContent),
    'an unavailable archive did not stop automatic receive');
  assert.deepEqual(panel.windows, []);
  assert.deepEqual(panel.writes, []);
  assert.equal(panel.el('audio-download').disabled, false);

  await panel.el('audio-download').emit('click');
  assert.deepEqual(panel.writes, [['ARCHIVE START', 7]]);
  assert.equal(panel.el('audio-delete').disabled, true);
  assert.deepEqual(Buffer.from(await panel.preview().arrayBuffer()), original);
});

test('serializes pending clips even when the directory changes during an archive commit', async () => {
  const commit = deferred();
  const panel = makePanel({ saveToArchive: (entry) => entry.id === 8 ? commit.promise : undefined });
  panel.files.set(7, recording(0xa1));
  panel.files.set(8, recording(0xa2));
  await panel.connect();
  try {
    await until(() => panel.writes.length > 0, 'the newest recording never reached the archive');
    assert.deepEqual(panel.writes, [['ARCHIVE START', 8]]);
    panel.files.set(9, recording(0xa3));
    panel.notify();
    await until(() => panel.el('audio-status').textContent.startsWith('3 段'), 'directory notification was not processed');
    assert.deepEqual(panel.writes, [['ARCHIVE START', 8]]);
    assert.deepEqual(panel.windows.map(([id]) => id), [8, 8, 8]);
  } finally {
    commit.resolve();
  }
  await until(() => panel.writes.length >= 9, 'some pending clips did not finish');
  assert.deepEqual(panel.writes, [8, 9, 7].flatMap((id) => [['ARCHIVE START', id], ['ARCHIVE COMMIT', id], ['ACK', id]]));
  assert.deepEqual(panel.windows.filter(([, offset]) => offset === 0).map(([id]) => id), [8, 9, 7]);
});

test('an older link receipt and cached copy never authorize deletion on reconnect', async () => {
  const panel = makePanel();
  const original = recording(0xdd);
  panel.files.set(7, original);
  await panel.connect();
  await until(() => !panel.el('audio-delete').disabled, 'the initial recording never became removable');

  panel.disconnect();
  await panel.connect();
  await until(() => panel.reads.length === 2 && !panel.el('audio-download').disabled,
    'reconnect did not finish checking the cached copy');
  assert.deepEqual(panel.reads, [[7, 0], [7, original.length - 32]]);
  assert.deepEqual(panel.windows, [[7, 0], [7, 4096], [7, 8192]]);
  assert.equal(panel.el('audio-delete').disabled, true);

  await panel.el('audio-download').emit('click');
  assert.deepEqual(panel.windows.slice(3), [[7, 0], [7, 4096], [7, 8192]]);
  assert.equal(panel.el('audio-delete').disabled, false);
  assert.equal(panel.archive.length, 1);
});

async function archiveClipBeforeReconnect(panel) {
  panel.files.set(7, recording(0x4e));
  await panel.connect({ clipDigest: clipDigestResponse });
  const download = panel.el('audio-download');
  await until(() => !download.disabled, 'the board clip became available');
  await download.emit('click');
  assert.equal(panel.receipts.has(7), true);
  panel.disconnect();
}

test('verifying a saved backup on reconnect authorizes only the existing physical cleanup flow', async () => {
  let mode = 0;
  const timers = controlledTimers();
  const panel = makePanel({ autoReceive: false, timers,
    storageAccess: () => mode ? { mode, reclaimBefore: 8 } : { mode }, readDeletion: async () => deletionReport(0) });
  await archiveClipBeforeReconnect(panel);
  mode = 2;
  await panel.connect({ clipDigest: clipDigestResponse });
  const verify = panel.el('audio-verify-backup');
  const remove = panel.el('audio-delete');
  await until(() => verify.disabled === false, 'the previous device receipt did not show the backup action');
  assert.equal(remove.disabled, true);
  const windows = panel.windows.slice();
  const reads = panel.reads.slice();
  const fingerprints = panel.digestQueries.length;
  const receipts = panel.receiptReads.length;

  await verify.emit('click');
  assert.equal(remove.disabled, false);
  assert.equal(verify.hidden, true);
  assert.match(panel.el('audio-transfer-status').textContent, /已核对本机备份/);
  assert.deepEqual(panel.digestQueries.slice(fingerprints), [7]);
  assert.deepEqual(panel.receiptReads.slice(receipts), [7]);
  assert.deepEqual(panel.receiptCommands, [7], 'backup verification cannot create a receipt');
  assert.deepEqual(panel.commands, [], 'backup verification cannot request deletion');
  assert.deepEqual(panel.windows, windows);
  assert.deepEqual(panel.reads, reads);
  assert.equal(panel.archiveAttempts.length, 1);

  await remove.emit('click');
  await until(() => panel.commands.length === 1, 'explicit cleanup did not reach the device');
  assert.deepEqual(panel.digestQueries.slice(fingerprints), [7, 7], 'deletion rechecks the fingerprint under its removal lock');
  const command = Buffer.from(panel.commands[0]);
  assert.deepEqual([...command.subarray(0, 2)], [1, 14]);
  assert.equal(command.readUInt32LE(2), 7);
  const token = command.readUInt32LE(6);
  panel.notifyDeletion(deletionReport(1, 7, token));
  assert.equal(panel.el('audio-delete-cancel').hidden, false);
  panel.notifyDeletion(deletionReport(3, 7, token));
  assert.equal(panel.el('audio-delete-cancel').hidden, true);
});

test('backup verification rejects unsupported or different fingerprints, altered bytes, and lost board receipts', async (t) => {
  for (const failure of ['missing digest', 'different recording', 'corrupt local blob', 'missing receipt']) {
    await t.test(failure, async () => {
      const panel = makePanel({ autoReceive: false });
      await archiveClipBeforeReconnect(panel);
      const wrongAudio = recording(0x4f);
      if (failure === 'different recording') panel.files.set(7, wrongAudio);
      if (failure === 'corrupt local blob') panel.archive[0].blob = new Blob([wrongAudio]);
      await panel.connect({ clipDigest: failure === 'missing digest' ? undefined : clipDigestResponse });
      const verify = panel.el('audio-verify-backup');
      const remove = panel.el('audio-delete');
      await until(() => !verify.disabled, 'the backup action was not available');
      if (failure === 'missing receipt') panel.receipts.delete(7);
      const windows = panel.windows.slice();
      await verify.emit('click');
      assert.equal(remove.disabled, true);
      assert.deepEqual(panel.commands, []);
      assert.deepEqual(panel.receiptCommands, [7]);
      assert.deepEqual(panel.windows, windows, 'the explicit check never starts a download');
      assert.match(panel.el('audio-transfer-status').textContent, /重新下载后再清理/);

      const download = panel.el('audio-download');
      assert.equal(download.textContent, '蓝牙下载');
      assert.equal(download.disabled, false);
      await download.emit('click');
      assert.deepEqual(panel.windows.slice(windows.length), [[7, 0], [7, 4096], [7, 8192]]);
      assert.equal(remove.disabled, false);
    });
  }
});

test('cleanup rechecks actual local bytes after a successful backup verification', async () => {
  const panel = makePanel({ autoReceive: false, timers: controlledTimers() });
  await archiveClipBeforeReconnect(panel);
  await panel.connect({ clipDigest: clipDigestResponse });
  const verify = panel.el('audio-verify-backup');
  const remove = panel.el('audio-delete');
  await until(() => !verify.disabled, 'waiting for a delivered clip');
  await verify.emit('click');
  assert.equal(remove.disabled, false);
  panel.archive[0].blob = new Blob([recording(0x51)]);
  await remove.emit('click');
  await until(() => !verify.disabled && remove.disabled, 'the earlier proof survived a change to the local backup');
  assert.deepEqual(panel.commands, []);
  assert.match(panel.el('audio-delete-status').textContent, /备份或板端录音已变化/);
});

test('an in-flight backup check cannot authorize cleanup on a different BLE connection', async () => {
  const finishRead = deferred();
  let holdRead = false;
  let reading = false;
  const panel = makePanel({ autoReceive: false, beforeArchiveRead: async (deviceId, _id, digest) => {
    if (holdRead && deviceId === 'S3' && digest) {
      reading = true;
      await finishRead.promise;
    }
  } });
  await archiveClipBeforeReconnect(panel);
  await panel.connect({ clipDigest: clipDigestResponse });
  const verify = panel.el('audio-verify-backup');
  await until(() => !verify.disabled, 'the old board has a verifiable backup');
  holdRead = true;
  const verifying = verify.emit('click');
  await until(() => reading, 'backup verification did not begin');
  panel.disconnect();
  await panel.connect({ deviceId: 'Different-S3', clipDigest: clipDigestResponse });
  await until(() => !verify.disabled, 'the new board exposed its entry');
  finishRead.resolve();
  await verifying;
  assert.equal(panel.el('audio-delete').disabled, true);
  assert.deepEqual(panel.commands, []);
});

function deletionReport(state, id = 0, token = 0) {
  const result = new DataView(new ArrayBuffer(14));
  result.setUint8(0, 1);
  result.setUint8(1, state);
  result.setUint32(2, id, true);
  result.setUint32(6, token, true);
  return result;
}

test('cleanup readback opens physical confirmation after its waiting notification is lost', async () => {
  const timers = controlledTimers();
  let report = deletionReport(0);
  let reads = 0;
  const panel = makePanel({ timers, async readDeletion() { reads++; return report; } });
  panel.files.set(7, recording(0xde));
  await panel.connect();
  const remove = panel.el('audio-delete');
  const cancel = panel.el('audio-delete-cancel');
  await until(() => !remove.disabled, 'local copy and device receipt must permit cleanup');
  await remove.emit('click');
  await until(() => [...timers.pending.values()].includes(500), 'waiting readback should be retried');
  assert.equal(cancel.hidden, true);
  const token = view(Uint8Array.from(panel.commands[0])).getUint32(6, true);
  report = deletionReport(1, 7, token ^ 1);
  timers.fire(500);
  await until(() => [...timers.pending.values()].includes(1500), 'unrelated report should not end the readback');
  assert.equal(cancel.hidden, true);
  report = deletionReport(1, 7, token);
  timers.fire(1500);
  await until(() => !cancel.disabled, 'matched waiting state should open instructions and cancellation');
  assert.equal(reads, 3);
  assert.match(panel.el('audio-delete-status').textContent, /15 秒内完成确认/);
  assert.deepEqual(panel.commands.map((packet) => packet[1]), [14]);
  const key = ['S3', 7, panel.archive[0].digest];
  await remove.emit('click');
  await assert.rejects(panel.withRemovalLock(...key, async () => {}), { name: 'RecordingRemovalBusyError' });
  assert.deepEqual(panel.commands.map((packet) => packet[1]), [14]);

  report = deletionReport(3, 7, token);
  await cancel.emit('click');
  await until(() => panel.el('audio-delete-status').textContent === '已取消删除。', 'cancellation should finish');
  assert.equal(await panel.withRemovalLock(...key, async () => 'available'), 'available');
  assert.deepEqual(panel.commands.map((packet) => packet[1]), [14, 15]);
  assert.equal(timers.pending.size, 0);
  assert.equal(panel.archive[0].id, 7);
});

test('the physical deletion result recovers the catalog when the separate audio state is lost', async (t) => {
  for (const result of ['deleted', 'failed']) {
    await t.test(result, async () => {
      const timers = controlledTimers();
      const panel = makePanel({ timers, autoReceive: false, storageAccess: () => ({ mode }),
        readDeletion: async () => deletionReport(0) });
      let mode = 0;
      let failures = 0;
      let initialStatus;
      let returnStale = false;
      panel.files.set(7, recording(0xe7));
      panel.files.set(8, recording(0xe8));
      await panel.connect({
        directoryMarker: view(Uint8Array.of(1)),
        readStatus(value) {
          initialStatus ??= value;
          if (failures > 0) {
            failures--;
            if (result === 'failed' && failures === 1) return new DataView(new ArrayBuffer(1));
            throw new Error('Audio status temporarily unavailable');
          }
          if (returnStale) {
            returnStale = false;
            return initialStatus;
          }
          return value;
        },
      });
      const download = panel.el('audio-download');
      const clips = panel.el('audio-clips');
      const retry = panel.el('audio-directory-retry');
      const remove = panel.el('audio-delete');
      await until(() => !download.disabled && clips.value === '8', 'the two audio clips should be available');
      await download.emit('click');
      await until(() => !remove.disabled, 'the local archive should permit requesting deletion');
      await remove.emit('click');
      await until(() => panel.commands.length === 1, 'the deletion should have reached the board once');
      const token = Buffer.from(panel.commands[0]).readUInt32LE(6);
      panel.notifyDeletion(deletionReport(1, 8, token));
      assert.equal(panel.el('audio-delete-cancel').hidden, false);

      // SPIFFS can hide the file even when its removal reports a failure.
      panel.files.delete(8);
      failures = result === 'deleted' ? 1 : 3;
      returnStale = result === 'deleted';
      mode = result === 'deleted' ? 0 : 1;
      const terminal = deletionReport(result === 'deleted' ? 2 : 5, 8, token);
      terminal.setUint32(10, 0x102, true);
      panel.notifyDeletion(terminal);
      const label = result === 'deleted' ? '已删除板上的录音 8。' : '删除失败 · 错误 0x102。';
      assert.equal(panel.el('audio-delete-status').textContent, label);
      const fire = async (delay) => {
        await until(() => [...timers.pending.values()].includes(delay), 'status or catalog should retry');
        assert.ok(download.disabled, 'the old catalog must stay disabled during recovery');
        timers.fire(delay);
      };
      await fire(500);
      await fire(1500);
      if (result === 'failed') {
        await until(() => !retry.disabled, 'a persistent state error should offer manual retry');
        assert.deepEqual(clips.options.map(({ value }) => value), ['8', '7']);
        assert.deepEqual(panel.directoryCursors, [0], 'unverified status must not settle the catalog');
        retry.emit('click');
      }
      await until(() => !download.disabled && clips.value === '7', 'status readback should restore the remaining clip');
      assert.equal(panel.statusReads, 4 + Number(result === 'failed'));
      assert.deepEqual(clips.options.map(({ value }) => value), ['7']);
      assert.ok(panel.el('audio-directory-status').hidden && retry.hidden);
      assert.equal(panel.el('audio-delete-status').textContent, label);
      assert.equal(panel.commands.length, 1);
      assert.deepEqual(panel.archive.map(({ id }) => id), [8]);
      assert.equal(panel.el('audio-record').disabled, result === 'failed');
    });
  }
});

test('cleanup polling stops on disconnect and cannot prompt confirmation on the new link', async () => {
  const timers = controlledTimers();
  let report = deletionReport(0);
  let reads = 0;
  const panel = makePanel({ timers, async readDeletion() { reads++; return report; } });
  panel.files.set(7, recording(0xdf));
  await panel.connect();
  const remove = panel.el('audio-delete');
  await until(() => !remove.disabled, 'local copy and device receipt must permit cleanup');
  await remove.emit('click');
  await until(() => [...timers.pending.values()].includes(500), 'waiting readback should be retried');
  panel.disconnect();
  assert.equal([...timers.pending.values()].includes(500), false);
  const token = view(Uint8Array.from(panel.commands[0])).getUint32(6, true);
  report = deletionReport(1, 7, token);
  await panel.connect();
  await until(() => reads === 2, 'one read on the new link can still retrieve a terminal result');
  assert.equal(panel.el('audio-delete-cancel').hidden, true);
  assert.match(panel.el('audio-delete-status').textContent, /重连后查看删除结果/);
  assert.equal([...timers.pending.values()].includes(500), false);
  assert.deepEqual(panel.commands.map((packet) => packet[1]), [14]);
});

test('board cleanup skips verification and the command when another page holds the recording lock', async () => {
  const panel = makePanel({ timers: controlledTimers() });
  panel.files.set(7, recording(0xe1));
  await panel.connect();
  const remove = panel.el('audio-delete');
  await until(() => !remove.disabled, 'local copy and device receipt must permit cleanup');
  const count = panel.archiveReads.length;
  await panel.withRemovalLock('S3', 7, panel.archive[0].digest, async () => {
    await remove.emit('click');
    await until(() => /另一个页面/.test(panel.el('audio-delete-status').textContent), 'busy result must reach the UI');
  });
  assert.equal(panel.archiveReads.length, count);
  assert.deepEqual(panel.commands, []);
  assert.equal(remove.disabled, false);
});

test('changing selection during local verification releases the cleanup lock and prevents the board write', async () => {
  const blocked = deferred();
  let verify = false;
  let checking = false;
  const panel = makePanel({ timers: controlledTimers(), beforeArchiveRead() {
    if (verify) {
      checking = true;
      return blocked.promise;
    }
  } });
  panel.files.set(7, recording(0xe2));
  panel.files.set(8, recording(0xe3));
  await panel.connect();
  const remove = panel.el('audio-delete');
  const clips = panel.el('audio-clips');
  await until(() => !remove.disabled && panel.archive.length === 2, 'both recordings must be saved');
  const id = Number(clips.value);
  const key = ['S3', id, panel.archive.find((entry) => entry.id === id).digest];
  verify = true;
  await remove.emit('click');
  await until(() => checking, 'cleanup must verify while locked');
  await assert.rejects(panel.withRemovalLock(...key, async () => {}), { name: 'RecordingRemovalBusyError' });
  clips.value = String(id === 7 ? 8 : 7);
  await clips.emit('change');
  await until(() => !panel.isRemovalLocked(...key), 'selection change must release the lock');
  assert.equal(await panel.withRemovalLock(...key, async () => 'available'), 'available');
  blocked.resolve();
  await panel.enqueueGatt(() => {});
  assert.deepEqual(panel.commands, []);
});

test('a disconnected cleanup whose BLE status read never settles releases the lock at expiry', async () => {
  const timers = controlledTimers();
  const queued = deferred();
  const blocked = deferred();
  let reading = false;
  const panel = makePanel({ timers, readDeletion() { reading = true; return blocked.promise; } });
  panel.files.set(7, recording(0xe4));
  await panel.connect();
  const remove = panel.el('audio-delete');
  await until(() => !remove.disabled, 'local copy and device receipt must permit cleanup');
  void panel.enqueueGatt(() => queued.promise);
  await remove.emit('click');
  const initialTimer = [...timers.pending].find(([, delay]) => delay === 18000)?.[0];
  assert.ok(initialTimer);
  assert.equal([...timers.pending.values()].includes(17500), false);
  queued.resolve();
  await until(() => reading, 'board result read must be pending');
  assert.equal(timers.pending.has(initialTimer), false, 'the confirmation window starts with the actual write');
  const key = ['S3', 7, panel.archive[0].digest];
  panel.disconnect();
  await assert.rejects(panel.withRemovalLock(...key, async () => {}), { name: 'RecordingRemovalBusyError' });
  timers.fire(17500);
  timers.fire(18000);
  await until(() => !panel.isRemovalLocked(...key), 'expiry must release the lock');
  assert.equal(await panel.withRemovalLock(...key, async () => 'available'), 'available');
  assert.match(panel.el('audio-delete-status').textContent, /设备未返回删除结果/);
  assert.equal(timers.pending.size, 0);
  assert.equal(panel.forcedDisconnects, 0);
  blocked.resolve(deletionReport(0));
});

test('a cleanup queued on the old link releases its lock without writing after reconnect', async () => {
  const timers = controlledTimers();
  const queued = deferred();
  const panel = makePanel({ timers });
  panel.files.set(7, recording(0xe5));
  await panel.connect();
  const remove = panel.el('audio-delete');
  await until(() => !remove.disabled, 'local copy and device receipt must permit cleanup');
  const key = ['S3', 7, panel.archive[0].digest];
  const readCount = panel.archiveReads.length;
  void panel.enqueueGatt(() => queued.promise);
  await remove.emit('click');
  await until(() => panel.archiveReads.length > readCount, 'cleanup must check the local recording');
  panel.disconnect();
  const reconnect = panel.connect();
  queued.resolve();
  await reconnect;
  await until(() => !panel.isRemovalLocked(...key), 'the unsent request must release its lock');
  assert.deepEqual(panel.commands, []);
  assert.equal(timers.pending.size, 0);
});

test('cleanup expiry closes the original link only if the write was never confirmed delivered', async (t) => {
  for (const proof of ['none', 'waiting notification', 'write acknowledgment']) {
    await t.test(proof, async () => {
      const timers = controlledTimers();
      const pendingWrite = deferred();
      const pendingRead = deferred();
      const panel = makePanel({ timers, onCommand: () => proof === 'write acknowledgment' ? undefined : pendingWrite.promise,
        readDeletion: () => pendingRead.promise });
      panel.files.set(7, recording(0xe6));
      await panel.connect();
      const remove = panel.el('audio-delete');
      await until(() => !remove.disabled, 'local copy and device receipt must permit cleanup');
      const key = ['S3', 7, panel.archive[0].digest];
      await remove.emit('click');
      await until(() => panel.commands.length === 1, 'the board write must start');
      if (proof === 'waiting notification') {
        const token = view(Uint8Array.from(panel.commands[0])).getUint32(6, true);
        panel.notifyDeletion(deletionReport(1, 7, token));
      }
      await assert.rejects(panel.withRemovalLock(...key, async () => {}), { name: 'RecordingRemovalBusyError' });
      timers.fire(17500);
      timers.fire(18000);
      await until(() => !panel.isRemovalLocked(...key), 'expiry must release the lock');
      assert.equal(panel.forcedDisconnects, Number(proof === 'none'));
      assert.equal(timers.pending.size, 0);
      pendingWrite.resolve();
      pendingRead.resolve(deletionReport(0));
    });
  }
});
