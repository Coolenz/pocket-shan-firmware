const service = 'a0f11ea0-4c10-47b9-93b3-5f44ad010000';
const characteristic = (number) => service.slice(0, -4) + number.toString(16).padStart(4, '0');
const phases = ['待机', '校准', '吸气', '屏息', '呼气', '完成', '呼气后停顿'];
const moods = ['焦虑', '开心', '平静', '疲惫'];
const modes = ['待机', '呼吸', '投喂', '录音'];
const colors = [[90, 123, 166], [232, 160, 176], [169, 203, 176], [155, 138, 196]];
const moodMetrics = [[-600, 700], [700, 600], [300, 250], [-400, 200]];
const feedMoods = [2, 2, 1, 1, 1, 1, 1, 0, 0];
const el = (id) => document.getElementById(id);
const ledSettings = globalThis.zhihuLedSettings?.createPanel({ root: el('led-settings'), uuid: characteristic });
const missingPressure = -32768;
const airflowSources = ['无', 'SDP31 压差', 'GPIO DO', '麦克风'];
const guideStateSilenceMs = 1500;
const guideStateRetryDelays = [500, 1000];
const gattRequestTimeoutMs = 8000;
const gattHandshakeTimeoutMs = 12000;
const gattRequestMethods = new Set(['readValue', 'writeValueWithResponse', 'startNotifications', 'stopNotifications']);
const observationHistory = globalThis.zhihuDeviceHistory;
const observations = observationHistory?.store;
const observationDate = new Intl.DateTimeFormat(undefined, {dateStyle: 'short', timeStyle: 'short'});
const observationDaysPerPage = 7;
const observationDetailNote = observationHistory?.observationDetailLimit
  ? `。明细保留最近 ${observationHistory.observationDetailLimit.toLocaleString()} 条呼吸与情绪事件。` : '';
let observationDevice;
let observationRevision = 0;
let observationRefreshPending = false;
let observationDays = [];
let observationDayPage = 0;

let session;
let choosing = false;
let lastPhase;
let lastBreath;
let mockAvailable = false;
let deviceRecording = false;
let micStandby = false;
let physicalMotor;
let sdp31Available = false;
let lastPressure;
let micAirflowSource;
let batteryPercent;
let batteryConfigured = false;

function feedback(message = '') {
  el('feedback').hidden = !message;
  el('feedback').textContent = message;
}

function connectionStatus(label) {
  el('connection').textContent = label;
  el('connect').hidden = Boolean(session);
  el('connect').disabled = choosing || !navigator.bluetooth;
  el('disconnect').hidden = !session;
  updateGuideControls();
  for (const button of document.querySelectorAll('[data-mock]')) button.disabled = !session?.command || !mockAvailable;
}

function updateGuideControls() {
  const link = session?.link;
  const phase = link?.stateReport?.phase;
  const completing = link?.finiteGuideSupported && phase === 5;
  for (const button of document.querySelectorAll('[data-live]')) {
    const command = button.dataset.command;
    button.disabled = !session?.command || (command === '2' && (deviceRecording || completing)) ||
      (command === '3' && completing);
  }
  const finite = el('guide-three-rounds');
  finite.hidden = !session?.command || !link?.finiteGuideSupported;
  finite.disabled = finite.hidden || phase !== 0 || deviceRecording || Boolean(link?.finiteGuideWrite);
}

function eventLine(text) {
  el('empty')?.remove();
  const item = document.createElement('li');
  item.textContent = `${new Date().toLocaleTimeString()}  ${text}`;
  el('events').prepend(item);
  if (el('events').children.length > 32) el('events').lastElementChild.remove();
}

function readState(data, extended) {
  if (!(data instanceof DataView) || data.byteLength !== (extended ? 20 : 17) || data.getUint8(0) !== 1) return;
  const offset = extended ? 3 : 0;
  const count = extended ? data.getUint32(3, true) : data.getUint8(3);
  return {
    phase: data.getUint8(1), emotion: data.getUint8(2),
    count,
    countLabel: !extended && count === 255 ? '≥255' : String(count),
    battery: data.getUint8(4 + offset),
    brightness: data.getUint8(5 + offset), halo: data.getUint8(6 + offset),
    red: data.getUint8(7 + offset), green: data.getUint8(8 + offset), blue: data.getUint8(9 + offset),
    flags: data.getUint8(10 + offset),
    current: data.getInt16(11 + offset, true), peak: data.getInt16(13 + offset, true),
    remaining: data.getUint16(15 + offset, true),
  };
}

