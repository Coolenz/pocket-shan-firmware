package cn.pocket.shan;

import static cn.pocket.shan.DeviceSettings.*;
import static cn.pocket.shan.MainActivity.*;
import static cn.pocket.shan.Protocol.MOODS;

import android.annotation.SuppressLint;
import android.content.res.ColorStateList;
import android.graphics.*;
import android.graphics.drawable.GradientDrawable;
import android.view.*;
import android.widget.*;

import java.util.Locale;
import java.util.concurrent.ThreadLocalRandom;

/** Two independent editors. The live UI only uses values confirmed by the current board. */
@SuppressLint("SetTextI18n")
final class SettingsPage {
    private final MainActivity a;
    private final Link link;
    private final TextView status, action, summary, save, reset, tint, note;
    private final TextView[] selectors = new TextView[2], swatches = new TextView[4];
    private final LinearLayout lightBox, paletteBox;
    private final Slider[] lightSliders = new Slider[7], colors = new Slider[3];
    private final Curve curve;
    private final Editor light = new Editor(LIGHT), palette = new Editor(PALETTE);
    private Editor selected = light;
    private boolean demo;
    private int emotion = 2;
    private int nonce = ThreadLocalRandom.current().nextInt(1, 65536);

    SettingsPage(MainActivity owner, LinearLayout body, LinearLayout buttons, Link link) {
        this.a = owner;
        this.link = link;
        LinearLayout head = a.add(body, a.stack(true), -2, 5);
        a.add(head, a.label("设备设置", 23, INK, true), 0, -2, 0, 1);
        action = a.add(head, a.button("", false, v -> {
            if (link.online()) {
                selected.retrying = true;
                link.readSetting(selected.id);
                show();
            } else a.demo(!demo);
        }), -2, 42, 0, 0);
        status = a.add(body, a.label("", 13, MUTED, false), -2, 3);
        LinearLayout tabs = a.add(body, a.stack(true), -2, 10);
        selectors[0] = a.add(tabs, a.button("呼吸与亮度", true, v -> select(light)), 0, 46, 0, 1);
        a.space(tabs, 8);
        selectors[1] = a.add(tabs, a.button("心情灯色", false, v -> select(palette)), 0, 46, 0, 1);

        lightBox = a.card(body);
        LinearLayout title = a.add(lightBox, a.stack(true), -2, 0);
        a.add(title, a.label("呼吸节奏", 17, INK, true), 0, -2, 0, 1);
        summary = a.add(title, a.label("", 13, GREEN, true), -2, -2, 0, 0);
        curve = a.add(lightBox, new Curve(a), 60, 9);
        curve.setBackground(a.shape(0xffeff7f1, 13));
        slider(IN, "吸气");
        slider(HOLD, "保持");
        slider(OUT, "呼气");
        slider(LOW, "最低亮度");
        slider(HIGH, "最高亮度");
        a.add(lightBox, a.label("日常亮度", 17, INK, true), -2, 10);
        slider(NORMAL, "平时");
        slider(STANDBY, "待机");
        a.add(lightBox, a.label("静置 10 秒后进入待机。修改节奏后，下次开始呼吸时生效。", 12, MUTED, false), -2, 3);

        paletteBox = a.card(body);
        a.add(paletteBox, a.label("选一种心情，调出它的颜色", 17, INK, true), -2, 0);
        LinearLayout row = a.add(paletteBox, a.stack(true), -2, 15);
        for (int i = 0; i < swatches.length; i++) {
            final int index = i;
            if (i > 0) a.space(row, 6);
            TextView chip = swatches[i] = a.add(row, a.label(MOODS[i], 14, INK, true), 0, 72, 0, 1);
            chip.setGravity(Gravity.CENTER);
            chip.setPadding(0, a.dp(9), 0, a.dp(9));
            chip.setCompoundDrawablePadding(a.dp(5));
            chip.setOnClickListener(v -> {
                emotion = index;
                show();
            });
        }
        tint = a.add(paletteBox, a.label("", 18, INK, true), 84, 14);
        tint.setGravity(Gravity.CENTER);
        String[] channels = {"红", "绿", "蓝"};
        int[] accents = {0xffc8504f, 0xff19895c, 0xff346dc8};
        for (int i = 0; i < colors.length; i++) {
            final int shift = 16 - 8 * i;
            colors[i] = new Slider(paletteBox, channels[i], 0, 255, "", accents[i], value -> {
                int rgb = (palette.draft.get(emotion) & ~(255 << shift)) | (value << shift);
                palette.draft = palette.draft.change(emotion, rgb);
            });
        }
        a.add(paletteBox, a.label("保存后，小山会立刻显示当前心情的新颜色。", 12, MUTED, false), -2, 9);

        buttons.setPadding(a.dp(18), a.dp(10), a.dp(18), a.dp(10));
        reset = a.add(buttons, a.button("恢复默认", false, v -> {
            selected.draft = defaults(selected.id);
            selected.message = "";
            show();
        }), 0, 49, 0, 1);
        a.space(buttons, 9);
        save = a.add(buttons, a.button("", true, v -> save()), 0, 49, 0, 1.7f);
        note = a.add(body, a.label("", 13, MUTED, false), -2, 10);
        note.setGravity(Gravity.CENTER);
        note.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        select(light);
    }

