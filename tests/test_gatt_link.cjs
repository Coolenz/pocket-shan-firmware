const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const test = require('node:test');
const { setImmediate: settled } = require('node:timers/promises');
const { createContext, runInContext } = require('node:vm');

const app = readFileSync(join(__dirname, '../web/app.js'), 'utf8');

function fixture(t, { hangConnect = false } = {}) {
  t.mock.timers.enable({ apis: ['setTimeout'] });
  const elements = new Map();
  function element(id) {
    if (!elements.has(id)) {
      elements.set(id, Object.assign(new EventTarget(), {
        style: { setProperty() {} }, children: [], remove() {}, prepend() {},
      }));
    }
    return elements.get(id);
  }
  const stop = element('stop');
  stop.dataset = { command: '3' };
  const state = Object.assign(new EventTarget(), {
    async startNotifications() {},
    async readValue() {
      const packet = new DataView(new ArrayBuffer(17));
      packet.setUint8(0, 1);
      return packet;
    },
  });
  const writes = [];
  const command = { async writeValueWithResponse(packet) { writes.push(Array.from(packet)); } };
  const reads = [];
  const audio = {
    async writeValueWithResponse() { await new Promise((resolve) => setTimeout(resolve, 6000)); },
    async readValue() {
      reads.push('audio');
      await new Promise((resolve) => setTimeout(resolve, 6000));
      return new DataView(Uint8Array.of(33).buffer);
    },
  };
  const pending = Promise.withResolvers();
  const device = Object.assign(new EventTarget(), { name: '测试玩具' });
  const gatt = device.gatt = {
    connected: false, connects: 0, disconnects: 0,
    async connect() {
      this.connects++;
      if (this.connects === 1 && hangConnect) return pending.promise;
      this.connected = true;
      return this;
    },
    disconnect() { this.disconnects++; this.connected = false; },
    async getPrimaryService() {
      return {
        async getCharacteristic(uuid) {
          const suffix = uuid.slice(-4);
          if (suffix === '0001') return command;
          if (suffix === '0002' || suffix === '0003') return state;
          if (suffix === '0006') return audio;
          throw new DOMException('Missing characteristic', 'NotFoundError');
        },
      };
    },
  };
  const context = createContext({
    AbortController, DataView, Uint8Array, setTimeout, clearTimeout, setInterval() {},
    document: {
      getElementById: element, createElement: () => ({}),
      querySelectorAll: (selector) => selector === '[data-command]' || selector === '[data-live]' ? [stop] : [],
    },
    navigator: { bluetooth: { async requestDevice() { return device; } } },
    audioPanel: {
      async connect(primary) { context.audioCharacteristic = await primary.getCharacteristic('0006'); },
      disconnect() {}, setGuiding() {}, setRecordingHint() {},
    },
  });
  runInContext(app, context);
  const click = (control) => element(control).dispatchEvent(new Event('click'));
  async function advance(ms) {
    t.mock.timers.tick(ms);
    await settled();
  }
  return { advance, click, context, device, element, gatt, pending, reads, writes };
}

test('diagnostics recovers from a pending connection even without a disconnect event', async (t) => {
  const page = fixture(t, { hangConnect: true });
  page.click('connect');
  await settled();
  await page.advance(11999);
  assert.equal(page.gatt.disconnects, 0);
  await page.advance(1);
  assert.equal(page.gatt.disconnects, 1);
  assert.match(page.element('feedback').textContent, /连接超时/);

  await page.advance(1500);
  assert.equal(page.gatt.connects, 2);
  assert.match(page.element('connection').textContent, /已连接/);
  page.pending.resolve(page.gatt);
  page.device.dispatchEvent(new Event('gattserverdisconnected'));
  await settled();
  page.click('stop');
  await settled();
  assert.deepEqual(page.writes, [[1, 3]]);
  assert.equal(page.gatt.disconnects, 1);
});

test('diagnostics starts a new timeout for each GATT request in one serialized exchange', async (t) => {
  const page = fixture(t);
  page.click('connect');
  await settled();
  const result = runInContext(`enqueueGatt(async () => {
    await audioCharacteristic.writeValueWithResponse(Uint8Array.of(1));
    return (await audioCharacteristic.readValue()).getUint8(0);
  })`, page.context);
  await settled();
  await page.advance(6000);
  assert.deepEqual(page.reads, ['audio']);
  await page.advance(6000);
  assert.equal(await result, 33);
  assert.equal(page.gatt.disconnects, 0);
  assert.match(page.element('connection').textContent, /已连接/);
});

test('diagnostics closes a connection that resolves during the retry delay', async (t) => {
  const page = fixture(t, { hangConnect: true });
  page.click('connect');
  await settled();
  await page.advance(12000);
  page.gatt.connected = true;
  page.pending.resolve(page.gatt);
  await settled();
  assert.equal(page.gatt.disconnects, 2);
  assert.equal(page.gatt.connected, false);
  await page.advance(1500);
  assert.match(page.element('connection').textContent, /已连接/);
});
