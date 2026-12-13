package android.content;

import java.io.File;

public final class Context {
    public final File root;
    public final SharedPreferences prefs = new SharedPreferences();

    public Context(File root) {
        this.root = root;
    }

    public File getFilesDir() {
        return root;
    }

    public SharedPreferences getSharedPreferences(String name, int mode) {
        return prefs;
    }

    public static final int MODE_PRIVATE = 0;
}
