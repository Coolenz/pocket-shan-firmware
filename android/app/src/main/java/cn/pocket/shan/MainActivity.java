package cn.pocket.shan;

import static cn.pocket.shan.Protocol.*;

import android.Manifest;
import android.annotation.SuppressLint;
import android.app.*;
import android.bluetooth.BluetoothDevice;
import android.content.*;
import android.content.pm.PackageManager;
import android.graphics.*;
import android.graphics.drawable.*;
import android.media.MediaPlayer;
import android.os.*;
import android.provider.Settings;
import android.text.*;
import android.view.*;
import android.widget.*;

import cn.pocket.shan.Controls.Action;
import cn.pocket.shan.Controls.Mode;

import java.io.*;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.text.SimpleDateFormat;
import java.util.*;

@SuppressLint({"MissingPermission", "SetTextI18n"})
public final class MainActivity extends Activity implements Link.Listener, Recorder.Ui {
    static final int INK = Art.INK,
            GREEN = Art.ACCENT,
            MUTED = 0xff53716a,
            WHITE = 0xffffffff,
            PALE = 0xffe3efe8,
            PAPER = 0xfff8f7f2,
            CORAL = 0xffad4934;
    private final Handler main = new Handler(Looper.getMainLooper());
    private Link link;
    private Recorder recorder;
    private State state = new State();
    private final LinearLayout[] tabs = new LinearLayout[4], moods = new LinearLayout[4];
    private final Art[] icons = new Art[4], moodIcons = new Art[4], quadrantIcons = new Art[4];
    private final TextView[] labels = new TextView[4], topics = new TextView[9];
    private final ScrollView[] pages = new ScrollView[4];
    private SettingsPage settings;
    private LinearLayout settingsButtons;
    private DeviceSettings running;
    private DeviceSettings.Guide activeGuide;
    private boolean guideReadPending;
    private long demoActivity;
    private TextView connection,
            small,
            phase,
            panelTitle,
            stats,
            guide,
            remind,
            desc,
            record,
            sync,
            progress,
            feed,
            hint,
            foot,
            noDevice,
            preview,
            caption,
            choice;
    private LinearLayout library, deviceList;
    private LinearLayout topicPanel, reflectionPanel;
    private TextView feedTitle,
            feedSubtitle,
            feedPrompt,
            feedPolicy,
            topicMode,
            reflectionMode,
            explanation,
            reflection,
            confirmReflection;
    private final LinearLayout[] quadrants = new LinearLayout[4];
    private boolean moodManual;
    private Notes.Reading reading = Notes.estimate("");
    private int chosenMood = -1;
    private Art bear, windIcon, soundIcon;
    private EditText share;
    private AlertDialog chooser;
    private final Set<String> seen = new HashSet<>();
    private final Set<String> transcribing = new HashSet<>();
    private int tab, category = -1, valid, seq = -1;
    private boolean demo, manualChoice;
    private String linkText = "未连接";
    private long breathAt = -1, recordAt = -1, remindAt = -1;
    private MediaPlayer player;
    private File playing;
    private String transfer = "";
    private final Controls controls = new Controls();
    private boolean rechecking;
    private final Runnable recheckAudio = () -> link.refreshStatus();
    private final Runnable recheckGuide = () -> {
        if (link.supports(DeviceSettings.ACTIVE_GUIDE) && state.phase != 0 && state.phase != 5
                && (activeGuide == null || activeGuide.mode == DeviceSettings.Guide.IDLE
                        || activeGuide.mode == DeviceSettings.Guide.NOSE))
            link.readSetting(DeviceSettings.ACTIVE_GUIDE);
    };
    private final Runnable tapOnce = () -> perform(controls.single(SystemClock.elapsedRealtime()));
    private final Runnable clock =
            new Runnable() {
                @Override
                public void run() {
                    if (demo) simulate();
                    else if (recording()) render();
                    main.postDelayed(this, demo ? 80 : 300);
                }
            };

    int dp(int v) {
        return v < 0 ? v : Math.round(v * getResources().getDisplayMetrics().density);
    }

    GradientDrawable shape(int color, int corner) {
        GradientDrawable g = new GradientDrawable();
        g.setColor(color);
        g.setCornerRadius(dp(corner));
        return g;
    }

    LinearLayout stack(boolean row) {
        LinearLayout v = new LinearLayout(this);
        v.setOrientation(row ? LinearLayout.HORIZONTAL : LinearLayout.VERTICAL);
        if (row) v.setGravity(Gravity.CENTER_VERTICAL);
        return v;
    }

    <T extends View> T add(LinearLayout box, T v, int w, int h, int top, float weight) {
        LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(dp(w), dp(h), weight);
        lp.topMargin = dp(top);
        box.addView(v, lp);
        return v;
    }

    <T extends View> T add(LinearLayout box, T v, int h, int top) {
        return add(box, v, -1, h, top, 0);
    }

    void space(LinearLayout row, int w) {
        add(row, new View(this), w, 1, 0, 0);
    }

    TextView label(String s, int sp, int color, boolean strong) {
        TextView t = new TextView(this);
        t.setText(s);
        t.setTextSize(sp);
        t.setTextColor(color);
        t.setIncludeFontPadding(false);
        t.setLineSpacing(dp(3), 1);
        if (strong) t.setTypeface(Typeface.DEFAULT, Typeface.BOLD);
        return t;
    }

    LinearLayout card(LinearLayout parent) {
        LinearLayout c = add(parent, stack(false), -2, 14);
        c.setBackground(shape(WHITE, 23));
        c.setPadding(dp(17), dp(17), dp(17), dp(17));
        return c;
    }

    TextView button(String s, boolean primary, View.OnClickListener listener) {
        TextView v = label(s, 15, primary ? WHITE : GREEN, true);
        v.setGravity(Gravity.CENTER);
        v.setBackground(shape(primary ? GREEN : PALE, 16));
        v.setPadding(dp(8), dp(8), dp(8), dp(8));
        v.setOnClickListener(listener);
        v.setForeground(
                new RippleDrawable(
                        android.content.res.ColorStateList.valueOf(0x23000000),
                        null,
                        shape(WHITE, 16)));
        return v;
    }

    void enable(View v, boolean ok) {
        v.setEnabled(ok);
        v.setAlpha(ok ? 1f : .48f);
    }

