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
    interface Ui {
        void progress(String msg);

        void saved(File file);
    }

    final File dir;
    private final Link link;
    private final Ui ui;
    final SharedPreferences prefs;
    private final Handler main = new Handler(Looper.getMainLooper());
    private static final ExecutorService io = Executors.newSingleThreadExecutor();
    Status status;
    private int epoch;
    private boolean busy;
    private long current;
    private String device;

    Recorder(Context ctx, Link link, Ui ui) {
        this.link = link;
        this.ui = ui;
        dir = new File(ctx.getFilesDir(), "clips");
        dir.mkdirs();
        prefs = ctx.getSharedPreferences("clips", Context.MODE_PRIVATE);
    }

    void reset() {
        epoch++;
        status = null;
        busy = false;
        device = null;
    }

    boolean busy() {
        return busy;
    }

    private void finish(String s) {
        busy = false;
        ui.progress(s);
    }

    void notifyStatus(Status next) {
        if (next == null) return;
        Status prev = status;
        status = next;
        device = link.deviceId();
        if (next.busy) {
            if (busy) {
                epoch++;
                finish("传输已暂停");
            }
            return;
        }
        if (next.error != 0 && (prev == null || next.error != prev.error))
            ui.progress("设备录音状态 0x" + Long.toHexString(next.error));
        if (!busy && next.count > 0) {
            long resume = prefs.getLong("resume:" + device, 0);
            if (prev != null && next.latest > prev.latest) receive(next.latest);
            else if (resume != 0 && (prev == null || prev.busy)) receive(resume);
            else if (prev == null) ui.progress("设备有 " + next.count + " 条录音，可点选历史录音接收");
        }
    }

    void list(Consumer<List<Long>> done) {
        if (busy || status == null || status.busy) return;
        busy = true;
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
        if (busy || status == null || status.busy || id <= 0) return;
        busy = true;
        current = id;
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
                                if (!prefs.edit()
                                        .putInt(key + ":emotion", u(meta, 8))
                                        .putInt(key + ":seconds", seconds)
                                        .commit()) {
                                    finish("无法写入录音信息");
                                    return;
                                }
                                if (file.isFile()) verify(token, file, file, length, hash);
                                else block(token, part, file, length, hash);
                            });
                });
    }

    private void block(int token, File part, File file, int length, String hash) {
        if (token != epoch) return;
        if (part.length() >= length) {
            verify(token, part, file, length, hash);
            return;
        }
        int offset = (int) part.length();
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
                    try (FileOutputStream out = new FileOutputStream(part, true)) {
                        out.write(data);
                    } catch (IOException ex) {
                        finish("无法写入手机存储");
                        return;
                    }
                    int progress = (int) (100L * part.length() / length);
                    ui.progress("接收第 " + current + " 条录音   " + progress + "%");
                    block(token, part, file, length, hash);
                });
    }

    private void verify(int token, File src, File dst, int length, String hash) {
        ui.progress("校验录音…");
        io.execute(
                () -> {
                    try {
                        if (src.length() != length || !digest(src).equals(hash)) {
                            if (!src.equals(dst)) Files.deleteIfExists(src.toPath());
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
                                    ui.saved(dst);
                                    link.exchange(
                                            query(4, current, length),
                                            v -> {
                                                if (token != epoch) return;
                                                if (v != null && v.length == 1 && u(v, 0) == 1) {
                                                    prefs.edit().remove("resume:" + device).apply();
                                                    finish("手机已保存，设备已确认");
                                                } else finish("手机已保存，设备回执待重试");
                                            });
                                });
                    } catch (Exception e) {
                        main.post(
                                () -> {
                                    if (token == epoch) finish("校验或写入失败，未发送回执");
                                });
                    }
                });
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
