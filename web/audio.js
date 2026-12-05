function createAudioPanel({ el, characteristic, getSession, enqueueGatt, send, packet,
  audioArchive, checkpoints, audioLibrary, recordingMemo, moods = ['焦虑', '开心', '平静', '疲惫'] }) {
  let connection;
  let setup;
  let downloadState;
  let saveUrl;
  const transportLocks = globalThis.navigator?.locks;
  let nextToken = globalThis.crypto?.getRandomValues?.(new Uint16Array(1))[0] ?? 0;
  let deletion;
  let guiding = false;
  const section = el('audio-storage');
  const message = el('audio-status');
  const transferMessage = el('audio-transfer-status');
  const seconds = el('audio-seconds');
  const record = el('audio-record');
  const stop = el('audio-stop');
  const clips = el('audio-clips');
  const clipInfo = el('audio-clip-info');
  const retryDirectoryButton = el('audio-directory-retry');
  const directoryStatus = el('audio-directory-status');
  const download = el('audio-download');
  const verifyBackup = el('audio-verify-backup');
  const autoReceive = el('audio-auto-receive');
  const deleteClip = el('audio-delete');
  const cancelDeletion = el('audio-delete-cancel');
  const deletionMessage = el('audio-delete-status');
  const progress = el('audio-progress');
  const preview = el('audio-preview');
  const save = el('audio-save');
  const windowBytes = 4096;
  const checkpointInterval = 32 * 1024;
  const audioRetryDelays = [500, 1500];
  const directoryEntryBytes = 8;
  const directoryPageBytes = 512;
  const maxClipBytes = 6 * 1024 * 1024;
  const maxRecordingSeconds = 60;
  const recordingBytesPerSecond = 4400; // Board-side recording budget for audio status version 1.
  const recordingConfirmationTimeout = 2500;
  const recordingStatusReadDelays = [150, ...audioRetryDelays];
  const recordingHintReadDelays = [250, ...audioRetryDelays];
  const usbStatusReadDelays = [12000, 5000, 10000]; // Allow the normal 10-second PCM capture to finish first.
  const deletionResultWindow = 18000; // The board allows the final nose release before 15 seconds.
  const storageModes = { writable: 0, recoveryReadOnly: 1, reclaimOnly: 2, publishingRecovery: 3,
    sequenceProtected: 4, idExhausted: 5, updateReserved: 6 };
  const storageModeLabels = [
    '', '录音区只读，可下载已有录音。', '录音区只读，可清理符合条件的已备份录音释放空间。',
    '正在恢复录音区，可下载已有录音。', '录音编号受保护，暂不能开始录音。',
    '录音编号已用尽，暂不能开始录音。', '正在准备 USB 固件升级，暂缓录音区写入。',
  ];
  const verifyRemovalMarker = Symbol();
  const autoReceivePreference = 'zhihu-audio-auto-receive';
  const deferredReceiptStorage = 'zhihu-audio-deferred-receipts';
  const deferredReceipts = new Map();
  try {
    autoReceive.checked = localStorage.getItem(autoReceivePreference) !== 'off';
  } catch { /* Use the default when browser preferences are unavailable. */ }
  try {
    const saved = JSON.parse(sessionStorage.getItem(deferredReceiptStorage) ?? '[]');
    for (const receipt of Array.isArray(saved) ? saved : []) {
      if (typeof receipt?.deviceId === 'string' && receipt.deviceId &&
          Number.isInteger(receipt.id) && receipt.id > 0 && receipt.id <= 0xffffffff &&
          Number.isInteger(receipt.bytes) && receipt.bytes > 0 && receipt.bytes <= maxClipBytes &&
          typeof receipt.digest === 'string' && /^[0-9a-f]{64}$/.test(receipt.digest)) {
        deferredReceipts.set(JSON.stringify([receipt.deviceId, receipt.id]), receipt);
      }
    }
  } catch { /* Deferred receipts remain available until the current page closes. */ }
  const oggCrcTable = Uint32Array.from({ length: 256 }, (_, value) => {
    let crc = value << 24;
    for (let bit = 0; bit < 8; ++bit) crc = (crc << 1) ^ (crc < 0 ? 0x04c11db7 : 0);
    return crc;
  });

  function validateOgg(content) {
    const data = new DataView(content.buffer, content.byteOffset, content.byteLength);
    let offset = 0;
    let page = 0;
    let serial;
    while (offset < content.length) {
      if (content.length - offset < 27 || data.getUint32(offset) !== 0x4f676753 || content[offset + 4] !== 0) {
        throw new Error('Ogg 页头不完整或格式有误');
      }
      const payload = offset + 27 + content[offset + 26];
      if (payload > content.length) throw new Error('Ogg 页分段表不完整');
      let end = payload;
      for (let lace = offset + 27; lace < payload; ++lace) end += content[lace];
      if (end > content.length) throw new Error('Ogg 页数据不完整');
      const flags = content[offset + 5];
      if (page === 0) serial = data.getUint32(offset + 14, true);
      if (data.getUint32(offset + 14, true) !== serial || data.getUint32(offset + 18, true) !== page ||
          Boolean(flags & 2) !== (page === 0) || ((flags & 4) && end !== content.length)) {
        throw new Error('Ogg 页顺序有误');
      }
      if (page === 0 && (end - payload < 19 ||
          String.fromCharCode(...content.subarray(payload, payload + 8)) !== 'OpusHead')) {
        throw new Error('文件缺少 Opus 标头');
      }
      let crc = 0;
      for (let i = offset; i < end; ++i) {
        const byte = i >= offset + 22 && i < offset + 26 ? 0 : content[i];
        crc = (crc << 8) ^ oggCrcTable[(crc >>> 24) ^ byte];
      }
      if ((crc >>> 0) !== data.getUint32(offset + 22, true)) throw new Error('Ogg 页校验失败，请重新下载');
      offset = end;
      ++page;
    }
    // The earliest board firmware saved complete pages without an EOS marker.
    if (page < 3) throw new Error('Ogg 文件缺少录音数据');
  }

  function selectedFile(current) {
    return current?.files?.find(({ id }) => String(id) === clips.value);
  }

  function matchesFile(current, file) {
    return Boolean(downloadState && file && downloadState.deviceId === current.session.device.id &&
      downloadState.file.id === file.id && downloadState.file.bytes === file.bytes);
  }

  function pausedTransfer(current, file) {
    const active = current?.pausedTransfers.get(file?.id);
    return active && active.file.bytes === file.bytes ? active : undefined;
  }

  function pauseTransfer(current, active) {
    const used = [...current.pausedTransfers.values()].reduce((bytes, paused) => bytes + paused.file.bytes, 0);
    // Keep failed transfers available without exceeding the board's audio capacity in paused buffers.
    if (used + active.file.bytes > maxClipBytes) return false;
    current.pausedTransfers.set(active.file.id, active);
    return true;
  }

  function selectPausedTransfer(current, file) {
    const active = pausedTransfer(current, file);
    if (!active || downloadState === active) return;
    clearTransfer();
    downloadState = active;
    if (active.blob) {
      showRecording(active);
      transferStatus('录音已收齐，暂未读到录音信息。可以重试保存或先导出音频。');
    } else {
      showProgress(active, '可以继续下载。');
    }
  }

  function canResume(current, file) {
    return matchesFile(current, file) && downloadState.content && downloadState.received > 0 &&
      downloadState.received <= file.bytes;
  }

  function pendingReceipt(current, file) {
    const receipt = current?.supportsDeliveryAck && file && current.pendingReceipts.get(file.id);
    return receipt?.bytes === file?.bytes ? receipt : undefined;
  }

  function canRetryArchive(current, file) {
    return matchesFile(current, file) && downloadState.source === current.copySession &&
      downloadState.blob && !downloadState.archived;
  }

  function pendingDeletion(current) {
    return current && deletion?.deviceId === current.session.device.id ? deletion : undefined;
  }

  function hasCurrentDirectory(current) {
    return Boolean(current?.files && !current.reloadDirectory && !current.directoryStale &&
      current.count === current.listedCount && current.latestId === current.listedLatestId);
  }

  function directoryRetriesExhausted(current) {
    return current?.directoryFailures > audioRetryDelays.length;
  }

  function showDirectoryState(current, canManageFiles, receiptCheckAvailable) {
    const exhausted = directoryRetriesExhausted(current);
    const usbCheck = !exhausted && current?.initialized && !receiptCheckAvailable && current.usbStatusCheck;
    const action = !usbCheck ? '重试读取录音列表' : usbCheck.kind === 'capture' ?
      '检查 USB 录音状态' : '检查录音区写入状态';
    if (retryDirectoryButton.textContent !== action) retryDirectoryButton.textContent = action;
    retryDirectoryButton.hidden = !exhausted && !usbCheck;
    retryDirectoryButton.disabled = usbCheck ? Boolean(usbCheck.pending)
      : !exhausted || !canManageFiles || current.listing;
    let label = '';
    if (current?.directoryError) {
      const saved = current.files?.length ? '已保留上次列表。' : '';
      label = `读取录音列表失败。${current.directoryError}。${saved}${exhausted ? '可以重试读取。' : '正在重试。'}`;
    } else if (current?.files?.length && !hasCurrentDirectory(current)) {
      label = '录音列表正在更新。';
    }
    if (directoryStatus.textContent !== label) directoryStatus.textContent = label;
    directoryStatus.hidden = !label;
  }

  function canWriteRecording(current) {
    return current.ready && !current.usbCapture && (!current.extendedStatus || current.storageMode === storageModes.writable);
  }

  function canWriteReceipt(current, file) {
    return current.ready && !current.usbCapture && (!current.extendedStatus ||
      [storageModes.writable, storageModes.sequenceProtected, storageModes.idExhausted].includes(current.storageMode) ||
      (current.storageMode === storageModes.reclaimOnly && file?.id < current.reclaimBefore));
  }

  function canDeleteArchived(current, file) {
    if (!file || !current.ready || current.usbCapture) return false;
    return !current.extendedStatus || current.storageMode === storageModes.writable ||
      current.storageMode === storageModes.idExhausted ||
      (current.storageMode === storageModes.reclaimOnly && file.id < current.reclaimBefore);
  }

  function controls() {
    const pending = pendingDeletion(connection);
    const busy = !connection?.initialized || !connection.ready || connection.stopping || connection.working ||
      Boolean(connection.startRequest);
    const canManageFiles = !busy && !connection.recording && !pending;
    const canSetDuration = canManageFiles && canWriteRecording(connection) && !(guiding && connection.supportsRecordingControl);
    const recordingLimit = connection?.recordingLimit ?? maxRecordingSeconds;
    const inputLimit = String(recordingLimit || maxRecordingSeconds);
    if (seconds.max !== inputLimit) seconds.max = inputLimit;
    seconds.disabled = !canSetDuration;
    record.disabled = !canSetDuration || !recordingLimit;
    stop.hidden = !connection?.supportsRecordingControl;
    stop.disabled = stop.hidden || !connection.initialized || !connection.ready || !connection.recording ||
      connection.stopping || Boolean(connection.stopRequest);
    const directoryCurrent = hasCurrentDirectory(connection);
    if (!directoryCurrent) clipInfo.hidden = true;
    clips.disabled = !canManageFiles || !directoryCurrent || !connection.files.length;
    const file = selectedFile(connection);
    const paused = pausedTransfer(connection, file);
    const receiptAction = connection?.usbCapture ? '检查 USB 录音状态' :
      connection && !canWriteReceipt(connection, file) ? '检查录音区写入状态' : '重试设备确认';
    const retryArchive = canRetryArchive(connection, file) || paused?.blob;
    const retryReceipt = pendingReceipt(connection, file);
    download.disabled = clips.disabled || !file?.bytes;
    download.textContent = retryArchive ? '重试保存到本机' :
      retryReceipt ? receiptAction :
      canResume(connection, file) || paused ? '继续下载' : '蓝牙下载';
    showDirectoryState(connection, canManageFiles, !download.disabled && !retryArchive && retryReceipt);
    deleteClip.hidden = !connection?.supportsDeletion || !connection.deletionStatus;
    deleteClip.disabled = deleteClip.hidden || clips.disabled || Boolean(deletion) || guiding || !file?.acknowledged ||
      !currentCopy(connection, file) || !canDeleteArchived(connection, file);
    verifyBackup.hidden = deleteClip.hidden || !file?.acknowledged || Boolean(currentCopy(connection, file));
    verifyBackup.disabled = verifyBackup.hidden || clips.disabled || Boolean(deletion) || guiding || !canDeleteArchived(connection, file);
    cancelDeletion.hidden = !pending?.waiting;
    cancelDeletion.disabled = cancelDeletion.hidden || pending.canceling;
  }

  function transferStatus(label = '') {
    transferMessage.textContent = label;
    transferMessage.hidden = !label;
  }

  function deletionStatus(label = '') {
    deletionMessage.textContent = label;
    deletionMessage.hidden = !label;
  }

  function clearDeletionPoll(request) {
    clearTimeout(request.pollTimer);
    request.pollTimer = undefined;
  }

  function finishDeletion(request, label) {
    if (deletion !== request) return;
    clearTimeout(request.timer);
    clearTimeout(request.finalReadTimer);
    clearDeletionPoll(request);
    deletion = undefined;
    request.resolve();
    deletionStatus(!connection || connection.session.device.id === request.deviceId ? label : '');
    controls();
    maybeTransfer(connection);
  }

  function receiveDeletion(current, data) {
    const request = pendingDeletion(current);
    if (!isConnection(current) || !request?.sent || data?.byteLength !== 14 || data.getUint8(0) !== 1 ||
        data.getUint32(2, true) !== request.id || data.getUint32(6, true) !== request.token) return;
    const state = data.getUint8(1);
    if (state === 1) {
      if (request.source !== current.copySession) return;
      confirmDeletionDelivery(request);
      clearDeletionPoll(request);
      request.waiting = true;
      deletionStatus(`删除录音 ${request.id}。请先松开鼻键，再长按 2 秒后松开，在 15 秒内完成确认。`);
      controls();
    } else if (state === 2 || state === 5) {
      // Even a failed SPIFFS cleanup can change the visible catalog or storage mode.
      current.reloadDirectory = true;
      current.readDirectoryStatus = true;
      const label = state === 2 ? `已删除板上的录音 ${request.id}。` :
        `删除失败 · 错误 0x${data.getUint32(10, true).toString(16)}。`;
      finishDeletion(request, label);
      refreshDirectory(current);
    } else if (state === 3) {
      finishDeletion(request, '已取消删除。');
    } else if (state === 4) {
      finishDeletion(request, '确认已超时。');
    }
  }

  async function checkDeletion(current, request, nextRetry = audioRetryDelays.length) {
    try {
      await enqueueGatt(async () => {
        check(current);
        if (deletion !== request) return;
        const data = await current.deletionStatus.readValue();
        if (deletion === request) receiveDeletion(current, data);
      }, current.link);
    } catch {
      // A transient read failure can leave the device's status available for the next check.
    }
    if (!isConnection(current) || deletion !== request) return;
    const delay = audioRetryDelays[nextRetry];
    if (request.source !== current.copySession || request.waiting || delay === undefined) return;
    request.pollTimer = setTimeout(() => {
      request.pollTimer = undefined;
      if (isConnection(current) && deletion === request && !request.waiting) {
        void checkDeletion(current, request, nextRetry + 1);
      }
    }, delay);
  }

  function scheduleDeletionExpiry(request) {
    clearTimeout(request.timer);
    clearTimeout(request.finalReadTimer);
    request.timer = setTimeout(() => expireDeletion(request), deletionResultWindow);
    if (request.sent) {
      request.finalReadTimer = setTimeout(() => {
        const current = connection;
        if (pendingDeletion(current) === request && current.deletionStatus) void checkDeletion(current, request);
      }, deletionResultWindow - 500);
    }
  }

  function confirmDeletionDelivery(request) {
    if (request.delivered) return;
    request.delivered = true;
    scheduleDeletionExpiry(request);
  }

  function expireDeletion(request) {
    if (deletion !== request) return;
    const current = connection;
    if (request.sent && !request.delivered && request.source === current?.copySession && isConnection(current)) {
      // A write may still be in flight. Disconnect its link before making the local copy removable.
      const gatt = current.session.device.gatt;
      try {
        if (gatt.connected) gatt.disconnect();
      } catch { /* Keep the lock if the browser could not close the link. */ }
      if (gatt?.connected !== false) {
        request.disconnectRequired = true;
        deletionStatus('无法确认删除请求，请断开蓝牙连接以取消等待。');
        return;
      }
      finishDeletion(request, '删除请求未获设备回应，已断开蓝牙。请重连查看录音列表。');
      return;
    }
    finishDeletion(request, request.sent ? '设备未返回删除结果，请查看录音列表。' : '删除请求未发送，可以重试。');
  }

  function clearTransfer() {
    if (downloadState?.memoKey && !downloadState.archived) recordingMemo.clearRecording(downloadState.memoKey);
    downloadState = undefined;
    progress.hidden = true;
    preview.hidden = true;
    save.hidden = true;
    transferStatus();
    if (saveUrl) {
      save.removeAttribute('href');
      preview.removeAttribute('src');
      preview.load();
      URL.revokeObjectURL(saveUrl);
      saveUrl = undefined;
    }
  }

  function showProgress(active, label) {
    progress.max = active.file.bytes;
    progress.value = active.received;
    progress.hidden = active.received === 0;
    const percentage = Math.floor(active.received / active.file.bytes * 100);
    transferStatus(active.received ? `已下载 ${percentage}%。${label}` : label);
  }

  function isSession(currentSession, link) {
    return getSession() === currentSession && Boolean(currentSession.command) && (!link || currentSession.link === link);
  }

  function isConnection(current) {
    return connection === current && isSession(current.session, current.link);
  }

  function check(current) {
    if (!isConnection(current)) {
      throw new Error('蓝牙连接已断开');
    }
  }

  function checkDownload(current, active, attempt) {
    check(current);
    if (downloadState !== active || active.attempt !== attempt) throw new Error('当前录音下载已切换');
  }

  function isCurrentSetup(attempt) {
    return setup === attempt && isSession(attempt.session, attempt.link);
  }

  function cancelSetup() {
    const attempt = setup;
    setup = undefined;
    attempt?.cancelDelay?.();
  }

  async function retrySetup(attempt, operation) {
    for (let retry = 0; retry <= audioRetryDelays.length && isCurrentSetup(attempt); retry++) {
      try {
        return await enqueueGatt(() => {
          if (!isCurrentSetup(attempt)) throw new Error('蓝牙连接已断开');
          return operation();
        }, attempt.link);
      } catch (error) {
        if (!isCurrentSetup(attempt)) return;
        if (retry === audioRetryDelays.length) throw error;
        await new Promise((resolve) => {
          const finish = () => {
            clearTimeout(timer);
            attempt.cancelDelay = undefined;
            resolve();
          };
          const timer = setTimeout(finish, audioRetryDelays[retry]);
          attempt.cancelDelay = finish;
        });
      }
    }
  }

  async function withTransportLock(current, channel, operation) {
    check(current);
    const deviceId = current.session.device.id;
    if (!transportLocks || !deviceId) return operation();
    const controller = current.transportLockController ??= new AbortController();
    return transportLocks.request(`zhihu-audio-${channel}:${deviceId}`, { signal: controller.signal }, () => {
      check(current);
      return operation();
    });
  }

  function exchange(current, request, writeSettled, canWrite) {
    return withTransportLock(current, 'request', () => enqueueGatt(async () => {
      check(current);
      if (canWrite && !canWrite()) return;
      try {
        await current.transfer.writeValueWithResponse(request);
      } finally {
        writeSettled?.();
      }
      check(current);
      return current.transfer.readValue();
    }, current.link));
  }

  function clipRequest(operation, file, includeSize = false) {
    const request = new DataView(new ArrayBuffer(includeSize ? 9 : 5));
    request.setUint8(0, operation);
    request.setUint32(1, file.id, true);
    if (includeSize) request.setUint32(5, file.bytes, true);
    return request;
  }

  function currentCopy(current, file) {
    const copy = file && current?.copies.get(file.id);
    return copy?.bytes === file?.bytes ? copy : undefined;
  }

  function clipLabel(current, file) {
    const confirmation = pendingReceipt(current, file) ? ' · 待设备确认' : '';
    return `录音 ${file.id} · ${(file.bytes / 1024).toFixed(1)} KiB${confirmation}`;
  }

  function deferredReceiptKey(current, file) {
    return JSON.stringify([current.session.device.id, file.id]);
  }

  function saveDeferredReceipts() {
    try {
      if (deferredReceipts.size) sessionStorage.setItem(deferredReceiptStorage, JSON.stringify([...deferredReceipts.values()]));
      else sessionStorage.removeItem(deferredReceiptStorage);
    } catch { /* Keep these receipts in this page's memory. */ }
  }

  function rememberDeferredReceipt(current, file, digest) {
    const key = deferredReceiptKey(current, file);
    const prior = deferredReceipts.get(key);
    if (prior?.bytes === file.bytes && prior?.digest === digest) return;
    deferredReceipts.set(key, { deviceId: current.session.device.id, id: file.id, bytes: file.bytes, digest });
    saveDeferredReceipts();
  }

  function forgetDeferredReceipt(current, file, digest) {
    const key = deferredReceiptKey(current, file);
    const stored = deferredReceipts.get(key);
    if (stored?.bytes !== file.bytes || stored?.digest !== digest) return;
    deferredReceipts.delete(key);
    saveDeferredReceipts();
  }

  function setPendingReceipt(current, file, receipt) {
    if (receipt) current.pendingReceipts.set(file.id, receipt);
    else {
      const pending = pendingReceipt(current, file);
      if (pending) forgetDeferredReceipt(current, file, pending.digest);
      current.pendingReceipts.delete(file.id);
    }
    if (connection !== current) return;
    for (const option of clips.options) {
      if (option.value === String(file.id)) option.textContent = clipLabel(current, file);
    }
  }

  function clearLocalCopy(current, file, digest) {
    if (pendingReceipt(current, file)?.digest === digest) setPendingReceipt(current, file);
    if (currentCopy(current, file)?.digest === digest) current.copies.delete(file.id);
  }

  function renderClipInfo(file) {
    const receipt = file.acknowledged ? '设备已收到下载确认' :
      pendingReceipt(connection, file) ? '本机已保存，待设备确认' : '';
    const removal = connection?.supportsDeletion && canDeleteArchived(connection, file)
      ? (file.acknowledged && !currentCopy(connection, file) ? '清理前请核对本机备份，或在本次连接重新下载' :
        '完整录音存入本机录音库并确认后可以清理板上录音') : '';
    clipInfo.textContent = [file.details, receipt, removal].filter(Boolean).join(' · ');
    clipInfo.hidden = !clipInfo.textContent;
  }

  function receiptStatus(current, file, label) {
    const selected = selectedFile(current);
    if (selected?.id === file.id && selected.bytes === file.bytes) transferStatus(label);
  }

  function waitForReceiptWrites(current, file, receipt) {
    if (canWriteReceipt(current, file)) return false;
    receipt.waitingForWrites = true;
    rememberDeferredReceipt(current, file, receipt.digest);
    receiptStatus(current, file, current.usbCapture ? '已存入本机录音库。USB 原声录音结束后将自动确认。' :
      '已存入本机录音库。录音区恢复写入后将自动确认。');
    return true;
  }

  function confirmReceipt(current, file, receipt) {
    check(current);
    if (pendingReceipt(current, file) !== receipt) return;
    setPendingReceipt(current, file);
    file.acknowledged = true;
    const selected = selectedFile(current);
    if (selected?.id === file.id && selected.bytes === file.bytes) {
      selected.acknowledged = true;
      renderClipInfo(selected);
    }
    receiptStatus(current, file, '已存入本机录音库，设备已确认。');
  }

  async function acknowledgeDelivery(current, file) {
    const receipt = pendingReceipt(current, file);
    if (!receipt || !isConnection(current) || waitForReceiptWrites(current, file, receipt)) return;
    receipt.waitingForWrites = false;
    receipt.waitForWritableMode = false;
    const deviceId = current.session.device.id;
    let reply;
    try {
      if (receipt.recovered && await readReceipt(current, file)) {
        confirmReceipt(current, file, receipt);
        return;
      }
      await audioArchive.withRemovalLock(deviceId, file.id, receipt.digest, async () => {
        check(current);
        const saved = await audioArchive.get(deviceId, file.id, receipt.digest);
        check(current);
        if (pendingReceipt(current, file) !== receipt) return;
        if (saved?.bytes !== file.bytes || saved.blob?.size !== file.bytes) {
          clearLocalCopy(current, file, receipt.digest);
          const selected = selectedFile(current);
          if (selected?.id === file.id && selected.bytes === file.bytes) renderClipInfo(selected);
          receiptStatus(current, file, '无法确认本机录音，请重新下载。');
          return;
        }
        let finishWrite;
        const write = new Promise((resolve) => { finishWrite = resolve; });
        // The board records the receipt on write. A stalled read must not keep the copy locked.
        reply = exchange(current, clipRequest(4, file, true), finishWrite, () =>
          pendingReceipt(current, file) === receipt &&
          current.files?.some(({ id, bytes }) => id === file.id && bytes === file.bytes) &&
          !waitForReceiptWrites(current, file, receipt));
        await Promise.race([write, reply]);
      });
      if (!reply) return;
      const response = await reply;
      if (!response) return;
      if (response.byteLength !== 1 || response.getUint8(0) !== 1) throw new Error('设备未返回下载确认');
      confirmReceipt(current, file, receipt);
    } catch (error) {
      if (isConnection(current) && pendingReceipt(current, file) === receipt && !waitForReceiptWrites(current, file, receipt)) {
        if (reply && current.storageMode === storageModes.reclaimOnly) {
          // Recovery might still lack room for a receipt, or the board may have older reclaim firmware.
          receipt.waitingForWrites = true;
          receipt.waitForWritableMode = true;
          rememberDeferredReceipt(current, file, receipt.digest);
        }
        if (error?.name === 'RecordingRemovalBusyError') {
          receiptStatus(current, file, '这段录音正在另一个操作中处理。稍后可重试设备确认。');
        } else {
          receiptStatus(current, file, reply ? '已存入本机录音库。设备确认未完成，可以重试。' :
            '暂时无法核对本机录音，可以重试。');
        }
      }
    }
  }

  function refreshMetadata(current, file = selectedFile(current)) {
    if (!current?.supportsRecordingControl || !file) {
      clipInfo.hidden = true;
      return;
    }
    if (current.metadataFile === file) return current.metadataRequest;
    current.metadataFile = file;
    clipInfo.hidden = true;
    current.metadataRequest = receiveMetadata(current, file);
    return current.metadataRequest;
  }

  async function readReceipt(current, file) {
    const receipt = await exchange(current, clipRequest(5, file));
    if (receipt.byteLength !== 1) throw new Error('设备确认状态格式有误');
    return Boolean(receipt.getUint8(0) & 1);
  }

  function digestHex(bytes) {
    return Array.from(bytes, (byte) => byte.toString(16).padStart(2, '0')).join('');
  }

  async function digestBlob(blob) {
    return digestHex(new Uint8Array(await crypto.subtle.digest('SHA-256', await blob.arrayBuffer())));
  }

  async function readClipDigest(current, file) {
    try {
      const data = await exchange(current, clipRequest(7, file));
      if (data.byteLength === 41 && data.getUint8(0) === 1 &&
          data.getUint32(1, true) === file.id && data.getUint32(5, true) === file.bytes) {
        return digestHex(new Uint8Array(data.buffer, data.byteOffset + 9, 32));
      }
    } catch { /* Older firmware may reject the request. Verify the complete recording instead. */ }
    return null;
  }

  async function receiveMetadata(current, file) {
    try {
      const withColor = current.supportsEmotionColor;
      const data = await exchange(current, clipRequest(withColor ? 6 : 3, file));
      if (connection !== current) return;
      let emotion;
      let emotionColor;
      let details;
      if (data.byteLength) {
        if (data.byteLength !== 9 && !(withColor && data.byteLength === 12)) throw new Error('录音信息格式有误');
        const rate = data.getUint32(4, true);
        if (!rate) throw new Error('录音信息格式有误');
        const duration = data.getUint32(0, true) / rate;
        const moodId = data.getUint8(8);
        const mood = moods[moodId];
        if (mood) emotion = moodId;
        if (mood && data.byteLength === 12) {
          emotionColor = [9, 10, 11].map((offset) => data.getUint8(offset).toString(16).padStart(2, '0')).join('').toUpperCase();
        }
        details = [`${duration.toLocaleString(undefined, { maximumFractionDigits: 2 })} 秒`, mood,
          emotionColor && `#${emotionColor}`].filter(Boolean).join(' · ');
      }
      Object.assign(file, { emotion, emotionColor, details, metadataReady: true });
      if (matchesFile(current, file)) Object.assign(downloadState.file, { emotion, emotionColor });
      if (current.supportsDeliveryAck) {
        file.acknowledged = await readReceipt(current, file);
        if (connection === current && file.acknowledged && pendingReceipt(current, file)) setPendingReceipt(current, file);
      }
      if (connection === current && selectedFile(current) === file) {
        renderClipInfo(file);
        controls();
      }
    } catch (error) {
      if (connection === current) {
        if (current.metadataFile === file) current.metadataFile = undefined;
        if (selectedFile(current) === file) {
          clipInfo.textContent = `读取录音信息失败。${error.message}`;
          clipInfo.hidden = false;
        }
      }
    }
    return connection === current && file.metadataReady === true;
  }

  async function listFiles(current, count, latestId) {
    const files = [];
    const byId = current.cursorDirectory;
    const listedIds = byId ? undefined : new Set();
    const listingCurrent = () => !current.reloadDirectory && current.count === count && current.latestId === latestId &&
      current.ready && !current.recording && !current.stopping;
    let after = 0;
    while (byId || files.length < count) {
      const request = byId ? clipRequest(8, { id: after }) : Uint8Array.of(1, files.length & 255, files.length >> 8);
      const page = await exchange(current, request, undefined, listingCurrent);
      check(current);
      if (!listingCurrent()) return;
      if (!(page instanceof DataView) || page.byteLength > directoryPageBytes || page.byteLength % directoryEntryBytes ||
          (!byId && !page.byteLength) || files.length + page.byteLength / directoryEntryBytes > 0xffff) {
        throw new Error('录音列表长度有误');
      }
      for (let offset = 0; offset < page.byteLength; offset += directoryEntryBytes) {
        const id = page.getUint32(offset, true);
        const bytes = page.getUint32(offset + 4, true);
        if (!id || !bytes || bytes > maxClipBytes) throw new Error('录音编号或长度有误');
        if (byId && id <= after) throw new Error('录音列表编号未按游标递增');
        if (listedIds?.has(id)) throw new Error('录音列表包含重复编号');
        listedIds?.add(id);
        files.push({ id, bytes });
        after = id;
      }
      if (byId && (page.byteLength < directoryPageBytes || after === 0xffffffff)) break;
    }
    check(current);
    if (!listingCurrent()) return;
    files.sort((a, b) => b.id - a.id);
    if (files.length !== count || (files[0]?.id ?? 0) !== latestId) {
      throw new Error('录音列表与当前设备状态不一致');
    }
    const firstListing = !current.files;
    current.files = files;
    for (const [id, paused] of current.pausedTransfers) {
      if (!files.some((file) => file.id === id && file.bytes === paused.file.bytes)) current.pausedTransfers.delete(id);
    }
    const selected = clips.value;
    clips.replaceChildren(...(files.length ? files.map((file) => {
      const option = document.createElement('option');
      option.value = String(file.id);
      option.textContent = clipLabel(current, file);
      return option;
    }) : [new Option('暂无录音', '')]));
    if (files.some(({ id }) => String(id) === selected)) clips.value = selected;
    if (downloadState?.resumeOnReconnect) {
      const match = files.find((candidate) => matchesFile(current, candidate));
      if (match) clips.value = String(match.id);
    }
    const file = selectedFile(current);
    if (downloadState && !matchesFile(current, file)) {
      if (downloadState.keepLocal) {
        transferStatus(`本页保留录音 ${downloadState.file.id}，可试听或保存到电脑。`);
      } else {
        clearTransfer();
      }
    } else if (firstListing && canResume(current, file)) {
      showProgress(downloadState, '可以继续下载。');
    }
    current.listedCount = count;
    current.listedLatestId = latestId;
    current.directoryStale = false;
    current.readDirectoryStatus = false;
    resetDirectoryRetry(current);
    controls();
    void refreshMetadata(current);
  }

  function clearDirectoryTimer(current) {
    clearTimeout(current.directoryTimer);
    current.directoryTimer = undefined;
  }

  function resetDirectoryRetry(current) {
    clearDirectoryTimer(current);
    current.directoryFailures = 0;
    current.directoryError = '';
  }

  function refreshDirectory(current) {
    if (!isConnection(current) || !current.ready || current.recording || current.stopping || current.listing) return;
    if (current.reloadDirectory) resetDirectoryRetry(current);
    if (current.directoryTimer !== undefined || directoryRetriesExhausted(current) || hasCurrentDirectory(current)) return;
    let count = current.count;
    let latestId = current.latestId;
    current.listing = true;
    current.directoryStale = true;
    current.reloadDirectory = false;
    async function load() {
      if (current.readDirectoryStatus) {
        await enqueueGatt(async () => {
          check(current);
          const stillListing = () => !current.reloadDirectory;
          if (!stillListing()) return;
          const canReadLegacy = () => stillListing() && current.legacyStatus && current.storageMode === undefined;
          let verified;
          try {
            verified = await readStatus(current, stillListing);
          } catch (error) {
            if (!canReadLegacy()) throw error;
          }
          if (!verified && canReadLegacy()) verified = await readStatus(current, canReadLegacy, current.legacyStatus);
          if (!verified && stillListing()) {
            throw new Error('无法核对当前设备录音状态');
          }
        }, current.link);
      }
      if (!isConnection(current) || current.reloadDirectory || !current.ready || current.recording || current.stopping) return;
      count = current.count;
      latestId = current.latestId;
      await listFiles(current, count, latestId);
    }
    load().catch((error) => {
      if (!isConnection(current) || current.reloadDirectory || current.count !== count || current.latestId !== latestId) return;
      current.directoryError = error.message;
      current.directoryFailures = (current.directoryFailures ?? 0) + 1;
      const delay = audioRetryDelays[current.directoryFailures - 1];
      if (delay !== undefined) current.directoryTimer = setTimeout(() => {
        current.directoryTimer = undefined;
        refreshDirectory(current);
      }, delay);
    }).finally(() => {
      current.listing = false;
      if (!isConnection(current)) return;
      if (current.reloadDirectory || current.count !== count || current.latestId !== latestId) refreshDirectory(current);
      controls();
      maybeTransfer(current);
    });
  }

  function renderAudioStatus(current) {
    const { count, free, recordingError: error } = current;
    const writesRestricted = current.extendedStatus && current.storageMode !== storageModes.writable;
    if (current.usbCapture) {
      message.textContent = current.usbStatusCheck?.unavailable ? '暂时无法核对 USB 原声录音状态。可再次检查。' :
        writesRestricted ? '正在通过 USB 录制原声。板载录音区暂不可写。' : '正在通过 USB 录制原声。录完后可开始板载录音。';
    } else if (!current.ready) {
      message.textContent = error ? `录音区不可用 · 错误 0x${error.toString(16)}` : '正在初始化录音区…';
    } else if (current.stopping) {
      message.textContent = '正在保存录音…';
    } else if (current.recording) {
      if (!current.stopRequest) message.textContent = '正在板上录音…';
    } else if (!current.startRequest) {
      const capacity = `${count} 段录音 · 可用 ${(free / 1048576).toFixed(2)} MiB`;
      if (writesRestricted) {
        const mode = current.storageMode === storageModes.reclaimOnly && !current.supportsDeletion
          ? storageModes.recoveryReadOnly : current.storageMode;
        const modeLabel = current.usbStatusCheck?.kind === 'update' && current.usbStatusCheck.unavailable
          ? '暂时无法核对 USB 固件升级占用。可再次检查。'
          : storageModeLabels[mode] ?? '暂时无法核对录音区写入状态。';
        message.textContent = [capacity, modeLabel,
          error && `录音区错误 0x${error.toString(16)}`].filter(Boolean).join(' · ');
        return;
      }
      const limit = current.recordingLimit;
      const fitting = limit ? `最多可录 ${limit} 秒` : '剩余空间不足 1 秒';
      const cleanup = limit < maxRecordingSeconds && current.supportsDeletion && count ? '可下载并清理板上录音释放空间' : '';
      message.textContent = [capacity, fitting, cleanup, error && `上次录音错误 0x${error.toString(16)}`]
        .filter(Boolean).join(' · ');
    }
  }

  function loseStorageMode(current) {
    if (current.storageMode === undefined) return;
    current.storageMode = undefined;
    current.reclaimBefore = 0;
    current.statusRevision++;
    clearRecordingRequest(current, 'startRequest');
    renderAudioStatus(current);
    const selected = selectedFile(current);
    if (selected && hasCurrentDirectory(current)) renderClipInfo(selected);
    controls();
  }

  function receiveStatus(current, data, legacyFallback = false) {
    if (!isConnection(current)) return;
    const extended = current.extendedStatus && !legacyFallback;
    if (!(data instanceof DataView) || data.byteLength !== (extended ? 20 : 16) || data.getUint8(0) !== 1) {
      if (extended) loseStorageMode(current);
      return;
    }
    const flags = data.getUint8(1);
    if (extended) {
      const mode = ((flags >> 3) & 3) | ((flags >> 4) & 4);
      const reclaimBefore = data.getUint32(16, true);
      if (mode > storageModes.updateReserved || (mode === storageModes.reclaimOnly) !== Boolean(reclaimBefore)) {
        loseStorageMode(current);
        return;
      }
      current.storageMode = mode;
      current.reclaimBefore = reclaimBefore;
    }
    current.statusRevision = (current.statusRevision ?? 0) + 1;
    current.ready = Boolean(flags & 1);
    current.recording = Boolean(flags & 2);
    current.stopping = Boolean(flags & 4);
    current.supportsRecordingControl = extended || Boolean(flags & 8);
    current.supportsDeliveryAck = extended || Boolean(flags & 16);
    current.supportsDeletion = Boolean(flags & 32);
    current.supportsEmotionColor = extended || Boolean(flags & 64);
    current.usbCapture = Boolean(flags & 128);
    watchUsbStatus(current, extended);
    const count = data.getUint16(2, true);
    const latestId = data.getUint32(8, true);
    const error = data.getUint32(12, true);
    const recovery = current.recordingStatusRecovery;
    if (recovery && (!current.ready || recovery.recording === (current.recording || current.stopping))) {
      clearRecordingStatusRecovery(current);
    }
    // A new saved clip also marks the end if we missed the intervening status notifications.
    const savedRecording = current.latestId !== undefined && latestId > current.latestId;
    if (current.startRequest && (!canWriteRecording(current) || current.recording || current.stopping ||
        savedRecording || (error && error !== current.startRequest.previousError))) {
      clearRecordingRequest(current, 'startRequest');
    }
    const stopRequest = current.stopRequest;
    if (stopRequest) {
      const finished = !current.ready || (!current.recording && !current.stopping) ||
        !current.supportsRecordingControl || savedRecording;
      const leftSaving = !current.stopping && stopRequest.sawSaving;
      if (finished || leftSaving) clearRecordingRequest(current, 'stopRequest');
      else if (current.stopping) stopRequest.sawSaving = true;
    }
    if (count !== current.count || latestId !== current.latestId) resetDirectoryRetry(current);
    current.count = count;
    current.latestId = latestId;
    current.free = data.getUint32(4, true);
    current.recordingLimit = Math.min(maxRecordingSeconds, Math.floor(current.free / recordingBytesPerSecond));
    current.recordingError = error;
    renderAudioStatus(current);
    const selected = selectedFile(current);
    if (extended && selected && hasCurrentDirectory(current)) renderClipInfo(selected);
    refreshDirectory(current);
    controls();
    maybeTransfer(current);
    return true;
  }

  function statusChanged(current, data) {
    const events = current.statusReadEvents;
    if (!events) {
      receiveStatus(current, data);
      return;
    }
    if (events.has(data)) return;
    // Web Bluetooth also dispatches a value-changed event for readValue(), immediately before resolving it.
    events.set(data, setTimeout(() => {
      events.delete(data);
      receiveStatus(current, data);
    }, 0));
  }

  async function readStatus(current, isExpected = () => true, status = current.status) {
    const revision = current.statusRevision;
    const events = current.statusReadEvents = new Map();
    let data;
    let received = false;
    try {
      data = await status.readValue();
    } finally {
      current.statusReadEvents = undefined;
      for (const [value, timer] of events) {
        clearTimeout(timer);
        if (value !== data && receiveStatus(current, value)) received = true;
      }
    }
    if (current.statusRevision === revision && isExpected()) return receiveStatus(current, data, status !== current.status);
    return received;
  }

  function clearUsbStatusCheck(current) {
    clearTimeout(current.usbStatusCheck?.timer);
    current.usbStatusCheck = undefined;
  }

  function readUsbStatus(current) {
    const watch = current.usbStatusCheck;
    if (!watch || !isConnection(current)) return;
    if (watch.pending) return watch.pending;
    const isExpected = () => isConnection(current) && current.usbStatusCheck === watch;
    const read = async () => enqueueGatt(() => {
      if (isExpected()) return readStatus(current, isExpected);
    }, current.link);
    watch.pending = read().catch(() => false).then((verified) => {
      if (!isExpected()) return;
      watch.pending = undefined;
      watch.unavailable = !verified;
      renderAudioStatus(current);
      controls();
    });
    controls();
    return watch.pending;
  }

  function watchUsbStatus(current, extended) {
    // A legacy fallback can refresh the catalog, but only valid 0013 may clear an OTA reservation.
    const reserved = current.storageMode === storageModes.updateReserved ||
      (!extended && current.usbStatusCheck?.kind === 'update');
    const kind = reserved ? 'update' : current.usbCapture ? 'capture' : undefined;
    if (current.usbStatusCheck?.kind === kind) return;
    clearUsbStatusCheck(current);
    if (!kind) return;
    const watch = current.usbStatusCheck = { kind };
    function schedule(attempt) {
      const delay = usbStatusReadDelays[attempt];
      if (delay === undefined || !isConnection(current) || current.usbStatusCheck !== watch) return;
      watch.timer = setTimeout(async () => {
        if (!isConnection(current) || current.usbStatusCheck !== watch) return;
        await readUsbStatus(current);
        schedule(attempt + 1);
      }, delay);
    }
    schedule(0);
  }

  function clearRecordingStatusRecovery(current) {
    clearTimeout(current.recordingStatusRecovery?.timer);
    current.recordingStatusRecovery = undefined;
  }

  function recoverRecordingStatus(current, checkCatalog = false) {
    const recording = current.recordingHint;
    if (recording === undefined || current.recordingStatusRecovery ||
        (!checkCatalog && recording === (current.recording || current.stopping))) return;
    const request = current.recordingStatusRecovery = { recording };
    const isExpected = () => isConnection(current) && current.recordingStatusRecovery === request;
    function scheduleRead(attempt) {
      if (!isExpected()) return;
      const delay = recordingHintReadDelays[attempt];
      if (delay === undefined) {
        clearRecordingStatusRecovery(current);
        return;
      }
      request.timer = setTimeout(async () => {
        try {
          await enqueueGatt(async () => {
            if (isExpected()) await readStatus(current, isExpected);
          }, current.link);
        } catch {
          // The next bounded attempt can recover a stale or unavailable status.
        }
        scheduleRead(attempt + 1);
      }, delay);
    }
    scheduleRead(0);
  }

  function receiveChunk(current, data) {
    const pending = current.window;
    if (!isConnection(current) || !pending || data.byteLength < 4 || data.getUint16(0, true) !== pending.token) return;
    const offset = data.getUint16(2, true);
    const count = data.byteLength - 4;
    if (offset !== pending.count || count === 0 || pending.count + count > pending.length) {
      pending.reject(new Error('蓝牙传输窗口中断'));
      return;
    }
    const chunk = new Uint8Array(data.buffer, data.byteOffset + 4, count);
    pending.content.set(chunk, pending.base + offset);
    pending.count += count;
    if (pending.count === pending.length) pending.resolve();
  }

  function windowToken(current) {
    const deviceId = current.session.device.id;
    if (transportLocks && deviceId) {
      // The window lock serializes this counter across documents sharing the device.
      try {
        const key = `zhihu-audio-stream-token:${deviceId}`;
        const saved = localStorage.getItem(key);
        if (saved !== null && /^\d{1,5}$/.test(saved)) nextToken = Number(saved);
        nextToken = (nextToken + 1) & 65535;
        localStorage.setItem(key, String(nextToken));
        return nextToken;
      } catch { /* This page can still use its own sequence without shared storage. */ }
    }
    nextToken = (nextToken + 1) & 65535;
    return nextToken;
  }

  async function readWindow(current, file, content, base) {
    const stream = current.stream;
    const length = Math.min(windowBytes, content.length - base);
    for (let attempt = 0; ; ++attempt) {
      try {
        return await withTransportLock(current, 'stream', async () => {
          const token = windowToken(current);
          let timeout;
          let pending;
          const finished = new Promise((resolve, reject) => {
            pending = { token, base, content, length, count: 0, resolve, reject };
          });
          const request = new DataView(new ArrayBuffer(11));
          request.setUint8(0, 2);
          request.setUint32(1, file.id, true);
          request.setUint32(5, base, true);
          request.setUint16(9, token, true);
          const sent = enqueueGatt(() => {
            check(current);
            // Notifications may arrive before the write response. Start timing after the queue wait.
            current.window = pending;
            timeout = setTimeout(() => pending.reject(new Error('蓝牙传输超时')), 8000);
            return stream.writeValueWithResponse(request);
          }, current.link);
          try {
            await Promise.all([sent, finished]);
            return length;
          } catch (error) {
            // A rejected notification window can precede the native write response.
            await sent.catch(() => {});
            throw error;
          } finally {
            clearTimeout(timeout);
            if (current.window === pending) current.window = undefined;
          }
        });
      } catch (error) {
        if (attempt >= 2 || !isConnection(current)) throw error;
      }
    }
  }

  record.addEventListener('click', async () => {
    const current = connection;
    if (record.disabled) return;
    const duration = seconds.valueAsNumber;
    if (!Number.isInteger(duration) || duration < 1 || duration > maxRecordingSeconds) {
      message.textContent = `录音时长应为 1–${maxRecordingSeconds} 秒的整数。`;
      return;
    }
    if (duration > current.recordingLimit) {
      message.textContent = `当前空间最多可录 ${current.recordingLimit} 秒，请缩短时长。`;
      return;
    }
    const request = current.startRequest = { previousError: current.recordingError };
    current.lastRecordingRequest = request;
    current.working = true;
    message.textContent = '正在发送录音请求…';
    controls();
    let sent = false;
    try {
      const command = packet(9, duration & 255, duration >> 8);
      if (current.extendedStatus) {
        sent = await enqueueGatt(async () => {
          if (!isConnection(current) || current.startRequest !== request || !canWriteRecording(current) ||
              current.recording || current.stopping || guiding || duration > current.recordingLimit) return false;
          await current.session.command.writeValueWithResponse(command);
          return true;
        }, current.link);
      } else {
        sent = await send(command);
      }
      if (sent && isConnection(current) && current.startRequest === request) {
        message.textContent = '录音指令已送达，等待设备确认…';
        confirmRecordingRequest(current, 'startRequest', request, '设备未确认开始录音。可以重试。');
      } else if (!sent && current.extendedStatus && isConnection(current) && current.startRequest === request) {
        clearRecordingRequest(current, 'startRequest');
        renderAudioStatus(current);
      }
    } catch (error) {
      if (isConnection(current) && current.startRequest === request) message.textContent = `录音指令未送达。${error.message}`;
    } finally {
      if (!sent && current.startRequest === request) clearRecordingRequest(current, 'startRequest');
      current.working = false;
      controls();
      maybeTransfer(current);
    }
  });

  function clearRecordingRequest(current, key) {
    clearTimeout(current[key]?.timer);
    clearTimeout(current[key]?.readTimer);
    current[key] = undefined;
  }

  function confirmRecordingRequest(current, key, request, timeoutMessage) {
    const isExpected = () => isConnection(current) && current[key] === request;
    function scheduleRead(retry) {
      const delay = recordingStatusReadDelays[retry];
      if (!isExpected() || delay === undefined) return;
      request.readTimer = setTimeout(async () => {
        try {
          await enqueueGatt(async () => {
            if (isExpected()) await readStatus(current, () => current.lastRecordingRequest === request);
          }, current.link);
        } catch {
          // Retry transient read failures within this command's confirmation window.
        }
        scheduleRead(retry + 1);
      }, delay);
    }
    request.timer = setTimeout(() => {
      if (!isExpected()) return;
      clearRecordingRequest(current, key);
      message.textContent = key === 'stopRequest' && current.stopping ? '设备仍在保存录音，暂未读到保存结果。' :
        timeoutMessage;
      controls();
      maybeTransfer(current);
    }, recordingConfirmationTimeout);
    scheduleRead(0);
  }

  stop.addEventListener('click', async () => {
    const current = connection;
    if (stop.hidden || stop.disabled) return;
    const request = {};
    current.stopRequest = request;
    current.lastRecordingRequest = request;
    message.textContent = '正在发送停止录音请求…';
    controls();
    try {
      await enqueueGatt(async () => {
        // The device may already be saving when this request reaches the front.
        if (isConnection(current) && current.stopRequest === request && !request.sawSaving) {
          await current.session.command.writeValueWithResponse(packet(13));
        }
      }, current.link);
    } catch (error) {
      if (isConnection(current) && current.stopRequest === request) {
        clearRecordingRequest(current, 'stopRequest');
        message.textContent = `停止录音指令未送达。${error.message}`;
        controls();
      }
      return;
    }
    if (!isConnection(current) || current.stopRequest !== request) return;
    if (!current.stopping) message.textContent = '已请求停止录音…';
    confirmRecordingRequest(current, 'stopRequest', request, '设备未确认停止录音。可以重试。');
  });

  clips.addEventListener('change', () => {
    const file = selectedFile(connection);
    const request = pendingDeletion(connection);
    if (!downloadState?.keepLocal && !matchesFile(connection, file)) {
      if (pausedTransfer(connection, file)) selectPausedTransfer(connection, file);
      else clearTransfer();
    }
    if (request && !request.sent && file?.id !== request.id) {
      finishDeletion(request, '所选录音已更改，请重新选择后清理。');
    } else {
      controls();
    }
    void refreshMetadata(connection);
  });

  verifyBackup.addEventListener('click', async () => {
    const current = connection;
    const file = selectedFile(current);
    if (verifyBackup.disabled || !file?.acknowledged) return;
    const deviceId = current.session.device.id;
    const canVerify = () => isConnection(current) && current.session.device.id === deviceId && hasCurrentDirectory(current) &&
      selectedFile(current) === file && current.supportsDeletion && current.deletionStatus && file.acknowledged &&
      !current.startRequest && !current.recording && !current.stopping && !guiding && !deletion && canDeleteArchived(current, file);
    let resultShown = false;
    const showResult = (message) => {
      if (isConnection(current) && selectedFile(current) === file) {
        resultShown = true;
        transferStatus(message);
      }
    };
    current.working = true;
    transferStatus('正在核对本机备份…');
    controls();
    try {
      const digest = await readClipDigest(current, file);
      if (!canVerify()) return;
      if (!digest) {
        showResult('暂未读到板端录音摘要，请重新下载后再清理。');
        return;
      }
      await audioArchive.withRemovalLock(deviceId, file.id, digest, async () => {
        if (!canVerify()) return;
        const saved = await audioArchive.get(deviceId, file.id, digest);
        if (!canVerify()) return;
        if (saved?.bytes !== file.bytes || saved.blob?.size !== file.bytes) {
          showResult('找不到与板端摘要对应的本机备份，请重新下载后再清理。');
          return;
        }
        const actual = await digestBlob(saved.blob);
        if (!canVerify()) return;
        if (actual !== digest) {
          showResult('本机备份内容与板端摘要不符，请重新下载后再清理。');
          return;
        }
        const acknowledged = await readReceipt(current, file);
        if (!canVerify()) return;
        file.acknowledged = acknowledged;
        if (acknowledged) {
          current.transferred.add(file.id);
          current.copies.set(file.id, { bytes: file.bytes, digest, verifiedBackup: true });
          showResult('已核对本机备份，可以清理板上录音。');
        } else {
          showResult('设备未确认这段录音已备份，请重新下载后再清理。');
        }
        renderClipInfo(file);
      });
    } catch (error) {
      showResult(error?.name === 'RecordingRemovalBusyError' ? '这段本机录音正在清理，请稍后再核对。' :
        '无法核对本机备份，可以重试核对或重新下载。');
    } finally {
      if (isConnection(current)) {
        if (!resultShown) showResult('录音或设备状态已更改，请重新核对本机备份。');
        current.working = false;
        controls();
        maybeTransfer(current);
      }
    }
  });

  async function submitDeletion(current, file, copy, request) {
    const canSubmit = () => deletion === request && isConnection(current) && hasCurrentDirectory(current) &&
      selectedFile(current) === file && currentCopy(current, file) === copy && file.acknowledged &&
      current.initialized && current.ready && !current.working && !current.startRequest &&
      !current.recording && !current.stopping && !guiding && canDeleteArchived(current, file);
    const selectionChanged = '录音或设备状态已更改，请重新核对后清理。';
    if (!canSubmit()) {
      finishDeletion(request, selectionChanged);
      return;
    }
    const saved = await audioArchive.get(request.deviceId, file.id, copy.digest).catch(() => undefined);
    if (!canSubmit()) {
      finishDeletion(request, selectionChanged);
      return;
    }
    if (saved?.bytes !== file.bytes || saved.blob?.size !== file.bytes) {
      current.copies.delete(file.id);
      renderClipInfo(file);
      finishDeletion(request, '无法确认本机录音，请重新下载后再清理。');
      return;
    }
    if (copy.verifiedBackup) {
      const actual = await digestBlob(saved.blob).catch(() => undefined);
      if (!canSubmit()) {
        finishDeletion(request, selectionChanged);
        return;
      }
      const digest = actual === copy.digest && await readClipDigest(current, file);
      if (!canSubmit()) {
        finishDeletion(request, selectionChanged);
        return;
      }
      if (digest !== copy.digest) {
        current.copies.delete(file.id);
        renderClipInfo(file);
        finishDeletion(request, '备份或板端录音已变化，请重新核对后再清理。');
        return;
      }
    }
    const command = packet(14, 0, 0, 0, 0, 0, 0, 0, 0);
    const fields = new DataView(command.buffer);
    fields.setUint32(2, file.id, true);
    fields.setUint32(6, request.token, true);
    try {
      await enqueueGatt(() => {
        if (!canSubmit()) return;
        if (matchesFile(current, file) && downloadState.blob) downloadState.keepLocal = true;
        request.sent = true;
        deletionStatus('正在发送删除请求。');
        scheduleDeletionExpiry(request);
        return current.session.command.writeValueWithResponse(command);
      }, current.link);
      if (deletion === request && request.sent && isConnection(current)) confirmDeletionDelivery(request);
    } catch {
      // A transport failure can leave a valid request on the board.
      if (deletion === request && request.sent && isConnection(current) && !request.waiting) {
        deletionStatus('未收到删除请求的回应，正在核对设备结果。');
      }
    }
    if (!request.sent) finishDeletion(request, selectionChanged);
    else if (deletion === request && isConnection(current) && !request.waiting) void checkDeletion(current, request, 0);
  }

  async function holdDeletionLock(current, file, copy, request, finished) {
    try {
      await audioArchive.withRemovalLock(request.deviceId, file.id, copy.digest, async () => {
        if (deletion !== request) return;
        // Wait for the bounded result even if a browser storage or BLE operation stops responding.
        void submitDeletion(current, file, copy, request).catch(() => {
          if (!request.sent) finishDeletion(request, '无法确认本机录音，请重新下载后再清理。');
        });
        await finished;
      });
    } catch (error) {
      finishDeletion(request, error?.name === 'RecordingRemovalBusyError' ?
        '这段录音正在本机录音库或另一个页面中处理，请稍后再试。' : '无法锁定本机录音，请重试清理。');
    }
  }

  deleteClip.addEventListener('click', () => {
    const current = connection;
    const file = selectedFile(current);
    const copy = currentCopy(current, file);
    if (deleteClip.disabled || deletion || !copy) return;
    const token = crypto.getRandomValues(new Uint32Array(1))[0] || 1;
    const request = { deviceId: current.session.device.id, id: file.id, token, source: current.copySession };
    const finished = new Promise((resolve) => { request.resolve = resolve; });
    deletion = request;
    deletionStatus('正在核对本机录音。');
    controls();
    scheduleDeletionExpiry(request);
    void holdDeletionLock(current, file, copy, request, finished);
  });

  cancelDeletion.addEventListener('click', async () => {
    const current = connection;
    const request = pendingDeletion(current);
    if (cancelDeletion.disabled || !request) return;
    request.canceling = true;
    controls();
    const command = packet(15, 0, 0, 0, 0);
    new DataView(command.buffer).setUint32(2, request.token, true);
    try {
      await enqueueGatt(() => {
        if (isConnection(current) && deletion === request && request.source === current.copySession && request.waiting) {
          return current.session.command.writeValueWithResponse(command);
        }
      }, current.link);
    } catch {
      if (deletion === request && isConnection(current)) {
        request.canceling = false;
        deletionStatus('未能取消删除，请勿长按鼻键。');
        controls();
      }
    }
    if (deletion === request && isConnection(current)) void checkDeletion(current, request);
  });

  async function readBlock(current, file, offset) {
    const request = new DataView(new ArrayBuffer(9));
    request.setUint8(0, 2);
    request.setUint32(1, file.id, true);
    request.setUint32(5, offset, true);
    const data = await exchange(current, request);
    check(current);
    if (data.byteLength === 0 || data.byteLength > Math.min(512, file.bytes - offset)) {
      throw new Error('收到的音频块长度有误');
    }
    return new Uint8Array(data.buffer, data.byteOffset, data.byteLength);
  }

  async function matchesRetainedData(current, file, active) {
    const tail = Math.max(0, active.received - 512);
    for (const offset of tail ? [0, tail] : [0]) {
      const bytes = await readBlock(current, file, offset);
      const retained = active.content.subarray(offset, Math.min(offset + bytes.length, active.received));
      if (!retained.every((value, index) => value === bytes[index])) return false;
    }
    return true;
  }

  function newCheckpoint(key) {
    return { key, token: crypto.randomUUID(), offset: 0 };
  }

  async function restoreCheckpoint(active) {
    if (!checkpoints || typeof crypto.randomUUID !== 'function') return;
    const key = { deviceId: active.deviceId, id: active.file.id, bytes: active.file.bytes };
    try {
      const saved = await checkpoints.get(key);
      if (!saved) {
        active.checkpoint = newCheckpoint(key);
        return;
      }
      const prefix = new Uint8Array(await saved.blob.arrayBuffer());
      if (!prefix.length || prefix.length !== saved.received || prefix.length > active.content.length) return;
      active.content.set(prefix);
      active.received = prefix.length;
      active.checkpoint = { key, token: saved.token, offset: prefix.length };
    } catch { /* Continue with this page's in-memory progress. */ }
  }

  function saveCheckpoint(active, force = false) {
    const checkpoint = active.checkpoint;
    if (!checkpoint || checkpoint.unavailable || !active.content) return;
    if (checkpoint.pending) return checkpoint.pending.then(() => saveCheckpoint(active, force));
    const { key, token, offset } = checkpoint;
    const end = active.received;
    const required = offset === 0 ? windowBytes : checkpointInterval;
    if (end <= offset || (!force && end - offset < required)) return;
    const chunk = active.content.slice(offset, end);
    checkpoint.pending = checkpoints.append(key, token, offset, chunk).then((saved) => {
      if (saved) checkpoint.offset = end;
      else checkpoint.unavailable = true;
    }).catch(() => {
      checkpoint.unavailable = true;
    }).finally(() => {
      checkpoint.pending = undefined;
    });
    return checkpoint.pending;
  }

  async function discardCheckpoint(active) {
    const checkpoint = active.checkpoint;
    active.checkpoint = undefined;
    if (!checkpoint) return;
    await checkpoint.pending;
    if (!checkpoint.offset) return;
    try {
      await checkpoints.remove(checkpoint.key, checkpoint.token);
    } catch { /* A later download rechecks any checkpoint still present. */ }
  }

  async function restartFromZero(current, active) {
    const key = active.checkpoint?.key;
    const attempt = active.attempt;
    await discardCheckpoint(active);
    checkDownload(current, active, attempt);
    if (key) active.checkpoint = newCheckpoint(key);
    active.received = 0;
    active.downloadLink = current.copySession;
    progress.value = 0;
  }

  async function receiveRecordingBytes(current, file, active) {
    const { content } = active;
    while (active.received < file.bytes) {
      const offset = active.received;
      if (current.stream) {
        try {
          const length = await readWindow(current, file, content, offset);
          check(current);
          active.received += length;
        } catch (error) {
          if (!isConnection(current)) throw error;
          const stream = current.stream;
          stream.removeEventListener('characteristicvaluechanged', current.onChunk);
          current.stream = undefined;
          void withTransportLock(current, 'stream', () => enqueueGatt(async () => {
            if (isConnection(current)) await stream.stopNotifications();
          }, current.link)).catch(() => {});
          transferStatus('蓝牙窗口传输中断，继续分块读取…');
        }
      }
      if (!current.stream) {
        const data = await readBlock(current, file, offset);
        content.set(data, offset);
        active.received += data.length;
      }
      progress.value = active.received;
      if (active.received < file.bytes) await saveCheckpoint(active);
    }
  }

  function canTransfer(current) {
    return connection === current && current?.initialized && current.ready && !current.listing &&
      !current.working && !current.startRequest && !current.recording && !current.stopping &&
      !pendingDeletion(current) && hasCurrentDirectory(current);
  }

  async function retryDeferredReceipt(current, file) {
    current.working = true;
    controls();
    try {
      await acknowledgeDelivery(current, file);
    } finally {
      if (isConnection(current)) {
        current.working = false;
        controls();
        maybeTransfer(current);
      }
    }
  }

  async function recoverDeferredReceipt(current, file, intent) {
    current.working = true;
    current.checkedDeferredReceipts.add(intent);
    controls();
    const key = deferredReceiptKey(current, file);
    try {
      const digest = await readClipDigest(current, file);
      check(current);
      if (deferredReceipts.get(key) !== intent || !digest) return;
      if (digest !== intent.digest) {
        forgetDeferredReceipt(current, file, intent.digest);
        return;
      }
      const saved = await audioArchive.get(intent.deviceId, file.id, digest);
      check(current);
      if (deferredReceipts.get(key) !== intent) return;
      if (!hasCurrentDirectory(current) || !current.files.includes(file)) {
        current.checkedDeferredReceipts.delete(intent);
        return;
      }
      if (saved?.bytes !== file.bytes || saved.blob?.size !== file.bytes) {
        forgetDeferredReceipt(current, file, digest);
        return;
      }
      current.transferred.add(file.id);
      setPendingReceipt(current, file, { bytes: file.bytes, digest, recovered: true });
      if (selectedFile(current) === file) renderClipInfo(file);
      await acknowledgeDelivery(current, file);
    } catch (error) {
      if (isConnection(current)) receiptStatus(current, file, `无法恢复设备确认。${error.message}。`);
    } finally {
      if (isConnection(current)) {
        current.working = false;
        controls();
        maybeTransfer(current);
      }
    }
  }

  function maybeTransfer(current) {
    if (!canTransfer(current)) return;
    const deferred = current.files.find((file) => {
      const receipt = pendingReceipt(current, file);
      return receipt?.waitingForWrites && canWriteReceipt(current, file) &&
        (!receipt.waitForWritableMode || current.storageMode !== storageModes.reclaimOnly);
    });
    if (deferred) {
      void retryDeferredReceipt(current, deferred);
      return;
    }
    if (current.supportsDeliveryAck && deferredReceipts.size) {
      for (const file of current.files) {
        const intent = deferredReceipts.get(deferredReceiptKey(current, file));
        if (intent?.bytes === file.bytes && !current.checkedDeferredReceipts.has(intent) && !pendingReceipt(current, file)) {
          void recoverDeferredReceipt(current, file, intent);
          return;
        }
      }
    }
    const selected = selectedFile(current);
    if (matchesFile(current, selected)) {
      const active = downloadState;
      if (active.resumeOnReconnect) {
        if (active.automatic) {
          if (autoReceive.checked) void receiveAutomatically(current, selected, active);
        } else {
          active.resumeOnReconnect = false;
          void downloadFile(current, selected, false);
        }
        return;
      }
      if (!pausedTransfer(current, selected) &&
          (active.content || (active.awaitingMetadata && canRetryArchive(current, selected)))) {
        // Keep this transfer available when another recording takes over the selected download.
        if (!pauseTransfer(current, active)) return;
        controls();
      }
    }
    if (!autoReceive.checked || current.archiveUnavailable) return;
    const next = current.files?.find((file) => file.bytes && !current.transferred.has(file.id) &&
      !pendingReceipt(current, file) && !pausedTransfer(current, file));
    if (next) void receiveAutomatically(current, next);
  }

  async function matchesArchivedEdges(current, file, blob) {
    const tail = Math.max(0, file.bytes - 32);
    // Matching sampled bytes may skip automatic reception without authorizing deletion.
    for (const offset of tail ? [0, tail] : [0]) {
      const bytes = await readBlock(current, file, offset);
      const expected = new Uint8Array(await blob.slice(offset, offset + bytes.length).arrayBuffer());
      if (bytes.length !== expected.length || !bytes.every((byte, i) => byte === expected[i])) return false;
    }
    return true;
  }

  async function receiveAutomatically(current, file, resume) {
    current.working = true;
    current.transferred.add(file.id);
    controls();
    let shouldDownload = false;
    let deferResume = false;
    let expectedDigest;
    try {
      const deviceId = current.session.device.id;
      let removedDigests = [];
      try {
        removedDigests = await audioArchive.removedDigests(deviceId, file.id);
      } catch { /* The full download still checks the removal marker before saving. */ }
      check(current);
      if (removedDigests.length) {
        expectedDigest = await readClipDigest(current, file);
        check(current);
        if (removedDigests.includes(expectedDigest)) {
          clearLocalCopy(current, file, expectedDigest);
          if (matchesFile(current, file) && downloadState.automatic) {
            const active = downloadState;
            clearTransfer();
            await discardCheckpoint(active);
            check(current);
          }
          const selected = selectedFile(current);
          if (selected?.id === file.id && selected.bytes === file.bytes) {
            renderClipInfo(selected);
            transferStatus('这段录音已从本机录音库移除。可手动下载恢复。');
          }
          return;
        }
      } else if (!resume) {
        let saved;
        try {
          saved = await audioArchive.get(deviceId, file.id);
        } catch {
          current.archiveUnavailable = true;
          if (connection === current) transferStatus('本机录音库不可用，可手动下载并保存录音。');
          return;
        }
        check(current);
        if (saved?.bytes === file.bytes && (!current.supportsDeliveryAck || await readReceipt(current, file)) &&
            await matchesArchivedEdges(current, file, saved.blob)) {
          if (!current.supportsRecordingControl) return;
          if (!file.metadataReady && !await refreshMetadata(current, file)) {
            if (current.supportsEmotionColor) throw new Error('暂时无法核对录音情绪色');
            return;
          }
          const emotionChanged = file.emotion !== undefined && file.emotion !== saved.emotion;
          const colorChanged = file.emotionColor !== undefined && file.emotionColor !== saved.emotionColor;
          if (!emotionChanged && !colorChanged) return;
        }
      }
      check(current);
      if (!autoReceive.checked || current.recording || current.stopping || pendingDeletion(current) ||
          !hasCurrentDirectory(current)) {
        deferResume = true;
        current.transferred.delete(file.id);
        return;
      }
      shouldDownload = true;
    } catch (error) {
      if (connection === current) transferStatus(`自动接收中断。${error.message}。可手动下载。`);
    } finally {
      if (connection === current) {
        current.working = false;
        if (resume && !deferResume) resume.resumeOnReconnect = false;
        if (shouldDownload) {
          clips.value = String(file.id);
          void downloadFile(current, file, true, expectedDigest);
        } else {
          controls();
          maybeTransfer(current);
        }
      }
    }
  }

  function offerRecording(active, clip) {
    if (downloadState !== active) return;
    active.memoKey = clip.key;
    recordingMemo.setRecording(clip, { ifEmpty: active.automatic });
  }

  async function archiveRecording(current, file, active) {
    const attempt = active.attempt;
    if (current.supportsEmotionColor && !file.metadataReady && !await refreshMetadata(current, file)) {
      if (active.attempt !== attempt) return;
      active.awaitingMetadata = true;
      if (connection === current) {
        pauseTransfer(current, active);
        transferStatus('录音已收齐，暂未读到录音信息。可以重试保存或先导出音频。');
      }
      return;
    }
    if (active.attempt !== attempt) return;
    active.awaitingMetadata = false;
    if (file.metadataReady) Object.assign(active.file, { emotion: file.emotion, emotionColor: file.emotionColor });
    const digest = active.digest;
    let entry;
    try {
      entry = { deviceId: active.deviceId, id: file.id, bytes: file.bytes,
        name: active.name, blob: active.blob, emotion: active.file.emotion, emotionColor: active.file.emotionColor,
        savedAt: Date.now(), digest };
      const saved = await audioArchive.put(entry, { automatic: active.automatic });
      if (saved === null) {
        // A new download can reuse this object or reopen the same durable checkpoint after reconnecting.
        if (active.attempt !== attempt || (connection && connection !== current && matchesFile(current, file))) return;
        if (!active.expectedDigest && active.downloadLink !== current.copySession &&
            isConnection(current) && downloadState === active) {
          return verifyRemovalMarker;
        }
        clearLocalCopy(current, file, digest);
        if (current.pausedTransfers.get(file.id) === active) current.pausedTransfers.delete(file.id);
        if (downloadState === active) {
          clearTransfer();
          if (connection === current) {
            const selected = selectedFile(current);
            if (selected?.id === file.id) renderClipInfo(selected);
            transferStatus('这段录音已从本机录音库移除。可手动下载恢复。');
          }
        }
        await discardCheckpoint(active);
        return;
      }
      active.archived = true;
      if (current.supportsDeliveryAck && !file.acknowledged && !canWriteReceipt(current, file)) {
        rememberDeferredReceipt(current, file, digest);
      }
      const clip = recordingMemo.createClip(saved ?? entry);
      offerRecording(active, clip);
      recordingMemo.recordingArchived?.(clip);
      await discardCheckpoint(active);
      void audioLibrary.refresh();
      if (connection !== current) return;
      current.archiveUnavailable = false;
      if (active.downloadLink === current.copySession) current.copies.set(file.id, { bytes: file.bytes, digest });
      if (current.supportsDeliveryAck && !file.acknowledged) {
        setPendingReceipt(current, file, { bytes: file.bytes, digest });
      }
      renderClipInfo(file);
      transferStatus('已存入本机录音库。');
    } catch {
      current.archiveUnavailable = true;
      if (entry && !active.archived) offerRecording(active, recordingMemo.createClip(entry));
      if (connection === current) transferStatus('本机录音库保存失败。录音可试听，也可以手动保存文件。');
      return;
    }
    if (pendingReceipt(current, file)) await acknowledgeDelivery(current, file);
  }

  function previewRecording(active, content) {
    active.blob = new Blob([content], { type: 'audio/ogg; codecs=opus' });
    active.name = `liukanshan-${String(active.file.id).padStart(6, '0')}.opus`;
    active.content = undefined;
    showRecording(active);
  }

  function showRecording(active) {
    saveUrl = URL.createObjectURL(active.blob);
    preview.src = saveUrl;
    preview.hidden = false;
    save.href = saveUrl;
    save.download = active.name;
    save.hidden = false;
    progress.hidden = true;
  }

  async function receiveAndArchive(current, file, active) {
    let resumed = active.received > 0;
    const attempt = active.attempt;
    if (!resumed) active.downloadLink = current.copySession;
    transferStatus(resumed ? '已核对上次进度，正在继续下载…' : '正在通过蓝牙下载…');
    for (;;) {
      await receiveRecordingBytes(current, file, active);
      checkDownload(current, active, attempt);
      try {
        validateOgg(active.content);
        const digest = digestHex(new Uint8Array(await crypto.subtle.digest('SHA-256', active.content)));
        checkDownload(current, active, attempt);
        if (active.expectedDigest && digest !== active.expectedDigest) throw new Error('录音内容与设备 SHA-256 摘要不一致');
        active.digest = digest;
        break;
      } catch (error) {
        checkDownload(current, active, attempt);
        if (!resumed) {
          active.received = 0;
          await discardCheckpoint(active);
          throw error;
        }
        await restartFromZero(current, active);
        resumed = false;
        transferStatus('续传录音校验失败，正在从头下载…');
      }
    }
    await saveCheckpoint(active, true);
    checkDownload(current, active, attempt);
    active.source = current.copySession;
    previewRecording(active, active.content);
    transferStatus('录音已收齐，正在保存到本机录音库…');
    return archiveRecording(current, file, active);
  }

  async function downloadFile(current, file, automatic, expectedDigest) {
    current.working = true;
    current.transferred.add(file.id);
    let active;
    let attempt;
    try {
      selectPausedTransfer(current, file);
      if (!automatic && matchesFile(current, file)) downloadState.automatic = false;
      current.pausedTransfers.delete(file.id);
      if (canRetryArchive(current, file)) {
        downloadState.attempt = Symbol();
        controls();
        await archiveRecording(current, file, downloadState);
        return;
      }
      if (pendingReceipt(current, file)) {
        controls();
        if (!canWriteReceipt(current, file)) {
          try {
            await enqueueGatt(() => {
              check(current);
              return readStatus(current);
            }, current.link);
          } catch {
            if (isConnection(current)) transferStatus(current.usbCapture ?
              '暂时无法读取 USB 原声录音状态，可以重试。' : '暂时无法读取录音区写入状态，可以重试。');
            return;
          }
        }
        await acknowledgeDelivery(current, file);
        return;
      }
      const keepProgress = canResume(current, file);
      if (!keepProgress) {
        clearTransfer();
        downloadState = { deviceId: current.session.device.id, file, received: 0, content: new Uint8Array(file.bytes), automatic };
      }
      active = downloadState;
      attempt = active.attempt = Symbol();
      current.downloading = active;
      controls();
      if (keepProgress) await active.checkpoint?.pending;
      else await restoreCheckpoint(active);
      checkDownload(current, active, attempt);
      await refreshMetadata(current, file);
      checkDownload(current, active, attempt);
      if (expectedDigest === undefined) expectedDigest = await readClipDigest(current, file);
      checkDownload(current, active, attempt);
      active.expectedDigest = expectedDigest;
      progress.max = file.bytes;
      progress.value = active.received;
      progress.hidden = false;
      if (active.received && !await matchesRetainedData(current, file, active)) {
        await restartFromZero(current, active);
      }
      if (await receiveAndArchive(current, file, active) === verifyRemovalMarker) {
        // Checkpoints only compare sampled regions. Reread before treating the current clip as removed.
        check(current);
        if (downloadState !== active) return;
        clearTransfer();
        downloadState = active;
        active.blob = undefined;
        active.content = new Uint8Array(file.bytes);
        await restartFromZero(current, active);
        progress.hidden = false;
        await receiveAndArchive(current, file, active);
      }
    } catch (error) {
      if (active && active.attempt === attempt && active.received < file.bytes) await saveCheckpoint(active, true);
      if (connection === current) {
        if (canResume(current, file)) {
          pauseTransfer(current, downloadState);
          showProgress(downloadState, `下载中断。${error.message}。可以继续下载。`);
        } else {
          clearTransfer();
          transferStatus(`下载失败。${error.message}`);
        }
      }
    } finally {
      if (connection === current) {
        current.downloading = undefined;
        current.working = false;
        controls();
        maybeTransfer(current);
      }
    }
  }

  download.addEventListener('click', () => {
    const current = connection;
    const file = selectedFile(current);
    if (download.disabled || !file?.bytes) return;
    if (downloadState) downloadState.resumeOnReconnect = false;
    return downloadFile(current, file, false);
  });

  retryDirectoryButton.addEventListener('click', () => {
    const current = connection;
    if (retryDirectoryButton.disabled || !current) return;
    if (!directoryRetriesExhausted(current)) return readUsbStatus(current);
    current.reloadDirectory = true;
    current.readDirectoryStatus = true;
    refreshDirectory(current);
    controls();
  });

  autoReceive.addEventListener('change', () => {
    try {
      localStorage.setItem(autoReceivePreference, autoReceive.checked ? 'on' : 'off');
    } catch { /* Keep the current preference for this page. */ }
    if (connection && autoReceive.checked) {
      connection.archiveUnavailable = false;
      connection.transferred.clear();
      if (!hasCurrentDirectory(connection)) {
        connection.reloadDirectory = true;
        refreshDirectory(connection);
        controls();
      }
      maybeTransfer(connection);
    }
  });

  function removeListeners(current) {
    current.transportLockController?.abort(new Error('蓝牙连接已断开'));
    clearDirectoryTimer(current);
    clearUsbStatusCheck(current);
    clearRecordingStatusRecovery(current);
    clearRecordingRequest(current, 'startRequest');
    clearRecordingRequest(current, 'stopRequest');
    for (const timer of current.statusReadEvents?.values() ?? []) clearTimeout(timer);
    current.statusReadEvents?.clear();
    current.status.removeEventListener('characteristicvaluechanged', current.notify);
    current.stream?.removeEventListener('characteristicvaluechanged', current.onChunk);
    current.deletionReports?.removeEventListener('characteristicvaluechanged', current.onDeletion);
  }

  return {
    setGuiding(active) {
      if (guiding !== active) {
        guiding = active;
        controls();
      }
    },
    setRecordingHint(recording) {
      if (typeof recording !== 'boolean') return;
      const current = connection;
      if (!current || !isConnection(current)) {
        if (setup && isCurrentSetup(setup)) setup.recordingHint = recording;
        return;
      }
      if (recording === current.recordingHint) return;
      // A short recording may end before 0005 ever showed it active. Read its final catalog too.
      const checkCatalog = current.recordingHint === true && !recording;
      current.recordingHint = recording;
      clearRecordingStatusRecovery(current);
      recoverRecordingStatus(current, checkCatalog);
    },
    async connect(primary, currentSession, link) {
      if (!isSession(currentSession, link)) return;
      cancelSetup();
      const attempt = setup = { session: currentSession, link };
      if (downloadState && !downloadState.keepLocal && downloadState.deviceId !== currentSession.device.id) clearTransfer();
      if (deletion?.deviceId !== currentSession.device.id) deletionStatus();
      async function lookup(number) {
        try { return await primary.getCharacteristic(characteristic(number)); } catch (error) {
          if (error.name !== 'NotFoundError') throw error;
        }
      }
      let current;
      try {
        const extendedStatus = await retrySetup(attempt, () => lookup(0x13));
        if (!isCurrentSetup(attempt)) return;
        const status = extendedStatus ?? await retrySetup(attempt, () => lookup(5));
        if (!isCurrentSetup(attempt)) return;
        const transfer = status && await retrySetup(attempt, () => lookup(6));
        if (!isCurrentSetup(attempt)) return;
        if (!status || !transfer) {
          section.hidden = true;
          return;
        }
        const stream = await enqueueGatt(() => lookup(7), link).catch(() => undefined);
        if (!isCurrentSetup(attempt)) return;
        const deleteReports = await enqueueGatt(() => lookup(9), link).catch(() => undefined);
        if (!isCurrentSetup(attempt)) return;
        const cursorDirectory = await retrySetup(attempt, async () => {
          const marker = await lookup(0x14);
          if (!marker || !isCurrentSetup(attempt)) return false;
          const value = await marker.readValue();
          return value instanceof DataView && value.byteLength === 1 && value.getUint8(0) === 1;
        }).catch(() => false);
        if (!isCurrentSetup(attempt)) return;
        current = { session: currentSession, link, status, extendedStatus: Boolean(extendedStatus), transfer, stream,
          cursorDirectory, recordingHint: attempt.recordingHint,
          transferred: new Set(), pausedTransfers: new Map(), pendingReceipts: new Map(), checkedDeferredReceipts: new Set(),
          copies: new Map(), copySession: Symbol() };
        connection = current;
        current.notify = (event) => statusChanged(current, event.target.value);
        status.addEventListener('characteristicvaluechanged', current.notify);
        if (stream) {
          current.onChunk = (event) => receiveChunk(current, event.target.value);
          stream.addEventListener('characteristicvaluechanged', current.onChunk);
        }
        await retrySetup(attempt, async () => {
          check(current);
          await status.startNotifications();
        });
        check(current);
        if (stream) await withTransportLock(current, 'stream', () => enqueueGatt(async () => {
          check(current);
          try {
            await stream.startNotifications();
          } catch {
            stream.removeEventListener('characteristicvaluechanged', current.onChunk);
            current.stream = undefined;
          }
        }, link));
        if (current.statusRevision === undefined) {
          try {
            await retrySetup(attempt, async () => {
              check(current);
              if (current.statusRevision !== undefined) return;
              try { await readStatus(current); } catch (error) {
                if (current.statusRevision === undefined) throw error;
                return;
              }
              check(current);
              if (current.statusRevision === undefined) throw new Error('设备录音区状态格式无效');
            });
          } catch (error) {
            if (!extendedStatus) throw error;
            // The old snapshot can supply the readable directory while 0013 alone controls writes.
            const legacyStatus = await retrySetup(attempt, () => lookup(5));
            check(current);
            if (current.statusRevision === undefined) {
              if (!legacyStatus) throw error;
              await retrySetup(attempt, async () => {
                check(current);
                if (current.statusRevision !== undefined) return;
                const data = await legacyStatus.readValue();
                if (current.statusRevision === undefined && receiveStatus(current, data, true)) {
                  current.legacyStatus = legacyStatus;
                }
                if (current.statusRevision === undefined) throw error;
              });
            }
          }
        }
        check(current);
        if (deleteReports && current.supportsDeletion) {
          await enqueueGatt(async () => {
            check(current);
            current.onDeletion = (event) => receiveDeletion(current, event.target.value);
            current.deletionReports = deleteReports;
            deleteReports.addEventListener('characteristicvaluechanged', current.onDeletion);
            try {
              await deleteReports.startNotifications();
              check(current);
              current.deletionStatus = deleteReports;
              controls();
            } catch {
              deleteReports.removeEventListener('characteristicvaluechanged', current.onDeletion);
            }
          }, link);
        }
        check(current);
        current.initialized = true;
        section.hidden = false;
        recoverRecordingStatus(current);
        controls();
        const request = pendingDeletion(current);
        if (request) {
          if (current.deletionStatus) void checkDeletion(current, request);
          else deletionStatus('无法读取删除结果，请查看录音列表。');
        }
        maybeTransfer(current);
      } catch (error) {
        if (current && connection === current) {
          connection = undefined;
          removeListeners(current);
          controls();
        }
        if (!isCurrentSetup(attempt)) return;
        section.hidden = true;
        throw error;
      } finally {
        if (setup === attempt) cancelSetup();
      }
    },
    disconnect(resumeDownload = false) {
      cancelSetup();
      const current = connection;
      connection = undefined;
      if (!resumeDownload && downloadState) downloadState.resumeOnReconnect = false;
      if (current) removeListeners(current);
      current?.window?.reject(new Error('蓝牙连接已断开'));
      clipInfo.hidden = true;
      if (current?.downloading) {
        const active = current.downloading;
        if (!active.blob) {
          active.resumeOnReconnect = resumeDownload;
          const followup = resumeDownload && (!active.automatic || autoReceive.checked)
            ? '重连后继续下载。' : '重新连接后可以手动继续下载。';
          showProgress(active, `蓝牙已断开，${followup}`);
        }
      }
      const request = pendingDeletion(current);
      if (request) {
        if (request.disconnectRequired && !request.delivered) {
          finishDeletion(request, '蓝牙已断开，重连后查看删除结果。');
        } else if (request.sent) {
          clearDeletionPoll(request);
          request.waiting = false;
          deletionStatus('蓝牙已断开，重连后查看删除结果。');
        } else {
          finishDeletion(request, '蓝牙已断开，删除请求未发送。');
        }
      }
      controls();
      if (!section.hidden) message.textContent = '蓝牙已断开';
    },
  };
}

globalThis.zhihuAudioPanel = { createAudioPanel };

const audioPanel = typeof el === 'function' && typeof characteristic === 'function' && typeof enqueueGatt === 'function'
  ? createAudioPanel({ el, characteristic, getSession: () => session, enqueueGatt,
    send: (data) => send(data), packet: (...fields) => packet(...fields), audioArchive,
    checkpoints: typeof audioCheckpoints === 'undefined' ? undefined : audioCheckpoints,
    audioLibrary, recordingMemo, moods: typeof moods === 'undefined' ? undefined : moods })
  : undefined;
