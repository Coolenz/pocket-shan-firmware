package cn.pocket.shan;

import static cn.pocket.shan.Protocol.*;

import android.content.Context;
import android.os.Handler;

import java.io.*;
import java.nio.*;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;

/** Exercise the real Recorder, including publication, digest, Ogg validation and ACK ordering. */
public final class LiveAudioTest implements Recorder.Ui {
    private final Link link = new Link();
    private final Recorder recorder;
    private final Context app;
    private File saved;
    private int liveUpdates, savedCount;

    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    public void progress(String message) {
        if (message.startsWith("录音同步中")) liveUpdates++;
    }

    public void saved(File file) {
        check(file.isFile() && link.ack <= savedCount);
        savedCount++;
        saved = file;
    }

    LiveAudioTest(byte[] clip, long id) throws Exception {
        app = new Context(Files.createTempDirectory(Paths.get(".tools"), "live-").toFile());
        link.content = clip;
        link.digest = MessageDigest.getInstance("SHA-256").digest(clip);
        link.id = id;
        recorder = new Recorder(app, link, this);
        recorder.notifyStatus(recording());
    }

    private Status recording() {
        Status status = new Status();
        status.ready = status.recording = status.busy = true;
        status.latest = link.id - 1;
        return status;
    }

    private void publish() {
        check(link.requests == 0 && saved == null && !recorder.busy());
        published();
        check(recorder.busy() && saved == null && link.ack == 0);
    }

    private void published() {
        Status done = new Status();
        done.ready = true;
        done.count = 1;
        done.latest = link.id;
        recorder.notifyStatus(done);
    }

    private void verify() throws Exception {
        Handler.once();
        check(!recorder.busy() && saved != null && link.ack == 1);
        check(savedCount == 1 && app.prefs.getStringSet("ack:" + link.deviceId(), Set.of()).isEmpty());
        check(Arrays.equals(link.content, Files.readAllBytes(saved.toPath())));
        check(recorder.all().size() == 1);
        check(app.prefs.getLong("live:" + link.deviceId(), 0) == 0);
        check(app.prefs.getLong("resume:" + link.deviceId(), 0) == 0);
        recorder.onLive(packet(link.id, link.content, 0, 10)); // delayed duplicate
        check(app.prefs.getLong("live:" + link.deviceId(), 0) == 0);
        Files.delete(saved.toPath());
        Files.delete(recorder.dir.toPath());
        Files.delete(app.root.toPath());
    }

    private static byte[] packet(long id, byte[] clip, int offset, int end) {
        return ByteBuffer.allocate(9 + end - offset)
                .order(ByteOrder.LITTLE_ENDIAN)
                .put((byte) 1)
                .putInt((int) id)
                .putInt(offset)
                .put(clip, offset, end - offset)
                .array();
    }