    private LinearLayout page(FrameLayout area, int index) {
        ScrollView page = pages[index] = new ScrollView(this);
        area.addView(page, new FrameLayout.LayoutParams(-1, -1));
        page.setVerticalScrollBarEnabled(false);
        page.setClipToPadding(false);
        LinearLayout body = stack(false);
        body.setPadding(dp(18), dp(4), dp(18), dp(22));
        page.addView(body, new ScrollView.LayoutParams(-1, -2));
        return body;
    }

    @Override
    public void onCreate(Bundle bundle) {
        super.onCreate(bundle);
        link = new Link(this, this);
        recorder = new Recorder(this, link, this);
        LinearLayout root = stack(false);
        if (Build.VERSION.SDK_INT >= 30) {
            getWindow().setDecorFitsSystemWindows(false);
            root.setOnApplyWindowInsetsListener(
                    (v, in) -> {
                        android.graphics.Insets i =
                                in.getInsets(
                                        WindowInsets.Type.systemBars()
                                                | WindowInsets.Type.displayCutout()
                                                | WindowInsets.Type.ime());
                        v.setPadding(i.left, i.top, i.right, i.bottom);
                        return in;
                    });
        }
        LinearLayout head = add(root, stack(true), 60, 0);
        head.setPadding(dp(20), 0, dp(18), 0);
        add(head, new Art(this, 1, GREEN), 29, 29, 0, 0);
        space(head, 7);
        add(head, label("口袋山", 23, INK, true), 0, -2, 0, 1);
        connection = add(head, button("连接设备", true, v -> devices()), -2, 40, 0, 0);
        connection.setPadding(dp(15), 0, dp(15), 0);
        FrameLayout area = add(root, new FrameLayout(this), -1, 0, 0, 1);
        settingsButtons = add(root, stack(true), -2, 0);
        settings = new SettingsPage(this, page(area, 3), settingsButtons, link);
        home(page(area, 0));
        feedPage(page(area, 1));
        audioPage(page(area, 2));
        LinearLayout bar = add(root, stack(true), 65, 0);
        bar.setBackgroundColor(WHITE);
        for (int i = 0; i < tabs.length; i++) {
            final int n = i;
            LinearLayout cell = tabs[i] = add(bar, stack(false), 0, -1, 0, 1);
            cell.setGravity(Gravity.CENTER);
            icons[i] = add(cell, new Art(this, i == 3 ? 14 : i + 1, MUTED), 26, 26, 0, 0);
            labels[i] =
                    add(
                            cell,
                            label(new String[] {"陪伴", "投喂", "手记", "设置"}[i], 12, MUTED, true),
                            -2,
                            -2,
                            2,
                            0);
            cell.setOnClickListener(v -> select(n));
            cell.setContentDescription(labels[i].getText());
        }
        setContentView(root);
        select(0);
        render();
        refresh();
        onNewIntent(getIntent());
    }

    @Override
    protected void onNewIntent(Intent it) {
        super.onNewIntent(it);
        if (it != null
                && Intent.ACTION_SEND.equals(it.getAction())
                && "text/plain".equals(it.getType())) {
            String s = it.getStringExtra(Intent.EXTRA_TEXT);
            if (s != null) {
                share.setText(s.substring(0, Math.min(s.length(), 4000)));
                select(1);
            }
        }
    }

    @Override
    protected void onStart() {
        super.onStart();
        main.post(clock);
    }

    @Override
    protected void onPause() {
        cancelTap();
        super.onPause();
    }

    @Override
    protected void onStop() {
        super.onStop();
        main.removeCallbacks(clock);
        if (link.scanning() && chooser != null) chooser.dismiss();
    }

    @Override
    protected void onDestroy() {
        main.removeCallbacksAndMessages(null);
        if (chooser != null) chooser.dismiss();
        stopPlay();
        link.close();
        super.onDestroy();
    }

    private void select(int n) {
        cancelTap();
        tab = n;
        settingsButtons.setVisibility(n == 3 ? View.VISIBLE : View.GONE);
        for (int i = 0; i < tabs.length; i++) {
            pages[i].setVisibility(i == n ? View.VISIBLE : View.GONE);
            icons[i].tint(i == n ? GREEN : 0xff83938e);
            labels[i].setTextColor(i == n ? GREEN : MUTED);
            tabs[i].setSelected(i == n);
        }
        if (n != 1) {
            share.clearFocus();
            getSystemService(android.view.inputmethod.InputMethodManager.class)
                    .hideSoftInputFromWindow(share.getWindowToken(), 0);
        }
    }

    private void home(LinearLayout body) {
        FrameLayout scene = add(body, new FrameLayout(this), 286, 2);
        scene.setBackground(shape(PALE, 28));
        scene.setClipToOutline(true);
        bear = new Art(this, 0, GREEN);
        scene.addView(bear, new FrameLayout.LayoutParams(-1, -1));
        bear.setOnClickListener(v -> tap());
        LinearLayout title = stack(false);
        title.setPadding(dp(18), dp(17), 0, 0);
        scene.addView(title, new FrameLayout.LayoutParams(-2, -2));
        phase = add(title, label("", 21, INK, true), -2, 0);
        phase.setAccessibilityLiveRegion(View.ACCESSIBILITY_LIVE_REGION_POLITE);
        small = add(title, label("", 12, INK, false), -2, 4);
        preview = label("", 12, INK, true);
        preview.setBackground(shape(0xdffffef5, 19));
        preview.setPadding(dp(12), dp(7), dp(12), dp(7));
        preview.setOnClickListener(
                v -> {
                    if (demo || !link.online()) demo(!demo);
                    else tap();
                });
        FrameLayout.LayoutParams lp =
                new FrameLayout.LayoutParams(-2, -2, Gravity.BOTTOM | Gravity.CENTER_HORIZONTAL);
        lp.bottomMargin = dp(11);
        scene.addView(preview, lp);
        LinearLayout heads = add(body, stack(true), -2, 20);
        add(heads, label("此刻心情", 18, INK, true), 0, -2, 0, 1);
        caption = add(heads, label("", 12, MUTED, false), -2, -2, 0, 0);
        LinearLayout row = add(body, stack(true), -2, 10);
        for (int i = 0; i < 4; i++) {
            final int idx = i;
            if (i > 0) space(row, 7);
            LinearLayout m = moods[i] = add(row, stack(false), 0, 76, 0, 1);
            m.setGravity(Gravity.CENTER);
            moodIcons[i] = add(m, new Art(this, 10 + i, GREEN), 31, 31, 0, 0);
            add(m, label(MOODS[i], 14, INK, true), -2, -2, 5, 0);
            m.setOnClickListener(v -> moodTap(idx));
        }
        LinearLayout panel = card(body);
        LinearLayout first = add(panel, stack(true), -2, 0);
        windIcon = add(first, new Art(this, 9, GREEN), 25, 25, 0, 0);
        soundIcon = add(first, new Art(this, 6, GREEN), 25, 25, 0, 0);
        space(first, 6);
        panelTitle = add(first, label("", 18, INK, true), 0, -2, 0, 1);
        stats = add(first, label("", 12, MUTED, false), -2, -2, 0, 0);
        desc = add(panel, label("", 13, MUTED, false), -2, 12);
        LinearLayout buttons = add(panel, stack(true), -2, 15);
        guide = add(buttons, button("开始呼吸", true, v -> primaryAction()), 0, 49, 0, 1.25f);
        space(buttons, 9);
        remind =
                add(
                        buttons,
                        button(
                                "提醒一下",
                                false,
                                v -> {
                                    if (showAudio()) select(2);
                                    else perform(Action.REMIND);
                                }),
                        0,
                        49,
                        0,
                        1);
        foot = add(body, label("", 12, MUTED, false), -2, 13);
        foot.setGravity(Gravity.CENTER);
    }

