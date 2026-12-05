function recordingEmotion(clip) {
  const value = clip.file.emotion;
  return Number.isInteger(value) && value >= 0 && value <= 3 ? value : null;
}

function recordingColor(clip) {
  const value = clip.file.emotionColor;
  return recordingEmotion(clip) !== null && typeof value === 'string' && /^[0-9A-F]{6}$/.test(value) ? value : undefined;
}

function createRecordingClip({ deviceId, id, digest, name, blob, emotion, emotionColor }) {
  const recording = { deviceId, id, digest, name, blob, file: { emotion, emotionColor } };
  const components = [deviceId, id, digest];
  recording.archiveKey = JSON.stringify(components);
  recording.key = JSON.stringify([...components, recordingEmotion(recording), recordingColor(recording) ?? null]);
  return recording;
}

function createRecordingMemo({ el, memoPath = '/s3/', onSaved = () => {} }) {
  const panel = el('audio-memo-panel');
  const source = el('audio-memo-source');
  const useLibrary = el('audio-library-use-memo');
  const generate = el('audio-memo-generate');
  const status = el('audio-memo-status');
  const result = el('audio-memo-result');
  const editor = el('audio-memo-editor');
  const save = el('audio-memo-save');
  const archive = el('audio-memo-archive');
  const saveCopy = el('audio-memo-copy');
  const discard = el('audio-memo-discard');
  const draftChoices = el('audio-memo-draft-choices');
  const draftSelect = el('audio-memo-draft-select');
  const library = el('audio-memo-library');
  const autoControl = el('audio-memo-auto-control');
  const autoSwitch = el('audio-memo-auto');
  const autoStatus = el('audio-memo-auto-status');
  const autoPreference = 'zhihu-audio-memo-auto';
  const autoJobPrefix = `${autoPreference}:`;
  const draftPrefix = 'zhihu-device-memo-draft:';
  const draftMoods = ['焦虑', '开心', '平静', '疲惫'];
  const memoReadTimeoutMs = 10000;
  const retryDelays = [5000, 15000, 30000];
  const autoJobs = new Map();
  const drafts = new Map();
  const lookups = new Map();
  let available = false;
  let libraryAvailable = false;
  let recordingMemos = false;
  let recordingEmotionColor = false;
  let atomicRecordingMemos = false;
  let current;
  let librarySelection;
  let pending;
  let draining = false;
  let autoMessage = '';
  let capabilityRequest;
  let retryTimer;
  let retryAttempt = 0;
  let renderedDraftOptions;

  const { hostname, pathname } = globalThis.location ?? {};
  const localMemoPage = (hostname === 'localhost' || hostname === '127.0.0.1') && pathname === memoPath;

  function requiresCopy(draft) {
    return Boolean(draft?.conflict || (draft?.id && !draft.updatedAt && draft.saved !== draft.markdown));
  }

  function warnBeforeLeave(event) {
    event.preventDefault();
    event.returnValue = '';
  }

  function dirtyDraft(draft) {
    return typeof draft?.markdown === 'string' && draft.markdown !== (draft.saved ?? '');
  }

  function draftKey(clip) {
    if (!localMemoPage || !clip || !validJob(clip)) return;
    const canonical = createRecordingClip({ ...clip, ...clip.file });
    if (clip.key === canonical.key && clip.archiveKey === canonical.archiveKey) return `${draftPrefix}${clip.key}:`;
  }

  function archiveDraftPrefix(clip) {
    if (draftKey(clip)) return `${draftPrefix}${clip.archiveKey.slice(0, -1)},`;
  }

  function clipForDraft(clip, key) {
    const prefix = archiveDraftPrefix(clip);
    if (!prefix || !key.startsWith(prefix)) return;
    try {
      const [deviceId, id, digest, emotion, emotionColor] = JSON.parse(key.slice(draftPrefix.length, key.lastIndexOf(':')));
      const original = createRecordingClip({ ...clip, deviceId, id, digest, emotion, emotionColor });
      if (original.archiveKey === clip.archiveKey && key.startsWith(draftKey(original))) return original;
    } catch { /* The storage key must identify this recording and a valid original mood. */ }
  }

  function rememberDraft(key, record) {
    try {
      if (record) sessionStorage.setItem(key, record.key);
      else sessionStorage.removeItem(key);
    } catch { /* Any other page can still choose a saved draft for this recording. */ }
  }

  function storedDrafts(key) {
    const found = [];
    if (!key) return found;
    try {
      for (let i = 0; i < localStorage.length; ++i) {
        const entryKey = localStorage.key(i);
        if (!entryKey?.startsWith(key)) continue;
        const value = localStorage.getItem(entryKey);
        try {
          const data = JSON.parse(value);
          if (data?.version !== 1 || !Number.isSafeInteger(data.editedAt) ||
              typeof data.markdown !== 'string' || !dirtyDraft(data)) continue;
          const { editedAt, id, title, source, emotion, emotionColor, markdown, saved, updatedAt, linked, conflict } = data;
          found.push({ editedAt, id, title, source, emotion, emotionColor, markdown, saved, updatedAt, linked, conflict,
            record: { key: entryKey, value } });
        } catch { /* Ignore malformed local data. */ }
      }
    } catch { /* Drafts in this page remain available without storage. */ }
    return found.sort((a, b) => b.editedAt - a.editedAt || a.record.key.localeCompare(b.record.key));
  }

  function forgetRecord(record) {
    if (!record) return true;
    try {
      if (localStorage.getItem(record.key) === record.value) localStorage.removeItem(record.key);
      return true;
    } catch {
      return false;
    }
  }

  function storeDraft(clip, draft) {
    const key = draftKey(clip);
    if (!key) return;
    if (!dirtyDraft(draft)) {
      forgetRecord(draft.record);
      if (draft.record) rememberDraft(key);
      draft.record = undefined;
      draft.locallySaved = false;
      return;
    }
    draft.persistenceAttempted = true;
    draft.owner ??= key + (globalThis.crypto?.randomUUID?.() ?? `${Date.now()}-${Math.random().toString(36).slice(2)}`);
    const { id, title, source, emotion, emotionColor, markdown, saved, updatedAt, linked, conflict } = draft;
    const value = JSON.stringify({
      version: 1, editedAt: Date.now(), id, title, source, emotion, emotionColor, markdown, saved, updatedAt, linked, conflict,
    });
    try {
      localStorage.setItem(draft.owner, value);
      if (draft.record?.key !== draft.owner) forgetRecord(draft.record);
      draft.record = { key: draft.owner, value };
      draft.locallySaved = true;
      rememberDraft(key, draft.record);
    } catch {
      draft.locallySaved = false;
    }
  }

  function recoverDraft(clip, selectedKey) {
    const key = draftKey(clip);
    if (!key) return;
    const choices = storedDrafts(key);
    let preferred = selectedKey;
    if (!preferred) {
      try { preferred = sessionStorage.getItem(key); } catch { /* Start with the newest draft instead. */ }
    }
    const choice = choices.find(({ record }) => record.key === preferred) ?? (!selectedKey ? choices[0] : undefined);
    if (!choice) return;
    const draft = { ...choice, recovered: true, locallySaved: true };
    drafts.set(clip.key, draft);
    rememberDraft(key, draft.record);
    return draft;
  }

  function showDraftChoices(draft) {
    if (!draftChoices || typeof draftSelect?.replaceChildren !== 'function') return;
    const others = storedDrafts(archiveDraftPrefix(current)).flatMap((entry) => {
      const clip = clipForDraft(current, entry.record.key);
      return clip ? [{ ...entry, clip }] : [];
    });
    draftChoices.hidden = others.length < 2 && (others.length === 0 || others[0].record.key === draft?.record?.key);
    if (draftChoices.hidden) return;
    const hasSelection = others.some(({ record }) => record.key === draft?.record?.key);
    const reference = librarySelection?.archiveKey === current.archiveKey ? librarySelection : current;
    const snapshot = JSON.stringify([reference.key, hasSelection, others.map(({ editedAt, record }) => [editedAt, record.key])]);
    if (renderedDraftOptions !== snapshot) {
      renderedDraftOptions = snapshot;
      const options = others.map(({ editedAt, record, clip }) => {
        const date = new Date(editedAt).toLocaleString('zh-CN', { dateStyle: 'short', timeStyle: 'medium' });
        const mood = draftMoods[recordingEmotion(clip)] ?? '情绪未记录';
        const color = recordingColor(clip);
        const suffix = clip.key !== reference.key ? ` · 旧录音信息（${mood}${color ? ` #${color}` : ''}）` : '';
        return new Option(date + suffix, record.key);
      });
      if (!hasSelection) options.unshift(new Option('选择要恢复的草稿', ''));
      draftSelect.replaceChildren(...options);
    }
    draftSelect.value = draft?.record?.key ?? '';
    draftSelect.disabled = Boolean(draft?.saving || (dirtyDraft(draft) && !draft.locallySaved));
  }

  function updatedSource(clip) {
    return Boolean(current?.archiveKey && current.archiveKey === clip?.archiveKey && current.key !== clip.key);
  }

  function keepCurrentDraft() {
    const draft = drafts.get(current?.key);
    return (pending && pending.key === current?.key) || draft?.saving || dirtyDraft(draft);
  }

  function render() {
    const draft = drafts.get(current?.key);
    const hasMemo = typeof draft?.markdown === 'string';
    const lookingUp = lookups.has(current?.key);
    const copyRequired = requiresCopy(draft);
    const needsColorSupport = available && current && recordingColor(current) && !recordingEmotionColor;
    showDraftChoices(draft);
    const hasDraftChoices = draftChoices && !draftChoices.hidden;
    panel.hidden = !current || (!available && !hasMemo && !lookingUp && !draft?.error && !draft?.lookupError && !hasDraftChoices);
    source.textContent = current?.name ?? '';
    useLibrary.hidden = !librarySelection || librarySelection.key === current?.key ||
      (!available && !linkedMemoQuery(librarySelection));
    const updatedWhileEditing = updatedSource(librarySelection) && dirtyDraft(draft);
    useLibrary.disabled = updatedSource(librarySelection) && Boolean(keepCurrentDraft());
    generate.hidden = !available || !current || hasMemo;
    generate.disabled = lookingUp || Boolean(pending) || draining || Boolean(needsColorSupport);
    result.hidden = !hasMemo;
    const value = draft?.markdown ?? '';
    if (editor.value !== value) editor.value = value;
    save.disabled = !value.trim();
    archive.hidden = !libraryAvailable || !hasMemo || copyRequired;
    archive.disabled = copyRequired || !value.trim() || draft?.saving || draft?.saved === value;
    saveCopy.hidden = !libraryAvailable || !hasMemo || !copyRequired;
    saveCopy.disabled = !value.trim() || draft?.saving || !copyRequired;
    if (discard) {
      discard.hidden = !dirtyDraft(draft);
      discard.disabled = Boolean(draft?.saving);
    }
    library.hidden = !libraryAvailable || !draft?.id;
    let localStatus;
    if (dirtyDraft(draft)) {
      if (draft.recovered && !draft.manuallyEdited && draft.locallySaved) localStatus = '已恢复本机草稿。';
      else if (draft.persistenceAttempted) {
        localStatus = draft.locallySaved ? '草稿已保存在此浏览器。' : '无法在此浏览器保存草稿，可下载 Markdown。';
      }
    }
    const message = lookingUp ? '正在查找已保存的纪要…' : current && pending
      ? pending.key === current.key ? '正在生成离线纪要…' : '正在处理另一段录音…'
      : draft?.saving ? '正在保存到本机纪要…'
        : draft?.error ?? draft?.lookupError ?? draft?.conflict ?? (needsColorSupport ? '本机纪要服务需要新版接口才能保留这段录音的情绪色。'
          : copyRequired ? '当前纪要缺少版本，请另存为副本或下载 Markdown。'
          : localStatus ?? (updatedWhileEditing ? '录音的情绪信息已更新。请先保存当前草稿，再切换到更新后的录音信息。'
            : draft?.saved === value ? '已保存到本机纪要。' : ''));
    if (status.textContent !== message) status.textContent = message;
    status.hidden = !message;
    const dirty = Array.from(drafts.values()).some((entry) => dirtyDraft(entry) && !entry.locallySaved);
    if (dirty) window.addEventListener('beforeunload', warnBeforeLeave);
    else window.removeEventListener('beforeunload', warnBeforeLeave);
    if (autoControl) {
      autoControl.hidden = !available || !recordingMemos;
      autoStatus.hidden = autoControl.hidden || !autoMessage;
      if (autoStatus.textContent !== autoMessage) autoStatus.textContent = autoMessage;
    }
  }

  function setRecording(clip, { ifEmpty = false } = {}) {
    const updated = updatedSource(clip);
    if (current && ((ifEmpty && !updated) || (updated && keepCurrentDraft()))) return;
    const changed = current?.key !== clip?.key;
    current = clip;
    if (clip && changed) {
      if (!dirtyDraft(drafts.get(clip.key))) recoverDraft(clip);
      readLinkedMemo(clip);
      if (localMemoPage && (!available || !libraryAvailable)) void readCapabilities();
    }
    render();
  }

  useLibrary.addEventListener('click', () => {
    if (!useLibrary.hidden && !useLibrary.disabled) setRecording(librarySelection);
  });

  if (localMemoPage) {
    try {
      if (autoSwitch && localStorage.getItem(autoPreference) === 'on') {
        autoSwitch.checked = true;
        readAutomaticJobs();
      }
    } catch { /* Use an in-memory queue if local preferences are unavailable. */ }
    void readCapabilities().then(() => drainAutomaticMemos());
    window.addEventListener('storage', syncAutomaticJobs);
    window.addEventListener('storage', (event) => {
      if (event.key && !event.key.startsWith(draftPrefix)) return;
      for (const draft of drafts.values()) {
        if (draft.record && (event.key === null || event.key === draft.record.key) && event.newValue !== draft.record.value) {
          draft.locallySaved = false;
        }
      }
      render();
    });
    window.addEventListener('online', resumeMemoService);
    window.addEventListener('focus', resumeMemoService);
  }

  function readCapabilities() {
    capabilityRequest ??= fetch('/api/memo', {
      cache: 'no-store', redirect: 'error', signal: AbortSignal.timeout(memoReadTimeoutMs),
    }).then(async (response) => {
      if (response.ok) {
        const capabilities = await response.json();
        available = capabilities.available === true;
        libraryAvailable = capabilities.library === true;
        recordingMemos = libraryAvailable && capabilities.recording_memos === true;
        recordingEmotionColor = capabilities.recording_emotion_color === true;
        atomicRecordingMemos = recordingMemos && capabilities.atomic_recording_memos === true;
        if (current) readLinkedMemo(current);
        render();
      }
    }).catch(() => { /* The standalone BLE page can run without the memo service. */ }).finally(() => {
      capabilityRequest = undefined;
    });
    return capabilityRequest;
  }

  function resumeMemoService() {
    if (current && (!available || !libraryAvailable)) {
      void readCapabilities().then(retryAutomaticMemos);
      return;
    }
    if (current && drafts.get(current.key)?.lookupError) readLinkedMemo(current);
    retryAutomaticMemos();
  }

  function addRecordingMood(query, clip) {
    const emotion = recordingEmotion(clip);
    const color = recordingColor(clip);
    if (emotion !== null) query.set('emotion', String(emotion));
    if (color) query.set('emotion_color', color);
    return query;
  }

  function linkedMemoQuery(clip) {
    if (!recordingMemos || (recordingColor(clip) && !recordingEmotionColor) ||
        typeof clip.digest !== 'string' || !/^[0-9a-f]{64}$/.test(clip.digest)) return;
    return addRecordingMood(new URLSearchParams({ sha256: clip.digest }), clip);
  }

  function validStoredMemo(memo) {
    return typeof memo?.id === 'string' && memo.id && typeof memo.markdown === 'string' && memo.markdown.trim();
  }

  function savedVersion(memo) {
    return typeof memo.updated_at === 'string' &&
      /^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}\.\d{6}\+00:00$/.test(memo.updated_at) ? memo.updated_at : undefined;
  }

  function savedDraft(memo, linked = true) {
    return {
      id: memo.id, title: memo.title, source: memo.source, emotion: memo.emotion, emotionColor: memo.emotion_color,
      markdown: memo.markdown, saved: memo.markdown, updatedAt: savedVersion(memo), linked,
    };
  }

  async function findMemo(path) {
    const response = await fetch(path, {
      cache: 'no-store', redirect: 'error', signal: AbortSignal.timeout(memoReadTimeoutMs),
    });
    if (response.status === 404) return;
    const data = await response.json().catch(() => null);
    if (!response.ok || !validStoredMemo(data?.memo)) throw new Error(data?.error || '无法读取已保存的纪要。');
    return data.memo;
  }

  function findLinkedMemo(query) {
    return findMemo(`/api/memos/by-recording?${query}`);
  }

  function readLinkedMemo(clip) {
    const query = linkedMemoQuery(clip);
    const key = clip.key;
    const draft = drafts.get(key);
    const unlinked = Boolean(libraryAvailable && draft?.id && !draft.linked);
    const mayReplace = () => draft?.markdown === undefined ||
      ((draft.linked || unlinked) && !draft.saving && !draft.conflict && draft.markdown === draft.saved);
    const recoveredEdit = draft?.recovered && dirtyDraft(draft);
    if ((!query && !unlinked) || lookups.has(key) || pending?.key === key || (!recoveredEdit && !mayReplace())) return;
    const lookup = {};
    lookups.set(key, lookup);
    const currentLookup = () => lookups.get(key) === lookup && drafts.get(key) === draft;
    const request = unlinked ? findMemo(`/api/memos/${encodeURIComponent(draft.id)}`) : findLinkedMemo(query);
    void request.then((memo) => {
      if (!currentLookup()) return;
      if (draft) delete draft.lookupError;
      if (recoveredEdit && dirtyDraft(draft)) {
        if (memo?.markdown === draft.markdown && !draft.saving) {
          forgetRecord(draft.record);
          const storageKey = draftKey(clip);
          if (storageKey) rememberDraft(storageKey);
          drafts.set(key, savedDraft(memo, !unlinked));
          return;
        }
        const changed = draft.id ? memo?.id !== draft.id || savedVersion(memo) !== draft.updatedAt : Boolean(memo);
        if (changed) draft.conflict = '纪要库已有更新。当前草稿可以另存为副本或下载 Markdown。';
      } else if (mayReplace()) {
        if (memo) drafts.set(key, savedDraft(memo, !unlinked));
        else if (draft?.markdown === undefined) drafts.delete(key);
      }
    }, (error) => {
      if (!currentLookup() || (!recoveredEdit && !mayReplace())) return;
      const lookupError = `查找纪要失败。${error.message}`;
      if (draft) draft.lookupError = lookupError;
      else drafts.set(key, { lookupError });
    }).finally(() => {
      if (lookups.get(key) === lookup) lookups.delete(key);
      render();
    });
  }

  async function archiveDraft(clip, draft, copy = false) {
    const markdown = draft.markdown;
    if (!libraryAvailable || !markdown.trim() || draft.saving || copy !== requiresCopy(draft) ||
        (!copy && draft.saved === markdown)) return;
    const id = copy ? undefined : draft.id;
    const headers = { 'Content-Type': 'application/json' };
    if (id) headers['If-Match'] = `"${draft.updatedAt}"`;
    const clipTitle = Array.from(clip.name.replace(/\.(?:opus|ogg)$/i, '').trim());
    const title = copy ? `${clipTitle.slice(0, 196).join('')}（副本）`
      : (draft.title ?? clipTitle.slice(0, 200).join(''));
    const linkedCreate = !copy && !id && linkedMemoQuery(clip);
    const hasSavedMood = Boolean(draft.id) && draft.emotion !== undefined;
    lookups.delete(clip.key);
    draft.saving = true;
    draft.error = undefined;
    let savedMemo;
    render();
    try {
      const response = await fetch(id ? `/api/memos/${encodeURIComponent(id)}` : '/api/memos', {
        method: id ? 'PUT' : 'POST',
        headers,
        body: JSON.stringify({
          title,
          source: id && draft.source !== undefined ? draft.source : clip.name,
          emotion: hasSavedMood ? draft.emotion : recordingEmotion(clip),
          emotion_color: hasSavedMood ? draft.emotionColor ?? undefined : recordingColor(clip),
          markdown,
          recording_sha256: linkedCreate ? clip.digest : undefined,
        }),
        redirect: 'error',
      });
      if (id && (response.status === 412 || response.status === 428)) {
        draft.conflict = response.status === 412
          ? '纪要库已有更新。当前草稿可以另存为副本或下载 Markdown。'
          : '当前纪要版本无法用于保存。请另存为副本或下载 Markdown。';
        return;
      }
      const data = await response.json().catch(() => null);
      const memo = data?.memo;
      if (!response.ok || typeof memo?.id !== 'string' || !memo.id || (id && memo.id !== id)) {
        throw new Error(data?.error || '本机纪要服务未确认保存。');
      }
      if (linkedCreate && response.status === 200) {
        if (!validStoredMemo(memo)) throw new Error('本机纪要服务未返回已有纪要。');
        savedMemo = memo;
        const edited = markdown !== draft.generated || draft.markdown !== draft.generated;
        if (edited && draft.markdown !== memo.markdown) {
          draft.id = memo.id;
          draft.conflict = '这段录音已有纪要。当前修改可以另存为副本或下载 Markdown。';
        } else {
          drafts.set(clip.key, savedDraft(memo));
        }
        return;
      }
      draft.id = memo.id;
      draft.title = memo.title ?? title;
      draft.source = memo.source;
      draft.emotion = memo.emotion;
      draft.emotionColor = memo.emotion_color;
      draft.updatedAt = savedVersion(memo);
      draft.saved = markdown;
      draft.conflict = undefined;
      if (!id) draft.linked = Boolean(linkedCreate);
      savedMemo = memo;
    } catch (error) {
      draft.error = `保存失败。${error.message}`;
    } finally {
      draft.saving = false;
      if (draft.record || draft.manuallyEdited) {
        if (drafts.get(clip.key) === draft) storeDraft(clip, draft);
        else if (savedMemo) forgetRecord(draft.record);
      }
      render();
      if (savedMemo) onSaved(savedMemo);
    }
  }

  async function generateMemo(clip, { mayGenerate } = {}) {
    const query = addRecordingMood(new URLSearchParams({ name: clip.name }), clip);
    pending = clip;
    render();
    try {
      const linkedQuery = linkedMemoQuery(clip);
      if (linkedQuery) {
        const existing = await findLinkedMemo(linkedQuery);
        if (existing) {
          if (!dirtyDraft(drafts.get(clip.key))) drafts.set(clip.key, savedDraft(existing));
          return;
        }
      }
      if (mayGenerate && !mayGenerate()) return;
      const saveWithRecording = atomicRecordingMemos && Boolean(linkedQuery);
      if (saveWithRecording) query.set('sha256', clip.digest);
      const response = await fetch(`/api/memo?${query}`, {
        method: 'POST', headers: { 'Content-Type': 'audio/ogg' }, body: clip.blob, redirect: 'error',
      });
      const data = await response.json();
      if (!response.ok) {
        if (mayGenerate && response.status === 429) return 'busy';
        throw new Error(data.error || '本机纪要服务未返回结果。');
      }
      if (saveWithRecording) {
        if (!validStoredMemo(data.memo)) throw new Error('本机纪要服务未确认保存。');
        if (!dirtyDraft(drafts.get(clip.key))) drafts.set(clip.key, savedDraft(data.memo));
        onSaved(data.memo);
        return;
      }
      if (typeof data.markdown !== 'string' || !data.markdown.trim()) throw new Error('本机纪要服务未返回结果。');
      if (dirtyDraft(drafts.get(clip.key))) return;
      const draft = { markdown: data.markdown, generated: data.markdown };
      drafts.set(clip.key, draft);
      await archiveDraft(clip, draft);
    } catch (error) {
      if (!dirtyDraft(drafts.get(clip.key))) drafts.set(clip.key, { error: `生成失败。${error.message}` });
    } finally {
      pending = undefined;
      render();
    }
  }

  function validJob({ deviceId, id, digest }) {
    return typeof deviceId === 'string' && deviceId && Number.isInteger(id) && id > 0 && /^[0-9a-f]{64}$/.test(digest);
  }

  function queueAutomaticJob(key, job) {
    autoJobs.delete(key);
    autoJobs.set(key, job);
  }

  function readAutomaticJobs() {
    const found = new Set();
    for (let i = 0; i < localStorage.length; i += 1) {
      const key = localStorage.key(i);
      if (!key?.startsWith(autoJobPrefix)) continue;
      try {
        const [deviceId, id, digest] = JSON.parse(key.slice(autoJobPrefix.length));
        if (!validJob({ deviceId, id, digest })) continue;
        const marker = localStorage.getItem(key);
        if (marker == null) continue;
        found.add(key);
        if (autoJobs.get(key)?.marker !== marker) {
          queueAutomaticJob(key, { deviceId, id, digest, marker, persisted: true });
        }
      } catch { /* An invalid reference cannot select a local recording. */ }
    }
    for (const [key, job] of autoJobs) {
      if (job.persisted && !found.has(key) && localStorage.getItem(key) == null) autoJobs.delete(key);
    }
  }

  function canProcessJob(key, job) {
    if (!autoSwitch.checked || autoJobs.get(key) !== job) return false;
    if (!job.persisted) return true;
    try {
      return localStorage.getItem(autoPreference) === 'on' && localStorage.getItem(key) === job.marker;
    } catch { return true; }
  }

  function removeAutomaticJob(key) {
    autoJobs.delete(key);
    try { localStorage.removeItem(key); } catch { /* The recording itself is kept in the archive. */ }
  }

  function recordingArchived(recording) {
    const { deviceId, id, digest } = recording;
    if (!localMemoPage || !autoSwitch?.checked || !validJob({ deviceId, id, digest })) return;
    const clip = createRecordingClip({ ...recording, ...recording.file });
    const key = autoJobPrefix + clip.archiveKey;
    if (autoJobs.get(key)?.marker !== clip.key) {
      const job = { deviceId, id, digest, marker: clip.key, persisted: false };
      queueAutomaticJob(key, job);
      try {
        localStorage.setItem(key, job.marker);
        job.persisted = true;
      } catch { /* Continue in this page session. */ }
    }
    void drainAutomaticMemos();
  }

  async function processAutomaticMemo({ deviceId, id, digest }, mayGenerate) {
    const entry = await globalThis.zhihuAudioArchive.audioArchive.get(deviceId, id, digest);
    if (!mayGenerate()) return;
    if (!entry) return 'missing';
    if (!entry.blob) throw new Error('无法读取本机录音。');
    const clip = createRecordingClip(entry);
    const query = linkedMemoQuery(clip);
    if (!query) throw new Error('本机纪要服务需要更新才能保留录音信息。');
    const existingDraft = drafts.get(clip.key) ?? recoverDraft(clip);
    if (existingDraft?.markdown) {
      const { id, updatedAt, saved } = existingDraft;
      const existing = await findLinkedMemo(query);
      if (!mayGenerate()) return;
      if (drafts.get(clip.key) !== existingDraft || existingDraft.id !== id ||
          existingDraft.updatedAt !== updatedAt || existingDraft.saved !== saved) return;
      if (existing) {
        const unedited = existingDraft.markdown === (existingDraft.saved ?? existingDraft.generated);
        if (unedited && !existingDraft.saving && !existingDraft.conflict) drafts.set(clip.key, savedDraft(existing));
        autoMessage = `${clip.name} 的纪要已保存到本机。`;
        return 'saved';
      }
      if (existingDraft.saving || existingDraft.markdown !== existingDraft.generated || existingDraft.conflict) return 'manual';
      await archiveDraft(clip, existingDraft);
    } else {
      autoMessage = `正在为 ${clip.name} 生成离线纪要…`;
      render();
      if (await generateMemo(clip, { mayGenerate }) === 'busy') {
        await new Promise((resolve) => setTimeout(resolve, 5000));
        if (!mayGenerate()) return;
        if (await generateMemo(clip, { mayGenerate }) === 'busy') {
          throw new Error('本机正在转写另一段录音。');
        }
      }
    }
    if (!mayGenerate()) return;
    const draft = drafts.get(clip.key);
    if (!draft?.id || draft.saved === undefined) throw new Error(draft?.error || '请从本机录音打开并保存纪要。');
    if (autoSwitch.checked) autoMessage = `${clip.name} 的纪要已保存到本机。`;
    return 'saved';
  }

  function cancelAutomaticRetry() {
    if (retryTimer !== undefined) clearTimeout(retryTimer);
    retryTimer = undefined;
  }

  function retryAutomaticMemos() {
    if (!autoSwitch?.checked) return;
    retryAttempt = 0;
    cancelAutomaticRetry();
    void drainAutomaticMemos();
  }

  function syncAutomaticJobs(event) {
    if (!autoSwitch || (event.key && event.key !== autoPreference && !event.key.startsWith(autoJobPrefix))) return;
    try {
      autoSwitch.checked = localStorage.getItem(autoPreference) === 'on';
      if (autoSwitch.checked) readAutomaticJobs();
    } catch { return; }
    if (autoSwitch.checked) {
      if (event.newValue !== null) void drainAutomaticMemos();
    } else {
      autoJobs.clear();
      cancelAutomaticRetry();
      autoMessage = '';
      render();
    }
  }

  async function drainAutomaticMemos() {
    if (draining || pending || retryTimer !== undefined || !autoSwitch?.checked || !autoJobs.size) return;
    draining = true;
    render();
    let retry = false;
    async function processQueue() {
      if (!available || !recordingMemos) await readCapabilities();
      if (!available || !recordingMemos) {
        retry = true;
        return;
      }
      for (const [key, job] of autoJobs) {
        if (!canProcessJob(key, job)) {
          if (autoJobs.get(key) === job) autoJobs.delete(key);
          continue;
        }
        try {
          const result = await processAutomaticMemo(job, () => canProcessJob(key, job));
          if ((result === 'saved' || result === 'missing') && canProcessJob(key, job)) removeAutomaticJob(key);
          if (result === 'missing') autoMessage = '找不到本机录音，已移除对应待办。';
        } catch (error) {
          retry = true;
          if (autoSwitch.checked) autoMessage = `自动生成暂未完成。${error.message}待办已保留，也可从本机录音重试。`;
        }
        render();
      }
    }
    try {
      const locks = globalThis.navigator?.locks;
      if (locks?.request) await locks.request(autoPreference, processQueue);
      else await processQueue();
    } catch {
      retry = true;
    } finally {
      draining = false;
      if (retry && autoSwitch.checked && autoJobs.size && retryAttempt < retryDelays.length) {
        retryTimer = setTimeout(() => {
          retryTimer = undefined;
          void drainAutomaticMemos();
        }, retryDelays[retryAttempt++]);
      } else if (!retry) retryAttempt = 0;
      render();
    }
  }

  autoSwitch?.addEventListener('change', () => {
    try { localStorage.setItem(autoPreference, autoSwitch.checked ? 'on' : 'off'); } catch { /* Session-only choice. */ }
    if (!autoSwitch.checked) {
      try { readAutomaticJobs(); } catch { /* Also clear jobs that were only kept in this page. */ }
      for (const key of autoJobs.keys()) removeAutomaticJob(key);
      cancelAutomaticRetry();
      autoMessage = '';
      render();
    } else {
      retryAutomaticMemos();
    }
  });

  generate.addEventListener('click', async () => {
    if (generate.hidden || generate.disabled) return;
    await generateMemo(current);
    retryAutomaticMemos();
  });

  editor.addEventListener('input', () => {
    const draft = drafts.get(current?.key);
    if (draft) {
      draft.markdown = editor.value;
      draft.manuallyEdited = true;
      storeDraft(current, draft);
    }
    render();
  });

  draftSelect?.addEventListener('change', () => {
    if (!current || draftSelect.disabled || !draftSelect.value) return;
    const clip = clipForDraft(current, draftSelect.value);
    if (clip) {
      const existing = drafts.get(clip.key);
      if (dirtyDraft(existing) && !existing.locallySaved) {
        current = clip;
      } else if (recoverDraft(clip, draftSelect.value)) {
        current = clip;
        lookups.delete(clip.key);
        readLinkedMemo(clip);
      }
    }
    render();
  });

  discard?.addEventListener('click', () => {
    const clip = current;
    const draft = drafts.get(clip?.key);
    if (!dirtyDraft(draft) || draft.saving || !window.confirm('放弃此浏览器里的未保存修改？')) return;
    if (!forgetRecord(draft.record)) {
      draft.error = '无法从此浏览器移除草稿。请重试。';
      render();
      return;
    }
    const key = draftKey(clip);
    if (key) rememberDraft(key);
    drafts.delete(clip.key);
    lookups.delete(clip.key);
    if (!recoverDraft(clip) && draft.id && typeof draft.saved === 'string') {
      const { id, title, source, emotion, emotionColor, saved, updatedAt, linked } = draft;
      drafts.set(clip.key, { id, title, source, emotion, emotionColor, markdown: saved, saved, updatedAt, linked });
    }
    readLinkedMemo(clip);
    render();
  });

  archive.addEventListener('click', () => {
    const draft = drafts.get(current?.key);
    if (draft) void archiveDraft(current, draft).then(retryAutomaticMemos);
  });

  saveCopy.addEventListener('click', () => {
    const draft = drafts.get(current?.key);
    if (draft) void archiveDraft(current, draft, true);
  });

  save.addEventListener('click', () => {
    if (!current || !editor.value.trim()) return;
    const url = URL.createObjectURL(new Blob([editor.value], { type: 'text/markdown;charset=utf-8' }));
    const link = document.createElement('a');
    link.href = url;
    link.download = current.name.replace(/\.opus$/i, '.md');
    link.click();
    setTimeout(() => URL.revokeObjectURL(url), 30000);
  });

  return {
    createClip: createRecordingClip,
    setRecording,
    recordingArchived,
    clearRecording(key) {
      if (current && current.key === key && !keepCurrentDraft()) setRecording();
    },
    setLibrarySelection(clip) {
      librarySelection = clip;
      render();
    },
  };
}

globalThis.zhihuRecordingMemo = { createRecordingMemo, createRecordingClip };
const recordingMemo = typeof el === 'function' ? createRecordingMemo({ el }) : undefined;
