const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { setImmediate: settle } = require('node:timers/promises');
const { test } = require('node:test');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '..', 'web', 'audio_archive.js'), 'utf8');

function openArchive(indexedDB, locks) {
  const IDBKeyRange = { bound: (lower, upper) => ({ lower, upper }) };
  return vm.runInNewContext(source + '\naudioArchive', { indexedDB, IDBKeyRange, Blob, navigator: locks && { locks } });
}

function storageFixture(locks, { version = 0, recordings = [] } = {}) {
  const tables = new Map(version ? [['recordings', recordings]] : []);
  const created = [];
  let finishWrite;
  const nextWrite = () => new Promise((resolve) => { finishWrite = resolve; });
  function matches([deviceId, id, digest]) {
    return (row) => row.deviceId === deviceId && row.id === id && row.digest === digest;
  }
  function compareKeys(left, right) {
    for (let i = 0; i < left.length; i++) {
      if (left[i] !== right[i]) return left[i] < right[i] ? -1 : 1;
    }
    return 0;
  }
  const db = {
    createObjectStore(name, { keyPath }) {
      assert.ok(['recordings', 'removed'].includes(name));
      assert.equal(tables.has(name), false, 'upgrading must preserve existing object stores');
      assert.deepEqual(Array.from(keyPath), ['deviceId', 'id', 'digest']);
      tables.set(name, []);
      created.push(name);
      return {
        createIndex(index, key) {
          assert.equal(name, 'recordings');
          assert.equal(index, 'byClip');
          assert.deepEqual(Array.from(key), ['deviceId', 'id']);
        },
      };
    },
    transaction(scope, mode, options) {
      const names = typeof scope === 'string' ? [scope] : Array.from(scope);
      if (mode === 'readwrite') {
        assert.deepEqual(names, ['recordings', 'removed']);
        assert.equal(options.durability, 'strict');
      } else {
        assert.equal(mode, 'readonly');
        assert.equal(names.length, 1);
        assert.ok(['recordings', 'removed'].includes(names[0]));
      }
      const mutations = [];
      let reading = 0;
      let completed = false;
      const tx = {
        objectStore(name) {
          assert.ok(names.includes(name) && tables.has(name));
          return {
            get: (key) => read(tables.get(name).find(matches(key))),
            getAll: () => read(tables.get(name).slice()),
            getAllKeys({ lower, upper }) {
              assert.equal(name, 'removed');
              assert.equal(mode, 'readonly');
              assert.deepEqual(names, ['removed']);
              const keys = tables.get(name).map(({ deviceId, id, digest }) => [deviceId, id, digest]);
              return read(keys.filter((key) => compareKeys(key, lower) >= 0 && compareKeys(key, upper) <= 0)
                .sort(compareKeys));
            },
            index(index) {
              assert.equal(name, 'recordings');
              assert.equal(index, 'byClip');
              return {
                getAll: ([deviceId, id]) => read(tables.get(name).filter((row) => row.deviceId === deviceId && row.id === id)),
              };
            },
            put(row) {
              const discard = matches([row.deviceId, row.id, row.digest]);
              return write(() => tables.set(name, [...tables.get(name).filter((item) => !discard(item)), structuredClone(row)]));
            },
            delete(key) {
              const discard = matches(key);
              return write(() => tables.set(name, tables.get(name).filter((item) => !discard(item))));
            },
          };
        },
        abort(error) {
          completed = true;
          tx.error = error;
          queueMicrotask(() => tx.onabort());
        },
      };
      function finishRead() {
        if (reading || mutations.length || completed) return;
        completed = true;
        tx.oncomplete();
      }
      function read(result) {
        const request = { result };
        ++reading;
        queueMicrotask(() => {
          request.onsuccess?.();
          --reading;
          finishRead();
        });
        return request;
      }
      function write(apply) {
        assert.equal(mode, 'readwrite');
        mutations.push(apply);
        const request = {};
        if (mutations.length === 1) {
          finishWrite({
            request,
            commit() {
              for (const mutation of mutations) mutation();
              completed = true;
              tx.oncomplete();
            },
            abort: tx.abort,
          });
        }
        return request;
      }
      queueMicrotask(finishRead);
      return tx;
    },
  };
  const indexedDB = {
    open(name, targetVersion) {
      assert.equal(name, 'liukanshan-audio');
      assert.equal(targetVersion, 2);
      const request = { result: db };
      queueMicrotask(() => {
        if (targetVersion > version) {
          request.onupgradeneeded({ oldVersion: version });
          version = targetVersion;
        }
        request.onsuccess();
      });
      return request;
    },
  };
  return { archive: openArchive(indexedDB, locks), indexedDB, nextWrite, created, tables };
}