    private void feedPage(LinearLayout body) {
        feedTitle = add(body, label("", 23, INK, true), -2, 8);
        feedSubtitle = add(body, label("", 14, MUTED, false), -2, 7);
        LinearLayout modes = add(body, stack(true), -2, 15);
        topicMode = add(modes, button("收藏投喂", true, v -> setTextMode(false)), 0, 44, 0, 1);
        space(modes, 8);
        reflectionMode = add(modes, button("心情短句", false, v -> setTextMode(true)), 0, 44, 0, 1);
        LinearLayout card = card(body);
        feedPrompt = add(card, label("", 17, INK, true), -2, 0);
        share = add(card, new EditText(this), 98, 12);
        share.setTextSize(16);
        share.setTextColor(INK);
        share.setHintTextColor(0xff80968e);
        share.setGravity(Gravity.TOP);
        share.setBackground(shape(0xfff2f5ef, 14));
        share.setPadding(dp(13), dp(11), dp(13), dp(11));
        share.setFilters(new InputFilter[] {new InputFilter.LengthFilter(4000)});
        share.addTextChangedListener(
                new TextWatcher() {
                    @Override
                    public void beforeTextChanged(CharSequence s, int a, int b, int c) {}

                    @Override
                    public void afterTextChanged(Editable e) {}

                    @Override
                    public void onTextChanged(CharSequence s, int a, int b, int c) {
                        manualChoice = false;
                        choose(Notes.suggest(s.toString()));
                        if (reflectionPanel.getVisibility() == View.VISIBLE) estimate();
                    }
                });
        LinearLayout box = topicPanel = add(card, stack(false), -2, 0);
        LinearLayout head = add(box, stack(true), -2, 18);
        add(head, label("选择主题", 16, INK, true), 0, -2, 0, 1);
        choice = add(head, label("可直接选择", 12, MUTED, false), -2, -2, 0, 0);
        for (int i = 0; i < 3; i++) {
            LinearLayout row = add(box, stack(true), -2, 10);
            for (int j = 0; j < 3; j++) {
                int index = 3 * i + j;
                if (j > 0) space(row, 8);
                TextView topic =
                        topics[index] =
                                add(
                                        row,
                                        button(
                                                CATEGORIES[index],
                                                false,
                                                v -> {
                                                    manualChoice = true;
                                                    choose(index);
                                                }),
                                        0,
                                        43,
                                        0,
                                        1);
                topic.setTextSize(14);
                topic.setPadding(0, 0, 0, 0);
            }
        }
        hint = add(box, label("", 14, MUTED, false), -2, 18);
        feed = add(box, button("确认投喂", true, v -> sendFeed()), 51, 14);
        reflectionPanel = add(card, stack(false), -2, 0);
        explanation = add(reflectionPanel, label("", 14, INK, true), -2, 14);
        reflection = add(reflectionPanel, label("", 13, MUTED, false), -2, 6);
        for (int i = 0; i < 2; i++) {
            LinearLayout row = add(reflectionPanel, stack(true), -2, 9);
            for (int j = 0; j < 2; j++) {
                if (j > 0) space(row, 9);
                int idx = new int[] {0, 1, 3, 2}[i * 2 + j];
                LinearLayout q = quadrants[idx] = add(row, stack(true), 0, 66, 0, 1);
                q.setGravity(Gravity.CENTER);
                quadrantIcons[idx] = add(q, new Art(this, 10 + idx, GREEN), 28, 28, 0, 0);
                space(q, 7);
                LinearLayout content = add(q, stack(false), -2, -2, 0, 0);
                add(content, label(MOODS[idx], 15, INK, true), -2, 0);
                String axes = (j == 0 ? "低愉悦" : "高愉悦") + " · " + (i == 0 ? "高唤醒" : "低唤醒");
                add(content, label(axes, 11, MUTED, false), -2, 3);
                q.setOnClickListener(v -> chooseMood(idx, true));
            }
        }
        confirmReflection =
                add(
                        reflectionPanel,
                        button(
                                "",
                                true,
                                v -> {
                                    if (chosenMood < 0 || !available()) return;
                                    if (!moodTap(chosenMood)) return;
                                    error((demo ? "演示心情 · " : "已请求同步 · ") + MOODS[chosenMood]);
                                    select(0);
                                }),
                        51,
                        14);
        feedPolicy = add(body, label("", 13, MUTED, false), -2, 12);
        choose(-1);
        setTextMode(false);
    }

