package cn.pocket.shan;

import static cn.pocket.shan.Protocol.*;

import android.content.*;
import android.os.*;

import java.io.*;
import java.nio.file.*;
import java.util.*;
import java.util.concurrent.*;
import java.util.function.Consumer;

/**
 * Acknowledgements are never sent until the phone has the complete, persisted and verified file.
 */
final class Recorder {
    static final int LIVE = 0x17;

    interface Ui {
        void progress(String msg);

        void saved(File file);
    }

    final File dir;
    private final Link link;
    private final Ui ui;
    final SharedPreferences prefs;
    private final Handler main = new Handler(Looper.getMainLooper());
    private final Runnable checkCapture;
    private static final ExecutorService io = Executors.newSingleThreadExecutor();
    Status status;
    private int epoch;
    private boolean busy;
    private boolean retryAck;
    private long current;
    private String device;
    // Keep at most the active clip and its interrupted predecessor across reconnects.
    private LiveAudio live, paused;

    Recorder(Context ctx, Link link, Ui ui) {
        this.link = link;
        this.ui = ui;
        checkCapture = link::refreshStatus;
        dir = new File(ctx.getFilesDir(), "clips");
        dir.mkdirs();
        prefs = ctx.getSharedPreferences("clips", Context.MODE_PRIVATE);
    }

    void reset() {
        main.removeCallbacks(checkCapture);
        epoch++;
        status = null;
        busy = false;
        retryAck = false;
        device = null;
    }

    boolean busy() {
        return busy;
    }

    private void finish(String s) {
        busy = false;
        ui.progress(s);
    }

    private LiveAudio cached(String address, long id) {
        if (live != null && live.matches(address, id)) return live;
        return paused != null && paused.matches(address, id) ? paused : null;
    }

    private void discard(long id) {
        if (live != null && live.matches(device, id)) live = null;
        if (paused != null && paused.matches(device, id)) paused = null;
    }

    // Lost final 0013 notifications must not strand an otherwise complete live recording.
    private void watchCapture() {
        main.removeCallbacks(checkCapture);
        main.postDelayed(checkCapture, 1800);
    }

    private void pause() {
        if (!busy) return;
        epoch++;
        finish("传输已暂停");
    }

    // Receipts are independent of the live and interrupted transfer slots. Never reuse a
    // previous length: receive() re-reads the board fingerprint and verifies the local file.
    private Set<String> receipts() {
        return prefs.getStringSet("ack:" + device, Collections.emptySet());
    }

    private void pendingReceipt(boolean pending) {
        Set<String> ids = new HashSet<>(receipts());
        if (pending) ids.add(Long.toString(current));
        else ids.remove(Long.toString(current));
        prefs.edit().putStringSet("ack:" + device, ids).apply();
    }

    private void resumeReceipt() {
        for (String value : receipts()) {
            long id = Long.parseLong(value);
            if (id <= status.latest) {
                receivePending(id);
                return;
            }
        }
    }

    private void receivePending(long id) {
        receive(id, receipts().contains(Long.toString(id)));
    }

    void onLive(byte[] packet) {
        long id = LiveAudio.packetId(packet);
        if (id == 0 || status != null && status.usb) return;
        String address = link.deviceId();
        if (status != null && id <= status.latest) {
            // The board can publish before the BLE worker has drained its last packets.
            // Merge those only into the active transfer, never reopen an acknowledged file.
            if (busy && current == id) {
                LiveAudio tail = cached(address, id);
                if (tail != null) tail.put((int) u32(packet, 5), packet, LiveAudio.HEADER);
            }
            return;
        }
        if (live == null || !live.matches(address, id)) {
            if (live != null && live.device.equals(address) && id < live.id) return;
            long previous = prefs.getLong("live:" + address, 0);
            if (previous > 0 && previous < id) {
                paused = cached(address, previous);
                prefs.edit().putLong("resume:" + address, previous).apply();
            }
            live = new LiveAudio(address, id);
            // If the process dies mid-recording, recover the published clip on reconnect.
            prefs.edit().putLong("live:" + address, id).apply();
        }
        int before = live.received();
        live.put((int) u32(packet, 5), packet, LiveAudio.HEADER);
        int size = live.received();
        if (before == 0 || before / 1024 != size / 1024) {
            watchCapture();
            ui.progress("录音同步中 · 已接收 " + (size < 1024 ? size + " B" : size / 1024 + " KB"));
        }
    }

