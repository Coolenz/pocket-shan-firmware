package cn.pocket.shan;

import static cn.pocket.shan.Protocol.*;

import java.util.Arrays;

/** Snapshots of one V12 preference characteristic. Commands and reports fit an ATT MTU of 23. */
final class DeviceSettings {
    static final int LIGHT = 0x18, PALETTE = 0x19, ACTIVE_GUIDE = 0x1a;
    static final int NORMAL = 0, STANDBY = 1, LOW = 2, HIGH = 3, IN = 4, HOLD = 5, OUT = 6;
    final int id, token, result;
    private final int[] values;

    private DeviceSettings(int id, int token, int result, int[] values) {
        this.id = id;
        this.token = token;
        this.result = result;
        this.values = values;
    }

    /** 001A reports the active cycle, independently of the saved defaults for the next one. */
    static final class Guide {
        static final int IDLE = 0, NOSE = 1, CONTINUOUS = 2, THREE_ROUNDS = 3;
        final int mode, remaining;
        private final int in, hold, out, rest;

        private Guide(byte[] b) {
            mode = u(b, 1);
            in = u(b, 2);
            hold = u(b, 3);
            out = u(b, 4);
            rest = u(b, 5);
            remaining = u16(b, 6);
        }

        static Guide decode(byte[] b) {
            if (b == null || b.length != 8 || u(b, 0) != 1 || u(b, 1) > THREE_ROUNDS) return null;
            Guide g = new Guide(b);
            if (g.mode == IDLE) return g.in + g.hold + g.out + g.rest + g.remaining == 0 ? g : null;
            if (g.in < 1 || g.in > 30 || g.hold > 30 || g.out < 1 || g.out > 30 || g.rest > 30
                    || (g.mode == NOSE ? g.remaining < 1 || g.remaining > 90 : g.remaining != 0)) return null;
            return g;
        }

        String title() {
            return switch (mode) {
                case NOSE -> "鼻键练习";
                case CONTINUOUS -> "持续练习";
                case THREE_ROUNDS -> "三轮练习";
                default -> "呼吸练习";
            };
        }

        String countdown() {
            return mode == NOSE ? "剩余 " + remaining / 60 + " 分 " + remaining % 60 + " 秒" : "";
        }

        String rhythm() {
            return mode == IDLE ? "" : DeviceSettings.rhythm(in, hold, out, rest);
        }
    }

    /** Keep an interrupted edit only for its original device and matching baseline. */
    static final class Editor {
        final int id;
        DeviceSettings saved, draft, pending;
        boolean ready, failed, retrying;
        String message;
        private String device, interruptedDevice;
        private DeviceSettings baseline, interrupted;

        Editor(int id) {
            this.id = id;
            reset(null, false);
        }

        void reset(String next, boolean demo) {
            if (device != null && ready && dirty()) {
                interruptedDevice = device;
                baseline = saved;
                interrupted = draft;
            }
            if (next != null && !next.equals(interruptedDevice)) interrupted = null;
            device = next;
            saved = draft = defaults(id);
            pending = null;
            ready = demo;
            retrying = failed = false;
            message = "";
        }

        boolean dirty() {
            return !saved.sameValues(draft);
        }

        boolean editable() {
            return ready && pending == null && !failed && !retrying;
        }

        // Return true only for a verified write acknowledgement in this session.
        boolean receive(DeviceSettings report) {
            if (device == null) return false;
            retrying = false;
            if (report == null || id != report.id) {
                if (pending == null) failed = true;
                return false;
            }
            if (pending != null && !report.answers(pending)) return false;
            boolean first = !ready, keep = dirty();
            if (failed) message = "";
            failed = false;
            ready = true;
            saved = report;
            if (pending != null) {
                boolean success = report.result == 0 && report.sameValues(pending);
                pending = null;
                message = success ? "已保存到小山" : report.error();
                if (success) draft = report;
                return success;
            }
            if (first && interrupted != null) {
                if (report.sameValues(interrupted)) {
                    draft = report;
                    message = "已确认小山上的设置";
                } else if (report.sameValues(baseline)) {
                    draft = interrupted;
                    message = "已恢复断线前的调整，请确认后保存";
                } else {
                    draft = report;
                    message = "断线期间设备设置有变化，已读取最新值";
                }
                interrupted = null;
            } else if (!keep || report.sameValues(draft)) {
                draft = report;
                message = keep ? "已确认小山上的设置" : "";
            }
            return false;
        }
    }

    static DeviceSettings defaults(int id) {
        return switch (id) {
            case LIGHT -> new DeviceSettings(id, 0, 0, new int[] {20, 5, 20, 100, 4, 2, 6});
            case PALETTE -> new DeviceSettings(id, 0, 0,
                    new int[] {0xff287dff, 0xffff69a6, 0xff42d879, 0xffa15cff});
            default -> throw new IllegalArgumentException();
        };
    }