    private void setTextMode(boolean feeling) {
        topicPanel.setVisibility(feeling ? View.GONE : View.VISIBLE);
        reflectionPanel.setVisibility(feeling ? View.VISIBLE : View.GONE);
        topicMode.setTextColor(feeling ? GREEN : WHITE);
        reflectionMode.setTextColor(feeling ? WHITE : GREEN);
        topicMode.setBackground(shape(feeling ? PALE : GREEN, 16));
        reflectionMode.setBackground(shape(feeling ? GREEN : PALE, 16));
        feedTitle.setText(feeling ? "今天的心情，是什么颜色？" : "把喜欢的内容，喂给小山");
        feedSubtitle.setText(feeling ? "从你分享或写下的文字中找线索，推荐一种灯色。" : "在知乎分享文字到口袋山，或粘贴标题和摘录。");
        feedPrompt.setText(feeling ? "写一句近况" : "今天读到了什么？");
        share.setHint(feeling ? "例如，今天连开了几场会，只想歇一会儿。" : "例如，沿着河边散步，感到安静又放松");
        feedPolicy.setText(
                feeling
                        ? "仅用文字线索在本机估计。唤醒度指情绪的活跃程度。可点选调整，确认后只同步心情参数和灯色。"
                        : "内容只在手机上匹配关键词。分享链接不抓取正文，也不会读取浏览记录。");
        if (feeling) estimate();
    }

    private void estimate() {
        reading = Notes.estimate(share.getText().toString());
        chooseMood(reading.mood, false);
    }

    private void chooseMood(int idx, boolean manual) {
        chosenMood = idx;
        moodManual = manual;
        for (int i = 0; i < 4; i++) {
            boolean selected = i == idx;
            GradientDrawable bg =
                    shape((settings.color(i) & 0xffffff) | (selected ? 0x46000000 : 0x20000000), 15);
            if (selected) bg.setStroke(dp(2), GREEN);
            quadrants[i].setBackground(bg);
            quadrants[i].setSelected(selected);
        }
        explanation.setText(
                reading.mood < 0
                        ? reading.clues
                        : "「" + reading.clues + "」  →  " + MOODS[reading.mood]);
        reflection.setText(
                idx < 0
                        ? "按愉悦度和唤醒度，从四种心情中选择"
                        : (manual ? "手动选择" : "文字估计")
                                + "    愉悦度"
                                + (PROFILES[idx][0] < 0 ? "低" : "高")
                                + "  ×  唤醒度"
                                + (PROFILES[idx][1] > 500 ? "高" : "低"));
        enable(confirmReflection, idx >= 0);
        updateConfirmation();
    }

    private void updateConfirmation() {
        confirmReflection.setText(
                chosenMood < 0 ? "请先选择心情" : (demo ? "演示 · " : "确认同步 · ") + MOODS[chosenMood]);
    }

    private void choose(int index) {
        category = index;
        for (int i = 0; i < 9; i++) {
            boolean selected = i == index;
            topics[i].setTextColor(selected ? WHITE : GREEN);
            topics[i].setBackground(shape(selected ? GREEN : PALE, 12));
        }
        choice.setText(index < 0 ? "可直接选择" : manualChoice ? "手动选择" : "本机推荐 · 可修改");
        hint.setText(index < 0 ? "选一个主题，预览对应的心情色" : "投喂后  →  " + MOODS[FEEDS[index]]);
        enable(feed, index >= 0);
    }

    private void sendFeed() {
        if (category < 0 || !available()) return;
        if (demo) changeMood(FEEDS[category]);
        else link.command(bytes(1, 5, category));
        error(demo ? "演示投喂 · " + CATEGORIES[category] : "已请求投喂 · " + CATEGORIES[category]);
        select(0);
    }

    private void audioPage(LinearLayout body) {
        add(body, label("声音手记", 24, INK, true), -2, 11);
        add(body, label("留下想法，也记住那一刻的心情。", 14, MUTED, false), -2, 6);
        LinearLayout box = card(body);
        LinearLayout head = add(box, stack(true), -2, 0);
        add(head, new Art(this, 6, GREEN), 28, 28, 0, 0);
        space(head, 8);
        noDevice = add(head, label("", 16, INK, true), 0, -2, 0, 1);
        progress = add(box, label("", 13, MUTED, false), -2, 11);
        LinearLayout row = add(box, stack(true), -2, 16);
        record = add(row, button("开始录音", true, v -> toggleRecord()), 0, 50, 0, 1);
        space(row, 10);
        sync = add(row, button("设备录音", false, v -> deviceFiles()), 0, 50, 0, 1);
        add(box, label("小山录音时，保持蓝牙连接和应用打开。手机会同步接收声音，录完后在本机转写。", 13, MUTED, false), -2, 12);
        add(body, label("我的手记", 18, INK, true), -2, 20);
        library = add(body, stack(false), -2, 0);
        TextView license = add(body, label("离线识别与开源许可", 13, MUTED, false), 42, 12);
        license.setGravity(Gravity.CENTER);
        license.setOnClickListener(v -> license());
    }

    private void license() {
        try (InputStream in = getResources().openRawResource(R.raw.credits);
                InputStream license = getAssets().open("LICENSE-2.0.txt")) {
            ByteArrayOutputStream out = new ByteArrayOutputStream();
            byte[] b = new byte[4096];
            int n;
            for (InputStream s : new InputStream[] {in, license}) {
                while ((n = s.read(b)) > 0) out.write(b, 0, n);
                out.write(10);
            }
            new AlertDialog.Builder(this)
                    .setTitle("离线识别与开源许可")
                    .setMessage(new String(out.toByteArray(), StandardCharsets.UTF_8))
                    .setPositiveButton("关闭", null)
                    .show();
        } catch (IOException e) {
            error("许可文件读取失败");
        }
    }

    private void deviceFiles() {
        if (recorder.busy() || recorder.status == null) return;
        recorder.list(
                ids -> {
                    if (ids.isEmpty() || isFinishing() || isDestroyed()) return;
                    String[] choices = new String[ids.size()];
                    for (int i = 0; i < choices.length; i++)
                        choices[i] = "录音 " + ids.get(i) + (i == 0 ? "   ·   最新" : "");
                    String device = link.deviceId();
                    new AlertDialog.Builder(this)
                            .setTitle("点选录音，保存至手机")
                            .setItems(
                                    choices,
                                    (d, i) -> {
                                        if (link.online() && device.equals(link.deviceId()))
                                            recorder.receive(ids.get(i));
                                    })
                            .setNegativeButton("取消", null)
                            .show();
                });
    }

