const guidePresetNames = Object.freeze(['默认 4–2–6', '矩形 4–6', '箱式 4–4–4–4']);
const observationDetailLimit = 3000;
const estimatedBreathTime = 'estimate';
const archivedBreathTime = 'archive';

function isGuidePreset(preset) {
  return Number.isInteger(preset) && preset >= 0 && preset < guidePresetNames.length;
}

function localDateKey(timestampMs) {
  const date = new Date(timestampMs);
  const year = date.getFullYear();
  if (!(year >= 0 && year <= 9999)) return;
  const month = String(date.getMonth() + 1).padStart(2, '0');
  const day = String(date.getDate()).padStart(2, '0');
  return `${String(year).padStart(4, '0')}-${month}-${day}`;
}

function createObservationStore() {
  const databaseName = 'zhihu-device-observations';
  const summaryLimit = 24;
  const recordLimit = observationDetailLimit;
  const undatedLimit = 512;
  const estimatedTimeLimit = 512;
  const memoryDevices = new Map();
  const memoryEventIds = new WeakMap();
  let memoryEventId = 0;
  let database;
  let memoryOnly = false;

  function emptyDevice(deviceId) {
    return { deviceId, breathCount: 0, validBreathCount: 0, retained: 0 };
  }

  function emptyDay(deviceId, date) {
    const presets = Array.from({ length: guidePresetNames.length + 1 }, () => ({ total: 0, valid: 0 }));
    return { deviceId, date, total: 0, valid: 0, presets };
  }

  function countDailyBreath(day, event, change = 1) {
    const preset = isGuidePreset(event.preset) ? event.preset : guidePresetNames.length;
    day.total += change;
    day.presets[preset].total += change;
    if (event.valid) {
      day.valid += change;
      day.presets[preset].valid += change;
    }
  }

  function applyObservation(device, event) {
    if (event.kind === 'emotion') {
      const sameEmotion = device.emotion === event.emotion;
      if (event.timestampMs < device.emotionAt ||
          (sameEmotion && event.timestampMs === device.emotionAt)) return 'ignored';
      device.emotionAt = event.timestampMs;
      if (sameEmotion) return 'seen';
      device.emotion = event.emotion;
    } else {
      device.breathCount += 1;
      if (event.valid) device.validBreathCount += 1;
      if (event.preset !== undefined) {
        device.presetCounts ??= [];
        const counts = device.presetCounts[event.preset] ??= { total: 0, valid: 0 };
        counts.total += 1;
        if (event.valid) counts.valid += 1;
      }
    }
    device.retained = Math.min(device.retained + 1, recordLimit);
    return 'event';
  }

  function markRecent(device, timestampMs, eventId) {
    if (device.latestAt === undefined || timestampMs >= device.latestAt) {
      device.latestAt = timestampMs;
      device.latestEventId = eventId;
    }
  }

  function newestFirst(first, second) {
    return (second.latestAt ?? -1) - (first.latestAt ?? -1) ||
      (second.latestEventId ?? 0) - (first.latestEventId ?? 0);
  }

  function deviceList(records) {
    return Array.from(records).filter((device) => device.latestAt !== undefined || device.breathCount > 0)
      .sort(newestFirst).map(({ deviceId, name, latestAt }) => ({ id: deviceId, name: name ?? '', lastSeenAt: latestAt ?? null }));
  }

  function addSequence(ranges, sequence) {
    const index = ranges.findIndex(([, end]) => end + 1 >= sequence);
    if (index < 0) {
      ranges.push([sequence, sequence]);
      return true;
    }
    const [start, end] = ranges[index];
    if (sequence >= start && sequence <= end) return false;
    if (sequence + 1 < start) {
      ranges.splice(index, 0, [sequence, sequence]);
      return true;
    }
    const last = Math.max(end, sequence);
    const next = ranges[index + 1];
    const mergeNext = next?.[0] === last + 1;
    ranges.splice(index, mergeNext ? 2 : 1, [Math.min(start, sequence), mergeNext ? next[1] : last]);
    return true;
  }

  function rememberEstimatedTime(device, bootKey, sequence, date, { valid, preset }, eventId) {
    const estimates = device.estimatedTimes ??= [];
    if (estimates.length === estimatedTimeLimit) estimates.shift();
    estimates.push({ bootKey, sequence, date, eventId, valid, preset });
  }

  function takeEstimatedTime(device, bootKey, sequence) {
    const estimates = device.estimatedTimes;
    const index = estimates?.findIndex((row) => row.bootKey === bootKey && row.sequence === sequence) ?? -1;
    if (index !== -1) return estimates.splice(index, 1)[0];
  }

  function rememberBreath(device, bootKey, previous, sequence, event, date, timeSource) {
    // Preserve floors already committed by older stores, including those with only a high-water mark.
    const floor = previous?.floor ?? previous?.sequence ?? -1;
    if (sequence <= floor) return;
    const ranges = previous?.ranges?.slice() ?? [];
    if (!previous?.ranges) for (const seen of previous?.recent ?? []) addSequence(ranges, seen);
    const undated = previous?.undated ?? [];
    if (!addSequence(ranges, sequence)) {
      if (!date) return;
      const recovered = undated.find((breath) => breath.sequence === sequence);
      if (recovered) {
        return { cursor: { floor, ranges, undated: undated.filter((breath) => breath.sequence !== sequence) }, recovered };
      }
      if (timeSource === archivedBreathTime) {
        const estimate = takeEstimatedTime(device, bootKey, sequence);
        if (estimate) return { recovered: estimate };
      }
      return;
    }
    const pending = date ? undated : [...undated.slice(1 - undatedLimit), { sequence, valid: event.valid, preset: event.preset }];
    return { cursor: { floor, ranges, undated: pending } };
  }

  function restoreCompletionTime(event, timestampMs) {
    if (event?.kind !== 'breath') return false;
    event.timestampMs = timestampMs;
    delete event.completionTimeUnknown;
    return true;
  }

  function migrateDays(events, days) {
    const totals = new Map();
    onResult(events.openCursor(), (cursor) => {
      if (!cursor) {
        for (const daily of totals.values()) days.put(daily);
        return;
      }
      const event = cursor.value;
      if (event.kind === 'breath' && isObservation(event.deviceId, event.timestampMs)) {
        const date = localDateKey(event.timestampMs);
        if (date) {
          const key = JSON.stringify([event.deviceId, date]);
          const daily = totals.get(key) ?? emptyDay(event.deviceId, date);
          countDailyBreath(daily, event);
          totals.set(key, daily);
        }
      }
      cursor.continue();
    });
  }

  function openDatabase() {
    return new Promise((resolve, reject) => {
      const request = indexedDB.open(databaseName, 2);
      let blocked = false;
      request.onblocked = () => {
        blocked = true;
        reject(new Error('Observation database is blocked'));
      };
      request.onerror = () => reject(request.error);
      request.onupgradeneeded = ({ oldVersion }) => {
        const db = request.result;
        if (oldVersion < 1) {
          db.createObjectStore('devices', { keyPath: 'deviceId' })
            .createIndex('latest', ['latestAt', 'latestEventId']);
          db.createObjectStore('boots', { keyPath: ['deviceId', 'bootKey'] });
          db.createObjectStore('events', { autoIncrement: true })
            .createIndex('byDeviceAndTime', ['deviceId', 'timestampMs']);
        }
        const days = db.createObjectStore('days', { keyPath: ['deviceId', 'date'] });
        // Overall counts include details that an older store already pruned.
        if (oldVersion === 1) migrateDays(request.transaction.objectStore('events'), days);
      };
      request.onsuccess = () => {
        const db = request.result;
        if (blocked) {
          db.close();
          return;
        }
        db.onversionchange = () => db.close();
        resolve(db);
      };
    });
  }

  function transact(db, names, mode, run) {
    return new Promise((resolve, reject) => {
      const tx = db.transaction(names, mode);
      let result;
      tx.oncomplete = () => resolve(result);
      tx.onabort = () => reject(tx.error);
      run(tx, (value) => { result = value; });
    });
  }

  function onResult(request, callback) {
    request.onsuccess = () => callback(request.result);
  }

  function eventRange(deviceId) {
    return IDBKeyRange.bound([deviceId, 0], [deviceId, Number.MAX_SAFE_INTEGER]);
  }

  function writePersistent(db, deviceId, event, bootKey, sequence, date, timeSource) {
    return transact(db, ['devices', 'boots', 'events', 'days'], 'readwrite', (tx, done) => {
      const devices = tx.objectStore('devices');
      function writeDay(breath, targetDate = date, change = 1) {
        const days = tx.objectStore('days');
        const key = [deviceId, targetDate];
        onResult(days.get(key), (saved) => {
          if (!saved && change < 0) return;
          const daily = saved ?? emptyDay(deviceId, targetDate);
          countDailyBreath(daily, breath, change);
          if (daily.total) days.put(daily);
          else days.delete(key);
        });
      }
      onResult(devices.get(deviceId), (existing) => {
        const device = existing ?? emptyDevice(deviceId);
        function write(onInserted) {
          const wasFull = device.retained === recordLimit;
          const change = applyObservation(device, event);
          done(change === 'event');
          if (change === 'ignored') return;
          if (change === 'seen') {
            markRecent(device, event.timestampMs, device.latestEventId);
            devices.put(device);
            return;
          }
          if (date) writeDay(event);
          const events = tx.objectStore('events');
          onResult(events.add({ ...event, deviceId }), (eventId) => {
            markRecent(device, event.timestampMs, eventId);
            onInserted?.(eventId);
            devices.put(device);
            if (wasFull) {
              onResult(events.index('byDeviceAndTime').openCursor(eventRange(deviceId)), (oldest) => {
                oldest?.delete();
              });
            }
          });
        }
        if (bootKey === undefined) {
          write();
          return;
        }
        const boots = tx.objectStore('boots');
        onResult(boots.get([deviceId, bootKey]), (previous) => {
          const next = rememberBreath(device, bootKey, previous, sequence, event, date, timeSource);
          if (!next) {
            done(false);
            return;
          }
          if (next.recovered) {
            const { date: previousDate, eventId } = next.recovered;
            if (next.cursor) boots.put({ deviceId, bootKey, ...next.cursor });
            if (date !== previousDate) {
              if (previousDate) writeDay(next.recovered, previousDate, -1);
              writeDay(next.recovered);
            }
            if (timeSource === estimatedBreathTime) {
              rememberEstimatedTime(device, bootKey, sequence, date, next.recovered, eventId);
            }
            devices.put(device);
            if (eventId !== undefined) {
              const events = tx.objectStore('events');
              onResult(events.get(eventId), (saved) => {
                if (saved?.deviceId === deviceId && restoreCompletionTime(saved, event.timestampMs)) events.put(saved, eventId);
              });
            }
            done(true);
          } else {
            write((eventId) => {
              if (event.completionTimeUnknown) next.cursor.undated.at(-1).eventId = eventId;
              if (timeSource === estimatedBreathTime) rememberEstimatedTime(device, bootKey, sequence, date, event, eventId);
              boots.put({ deviceId, bootKey, ...next.cursor });
            });
          }
        });
      });
    });
  }

  function readEventList(tx, deviceId, limit, done) {
    const events = [];
    const cursorRequest = tx.objectStore('events').index('byDeviceAndTime')
      .openCursor(eventRange(deviceId), 'prev');
    onResult(cursorRequest, (cursor) => {
      if (!cursor) {
        done(events);
        return;
      }
      const { deviceId: savedDeviceId, ...event } = cursor.value;
      events.push(event);
      if (events.length === limit) done(events);
      else cursor.continue();
    });
  }

  function snapshot(device, events, persistent, days = []) {
    const breathCount = device?.breathCount ?? 0;
    const validBreathCount = device?.validBreathCount ?? 0;
    const unmarked = { total: breathCount, valid: validBreathCount };
    const breathPresets = guidePresetNames.map((_, preset) => {
      const { total = 0, valid = 0 } = device?.presetCounts?.[preset] ?? {};
      unmarked.total -= total;
      unmarked.valid -= valid;
      return { total, valid };
    });
    // Old databases have only the overall counts, including pruned records.
    breathPresets.push(unmarked);
    const daily = Array.from(days, ({ date, total, valid, presets }) => ({
      date, total, valid, presets: presets.map((counts) => ({ ...counts })),
    })).sort((first, second) => second.date.localeCompare(first.date));
    return {
      persistent,
      breathCount,
      validBreathCount,
      breathPresets,
      daily,
      events,
    };
  }

  function memoryDevice(deviceId) {
    let device = memoryDevices.get(deviceId);
    if (!device) {
      device = { ...emptyDevice(deviceId), boots: new Map(), days: new Map(), events: [] };
      memoryDevices.set(deviceId, device);
    }
    return device;
  }

  function insertMemoryEvent(events, event) {
    const index = events.findIndex(({ timestampMs }) => timestampMs <= event.timestampMs);
    if (index === -1) events.push(event);
    else events.splice(index, 0, event);
  }

  function writeMemory(deviceId, event, bootKey, sequence, date, timeSource) {
    const device = memoryDevice(deviceId);
    let undated;
    function writeDay(breath, targetDate = date, change = 1) {
      const saved = device.days.get(targetDate);
      if (!saved && change < 0) return;
      const daily = saved ?? emptyDay(deviceId, targetDate);
      countDailyBreath(daily, breath, change);
      if (daily.total) device.days.set(targetDate, daily);
      else device.days.delete(targetDate);
    }
    if (bootKey !== undefined) {
      const next = rememberBreath(device, bootKey, device.boots.get(bootKey), sequence, event, date, timeSource);
      if (!next) return false;
      if (next.cursor) device.boots.set(bootKey, next.cursor);
      if (next.recovered) {
        const { date: previousDate, eventId } = next.recovered;
        if (date !== previousDate) {
          if (previousDate) writeDay(next.recovered, previousDate, -1);
          writeDay(next.recovered);
        }
        if (timeSource === estimatedBreathTime) {
          rememberEstimatedTime(device, bootKey, sequence, date, next.recovered, eventId);
        }
        if (eventId !== undefined) {
          const index = device.events.findIndex((saved) => memoryEventIds.get(saved) === eventId);
          const saved = device.events[index];
          if (restoreCompletionTime(saved, event.timestampMs)) {
            device.events.splice(index, 1);
            insertMemoryEvent(device.events, saved);
          }
        }
        return true;
      }
      if (event.completionTimeUnknown) undated = next.cursor.undated.at(-1);
    }
    const change = applyObservation(device, event);
    if (change === 'ignored') return false;
    if (change === 'seen') {
      markRecent(device, event.timestampMs, device.latestEventId);
      return false;
    }
    if (date) writeDay(event);
    const eventId = ++memoryEventId;
    if (undated) undated.eventId = eventId;
    if (timeSource === estimatedBreathTime) rememberEstimatedTime(device, bootKey, sequence, date, event, eventId);
    if (undated || timeSource === estimatedBreathTime) memoryEventIds.set(event, eventId);
    markRecent(device, event.timestampMs, eventId);
    insertMemoryEvent(device.events, event);
    if (device.events.length > recordLimit) device.events.pop();
    return true;
  }

  function readMemory(deviceId, limit) {
    const events = memoryDevices.get(deviceId)?.events ?? [];
    return events.slice(0, limit).map((event) => ({ ...event }));
  }

  async function useStore(onPersistent, onMemory) {
    let db;
    if (!memoryOnly) {
      try {
        database ??= openDatabase();
        db = await database;
        return await onPersistent(db);
      } catch {
        memoryOnly = true;
        db?.close();
      }
    }
    return onMemory();
  }

  function isDevice(deviceId) {
    return typeof deviceId === 'string' && deviceId.length > 0;
  }

  function isObservation(deviceId, timestampMs) {
    return isDevice(deviceId) && Number.isSafeInteger(timestampMs) && timestampMs >= 0;
  }

  function write(deviceId, event, bootKey, sequence, date, timeSource) {
    return useStore(
      (db) => writePersistent(db, deviceId, event, bootKey, sequence, date, timeSource),
      () => writeMemory(deviceId, event, bootKey, sequence, date, timeSource),
    );
  }

  return {
    async noteDeviceName(deviceId, name) {
      if (!isDevice(deviceId) || typeof name !== 'string' || !name.trim()) return;
      const label = name.trim();
      return useStore(
        (db) => transact(db, ['devices'], 'readwrite', (tx) => {
          const devices = tx.objectStore('devices');
          onResult(devices.get(deviceId), (saved) => {
            if (saved?.name !== label) devices.put({ ...(saved ?? emptyDevice(deviceId)), name: label });
          });
        }),
        () => { memoryDevice(deviceId).name = label; },
      );
    },
    async noteEmotion(deviceId, emotion, timestampMs) {
      if (!isObservation(deviceId, timestampMs) || ![0, 1, 2, 3].includes(emotion)) return false;
      return write(deviceId, { kind: 'emotion', timestampMs, emotion });
    },
    async noteBreath(deviceId, bootKey, {
      sequence, valid, peakPa, timestampMs, preset, completionDateUnknown, completionTimeUnknown, completionTimeSource,
    } = {}) {
      const bootId = typeof bootKey === 'string' && bootKey.length > 0 ||
        Number.isSafeInteger(bootKey) && bootKey >= 0;
      if (!isObservation(deviceId, timestampMs) || !bootId || typeof valid !== 'boolean' ||
          !Number.isInteger(sequence) || sequence < 1 || sequence > 0xffffffff) return false;
      const peak = Number.isInteger(peakPa) && peakPa > -32768 && peakPa <= 32767 ? peakPa : null;
      const event = { kind: 'breath', timestampMs, valid, peakPa: peak };
      if (isGuidePreset(preset)) event.preset = preset;
      if (completionDateUnknown || completionTimeUnknown) event.completionTimeUnknown = true;
      const date = event.completionTimeUnknown ? undefined : localDateKey(timestampMs);
      return write(deviceId, event, String(bootKey), sequence, date, date ? completionTimeSource : undefined);
    },
    summary(deviceId) {
      return useStore(
        (db) => {
          if (!isDevice(deviceId)) return snapshot(undefined, [], true);
          return transact(db, ['devices', 'events', 'days'], 'readonly', (tx, done) => {
            onResult(tx.objectStore('devices').get(deviceId), (device) => {
              readEventList(tx, deviceId, summaryLimit, (events) => {
                const range = IDBKeyRange.bound([deviceId, '0000-01-01'], [deviceId, '9999-12-31']);
                onResult(tx.objectStore('days').getAll(range), (days) => done(snapshot(device, events, true, days)));
              });
            });
          });
        },
        () => {
          const device = memoryDevices.get(deviceId);
          return snapshot(device, readMemory(deviceId, summaryLimit), false, device?.days.values());
        },
      );
    },
    records(deviceId) {
      if (!isDevice(deviceId)) return Promise.resolve([]);
      return useStore(
        (db) => transact(db, ['events'], 'readonly', (tx, done) => readEventList(tx, deviceId, recordLimit, done)),
        () => readMemory(deviceId, recordLimit),
      );
    },
    devices() {
      return useStore(
        (db) => transact(db, ['devices'], 'readonly', (tx, done) => {
          onResult(tx.objectStore('devices').getAll(), (devices) => done(deviceList(devices)));
        }),
        () => deviceList(memoryDevices.values()),
      );
    },
    recentDevice() {
      return useStore(
        (db) => transact(db, ['devices'], 'readonly', (tx, done) => {
          onResult(tx.objectStore('devices').index('latest').openKeyCursor(null, 'prev'),
            (cursor) => done(cursor?.primaryKey ?? null));
        }),
        () => {
          let latest;
          for (const device of memoryDevices.values()) {
            if (device.latestAt !== undefined && (!latest || newestFirst(device, latest) < 0)) latest = device;
          }
          return latest?.deviceId ?? null;
        },
      );
    },
  };
}

