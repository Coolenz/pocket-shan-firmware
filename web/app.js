const service = 'a0f11ea0-4c10-47b9-93b3-5f44ad010000';
const characteristic = (number) => service.slice(0, -1) + number;
const phases = ['待机', '校准', '吸气', '屏息', '呼气', '完成'];
const moods = ['焦虑', '开心', '平静', '疲惫'];
const colors = [[90, 123, 166], [232, 160, 176], [169, 203, 176], [155, 138, 196]];
const feedMoods = [2, 2, 1, 1, 1, 1, 1, 0, 0];
const el = (id) => document.getElementById(id);

let session;
let choosing = false;
let lastSync;
let lastPhase;
let lastBreath;
let mockAvailable = false;
let pendingWrites = 0;
let writeQueue = Promise.resolve();

function feedback(message = '') {
  el('feedback').hidden = !message;
  el('feedback').textContent = message;
}

function connectionStatus(label) {
  el('connection').textContent = label;
  el('connect').hidden = Boolean(session);
  el('connect').disabled = choosing || !navigator.bluetooth;
  el('disconnect').hidden = !session;
  for (const button of document.querySelectorAll('[data-live]')) button.disabled = !session?.command;
  for (const button of document.querySelectorAll('[data-mock]')) button.disabled = !session?.command || !mockAvailable;
}

function eventLine(text) {
  el('empty')?.remove();
  const item = document.createElement('li');
  item.textContent = `${new Date().toLocaleTimeString()}  ${text}`;
  el('events').prepend(item);
  if (el('events').children.length > 32) el('events').lastElementChild.remove();
}

function renderState(data) {
  if (data.byteLength !== 17 || data.getUint8(0) !== 1) return;
  const phase = data.getUint8(1);
  const count = data.getUint8(3);
  const flags = data.getUint8(10);
  const remaining = data.getUint16(15, true);
  const brightness = data.getUint8(5);
  const halo = data.getUint8(6);
  el('phase').textContent = phases[phase] ?? '未知';
  el('time').textContent = remaining ? `剩余 ${(remaining / 1000).toFixed(1)} 秒` : '—';
  el('mood').textContent = moods[data.getUint8(2)] ?? '未知';
  el('count').textContent = `${count} / 3`;
  const pressure = data.getInt16(11, true);
  const battery = data.getUint8(4);
  mockAvailable = Boolean(flags & 4);
  el('pressure').textContent = pressure === -32768 ? '气流 DO' : `${pressure} / ${data.getInt16(13, true)} Pa`;
  el('battery').textContent = battery === 255 ? '未接入' : `${battery}%`;
  el('light').textContent = `${brightness}% / ${halo}%`;
  el('motor').textContent = mockAvailable ? (flags & 1 ? '震动' : '停止') : '未接入';
  el('belly').style.setProperty('--belly', `rgb(${data.getUint8(7)}, ${data.getUint8(8)}, ${data.getUint8(9)})`);
  el('belly').style.setProperty('--brightness', brightness / 100);
  el('belly').style.setProperty('--halo', halo / 100);
  el('mock-controls').hidden = !mockAvailable;
  el('backend').hidden = !mockAvailable;
  if (session?.command) connectionStatus(`已连接 ${session.device.name}`);
  if (phase !== lastPhase) {
    lastPhase = phase;
    eventLine(`状态 · ${phases[phase] ?? '未知'}`);
  }
}

function renderBreath(data) {
  if (data.byteLength !== 9 || data.getUint8(0) !== 1) return;
  const sequence = data.getUint16(7, true);
  if (sequence === lastBreath) return;
  lastBreath = sequence;
  const peak = data.getInt16(3, true);
  const input = peak === -32768 ? '气流 DO' : `峰值 ${peak} Pa`;
  eventLine(`第 ${data.getUint8(1)} 口 · ${data.getUint8(2) ? '有效' : '未达阈值'} · ${input}`);
}

function renderHardware(data) {
  if (data.byteLength !== 16 || data.getUint8(0) !== 1) return;
  const flags = data.getUint8(1);
  el('hardware').hidden = !(flags & (1 | 4 | 8));
  if (el('hardware').hidden) return;
  const micStatus = flags & 2 ? '采样中' : (flags & 1 ? '等待数据' : '启动失败');
  el('mic-status').textContent = micStatus;
  el('mic-samples').textContent = `${data.getUint32(2, true).toLocaleString()} / ${data.getUint32(6, true).toLocaleString()}`;
  el('mic-peak').textContent = flags & 2 ? data.getUint16(10, true) : '—';
  el('button-input').textContent = flags & 4 ? `${flags & 64 ? 1 : 0} · ${flags & 128 ? '按下' : '释放'}` : '—';
  el('button-count').textContent = flags & 4 ? data.getUint16(12, true) : '—';
  el('airflow-input').textContent = flags & 8 ? `${flags & 16 ? 1 : 0} · ${flags & 32 ? '有气流' : '静止'} / ${data.getUint16(14, true)}` : '—';
}

const onState = (event) => renderState(event.target.value);
const onBreath = (event) => renderBreath(event.target.value);
const onHardware = (event) => renderHardware(event.target.value);

function reconnect(current) {
  if (session !== current || current.timer) return;
  connectionStatus(current.connectedOnce ? '蓝牙断开，正在重连' : '正在重试连接');
  current.timer = setTimeout(() => {
    current.timer = undefined;
    attach(current);
  }, 1500);
}