    @Override
    public void progress(String msg) {
        transfer = msg;
        render();
    }

    @Override
    public void saved(File f) {
        if (!recorder.prefs.contains(Recorder.key(f) + ":text")) transcribe(f);
        else refresh();
    }

    private void transcribe(File f) {
        if (!transcribing.add(Recorder.key(f))) return;
        refresh();
        Speech.run(
                this,
                f,
                message -> {
                    transcribing.remove(Recorder.key(f));
                    if (isDestroyed()) return;
                    error(message);
                    refresh();
                });
    }

    private void stopPlay() {
        if (player != null) player.release();
        player = null;
        playing = null;
    }

    private void play(File f) {
        boolean stop = f.equals(playing);
        stopPlay();
        if (!stop) {
            try {
                playing = f;
                player = new MediaPlayer();
                player.setDataSource(f.getAbsolutePath());
                player.setOnPreparedListener(
                        p -> {
                            if (p == player) p.start();
                        });
                player.setOnCompletionListener(
                        p -> {
                            if (p == player) {
                                stopPlay();
                                refresh();
                            }
                        });
                player.setOnErrorListener(
                        (p, what, extra) -> {
                            if (p == player) {
                                stopPlay();
                                refresh();
                                error("无法播放此录音");
                            }
                            return true;
                        });
                player.prepareAsync();
            } catch (Exception e) {
                stopPlay();
                error("无法打开录音");
            }
        }
        refresh();
    }

    private void refresh() {
        library.removeAllViews();
        List<File> files = recorder.all();
        if (files.isEmpty()) {
            LinearLayout box = card(library);
            box.setGravity(Gravity.CENTER);
            add(box, new Art(this, 6, GREEN), 42, 42, 15, 0);
            TextView line = add(box, label("还没有声音手记", 16, INK, true), -2, 12);
            line.setGravity(Gravity.CENTER);
            TextView sub = add(box, label("长按实体鼻键 1 秒录音，松开保存", 13, MUTED, false), -2, 7);
            sub.setGravity(Gravity.CENTER);
            add(box, new View(this), 16, 0);
        }
        for (File file : files) {
            String key = Recorder.key(file);
            SharedPreferences p = recorder.prefs;
            int mood = p.getInt(key + ":emotion", -1), seconds = p.getInt(key + ":seconds", 0);
            String day =
                    new SimpleDateFormat("MM 月 dd 日   HH:mm", Locale.CHINA)
                            .format(new Date(file.lastModified()));
            LinearLayout box = card(library);
            LinearLayout top = add(box, stack(true), -2, 0);
            add(
                    top,
                    label(day + (seconds > 0 ? "   ·   " + seconds + " 秒" : ""), 14, INK, true),
                    0,
                    -2,
                    0,
                    1);
            if (mood >= 0 && mood < 4) {
                add(top, new Art(this, 10 + mood, INK), 22, 22, 0, 0);
                space(top, 5);
                add(top, label(MOODS[mood], 13, MUTED, false), -2, -2, 0, 0);
            }
            String transcript = p.getString(key + ":text", "");
            if (!transcript.isEmpty()) {
                add(box, label("摘要", 13, GREEN, true), -2, 15);
                add(box, label(p.getString(key + ":summary", ""), 17, INK, true), -2, 6);
                String kw = p.getString(key + ":keywords", "");
                if (!kw.isEmpty()) add(box, label(kw, 13, GREEN, false), -2, 9);
                add(box, label("转写原文", 13, MUTED, true), -2, 15);
                TextView text = add(box, label(transcript, 15, INK, false), -2, 5);
                text.setTextIsSelectable(true);
            }
            LinearLayout buttons = add(box, stack(true), -2, 15);
            add(
                    buttons,
                    button(file.equals(playing) ? "停止播放" : "播放", false, v -> play(file)),
                    0,
                    44,
                    0,
                    1);
            space(buttons, 9);
            boolean running = transcribing.contains(key);
            TextView run =
                    add(
                            buttons,
                            button(
                                    running ? "转写中…" : transcript.isEmpty() ? "离线转写" : "重新转写",
                                    false,
                                    v -> transcribe(file)),
                            0,
                            44,
                            0,
                            1.4f);
            enable(run, !running);
            space(buttons, 8);
            TextView remove = add(buttons, label("移除", 13, CORAL, true), 46, 44, 0, 0);
            remove.setGravity(Gravity.CENTER);
            enable(remove, !running);
            remove.setOnClickListener(
                    v -> {
                        if (recorder.busy()) {
                            error("请等待设备回执");
                            return;
                        }
                        new AlertDialog.Builder(this)
                                .setTitle("从手机移除？")
                                .setMessage("手机中的原录音和手记会一起移除。设备中的原文件保持不变。")
                                .setNegativeButton("取消", null)
                                .setPositiveButton(
                                        "移除",
                                        (d, i) -> {
                                            if (recorder.busy()) {
                                                error("请等待设备回执");
                                                return;
                                            }
                                            if (file.equals(playing)) stopPlay();
                                            try {
                                                Files.delete(file.toPath());
                                                SharedPreferences.Editor edit = p.edit();
                                                for (String suffix :
                                                        new String[] {
                                                            "text",
                                                            "summary",
                                                            "keywords",
                                                            "seconds",
                                                            "emotion"
                                                        }) edit.remove(key + ":" + suffix);
                                                edit.apply();
                                                refresh();
                                            } catch (IOException e) {
                                                error("未能移除，请重试");
                                            }
                                        })
                                .show();
                    });
        }
    }