    int get(int index) {
        return values[index];
    }

    private boolean valid() {
        if (id == PALETTE) return true;
        for (int i = 0; i <= HIGH; i++)
            if (values[i] < 0 || values[i] > 100) return false;
        if (values[LOW] >= values[HIGH]) return false;
        for (int i = IN; i <= OUT; i++)
            if (values[i] < (i == HOLD ? 0 : 1) || values[i] > 30) return false;
        return true;
    }

    static DeviceSettings decode(int id, byte[] data) {
        if (data == null || (id != LIGHT && id != PALETTE)
                || data.length != (id == LIGHT ? 11 : 16) || u(data, 0) != 1 || u(data, 1) > 3)
            return null;
        int[] values = new int[id == LIGHT ? 7 : 4];
        for (int i = 0, j = 4; i < values.length; i++) {
            if (id == LIGHT) values[i] = u(data, j++);
            else {
                values[i] = 0xff000000 | u(data, j) << 16 | u(data, j + 1) << 8 | u(data, j + 2);
                j += 3;
            }
        }
        DeviceSettings s = new DeviceSettings(id, u16(data, 2), u(data, 1), values);
        return s.valid() ? s : null;
    }

    DeviceSettings change(int index, int value) {
        int[] copy = values.clone();
        copy[index] = id == PALETTE ? value | 0xff000000 : value;
        DeviceSettings changed = new DeviceSettings(id, 0, 0, copy);
        if (!changed.valid()) throw new IllegalArgumentException();
        return changed;
    }

    DeviceSettings request(int nonce) {
        if (nonce < 1 || nonce > 65535) throw new IllegalArgumentException();
        return new DeviceSettings(id, nonce, 0, values);
    }

    byte[] command() {
        if (token == 0) throw new IllegalStateException();
        byte[] b = new byte[id == LIGHT ? 11 : 16];
        b[0] = 1;
        b[1] = (byte) (id == LIGHT ? 23 : 24);
        b[2] = (byte) token;
        b[3] = (byte) (token >> 8);
        int offset = 4;
        for (int value : values) {
            if (id == PALETTE) {
                b[offset++] = (byte) (value >> 16);
                b[offset++] = (byte) (value >> 8);
            }
            b[offset++] = (byte) value;
        }
        return b;
    }

    boolean answers(DeviceSettings request) {
        return request != null && id == request.id && token != 0 && token == request.token;
    }

    boolean sameValues(DeviceSettings other) {
        return other != null && other.id == id && Arrays.equals(values, other.values);
    }

    String error() {
        return switch (result) {
            case 1 -> "参数超出设备范围，请调整后重试";
            case 2 -> "小山正忙，请稍后再保存";
            case 3 -> "设备存储失败，请重试";
            default -> "设备回传的设置不同，请重新核对";
        };
    }

    int seconds() {
        return values[IN] + values[HOLD] + values[OUT];
    }

    String rhythm() {
        return rhythm(get(IN), get(HOLD), get(OUT), 0);
    }

    private static String rhythm(int in, int hold, int out, int rest) {
        return "吸气 " + in + " 秒    " + (hold == 0 ? "" : "保持 " + hold + " 秒    ")
                + "呼气 " + out + " 秒" + (rest == 0 ? "" : "    放松 " + rest + " 秒");
    }

    private int ramp(int elapsed, int duration, boolean inhale) {
        // Mirror toy.c guide_light, including its fixed-point rounding on the falling edge.
        int t = elapsed * 1024 / duration;
        int weight = (t * t * (3072 - 2 * t)) >> 20;
        int from = get(inhale ? LOW : HIGH), to = get(inhale ? HIGH : LOW);
        return (from * (1024 - weight) + to * weight + 512) / 1024;
    }

    // The first 2 s of calibration are outside the repeating cycle.
    void simulate(State state, long elapsedMs) {
        simulate(state, elapsedMs, this);
    }

    void simulate(State state, long elapsedMs, DeviceSettings levels) {
        long t = elapsedMs - 2000;
        state.count = Math.max(0, t / (seconds() * 1000));
        int cycle = (int) (t % (seconds() * 1000));
        int inhale = get(IN) * 1000, holdEnd = inhale + get(HOLD) * 1000;
        if (t < 0) {
            state.phase = 1;
            state.remaining = (int) -t;
            state.brightness = get(NORMAL);
        } else if (cycle < inhale) {
            state.phase = 2;
            state.remaining = inhale - cycle;
            state.brightness = levels.ramp(cycle, inhale, true);
        } else if (cycle < holdEnd) {
            state.phase = 3;
            state.remaining = holdEnd - cycle;
            state.brightness = levels.get(HIGH);
        } else {
            state.phase = 4;
            state.remaining = seconds() * 1000 - cycle;
            state.brightness = levels.ramp(cycle - holdEnd, get(OUT) * 1000, false);
        }
    }
}