function renderState(state) {
  const { phase, emotion, countLabel, flags, remaining, brightness, halo } = state;
  deviceRecording = Boolean(flags & 32);
  audioPanel.setRecordingHint(deviceRecording);
  const wasMicStandby = micStandby;
  micStandby = Boolean(flags & 128);
  if (micStandby !== wasMicStandby) {
    el('mic-status').textContent = micStandby ? '待机' : '恢复采样…';
  }
  audioPanel.setGuiding(phase !== 0);
  el('phase').textContent = phases[phase] ?? '未知';
  el('time').textContent = remaining ? `剩余 ${(remaining / 1000).toFixed(1)} 秒` : '—';
  el('mood').textContent = moods[emotion] ?? '未知';
  el('count').textContent = flags & 64 ? countLabel : `${countLabel} / 3`;
  el('recording-indicator').hidden = !deviceRecording;
  batteryPercent = state.battery;
  mockAvailable = Boolean(flags & 4);
  if (session?.command && !mockAvailable && emotion < moods.length && emotion !== session.lastRecordedEmotion) {
    session.lastRecordedEmotion = emotion;
    recordObservation(session, (id) => observations.noteEmotion(id, emotion, Date.now()));
  }
  lastPressure = [state.current, state.peak, phase];
  renderPressure();
  renderBattery();
  el('light').textContent = `${brightness}% / ${halo}%`;
  el('motor').textContent = mockAvailable ? (flags & 1 ? '震动' : '停止') : motorOutputText();
  el('belly').style.setProperty('--belly', `rgb(${state.red}, ${state.green}, ${state.blue})`);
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

function renderEmotionProfile(link, data) {
  if (data.byteLength !== 10 || data.getUint8(0) !== 1) return;
  const mood = moods[data.getUint8(1)];
  const mode = data.getUint8(2);
  const valence = data.getInt16(3, true);
  const arousal = data.getUint16(5, true);
  if (!mood || !modes[mode] || valence < -1000 || valence > 1000 || arousal > 1000) return;

  link.emotionProfile = true;
  link.emotionMode = mode;
  const color = [7, 8, 9].map((offset) => data.getUint8(offset).toString(16).padStart(2, '0')).join('').toUpperCase();
  const status = el('emotion-profile-status');
  status.textContent = `设备回传 · ${mood} · ${modes[mode]} · 效价 ${valence / 1000} · 唤醒度 ${arousal / 1000} · #${color}`;
  status.hidden = false;
}

function renderBreath(data) {
  if (data.byteLength !== 9 || data.getUint8(0) !== 1) return;
  const sequence = data.getUint16(7, true);
  if (sequence === lastBreath) return;
  lastBreath = sequence;
  const peak = data.getInt16(3, true);
  const input = peak === missingPressure ? '无压差读数' : `峰值 ${peak} Pa`;
  const count = data.getUint8(1);
  eventLine(`第 ${count === 255 ? '≥255' : count} 口 · ${data.getUint8(2) ? '有效' : '未达阈值'} · ${input}`);
}

function observationText(event) {
  if (event.kind === 'emotion') return `情绪 · ${moods[event.emotion] ?? '未知'}`;
  const result = event.valid ? '有效' : '未达阈值';
  const preset = observationHistory.guidePresetNames[event.preset] ?? '节拍未记录';
  const pressure = event.peakPa === null ? '' : ` · 峰值 ${event.peakPa} Pa`;
  return `呼吸 · ${preset} · ${result}${pressure}`;
}

function renderObservationDays() {
  const start = observationDaysPerPage * observationDayPage;
  el('observation-days').replaceChildren(...observationDays.slice(start, start + observationDaysPerPage).map((day) => {
    const row = document.createElement('tr');
    const date = document.createElement('th');
    date.scope = 'row';
    const time = document.createElement('time');
    time.dateTime = day.date;
    time.textContent = day.date;
    date.append(time);
    row.append(date);
    for (const value of [day.total.toLocaleString(), day.valid.toLocaleString(), `${Math.round(day.valid / day.total * 100)}%`]) {
      const cell = row.insertCell();
      cell.textContent = value;
    }
    return row;
  }));
  el('observation-day-pages').hidden = observationDays.length <= observationDaysPerPage;
  el('observation-newer').disabled = observationDayPage === 0;
  el('observation-older').disabled = start + observationDaysPerPage >= observationDays.length;
}

async function renderObservations(deviceId) {
  const revision = ++observationRevision;
  const summary = await observations.summary(deviceId);
  if (observationDevice !== deviceId || revision !== observationRevision) return;
  const { breathCount, validBreathCount, events, persistent, daily } = summary;
  observationDays = daily ?? [];
  observationDayPage = Math.min(observationDayPage, Math.max(0, Math.ceil(observationDays.length / observationDaysPerPage) - 1));
  const undatedCount = breathCount - observationDays.reduce((total, day) => total + day.total, 0);
  el('observation-daily').hidden = !breathCount;
  el('observation-daily-note').hidden = undatedCount <= 0;
  el('observation-daily-note').textContent = `${undatedCount.toLocaleString()} 口仅计入累计次数。`;
  el('observation-daily-table').hidden = !observationDays.length;
  renderObservationDays();
  el('observation-summary').hidden = false;
  el('observation-total').textContent = breathCount.toLocaleString();
  el('observation-valid').textContent = validBreathCount.toLocaleString();
  el('observation-rate').textContent = breathCount ? `${Math.round(validBreathCount / breathCount * 100)}%` : '—';
  el('observation-status').textContent = (persistent ? '仅统计此浏览器已收到的回传' : '浏览器暂无法持久保存，本页关闭后临时记录会丢失') +
    observationDetailNote;
  el('observation-export').disabled = !events.length;
  el('observation-export-daily').disabled = !observationDays.length;
  el('observation-list').replaceChildren(...events.map((event) => {
    const row = document.createElement('li');
    const time = document.createElement(event.completionTimeUnknown ? 'span' : 'time');
    if (event.completionTimeUnknown) time.textContent = '完成时间未知';
    else {
      const timestamp = new Date(event.timestampMs);
      time.dateTime = timestamp.toISOString();
      time.textContent = observationDate.format(timestamp);
    }
    const description = document.createElement('span');
    description.textContent = observationText(event);
    row.append(time, description);
    return row;
  }));
}

function showObservationDevice(deviceId) {
  if (!observations || !deviceId || observationDevice === deviceId) return;
  observationDevice = deviceId;
  observationDayPage = 0;
  el('observation-list').replaceChildren();
  el('observation-export').disabled = true;
  el('observation-export-daily').disabled = true;
  el('observation-summary').hidden = true;
  el('observation-daily').hidden = true;
  el('observation-status').textContent = '读取本地记录…';
  void renderObservations(deviceId);
}

async function refreshObservations() {
  if (observationDevice) return renderObservations(observationDevice);
  const recent = await observations.recentDevice();
  if (!observationDevice && !session?.command) showObservationDevice(recent);
}

function refreshVisibleObservations() {
  if (document.hidden || observationRefreshPending) return;
  observationRefreshPending = true;
  requestAnimationFrame(() => {
    observationRefreshPending = false;
    if (!document.hidden) void refreshObservations();
  });
}

function recordObservation(current, write) {
  const deviceId = current.device.id;
  if (!observations || !deviceId) return;
  showObservationDevice(deviceId);
  void write(deviceId).then((changed) => {
    if (changed && observationDevice === deviceId) return renderObservations(deviceId);
  });
}

async function retryGattSetup(link, active, operation) {
  const signal = link.controller.signal;
  for (const delay of [0, 200, 500, 1000]) {
    if (!active()) return;
    if (delay) {
      await new Promise((resolve) => {
        const finish = () => {
          clearTimeout(timer);
          signal.removeEventListener('abort', finish);
          resolve();
        };
        const timer = setTimeout(finish, delay);
        signal.addEventListener('abort', finish, { once: true });
      });
      if (!active()) return;
    }
    try {
      return await operation();
    } catch (error) {
      if (error.name === 'NotFoundError') return;
    }
  }
}

async function observeBreaths(current, primary, link) {
  const deviceId = current.device.id;
  const active = () => session === current && linkActive(link) && current.device.gatt.connected && !mockAvailable;
  if (!deviceId || !active()) return;
  const initialCount = link.stateReport?.count;
  showObservationDevice(deviceId);

  const refresh = (changed) => {
    if (changed && active() && observationDevice === deviceId) return renderObservations(deviceId);
  };
  const sync = observationHistory.createBreathHistorySync({
    isActive: active,
    onBreath: (bootKey, breath) => active() && observations.noteBreath(deviceId, bootKey, breath),
    onReplay: refresh,
  });
  const record = (entry, onAdvance) => {
    if (active()) {
      return sync.observe(entry, onAdvance).then(refresh).catch(() => {});
    }
  };
  const reader = observationHistory.createBreathObservationReader((entry) => record(entry, link.breathTail?.noteLive));
  const get = (number) => retryGattSetup(link, active,
    () => enqueueGatt(() => optionalCharacteristic(primary, number), link));
  const queryPage = (channel, operation) => observationHistory.withBreathHistoryLock(
    deviceId, channel, link.controller.signal, () => enqueueGatt(operation, link));

  const live = await get('a');
  if (live && active()) await retryGattSetup(link, active, () => observeGatt(link, live, reader.notify));
  if (!active()) return;

  const replay = await get('b');
  if (replay && active()) {
    await sync.start((afterSequence) => {
      const request = Uint8Array.of(1, 0, 0, 0, 0);
      new DataView(request.buffer).setUint32(1, afterSequence, true);
      return queryPage('replay', async () => {
        if (!active()) return;
        await replay.writeValueWithResponse(request);
        if (active()) return replay.readValue();
      });
    });
  }

  const readLatest = async () => {
    const entry = await enqueueGatt(() => reader.readCached(() => live.readValue()), link).catch(() => undefined);
    await record(entry);
  };
  // Replay carries the completion time. Read the cached live value after processing it.
  if (live && active()) await readLatest();
  if (!active()) return;
  if (replay || live) {
    link.breathTail = observationHistory.createBreathTailRecovery({
      isActive: active,
      recover: replay ? sync.recoverTail : readLatest,
    });
    link.breathTail.observeCount(initialCount);
    link.breathTail.observeCount(link.stateReport?.count);
  }
  let retained;
  const backfill = observationHistory.createRetainedBreathBackfill({
    readPage: (afterCursor) => queryPage('retained', async () => {
      if (!active()) return;
      try { retained ??= await primary.getCharacteristic(characteristic(0x12)); } catch (error) {
        if (error.name === 'NotFoundError') return null;
        throw error;
      }
      if (!active()) return;
      await retained.writeValueWithResponse(observationHistory.createRetainedBreathQuery(afterCursor));
      if (active()) return retained.readValue();
    }),
    onBreath: (bootKey, breath) => active() && observations.noteBreath(deviceId, bootKey, breath),
    isActive: active,
    onStatus: showRetainedHistory,
    onProgress: () => refresh(true),
  });
  link.retained = backfill;
  await backfill.start();
}

function showRetainedHistory(state) {
  const text = observationHistory?.retainedBreathStatusText?.[state] ?? '';
  el('observation-retained-status').textContent = text;
  el('observation-retained-controls').hidden = !text;
  el('observation-retained-retry').hidden = state !== 'failed';
}

async function exportObservations(daily) {
  const deviceId = observationDevice;
  if (!deviceId) return;
  const records = daily ? (await observations.summary(deviceId)).daily : await observations.records(deviceId);
  if (observationDevice !== deviceId || !records.length) return;
  const csv = daily ? observationHistory.formatDailyObservationCsv(records) : observationHistory.formatObservationCsv(records, moods);
  const url = URL.createObjectURL(new Blob([csv], {type: 'text/csv;charset=utf-8'}));
  const link = document.createElement('a');
  link.href = url;
  link.download = observationHistory.observationCsvFilename(deviceId, daily);
  link.click();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}

if (observations) {
  el('observation-retained-retry').addEventListener('click', () => void session?.link?.retained?.retry());
  el('observation-newer').addEventListener('click', () => {
    --observationDayPage;
    renderObservationDays();
  });
  el('observation-older').addEventListener('click', () => {
    ++observationDayPage;
    renderObservationDays();
  });
  void refreshObservations();
  window.addEventListener('focus', refreshVisibleObservations);
  document.addEventListener('visibilitychange', refreshVisibleObservations);
  el('observation-export').addEventListener('click', () => void exportObservations(false));
  el('observation-export-daily').addEventListener('click', () => void exportObservations(true));
}

function renderPressure() {
  if (!lastPressure) return;
  const [current, peak, phase] = lastPressure;
  const waiting = phase <= 1 && (sdp31Available || mockAvailable);
  const source = micAirflowSource ?? (waiting ? '等待校准' : '气流 DO');
  const reading = current === missingPressure ? source : `${current} Pa`;
  el('pressure').textContent = `${reading} / ${peak === missingPressure ? '—' : `${peak} Pa`}`;
}

function renderHardware(data) {
  if (data.byteLength !== 16 || data.getUint8(0) !== 1) return;
  const flags = data.getUint8(1);
  el('hardware').hidden = !(flags & (1 | 4 | 8));
  if (el('hardware').hidden) return;
  const micStatus = micStandby ? '待机' : (flags & 2 ? '采样中' : (flags & 1 ? '等待数据' : '启动失败'));
  el('mic-status').textContent = micStatus;
  el('mic-samples').textContent = `${data.getUint32(2, true).toLocaleString()} / ${data.getUint32(6, true).toLocaleString()}`;
  el('mic-peak').textContent = !micStandby && (flags & 2) ? data.getUint16(10, true) : '—';
  el('button-input').textContent = flags & 4 ? `${flags & 64 ? 1 : 0} · ${flags & 128 ? '按下' : '释放'}` : '—';
  el('button-count').textContent = flags & 4 ? data.getUint16(12, true) : '—';
  el('airflow-input').textContent = flags & 8 ? `${flags & 16 ? 1 : 0} · ${flags & 32 ? '有气流' : '静止'} / ${data.getUint16(14, true)}` : '—';
}

function renderMicFaults(data) {
  if (data && (data.byteLength !== 15 || data.getUint8(0) !== 1)) return;
  const ready = Boolean(data && (data.getUint8(1) & 1));
  el('hardware-mic-fault-counts').hidden = !ready;
  el('hardware-mic-last-fault').hidden = !ready;
  el('mic-fault-counts').textContent = ready
    ? [3, 7, 11].map((offset) => data.getUint32(offset, true).toLocaleString()).join(' / ')
    : '—';
  const causes = ['无', 'DMA 队列溢出', '录音缓冲区溢出', 'I²S 读取错误'];
  const fault = ready ? data.getUint8(2) : 0;
  el('mic-last-fault').textContent = ready ? (causes[fault] ?? `未知（${fault}）`) : '—';
}

function renderMicAirflow(data) {
  if (data && (data.byteLength !== 10 || data.getUint8(0) !== 1 ||
               data.getUint8(2) >= airflowSources.length || data.getUint8(3) !== 0)) return;
  const flags = data?.getUint8(1) ?? 0;
  const enabled = Boolean(flags & 1);
  micAirflowSource = enabled ? airflowSources[data.getUint8(2)] : undefined;
  el('hardware-mic-airflow').hidden = !enabled;
  el('hardware-mic-airflow-levels').hidden = !enabled;

  let status = '—';
  let levels = '—';
  if (enabled) {
    const ready = Boolean(flags & 2);
    const calibrated = Boolean(flags & 4);
    status = `${micAirflowSource} · ${ready ? '采样有效' : '等待有效采样'} · ${calibrated ? '已校准' : '等待校准'}`;
    if (ready && calibrated && (flags & 8)) status += ' · 麦克风判为候选';
    levels = [ready ? data.getUint16(4, true) : '—', ready ? data.getUint16(6, true) : '—',
      calibrated ? data.getUint16(8, true) : '—'].join(' / ');
  }
  el('mic-airflow-status').textContent = status;
  el('mic-airflow-levels').textContent = levels;
  renderPressure();
}

function motorOutputText() {
  return physicalMotor === undefined ? '未启用' : (physicalMotor ? '驱动开启' : '驱动关闭');
}

function renderBattery() {
  if (batteryPercent === undefined || batteryPercent === 255) {
    el('battery').textContent = batteryConfigured ? '等待数据' : (batteryPercent === 255 ? '未接入' : '—');
    return;
  }
  el('battery').textContent = `${batteryConfigured ? '约 ' : ''}${batteryPercent}%`;
}

function renderPeripherals(data) {
  if (data && (![5, 7, 9].includes(data.byteLength) || data.getUint8(0) !== 1)) return;
  const flags = data ? data.getUint8(1) : 0;
  physicalMotor = flags & 2 ? Boolean(flags & 16) : undefined;
  if (!mockAvailable) el('motor').textContent = motorOutputText();
  el('hardware-led').hidden = !(flags & 1);
  el('hardware-fsr').hidden = !(flags & 4);
  el('fsr-input').textContent = flags & 8 ? `${data.getUint8(4)}% / ${data.getUint16(2, true)}` : '—';
  const sdp31Configured = data?.byteLength >= 7 && Boolean(flags & 32);
  sdp31Available = sdp31Configured && Boolean(flags & 64);
  el('hardware-sdp31').hidden = !sdp31Configured;
  el('sdp31-input').textContent = sdp31Available ? `${data.getInt16(5, true)} Pa` : '等待数据';
  batteryConfigured = data?.byteLength === 9 && Boolean(flags & 128);
  el('hardware-battery').hidden = !batteryConfigured;
  const batteryMv = batteryConfigured ? data.getUint16(7, true) : 0xffff;
  el('battery-input').textContent = batteryMv === 0xffff ? '等待数据' : `${batteryMv} mV`;
  renderBattery();
  renderPressure();
}

function reconnect(current) {
  if (session !== current || current.timer) return;
  connectionStatus(current.connectedOnce ? '蓝牙断开，正在重连' : '正在重试连接');
  current.timer = setTimeout(() => {
    current.timer = undefined;
    attach(current);
  }, 1500);
}

function linkActive(link) {
  return Boolean(link && session?.link === link);
}

function endLink(current, resumeDownload, reason = new Error('蓝牙连接已断开')) {
  const link = current.link;
  if (!link) return;
  current.link = undefined;
  current.command = undefined;
  clearTimeout(link.handshakeTimer);
  clearTimeout(link.guideStateTimer);
  link.retained?.stop();
  link.breathTail?.stop();
  showRetainedHistory('idle');
  link.controller.abort(reason);
  for (const [source, listener] of link.listeners) {
    source.removeEventListener('characteristicvaluechanged', listener);
  }
  renderMicFaults();
  renderMicAirflow();
  el('emotion-profile-status').hidden = true;
  ledSettings?.disconnect();
  audioPanel.disconnect(resumeDownload);
}

function closeSession() {
  const current = session;
  if (!current) return;
  session = undefined;
  clearTimeout(current.timer);
  current.device.removeEventListener('gattserverdisconnected', current.onDisconnect);
  if (current.link) endLink(current, false);
  else audioPanel.disconnect(false);
  current.device.gatt.disconnect();
  el('recording-indicator').hidden = true;
  mockAvailable = false;
  deviceRecording = false;
  micStandby = false;
  renderPeripherals();
  el('backend').hidden = true;
  connectionStatus('已断开 · 保留最后一次回传');
}

function optionalCharacteristic(primary, number) {
  return primary.getCharacteristic(characteristic(number)).catch((error) => {
    if (error.name !== 'NotFoundError') throw error;
  });
}

async function observeGatt(link, source, render, { readInitial = false, recoverSetup = false } = {}) {
  let hasReport = false;
  let readEvents;
  const accept = (value) => {
    if (!linkActive(link) || render(value) === false) return false;
    hasReport = true;
    return true;
  };
  const listener = ({ target }) => {
    if (!linkActive(link)) return;
    if (readEvents) readEvents.push(target.value);
    else accept(target.value);
  };
  if (!linkActive(link)) return;
  const subscription = [source, listener];
  const detach = () => {
    source.removeEventListener('characteristicvaluechanged', listener);
    const index = link.listeners.indexOf(subscription);
    if (index !== -1) link.listeners.splice(index, 1);
  };
  source.addEventListener('characteristicvaluechanged', listener);
  link.listeners.push(subscription);
  async function read() {
    const events = readEvents = [];
    let value;
    let failure;
    try {
      value = await source.readValue();
    } catch (error) {
      failure = error;
    } finally {
      readEvents = undefined;
    }
    // Give a genuine notification priority over the event emitted for the read itself.
    let notified = false;
    for (const packet of events) {
      if (packet !== value && accept(packet)) notified = true;
    }
    if (notified) return true;
    if (failure) throw failure;
    return accept(value);
  }
  try {
    const run = (operation) => recoverSetup
      ? retryGattSetup(link, () => linkActive(link), () => enqueueGatt(operation, link))
      : enqueueGatt(operation, link);
    const subscribed = await run(async () => {
      await source.startNotifications();
      return true;
    });
    if (!linkActive(link)) return;
    if (!subscribed) throw new Error('暂未订阅设备状态');
    if (readInitial && !hasReport) {
      const initial = await run(async () => {
        if (hasReport) return true;
        const received = await read();
        if (!linkActive(link)) return;
        if (recoverSetup && !received) throw new Error('设备状态格式无效');
        return true;
      });
      if (linkActive(link) && !initial && !hasReport) throw new Error('暂未读到有效的设备状态');
    }
    return read;
  } catch (error) {
    detach();
    throw error;
  }
}

function watchGuideState(link, delay = guideStateSilenceMs, attempt = 0) {
  clearTimeout(link.guideStateTimer);
  const state = link.stateReport;
  if (!link.readState || !state || state.phase < 1 || state.phase > 6 || (state.flags & 32)) return;
  // Object identity prevents queued reads and late failures from replacing newer telemetry.
  const stillWaiting = () => linkActive(link) && link.stateReport === state;
  link.guideStateTimer = setTimeout(async () => {
    try {
      await enqueueGatt(async () => {
        if (stillWaiting()) await link.readState();
      }, link);
    } catch {
      // A temporary status read failure can recover without disconnecting.
    }
    if (!stillWaiting()) return;
    el('time').textContent = '设备状态暂未回传';
    if (attempt < guideStateRetryDelays.length) watchGuideState(link, guideStateRetryDelays[attempt], attempt + 1);
  }, delay);
}

async function observeState(primary, link) {
  const get = (number) => retryGattSetup(link, () => linkActive(link),
    () => enqueueGatt(() => optionalCharacteristic(primary, number), link));
  async function subscribe(source, extended) {
    link.readState = await observeGatt(link, source, (data) => {
      const state = readState(data, extended);
      if (!state) return false;
      link.stateReport = state;
      link.breathTail?.observeCount(state.count);
      if (session.command) renderState(state);
      watchGuideState(link);
      return true;
    }, { readInitial: true, recoverSetup: true });
    if (linkActive(link)) watchGuideState(link);
  }

  let extended;
  try {
    extended = await get(0x10);
    if (extended) {
      await subscribe(extended, true);
      return;
    }
  } catch {
    if (linkActive(link)) {
      link.stateReport = undefined;
      if (extended) await enqueueGatt(() => extended.stopNotifications(), link).catch(() => {});
    }
  }
  if (!linkActive(link)) return;
  const legacy = await get(2);
  if (!linkActive(link)) return;
  if (!legacy) throw new Error('暂未找到设备状态特征');
  await subscribe(legacy, false);
}

async function observeOptionalDiagnostic(primary, link, number, render) {
  try {
    const source = await enqueueGatt(() => optionalCharacteristic(primary, number), link);
    if (source) await observeGatt(link, source, render, { readInitial: true });
  } catch {
    // Optional diagnostics may be unavailable while other GATT features remain usable.
  }
}

function retryLink(current, error) {
  if (current.connectedOnce || ++current.attempts < 3) {
    reconnect(current);
  } else {
    closeSession();
    const detail = error?.message ?? '蓝牙链路已断开';
    feedback(`无法连接设备。请确认开发板运行联调固件后重试。${detail}`);
  }
}

function interruptLink(current, link, error) {
  if (session !== current || current.link !== link) return;
  endLink(current, current.connectedOnce, error);
  current.device.gatt.disconnect();
  renderPeripherals();
  el('recording-indicator').hidden = true;
  retryLink(current, error);
  if (session === current && error) feedback(error.message);
}

function runGattRequest(link, operation) {
  if (!linkActive(link) || !link.current.device.gatt.connected) {
    return Promise.reject(new Error('蓝牙连接已断开'));
  }
  const timer = link.current.command ? setTimeout(() => {
    interruptLink(link.current, link, new Error('蓝牙请求超时，正在重连。'));
  }, gattRequestTimeoutMs) : undefined;
  const work = Promise.resolve().then(() => {
    if (!linkActive(link)) throw link.controller.signal.reason;
    return operation();
  });
  return untilLinkEnds(link, work).finally(() => clearTimeout(timer));
}

function monitoredService(link, service) {
  const characteristics = new WeakMap();
  return {
    async getCharacteristic(uuid) {
      const source = await runGattRequest(link, () => service.getCharacteristic(uuid));
      if (!source) return source;
      if (!characteristics.has(source)) {
        characteristics.set(source, new Proxy(source, {
          get(target, key) {
            const value = Reflect.get(target, key, target);
            if (typeof value !== 'function') return value;
            if (gattRequestMethods.has(key)) return (...args) => runGattRequest(link, () => value.apply(target, args));
            return value.bind(target);
          },
        }));
      }
      return characteristics.get(source);
    },
  };
}

async function attach(current) {
  if (session !== current || current.link) return;
  const link = { current, controller: new AbortController(), listeners: [], queue: Promise.resolve(), pendingWrites: 0 };
  current.link = link;
  link.handshakeTimer = setTimeout(() => interruptLink(current, link, new Error('蓝牙连接超时，正在重试。')),
    gattHandshakeTimeoutMs);
  try {
    const gatt = await current.device.gatt.connect();
    if (!linkActive(link)) {
      if (session?.device !== current.device || !session.link) gatt.disconnect();
      return;
    }
    link.transportConnected = true;
    const primary = monitoredService(link, await runGattRequest(link, () => gatt.getPrimaryService(service)));
    if (!linkActive(link)) return;
    const command = await primary.getCharacteristic(characteristic(1));
    if (!linkActive(link)) return;
    const breath = await primary.getCharacteristic(characteristic(3));
    if (!linkActive(link)) return;
    const hardware = await optionalCharacteristic(primary, 4);
    if (!linkActive(link)) return;
    const peripherals = await optionalCharacteristic(primary, 8);
    if (!linkActive(link)) return;
    lastPhase = undefined;
    // The firmware restarts its report sequence after reboot.
    lastBreath = undefined;
    await observeState(primary, link);
    await observeGatt(link, breath, renderBreath);
    if (hardware) {
      await observeGatt(link, hardware, renderHardware, { readInitial: true });
    } else {
      el('hardware').hidden = true;
    }
    if (peripherals) {
      await observeGatt(link, peripherals, renderPeripherals, { readInitial: true });
    } else {
      renderPeripherals();
    }
    await observeOptionalDiagnostic(primary, link, 'f', (data) => renderEmotionProfile(link, data));
    if (!linkActive(link)) return;
    if (!gatt.connected) throw new Error('蓝牙链路已断开');
    clearTimeout(link.handshakeTimer);
    current.command = command;
    current.connectedOnce = true;
    feedback();
    connectionStatus(`已连接 ${current.device.name}`);
    renderState(link.stateReport);
    void ledSettings?.connect({
      primary,
      run: (operation) => enqueueGatt(operation, link),
      send: (packet) => enqueueGatt(() => command.writeValueWithResponse(packet), link),
    });
    if (observations && !mockAvailable) void observeBreaths(current, primary, link).catch(() => {});
    const audioSetup = audioPanel.connect(primary, current, link);
    audioPanel.setRecordingHint(deviceRecording);
    await audioSetup.catch((error) => {
      if (!linkActive(link)) return;
      el('audio-storage').hidden = false;
      el('audio-status').textContent = `读取设备录音区失败。${error.message}`;
    });
    if (linkActive(link)) {
      void observeOptionalDiagnostic(primary, link, 'c', renderMicFaults);
      void observeOptionalDiagnostic(primary, link, 'd', renderMicAirflow);
      void observeOptionalDiagnostic(primary, link, 0x0e, (data) => {
        if (!(data instanceof DataView) || data.byteLength !== 3 || data.getUint8(0) !== 1) return false;
        link.finiteGuideSupported = (data.getUint8(1) & 0x81) === 0x81;
        updateGuideControls();
        return true;
      });
    }
  } catch (error) {
    interruptLink(current, link, error);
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
      const link = current.link;
      if (!link?.transportConnected || current.device.gatt.connected) return;
      interruptLink(current, link);
    };
    device.addEventListener('gattserverdisconnected', current.onDisconnect);
    session = current;
    lastSync = undefined;
    connectionStatus('正在连接');
    void attach(current);
  } catch (error) {
    connectionStatus('等待连接');
    if (error.name !== 'NotFoundError') feedback(`设备选择失败。${error.message}`);
  } finally {
    choosing = false;
    el('connect').disabled = !navigator.bluetooth;
  }
});