    private void devices() {
        cancelTap();
        if (link.online() || linkText.contains("连") && !linkText.equals("未连接")) {
            new AlertDialog.Builder(this)
                    .setTitle("断开口袋山？")
                    .setMessage("中断的录音传输会保留进度。")
                    .setNegativeButton("取消", null)
                    .setPositiveButton("断开", (d, i) -> link.close())
                    .show();
            return;
        }
        String[] permissions =
                Build.VERSION.SDK_INT >= 31
                        ? new String[] {
                            Manifest.permission.BLUETOOTH_SCAN,
                            Manifest.permission.BLUETOOTH_CONNECT
                        }
                        : new String[] {Manifest.permission.ACCESS_FINE_LOCATION};
        for (String permission : permissions)
            if (checkSelfPermission(permission) != PackageManager.PERMISSION_GRANTED) {
                requestPermissions(permissions, 120);
                return;
            }
        if (!link.enabled()) {
            new AlertDialog.Builder(this)
                    .setTitle("请打开手机蓝牙")
                    .setMessage("如手机不支持低功耗蓝牙，可在首页体验演示。")
                    .setPositiveButton(
                            "蓝牙设置",
                            (d, i) -> startActivity(new Intent(Settings.ACTION_BLUETOOTH_SETTINGS)))
                    .setNegativeButton("取消", null)
                    .show();
            return;
        }
        if (demo) demo(false);
        seen.clear();
        deviceList = stack(false);
        deviceList.setPadding(dp(20), dp(8), dp(20), dp(8));
        add(deviceList, label("靠近小山。短按鼻键会唤醒蓝牙并开始 90 秒呼吸，再按一下可停止练习。如果网页已连接，请先断开。", 14, MUTED, false), -2, 0);
        chooser =
                new AlertDialog.Builder(this)
                        .setTitle("附近的口袋山")
                        .setView(deviceList)
                        .setNegativeButton("关闭", null)
                        .setPositiveButton("重新扫描", null)
                        .create();
        chooser.setOnDismissListener(
                d -> {
                    link.stopScan();
                    if (linkText.equals("搜索中")) connection("未连接", false);
                });
        chooser.show();
        chooser.getButton(AlertDialog.BUTTON_POSITIVE)
                .setOnClickListener(
                        v -> {
                            deviceList.removeViews(1, deviceList.getChildCount() - 1);
                            seen.clear();
                            link.scan();
                        });
        link.scan();
    }

    @Override
    public void onRequestPermissionsResult(int req, String[] p, int[] results) {
        super.onRequestPermissionsResult(req, p, results);
        if (req == 120) {
            for (int n : results)
                if (n != PackageManager.PERMISSION_GRANTED) {
                    error("扫描需要附近设备权限，请在系统设置中允许");
                    return;
                }
            if (results.length == p.length && results.length > 0) devices();
        }
    }

    @Override
    public void found(BluetoothDevice dev, int rssi) {
        if (chooser == null || !chooser.isShowing() || !seen.add(dev.getAddress())) return;
        String addr = dev.getAddress();
        add(
                deviceList,
                button(
                        "Zhihu-S3   ·   "
                                + addr.substring(addr.length() - 5)
                                + "   "
                                + rssi
                                + " dBm",
                        false,
                        v -> {
                            chooser.dismiss();
                            link.connect(dev);
                        }),
                52,
                12);
    }

    @Override
    public void connection(String text, boolean online) {
        linkText = text;
        settings.reset(false);
        running = null;
        activeGuide = null;
        guideReadPending = false;
        main.removeCallbacks(recheckGuide);
        if (!online) {
            recorder.reset();
            state = new State();
            transfer = "";
            valid = 0;
            seq = -1;
            recordAt = -1;
            resetControls();
            if (chooser != null
                    && chooser.isShowing()
                    && text.equals("未连接")
                    && seen.isEmpty()
                    && deviceList.getChildCount() == 1)
                add(deviceList, label("未发现设备，请确认蓝牙权限及设备电源。", 14, CORAL, false), -2, 14);
        }
        settingsChanged();
    }

    @Override
    public void error(String text) {
        if (!isDestroyed()) Toast.makeText(this, text, Toast.LENGTH_SHORT).show();
    }

    @Override
    public void receive(int id, byte[] b) {
        if (id == Recorder.LIVE) {
            recorder.onLive(b);
            return;
        }
        if (id == DeviceSettings.LIGHT || id == DeviceSettings.PALETTE) {
            settings.receive(id, b);
            return;
        }
        if (id == DeviceSettings.ACTIVE_GUIDE) {
            DeviceSettings.Guide guide = DeviceSettings.Guide.decode(b);
            if (guide != null) {
                activeGuide = guide;
                if (guide.mode != DeviceSettings.Guide.IDLE) {
                    main.removeCallbacks(recheckGuide);
                    if (guide.mode == DeviceSettings.Guide.NOSE)
                        main.postDelayed(recheckGuide, 1900);
                }
            }
            render();
            return;
        }
        if (id == 0x10) {
            State next = State.decode(b);
            if (next == null) return;
            if (next.count < state.count || next.phase == 1 && state.phase != 1) valid = 0;
            if (next.phase == 0 || next.phase == 5) {
                if (state.phase != next.phase) activeGuide = null;
                running = null;
                guideReadPending = false;
                main.removeCallbacks(recheckGuide);
            } else {
                // 001A may arrive either side of the phase change on 0010.
                if (!link.supports(DeviceSettings.ACTIVE_GUIDE)) {
                    if (state.phase == 0 && settings.lightReady()) running = settings.light();
                } else if (!guideReadPending
                        && (activeGuide == null || activeGuide.mode == DeviceSettings.Guide.IDLE)) {
                    guideReadPending = true;
                    main.postDelayed(recheckGuide, 750);
                }
            }
            state = next;
        } else if (id == 3 && b.length == 9 && u(b, 0) == 1) {
            int n = u16(b, 7);
            if (n != seq) {
                seq = n;
                if (u(b, 2) == 1) valid++;
            }
        } else if (id == 0x13) {
            Status report = Status.decode(b);
            if (report == null) return;
            String rejected = controls.rejectRecording(report);
            recorder.notifyStatus(report);
            if (rejected != null) {
                transfer = rejected;
                error(rejected);
            }
        }
        controls.observe(state, recorder.status, SystemClock.elapsedRealtime());
        Status audio = recorder.status;
        boolean disagree =
                audio != null
                        && !audio.usb
                        && state.recording() != (audio.recording || audio.stopping);
        if (disagree != rechecking) {
            rechecking = disagree;
            if (disagree) main.postDelayed(recheckAudio, 900);
            else main.removeCallbacks(recheckAudio);
        }
        if (recording() && recordAt < 0) {
            recordAt = SystemClock.elapsedRealtime();
            if (!recorder.busy()) transfer = "";
        }
        if (!recording()) recordAt = -1;
        render();
    }

    private boolean recording() {
        return controls.mode() == Mode.RECORDING;
    }

