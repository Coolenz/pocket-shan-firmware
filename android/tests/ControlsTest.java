package cn.pocket.shan;

import static cn.pocket.shan.Controls.Action.*;
import static cn.pocket.shan.Controls.Mode.*;
import static cn.pocket.shan.DeviceSettings.*;

import java.util.Arrays;

public final class ControlsTest {
    private static int checks;

    private static void check(boolean ok, String message) {
        if (!ok) throw new AssertionError(message);
        checks++;
    }

    private static void gestures() {
        Controls c = new Controls();
        Protocol.State s = new Protocol.State();
        check(c.tap(0) == WAIT && c.single(999) == NONE, "wait one second for second tap");
        check(c.waitingForSecondTap(), "show a recording hint during the tap window");
        check(c.single(1000) == START_GUIDE && c.single(1001) == NONE, "single fires once");
        check(!c.waitingForSecondTap(), "hide the hint when the guide starts");
        check(c.tap(1010) == WAIT && c.tap(2010) == START_RECORD, "inclusive double tap");
        check(c.single(2011) == NONE, "double cancels single");
        c.tap(2100);
        c.cancelTap();
        check(c.single(3100) == NONE, "tab change or pause");
        c.tap(3200);
        c.begin(REMIND, 3250);
        check(c.single(4200) == NONE, "direct button cancels tap");
        s.flags = 8;
        c.observe(s, null, 4220);
        check(c.pending() == null && c.begin(REMIND, 4300) == null, "reminder not restarted");
        s.flags = 0;
        s.phase = 1;
        c.observe(s, null, 4400);
        check(c.tap(4401) == STOP_GUIDE, "single tap stops guide immediately");
        check(c.begin(STOP_GUIDE, 4402) != null && c.tap(4550) == NONE,
                "second tap cannot start recording while stopping a guide");
        s.phase = 2;
        c.observe(s, null, 4650);
        check(c.pending().action == STOP_GUIDE, "phase transition preserves stop");
        check(c.begin(START_RECORD, 4750) == null, "no recording during guide");
    }

    private static void concurrentInputs() {
        Controls c = new Controls();
        Protocol.State s = new Protocol.State();
        Protocol.Status a = new Protocol.Status();
        c.tap(1000);
        s.flags = 32;
        c.observe(s, a, 1100);
        check(c.mode() == RECORDING, "stale audio status cannot mask live recording flag");
        check(
                c.tap(1250) == NONE && c.single(1400) == NONE,
                "physical press cancels phone double tap");
        check(c.tap(2001) == STOP_RECORD, "recording stops immediately on new tap");
        Controls.Request stop = c.begin(STOP_RECORD, 2001);
        check(
                stop != null && c.tap(2030) == NONE && c.begin(STOP_RECORD, 2030) == null,
                "one stop only");
        a.recording = true;
        c.observe(s, a, 2050);
        check(c.pending() == stop, "repeated state is not an acknowledgement");
        a.stopping = true;
        c.observe(s, a, 2100);
        check(c.pending() == null && c.mode() == SAVING && c.tap(2150) == NONE, "saving lock");
        a.recording = a.stopping = false;
        c.observe(s, a, 2200);
        check(c.mode() == SAVING, "wait for stale 0010 to clear");
        s.flags = 0;
        c.observe(s, a, 2250);
        check(c.mode() == IDLE && c.tap(2350) == NONE, "trailing tap after stop ignored");
        check(c.tap(2700) == WAIT, "new gesture after debounce");
        s.phase = 1;
        c.observe(s, a, 2810);
        s.phase = 0;
        c.observe(s, a, 2880);
        check(c.single(3700) == NONE, "interrupted tap remains cancelled after mode returns");
        a.usb = true;
        c.observe(s, a, 3800);
        check(
                c.mode() == USB && c.tap(3900) == NONE && c.begin(START_RECORD, 3900) == null,
                "USB capture protected");
        a.usb = false;
        c.observe(s, a, 4000);
        c.begin(START_RECORD, 4001);
        a.recording = true;
        c.observe(s, a, 4002);
        check(c.pending() == null && c.tap(4100) == STOP_RECORD, "0013 can confirm first");
    }

