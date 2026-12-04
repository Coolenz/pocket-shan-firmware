function createAudioLibrary({ audioArchive, recordingMemo }) {
  const status = document.getElementById('audio-library-status');
  const files = document.getElementById('audio-library-files');
  const select = document.getElementById('audio-library-select');
  const info = document.getElementById('audio-library-info');
  const preview = document.getElementById('audio-library-preview');
  const save = document.getElementById('audio-library-save');
  const date = new Intl.DateTimeFormat('zh-CN', { dateStyle: 'short', timeStyle: 'short' });
  const emotions = ['焦虑', '开心', '平静', '疲惫'];
  let entries = new Map();
  let refreshRevision = 0;
  let previewKey;
  let previewUrl;
  let selectedClip;

  function showSelection(activateMemo = false) {
    const clip = entries.get(select.value);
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
      files.hidden = saved.length === 0;
      status.textContent = saved.length ? `已在此浏览器保存 ${saved.length} 段` : '收到的录音会保存在此浏览器。';
      showSelection();
    } catch {
      if (revision === refreshRevision) status.textContent = '无法读取此浏览器的本地录音。';
    }
  }

  select.addEventListener('change', () => showSelection(true));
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