function entry(deviceId, digest, savedAt) {
  const blob = new Blob([digest], { type: 'audio/ogg' });
  return { deviceId, id: 7, digest, bytes: blob.size, name: 'clip.opus', blob, savedAt };
}

test('requires a committed transaction before treating a browser recording as a usable copy', async () => {
  const { archive, nextWrite } = storageFixture();
  const clip = entry('s3', '0'.repeat(64), 10);
  const write = nextWrite();
  let persisted = false;
  const saving = archive.put(clip).then(() => { persisted = true; });
  const transaction = await write;
  transaction.request.onsuccess?.();
  await settle();
  assert.equal(persisted, false);
  const quota = new DOMException('Archive is full', 'QuotaExceededError');
  const rejected = assert.rejects(saving, { name: 'QuotaExceededError' });
  transaction.abort(quota);
  await rejected;
  assert.equal(persisted, false);
  assert.equal(await archive.get(clip.deviceId, clip.id), undefined);
});

test('keeps different content with the same device and clip ID and rejects invalid records', async () => {
  const { archive, nextWrite } = storageFixture();
  const first = entry('s3', 'a'.repeat(64), 10);
  const second = entry('s3', 'b'.repeat(64), 30);
  const third = entry('other', first.digest, 20);
  for (const clip of [first, second, third]) {
    const pending = nextWrite();
    const saved = archive.put(clip);
    (await pending).commit();
    await saved;
  }
  assert.deepEqual(Array.from(await archive.list(), ({ savedAt }) => savedAt), [30, 20, 10]);
  assert.equal((await archive.get(first.deviceId, first.id)).digest, second.digest);
  assert.equal(await (await archive.get(first.deviceId, first.id, first.digest)).blob.text(), first.digest);
  assert.equal((await archive.get(third.deviceId, third.id, third.digest)).savedAt, 20);
  await assert.rejects(archive.put({ ...first, bytes: 1 }), /元数据无效/);
  await assert.rejects(archive.put({ ...first, digest: first.digest.toUpperCase() }), /校验值无效/);
  await assert.rejects(archive.put({ ...first, digest: `${first.digest}\n` }), /校验值无效/);
  await assert.rejects(openArchive().list());
});

test('adds the removal store to a version 1 archive and preserves its byClip index and audio', async () => {
  const clip = { ...entry('old-s3', 'a'.repeat(64), 10), emotion: 3, emotionColor: 'ABCDEF' };
  const { archive, created } = storageFixture(undefined, { version: 1, recordings: [clip] });

  const saved = await archive.get(clip.deviceId, clip.id);
  assert.deepEqual(created, ['removed']);
  assert.equal(saved.digest, clip.digest);
  assert.equal(saved.emotionColor, 'ABCDEF');
  assert.equal(await saved.blob.text(), clip.digest);
  assert.equal((await archive.list()).length, 1);
});

test('removes only the exact recording after commit and accepts repeated removal', async () => {
  const { archive, nextWrite } = storageFixture();
  const target = entry('s3', 'a'.repeat(64), 10);
  const sameClip = entry('s3', 'b'.repeat(64), 20);
  const otherDevice = entry('other', target.digest, 30);
  const otherId = { ...target, id: 8, savedAt: 40 };
  for (const clip of [target, sameClip, otherDevice, otherId]) {
    const pending = nextWrite();
    const saving = archive.put(clip);
    (await pending).commit();
    await saving;
  }

  await assert.rejects(archive.remove(target.deviceId, target.id), /校验值无效/);
  await assert.rejects(archive.remove(target.deviceId, target.id, target.digest.toUpperCase()), /校验值无效/);
  await assert.rejects(archive.remove(target.deviceId, 0, target.digest), /标识无效/);
  await assert.rejects(archive.remove('', target.id, target.digest), /标识无效/);

  const write = nextWrite();
  let completed = false;
  const removing = archive.remove(target.deviceId, target.id, target.digest).then((result) => {
    completed = true;
    return result;
  });
  const transaction = await write;
  transaction.request.onsuccess?.();
  await settle();
  assert.equal(completed, false);
  assert.equal((await archive.get(target.deviceId, target.id, target.digest)).savedAt, 10);
  transaction.commit();
  assert.equal(await removing, undefined);
  assert.equal(await archive.get(target.deviceId, target.id, target.digest), undefined);
  assert.deepEqual(Array.from(await archive.list(), ({ savedAt }) => savedAt), [40, 30, 20]);

  const repeat = nextWrite();
  const alreadyAbsent = archive.remove(target.deviceId, target.id, target.digest);
  (await repeat).commit();
  assert.equal(await alreadyAbsent, undefined);
  assert.equal((await archive.get(target.deviceId, target.id)).digest, sameClip.digest);
});

