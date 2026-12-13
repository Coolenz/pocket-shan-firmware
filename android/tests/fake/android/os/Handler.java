package android.os;

import java.util.concurrent.*;

public final class Handler {
    private static final LinkedBlockingQueue<Runnable> tasks = new LinkedBlockingQueue<>();

    public Handler(Looper looper) {}

    public void post(Runnable task) {
        tasks.add(task);
    }

    public static void once() throws InterruptedException {
        Runnable task = tasks.poll(5, TimeUnit.SECONDS);
        if (task == null) throw new AssertionError("Timed out waiting for verification");
        task.run();
    }
}
