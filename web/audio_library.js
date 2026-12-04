function createAudioLibrary({ audioArchive, recordingMemo }) {
  const title = document.getElementById('audio-library-title');
  const status = document.getElementById('audio-library-status');
  const files = document.getElementById('audio-library-files');
  const select = document.getElementById('audio-library-select');
  const info = document.getElementById('audio-library-info');
  const preview = document.getElementById('audio-library-preview');
  const save = document.getElementById('audio-library-save');
  const remove = document.getElementById('audio-library-remove');
  const removeDialog = document.getElementById('audio-library-remove-dialog');
  const removeName = document.getElementById('audio-library-remove-name');
  const removeFeedback = document.getElementById('audio-library-remove-feedback');
  const removeResult = document.getElementById('audio-library-remove-result');
  const cancelRemove = document.getElementById('audio-library-remove-cancel');
  const confirmRemove = document.getElementById('audio-library-remove-confirm');
  const changes = typeof BroadcastChannel === 'function' ? new BroadcastChannel('zhihu-audio-library') : undefined;
  const date = new Intl.DateTimeFormat('zh-CN', { dateStyle: 'short', timeStyle: 'short' });
  const emotions = ['焦虑', '开心', '平静', '疲惫'];
  let entries = new Map();
  let refreshRevision = 0;
  let previewKey;
  let previewUrl;
  let selectedClip;
  let removalTarget;
  let removing = false;

  function showSelection(activateMemo = false) {
    const clip = entries.get(select.value);
    if (!removing && removeDialog.open && clip?.archiveKey !== removalTarget?.archiveKey) removeDialog.close();
    remove.disabled = !clip;
    const emotion = emotions[clip?.file.emotion];
    info.hidden = !emotion;
    const color = clip?.file.emotionColor;
    info.textContent = emotion ? `录音时情绪 ${emotion}${color ? ` · #${color}` : ''}` : '';
    const nextKey = clip?.archiveKey;
    if (previewKey !== nextKey) {
      previewKey = nextKey;
      if (previewUrl) URL.revokeObjectURL(previewUrl);
      previewUrl = undefined;
      if (clip) {
        previewUrl = URL.createObjectURL(clip.blob);
        preview.src = previewUrl;
        save.href = previewUrl;
      } else {
        preview.removeAttribute('src');
        preview.load();
        save.removeAttribute('href');
      }
    }
    if (clip) save.download = clip.name;

    const previous = selectedClip;
    selectedClip = clip;
    if (!activateMemo && previous?.key === clip?.key && previous?.name === clip?.name) return;
    recordingMemo.setLibrarySelection(clip);
    if (clip) recordingMemo.setRecording(clip, { ifEmpty: !activateMemo });
    else if (previous) recordingMemo.clearRecording(previous.key);
  }

  function showLibrary() {
    files.hidden = entries.size === 0;
    status.textContent = entries.size ? `已在此浏览器保存 ${entries.size} 段` : '收到的录音会保存在此浏览器。';
    showSelection();
  }

  async function refresh() {
    const revision = ++refreshRevision;
    try {
      const saved = await audioArchive.list();
      if (revision !== refreshRevision) return;
      const selectedKey = select.value;
      entries = new Map();
      const options = document.createDocumentFragment();
      for (const entry of saved) {
        const clip = recordingMemo.createClip(entry);
        entries.set(clip.archiveKey, clip);
        options.append(new Option(`${date.format(entry.savedAt)}  ${entry.name}`, clip.archiveKey));
      }
      select.replaceChildren(options);
      if (entries.has(selectedKey)) select.value = selectedKey;
      showLibrary();
    } catch {
      if (revision === refreshRevision) status.textContent = '无法读取此浏览器的本地录音。';
    }
  }

  remove.addEventListener('click', () => {
    const clip = entries.get(select.value);
    if (!clip || removing || removeDialog.open) return;
    removalTarget = clip;
    const label = select.selectedOptions[0]?.textContent;
    removeName.textContent = label || clip.name;
    removeFeedback.textContent = '';
    removeResult.textContent = '';
    removeDialog.showModal();
  });
  cancelRemove.addEventListener('click', () => removeDialog.close());
  removeDialog.addEventListener('cancel', (event) => {
    if (removing) event.preventDefault();
  });
  removeDialog.addEventListener('close', () => {
    if (!removeDialog.open) removalTarget = undefined;
  });
  confirmRemove.addEventListener('click', async () => {
    const clip = removalTarget;
    if (!removeDialog.open || !clip || removing) return;
    if (select.value !== clip.archiveKey || !entries.has(clip.archiveKey)) {
      removeDialog.close();
      return;
    }
    removing = true;
    confirmRemove.disabled = cancelRemove.disabled = true;
    confirmRemove.textContent = '正在删除…';
    removeFeedback.textContent = '';
    try {
      await audioArchive.remove(clip.deviceId, clip.id, clip.digest);
    } catch (error) {
      removeFeedback.textContent = error?.name === 'RecordingRemovalBusyError'
        ? '这段录音正在清理，请等当前操作结束后再试。'
        : '无法删除此浏览器的录音。请重试。';
      return;
    } finally {
      removing = false;
      confirmRemove.disabled = cancelRemove.disabled = false;
      confirmRemove.textContent = '确认删除';
    }
    removeDialog.close();
    ++refreshRevision;
    entries.delete(clip.archiveKey);
    [...select.options].find((option) => option.value === clip.archiveKey)?.remove();
    recordingMemo.clearRecording(clip.key);
    showLibrary();
    removeResult.textContent = `已删除 ${clip.name}`;
    (files.hidden ? title : select).focus({ preventScroll: true });
    changes?.postMessage('removed');
    void refresh();
  });

  select.addEventListener('change', () => showSelection(true));
  changes?.addEventListener('message', (event) => {
    if (event.data === 'removed') void refresh();
  });
  window.addEventListener('focus', () => void refresh());
  document.addEventListener('visibilitychange', () => {
    if (!document.hidden) void refresh();
  });
  void refresh();
  return { refresh };
}

globalThis.zhihuAudioLibrary = { createAudioLibrary };
const audioLibrary = typeof audioArchive !== 'undefined' && typeof recordingMemo !== 'undefined'
  ? createAudioLibrary({ audioArchive, recordingMemo }) : undefined;
