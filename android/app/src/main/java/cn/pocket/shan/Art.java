package cn.pocket.shan;

import android.content.Context;
import android.graphics.*;
import android.view.View;

/**
 * Original mountain and bear illustration. The belly follows the brightness reported by the board.
 */
final class Art extends View {
    static final int INK = 0xff173f37, ACCENT = 0xff176655;
    private final Paint p = new Paint(Paint.ANTI_ALIAS_FLAG);
    private final Path shaft = new Path();
    private final int kind;
    private int color;
    private int glow = 65, light = Protocol.COLORS[2];
    private boolean active;

    public Art(Context ctx) {
        this(ctx, 0, ACCENT);
    }

    Art(Context ctx, int k, int c) {
        super(ctx);
        kind = k;
        color = k >= 10 && k < 14 ? Protocol.COLORS[k - 10] : c;
    }

    void tint(int c) {
        color = c;
        invalidate();
    }

    void show(int rgb, int brightness, boolean active) {
        if (rgb == light && brightness == glow && this.active == active) return;
        this.light = rgb;
        this.glow = Math.max(0, Math.min(100, brightness));
        this.active = active;
        invalidate();
    }

    private void fill(int c) {
        p.setStyle(Paint.Style.FILL);
        p.setShader(null);
        p.setColor(c);
    }

    private void stroke(int c, float w) {
        fill(c);
        p.setStyle(Paint.Style.STROKE);
        p.setStrokeCap(Paint.Cap.ROUND);
        p.setStrokeJoin(Paint.Join.ROUND);
        p.setStrokeWidth(w);
    }

    private void circle(Canvas c, int color, float x, float y, float r) {
        fill(color);
        c.drawCircle(x, y, r, p);
    }

    private void oval(Canvas c, int color, float x, float y, float w, float h) {
        fill(color);
        c.drawOval(x - w, y - h, x + w, y + h, p);
    }

    private void pill(Canvas c, int color, float x, float y, float w, float h) {
        fill(color);
        c.drawRoundRect(x, y, x + w, y + h, h / 2, h / 2, p);
    }

    private void line(Canvas c, float... a) {
        Path path = shaft;
        path.rewind();
        path.moveTo(a[0], a[1]);
        for (int i = 2; i < a.length; i += 2) path.lineTo(a[i], a[i + 1]);
        c.drawPath(path, p);
    }

    @Override
    protected void onDraw(Canvas c) {
        float w = getWidth(), h = getHeight();
        if (kind == 0) {
            scene(c, w, h);
            return;
        }
        c.scale(w / 32, h / 32);
        stroke(color, 2.3f);
        switch (kind) {
            case 1: // mountains
                line(c, 2, 25, 13, 6, 24, 25, 2, 25);
                line(c, 18, 15, 22, 10, 30, 25, 23, 25);
                line(c, 9, 14, 13, 16, 17, 14);
                break;
            case 2: // leaf
                Path a = shaft;
                a.rewind();
                a.moveTo(7, 24);
                a.cubicTo(0, 4, 20, 7, 27, 4);
                a.cubicTo(27, 17, 25, 29, 7, 24);
                c.drawPath(a, p);
                line(c, 4, 28, 19, 13);
                break;
            case 3: // notebook
                c.drawRoundRect(6, 4, 26, 28, 4, 4, p);
                line(c, 12, 4, 12, 28);
                line(c, 16, 12, 21, 12);
                line(c, 16, 17, 20, 17);
                break;
            case 4: // bluetooth
                line(c, 8, 9, 23, 22, 15, 29, 15, 3, 23, 10, 8, 23);
                break;
            case 5:
                line(c, 4, 16, 28, 16);
                line(c, 19, 7, 28, 16, 19, 25);
                break;
            case 6: // sound
                for (int x = 4; x < 31; x += 6) {
                    int d = x == 16 ? 11 : x == 4 || x == 28 ? 3 : 7;
                    line(c, x, 16 - d, x, 16 + d);
                }
                break;
            case 7:
                fill(color);
                line(c, 10, 5, 26, 16, 10, 27, 10, 5);
                break;
            case 8:
                c.drawCircle(16, 16, 12, p);
                line(c, 16, 9, 16, 16, 21, 19);
                break;
            case 9: // wind
                line(c, 4, 12, 15, 12);
                c.drawArc(8, 5, 15, 12, 90, -220, false, p);
                line(c, 7, 17, 24, 17);
                c.drawArc(20, 9, 28, 17, 90, -245, false, p);
                line(c, 4, 22, 17, 22);
                c.drawArc(14, 22, 20, 28, -90, 190, false, p);
                break;
            case 14: // settings
                line(c, 4, 8, 28, 8);
                line(c, 4, 16, 28, 16);
                line(c, 4, 24, 28, 24);
                for (int i = 0; i < 3; i++) {
                    int x = i == 1 ? 21 : 11, y = 8 + 8 * i;
                    circle(c, color, x, y, 4);
                    circle(c, Color.WHITE, x, y, 1.8f);
                }
                break;
            default:
                face(c, kind - 10);
        }
    }