const observationStore = createObservationStore();

const breathReplayHeaderBytes = 14;
const breathReplayRecordBytes = 11;
const breathReplayPageSize = 8;
const breathReplayMaxPages = 8;
const retainedHeaderBytes = 6;
const retainedRecordBytes = 23;
const retainedMaxPages = 33;
const breathHistoryRetryDelays = [500, 1500];
const retainedBreathStatusText = Object.freeze({
  reading: '正在补传当前设备的板载呼吸记录…',
  retrying: '板载呼吸记录暂未补齐，正在重试…',
  failed: '当前设备的板载呼吸记录尚未补齐。',
});

function isBreathPacket(data) {
  return ArrayBuffer.isView(data) && typeof data.getUint8 === 'function' && data.byteLength > 0 &&
    data.getUint8(0) === 1;
}

function breathBootKey(data, offset = 2) {
  const bytes = new Uint8Array(data.buffer, data.byteOffset + offset, 8);
  return Array.from(bytes, (byte) => byte.toString(16).padStart(2, '0')).join('');
}

function breathPressure(data, offset) {
  const peak = data.getInt16(offset, true);
  return peak === -32768 ? null : peak;
}

function breathFields(flags, sequence, peakPa, timestampMs) {
  const breath = { sequence, valid: Boolean(flags & 2), peakPa, timestampMs };
  const preset = (flags >> 3) & 3;
  if ((flags & 4) && isGuidePreset(preset)) breath.preset = preset;
  return breath;
}

