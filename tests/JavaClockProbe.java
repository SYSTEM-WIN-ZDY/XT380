// SPDX-License-Identifier: Apache-2.0
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.atomic.AtomicReference;

public class JavaClockProbe {
    public static void main(String[] args) throws Exception {
        if (!System.getProperty("java.vm.info").contains("mixed")) throw new AssertionError("JIT disabled");
        int threads = 4;
        CountDownLatch ready = new CountDownLatch(threads);
        CountDownLatch start = new CountDownLatch(1);
        AtomicReference<Throwable> failure = new AtomicReference<>();
        Thread[] readers = new Thread[threads];
        for (int i = 0; i < threads; ++i) {
            readers[i] = new Thread(() -> {
                ready.countDown();
                try {
                    start.await();
                    long begin = System.nanoTime();
                    long previousNano = begin;
                    long previousMilli = System.currentTimeMillis();
                    do {
                        long nano = System.nanoTime();
                        long milli = System.currentTimeMillis();
                        if (nano < previousNano) throw new AssertionError("nanoTime moved backwards");
                        if (milli < previousMilli) {
                            throw new AssertionError("currentTimeMillis moved backwards by " +
                                    (previousMilli - milli) + "ms");
                        }
                        previousNano = nano;
                        previousMilli = milli;
                    } while (previousNano - begin < 3_250_000_000L);
                } catch (Throwable error) {
                    failure.compareAndSet(null, error);
                }
            }, "clock-reader-" + i);
            readers[i].start();
        }
        ready.await();
        start.countDown();
        for (Thread reader : readers) reader.join();
        if (failure.get() != null) throw new AssertionError("clock regression", failure.get());
        System.out.println("JAVA_CLOCK_PASS threads=" + threads);
    }
}
