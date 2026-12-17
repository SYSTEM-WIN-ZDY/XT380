package xj380.regression;

import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

final class ThreadChecks {
    private static final long TIMEOUT = 60_000;

    private static final class Counter {
        private int value;

        synchronized void increment() {
            value++;
        }
    }

    private static Thread daemon(String name, Runnable action) {
        Thread thread = new Thread(action, name);
        // A failed timed join must let the main thread report the failure and exit.
        thread.setDaemon(true);
        thread.start();
        return thread;
    }

    private static void join(Thread thread) throws InterruptedException {
        thread.join(TIMEOUT);
        Checks.require(!thread.isAlive(), "thread did not finish: " + thread.getName());
    }

    static void run() throws Exception {
        Counter counter = new Counter();
        CountDownLatch ready = new CountDownLatch(4);
        CountDownLatch start = new CountDownLatch(1);
        ThreadLocal<Integer> local = new ThreadLocal<>();
        AtomicReference<Throwable> failure = new AtomicReference<>();
        Thread[] workers = new Thread[4];
        for (int index = 0; index < workers.length; index++) {
            final int identity = index;
            workers[index] = daemon("regression-worker-" + index, () -> {
                try {
                    local.set(identity);
                    ready.countDown();
                    Checks.require(start.await(TIMEOUT, TimeUnit.MILLISECONDS), "worker start timeout");
                    for (int iteration = 0; iteration < 2_000; iteration++) {
                        counter.increment();
                        Checks.require(local.get() == identity, "ThreadLocal isolation");
                        if ((iteration & 127) == 0) {
                            Thread.yield();
                        }
                    }
                    local.remove();
                } catch (Throwable error) {
                    failure.compareAndSet(null, error);
                }
            });
        }
        Checks.require(ready.await(TIMEOUT, TimeUnit.MILLISECONDS), "worker readiness timeout");
        start.countDown();
        for (Thread worker : workers) {
            join(worker);
        }
        if (failure.get() != null) {
            throw new AssertionError("worker failed", failure.get());
        }
        Checks.require(counter.value == 8_000, "synchronized counter lost updates");

        Object monitor = new Object();
        boolean[] released = {false};
        AtomicBoolean awakened = new AtomicBoolean();
        CountDownLatch waiting = new CountDownLatch(1);
        Thread waiter = daemon("regression-monitor", () -> {
            try {
                synchronized (monitor) {
                    waiting.countDown();
                    while (!released[0]) {
                        monitor.wait(TIMEOUT);
                    }
                    awakened.set(true);
                }
            } catch (Throwable error) {
                failure.compareAndSet(null, error);
            }
        });
        Checks.require(waiting.await(TIMEOUT, TimeUnit.MILLISECONDS), "monitor readiness timeout");
        synchronized (monitor) {
            released[0] = true;
            monitor.notifyAll();
        }
        join(waiter);
        Checks.require(awakened.get() && failure.get() == null, "monitor wait/notifyAll");

        CountDownLatch interruptReady = new CountDownLatch(1);
        CountDownLatch blocked = new CountDownLatch(1);
        AtomicBoolean interrupted = new AtomicBoolean();
        Thread interruptible = daemon("regression-interrupt", () -> {
            interruptReady.countDown();
            try {
                blocked.await();
            } catch (InterruptedException expected) {
                interrupted.set(!Thread.currentThread().isInterrupted());
            }
        });
        Checks.require(interruptReady.await(TIMEOUT, TimeUnit.MILLISECONDS), "interrupt readiness timeout");
        interruptible.interrupt();
        join(interruptible);
        Checks.require(interrupted.get(), "interrupt must wake await and clear the interrupt flag");

        AtomicReference<Throwable> uncaught = new AtomicReference<>();
        Thread throwing = new Thread(() -> { throw new IllegalStateException("uncaught-worker"); });
        throwing.setDaemon(true);
        throwing.setUncaughtExceptionHandler((thread, error) -> uncaught.set(error));
        throwing.start();
        join(throwing);
        Checks.require(uncaught.get() instanceof IllegalStateException, "uncaught exception handler");
    }
}
