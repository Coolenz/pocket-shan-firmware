package cn.pocket.shan;

import static cn.pocket.shan.Protocol.*;

import java.io.*;
import java.nio.file.*;
import java.util.*;

public final class ProtocolTest {
    private static int checks;

    private static void check(boolean ok) {
        if (!ok) throw new AssertionError("Check " + (checks + 1));
        checks++;
    }

    private static void rejected(byte[] packet) throws Exception {
        boolean failed = false;
        try {
            validateOgg(packet);
        } catch (IOException expected) {
            failed = true;
        }
        check(failed);
    }

    // Build Ogg fixtures without using the production CRC table.
    static byte[] page(int seq, int flags, byte[] payload) {
        int size = 28 + payload.length;
        byte[] data = new byte[size];
        System.arraycopy("OggS".getBytes(), 0, data, 0, 4);
        data[5] = (byte) flags;
        data[14] = 7;
        data[18] = (byte) seq;
        data[26] = 1;
        data[27] = (byte) payload.length;
        System.arraycopy(payload, 0, data, 28, payload.length);
        int crc = 0;
        for (byte b : data) {
            crc ^= b << 24;
            for (int i = 0; i < 8; i++) crc = crc < 0 ? (crc << 1) ^ 0x04c11db7 : crc << 1;
        }
        for (int i = 0; i < 4; i++) data[22 + i] = (byte) (crc >> (8 * i));
        return data;
    }

    public static void main(String[] args) throws Exception {
        check(uuid(0x13).toString().equals("a0f11ea0-4c10-47b9-93b3-5f44ad010013"));
        check(hex(mood(0)).equals("01110000a8fdbc025a7ba6"));
        check(hex(mood(2)).equals("011102002c01fa00a9cbb0"));
        check(hex(record(60)).equals("01093c00"));
        check(hex(query(2, 0x89abcdefL, 1024)).equals("02efcdab8900040000"));
        check(hex(query(4, 1, 259)).equals("040100000003010000"));
        boolean invalid = false;
        try {
            record(61);
        } catch (IllegalArgumentException e) {
            invalid = true;
        }
        check(invalid);
        State s =
                State.decode(
                        bytes(
                                1, 4, 1, 0xff, 0xff, 0xff, 0xff, 0xff, 78, 0, 1, 2, 3, 32, 0, 0, 0,
                                0, 0x70, 0x17));
        check(
                s != null
                        && s.count == 0xffffffffL
                        && s.brightness == 78
                        && s.recording()
                        && s.remaining == 6000
                        && s.rgb == 0xff010203);
        check(State.decode(bytes(1)) == null);
        check(State.decode(bytes(1, 7, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0)) == null);
        Status a =
                Status.decode(
                        bytes(
                                1, 33, 9, 0, 0, 0, 7, 0, 0xfe, 0xff, 0xff, 0xff, 0, 0, 0, 0, 0, 0,
                                0, 0));
        check(
                a.ready
                        && a.latest == 0xfffffffeL
                        && !a.busy
                        && a.limit == 60
                        && a.mode == 0
                        && a.count == 9);
        Status b =
                Status.decode(bytes(1, 17, 9, 0, 0, 0, 7, 0, 1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0));
        check(b.mode == 2 && b.limit == 0);
        check(Notes.suggest("https://zhihu.com/科技") < 0);
        check(Notes.suggest("下班后沿着河边散步，感受安静的夜色") == 0);
        check(Notes.suggest("今天实在太焦虑，深夜失眠") == 7);
        check(Notes.suggest("芯片和科技") == 6);
        String[] examples = {
            "明天就要上台，我还担心自己会忘词。", "稿子终于通过了，今晚想庆祝一下。", "沿着河边走了一会儿，心里安静下来了。", "今天连开了几场会，现在只想歇一会儿。"
        };
        for (int i = 0; i < examples.length; i++) {
            Notes.Reading r = Notes.estimate(examples[i]);
            check(r.mood == i);
            check(!r.clues.isEmpty() && examples[i].contains(r.clues.split("、")[0]));
            check((PROFILES[r.mood][0] > 0) == (i == 1 || i == 2));
            check((PROFILES[r.mood][1] > 500) == (i == 0 || i == 1));
            check(u(mood(r.mood), 2) == i && u(mood(r.mood), 1) == 17);
        }
        for (String insufficient :
                new String[] {
                    "",
                    "明天上台",
                    "https://xx/开心",
                    "没有感到紧张",
                    "并不是很开心",
                    "既开心又疲惫",
                    "不担心了",
                    "河边散步",
                    "刚开完几场会",
                    "今天没那么累了"
                }) {
            check(Notes.estimate(insufficient).mood < 0);
        }
        check(Notes.estimate("不再紧张，心里很安心").mood == 2);
        Notes note = new Notes("今天 终于 交稿 了。 下班 以后 我 想 沿着 河边 走一走。");
        check(note.transcript.equals("今天终于交稿了。下班以后我想沿着河边走一走。"));
        check(note.keywords.contains("河边") && !note.keywords.contains("以后"));
        check(note.summary.equals("下班以后我想沿着河边走一走。"));
        ByteArrayOutputStream stream = new ByteArrayOutputStream();
        stream.write(page(0, 2, Arrays.copyOf("OpusHead".getBytes(), 19)));
        stream.write(page(1, 0, "OpusTags".getBytes()));
        rejected(stream.toByteArray());
        stream.write(page(2, 4, bytes(33, 22, 11)));
        byte[] full = stream.toByteArray();
        validateOgg(full);
        checks++;
        rejected(Arrays.copyOf(full, full.length - 1));
        full[full.length - 1] ^= 1;
        rejected(full);
        if (args.length > 0) {
            validateOgg(Files.readAllBytes(Paths.get(args[0])));
            checks++;
        }
        System.out.println("PASS " + checks + " protocol, archive and memo checks");
    }
}