    void notifyStatus(Status next) {
        if (next == null) return;
        Status prev = status;
        status = next;
        device = link.deviceId();
        String captureKey = "capture:" + device;
        long baseline = prefs.getLong(captureKey, -1);
        if (next.busy) {
            if ((next.recording || next.stopping) && !next.usb) {
                // A disconnect can occur before even the first compressed packet is ready.
                if (baseline < 0) prefs.edit().putLong(captureKey, next.latest).apply();
                watchCapture();
            }
            pause();
            return;
        }
        main.removeCallbacks(checkCapture);
        if (baseline >= 0) prefs.edit().remove(captureKey).apply();
        if (next.error != 0 && (prev == null || next.error != prev.error))
            ui.progress("设备录音状态 0x" + Long.toHexString(next.error));
        long pending = prefs.getLong("live:" + device, 0);
        if (pending > next.latest && baseline >= 0) {
            // The capture failed before publication. Firmware can reuse this ID.
            discard(pending);
            prefs.edit().remove("live:" + device).apply();
            pending = 0;
        }
        if (next.count > 0) {
            long resume = prefs.getLong("resume:" + device, 0);
            boolean resumed = prev == null || prev.busy || retryAck;
            retryAck = false;
            boolean published = prev != null && next.latest > prev.latest
                    || baseline >= 0 && next.latest > baseline && pending == 0;
            if (published && (!busy || current != next.latest)) {
                // A short capture can finish while listing/downloading, with its start
                // notification lost. Give this publication priority over older requests.
                pause();
                if (pending == 0 && resume > 0 && resume != next.latest)
                    prefs.edit().putLong("live:" + device, next.latest).apply();
                receivePending(next.latest);
            } else if (busy) return;
            else if (pending > 0 && pending <= next.latest && resumed)
                receivePending(pending);
            else if (resume > 0 && resume <= next.latest && resumed) receivePending(resume);
            else if (resumed && !receipts().isEmpty()) resumeReceipt();
            else if (prev == null) ui.progress("设备有 " + next.count + " 条录音，可点选历史录音接收");
        }
    }

    void list(Consumer<List<Long>> done) {
        if (busy || status == null || status.busy) return;
        busy = true;
        current = 0;
        ui.progress("读取设备列表…");
        page(new ArrayList<>(), 0, done, ++epoch);
    }

    private void page(List<Long> ids, long after, Consumer<List<Long>> done, int token) {
        link.exchange(
                query(8, after),
                v -> {
                    if (!busy || epoch != token) return;
                    if (v == null || v.length > 512 || v.length % 8 != 0) {
                        finish("无法读取列表，稍后重试");
                        return;
                    }
                    long last = after;
                    for (int i = 0; i < v.length; i += 8) {
                        long id = u32(v, i);
                        if (id <= last || ids.size() >= 65535) {
                            finish("设备列表有误");
                            return;
                        }
                        ids.add(id);
                        last = id;
                    }
                    if (v.length < 512 || last == 0xffffffffL) {
                        Collections.reverse(ids);
                        finish(ids.isEmpty() ? "设备暂无录音" : "");
                        done.accept(ids);
                    } else page(ids, last, done, token);
                });
    }

    void receive(long id) {
        receive(id, false);
    }

    private void receive(long id, boolean receiptOnly) {
        if (busy || status == null || status.busy || id <= 0) return;
        busy = true;
        current = id;
        if (prefs.getLong("live:" + device, 0) != id)
            prefs.edit().putLong("resume:" + device, id).apply();
        ui.progress("核对第 " + id + " 条录音…");
        final int token = ++epoch;
        link.exchange(
                query(7, id),
                v -> {
                    if (token != epoch) return;
                    if (v == null
                            || v.length != 41
                            || u(v, 0) != 1
                            || u32(v, 1) != id
                            || u32(v, 5) == 0
                            || u32(v, 5) > MAX_CLIP) {
                        finish("无法读取录音指纹，请刷新列表");
                        return;
                    }
                    String hash = hex(Arrays.copyOfRange(v, 9, 41));
                    int length = (int) u32(v, 5);
                    link.exchange(
                            query(6, id),
                            meta -> {
                                if (token != epoch) return;
                                if (meta == null
                                        || (meta.length != 9 && meta.length != 12)
                                        || u32(meta, 4) == 0) {
                                    finish("录音信息不完整");
                                    return;
                                }
                                int seconds =
                                        (int) Math.round(u32(meta, 0) / (double) u32(meta, 4));
                                String key = device + "_" + id + "_" + hash;
                                File part = new File(dir, key + ".part");
                                File file = new File(dir, key + ".ogg");
                                if (receiptOnly && !file.isFile()) {
                                    // Local removal or a changed fingerprint invalidates the
                                    // pending receipt. Do not silently restore the deleted file.
                                    clearTransfer();
                                    finish("未找到原录音副本，未发送回执");
                                    resumeReceipt();
                                    return;
                                }
                                if (!prefs.edit()
                                        .putInt(key + ":emotion", u(meta, 8))
                                        .putInt(key + ":seconds", seconds)
                                        .commit()) {
                                    finish("无法写入录音信息");
                                    return;
                                }
                                if (file.isFile()) verify(token, file, file, length, hash, null);
                                else block(token, part, file, length, hash, cached(device, id), 0);
                            });
                });
    }

