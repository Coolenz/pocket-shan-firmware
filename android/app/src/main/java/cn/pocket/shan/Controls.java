package cn.pocket.shan;

/** Only board reports change the live mode. A successful GATT write is not an acknowledgement. */
final class Controls {
    static final long DOUBLE_MS = 1000;
    private static final long DEBOUNCE_MS = 400;

    enum Mode {
        IDLE,
        GUIDE,
        RECORDING,
        SAVING,
        USB
    }

    enum Action {
        NONE(""),
        WAIT(""),
        START_GUIDE("正在开始练习"),
        STOP_GUIDE("正在结束练习"),
        START_RECORD("正在开始录音"),
        STOP_RECORD("正在结束录音"),
        REMIND("正在发送提醒");

        final String label;

        Action(String label) {
            this.label = label;
        }
    }

    // Identity, not the opcode, distinguishes a late callback from a newer request.
    static final class Request {
        final Action action;
        private boolean dispatched;

        Request(Action action) {
            this.action = action;
        }
    }

    private long firstTap = -1, ignoreUntil, interruptedUntil = -1;
    private Mode mode = Mode.IDLE;
    private boolean reminder;
    private Request pending;

    Mode mode() {
        return mode;
    }

    Request pending() {
        return pending;
    }

    void reset() {
        cancelTap();
        pending = null;
        mode = Mode.IDLE;
        reminder = false;
        ignoreUntil = 0;
        interruptedUntil = -1;
    }

    void observe(Protocol.State state, Protocol.Status audio, long now) {
        // 0010 and 0013 may arrive in either order. Keep a save locked until both are idle.
        Mode next;
        if (audio != null && audio.usb) next = Mode.USB;
        else if (audio != null && audio.stopping) next = Mode.SAVING;
        else if (state.recording() || audio != null && audio.recording)
            next = mode == Mode.SAVING ? Mode.SAVING : Mode.RECORDING;
        else next = state.phase == 0 ? Mode.IDLE : Mode.GUIDE;
        boolean reminding = (state.flags & 8) != 0;
        if (next != mode || reminding != reminder) {
            // A second tap belonging to an interrupted double tap must not stop a physical
            // recording.
            if (firstTap >= 0) interruptedUntil = firstTap + DOUBLE_MS;
            cancelTap();
        }
        if (next != mode) {
            if (mode == Mode.RECORDING || mode == Mode.SAVING || guidePending())
                ignoreUntil = now + DEBOUNCE_MS;
            pending = null;
        } else if (reminding && pending != null && pending.action == Action.REMIND) {
            pending = null;
        }
        mode = next;
        reminder = reminding;
    }

    private boolean guidePending() {
        return pending != null
                && (pending.action == Action.START_GUIDE || pending.action == Action.STOP_GUIDE);
    }

    void cancelTap() {
        firstTap = -1;
    }

    boolean waitingForSecondTap() {
        return firstTap >= 0;
    }

    // A file transfer can pause. Only the board's capture state and space limit gate a new clip.
    static boolean canRecord(Protocol.Status status) {
        return status != null && status.ready && !status.busy && status.mode == 0 && status.limit > 0;
    }

    Action tap(long now) {
        if (pending != null || mode == Mode.SAVING || mode == Mode.USB || now <= interruptedUntil)
            return Action.NONE;
        if (mode == Mode.RECORDING) return Action.STOP_RECORD;
        if (now < ignoreUntil) return Action.NONE;
        if (mode == Mode.GUIDE) return Action.STOP_GUIDE;
        if (firstTap >= 0 && now - firstTap <= DOUBLE_MS) {
            cancelTap();
            return Action.START_RECORD;
        }
        firstTap = now;
        return Action.WAIT;
    }

    Action single(long now) {
        if (firstTap < 0 || now - firstTap < DOUBLE_MS) return Action.NONE;
        cancelTap();
        return Action.START_GUIDE;
    }

    Request begin(Action action, long now) {
        cancelTap();
        if (pending != null) return null;
        boolean allowed =
                switch (action) {
                    case START_GUIDE -> mode == Mode.IDLE && now >= ignoreUntil;
                    case STOP_GUIDE -> mode == Mode.GUIDE && now >= ignoreUntil;
                    case START_RECORD -> mode == Mode.IDLE && now >= ignoreUntil;
                    case STOP_RECORD -> mode == Mode.RECORDING;
                    case REMIND -> mode == Mode.IDLE && !reminder;
                    default -> false;
                };
        if (!allowed) return null;
        pending = new Request(action);
        return pending;
    }

    boolean failed(Request request) {
        if (pending == null || request != pending) return false;
        pending = null;
        return true;
    }

    boolean dispatch(Request request) {
        if (pending == null || pending != request || request.dispatched) return false;
        request.dispatched = true;
        return true;
    }

    // Only consume a fresh 0013 report. Its last_error may precede the latest 0010 by minutes.
    String rejectRecording(Protocol.Status audio) {
        if (pending == null
                || pending.action != Action.START_RECORD
                || audio == null
                || audio.recording
                || audio.stopping) return null;
        String detail;
        if (audio.usb) detail = "USB 录音正在使用麦克风";
        else if (!audio.ready || audio.mode != 0) detail = unavailable(audio);
        else if (!pending.dispatched || audio.error == 0) return null;
        else
            detail =
                    switch ((int) audio.error) {
                        case 0x101 -> "设备内存或录音空间不足";
                        case 0x102, 0x104 -> "录音参数无效";
                        case 0x103 -> "设备正忙，请结束练习或稍后重试";
                        default -> "设备返回错误 0x" + Long.toHexString(audio.error);
                    };
        pending = null;
        return "无法开始录音，" + detail;
    }

    static String unavailable(Protocol.Status audio) {
        if (audio == null) return "等待录音服务";
        return switch (audio.mode) {
            case 1 -> "录音区处于只读恢复模式";
            case 2 -> "录音区仅允许回收空间";
            case 3 -> "录音区正在回收空间";
            case 4 -> "录音编号受保护";
            case 5 -> "录音编号已用尽";
            case 6 -> "固件升级占用录音区";
            case 0 -> audio.ready ? "录音空间不足" : "录音区尚未就绪";
            default -> "录音区暂不可写";
        };
    }

    static int recordLight(long ms) {
        long phase = ms % 2000;
        return 20 + (int) (Math.min(phase, 2000 - phase) * 40 / 1000);
    }
}
