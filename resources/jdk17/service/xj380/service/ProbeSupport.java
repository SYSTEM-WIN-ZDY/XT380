// SPDX-License-Identifier: Apache-2.0
package xj380.service;

import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;

final class ProbeSupport {
    private static volatile long sink;
    interface Checked { void run() throws Exception; }

    static void require(boolean value, String message) {
        if (!value) throw new AssertionError(message);
    }

    static void runCase(Path work, String name, Checked action) throws Exception {
        System.out.println("CASE_START " + name);
        try {
            action.run();
            Files.writeString(work.resolve(name + ".status"), "0\n");
            System.out.println("CASE_PASS " + name);
        } catch (Exception | AssertionError failure) {
            Files.writeString(work.resolve(name + ".status"), "1\n");
            System.out.println("CASE_FAIL " + name);
            throw failure;
        }
    }

    static CompletableFuture<byte[]> drain(InputStream input) {
        CompletableFuture<byte[]> result = new CompletableFuture<>();
        Thread reader = new Thread(() -> {
            try (input) { result.complete(input.readAllBytes()); }
            catch (Throwable failure) { result.completeExceptionally(failure); }
        }, "java-probe-pipe-reader");
        reader.setDaemon(true);
        reader.start();
        return result;
    }

    static String text(CompletableFuture<byte[]> bytes) throws Exception {
        return new String(bytes.get(90, TimeUnit.SECONDS), StandardCharsets.UTF_8);
    }

    static int await(Process process) throws Exception {
        if (!process.waitFor(90, TimeUnit.SECONDS)) {
            process.destroyForcibly();
            throw new AssertionError("subprocess did not exit: " + process.pid());
        }
        return process.exitValue();
    }

    static long hotLoop(long seed) {
        long value = seed;
        for (int index = 0; index < 128; index++) value = value * 1664525 + 1013904223;
        sink = value;
        return value;
    }

    static String exerciseJit() {
        long value = 7;
        for (int index = 0; index < 20000; index++) value = hotLoop(value ^ index);
        require(sink == value, "JIT computation was not retained");
        return Long.toUnsignedString(value);
    }
}