    private void block(
            int token, File part, File file, int length, String hash, LiveAudio stream, int from) {
        if (token != epoch) return;
        int offset = stream == null ? (int) part.length() : stream.missingFrom(from);
        if (offset >= length) {
            verify(
                    token,
                    part,
                    file,
                    length,
                    hash,
                    stream == null ? null : stream.snapshot(length));
            return;
        }
        link.exchange(
                query(2, current, offset),
                data -> {
                    if (token != epoch) return;
                    if (data == null
                            || data.length == 0
                            || data.length > 512
                            || offset + data.length > length) {
                        finish("传输暂停，点选原录音继续");
                        return;
                    }
                    if (stream != null) {
                        stream.put(offset, data, 0);
                    } else {
                        try (FileOutputStream out = new FileOutputStream(part, true)) {
                            out.write(data);
                        } catch (IOException ex) {
                            finish("无法写入手机存储");
                            return;
                        }
                    }
                    long count = stream == null ? part.length() : stream.received();
                    long progress = 100L * Math.min(count, length) / length;
                    ui.progress(
                            (stream == null ? "接收" : "补齐")
                                    + "第 "
                                    + current
                                    + " 条录音   "
                                    + progress
                                    + "%");
                    block(token, part, file, length, hash, stream, offset + data.length);
                });
    }

    private void verify(int token, File src, File dst, int length, String hash, byte[] assembled) {
        ui.progress("校验录音…");
        io.execute(
                () -> {
                    try {
                        if (assembled != null) Files.write(src.toPath(), assembled);
                        if (src.length() != length || !digest(src).equals(hash)) {
                            if (!src.equals(dst)) Files.deleteIfExists(src.toPath());
                            if (assembled != null) {
                                // Never ACK an unverified stream. Retry once from stored bytes.
                                main.post(
                                        () -> {
                                            if (token != epoch) return;
                                            discard(current);
                                            ui.progress("同步校验未通过，正在重新接收");
                                            block(token, src, dst, length, hash, null, 0);
                                        });
                                return;
                            }
                            throw new IOException("文件校验失败，未发回执");
                        }
                        validateOgg(Files.readAllBytes(src.toPath()));
                        if (!src.equals(dst)) {
                            try (RandomAccessFile out = new RandomAccessFile(src, "rw")) {
                                out.getFD().sync();
                            }
                            Files.move(src.toPath(), dst.toPath(), StandardCopyOption.ATOMIC_MOVE);
                        }
                        main.post(
                                () -> {
                                    if (token != epoch) return;
                                    boolean retry = receipts().contains(Long.toString(current));
                                    if (!retry) pendingReceipt(true);
                                    if (!retry || !src.equals(dst)) ui.saved(dst);
                                    link.exchange(
                                            query(4, current, length), v -> acknowledged(token, v, retry));
                                });
                    } catch (Exception e) {
                        main.post(
                                () -> {
                                    if (token == epoch) finish("校验或写入失败，未发送回执");
                                });
                    }
                });
    }

    private void acknowledged(int token, byte[] result, boolean retry) {
        if (token != epoch) return;
        if (result == null || result.length != 1 || u(result, 0) != 1) {
            finish("手机已保存，设备回执待重试");
            if (!retry) {
                // The next recording can start just before the first ACK reaches the board.
                retryAck = true;
                watchCapture();
            }
            return;
        }
        boolean streamed = prefs.getLong("live:" + device, 0) == current;
        long resume = prefs.getLong("resume:" + device, 0);
        clearTransfer();
        finish("手机已保存，设备已确认");
        if (streamed && resume > 0 && resume != current && resume <= status.latest) receivePending(resume);
        else resumeReceipt();
    }

    private void clearTransfer() {
        pendingReceipt(false);
        discard(current);
        for (String key : new String[]{"live:" + device, "resume:" + device}) {
            if (prefs.getLong(key, 0) == current) prefs.edit().remove(key).apply();
        }
    }

    List<File> all() {
        File[] a = dir.listFiles((d, n) -> n.endsWith(".ogg"));
        if (a == null) return Collections.emptyList();
        Arrays.sort(a, (x, y) -> Long.compare(y.lastModified(), x.lastModified()));
        return Arrays.asList(a);
    }

    static String key(File f) {
        return f.getName().replace(".ogg", "");
    }
}