function readBreathObservation(data, receivedAt = Date.now(), { cached = false } = {}) {
  if (!isBreathPacket(data) || data.byteLength !== 16) return;
  const flags = data.getUint8(1);
  const sequence = data.getUint32(10, true);
  if (!(flags & 1) || !sequence) return;
  const breath = breathFields(flags, sequence, breathPressure(data, 14), receivedAt);
  if (cached) breath.completionDateUnknown = true;
  else breath.completionTimeSource = estimatedBreathTime;
  return { bootKey: breathBootKey(data), breath };
}

function createBreathObservationReader(record) {
  let pending;
  return {
    notify(data) {
      const receivedAt = Date.now();
      if (pending) pending.push({ data, receivedAt });
      else return record(readBreathObservation(data, receivedAt));
    },
    async readCached(readValue) {
      const notifications = [];
      pending = notifications;
      let value;
      try {
        value = await readValue();
      } finally {
        pending = undefined;
        // Web Bluetooth also dispatches a change event with the same DataView during a read.
        for (const { data, receivedAt } of notifications) {
          if (data !== value) record(readBreathObservation(data, receivedAt));
        }
      }
      return readBreathObservation(value, undefined, { cached: true });
    },
  };
}

async function withBreathHistoryLock(deviceId, channel, signal, operation) {
  if (signal.aborted) throw signal.reason;
  const locks = globalThis.navigator?.locks;
  if (!locks || !deviceId) return operation();
  return locks.request(`zhihu-breath-history:${channel}:${deviceId}`, { signal }, operation);
}

