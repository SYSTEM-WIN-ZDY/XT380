// SPDX-License-Identifier: Apache-2.0
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;

public final class JavaMkdirProbe {
    public static void main(String[] args) throws Exception {
        Path root = Files.createDirectory(Path.of(args[0]));
        try {
            Files.createDirectory(root.resolve("missing/child"));
            throw new AssertionError("mkdir created missing parents");
        } catch (NoSuchFileException expected) { }
        if (Files.exists(root.resolve("missing"))) throw new AssertionError("unexpected parent creation");
        var workers = Executors.newFixedThreadPool(4);
        var start = new CountDownLatch(1);
        var futures = new ArrayList<java.util.concurrent.Future<?>>();
        try {
            for (int worker = 0; worker < 4; worker++) {
                final int id = worker;
                futures.add(workers.submit(() -> {
                    start.await();
                    for (int round = 0; round < 20; round++) {
                        Path shared = root.resolve("round-" + round)
                                .resolve("repository/org/apache/maven/reporting/api/4.0.0");
                        Files.createDirectories(shared);
                        Path leaf = shared.resolve("worker-" + id);
                        Files.createDirectories(leaf);
                        if (!Files.isDirectory(leaf)) throw new AssertionError("missing concurrent directory");
                    }
                    return null;
                }));
            }
            start.countDown();
            for (var future : futures) future.get(600, TimeUnit.SECONDS);
        } finally { workers.shutdownNow(); }
        if (!workers.awaitTermination(10, TimeUnit.SECONDS)) throw new AssertionError("workers not stopped");
        System.out.println("POSIX_MKDIR_PASS concurrent_paths=80");
    }
}
