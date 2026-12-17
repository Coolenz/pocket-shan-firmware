package android.os;

import java.util.concurrent.*;
import java.util.LinkedHashSet;

public final class Handler {
    private static final LinkedBlockingQueue<Runnable> tasks = new LinkedBlockingQueue<>();
    private static final LinkedHashSet<Runnable> delayed = new LinkedHashSet<>();

    public Handler(Looper looper) {}

    public void post(Runnable task) {
        tasks.add(task);
    }

    public void postDelayed(Runnable task, long delay) {
        if (delay <= 0) throw new AssertionError();
        delayed.add(task);
    }

    public void removeCallbacks(Runnable task) {
        delayed.remove(task);
    }

    public static void fireDelayed() {
        for (Runnable task : new LinkedHashSet<>(delayed)) {
            delayed.remove(task);
            task.run();
        }
    }

    public static void once() throws InterruptedException {
        Runnable task = tasks.poll(5, TimeUnit.SECONDS);
        if (task == null) throw new AssertionError("Timed out waiting for verification");
        task.run();
    }
}