function readBreathReplayPage(data, afterSequence, receivedAt) {
  if (!isBreathPacket(data) || data.byteLength < breathReplayHeaderBytes) return;
  const count = data.getUint8(1);
  if (count > breathReplayPageSize || data.byteLength !== breathReplayHeaderBytes + count * breathReplayRecordBytes) return;
  const latest = data.getUint32(10, true);
  const breaths = [];
  let previous = afterSequence;
  for (let offset = breathReplayHeaderBytes; offset < data.byteLength; offset += breathReplayRecordBytes) {
    const sequence = data.getUint32(offset, true);
    const flags = data.getUint8(offset + 4);
    if (!(flags & 1) || sequence <= previous || sequence > latest) return;
    const ageMs = data.getUint32(offset + 7, true);
    const timestampMs = ageMs === 0xffffffff ? receivedAt : Math.max(0, receivedAt - ageMs);
    const breath = breathFields(flags, sequence, breathPressure(data, offset + 5), timestampMs);
    if (ageMs === 0xffffffff || ageMs > receivedAt) breath.completionDateUnknown = true;
    else breath.completionTimeSource = estimatedBreathTime;
    breaths.push(breath);
    previous = sequence;
  }
  return { bootKey: breathBootKey(data), latest, breaths };
}

async function readBreathHistory(readPage, onBreath, isActive, from = 0, acceptBoot = () => true) {
  const result = { changed: false, through: from, latest: undefined };
  let bootKey;
  try {
    for (let page = 0; page < breathReplayMaxPages && isActive(); ++page) {
      const data = await readPage(result.through);
      if (!isActive()) break;
      const response = readBreathReplayPage(data, result.through, Date.now());
      if (!response || response.latest < result.through || !acceptBoot(response.bootKey) ||
          (bootKey !== undefined && (bootKey !== response.bootKey || response.latest < result.latest))) break;
      bootKey ??= response.bootKey;
      result.latest ??= response.latest;
      for (const breath of response.breaths) {
        if (!isActive()) return result;
        // Ignore completions after the first page's snapshot.
        if (breath.sequence > result.latest) {
          result.through = result.latest;
          return result;
        }
        result.changed = await onBreath(bootKey, breath) || result.changed;
        result.through = breath.sequence;
      }
      if (!response.breaths.length || result.through >= result.latest) break;
    }
  } catch {
    // A missing replay characteristic or interrupted transfer leaves live reporting usable.
  }
  return result;
}

