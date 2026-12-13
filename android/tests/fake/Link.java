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

    String deviceId() {
        return "AABBCCDDEE00";
    }

    void exchange(byte[] b, Consumer<byte[]> reply) {
        if (u32(b, 1) != id) throw new AssertionError("wrong recording");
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
                if (first < 0) first = offset;
                if (pause && offset >= 128) return;
                byte[] data =
                        Arrays.copyOfRange(content, offset, Math.min(offset + 128, content.length));
                if (corrupt && offset == 0) data[10] ^= 1;
                reply.accept(data);
                return;
            case 4:
                if (u32(b, 5) != content.length) throw new AssertionError("bad acknowledgement");
                ack++;
                reply.accept(bytes(1));
                return;
            default:
                throw new AssertionError("unexpected query");
        }
    }
}