el('disconnect').addEventListener('click', closeSession);

function enqueueGatt(operation, link = session?.link) {
  if (!linkActive(link)) return Promise.reject(new Error('蓝牙连接已断开'));
  const result = link.queue.then(async () => {
    if (!linkActive(link)) throw new Error('蓝牙连接已断开');
    return operation();
  });
  link.queue = result.catch(() => {});
  return untilLinkEnds(link, result);
}

function untilLinkEnds(link, work) {
  return new Promise((resolve, reject) => {
    const signal = link.controller.signal;
    const disconnected = () => reject(signal.reason);
    if (signal.aborted) disconnected();
    else signal.addEventListener('abort', disconnected, { once: true });
    work.then(
      (value) => {
        signal.removeEventListener('abort', disconnected);
        if (linkActive(link)) resolve(value);
        else disconnected();
      },
      (error) => {
        signal.removeEventListener('abort', disconnected);
        reject(error);
      },
    );
  });
}

function send(packet) {
  const link = session?.link;
  const command = session?.command;
  if (!linkActive(link) || !command) return Promise.resolve(false);
  link.pendingWrites += 1;
  return enqueueGatt(() => command.writeValueWithResponse(packet), link).then(() => {
    if (!linkActive(link)) return false;
    feedback();
    return true;
  }).catch((error) => {
    if (linkActive(link)) feedback(`指令发送失败。${error.message}`);
    return false;
  }).finally(() => { link.pendingWrites -= 1; });
}