async function replayBreathObservations(readPage, onBreath, isActive = () => true) {
  return (await readBreathHistory(readPage, onBreath, isActive)).changed;
}

function createRetainedBreathQuery(afterCursor, now = Date.now()) {
  const request = Uint8Array.of(1, 0, 0, 0, 0, 0, 0, 0, 0);
  const data = new DataView(request.buffer);
  data.setUint32(1, afterCursor, true);
  data.setUint32(5, Math.max(0, Math.min(0xffffffff, Math.floor(now / 1000))), true);
  return request;
}

function readRetainedBreathPage(data, afterCursor, receivedAt) {
  if (!isBreathPacket(data) || data.byteLength < retainedHeaderBytes) return;
  const count = data.getUint8(1);
  const latest = data.getUint32(2, true);
  if (count > breathReplayPageSize || data.byteLength !== retainedHeaderBytes + count * retainedRecordBytes ||
      latest < afterCursor) return;
  const records = [];
  let previous = afterCursor;
  for (let offset = retainedHeaderBytes; offset < data.byteLength; offset += retainedRecordBytes) {
    const cursor = data.getUint32(offset, true);
    const sequence = data.getUint32(offset + 12, true);
    const flags = data.getUint8(offset + 16);
    if (cursor <= previous || cursor > latest || !sequence || !(flags & 1)) return;
    const completedAt = data.getUint32(offset + 19, true);
    const breath = breathFields(flags, sequence, breathPressure(data, offset + 17),
      completedAt ? completedAt * 1000 : receivedAt);
    if (completedAt) breath.completionTimeSource = archivedBreathTime;
    else breath.completionTimeUnknown = true;
    records.push({ cursor, bootKey: breathBootKey(data, offset + 4), breath });
    previous = cursor;
  }
  return { latest, records };
}