    private static void delivery() {
        Controls c = new Controls();
        Protocol.State s = new Protocol.State();
        Controls.Request old = c.begin(START_GUIDE, 1);
        check(
                old != null && c.begin(START_GUIDE, 2) == null && c.begin(REMIND, 3) == null,
                "lock while pending");
        c.observe(s, null, 100);
        check(c.pending() == old, "old idle report does not accept guide");
        check(c.failed(old) && c.pending() == null, "timeout releases controls");
        Controls.Request retry = c.begin(START_GUIDE, 3400);
        check(!c.failed(old) && c.pending() == retry, "late callback ignored");
        s.phase = 1;
        c.observe(s, null, 3401);
        check(
                c.pending() == null && c.begin(STOP_GUIDE, 3500) == null,
                "debounce rapid button toggle");
        check(c.begin(STOP_GUIDE, 3900) != null, "stop after debounce");
        c.reset();
        check(c.pending() == null && c.mode() == IDLE, "disconnect resets controls");
        c.tap(4100);
        c.reset();
        check(c.single(5100) == NONE, "no tap replay on reconnect");
        Controls.Request record = c.begin(START_RECORD, 5000);
        s.phase = 2;
        c.observe(s, null, 5100);
        check(
                c.pending() != record && c.mode() == GUIDE,
                "physical guide supersedes queued record");
    }

    private static void rejection() {
        Controls c = new Controls();
        byte[] packet = new byte[20];
        packet[0] = packet[1] = 1;
        packet[5] = 100;
        packet[12] = 3;
        packet[13] = 1;
        Protocol.Status a = Protocol.Status.decode(packet);
        check(Controls.canRecord(a), "ready device can record even with a background transfer");
        a.busy = true;
        check(!Controls.canRecord(a), "block while the board is saving a recording");
        a.busy = false;
        Controls.Request old = c.begin(START_RECORD, 100);
        check(c.rejectRecording(a) == null && c.pending() == old, "old error before dispatch");
        check(c.dispatch(old) && !c.dispatch(old), "dispatch once");
        c.observe(new Protocol.State(), a, 120);
        check(c.pending() == old, "0010 does not reuse a previous error");
        check(c.rejectRecording(a).contains("设备正忙") && c.pending() == null, "busy rejection");
        check(c.rejectRecording(a) == null, "do not repeat an error without a request");
        Controls.Request next = c.begin(START_RECORD, 200);
        check(!c.dispatch(old) && c.dispatch(next), "stale job discarded");
        check(c.rejectRecording(a).contains("设备正忙"), "fresh identical rejection");
        c.dispatch(c.begin(START_RECORD, 300));
        a.error = 0x101;
        check(c.rejectRecording(a).contains("空间不足"), "allocation failure");
        c.dispatch(c.begin(START_RECORD, 400));
        a.usb = true;
        check(c.rejectRecording(a).contains("USB"), "USB takes priority over previous error");
        a.usb = false;
        c.dispatch(c.begin(START_RECORD, 500));
        a.mode = 6;
        check(c.rejectRecording(a).contains("固件升级"), "OTA reservation");
        c.dispatch(c.begin(START_RECORD, 600));
        a.mode = 0;
        a.error = 0;
        check(c.rejectRecording(a) == null && c.pending() != null, "idle is not rejection");
        a.recording = true;
        a.error = 0x103;
        check(c.rejectRecording(a) == null, "recording report wins over stored error");
    }

