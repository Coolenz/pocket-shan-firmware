package cn.pocket.shan;

import java.util.*;

/** Extractive notes from the recognizer's segmented Chinese output. No external calls. */
final class Notes {
    /**
     * A small inspectable lexicon. Topic words, unqualified context and URLs alone cannot decide.
     */
    private static final String[][] EXPRESSIONS = {
        {"焦虑", "紧张", "忐忑", "担心", "害怕", "着急", "慌张", "心慌", "不安", "压力很大", "睡不着", "担忧", "怕出错"},
        {"开心", "高兴", "兴奋", "好棒", "太棒", "庆祝", "快乐", "激动", "惊喜", "欢呼", "期待", "太好了", "幸福"},
        {"平静", "安静", "轻松", "宁静", "踏实", "放松", "安稳", "安心", "安逸", "心静", "平和", "舒心", "惬意", "松了口气"},
        {
            "疲惫", "疲倦", "好累", "累了", "困了", "累坏", "累死", "疲乏", "犯困", "没力气", "没精神", "筋疲力尽", "精疲力尽",
            "没有精力", "想歇", "想休息", "撑不动"
        }
    };

    private static final String[][] SUPPORT = {
        {"忘词", "上台", "失眠", "考试"}, {"通过了", "成功了", "获奖", "实现了"},
        {"河边", "散步", "慢慢", "微风"}, {"连开", "几场会", "加班", "熬夜"}
    };

    static final class Reading {
        final int mood;
        final String clues;

        Reading(int mood, String clues) {
            this.mood = mood;
            this.clues = clues;
        }
    }

    private static boolean affirmative(String input, String cue) {
        for (int from = 0, p; (p = input.indexOf(cue, from)) >= 0; from = p + cue.length()) {
            String prefix = input.substring(Math.max(0, p - 6), p);
            if (!prefix.matches(
                    ".*(?:不|没有|没|别|无须|无需|并非|并不|谈不上|不像|不必|不是|不再|没那么|不太|并没有|不怎么)(?:很|再|那么|太|想|会|觉得|感到|是|特别|真的)?$"))
                return true;
        }
        return false;
    }

    static Reading estimate(String raw) {
        String s = raw.replaceAll("(?i)(?:https?://|www\\.)\\S+", "").replaceAll("\\s+", "");
        int quadrant = -1;
        List<String> cues = new ArrayList<>();
        for (int i = 0; i < EXPRESSIONS.length; i++) {
            for (String cue : EXPRESSIONS[i]) {
                if (!affirmative(s, cue)) continue;
                if (quadrant >= 0 && quadrant != i) return new Reading(-1, "线索指向不同心情，请自己选一项");
                quadrant = i;
                if (cues.size() < 3) cues.add(cue);
            }
        }
        if (quadrant < 0)
            return new Reading(-1, s.isEmpty() ? "写一句近况，也可以直接选心情" : "线索不足，暂不推荐。可手动选择");
        for (String cue : SUPPORT[quadrant]) {
            if (cues.size() < 3 && affirmative(s, cue)) cues.add(cue);
        }
        return new Reading(quadrant, String.join("、", cues));
    }

    static final String[][] CUES = {
        {"温暖", "治愈", "安静", "放松", "散步", "睡前", "拥抱", "阳光"},
        {"心理", "情绪", "关系", "沟通", "原生家庭", "自我", "成长"},
        {"搞笑", "段子", "好笑", "哈哈", "笑话", "沙雕", "趣事"},
        {"美食", "早餐", "咖啡", "火锅", "菜谱", "好吃", "吃饭", "做饭", "面包"},
        {"旅行", "旅游", "攻略", "风景", "露营", "度假", "自驾", "酒店", "出发"},
        {"学习", "知识", "读书", "科普", "数学", "历史", "课程", "科学", "原理"},
        {"科技", "人工智能", "芯片", "编程", "游戏", "机器人", "算法", "手机", "模型", "电脑", "代码", "开源"},
        {"焦虑", "深夜", "失眠", "紧张", "害怕", "压力", "难受", "担心", "熬夜"},
        {"职场", "上班", "老板", "同事", "领导", "汇报", "面试", "加班", "工作", "开会"}
    };

    static int suggest(String text) {
        int best = 0, choice = -1;
        String input = text.replaceAll("https?://\\S+", "");
        for (int i = 0; i < CUES.length; i++) {
            int score = 0;
            for (String cue : CUES[i]) if (input.contains(cue)) score += cue.length();
            if (score > best) {
                best = score;
                choice = i;
            }
        }
        return choice;
    }

    static final String STOP =
            " 我们 你们 他们 自己 这个 那个 一下 一个 这样 那样 但是 还有 然后 现在 今天 明天 昨天 可以 觉得 因为 所以 已经 就是 大家 时候 可能 真的 特别"
                    + " 一些 非常 比较 还是 一起 什么 那么 这么 其实 需要 知道 好像 如果 怎么 终于 以后 以前 沿着 早上 中午 下午 晚上 出去 起来 ";
    final String transcript, summary, keywords;

    Notes(String segmented) {
        Map<String, Integer> rank = new LinkedHashMap<>();
        String[] lines = segmented.trim().split("[。，、！？\\n]+");
        for (String line : lines) {
            for (String t : line.trim().split("\\s+")) {
                if (t.length() < 2 || t.length() > 10 || STOP.contains(" " + t + " ")) continue;
                rank.put(t, rank.getOrDefault(t, 0) + 1);
            }
        }
        List<String> top = new ArrayList<>(rank.keySet());
        top.sort((a, b) -> Integer.compare(rank.get(b), rank.get(a)));
        keywords = String.join(" · ", top.subList(0, Math.min(5, top.size())));
        List<String> parts = new ArrayList<>();
        String winner = "";
        double best = 0;
        for (String line : lines) {
            String clean = line.replaceAll("\\s+", "");
            if (clean.isEmpty()) continue;
            parts.add(clean);
            int weight = 1;
            for (String t : line.trim().split("\\s+")) weight += rank.getOrDefault(t, 0);
            double score = weight / Math.sqrt(Math.max(6, clean.length()));
            if (score > best) {
                best = score;
                winner = clean;
            }
        }
        transcript = parts.isEmpty() ? "" : String.join("。", parts) + "。";
        summary =
                winner.length() > 68
                        ? winner.substring(0, 68) + "…"
                        : winner.isEmpty() ? "" : winner + "。";
    }
}