async function scanRetainedBreaths(position, readPage, onBreath, isActive) {
  let changed = false;
  try {
    for (let page = 0; page < retainedMaxPages && isActive(); ++page) {
      const data = await readPage(position.cursor);
      if (!isActive()) return { changed, complete: false };
      if (data === null && position.latest === undefined) return { changed, complete: true };
      const response = readRetainedBreathPage(data, position.cursor, Date.now());
      if (!response || (position.latest !== undefined && response.latest < position.latest)) break;
      position.latest ??= response.latest;
      for (const record of response.records) {
        if (!isActive()) return { changed, complete: false };
        if (record.cursor > position.latest) return { changed, complete: true };
        changed = await onBreath(record.bootKey, record.breath) || changed;
        position.cursor = record.cursor;
      }
      if (position.cursor === position.latest) return { changed, complete: true };
      if (!response.records.length) break;
    }
  } catch {
    // An interrupted or unavailable archive stays independent from live history.
  }
  return { changed, complete: false };
}

async function replayRetainedBreaths(readPage, onBreath, isActive = () => true) {
  return (await scanRetainedBreaths({ cursor: 0 }, readPage, onBreath, isActive)).changed;
}

function createRetainedBreathBackfill({ readPage, onBreath, isActive, onStatus, onProgress }) {
  const position = { cursor: 0 };
  let attempts = 0;
  let timer;
  let running;
  let completed = false;
  let stopped = false;
  const active = () => !stopped && isActive();

  function clearRetry() {
    if (timer !== undefined) clearTimeout(timer);
    timer = undefined;
  }

  function start() {
    if (!active() || completed || running || timer !== undefined) return running;
    onStatus?.('reading');
    running = scanRetainedBreaths(position, readPage, onBreath, active).then(({ changed, complete }) => {
      if (!active()) return;
      if (changed && onProgress) void Promise.resolve().then(onProgress).catch(() => {});
      if (complete) {
        completed = true;
        onStatus?.('idle');
      } else if (attempts < breathHistoryRetryDelays.length) {
        timer = setTimeout(() => {
          timer = undefined;
          void start();
        }, breathHistoryRetryDelays[attempts++]);
        onStatus?.('retrying');
      } else {
        onStatus?.('failed');
      }
    }).finally(() => { running = undefined; });
    return running;
  }

  return {
    start,
    retry() {
      if (!active() || running || completed) return;
      clearRetry();
      attempts = 0;
      return start();
    },
    stop() {
      stopped = true;
      clearRetry();
    },
  };
}