    private static void simulated() throws Exception {
        ByteArrayOutputStream fixture = new ByteArrayOutputStream();
        fixture.write(ProtocolTest.page(0, 2, Arrays.copyOf("OpusHead".getBytes(), 19)));
        fixture.write(ProtocolTest.page(1, 0, "OpusTags".getBytes()));
        fixture.write(ProtocolTest.page(2, 4, new byte[241]));
        byte[] clip = fixture.toByteArray();
        long id = 0xabcde123L;
        byte[] all = packet(id, clip, 0, clip.length);
        check(LiveAudio.packetId(new byte[9]) == 0);
        check(LiveAudio.packetId(new byte[513]) == 0);
        check(LiveAudio.packetId(bytes(1, 1, 0, 0, 0, -1, -1, -1, -1, 1)) == 0);
        check(LiveAudio.packetId(bytes(2, 1, 0, 0, 0, 0, 0, 0, 0, 1)) == 0);
        check(LiveAudio.packetId(packet(0, clip, 0, 10)) == 0);

        LiveAudioTest whole = new LiveAudioTest(clip, id);
        whole.recorder.onLive(packet(id, clip, 120, clip.length));
        whole.recorder.onLive(packet(id, clip, 120, clip.length));
        whole.recorder.onLive(packet(id, clip, 0, 132));
        check(whole.liveUpdates == 1);
        whole.publish();
        check(whole.link.offsets.isEmpty());
        whole.verify();

        LiveAudioTest holes = new LiveAudioTest(clip, id);
        holes.recorder.onLive(packet(id, clip, 45, 192));
        holes.recorder.reset(); // disconnect during recording
        holes.recorder.notifyStatus(holes.recording());
        holes.recorder.onLive(packet(id, clip, 225, clip.length));
        holes.recorder.reset(); // publication happened offline
        holes.publish();
        check(holes.link.offsets.equals(List.of(0, 192)));
        holes.verify();

        LiveAudioTest tail = new LiveAudioTest(clip, id);
        tail.recorder.onLive(packet(id, clip, 0, clip.length - 13));
        Handler.fireDelayed(); // last 0017 and the final status notification both went missing
        check(tail.link.refreshes == 1);
        tail.publish();
        check(tail.link.offsets.equals(List.of(clip.length - 13)));
        tail.verify();

        LiveAudioTest late = new LiveAudioTest(clip, id);
        late.recorder.onLive(packet(id, clip, 0, 116));
        late.link.delayMetadata = true;
        late.publish();
        late.recorder.onLive(packet(id, clip, 116, clip.length));
        late.link.deferred.run();
        check(late.link.offsets.isEmpty());
        late.verify();

        LiveAudioTest early = new LiveAudioTest(clip, id);
        early.recorder.reset(); // disconnected after first 0013, before any 0017
        Handler.fireDelayed();
        check(early.link.refreshes == 0);
        early.publish();
        check(early.link.first == 0);
        early.verify();

        LiveAudioTest listing = new LiveAudioTest(clip, id);
        Status initial = new Status();
        initial.ready = true;
        initial.latest = id - 1;
        initial.count = 1;
        listing.recorder.notifyStatus(initial);
        listing.recorder.list(ids -> { throw new AssertionError("stale history response"); });
        check(listing.recorder.busy());
        listing.published(); // start notification and live packets lost during history request
        listing.link.deferred.run();
        check(listing.link.first == 0);
        listing.verify();

        LiveAudioTest receipt = new LiveAudioTest(clip, id);
        receipt.link.rejectAcks = 1;
        receipt.recorder.onLive(all);
        receipt.publish();
        Handler.once();
        check(receipt.link.ack == 0 && receipt.savedCount == 1 && !receipt.recorder.busy());
        check(receipt.app.prefs.getStringSet("ack:" + receipt.link.deviceId(), Set.of())
                .contains(Long.toString(id)));
        Handler.fireDelayed();
        check(receipt.link.refreshes == 1);
        receipt.published();
        receipt.verify();
        check(receipt.link.offsets.isEmpty());

        LiveAudioTest busyReceipt = new LiveAudioTest(clip, id);
        busyReceipt.link.rejectAcks = 1;
        busyReceipt.recorder.onLive(all);
        busyReceipt.publish();
        Handler.once();
        busyReceipt.link.id++;
        busyReceipt.recorder.notifyStatus(busyReceipt.recording());
        check(!busyReceipt.recorder.busy() && busyReceipt.link.ack == 0);
        busyReceipt.recorder.reset(); // disconnected while a later recording is underway
        busyReceipt.link.id = id;
        busyReceipt.published(); // the later capture did not publish
        busyReceipt.verify();
        check(busyReceipt.link.offsets.isEmpty());

        LiveAudioTest removed = new LiveAudioTest(clip, id);
        removed.link.rejectAcks = 1;
        removed.recorder.onLive(all);
        removed.publish();
        Handler.once();
        Files.delete(removed.saved.toPath());
        removed.recorder.reset();
        removed.published();
        check(!removed.recorder.busy() && removed.link.ack == 0);
        check(removed.link.offsets.isEmpty() && !removed.saved.exists());
        Files.delete(removed.recorder.dir.toPath());
        Files.delete(removed.app.root.toPath());

        LiveAudioTest queued = new LiveAudioTest(clip, id);
        queued.link.rejectAcks = 2;
        queued.recorder.onLive(all);
        queued.publish();
        Handler.once();
        queued.link.id++;
        queued.recorder.notifyStatus(queued.recording());
        queued.recorder.onLive(packet(id + 1, clip, 0, clip.length));
        queued.published();
        Handler.once();
        check(queued.link.ack == 0 && queued.savedCount == 2);
        String ackKey = "ack:" + queued.link.deviceId();
        check(queued.app.prefs.getStringSet(ackKey, Set.of()).size() == 2);
        queued.recorder.reset();
        queued.link.nextAfterAck = id;
        Recorder reconnected = new Recorder(queued.app, queued.link, queued);
        Status idle = new Status();
        idle.ready = true;
        idle.latest = id + 1;
        idle.count = 2;
        reconnected.notifyStatus(idle);
        Handler.once();
        Handler.once();
        check(queued.link.ack == 2 && queued.savedCount == 2 && !reconnected.busy());
        check(queued.link.offsets.isEmpty() && queued.app.prefs.getStringSet(ackKey, Set.of()).isEmpty());
        for (File file : reconnected.all()) Files.delete(file.toPath());
        Files.delete(reconnected.dir.toPath());
        Files.delete(queued.app.root.toPath());
        System.out.println("PASS missing/late tails, status watchdog, history preemption and durable ACK recovery");

        LiveAudioTest wrong = new LiveAudioTest(clip, id);
        byte[] damaged = all.clone();
        damaged[20] ^= 1;
        wrong.recorder.onLive(damaged);
        wrong.publish();
        check(wrong.link.offsets.isEmpty());
        Handler.once(); // mismatch forces one full fetch
        check(wrong.link.first == 0 && wrong.link.ack == 0 && wrong.saved == null);
        wrong.verify();

        LiveAudioTest reused = new LiveAudioTest(clip, id);
        reused.recorder.onLive(damaged);
        Status failed = new Status();
        failed.ready = true;
        failed.latest = id - 1;
        failed.error = 0x101;
        reused.recorder.notifyStatus(failed);
        reused.recorder.notifyStatus(reused.recording());
        reused.recorder.onLive(packet(id, clip, 64, clip.length));
        reused.publish();
        check(reused.link.offsets.equals(List.of(0)));
        reused.verify();

        LiveAudioTest other = new LiveAudioTest(clip, id);
        other.recorder.onLive(all);
        other.recorder.reset();
        other.link.address = "AABBCCDDEE01";
        other.recorder.notifyStatus(other.recording());
        other.publish();
        check(other.link.first == 0);
        other.verify();

        LiveAudioTest overlap = new LiveAudioTest(clip, id);
        overlap.recorder.onLive(packet(id, clip, 0, 128));
        overlap.link.pause = true;
        overlap.publish();
        check(overlap.link.offsets.equals(List.of(128)));
        overlap.link.pause = false;
        overlap.link.nextAfterAck = id;
        overlap.link.id = id + 1;
        overlap.recorder.notifyStatus(overlap.recording());
        check(!overlap.recorder.busy());
        overlap.recorder.onLive(packet(id + 1, clip, 0, clip.length));
        overlap.published();
        Handler.once(); // The new clip is saved first and the paused one resumes at the gap.
        check(overlap.link.ack == 1 && overlap.recorder.busy());
        check(overlap.link.offsets.equals(List.of(128, 128, 256)));
        Handler.once();
        check(overlap.link.ack == 2 && !overlap.recorder.busy() && overlap.savedCount == 2);
        check(overlap.recorder.all().size() == 2);
        for (File file : overlap.recorder.all()) Files.delete(file.toPath());
        Files.delete(overlap.recorder.dir.toPath());
        Files.delete(overlap.app.root.toPath());

        LiveAudioTest restart = new LiveAudioTest(clip, id);
        restart.recorder.onLive(all);
        restart.recorder.reset();
        Recorder recreated = new Recorder(restart.app, restart.link, restart);
        Status done = new Status();
        done.ready = true;
        done.latest = id;
        done.count = 1;
        recreated.notifyStatus(done);
        check(restart.link.first == 0);
        Handler.once();
        check(!recreated.busy() && restart.link.ack == 1);
        check(Arrays.equals(Files.readAllBytes(restart.saved.toPath()), clip));
        Files.delete(restart.saved.toPath());
        Files.delete(recreated.dir.toPath());
        Files.delete(restart.app.root.toPath());
        System.out.println(
                "PASS live audio reordering, holes, reconnect, restart, recovery and board"
                    + " isolation");
    }