test('lists removal digests only for the exact device and recording ID', async () => {
  const { archive, nextWrite } = storageFixture();
  const first = entry('s3', '0'.repeat(64), 10);
  const last = entry('s3', 'f'.repeat(64), 20);
  const otherDevice = entry('s30', 'a'.repeat(64), 30);
  const otherId = { ...entry('s3', 'b'.repeat(64), 40), id: 8 };

  assert.deepEqual(Array.from(await archive.removedDigests('s3', 7)), []);
  for (const { deviceId, id, digest } of [last, otherDevice, otherId, first]) {
    const pending = nextWrite();
    const removal = archive.remove(deviceId, id, digest);
    (await pending).commit();
    await removal;
  }
  assert.deepEqual(Array.from(await archive.removedDigests('s3', 7)), [first.digest, last.digest]);
  assert.deepEqual(Array.from(await archive.removedDigests('s30', 7)), [otherDevice.digest]);
  assert.deepEqual(Array.from(await archive.removedDigests('s3', 8)), [otherId.digest]);
  assert.deepEqual(Array.from(await archive.removedDigests('s3', 6)), []);
  await assert.rejects(archive.removedDigests('', 7), /标识无效/);
  await assert.rejects(archive.removedDigests('s3', 0), /标识无效/);

  const pending = nextWrite();
  const restoring = archive.put(first);
  (await pending).commit();
  await restoring;
  assert.deepEqual(Array.from(await archive.removedDigests('s3', 7)), [last.digest]);
  assert.deepEqual(Array.from(await archive.removedDigests('s3', 8)), [otherId.digest]);
});

test('an aborted recording removal keeps the original recording', async () => {
  const { archive, nextWrite, tables } = storageFixture();
  const clip = entry('s3', 'c'.repeat(64), 10);
  const savingWrite = nextWrite();
  const saving = archive.put(clip);
  (await savingWrite).commit();
  await saving;

  const pending = nextWrite();
  const removing = archive.remove(clip.deviceId, clip.id, clip.digest);
  const rejected = assert.rejects(removing, { name: 'AbortError' });
  (await pending).abort(new DOMException('Transaction aborted', 'AbortError'));
  await rejected;
  assert.equal(await (await archive.get(clip.deviceId, clip.id, clip.digest)).blob.text(), clip.digest);
  assert.deepEqual(tables.get('removed'), []);
});

test('automatic receipt honors exact removal across pages until the corresponding manual save commits', async () => {
  const { archive, indexedDB, nextWrite, tables } = storageFixture();
  const clip = entry('s3', 'a'.repeat(64), 10);
  const key = [clip.deviceId, clip.id, clip.digest];
  const writing = nextWrite();
  const saving = archive.put(clip);
  (await writing).commit();
  await saving;

  const deleting = nextWrite();
  const removal = archive.remove(...key);
  const deletion = await deleting;
  assert.equal((await archive.get(...key)).digest, clip.digest);
  assert.deepEqual(tables.get('removed'), []);
  deletion.commit();
  await removal;
  assert.equal(await archive.get(...key), undefined);
  assert.deepEqual(tables.get('removed'), [{ deviceId: clip.deviceId, id: clip.id, digest: clip.digest }]);

  const reopened = openArchive(indexedDB);
  assert.equal(await reopened.put(clip, { automatic: true }), null);
  assert.equal(await reopened.get(...key), undefined);
  for (const other of [entry('s3', 'b'.repeat(64), 20), { ...clip, id: 8 }, { ...clip, deviceId: 'other' }]) {
    const pending = nextWrite();
    const saving = reopened.put(other, { automatic: true });
    (await pending).commit();
    assert.equal((await saving).digest, other.digest);
  }
  assert.equal((await reopened.list()).length, 3);

  const attemptingRestore = nextWrite();
  const abortedRestore = reopened.put(clip);
  const rejected = assert.rejects(abortedRestore, { name: 'AbortError' });
  (await attemptingRestore).abort(new DOMException('Transaction aborted', 'AbortError'));
  await rejected;
  assert.equal(await reopened.get(...key), undefined);
  assert.equal(await reopened.put(clip, { automatic: true }), null);

  const restoring = nextWrite();
  const restored = reopened.put(clip, { automatic: false });
  const restore = await restoring;
  assert.equal(tables.get('removed').length, 1);
  assert.equal(await reopened.get(...key), undefined);
  restore.commit();
  assert.equal((await restored).digest, clip.digest);
  assert.equal((await archive.get(...key)).blob.size, clip.blob.size);
  assert.deepEqual(tables.get('removed'), []);

  const updating = nextWrite();
  const update = archive.put({ ...clip, savedAt: 40 }, { automatic: true });
  (await updating).commit();
  assert.equal((await update).savedAt, 40);
});

