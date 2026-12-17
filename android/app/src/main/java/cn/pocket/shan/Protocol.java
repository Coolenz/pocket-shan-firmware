package cn.pocket.shan;

import java.io.*;
import java.nio.*;
import java.security.*;
import java.util.*;

/** Wire v1. Keep all fields little-endian, including unsigned IDs. */
final class Protocol {
    static final String[] MOODS = {"焦虑", "开心", "平静", "疲惫"};
    static final int[] COLORS = {0xff5a7ba6, 0xffe8a0b0, 0xffa9cbb0, 0xff9b8ac4};
    static final int[][] PROFILES = {{-600, 700}, {700, 600}, {300, 250}, {-400, 200}};
    static final String[] CATEGORIES = {"治愈", "心理", "搞笑", "美食", "旅行", "知识", "科技", "深夜焦虑", "职场"};
    static final int[] FEEDS = {2, 2, 1, 1, 1, 1, 1, 0, 0};
    static final String[] PHASES = {"待机", "准备", "吸气", "屏息", "呼气", "完成", "放松"};
    static final int MAX_CLIP = 6 * 1024 * 1024;

    static UUID uuid(int id) {
        return UUID.fromString(
                String.format(Locale.ROOT, "a0f11ea0-4c10-47b9-93b3-5f44ad01%04x", id));
    }

    static int u(byte[] v, int i) {
        return v[i] & 255;
    }

    static int u16(byte[] v, int offset) {
        return u(v, offset) | (u(v, offset + 1) << 8);
    }

    static long u32(byte[] v, int offset) {
        return u16(v, offset) | ((long) u16(v, offset + 2) << 16);
    }

    static byte[] bytes(int... a) {
        byte[] b = new byte[a.length];
        for (int i = 0; i < a.length; i++) b[i] = (byte) a[i];
        return b;
    }

    static byte[] command(int op) {
        return bytes(1, op);
    }

    static byte[] mood(int i) {
        return mood(i, COLORS[i]);
    }

    static byte[] mood(int i, int c) {
        int v = PROFILES[i][0], a = PROFILES[i][1];
        return bytes(1, 17, i, 0, v, v >> 8, a, a >> 8, c >> 16, c >> 8, c);
    }

    static byte[] record(int sec) {
        if (sec < 1 || sec > 60) throw new IllegalArgumentException();
        return bytes(1, 9, sec, 0);
    }

    static byte[] query(int op, long id, int... arg) {
        ByteBuffer b = ByteBuffer.allocate(5 + arg.length * 4).order(ByteOrder.LITTLE_ENDIAN);
        b.put((byte) op).putInt((int) id);
        for (int n : arg) b.putInt(n);
        return b.array();
    }

    static final class State {
        int phase, emotion = 2, brightness = 65, remaining, flags;
        long count;
        int rgb = COLORS[2];

        boolean recording() {
            return (flags & 32) != 0;
        }

        boolean mock() {
            return (flags & 4) != 0;
        }

        static State decode(byte[] b) {
            if ((b.length != 17 && b.length != 20)
                    || u(b, 0) != 1
                    || u(b, 1) >= PHASES.length
                    || u(b, 2) > 3) return null;
            State s = new State();
            int off = b.length == 20 ? 3 : 0;
            s.phase = u(b, 1);
            s.emotion = u(b, 2);
            s.count = off == 0 ? u(b, 3) : u32(b, 3);
            s.brightness = u(b, 5 + off);
            s.flags = u(b, 10 + off);
            s.remaining = u16(b, 15 + off);
            s.rgb = 0xff000000 | (u(b, 7 + off) << 16) | (u(b, 8 + off) << 8) | u(b, 9 + off);
            return s;
        }
    }

    static final class Status {
        boolean ready, busy, recording, stopping, usb;
        int count, limit, mode;
        long latest, error;

        static Status decode(byte[] b) {
            if (b.length != 20 || u(b, 0) != 1) return null;
            int f = u(b, 1);
            Status s = new Status();
            s.ready = (f & 1) != 0;
            s.recording = (f & 2) != 0;
            s.stopping = (f & 4) != 0;
            s.usb = (f & 128) != 0;
            s.busy = !s.ready || s.recording || s.stopping || s.usb;
            s.mode = ((f >> 3) & 3) | ((f >> 4) & 4);
            s.count = u16(b, 2);
            s.latest = u32(b, 8);
            s.error = u32(b, 12);
            s.limit = s.mode == 0 && !s.busy ? (int) Math.min(60, u32(b, 4) / 4400) : 0;
            return s;
        }
    }

    static String hex(byte[] data) {
        StringBuilder sb = new StringBuilder();
        for (byte b : data) sb.append(String.format(Locale.ROOT, "%02x", b & 255));
        return sb.toString();
    }

    static String digest(File f) throws Exception {
        MessageDigest md = MessageDigest.getInstance("SHA-256");
        try (InputStream in = new FileInputStream(f)) {
            byte[] buf = new byte[8192];
            int n;
            while ((n = in.read(buf)) != -1) md.update(buf, 0, n);
        }
        return hex(md.digest());
    }

    private static final int[] TABLE = new int[256];

    static {
        for (int i = 0; i < 256; i++) {
            int c = i << 24;
            for (int j = 0; j < 8; j++) c = (c << 1) ^ ((c < 0) ? 0x04c11db7 : 0);
            TABLE[i] = c;
        }
    }

    static void validateOgg(byte[] b) throws IOException {
        int n = 0, p = 0;
        long serial = 0;
        while (p < b.length) {
            if (b.length - p < 27 || u32(b, p) != 0x5367674fL || b[p + 4] != 0)
                throw new IOException("录音页头不完整");
            int data = p + 27 + u(b, p + 26), end = data;
            if (data > b.length) throw new IOException("录音页不完整");
            for (int i = p + 27; i < data; i++) end += u(b, i);
            if (end > b.length) throw new IOException("录音长度错误");
            if (n == 0) {
                serial = u32(b, p + 14);
                if (end - data < 19
                        || !new String(b, data, 8, java.nio.charset.StandardCharsets.US_ASCII)
                                .equals("OpusHead")) throw new IOException("缺少 Opus 文件头");
            }
            if (serial != u32(b, p + 14)
                    || u32(b, p + 18) != n
                    || ((u(b, p + 5) & 2) != 0) != (n == 0)
                    || ((u(b, p + 5) & 4) != 0 && end != b.length))
                throw new IOException("录音页次序有误");
            int crc = 0;
            for (int i = p; i < end; i++)
                crc = (crc << 8) ^ TABLE[(crc >>> 24) ^ (i >= p + 22 && i < p + 26 ? 0 : u(b, i))];
            if ((int) u32(b, p + 22) != crc) throw new IOException("录音校验失败");
            p = end;
            n++;
        }
        // Some earlier firmware omits EOS. The trusted length and SHA-256 come from query 7.
        if (n < 3) throw new IOException("缺少录音内容");
    }
}