function createBreathHistorySync({onBreath, isActive, onReplay}) {
  const newBoot = (bootKey) => ({
    bootKey, latest: 0, pending: {after: 0, through: 0}, retry: null, retryTimer: undefined, retries: 0,
  });
  let boot = newBoot();
  let readPage;
  let replaying;

  function request(state, after, through) {
    const pending = state.pending;
    state.pending = {
      after: Math.min(pending?.after ?? after, after),
      through: Math.max(pending?.through ?? through, through),
    };
  }

  function clearRetryTimer(state) {
    if (state.retryTimer === undefined) return;
    clearTimeout(state.retryTimer);
    state.retryTimer = undefined;
  }

  function resumeRetry(state) {
    clearRetryTimer(state);
    request(state, state.retry.after, state.retry.through);
    state.retry = null;
  }

  function retryLater(state, after, through) {
    state.retry = {after, through};
    const delay = breathHistoryRetryDelays[state.retries];
    if (delay === undefined) return;
    const timer = setTimeout(() => {
      if (state.retryTimer !== timer) return;
      state.retryTimer = undefined;
      if (boot !== state || !isActive()) return;
      ++state.retries;
      resumeRetry(state);
      void schedule();
    }, delay);
    state.retryTimer = timer;
  }

  async function replayPending() {
    while (boot.pending && isActive()) {
      const current = boot;
      const pending = current.pending;
      current.pending = null;
      const active = () => boot === current && isActive();
      const acceptBoot = (key) => (current.bootKey ??= key) === key;
      const summary = await readBreathHistory(readPage, onBreath, active, pending.after, acceptBoot);
      if (!active()) continue;

      current.latest = Math.max(current.latest, summary.through);
      const queued = current.pending;
      if (queued && pending.after <= queued.after) {
        queued.after = Math.max(queued.after, summary.through);
        if (queued.after >= queued.through) current.pending = null;
      }
      const target = Math.max(pending.through, summary.latest ?? 0);
      if (summary.latest === undefined || summary.through < target) {
        if (current.pending) request(current, summary.through, target);
        else retryLater(current, summary.through, target);
      } else {
        current.retries = 0;
      }
      if (summary.changed && onReplay) {
        void Promise.resolve().then(() => { if (active()) return onReplay(true); }).catch(() => {});
      }
    }
  }

  function schedule() {
    if (!replaying && readPage && boot.pending && isActive()) {
      replaying = Promise.resolve().then(replayPending).finally(() => {
        replaying = undefined;
        // A notification can arrive after the loop exits but before this cleanup.
        schedule();
      });
    }
    return replaying ?? Promise.resolve();
  }

  return {
    start(reader) {
      readPage = reader;
      return schedule();
    },
    recoverTail() {
      if (boot.retry) resumeRetry(boot);
      request(boot, boot.latest, boot.latest + 1);
      return schedule();
    },
    async observe(entry, onAdvance) {
      if (!entry || !isActive()) return false;
      const {bootKey, breath} = entry;
      if (boot.bootKey === undefined) boot.bootKey = bootKey;
      else if (boot.bootKey !== bootKey) {
        clearRetryTimer(boot);
        boot = newBoot(bootKey);
      }

      if (breath.sequence > boot.latest) {
        if (breath.sequence > boot.latest + 1) request(boot, boot.latest, breath.sequence - 1);
        boot.latest = breath.sequence;
        if (boot.retry) resumeRetry(boot);
        onAdvance?.();
      }
      const recorded = onBreath(bootKey, breath);
      void schedule();
      return recorded;
    },
  };
}

