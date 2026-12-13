package cn.pocket.shan;

import static cn.pocket.shan.Protocol.*;

import android.content.Context;
import android.os.Handler;

import java.io.*;
import java.nio.file.*;
import java.security.MessageDigest;
import java.util.*;

public final class TransferTest implements Recorder.Ui {
    File saved;

    public void progress(String message) {}

    public void saved(File file) {
        saved = file;
    }

    private static void check(boolean ok) {
        if (!ok) throw new AssertionError();
    }

    private void test(Path root) throws Exception {
        ByteArrayOutputStream fixture = new ByteArrayOutputStream();
        fixture.write(ProtocolTest.page(0, 2, Arrays.copyOf("OpusHead".getBytes(), 19)));
        fixture.write(ProtocolTest.page(1, 0, "OpusTags".getBytes()));
        fixture.write(ProtocolTest.page(2, 4, new byte[241]));
        Context app = new Context(root.toFile());
        Link link = new Link();
        link.content = fixture.toByteArray();
        link.digest = MessageDigest.getInstance("SHA-256").digest(link.content);
        Recorder r = new Recorder(app, link, this);
        Status begin = new Status();
        begin.ready = true;
        Status published = new Status();
        published.ready = true;
        published.count = 1;
        published.latest = 77;
        r.notifyStatus(begin);
        link.pause = true;
        r.notifyStatus(published);
        check(r.busy() && link.first == 0 && saved == null && link.ack == 0);
        r.reset();
        link.pause = false;
        link.first = -1;
        r.notifyStatus(published);
        Handler.once();
        check(!r.busy() && link.first == 128 && saved != null && link.ack == 1);
        check(Arrays.equals(Files.readAllBytes(saved.toPath()), link.content));
        check(app.prefs.getLong(Recorder.key(saved) + ":emotion", -1) == 2);
        check(app.prefs.getLong(Recorder.key(saved) + ":seconds", -1) == 2);
        saved = null;
        link.id = 79;
        link.corrupt = true;
        r.receive(79);
        Handler.once();
        check(!r.busy() && saved == null && link.ack == 1 && r.all().size() == 1);
        link.corrupt = false;
        r.receive(79);
        Handler.once();
        check(!r.busy() && saved != null && link.ack == 2 && r.all().size() == 2);
        for (File file : r.all()) Files.delete(file.toPath());
        Files.delete(r.dir.toPath());
        Files.delete(root);
    }

    public static void main(String[] args) {
        try {
            new TransferTest().test(Files.createTempDirectory(Paths.get(".tools"), "transfer-"));
            System.out.println("PASS 7 recording, resume, checksum and ACK checks");
            System.exit(0);
        } catch (Throwable failure) {
            failure.printStackTrace();
            System.exit(1);
        }
    }
}