    private static void settings() {
        DeviceSettings original = defaults(LIGHT);
        DeviceSettings draft = original.change(LOW, 0).change(HIGH, 80).change(HOLD, 0)
                .change(IN, 1).change(OUT, 30).change(NORMAL, 100).change(STANDBY, 0);
        DeviceSettings request = draft.request(0x85ec);
        byte[] write = request.command();
        check(Arrays.equals(write, Protocol.bytes(1, 23, 236, 133, 100, 0, 0, 80, 1, 0, 30)),
                "light settings byte order and inclusive bounds");
        check(original.seconds() == 12 && original.get(LOW) == 20 && original.get(HIGH) == 100,
                "draft leaves confirmed values unchanged");
        check(decode(LIGHT, write) == null, "the GATT write cannot acknowledge itself");
        write[1] = 0;
        DeviceSettings saved = decode(LIGHT, write);
        check(saved.answers(request) && saved.sameValues(draft), "matching device response");
        check(!saved.answers(draft.request(2)), "ignore acknowledgement for a previous token");
        write[1] = 2;
        check(decode(LIGHT, write).error().contains("忙"), "busy response is not a success");
        write[1] = 0;
        for (int[] invalid : new int[][] {{0, 2}, {1, 4}, {4, 101}, {5, 101}, {6, 80},
                    {7, 0}, {8, 0}, {9, 31}, {10, 0}}) {
            byte[] bad = write.clone();
            bad[invalid[0]] = (byte) invalid[1];
            check(decode(LIGHT, bad) == null, "reject malformed field " + invalid[0]);
        }
        check(decode(LIGHT, Arrays.copyOf(write, 10)) == null && decode(PALETTE, write) == null,
                "wrong length or characteristic");
        try {
            draft.request(0);
            throw new AssertionError("zero nonce");
        } catch (IllegalArgumentException expected) { checks++; }
        DeviceSettings palette = defaults(PALETTE).change(2, 0xffabcdef).request(0x85ec);
        byte[] rgb = palette.command();
        check(Arrays.equals(rgb, Protocol.bytes(1, 24, 236, 133, 40, 125, 255, 255, 105, 166,
                171, 205, 239, 161, 92, 255)), "all four RGB triples in mood order");
        rgb[1] = 0;
        DeviceSettings colorReply = decode(PALETTE, rgb);
        check(colorReply.sameValues(palette) && colorReply.answers(palette)
                && !colorReply.answers(request), "independent palette confirmation");
        check(Arrays.equals(Protocol.mood(2, colorReply.get(2)),
                Protocol.bytes(1, 17, 2, 0, 44, 1, 250, 0, 171, 205, 239)),
                "apply stored custom mood with the existing valence and arousal");
        Protocol.State s = new Protocol.State();
        saved.simulate(s, 1000);
        check(s.phase == 1 && s.brightness == 100, "calibration uses normal brightness");
        saved.simulate(s, 2000);
        check(s.phase == 2 && s.brightness == 0, "custom range starts at zero");
        saved.simulate(s, 2250);
        check(s.brightness == 13, "rounded smoothstep at quarter inhale");
        saved.simulate(s, 2500);
        check(s.phase == 2 && s.brightness == 40, "inhale ramps brightness");
        saved.simulate(s, 3000);
        check(s.phase == 4 && s.brightness == 80 && s.remaining == 30000,
                "zero hold and custom peak");
        saved.simulate(s, 33000);
        check(s.phase == 2 && s.brightness == 0 && s.count == 1, "start the next cycle");
        original.simulate(s, 6000);
        check(s.phase == 3 && s.remaining == 2000 && s.brightness == 100,
                "default hold at full brightness");
        original.simulate(s, 6000, saved);
        check(s.phase == 3 && s.remaining == 2000 && s.brightness == 80,
                "level changes take effect without changing an active cycle's timing");
        saved.simulate(s, 10500);
        check(s.phase == 4 && s.brightness == 68, "Q10 half-up rounding on falling edge");
    }

