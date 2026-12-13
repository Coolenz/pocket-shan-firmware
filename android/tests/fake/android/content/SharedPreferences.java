package android.content;

import java.util.*;

public final class SharedPreferences {
    private final Map<String, Long> values = new HashMap<>();

    public SharedPreferences edit() {
        return this;
    }

    public SharedPreferences remove(String key) {
        values.remove(key);
        return this;
    }

    public SharedPreferences putInt(String key, int value) {
        return putLong(key, value);
    }

    public SharedPreferences putLong(String key, long value) {
        values.put(key, value);
        return this;
    }

    public long getLong(String key, long value) {
        return values.getOrDefault(key, value);
    }

    public boolean commit() {
        return true;
    }

    public void apply() {}
}