    private void slider(int index, String name) {
        boolean seconds = index >= IN;
        lightSliders[index] = new Slider(lightBox, name, index == IN || index == OUT ? 1 : 0,
                seconds ? 30 : 100, seconds ? " 秒" : "%", GREEN, value -> {
            if (index == LOW) value = Math.min(value, light.draft.get(HIGH) - 1);
            if (index == HIGH) value = Math.max(value, light.draft.get(LOW) + 1);
            light.draft = light.draft.change(index, value);
        });
    }

    private final class Slider {
        final SeekBar bar;
        final TextView number;
        final String unit;

        Slider(LinearLayout box, String name, int min, int max, String unit, int color,
                java.util.function.IntConsumer changed) {
            this.unit = unit;
            LinearLayout row = a.add(box, a.stack(true), 42, 0);
            a.add(row, a.label(name, 14, INK, false), 64, -2, 0, 0);
            bar = a.add(row, new SeekBar(a), 0, -1, 0, 1);
            bar.setContentDescription(name);
            bar.setMin(min);
            bar.setMax(max);
            bar.setProgressTintList(ColorStateList.valueOf(color));
            bar.setThumbTintList(ColorStateList.valueOf(color));
            number = a.add(row, a.label("", 14, INK, true), 52, -2, 0, 0);
            number.setGravity(Gravity.END);
            bar.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener() {
                public void onStartTrackingTouch(SeekBar bar) {}
                public void onStopTrackingTouch(SeekBar bar) {}
                public void onProgressChanged(SeekBar bar, int value, boolean fromUser) {
                    if (!fromUser) return;
                    changed.accept(value);
                    selected.message = "";
                    show();
                }
            });
        }