function closeSession() {
  const current = session;
  if (!current) return;
  session = undefined;
  clearTimeout(current.timer);
  current.device.removeEventListener('gattserverdisconnected', current.onDisconnect);
  current.device.gatt.disconnect();
  mockAvailable = false;
  el('backend').hidden = true;
  connectionStatus('已断开 · 保留最后一次回传');
}

async function attach(current) {
  if (session !== current || current.linking) return;
  current.linking = true;
  try {
    const gatt = await current.device.gatt.connect();
    if (session !== current) {
      gatt.disconnect();
      return;
    }
    const primary = await gatt.getPrimaryService(service);
    const command = await primary.getCharacteristic(characteristic(1));
    const state = await primary.getCharacteristic(characteristic(2));
    const breath = await primary.getCharacteristic(characteristic(3));
    const hardware = await primary.getCharacteristic(characteristic(4)).catch((error) => {
      if (error.name !== 'NotFoundError') throw error;
    });
    if (session !== current) return;
    lastPhase = undefined;
    state.addEventListener('characteristicvaluechanged', onState);
    breath.addEventListener('characteristicvaluechanged', onBreath);
    await state.startNotifications();
    await breath.startNotifications();
    if (hardware) {
      hardware.addEventListener('characteristicvaluechanged', onHardware);
      await hardware.startNotifications();
      renderHardware(await hardware.readValue());
    } else {
      el('hardware').hidden = true;
    }
    const initial = await state.readValue();
    if (session !== current) return;
    if (!gatt.connected) throw new Error('蓝牙链路已断开');
    current.command = command;
    current.connectedOnce = true;
    feedback();
    connectionStatus(`已连接 ${current.device.name}`);
    renderState(initial);
  } catch (error) {
    if (session !== current) return;
    current.command = undefined;
    if (current.connectedOnce || ++current.attempts < 3) {
      current.device.gatt.disconnect();
      reconnect(current);
    } else {
      closeSession();
      feedback(`无法连接设备。请确认开发板运行联调固件后重试。${error.message}`);
    }
  } finally {
    current.linking = false;
    if (session === current && !current.command) reconnect(current);
  }
}

el('connect').addEventListener('click', async () => {
  choosing = true;
  feedback();
  connectionStatus('正在找设备');
  try {
    const device = await navigator.bluetooth.requestDevice({ filters: [{ name: 'Zhihu-S3' }], optionalServices: [service] });
    const current = { device, attempts: 0 };
    current.onDisconnect = () => {
      current.command = undefined;
      if (current.connectedOnce) reconnect(current);
    };
    device.addEventListener('gattserverdisconnected', current.onDisconnect);
    session = current;
    lastBreath = undefined;
    lastSync = undefined;
    connectionStatus('正在连接');
    await attach(current);
  } catch (error) {
    connectionStatus('等待连接');
    if (error.name !== 'NotFoundError') feedback(`设备选择失败。${error.message}`);
  } finally {
    choosing = false;
    el('connect').disabled = !navigator.bluetooth;
  }
});

el('disconnect').addEventListener('click', closeSession);

function send(packet) {
  const command = session?.command;
  if (!command) return Promise.resolve(false);
  pendingWrites += 1;
  const write = writeQueue.then(async () => {
    if (command !== session?.command) return false;
    await command.writeValueWithResponse(packet);
    feedback();
    return true;
  }).catch((error) => {
    if (command === session?.command) feedback(`指令发送失败。${error.message}`);
    return false;
  }).finally(() => { pendingWrites -= 1; });
  writeQueue = write;
  return write;
}

const packet = (operation, ...args) => Uint8Array.of(1, operation, ...args);
for (const button of document.querySelectorAll('[data-command]')) {
  button.addEventListener('click', () => send(packet(Number(button.dataset.command))));
}
for (const button of document.querySelectorAll('[data-grip]')) {
  button.addEventListener('click', () => send(packet(8, Number(button.dataset.grip))));
}
el('blow').addEventListener('click', () => {
  const blow = packet(7, 0, 0, 0, 0);
  const fields = new DataView(blow.buffer);
  fields.setInt16(2, 32, true);
  fields.setUint16(4, 750, true);
  send(blow);
});

function syncPacket(emotion, mode = 0) {
  const syncing = packet(1, emotion, mode, 0, 0, 0, 0, ...colors[emotion]);
  const fields = new DataView(syncing.buffer);
  fields.setInt16(4, Math.round(el('valence').valueAsNumber * 1000), true);
  fields.setUint16(6, Math.round(el('arousal').valueAsNumber * 1000), true);
  return syncing;
}

el('sync').addEventListener('click', async () => {
  if (!el('valence').reportValidity() || !el('arousal').reportValidity()) return;
  const update = syncPacket(Number(el('emotion').value));
  if (await send(update)) lastSync = update;
});

el('feed').addEventListener('click', async () => {
  const category = el('category').selectedIndex;
  if (await send(packet(5, category))) {
    const mood = feedMoods[category];
    el('emotion').value = mood;
    if (lastSync) {
      lastSync = lastSync.slice();
      lastSync[2] = mood;
      lastSync.set(colors[mood], 8);
    }
  }
});

setInterval(() => {
  if (el('periodic').checked && lastSync && !pendingWrites) send(lastSync);
}, 5000);

connectionStatus('等待连接');
if (!navigator.bluetooth) feedback('此页面需要支持 Web Bluetooth 的 Chrome 或 Edge，并从 localhost 或 HTTPS 打开。');