function createBreathTailRecovery({ isActive, recover }) {
  const graceMs = 250;
  let count;
  let lastLiveAt = -Infinity;
  let missing = 0;
  let timer;

  function clearPending() {
    clearTimeout(timer);
    timer = undefined;
    missing = 0;
  }

  return {
    observeCount(next) {
      if (next === undefined) return;
      const previous = count;
      count = next;
      if (previous === undefined || next === previous) return;
      if (next < previous) {
        // Each practice starts counting from zero. Keep any check already due for the preceding practice.
        lastLiveAt = -Infinity;
        return;
      }
      const alreadyNotified = performance.now() - lastLiveAt <= graceMs;
      lastLiveAt = -Infinity;
      missing += next - previous - Number(alreadyNotified);
      if (!missing || timer !== undefined) return;
      timer = setTimeout(() => {
        clearPending();
        if (isActive()) void recover();
      }, graceMs);
    },
    noteLive() {
      if (missing) {
        if (--missing === 0) clearPending();
      } else {
        lastLiveAt = performance.now();
      }
    },
    stop: clearPending,
  };
}

function formatObservationCsv(records, emotions) {
  const rows = records.map((event) => [
    event.completionTimeUnknown ? '' : new Date(event.timestampMs).toISOString(),
    event.kind === 'emotion' ? '情绪' : '呼吸',
    event.kind === 'emotion' ? emotions[event.emotion] ?? '' : '',
    event.kind === 'breath' ? (event.valid ? '有效' : '未达阈值') : '',
    event.peakPa ?? '',
    event.kind === 'breath' ? guidePresetNames[event.preset] ?? '未记录' : '',
  ].join(','));
  return '\uFEFF记录时间,事件,情绪,呼吸判定,峰值Pa,节拍\r\n' + rows.join('\r\n') + '\r\n';
}

function formatDailyObservationCsv(days) {
  const rows = days.map(({ date, total, valid }) =>
    [date, total, valid, total ? `${Math.round(valid / total * 100)}%` : ''].join(','));
  return '\uFEFF日期,呼吸次数,有效次数,有效率\r\n' + rows.join('\r\n') + '\r\n';
}

function observationCsvFilename(deviceId, daily, now = Date.now()) {
  const device = deviceId.replace(/[^A-Za-z0-9_-]/gu, (character) => `~${character.codePointAt(0).toString(16)}~`);
  const kind = daily ? 'daily' : 'observations';
  return `liukanshan-${kind}-${device}-${localDateKey(now)}.csv`;
}

globalThis.zhihuDeviceHistory = {
  store: observationStore, readBreathObservation, createBreathObservationReader, replayBreathObservations, createBreathHistorySync,
  createBreathTailRecovery, withBreathHistoryLock,
  createRetainedBreathQuery, replayRetainedBreaths, createRetainedBreathBackfill, retainedBreathStatusText,
  formatObservationCsv, formatDailyObservationCsv, observationCsvFilename, observationDetailLimit, guidePresetNames,
};