    // Firmware host simulation writes [u16le length][0017 value] records.
    private static void replay(String ogg, String trace) throws Exception {
        byte[] clip = Files.readAllBytes(Paths.get(ogg));
        ByteBuffer wire =
                ByteBuffer.wrap(Files.readAllBytes(Paths.get(trace)))
                        .order(ByteOrder.LITTLE_ENDIAN);
        List<byte[]> packets = new ArrayList<>();
        while (wire.hasRemaining()) {
            int n = Short.toUnsignedInt(wire.getShort());
            check(n > 9 && n <= 512 && wire.remaining() >= n);
            byte[] frame = new byte[n];
            wire.get(frame);
            check(LiveAudio.packetId(frame) == 42);
            packets.add(frame);
        }
        check(packets.size() > 3);
        LiveAudioTest full = new LiveAudioTest(clip, 42);
        for (byte[] packet : packets) full.recorder.onLive(packet);
        check(full.liveUpdates > 1);
        full.publish();
        check(full.link.offsets.isEmpty());
        full.verify();

        LiveAudioTest interrupted = new LiveAudioTest(clip, 42);
        byte[] lost = packets.remove(packets.size() / 2);
        Collections.reverse(packets);
        for (byte[] packet : packets) interrupted.recorder.onLive(packet);
        interrupted.publish();
        check(interrupted.link.first == u32(lost, 5));
        check(interrupted.link.offsets.size() == (lost.length - 9 + 127) / 128);
        interrupted.verify();
        System.out.printf(
                "PASS synthetic Ogg: %d bytes, %d notifications, no full download. One lost frame"
                    + " repaired at %s.%n",
                clip.length, packets.size() + 1, interrupted.link.offsets);
    }

    public static void main(String[] args) {
        try {
            simulated();
            if (args.length == 2) replay(args[0], args[1]);
            System.exit(0);
        } catch (Throwable failure) {
            failure.printStackTrace();
            System.exit(1);
        }
    }
}
