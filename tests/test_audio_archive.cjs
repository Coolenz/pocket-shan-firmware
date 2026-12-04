const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const { setImmediate: settle } = require('node:timers/promises');
const { test } = require('node:test');
const vm = require('node:vm');

const source = fs.readFileSync(path.join(__dirname, '..', 'web', 'audio_archive.js'), 'utf8');

function openArchive(indexedDB) {
  return vm.runInNewContext(source + '\naudioArchive', { indexedDB, Blob });
}

function storageFixture() {
  let rows = [];
  let finishWrite;
  const nextWrite = () => new Promise((resolve) => { finishWrite = resolve; });
  const db = {
    createObjectStore(name, { keyPath }) {
      assert.equal(name, 'recordings');
      assert.deepEqual(Array.from(keyPath), ['deviceId', 'id', 'digest']);
      return {
        createIndex(index, key) {
          assert.equal(index, 'byClip');
          assert.deepEqual(Array.from(key), ['deviceId', 'id']);
        },
      };
    },
    transaction(name, mode, options) {
      assert.equal(name, 'recordings');
      if (mode === 'readwrite') assert.equal(options.durability, 'strict');
      const tx = {
        objectStore: () => ({
          get([deviceId, id, digest]) {
            const request = { result: rows.find((row) => row.deviceId === deviceId && row.id === id && row.digest === digest) };
            queueMicrotask(() => request.onsuccess?.());
            return request;
          },
          getAll: () => ({ result: rows.slice() }),
          index: () => ({
            getAll: ([deviceId, id]) => ({ result: rows.filter((row) => row.deviceId === deviceId && row.id === id) }),
          }),
          put(row) {
            const request = {};
            finishWrite({
              request,
              commit() {
                rows = rows.filter((item) => item.deviceId !== row.deviceId || item.id !== row.id || item.digest !== row.digest);
                rows.push(structuredClone(row));
                tx.oncomplete();
              },
              abort(error) {
                tx.error = error;
                tx.onabort();
              },
            });
            return request;
          },
        }),
      };
      if (mode === 'readonly') queueMicrotask(() => tx.oncomplete());
      return tx;
    },
  };
  const indexedDB = {
    open() {
      const request = { result: db };
      queueMicrotask(() => {
        request.onupgradeneeded();
        request.onsuccess();
      });
      return request;
    },
  };
  return { archive: openArchive(indexedDB), nextWrite };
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