    private boolean showAudio() {
        Controls.Request request = controls.pending();
        return recording()
                || controls.mode() == Mode.SAVING
                || controls.mode() == Mode.USB
                || request != null && request.action == Action.START_RECORD;
    }

    private boolean available() {
        if (!demo && !link.online()) {
            if (linkText.equals("未连接")) devices();
            else error("请等待蓝牙连接完成");
            return false;
        }
        return true;
    }

    void demo(boolean on) {
        if (link.online() || !linkText.equals("未连接")) return;
        demo = on;
        updateConfirmation();
        breathAt = recordAt = remindAt = -1;
        valid = 0;
        resetControls();
        state = new State();
        running = null;
        settings.reset(on);
        settingsChanged();
        if (on) simulate();
    }

    private void cancelTap() {
        main.removeCallbacks(tapOnce);
        if (controls.waitingForSecondTap()) {
            controls.cancelTap();
            render();
        }
    }

    private void resetControls() {
        cancelTap();
        main.removeCallbacks(recheckAudio);
        rechecking = false;
        controls.reset();
    }

    private void tap() {
        if (!available()) return;
        main.removeCallbacks(tapOnce);
        Action action = controls.tap(SystemClock.elapsedRealtime());
        if (action == Action.WAIT) main.postDelayed(tapOnce, Controls.DOUBLE_MS);
        else perform(action);
        render();
    }

    private void changeMood(int i) {
        demoActivity = SystemClock.elapsedRealtime();
        state.emotion = i;
        state.rgb = settings.color(i);
        render();
    }

    private boolean moodTap(int i) {
        cancelTap();
        if (!available()) return false;
        if (demo) changeMood(i);
        else if (link.supports(DeviceSettings.PALETTE) && !settings.paletteReady()) {
            error("正在等待灯色确认，请稍后重试或到设置中重新读取");
            return false;
        } else link.command(mood(i, settings.color(i)));
        return true;
    }

    private void primaryAction() {
        if (recording()) perform(Action.STOP_RECORD);
        else perform(state.phase == 0 ? Action.START_GUIDE : Action.STOP_GUIDE);
    }

    private void toggleRecord() {
        perform(recording() ? Action.STOP_RECORD : Action.START_RECORD);
    }

    private void perform(Action action) {
        if (action == Action.NONE || !available()) return;
        cancelTap();
        if (action == Action.START_RECORD && !demo && !Controls.canRecord(recorder.status)) {
            error(Controls.unavailable(recorder.status));
            return;
        }
        long now = SystemClock.elapsedRealtime();
        Controls.Request request = controls.begin(action, now);
        if (request == null) return;
        if (demo) {
            demoActivity = now;
            remindAt = -1;
            switch (action) {
                case START_GUIDE -> {
                    breathAt = now;
                    running = settings.light();
                }
                case STOP_GUIDE -> {
                    breathAt = -1;
                    running = null;
                }
                case START_RECORD -> recordAt = now;
                case STOP_RECORD -> recordAt = -1;
                case REMIND -> remindAt = now;
            }
            simulate();
            if (action == Action.STOP_RECORD) error("演示结束，未采集声音");
            return;
        }
        byte[] data =
                switch (action) {
                    case START_GUIDE -> command(2);
                    case STOP_GUIDE -> command(3);
                    case START_RECORD -> record(recorder.status.limit);
                    case STOP_RECORD -> command(13);
                    case REMIND -> command(4);
                    default -> throw new IllegalArgumentException();
                };
        render();
        link.command(
                data,
                () -> controls.dispatch(request),
                ok -> {
                    if (controls.pending() != request) return;
                    if (!ok) {
                        controls.failed(request);
                        error("设备未接受指令");
                        render();
                        return;
                    }
                    // Read once if a notification was lost. Never replay an unconfirmed command.
                    main.postDelayed(
                            () -> {
                                if (controls.pending() == request) link.refreshStatus();
                            },
                            900);
                    main.postDelayed(
                            () -> {
                                if (controls.failed(request)) {
                                    error("设备未确认，请核对小山状态");
                                    render();
                                }
                            },
                            3200);
                });
    }

    private void simulate() {
        long now = SystemClock.elapsedRealtime();
        state.flags = 0;
        state.phase = 0;
        state.remaining = 0;
        state.brightness = settings.light().get(DeviceSettings.NORMAL);
        state.rgb = settings.color(state.emotion);
        if (recordAt >= 0 || breathAt >= 0 || remindAt >= 0) demoActivity = now;
        if (recordAt >= 0) {
            if (now - recordAt >= 60000) {
                recordAt = -1;
                error("演示结束，未采集声音");
            } else {
                state.flags = 32;
                state.rgb = WHITE;
                state.brightness = Controls.recordLight(now - recordAt);
            }
        } else if (breathAt >= 0) {
            running.simulate(state, now - breathAt, settings.light());
        } else if (remindAt >= 0) {
            long ms = now - remindAt;
            if (ms >= 4000) remindAt = -1;
            else {
                state.flags = 8;
                state.brightness = ms < 2000 ? 100 : 0;
            }
        } else if (now - demoActivity >= 10000) {
            state.flags = 128;
            state.brightness = settings.light().get(DeviceSettings.STANDBY);
        }
        controls.observe(state, null, now);
        render();
    }

    void settingsChanged() {
        demoActivity = SystemClock.elapsedRealtime();
        for (int i = 0; i < moods.length; i++) {
            moods[i].setBackground(null);
            moodIcons[i].tint(settings.color(i));
            quadrantIcons[i].tint(settings.color(i));
        }
        chooseMood(chosenMood, moodManual);
        render();
    }

