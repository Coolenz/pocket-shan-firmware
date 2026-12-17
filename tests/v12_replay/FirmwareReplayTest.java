package cn.pocket.shan;

import static cn.pocket.shan.Controls.Action.*;
import static cn.pocket.shan.Controls.Mode.*;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.util.*;

/** Replay the real C app's packets from the simulated board in app_control_native_test.c. */
public final class FirmwareReplayTest {
    record Packet(String id, byte[] data) {}

    static void require(boolean ok, int ms, String message) {
        if (!ok) throw new AssertionError(ms + " ms: " + message);
    }

    static void replay(Map<Integer, List<Packet>> ticks, boolean audioFirst) {
        Controls c = new Controls();
        Protocol.State state = new Protocol.State();
        Protocol.Status audio = null;
        var transitions = new ArrayList<String>();
        boolean checkedLight = false, checkedFailure = false, timed = false, manual = false;
        for (var tick : ticks.entrySet()) {
            int t = tick.getKey();
            if (t == 14300) require(c.tap(14100) == WAIT, t, "first phone tap");
            if (t == 28600 || t == 32100) {
                var request = c.begin(START_RECORD, t - 10);
                require(request != null && c.dispatch(request), t, "start request");
                require(c.begin(START_RECORD, t - 5) == null, t, "duplicate request");
            }
            // BLE notifications can be coalesced or arrive in a different order across channels.
            var packets = new ArrayList<>(tick.getValue());
            packets.sort(Comparator.comparingInt(p -> p.id.equals("0013") == audioFirst ? 0 : 1));
            for (var p : packets) {
                if (p.id.equals("001a")) {
                    var clock = Objects.requireNonNull(DeviceSettings.Guide.decode(p.data));
                    if (t == 10180) timed = clock.mode == 1 && clock.remaining == 90;
                    if (t == 31000) manual = clock.mode == 2 && clock.remaining == 0;
                    continue;
                }
                var before = c.mode();
                require(p.data.length == 20, t, "extended packet length");
                if (p.id.equals("0010")) {
                    state = Objects.requireNonNull(Protocol.State.decode(p.data));
                    if (t >= 14310 && t < 15480) {
                        require(state.rgb == 0xffffffff && state.brightness == Controls.recordLight(t - 14310),
                                t, "white recording light differs from app preview");
                        checkedLight = true;
                    }
                } else {
                    audio = Objects.requireNonNull(Protocol.Status.decode(p.data));
                    String rejection = c.rejectRecording(audio);
                    if (t == 32100) {
                        checkedFailure = audio.error == 0x103 && !audio.recording
                                && rejection != null && rejection.contains("设备正忙") && c.pending() == null;
                    } else require(rejection == null, t, "unexpected rejection");
                }
                c.observe(state, audio, t);
                if (c.mode() != before) transitions.add(t + " " + c.mode());
            }
            if (t == 14300) require(c.tap(14420) == NONE, t, "stale tap stopped recording");
            if (t == 28600) require(c.pending() == null && c.mode() == RECORDING, t, "board confirmation");
        }
        require(checkedLight && checkedFailure, 33600, "missing light or rejection packet");
        require(timed && manual, 33600, "missing timed or manual guide clock");
        require(transitions.equals(List.of("10180 GUIDE", "13080 IDLE", "14300 RECORDING",
                "15490 IDLE", "28600 RECORDING", "29690 IDLE", "31000 GUIDE", "31700 IDLE",
                "32580 GUIDE")), 33600, "unexpected transitions: " + transitions);
    }

    public static void main(String[] args) throws Exception {
        var ticks = new TreeMap<Integer, List<Packet>>();
        var input = new BufferedReader(new InputStreamReader(System.in));
        String line;
        while ((line = input.readLine()) != null) {
            if (!line.startsWith("V12_BLE ")) continue;
            var fields = line.split(" ");
            ticks.computeIfAbsent(Integer.parseInt(fields[1]), k -> new ArrayList<>())
                    .add(new Packet(fields[2], HexFormat.of().parseHex(fields[3])));
        }
        replay(ticks, false);
        replay(ticks, true);
        System.out.println("V12 Android replay passed in both orders, " + ticks.size() + " timestamps");
    }
}
