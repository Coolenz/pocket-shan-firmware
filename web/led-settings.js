(function () {
  'use strict';

  const layouts = ['全灯同步', '单圈扩亮', '九宫格'];
  const ring = 1;
  const grid = 2;
  const actions = { preview: 1, save: 2, defaults: 3, revert: 4 };
  const retryDelays = [100, 250, 500, 1000, 1500];
  const resultMessages = {
    1: '玩具不支持这组灯效设置。请检查灯板布局与参数。',
    2: '玩具正在处理其他操作。稍后可重试。',
    3: '玩具未能写入板载存储。可以重试保存。',
  };

  function validSettings(settings, count) {
    const { layout, scale, halo, origin } = settings;
    return Number.isInteger(layout) && layout >= 0 && layout < layouts.length &&
      (layout !== grid || count === 9) &&
      Number.isInteger(scale) && scale >= 0 && scale <= 100 &&
      Number.isInteger(halo) && halo >= 1 && halo <= 100 &&
      Number.isInteger(origin) && origin >= 0 && origin < count;
  }

  function readReport(data) {
    if (!(data instanceof DataView) || data.byteLength !== 12 || data.getUint8(0) !== 1) return;
    const count = data.getUint8(1);
    const flags = data.getUint8(2);
    const result = data.getUint8(3);
    const settings = {
      layout: data.getUint8(8), scale: data.getUint8(9), halo: data.getUint8(10), origin: data.getUint8(11),
    };
    if (count < 1 || count > 32 || result > 3 || !validSettings(settings, count)) return;
    return { count, preview: Boolean(flags & 1), saved: Boolean(flags & 2), result,
      token: data.getUint32(4, true), settings };
  }

  function command(action, token, settings) {
    const bytes = Uint8Array.of(1, 22, action, 0, 0, 0, 0,
      settings?.layout ?? 0, settings?.scale ?? 0, settings?.halo ?? 0, settings?.origin ?? 0);
    new DataView(bytes.buffer).setUint32(3, token, true);
    return bytes;
  }

  function createPanel({ root, uuid }) {
    root.hidden = true;
    root.classList.add('led-settings');
    root.innerHTML = `
      <div class="led-settings-heading">
        <h3>灯效设置</h3>
        <p data-led="source"></p>
      </div>
      <div class="led-settings-fields">
        <label>灯板布局<select data-led="layout">
          ${layouts.map((label, value) => `<option value="${value}">${label}</option>`).join('')}
        </select></label>
        <label>整体亮度 %<input data-led="scale" type="number" required min="0" max="100" step="1"></label>
        <label>最小光晕 %<input data-led="halo" type="number" required min="1" max="100" step="1"></label>
        <label data-led="origin-field">灯环起点<select data-led="origin"></select></label>
      </div>
      <div class="led-settings-actions">
        <button type="button" data-led-action="preview">在玩具上预览</button>
        <button type="button" class="primary" data-led-action="save">保存到玩具</button>
        <button type="button" data-led-action="defaults">预览出厂默认</button>
        <button type="button" data-led-action="revert">还原已保存</button>
      </div>
      <p data-led="status" role="status"></p>`;

    const get = (field) => root.querySelector(`[data-led="${field}"]`);
    const layout = get('layout'), scale = get('scale'), halo = get('halo'), origin = get('origin');
    const originField = get('origin-field');
    const sourceText = get('source'), status = get('status');
    const buttons = [...root.querySelectorAll('[data-led-action]')];
    let current;

    function formSettings() {
      return { layout: Number(layout.value), scale: scale.valueAsNumber, halo: halo.valueAsNumber,
        origin: Number(origin.value) - 1 };
    }

    function showSettings({ layout: mode, scale: brightness, halo: minimumHalo, origin: firstPixel }) {
      layout.value = String(mode);
      scale.value = String(brightness);
      halo.value = String(minimumHalo);
      origin.value = String(firstPixel + 1);
    }

    function controls() {
      if (!current?.report) return;
      const busy = Boolean(current.pending);
      const settings = formSettings();
      originField.hidden = settings.layout !== ring;
      for (const field of [layout, scale, halo, origin]) field.disabled = busy;
      for (const button of buttons) {
        const action = actions[button.dataset.ledAction];
        button.disabled = busy || (action <= actions.save && !validSettings(settings, current.report.count));
        if (action === actions.revert) button.textContent = current.report.saved ? '还原已保存' : '还原出厂默认';
      }
    }

    function setStatus(text, error = false) {
      status.textContent = text;
      status.classList.toggle('led-settings-error', error);
    }

    function receive(link, value) {
      if (current !== link) return false;
      const report = readReport(value);
      if (!report) return false;
      if (link.report?.count !== report.count) {
        layout.options[grid].disabled = report.count !== 9;
        origin.replaceChildren(...Array.from({ length: report.count }, (_, index) => {
          const option = root.ownerDocument.createElement('option');
          option.value = option.textContent = String(index + 1);
          return option;
        }));
      }
      link.report = report;
      const state = report.preview ? '正在预览' : report.saved ? '已保存' : '出厂默认';
      sourceText.textContent = `${report.count} 颗灯 · ${state}`;

      if (link.pending?.token === report.token) {
        const { action, timer } = link.pending;
        clearTimeout(timer);
        link.pending = undefined;
        if (report.result) {
          setStatus(resultMessages[report.result], true);
        } else if (action === actions.save && (!report.saved || report.preview)) {
          setStatus('玩具未确认写入板载存储。可以重试保存。', true);
        } else {
          link.dirty = false;
          const messages = {
            [actions.preview]: '已在玩具上预览。点击保存可保留。',
            [actions.save]: '已保存到玩具。',
            [actions.defaults]: '已预览出厂默认灯效。点击保存可保留。',
            [actions.revert]: report.saved ? '已还原已保存灯效。' : '已还原出厂默认灯效。',
          };
          setStatus(messages[action]);
        }
      }
      if (!link.dirty) showSettings(report.settings);
      root.hidden = false;
      controls();
      return true;
    }

    async function readCurrent(link) {
      const events = link.readEvents = [];
      let value;
      let failure;
      try {
        value = await link.source.readValue();
      } catch (error) {
        failure = error;
      } finally {
        link.readEvents = undefined;
      }
      // A GATT read may also emit a value event. Prefer independent notifications during that read.
      let received = false;
      for (const event of events) {
        if (event !== value) received = receive(link, event) || received;
      }
      if (received) return;
      if (failure) throw failure;
      receive(link, value);
    }

    function fail(link, request, message) {
      if (current !== link || link.pending !== request) return;
      link.pending = undefined;
      setStatus(message, true);
      controls();
    }

    function retryRead(link, request, attempt = 0) {
      if (current !== link || link.pending !== request) return;
      if (attempt === retryDelays.length) {
        fail(link, request, '暂未收到玩具确认。可以重试。');
        return;
      }
      request.timer = setTimeout(async () => {
        try {
          await link.run(() => {
            if (current === link && link.pending === request) return readCurrent(link);
          });
        } catch { /* The same action can still finish on a later read or notification. */ }
        retryRead(link, request, attempt + 1);
      }, retryDelays[attempt]);
    }

    async function apply(action) {
      const link = current;
      if (!link?.report || link.pending) return;
      const settings = action <= actions.save ? formSettings() : undefined;
      if (settings && !validSettings(settings, link.report.count)) return;
      const token = crypto.getRandomValues(new Uint32Array(1))[0] || 1;
      const request = link.pending = { action, token };
      controls();
      setStatus(action === actions.save ? '正在等待玩具保存…' : '正在等待玩具确认…');
      let sent = false;
      try {
        sent = await link.send(command(action, token, settings)) !== false;
      } catch { /* The board may have received the request before the response was interrupted. */ }
      if (current !== link || link.pending !== request) return;
      if (!sent) setStatus('蓝牙响应中断，正在核对玩具…');
      retryRead(link, request);
    }

    function noteEdit() {
      if (!current?.report) return;
      const settings = formSettings();
      current.dirty = Object.entries(settings).some(([key, value]) => value !== current.report.settings[key]);
      setStatus(current.dirty ? '灯效改动尚未发送。' : '');
      controls();
    }

    for (const field of [layout, scale, halo, origin]) field.addEventListener('input', noteEdit);
    for (const button of buttons) button.addEventListener('click', () => void apply(actions[button.dataset.ledAction]));

    function disconnect() {
      const link = current;
      current = undefined;
      clearTimeout(link?.pending?.timer);
      if (link?.source) link.source.removeEventListener('characteristicvaluechanged', link.listener);
      root.hidden = true;
      setStatus('');
    }

    async function connect({ primary, run, send }) {
      disconnect();
      const link = current = { run, send };
      try {
        const source = await run(() => primary.getCharacteristic(uuid(0x15)));
        if (current !== link || !source) return;
        link.source = source;
        link.listener = ({ target }) => {
          if (current !== link) return;
          if (link.readEvents) link.readEvents.push(target.value);
          else receive(link, target.value);
        };
        source.addEventListener('characteristicvaluechanged', link.listener);
        try {
          await run(() => source.startNotifications());
        } catch { /* The status can still be read on demand. */ }
        if (current === link && !link.report) await run(() => readCurrent(link));
      } catch { /* Older devices or a disconnected link leave this optional panel hidden. */ }
    }

    return { connect, disconnect };
  }

  globalThis.zhihuLedSettings = { createPanel };
})();
