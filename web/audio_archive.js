const audioArchive = (() => {
  const databaseName = 'liukanshan-audio';
  const storeName = 'recordings';
  const removedStoreName = 'removed';
  const localRemovalLocks = new Set();
  let opening;

  class RecordingRemovalBusyError extends Error {
    constructor() {
      super('这段录音正在执行清理，请稍后再试。');
      this.name = 'RecordingRemovalBusyError';
    }
  }

  function openDatabase() {
    if (!opening) {
      opening = new Promise((resolve, reject) => {
        const request = indexedDB.open(databaseName, 2);
        request.onupgradeneeded = ({ oldVersion }) => {
          const keyPath = ['deviceId', 'id', 'digest'];
          if (oldVersion === 0) {
            request.result.createObjectStore(storeName, { keyPath }).createIndex('byClip', ['deviceId', 'id']);
          }
          request.result.createObjectStore(removedStoreName, { keyPath });
        };
        request.onerror = () => reject(request.error);
        request.onsuccess = () => {
          const db = request.result;
          db.onversionchange = () => {
            db.close();
            opening = undefined;
          };
          db.onclose = () => { opening = undefined; };
          resolve(db);
        };
      }).catch((error) => {
        opening = undefined;
        throw error;
      });
    }
    return opening;
  }

  async function transact(mode, operation, primaryStore = storeName) {
    const db = await openDatabase();
    return new Promise((resolve, reject) => {
      const writing = mode === 'readwrite';
      const scope = writing ? [storeName, removedStoreName] : primaryStore;
      const tx = db.transaction(scope, mode, writing ? { durability: 'strict' } : undefined);
      let request;
      tx.oncomplete = () => resolve(request?.result);
      tx.onabort = () => reject(tx.error || new Error('本地录音事务已中止'));
      try {
        request = operation(tx.objectStore(primaryStore), writing ? tx.objectStore(removedStoreName) : undefined);
      } catch (error) {
        tx.abort();
        reject(error);
      }
    });
  }

  function recordingKey(deviceId, id) {
    if (typeof deviceId !== 'string' || !deviceId || !Number.isInteger(id) || id < 1 || id > 0xffffffff) {
      throw new TypeError('本地录音标识无效');
    }
    return [deviceId, id];
  }

  function checkedDigest(digest) {
    if (typeof digest !== 'string' || digest.length !== 64 || !/^[0-9a-f]+$/.test(digest)) {
      throw new TypeError('本地录音校验值无效');
    }
    return digest;
  }

  function newestFirst(a, b) {
    return b.savedAt - a.savedAt;
  }

  async function get(deviceId, id, digest) {
    const key = recordingKey(deviceId, id);
    if (digest !== undefined) {
      key.push(checkedDigest(digest));
      return transact('readonly', (store) => store.get(key));
    }
    const entries = await transact('readonly', (store) => store.index('byClip').getAll(key));
    return entries.sort(newestFirst)[0];
  }

  async function list() {
    const entries = await transact('readonly', (store) => store.getAll());
    return entries.sort(newestFirst);
  }

  async function removedDigests(deviceId, id) {
    const key = recordingKey(deviceId, id);
    const range = IDBKeyRange.bound([...key, '0'.repeat(64)], [...key, 'f'.repeat(64)]);
    const keys = await transact('readonly', (store) => store.getAllKeys(range), removedStoreName);
    return keys.map(([, , digest]) => digest);
  }

  async function put({ deviceId, id, digest, bytes, name, blob, emotion, emotionColor, savedAt },
                     { automatic = false } = {}) {
    const key = [...recordingKey(deviceId, id), checkedDigest(digest)];
    if (!(blob instanceof Blob) || !Number.isSafeInteger(bytes) || bytes <= 0 || bytes !== blob.size ||
        typeof name !== 'string' || !name.trim() || !Number.isSafeInteger(savedAt) || savedAt <= 0 ||
        (emotion !== undefined && (!Number.isInteger(emotion) || emotion < 0 || emotion > 255)) ||
        (emotionColor !== undefined && (typeof emotionColor !== 'string' || !/^[0-9A-F]{6}$/.test(emotionColor) ||
          !Number.isInteger(emotion) || emotion < 0 || emotion > 3))) {
      throw new TypeError('本地录音内容或元数据无效');
    }
    let entry;
    await transact('readwrite', (store, removed) => {
      function saveRecording() {
        const prior = store.get(key);
        prior.onsuccess = () => {
          const saved = prior.result;
          const knownEmotion = emotion !== undefined && emotion <= 3 ? emotion : undefined;
          const preservedColor = knownEmotion === undefined || knownEmotion === saved?.emotion
            ? saved?.emotionColor : undefined;
          const color = emotionColor ?? preservedColor;
          entry = { deviceId, id, digest, bytes, name, blob, emotion: knownEmotion ?? saved?.emotion ?? emotion, savedAt };
          if (color !== undefined) entry.emotionColor = color;
          store.put(entry);
          if (!automatic) removed.delete(key);
        };
      }
      if (!automatic) {
        saveRecording();
        return;
      }
      const marker = removed.get(key);
      marker.onsuccess = () => {
        if (marker.result) entry = null;
        else saveRecording();
      };
    });
    return entry;
  }

  async function withRemovalLock(deviceId, id, digest, operation) {
    const key = [...recordingKey(deviceId, id), checkedDigest(digest)];
    const name = `${databaseName}:${storeName}:removal:${JSON.stringify(key)}`;
    const locks = globalThis.navigator?.locks;
    if (typeof locks?.request === 'function') {
      return locks.request(name, { mode: 'exclusive', ifAvailable: true }, (lock) => {
        if (!lock) throw new RecordingRemovalBusyError();
        return operation();
      });
    }

    if (localRemovalLocks.has(name)) throw new RecordingRemovalBusyError();
    localRemovalLocks.add(name);
    try {
      return await operation();
    } finally {
      localRemovalLocks.delete(name);
    }
  }

  async function remove(deviceId, id, digest) {
    return withRemovalLock(deviceId, id, digest, () => transact('readwrite', (store, removed) => {
      store.delete([deviceId, id, digest]);
      removed.put({ deviceId, id, digest });
    }));
  }

  return { get, list, put, remove, removedDigests, withRemovalLock };
})();

