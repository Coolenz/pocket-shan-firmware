package cn.pocket.shan;

import static cn.pocket.shan.Protocol.*;

import java.util.Arrays;
import java.util.BitSet;

/** One in-flight Ogg file. Missing regions can be filled in any order after publication. */
final class LiveAudio {
    static final int HEADER = 9;
    final String device;
    final long id;
    private final BitSet present = new BitSet();
    private byte[] bytes = new byte[4096];
    private int received;

    LiveAudio(String device, long id) {
        this.device = device;
        this.id = id;
    }

    // 0017 v1: version, u32 clip ID, u32 absolute byte offset, raw Ogg bytes.
    static long packetId(byte[] packet) {
        if (packet == null
                || packet.length <= HEADER
                || packet.length > 512
                || u(packet, 0) != 1
                || u32(packet, 5) + (packet.length - HEADER) > MAX_CLIP) return 0;
        return u32(packet, 1);
    }

    boolean matches(String address, long clip) {
        return id == clip && device.equals(address);
    }

    void put(int offset, byte[] block, int start) {
        int size = block.length - start;
        if (offset < 0 || size <= 0 || offset > MAX_CLIP - size)
            throw new IllegalArgumentException();
        int end = offset + size;
        if (end > bytes.length)
            bytes = Arrays.copyOf(bytes, Math.max(end, Math.min(MAX_CLIP, bytes.length * 2)));
        System.arraycopy(block, start, bytes, offset, size);
        for (int i = offset; i < end; i++) if (!present.get(i)) received++;
        present.set(offset, end);
    }

    int received() {
        return received;
    }

    int missingFrom(int offset) {
        return present.nextClearBit(offset);
    }

    byte[] snapshot(int length) {
        if (length <= 0 || missingFrom(0) < length) throw new IllegalStateException();
        return Arrays.copyOf(bytes, length);
    }
}