test('serializes removal of the exact recording through confirmation and transaction commit', async (t) => {
  for (const shared of [false, true]) {
    await t.test(shared ? 'same origin pages with Web Locks' : 'same page fallback', async () => {
      const held = new Set();
      const locks = shared ? {
        async request(name, options, operation) {
          assert.equal(options.mode, 'exclusive');
          assert.equal(options.ifAvailable, true);
          if (held.has(name)) return operation(null);
          held.add(name);
          try {
            return await operation({ name });
          } finally {
            held.delete(name);
          }
        },
      } : undefined;
      const { archive, indexedDB, nextWrite } = storageFixture(locks);
      const sibling = shared ? openArchive(indexedDB, locks) : archive;
      const digest = 'a'.repeat(64);
      const key = ['s3', 7, digest];
      const busy = { name: 'RecordingRemovalBusyError' };
      let release;
      const confirmation = new Promise((resolve) => { release = resolve; });
      const waiting = archive.withRemovalLock(...key, () => confirmation);

      await assert.rejects(sibling.remove(...key), busy);
      await assert.rejects(sibling.withRemovalLock(...key, () => assert.fail('busy callback must not run')), busy);
      for (const other of [['other', 7, digest], ['s3', 8, digest], ['s3', 7, 'b'.repeat(64)]]) {
        assert.equal(await sibling.withRemovalLock(...other, async () => 'available'), 'available');
      }
      release('confirmed');
      assert.equal(await waiting, 'confirmed');

      const pending = nextWrite();
      const removing = sibling.remove(...key);
      const transaction = await pending;
      transaction.request.onsuccess?.();
      await assert.rejects(archive.withRemovalLock(...key, () => assert.fail('delete must hold lock until commit')), busy);
      transaction.commit();
      assert.equal(await removing, undefined);

      const failure = new Error('confirmation canceled');
      await assert.rejects(archive.withRemovalLock(...key, async () => { throw failure; }), failure);
      assert.equal(await sibling.withRemovalLock(...key, async () => 'released'), 'released');
    });
  }
});

test('keeps optional recording colors intact in the browser archive', async () => {
  const { archive, nextWrite } = storageFixture();
  const clips = [
    { ...entry('s3', 'a'.repeat(64), 10), emotion: 3, emotionColor: '11AA09' },
    { ...entry('s3', 'b'.repeat(64), 20), emotion: 3, emotionColor: '000000' },
    { ...entry('s3', 'c'.repeat(64), 30), emotion: 3 },
  ];
  for (const clip of clips) {
    const pending = nextWrite();
    const saved = archive.put(clip);
    (await pending).commit();
    await saved;
    const reopened = await archive.get(clip.deviceId, clip.id, clip.digest);
    assert.equal(reopened.emotion, 3);
    assert.equal(reopened.emotionColor, clip.emotionColor);
  }
  await assert.rejects(archive.put({ ...clips[0], emotionColor: 'ZZAA09' }), /元数据无效/);
});

test('updating the exact archived clip preserves known mood through later incomplete metadata', async () => {
  const { archive, nextWrite } = storageFixture();
  const clip = entry('s3', 'd'.repeat(64), 10);
  const changes = [
    [{}, undefined, undefined],
    [{ emotion: 3, emotionColor: 'ABCDEF' }, 3, 'ABCDEF'],
    [{ emotion: 255 }, 3, 'ABCDEF'],
    [{ emotion: 3 }, 3, 'ABCDEF'],
    [{ emotion: 0 }, 0, undefined],
  ];
  for (const [fields, emotion, color] of changes) {
    const pending = nextWrite();
    const saving = archive.put({ ...clip, ...fields });
    (await pending).commit();
    const saved = await saving;
    assert.equal(saved.emotion, emotion);
    assert.equal(saved.emotionColor, color);
    assert.equal((await archive.list()).length, 1);
  }
});
