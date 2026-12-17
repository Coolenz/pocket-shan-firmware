package cn.pocket.shan;

import static cn.pocket.shan.Protocol.*;

import java.nio.*;
import java.util.*;
import java.util.function.Consumer;

// Same callback boundary as the real GATT transport. Test fixtures are excluded from the app.
final class Link {
    byte[] content, digest;
    int ack, first = -1;
    boolean pause, corrupt;
    long id = 77;
    long nextAfterAck;
    int requests, refreshes;
    boolean delayMetadata;
    int rejectAcks;
    Runnable deferred;
    String address = "AABBCCDDEE00";
    final List<Integer> offsets = new ArrayList<>();

    String deviceId() {
        return address;
    }

    void refreshStatus() {
        refreshes++;
    }

    void exchange(byte[] b, Consumer<byte[]> reply) {
        if (u(b, 0) == 8) {
            deferred = () -> reply.accept(new byte[0]);
            return;
        }
        if (u32(b, 1) != id) throw new AssertionError("wrong recording");
        requests++;
        switch (b[0]) {
            case 7:
                reply.accept(
                        ByteBuffer.allocate(41)
                                .order(ByteOrder.LITTLE_ENDIAN)
                                .put((byte) 1)
                                .putInt((int) id)
                                .putInt(content.length)
                                .put(digest)
                                .array());
                return;
            case 6:
                if (delayMetadata) {
                    delayMetadata = false;
                    deferred = () -> exchange(b, reply);
                    return;
                }
                reply.accept(
                        ByteBuffer.allocate(12)
                                .order(ByteOrder.LITTLE_ENDIAN)
                                .putInt(96000)
                                .putInt(48000)
                                .put((byte) 2)
                                .array());
                return;
            case 2:
                int offset = (int) u32(b, 5);
                offsets.add(offset);
                if (first < 0) first = offset;
                if (pause && offset >= 128) return;
                byte[] data =
                        Arrays.copyOfRange(content, offset, Math.min(offset + 128, content.length));
                if (corrupt && offset == 0) data[10] ^= 1;
                reply.accept(data);
                return;
            case 4:
                if (u32(b, 5) != content.length) throw new AssertionError("bad acknowledgement");
                if (rejectAcks > 0) {
                    rejectAcks--;
                    reply.accept(null);
                    return;
                }
                ack++;
                if (nextAfterAck != 0) {
                    id = nextAfterAck;
                    nextAfterAck = 0;
                }
                reply.accept(bytes(1));
                return;
            default:
                throw new AssertionError("unexpected query");
        }
    }
}