const audioCheckpoints = (() => {
  const transferStore = 'transfers';
  const chunkStore = 'chunks';
  const maxTransfers = 8;
  const maxAudioBytes = 6 * 1024 * 1024;
  let opening;

  function openDatabase() {
    if (!opening) {
      opening = new Promise((resolve, reject) => {
        const request = indexedDB.open('liukanshan-audio-transfers', 1);
        request.onupgradeneeded = () => {
          request.result.createObjectStore(transferStore, { keyPath: ['deviceId', 'id', 'bytes'] })
            .createIndex('byTime', 'updatedAt');
          request.result.createObjectStore(chunkStore, { keyPath: ['deviceId', 'id', 'bytes', 'offset'] });
        };
        request.onerror = () => reject(request.error);
        request.onsuccess = () => {
          const db = request.result;
          db.onversionchange = () => {
            db.close();
            opening = undefined;
          };
          db.onclose = () => { opening = undefined; };
          resolve(db);
        };
      }).catch((error) => {
        opening = undefined;
        throw error;
      });
    }
    return opening;
  }

  async function transact(mode, run) {
    const db = await openDatabase();
    return new Promise((resolve, reject) => {
      const options = mode === 'readwrite' ? { durability: 'strict' } : undefined;
      const tx = db.transaction([transferStore, chunkStore], mode, options);
      let result;
      tx.oncomplete = () => resolve(result);
      tx.onabort = () => reject(tx.error || new Error('录音续传事务已中止'));
      run(tx.objectStore(transferStore), tx.objectStore(chunkStore), (value) => { result = value; });
    });
  }

  function transferKey({ deviceId, id, bytes }) {
    if (typeof deviceId !== 'string' || !deviceId || !Number.isInteger(id) || id < 1 || id > 0xffffffff ||
        !Number.isInteger(bytes) || bytes < 1 || bytes > maxAudioBytes) {
      throw new TypeError('录音续传标识无效');
    }
    return [deviceId, id, bytes];
  }

  function validToken(token) {
    return typeof token === 'string' && token.length > 0 && token.length <= 128;
  }

  function chunkRange(key) {
    return IDBKeyRange.bound([...key, 0], [...key, key[2]]);
  }

  async function get(key) {
    const primaryKey = transferKey(key);
    const snapshot = await transact('readonly', (transfers, chunks, done) => {
      const lookup = transfers.get(primaryKey);
      lookup.onsuccess = () => {
        if (!lookup.result) return;
        const blocks = chunks.getAll(chunkRange(primaryKey));
        blocks.onsuccess = () => done({ transfer: lookup.result, blocks: blocks.result });
      };
    });
    if (!snapshot) return;
    const { transfer, blocks } = snapshot;
    let received = 0;
    const parts = [];
    for (const block of blocks) {
      if (block.offset !== received || block.token !== transfer.token || !(block.blob instanceof Blob) || !block.blob.size) {
        throw new Error('录音续传数据块不连续');
      }
      received += block.blob.size;
      parts.push(block.blob);
    }
    if (!validToken(transfer.token) || !received || received !== transfer.received || received > primaryKey[2]) {
      throw new Error('录音续传进度无效');
    }
    return { token: transfer.token, received, blob: new Blob(parts) };
  }

  function evictTransfers(transfers, chunks, currentKey) {
    const count = transfers.count();
    count.onsuccess = () => {
      let excess = count.result - maxTransfers;
      if (excess <= 0) return;
      const ordered = transfers.index('byTime').openCursor();
      ordered.onsuccess = () => {
        const cursor = ordered.result;
        if (!cursor) return;
        if (!cursor.primaryKey.every((field, index) => field === currentKey[index])) {
          chunks.delete(chunkRange(cursor.primaryKey));
          cursor.delete();
          --excess;
        }
        if (excess > 0) cursor.continue();
      };
    };
  }

  async function append(key, token, offset, chunk) {
    const primaryKey = transferKey(key);
    const [deviceId, id, bytes] = primaryKey;
    if (!validToken(token) || !Number.isInteger(offset) || offset < 0 || !(chunk instanceof Uint8Array) ||
        !chunk.byteLength || offset + chunk.byteLength > bytes) {
      throw new TypeError('录音续传数据块无效');
    }
    const blob = new Blob([chunk]);
    return transact('readwrite', (transfers, chunks, done) => {
      const lookup = transfers.get(primaryKey);
      lookup.onsuccess = () => {
        const existing = lookup.result;
        if (existing ? existing.token !== token || existing.received !== offset : offset !== 0) {
          done(false);
          return;
        }
        chunks.add({ deviceId, id, bytes, token, offset, blob });
        transfers.put({ deviceId, id, bytes, token, received: offset + blob.size, updatedAt: Date.now() });
        if (!existing) evictTransfers(transfers, chunks, primaryKey);
        done(true);
      };
    });
  }

  async function remove(key, token) {
    const primaryKey = transferKey(key);
    if (!validToken(token)) throw new TypeError('录音续传令牌无效');
    return transact('readwrite', (transfers, chunks, done) => {
      const lookup = transfers.get(primaryKey);
      lookup.onsuccess = () => {
        if (lookup.result?.token !== token) {
          done(false);
          return;
        }
        transfers.delete(primaryKey);
        chunks.delete(chunkRange(primaryKey));
        done(true);
      };
    });
  }

  return { get, append, remove };
})();

globalThis.zhihuAudioArchive = { audioArchive, audioCheckpoints };