const packet = (operation, ...args) => Uint8Array.of(1, operation, ...args);
for (const button of document.querySelectorAll('[data-command]')) {
  button.addEventListener('click', () => send(packet(Number(button.dataset.command))));
}
el('guide-three-rounds').addEventListener('click', async (event) => {
  if (event.currentTarget.disabled) return;
  const link = session.link;
  link.finiteGuideWrite = true;
  updateGuideControls();
  try {
    await send(packet(21, 0));
  } finally {
    link.finiteGuideWrite = false;
    if (linkActive(link)) updateGuideControls();
  }
});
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

function sendEmotionSync({emotion, valence, arousal}) {
  const link = session?.link;
  const rich = Boolean(link?.emotionProfile);
  const syncing = packet(rich ? 17 : 1, emotion, rich ? link.emotionMode : 0, 0, 0, 0, 0, ...colors[emotion]);
  const fields = new DataView(syncing.buffer);
  fields.setInt16(4, valence, true);
  fields.setUint16(6, arousal, true);
  return send(syncing);
}

el('sync').addEventListener('click', async () => {
  if (!el('valence').reportValidity() || !el('arousal').reportValidity()) return;
  const current = session;
  const profile = {
    emotion: Number(el('emotion').value),
    valence: Math.round(el('valence').valueAsNumber * 1000),
    arousal: Math.round(el('arousal').valueAsNumber * 1000),
  };
  if (await sendEmotionSync(profile) && session === current) current.lastSync = profile;
});

el('feed').addEventListener('click', async () => {
  const current = session;
  const category = el('category').selectedIndex;
  if (await send(packet(5, category)) && session === current) {
    const emotion = feedMoods[category];
    el('emotion').value = emotion;
    if (current.lastSync && current.lastSync.emotion !== emotion) {
      const [valence, arousal] = moodMetrics[emotion];
      current.lastSync = {emotion, valence, arousal};
    }
  }
});

setInterval(() => {
  if (el('periodic').checked && session?.lastSync && !session.link?.pendingWrites) sendEmotionSync(session.lastSync);
}, 5000);

connectionStatus('等待连接');
if (!navigator.bluetooth) feedback('此页面需要支持 Web Bluetooth 的 Chrome 或 Edge，并从 localhost 或 HTTPS 打开。');
