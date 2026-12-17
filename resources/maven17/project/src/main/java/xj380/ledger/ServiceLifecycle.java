// SPDX-License-Identifier: Apache-2.0
package xj380.ledger;

import java.lang.management.ManagementFactory;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.concurrent.TimeUnit;

/** Acceptance driver; the product server itself has no lifetime limit. */
public final class ServiceLifecycle {
    private static int descriptors() throws Exception {
        int count = 0;
        try (var stream = Files.newDirectoryStream(Path.of("/proc/self/fd"))) {
            for (Path ignored : stream) count++;
        }
        return count;
    }

    private static void close(Process child) throws Exception {
        child.getInputStream().close();
        child.getErrorStream().close();
        child.getOutputStream().close();
    }

    public static void main(String[] args) throws Exception {
        Path work = Path.of(args[0]);
        String token = args[1], jar = args[2];
        int cycles = Integer.parseInt(args[3]);
        Process warm = new ProcessBuilder("/usr/bin/bash", "-c", "exit 0").start();
        if (warm.waitFor() != 0) throw new AssertionError("process reaper warmup failed");
        close(warm);
        // FileDispatcherImpl lazily retains a shared preCloseFD. Exercise the
        // same file operations before measuring steady-state process cleanup.
        Path warmFile = Files.writeString(work.resolve("nio-warmup.txt"), "warmup");
        Path warmCopy = work.resolve("nio-warmup-copy.txt");
        try { Files.copy(warmFile, warmCopy); }
        finally { Files.deleteIfExists(warmFile); Files.deleteIfExists(warmCopy); }
        int before = descriptors();
        int threads = ManagementFactory.getThreadMXBean().getThreadCount();
        for (int cycle = 1; cycle <= cycles; cycle++) {
            Path output = Files.createDirectory(work.resolve("cycle-" + cycle));
            Process child = new ProcessBuilder("/usr/bin/java17", "-XX:ErrorFile=" + output + "/hs_err_pid%p.log",
                    "-XX:+UnlockDiagnosticVMOptions", "-XX:+LogCompilation", "-XX:LogFile=" + output + "/jit.xml",
                    "-jar", jar, "18080", work.resolve("storage").toString(), token + "-c" + cycle)
                    .redirectOutput(output.resolve("server.txt").toFile())
                    .redirectError(output.resolve("server.stderr").toFile()).start();
            try {
                if (!child.waitFor(300, TimeUnit.SECONDS)) throw new AssertionError("HTTP cycle timed out");
                if (child.exitValue() != 0 || child.isAlive()) throw new AssertionError("HTTP child failed");
            } finally {
                if (child.isAlive()) { child.destroyForcibly(); child.waitFor(10, TimeUnit.SECONDS); }
                close(child);
            }
            int after = descriptors();
            int afterThreads = ManagementFactory.getThreadMXBean().getThreadCount();
            if (after > before || afterThreads > threads + 1)
                throw new AssertionError("parent FD/thread leak: " + before + "/" + threads + " -> "
                        + after + "/" + afterThreads);
            Files.copy(work.resolve("storage/server-result.json"), output.resolve("server-result.json"));
            Files.writeString(output.resolve("resources.txt"), "pid=" + child.pid() + "\nfd-before=" + before
                    + "\nfd-after=" + after + "\nthreads-before=" + threads + "\nthreads-after=" + afterThreads + "\n");
            Files.writeString(output.resolve("status"), "0\n");
            System.out.println("MAVEN_CYCLE_PASS " + token + "-c" + cycle);
        }
        System.out.println("MAVEN_LIFECYCLE_PASS " + token + " cycles=" + cycles);
    }
}