    private void face(Canvas c, int i) {
        circle(c, color, 16, 16, 15);
        int d = Color.luminance(color) > .22f ? 0xff203b3b : Color.WHITE;
        if (Color.luminance(color) > .85f) {
            stroke(0xff89a39b, 1.2f);
            c.drawCircle(16, 16, 15, p);
        }
        if (i == 3) {
            stroke(d, 1.9f);
            line(c, 8, 14, 12, 15);
            line(c, 20, 15, 24, 14);
        } else {
            oval(c, d, 11, 14, 1.45f, 2.2f);
            oval(c, d, 21, 14, 1.45f, 2.2f);
        }
        stroke(d, 1.8f);
        if (i == 0) c.drawArc(12, 20, 20, 25, 210, 120, false, p);
        if (i == 1) {
            fill(d);
            c.drawArc(11, 14, 21, 24, 0, 180, true, p);
        }
        if (i == 2) c.drawArc(12, 16, 20, 22, 20, 140, false, p);
        if (i == 3) c.drawOval(14, 19, 18, 23, p);
    }

    private void ridge(
            Canvas c, int color, float y, float x1, float y1, float x2, float y2, float y3) {
        Path a = new Path();
        a.moveTo(-10, y);
        a.cubicTo(x1, y1, x2, y2, 410, y3);
        a.lineTo(410, 330);
        a.lineTo(-10, 330);
        a.close();
        fill(color);
        c.drawPath(a, p);
    }

    private void pine(Canvas c, float x, float y, float r, int col) {
        c.save();
        c.translate(x, y);
        c.scale(r, r);
        fill(col);
        line(
                c, -2, 0, -2, -8, -12, -8, -6, -18, -10, -18, -5, -26, -8, -26, 0, -42, 8, -26, 5,
                -26, 10, -18, 6, -18, 12, -8, 2, -8, 2, 0);
        c.restore();
    }

    private void cloud(Canvas c, float x, float y, float s) {
        int col = 0xabffffff;
        c.save();
        c.translate(x, y);
        c.scale(s, s);
        Path path = new Path();
        path.moveTo(0, 0);
        path.quadTo(0, -10, 13, -9);
        path.cubicTo(16, -27, 41, -30, 46, -13);
        path.quadTo(62, -15, 66, 0);
        path.close();
        fill(col);
        c.drawPath(path, p);
        c.restore();
    }

    private void scene(Canvas c, float w, float h) {
        c.save();
        c.scale(w / 400, h / 300);
        fill(0xffe3f4ed);
        p.setShader(
                new LinearGradient(0, 0, 0, 253, 0xffc5e5de, 0xfffff0d3, Shader.TileMode.CLAMP));
        c.drawRect(0, 0, 400, 300, p);
        circle(c, 0x67fff7cf, 322, 65, 44);
        circle(c, 0xffffdc87, 322, 65, 32);
        cloud(c, 272, 87, .72f);
        cloud(c, 58, 118, .76f);
        cloud(c, 367, 114, .78f);
        ridge(c, 0xffb5d5bd, 111, 95, 100, 148, 249, 113);
        ridge(c, 0xff97c7b2, 206, 202, 240, 337, 92, 134);
        ridge(c, 0xff73b099, 150, 110, 150, 280, 306, 173);
        for (int i = 0; i < 9; i++) {
            float x = 15 + i * 49;
            pine(
                    c,
                    x,
                    220 - 33 * (float) Math.pow(Math.abs(x - 180) / 190, 1.5),
                    .68f + (i % 3) * .17f,
                    0xff599884);
        }
        ridge(c, 0xff4d927b, 183, 175, 281, 203, 166, 186);
        pine(c, 393, 226, 2.4f, 0xff2d7865);
        pine(c, 350, 226, 1.32f, 0xff357864);
        pine(c, 46, 225, 1.85f, 0xff337f6c);
        pine(c, 16, 223, 1.1f, 0xff2e725f);
        ridge(c, 0xff286858, 217, 169, 171, 217, 240, 205);
        ridge(c, 0xffafcd90, 245, 122, 195, 310, 199, 261);
        ridge(c, 0xff88b582, 270, 126, 246, 267, 206, 220);
        for (int i = 0; i < 16; i++) {
            float x = 18 + i * 23.8f, y = 262 + 18 * (float) Math.sin(i * 4);
            stroke(0xff6da072, 2.6f);
            line(c, x - 3, y - 4, x, y, x + 4, y - 5);
            if (i % 3 == 1) circle(c, 0xffffe99e, x + 11, y + 4, 2.4f);
        }
        oval(c, 0x49285344, 204, 252, 95, 14);
        c.restore();
        float scale = Math.min(w / 330, h / 294);
        c.save();
        c.translate(w * .5f, h * .51f);
        c.scale(scale, scale);
        bear(c);
        c.restore();
    }