    private void render() {
        if (connection == null || isDestroyed()) return;
        boolean live = link.online(),
                active = live || demo,
                rec = recording(),
                saving = controls.mode() == Mode.SAVING,
                usb = controls.mode() == Mode.USB,
                connecting = !active && !linkText.equals("未连接"),
                breath = state.phase != 0,
                reminder = (state.flags & 8) != 0;
        Controls.Request request = controls.pending();
        boolean ready = !saving && !usb && !connecting && request == null;
        String busyLabel =
                request != null
                        ? request.action.label
                        : saving ? "正在保存录音" : usb ? "USB 录音中" : connecting ? linkText : "";
        String elapsed =
                recordAt < 0
                        ? ""
                        : Math.max(0, (SystemClock.elapsedRealtime() - recordAt) / 1000) + " 秒";
        connection.setText(linkText.equals("未连接") ? "连接设备" : linkText);
        String phaseLabel =
                !ready
                        ? busyLabel
                        : !active
                                ? "歇一会儿"
                                : rec
                                        ? "录音中"
                                        : reminder
                                                ? "休息提醒"
                                                : breath
                                                        ? PHASES[state.phase]
                                                        : MOODS[state.emotion] + "时光";
        if (!TextUtils.equals(phase.getText(), phaseLabel)) phase.setText(phaseLabel);
        String clockText = String.format(Locale.CHINA, "%.1f 秒", state.remaining / 1000f);
        small.setText(
                controls.waitingForSecondTap() ? "1 秒内再点一下可录音"
                : !ready
                        ? (connecting ? "连接完成后再操作" : "请稍候")
                        : !active
                                ? "今天，感觉怎么样？"
                                : rec
                                        ? elapsed
                                        : breath
                                                ? clockText
                                                : reminder
                                                        ? "慢慢来，不着急"
                                                        : demo
                                                                ? ((state.flags & 128) != 0 ? "演示待机中" : "手机演示中")
                                                                : state.mock()
                                                                        ? "模拟固件"
                                                                        : (state.flags & 128) != 0
                                                                                ? "小山待机中"
                                                                                : "小山在听");
        String gesture = rec ? "轻点小山结束录音" : breath ? "轻点小山结束练习" : "单击持续呼吸  ·  双击录音";
        preview.setText(demo ? "演示模式   ·   退出" : !ready ? busyLabel : live ? gesture : "先体验一下   →");
        preview.setEnabled(ready || demo);
        String description = !ready ? busyLabel : active ? gesture : "连接小山";
        if (!TextUtils.equals(bear.getContentDescription(), description))
            bear.setContentDescription(description);
        bear.setEnabled(ready);
        bear.show(rec ? WHITE : state.rgb, state.brightness, breath || rec);
        caption.setText(active ? MOODS[state.emotion] + "  ·  亮度 " + state.brightness + "%" : "连接后同步灯色");
        for (int i = 0; i < 4; i++) {
            enable(moods[i], !connecting);
            boolean selected = active && state.emotion == i;
            if (moods[i].getBackground() != null && moods[i].isSelected() == selected) continue;
            moods[i].setSelected(selected);
            GradientDrawable g = shape(selected ? (settings.color(i) & 0xffffff) | 0x40000000 : WHITE, 18);
            if (selected) g.setStroke(dp(2), GREEN);
            moods[i].setBackground(g);
        }
        boolean audio = showAudio();
        windIcon.setVisibility(audio ? View.GONE : View.VISIBLE);
        soundIcon.setVisibility(audio ? View.VISIBLE : View.GONE);
        DeviceSettings.Guide actual = live && breath && state.phase != 5 && activeGuide != null
                && activeGuide.mode != DeviceSettings.Guide.IDLE ? activeGuide : null;
        boolean timed = actual != null && actual.mode == DeviceSettings.Guide.NOSE;
        panelTitle.setText(audio ? "声音手记" : actual != null ? actual.title() : "呼吸练习");
        String rhythm = actual != null ? actual.rhythm() : running != null ? running.rhythm()
                : settings.light().rhythm();
        boolean unknownCycle = breath && actual == null && running == null;
        boolean unread = live && link.supports(DeviceSettings.LIGHT) && !settings.lightReady();
        desc.setText(
                !audio
                        ? (unknownCycle ? "跟随小山的灯光呼吸"
                                : !breath && unread ? "尚未读到节奏，请到设置中查看"
                                : "准备 2 秒    " + rhythm)
                        : demo
                                ? "轻点屏幕上的小山或下方按钮结束演示"
                                : usb
                                        ? "请从连接的电脑结束 USB 录音"
                                        : saving ? "保存后可在声音手记中查看"
                                                : transfer.isEmpty() ? "轻点屏幕上的小山或下方按钮结束录音" : transfer);
        String counts = state.count + " 轮  ·  有效 " + valid + " 次";
        stats.setText(
                audio
                        ? (demo ? "演示中" : elapsed)
                        : !active
                                ? "4  ·  2  ·  6"
                                : demo
                                        ? "已完成 " + state.count + " 轮"
                                        : timed ? actual.countdown() : counts);
        guide.setText(!ready ? busyLabel : rec ? "结束录音" : breath ? "结束练习" : "开始呼吸");
        enable(guide, ready && state.phase != 5);
        remind.setText(audio ? "查看手记" : reminder ? "提醒中" : "提醒一下");
        enable(remind, audio || ready && !breath && !reminder);
        foot.setText(
                demo
                        ? "仅演示灯光与节奏，不采集声音或计入记录"
                        : !live ? "点按小山，或通过蓝牙连接 Zhihu-S3"
                        : timed ? counts + "（本次连接）  ·  单击实体鼻键结束"
                        : rec ? "用实体鼻键长按启动的录音，松开即可保存"
                        : breath ? "单击实体鼻键结束练习  ·  有效次数仅统计本次连接"
                        : audio ? "" : "实体鼻键单击呼吸 90 秒，长按 1 秒录音，松开保存");
        record.setText(!ready ? busyLabel : rec ? "结束录音" : demo ? "演示录音" : "开始录音");
        Status a = recorder.status;
        noDevice.setText(
                !ready
                        ? busyLabel
                        : rec
                                ? "录音中   " + elapsed
                                : demo
                                        ? "手机演示，不采集声音"
                                        : !live
                                                ? "请先连接小山"
                                                : !Controls.canRecord(a)
                                                        ? Controls.unavailable(a)
                                                        : "单条最长 " + a.limit + " 秒");
        progress.setText(
                !transfer.isEmpty() ? transfer : a == null ? "录音与手记仅保存在本机" : a.count + " 条设备录音");
        enable(
                sync,
                ready && !rec && live && a != null && !a.busy && !recorder.busy() && a.count > 0);
        enable(
                record,
                ready
                        && (rec
                                || (!breath && (!live || Controls.canRecord(a)))));
        getWindow().getDecorView().setKeepScreenOn(rec || saving || breath || recorder.busy());
    }
}
