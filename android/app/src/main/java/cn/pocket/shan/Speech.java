package cn.pocket.shan;

import android.content.Context;
import android.media.*;
import android.os.*;

import org.json.JSONObject;
import org.vosk.Model;
import org.vosk.Recognizer;

import java.io.*;
import java.nio.*;
import java.nio.file.*;
import java.util.concurrent.*;
import java.util.function.Consumer;
import java.util.zip.*;

/** GPU/network independent. Decode the board's own mono Opus file, never the phone microphone. */
final class Speech {
    private static final ExecutorService worker = Executors.newSingleThreadExecutor();
    private static final Handler main = new Handler(Looper.getMainLooper());

    static void run(Context ctx, File file, Consumer<String> complete) {
        Context app = ctx.getApplicationContext();
        worker.execute(
                () -> {
                    try {
                        StringBuilder words = new StringBuilder();
                        try (Model model = new Model(unpack(app));
                                Recognizer rec = new Recognizer(model, 48000f)) {
                            decode(file, rec, words);
                            append(words, rec.getFinalResult());
                        }
                        Notes notes = new Notes(words.toString());
                        if (notes.transcript.isEmpty()) {
                            main.post(() -> complete.accept("没听清人声，可以试听原录音"));
                            return;
                        }
                        String key = Recorder.key(file);
                        boolean saved =
                                app.getSharedPreferences("clips", 0)
                                        .edit()
                                        .putString(key + ":text", notes.transcript)
                                        .putString(key + ":summary", notes.summary)
                                        .putString(key + ":keywords", notes.keywords)
                                        .commit();
                        main.post(() -> complete.accept(saved ? "手记已保存" : "手机空间不足"));
                    } catch (Exception | LinkageError e) {
                        main.post(
                                () ->
                                        complete.accept(
                                                "转写没有完成，原录音已保留 · " + e.getClass().getSimpleName()));
                    }
                });
    }

    private static String unpack(Context ctx) throws Exception {
        File root = new File(ctx.getNoBackupFilesDir(), "asr");
        File model = new File(root, "vosk-model-small-cn-0.22");
        File complete = new File(root, "ready-0.22");
        if (!complete.exists()) {
            android.os.storage.StorageManager storage =
                    ctx.getSystemService(android.os.storage.StorageManager.class);
            if (storage.getAllocatableBytes(storage.getUuidForPath(ctx.getNoBackupFilesDir()))
                    < 96L * 1024 * 1024)
                throw new IOException();
            try (ZipInputStream zip =
                    new ZipInputStream(new BufferedInputStream(ctx.getAssets().open("cn.zip")))) {
                ZipEntry entry;
                while ((entry = zip.getNextEntry()) != null) {
                    File dst = new File(root, entry.getName());
                    if (!dst.getCanonicalPath()
                            .startsWith(root.getCanonicalPath() + File.separator))
                        throw new IOException();
                    if (entry.isDirectory()) {
                        dst.mkdirs();
                        continue;
                    }
                    dst.getParentFile().mkdirs();
                    Files.copy(zip, dst.toPath(), StandardCopyOption.REPLACE_EXISTING);
                }
            }
            if (!new File(model, "am/final.mdl").isFile() || !complete.createNewFile())
                throw new IOException();
        }
        return model.getAbsolutePath();
    }

    private static void append(StringBuilder text, String json) throws Exception {
        String block = new JSONObject(json).optString("text", "").trim();
        if (!block.isEmpty()) text.append(block).append('。');
    }

    private static void decode(File file, Recognizer rec, StringBuilder words) throws Exception {
        MediaExtractor source = new MediaExtractor();
        MediaCodec decoder = null;
        try {
            source.setDataSource(file.getAbsolutePath());
            source.selectTrack(0);
            MediaFormat f = source.getTrackFormat(0);
            if (!"audio/opus".equals(f.getString(MediaFormat.KEY_MIME))
                    || f.getInteger(MediaFormat.KEY_CHANNEL_COUNT) != 1)
                throw new IOException("expected mono opus");
            decoder = MediaCodec.createDecoderByType("audio/opus");
            decoder.configure(f, null, null, 0);
            decoder.start();
            MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
            boolean eos = false;
            int waits = 0;
            while (true) {
                if (!eos) {
                    int in = decoder.dequeueInputBuffer(5000);
                    if (in >= 0) {
                        int n = source.readSampleData(decoder.getInputBuffer(in), 0);
                        eos = n < 0;
                        decoder.queueInputBuffer(
                                in,
                                0,
                                Math.max(n, 0),
                                eos ? 0 : source.getSampleTime(),
                                eos ? MediaCodec.BUFFER_FLAG_END_OF_STREAM : 0);
                        if (!eos) source.advance();
                    }
                }
                int out = decoder.dequeueOutputBuffer(info, 10000);
                if (out == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                    MediaFormat fmt = decoder.getOutputFormat();
                    if (fmt.getInteger(MediaFormat.KEY_SAMPLE_RATE) != 48000
                            || fmt.getInteger(MediaFormat.KEY_CHANNEL_COUNT) != 1
                            || (fmt.containsKey(MediaFormat.KEY_PCM_ENCODING)
                                    && fmt.getInteger(MediaFormat.KEY_PCM_ENCODING)
                                            != AudioFormat.ENCODING_PCM_16BIT))
                        throw new IOException("unexpected PCM");
                } else if (out >= 0) {
                    waits = 0;
                    if (info.size > 0) {
                        ByteBuffer b = decoder.getOutputBuffer(out);
                        b.position(info.offset);
                        b.limit(info.offset + info.size);
                        byte[] pcm = new byte[info.size];
                        b.get(pcm);
                        if (rec.acceptWaveForm(pcm, pcm.length)) append(words, rec.getResult());
                    }
                    decoder.releaseOutputBuffer(out, false);
                    if ((info.flags & MediaCodec.BUFFER_FLAG_END_OF_STREAM) != 0) break;
                } else if (++waits > 700) throw new IOException("decoder timeout");
            }
        } finally {
            if (decoder != null) decoder.release();
            source.release();
        }
    }
}