    private void bear(Canvas c) {
        int ivory = 0xfffffcf4, shadow = 0xffe5e7db, ink = 0xff203a3a;
        oval(c, shadow, 0, 48, 70, 63);
        oval(c, ivory, 0, 43, 69, 63);
        for (int d : new int[] {-1, 1}) {
            c.save();
            c.scale(d, 1);
            c.save();
            c.rotate(-24, 64, 43);
            oval(c, shadow, 64, 43, 17, 35);
            oval(c, ivory, 64, 39, 17, 33);
            c.restore();
            oval(c, shadow, 47, 93, 26, 20);
            oval(c, ivory, 47, 90, 26, 19);
            circle(c, ivory, 54, -69, 21);
            circle(c, 0xffe6dacf, 54, -69, 12.5f);
            c.restore();
        }
        oval(c, 0xffe8ecdf, 0, 55, 43, 40);
        fill(light);
        int k = glow * 255 / 100;
        p.setShader(
                new RadialGradient(
                        0,
                        52,
                        41,
                        new int[] {
                            (light & 0xffffff) | (k << 24),
                            (light & 0xffffff) | (k << 24),
                            (light & 0xffffff)
                        },
                        new float[] {0, .5f, 1},
                        Shader.TileMode.CLAMP));
        c.drawCircle(0, 52, 41, p);
        circle(c, 0x66ffffff, -12, 40, 5);
        pill(c, 0xff1c6456, -62, 0, 124, 25);
        c.save();
        c.rotate(22, -45, 15);
        pill(c, 0xff1e715e, -56, 7, 24, 53);
        pill(c, 0xff94cbb2, -56, 44, 24, 4);
        c.restore();
        pill(c, 0xff2b8971, -63, -6, 126, 23);
        circle(c, 0xfff4c95e, -40, 13, 7);
        Path face = new Path();
        face.moveTo(0, -83);
        face.cubicTo(54, -85, 82, -45, 76, -8);
        face.cubicTo(68, 21, -68, 21, -76, -8);
        face.cubicTo(-82, -45, -54, -85, 0, -83);
        fill(ivory);
        c.drawPath(face, p);
        for (int d : new int[] {-1, 1}) {
            oval(c, 0xffffd9cc, d * 46, -15, 12, 6);
            oval(c, ink, d * 32, -30, 4.6f, 6.7f);
            circle(c, 0xfff5faf8, d * 32 - 1, -32, 1.3f);
        }
        oval(c, 0xfff1ebdd, 0, -15, 23, 16);
        stroke(ink, 2.4f);
        line(c, 0, -21, 0, -12);
        c.drawArc(-12, -18, 0, -7, 12, 148, false, p);
        c.drawArc(0, -18, 12, -7, 20, 148, false, p);
        fill(ink);
        Path nose = new Path();
        nose.moveTo(-10, -24);
        nose.cubicTo(-12, -31, 12, -31, 10, -24);
        nose.quadTo(0, -9, -10, -24);
        c.drawPath(nose, p);
        oval(c, 0x88ffffff, -4, -26, 2.4f, 1.3f);
        if (active) {
            stroke(0x88ffffff, 2);
            c.drawCircle(0, 55, 25 + 13 * glow / 100f, p);
        }
    }
}