        void render(int value, boolean enabled) {
            if (bar.getProgress() != value) bar.setProgress(value);
            number.setText(value + unit);
            a.enable(bar, enabled);
        }
    }

    private void select(Editor editor) {
        selected = editor;
        lightBox.setVisibility(editor == light ? View.VISIBLE : View.GONE);
        paletteBox.setVisibility(editor == palette ? View.VISIBLE : View.GONE);
        for (int i = 0; i < selectors.length; i++) {
            boolean active = (editor == light) == (i == 0);
            selectors[i].setSelected(active);
            selectors[i].setTextColor(active ? WHITE : GREEN);
            selectors[i].setBackground(a.shape(active ? GREEN : PALE, 16));
        }
        show();
    }

    void reset(boolean inDemo) {
        demo = inDemo;
        String device = link.online() ? link.deviceId() : null;
        light.reset(device, demo);
        palette.reset(device, demo);
        show();
        if (link.online()) {
            link.readSetting(LIGHT);
            link.readSetting(PALETTE);
        }
    }

    DeviceSettings light() {
        return light.saved;
    }

    boolean paletteReady() {
        return palette.editable();
    }

    boolean lightReady() {
        return light.ready && !light.failed;
    }

    int color(int index) {
        return palette.ready ? palette.saved.get(index) : Protocol.COLORS[index];
    }

    private void save() {
        Editor editor = selected;
        if (!editor.editable() || !editor.dirty()) return;
        if (demo) {
            editor.saved = editor.draft;
            editor.message = "已应用到本次演示";
            show();
            a.settingsChanged();
            return;
        }
        nonce = nonce % 65535 + 1;
        if (nonce == editor.saved.token) nonce = nonce % 65535 + 1;
        DeviceSettings request = editor.pending = editor.draft.request(nonce);
        editor.message = "";
        show();
        link.command(request.command(), () -> editor.pending == request, written -> {
            if (editor.pending != request) return;
            if (!written) {
                fail(editor, "设备未接受设置，请重试");
                return;
            }
            // Never replay an unacknowledged flash write.
            save.postDelayed(() -> {
                if (editor.pending == request) link.readSetting(editor.id);
            }, 900);
            save.postDelayed(() -> {
                if (editor.pending == request) {
                    editor.failed = true;
                    fail(editor, "没有收到设备确认，请重新读取后核对");
                }
            }, 4200);
        });
    }

    private void fail(Editor editor, String message) {
        editor.pending = null;
        editor.message = message;
        show();
        a.error(message);
    }

    void receive(int id, byte[] data) {
        if (!link.online()) return;
        Editor editor = id == LIGHT ? light : palette;
        boolean wasSaving = editor.pending != null;
        if (editor.receive(decode(id, data)))
            a.error(id == LIGHT ? "呼吸与亮度已保存" : "心情灯色已保存");
        else if (wasSaving && editor.pending == null) a.error(editor.message);
        show();
        a.settingsChanged();
    }

    private void show() {
        Editor e = selected;
        boolean online = link.online(), busy = e.pending != null, editable = e.editable();
        action.setVisibility(!online || e.failed && !e.retrying ? View.VISIBLE : View.GONE);
        lightBox.setVisibility(e == light && (!online || e.ready) ? View.VISIBLE : View.GONE);
        paletteBox.setVisibility(e == palette && (!online || e.ready) ? View.VISIBLE : View.GONE);
        action.setText(online ? "重新读取" : demo ? "退出演示" : "先体验一下");
        status.setText(demo ? "手机演示 · 退出后恢复默认设置"
                : !online ? "轻按鼻子唤醒蓝牙，连接后可保存到小山。"
                : !link.supports(e.id) ? "当前固件不支持此设置，请升级小山。"
                : e.retrying ? "正在重新读取设备设置…"
                : e.failed ? "未读到设备设置，请重新读取。"
                : !e.ready ? "正在读取设备设置…"
                : busy ? "正在等小山确认设置…"
                : !e.message.isEmpty() ? e.message
                : e.dirty() ? "当前页的调整尚未保存"
                : "设置保存在小山上，断开蓝牙后仍然有效。");
        if (e == light) {
            for (int i = 0; i < lightSliders.length; i++)
                lightSliders[i].render(e.draft.get(i), editable);
            summary.setText(e.draft.seconds() + " 秒 / 轮");
            curve.set(e.draft);
        } else {
            for (int i = 0; i < swatches.length; i++) {
                int rgb = e.draft.get(i);
                GradientDrawable dot = a.shape(rgb, 16);
                dot.setSize(a.dp(26), a.dp(26));
                dot.setStroke(a.dp(1), 0x2012342c);
                TextView chip = swatches[i];
                chip.setCompoundDrawablesWithIntrinsicBounds(null, dot, null, null);
                GradientDrawable bg = a.shape(i == emotion ? PALE : PAPER, 14);
                if (i == emotion) bg.setStroke(a.dp(2), GREEN);
                chip.setBackground(bg);
                chip.setSelected(i == emotion);
            }
            int rgb = e.draft.get(emotion);
            tint.setText(MOODS[emotion] + "    " + String.format(Locale.ROOT, "#%06X", rgb & 0xffffff));
            tint.setBackground(a.shape(rgb, 16));
            tint.setTextColor(Color.luminance(rgb) > .24f ? 0xff0b2119 : WHITE);
            for (int i = 0; i < colors.length; i++)
                colors[i].render((rgb >> (16 - 8 * i)) & 255, editable);
        }
        save.setText(busy ? "等待小山确认…" : demo ? "应用到演示" : "保存到小山");
        a.enable(save, editable && e.dirty());
        a.enable(reset, editable && !e.draft.sameValues(defaults(e.id)));
        note.setText(demo && !e.message.isEmpty() ? e.message
                : demo && e.dirty() ? "当前页的调整尚未应用"
                : e == light ? "吸满、开始呼气和再次吸气时，小山会轻振提示。" : "");
    }

    private static final class Curve extends View {
        private final Paint paint = new Paint(Paint.ANTI_ALIAS_FLAG);
        private final Path path = new Path();
        private final int pad;
        private DeviceSettings settings;

        Curve(MainActivity a) {
            super(a);
            pad = a.dp(11);
        }

        void set(DeviceSettings s) {
            settings = s;
            setContentDescription(s.rhythm() + "，亮度 " + s.get(LOW) + "% 到 " + s.get(HIGH) + "%");
            invalidate();
        }

        @Override protected void onDraw(Canvas canvas) {
            float width = getWidth() - 2f * pad, height = getHeight() - 2f * pad;
            float low = pad + height * (1 - settings.get(LOW) / 100f);
            float high = pad + height * (1 - settings.get(HIGH) / 100f);
            float x1 = pad + width * settings.get(IN) / settings.seconds();
            float x2 = x1 + width * settings.get(HOLD) / settings.seconds();
            path.rewind();
            path.moveTo(pad, low);
            // Cubic Bézier with linear time and zero slope at both ends gives smoothstep.
            float up = (x1 - pad) / 3, down = (pad + width - x2) / 3;
            path.cubicTo(pad + up, low, x1 - up, high, x1, high);
            path.lineTo(x2, high);
            path.cubicTo(x2 + down, high, pad + width - down, low, pad + width, low);
            paint.setStyle(Paint.Style.STROKE);
            paint.setStrokeJoin(Paint.Join.ROUND);
            paint.setStrokeCap(Paint.Cap.ROUND);
            paint.setStrokeWidth(pad / 4f);
            paint.setColor(GREEN);
            canvas.drawPath(path, paint);
            path.lineTo(pad + width, pad + height);
            path.lineTo(pad, pad + height);
            path.close();
            paint.setStyle(Paint.Style.FILL);
            paint.setColor(0x280e9058);
            canvas.drawPath(path, paint);
            paint.setColor(GREEN);
            canvas.drawCircle(x1, high, pad * .34f, paint);
            canvas.drawCircle(x2, high, pad * .34f, paint);
        }
    }
}