    private static void liveGuide() {
        Guide idle = Guide.decode(Protocol.bytes(1, 0, 0, 0, 0, 0, 0, 0));
        check(idle != null && idle.mode == Guide.IDLE && idle.rhythm().isEmpty(), "no active guide");
        Guide nose = Guide.decode(Protocol.bytes(1, 1, 6, 0, 8, 0, 90, 0));
        check(nose.title().contains("鼻键") && nose.countdown().contains("1 分 30 秒"),
                "nose countdown during calibration");
        check(nose.rhythm().contains("吸气 6 秒") && !nose.rhythm().contains("保持")
                && nose.rhythm().contains("呼气 8 秒"), "reconnected guide has its own rhythm");
        check(Guide.decode(Protocol.bytes(1, 1, 6, 0, 8, 0, 1, 0)).remaining == 1,
                "final nose countdown second");
        Guide three = Guide.decode(Protocol.bytes(1, 3, 4, 4, 4, 4, 0, 0));
        check(three.title().contains("三轮") && three.rhythm().contains("放松 4 秒"),
                "three rounds include the post-exhale rest");
        Guide phone = Guide.decode(Protocol.bytes(1, 2, 1, 30, 30, 0, 0, 0));
        check(phone.title().contains("持续") && phone.countdown().isEmpty()
                && phone.rhythm().contains("保持 30 秒"), "phone guide has no nose timer");
        for (byte[] b : new byte[][] {null, new byte[7], Protocol.bytes(2, 1, 4, 0, 6, 0, 90, 0),
                    Protocol.bytes(1, 4, 4, 0, 6, 0, 0, 0), Protocol.bytes(1, 1, 4, 0, 6, 0, 0, 0),
                    Protocol.bytes(1, 1, 4, 0, 6, 0, 91, 0), Protocol.bytes(1, 1, 4, 0, 6, 0, 1, 1),
                    Protocol.bytes(1, 0, 4, 0, 0, 0, 0, 0), Protocol.bytes(1, 2, 0, 2, 6, 0, 0, 0),
                    Protocol.bytes(1, 2, 4, 2, 6, 0, 30, 0), Protocol.bytes(1, 3, 4, 2, 6, 31, 0, 0)})
            check(Guide.decode(b) == null, "ignore malformed active guide");
    }

    private static void settingSessions() {
        DeviceSettings base = defaults(LIGHT);
        Editor e = new Editor(LIGHT);
        e.reset("A", false);
        check(!e.editable(), "do not submit defaults while waiting for the board");
        e.receive(null);
        check(e.failed && !e.editable(), "malformed initial report offers retry");
        e.receive(base);
        check(e.editable() && !e.dirty(), "confirmed baseline");
        e.draft = base.change(NORMAL, 73);
        DeviceSettings request = e.pending = e.draft.request(19);
        check(!e.receive(base.request(18)) && e.pending == request && !e.editable(),
                "stale acknowledgement cannot finish current write");
        byte[] busy = base.request(19).command();
        busy[1] = 2;
        check(!e.receive(decode(LIGHT, busy)) && e.pending == null && e.dirty()
                && e.draft.get(NORMAL) == 73 && e.message.contains("忙"), "rejected edit retained");
        e.pending = e.draft.request(20);
        e.reset(null, false);
        check(!e.receive(request) && !e.ready && e.pending == null, "a disconnect cancels a write");
        e.reset("A", false);
        e.receive(base);
        check(e.dirty() && e.draft.get(NORMAL) == 73 && e.pending == null,
                "same board recovers an unsaved edit without resubmitting");
        DeviceSettings next = e.pending = e.draft.request(21);
        check(e.receive(next) && !e.dirty() && e.saved.get(NORMAL) == 73,
                "readback confirms an exact write");
        e.draft = e.saved.change(NORMAL, 33);
        e.reset(null, false);
        e.reset("B", false);
        e.receive(next);
        check(!e.dirty() && e.draft.get(NORMAL) == 73, "different board cannot inherit a draft");
        e.draft = e.saved.change(NORMAL, 12);
        e.reset(null, false);
        e.reset("B", false);
        e.receive(base);
        check(!e.dirty() && e.draft.sameValues(base), "new settings supersede stale draft");
        e.draft = e.saved.change(NORMAL, 18);
        e.reset(null, false);
        e.reset("B", false);
        e.receive(base.change(NORMAL, 18));
        check(!e.dirty() && e.draft.get(NORMAL) == 18, "disconnected after write already committed");
        e.reset(null, true);
        e.draft = base.change(NORMAL, 45);
        e.reset("B", false);
        e.receive(base);
        check(!e.dirty() && e.draft.sameValues(base), "demo cannot overwrite a device");
    }

    public static void main(String[] args) {
        settings();
        liveGuide();
        settingSessions();
        gestures();
        concurrentInputs();
        delivery();
        rejection();
        check(
                Controls.recordLight(0) == 20 && Controls.recordLight(1000) == 60,
                "white lamp range");
        check(
                Controls.recordLight(500) == 40
                        && Controls.recordLight(1500) == 40
                        && Controls.recordLight(2000) == 20,
                "two-second triangle");
        System.out.println("Controls: " + checks + " passed");
    }
}
