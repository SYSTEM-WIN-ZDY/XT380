// SPDX-License-Identifier: Apache-2.0
package xj380.service;

import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.List;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;

final class ProcessChecks {
    private final Path work;
    private final String token;
    private final List<Process> children = new ArrayList<>();

    ProcessChecks(Path work, String token) { this.work = work; this.token = token; }

    private Process start(ProcessBuilder builder) throws Exception {
        Process process = builder.start();
        children.add(process);
        return process;
    }

    private ProcessBuilder shell(String command) {
        return new ProcessBuilder("/usr/bin/bash", "-c", command);
    }

    void environment() throws Exception {
        Path directory = work.resolve("子进程 工作目录");
        Files.createDirectory(directory);
        ProcessBuilder builder = shell("printf '%s\n' \"$JAVA_PROBE_TOKEN\" \"$JAVA_PROBE_UTF8\" "
                + "\"$JAVA_PROBE_EMPTY\" \"$PWD\"; printf 'separate-stderr\n' >&2; exit 37");
        builder.directory(directory.toFile());
        builder.environment().put("JAVA_PROBE_TOKEN", token);
        builder.environment().put("JAVA_PROBE_UTF8", "Java 子进程 空格");
        builder.environment().put("JAVA_PROBE_EMPTY", "");
        Process process = start(builder);
        process.getOutputStream().close();
        CompletableFuture<byte[]> out = ProbeSupport.drain(process.getInputStream());
        CompletableFuture<byte[]> err = ProbeSupport.drain(process.getErrorStream());
        ProbeSupport.require(ProbeSupport.await(process) == 37, "exit code was not 37");
        String expected = token + "\nJava 子进程 空格\n\n" + directory + "\n";
        ProbeSupport.require(ProbeSupport.text(out).equals(expected), "environment/cwd/empty value changed");
        ProbeSupport.require(ProbeSupport.text(err).equals("separate-stderr\n"), "stderr was not separate");
        ProcessBuilder java = new ProcessBuilder(System.getProperty("java.probe.launcher", "/usr/bin/java17"), "-cp",
                System.getProperty("java.class.path"), "xj380.service.ProcessChild", token);
        java.environment().put("JAVA_PROBE_TOKEN", token);
        Process child = start(java);
        CompletableFuture<byte[]> javaOut = ProbeSupport.drain(child.getInputStream());
        CompletableFuture<byte[]> javaErr = ProbeSupport.drain(child.getErrorStream());
        child.getOutputStream().close();
        ProbeSupport.require(ProbeSupport.await(child) == 0, "Java subprocess failed: " + ProbeSupport.text(javaErr));
        String output = ProbeSupport.text(javaOut);
        ProbeSupport.require(output.startsWith("JAVA_CHILD_PASS " + token + " ") && output.contains("mixed"),
                "Java child did not execute with default JIT: " + output);
        Files.writeString(work.resolve("java-child.txt"), output);
    }

    void pipes() throws Exception {
        Process process = start(shell("IFS= read -r line; printf 'input:%s\n' \"$line\"; "
                + "for ((i=0;i<1024;i++)); do printf 'out:%04d:abcdefghijklmnopqrstuvwxyz0123456789\n' \"$i\"; "
                + "printf 'err:%04d:ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789\n' \"$i\" >&2; done"));
        CompletableFuture<byte[]> out = ProbeSupport.drain(process.getInputStream());
        CompletableFuture<byte[]> err = ProbeSupport.drain(process.getErrorStream());
        try (var input = process.getOutputStream()) {
            input.write(("管道输入 " + token + "\n").getBytes(StandardCharsets.UTF_8));
        }
        ProbeSupport.require(ProbeSupport.await(process) == 0, "pipe child failed");
        StringBuilder expectedOut = new StringBuilder("input:管道输入 " + token + "\n");
        StringBuilder expectedErr = new StringBuilder();
        for (int index = 0; index < 1024; index++) {
            expectedOut.append(String.format(java.util.Locale.ROOT,
                    "out:%04d:abcdefghijklmnopqrstuvwxyz0123456789\n", index));
            expectedErr.append(String.format(java.util.Locale.ROOT,
                    "err:%04d:ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789\n", index));
        }
        String stdout = ProbeSupport.text(out), stderr = ProbeSupport.text(err);
        ProbeSupport.require(stdout.equals(expectedOut.toString()), "large stdout pipe lost data");
        ProbeSupport.require(stderr.equals(expectedErr.toString()), "large stderr pipe lost data");
        Files.writeString(work.resolve("pipe-stdout.txt"), stdout);
        Files.writeString(work.resolve("pipe-stderr.txt"), stderr);
    }

    void redirectsAndPipeline() throws Exception {
        Path input = work.resolve("redirect-input.txt"), output = work.resolve("redirect-output.txt");
        Files.writeString(input, "重定向 " + token + "\n");
        ProcessBuilder redirect = shell("IFS= read -r line; printf 'out:%s\n' \"$line\"; printf 'err:%s\n' \"$line\" >&2");
        redirect.redirectInput(input.toFile()).redirectOutput(output.toFile()).redirectErrorStream(true);
        Process process = start(redirect);
        ProbeSupport.require(ProbeSupport.await(process) == 0, "redirect child failed");
        String expected = "out:重定向 " + token + "\nerr:重定向 " + token + "\n";
        ProbeSupport.require(Files.readString(output).equals(expected), "merged redirect lost data");
        Process appended = start(shell("printf 'append\n'").redirectOutput(ProcessBuilder.Redirect.appendTo(output.toFile())));
        ProbeSupport.require(ProbeSupport.await(appended) == 0, "append redirect failed");
        ProbeSupport.require(Files.readString(output).equals(expected + "append\n"), "append redirect overwrote data");
        List<Process> pipeline = ProcessBuilder.startPipeline(List.of(
                shell("printf 'pipeline:" + token + "\n'"),
                shell("while IFS= read -r line; do printf 'middle:%s\n' \"$line\"; done"),
                shell("while IFS= read -r line; do printf 'last:%s\n' \"$line\"; done")));
        children.addAll(pipeline);
        CompletableFuture<byte[]> last = ProbeSupport.drain(pipeline.get(2).getInputStream());
        for (Process stage : pipeline) {
            CompletableFuture<byte[]> errors = ProbeSupport.drain(stage.getErrorStream());
            ProbeSupport.require(ProbeSupport.await(stage) == 0, "pipeline stage failed");
            ProbeSupport.require(ProbeSupport.text(errors).isEmpty(), "pipeline stderr");
        }
        ProbeSupport.require(ProbeSupport.text(last).equals("last:middle:pipeline:" + token + "\n"),
                "pipeline bytes changed");
    }

    private Process waiting(boolean ignoreTerm) throws Exception {
        // Process.destroy also closes stdin. Keep these children independent
        // of pipe EOF, so the test observes the actual signal disposition.
        Process child = start(shell((ignoreTerm ? "trap '' TERM; " : "trap 'exit 23' TERM; ")
                + "printf 'ready\n'; while :; do :; done"));
        CompletableFuture<byte[]> ready = new CompletableFuture<>();
        Thread reader = new Thread(() -> {
            try { ready.complete(child.getInputStream().readNBytes(6)); }
            catch (Throwable failure) { ready.completeExceptionally(failure); }
        }, "java-probe-ready");
        reader.setDaemon(true);
        reader.start();
        ProbeSupport.require(new String(ready.get(30, TimeUnit.SECONDS), StandardCharsets.UTF_8).equals("ready\n"),
                "waiting child did not start");
        return child;
    }

    void timeoutAndReaping() throws Exception {
        Process normal = waiting(false);
        ProbeSupport.require(!normal.waitFor(200, TimeUnit.MILLISECONDS), "waitFor returned before child exit");
        normal.destroy();
        ProbeSupport.require(normal.waitFor(20, TimeUnit.SECONDS) && !normal.isAlive(), "SIGTERM child not reaped");
        ProbeSupport.require(normal.exitValue() == 23, "SIGTERM trap was not executed");
        Process forced = waiting(true);
        forced.destroy();
        ProbeSupport.require(!forced.waitFor(200, TimeUnit.MILLISECONDS), "child did not ignore SIGTERM");
        forced.destroyForcibly();
        ProbeSupport.require(forced.waitFor(20, TimeUnit.SECONDS) && !forced.isAlive(), "SIGKILL child not reaped");
        // Warm process-reaper state before measuring descriptors.
        int before = descriptors();
        for (int index = 0; index < 12; index++) {
            Process child = start(shell("printf 'reaped\n'"));
            CompletableFuture<byte[]> out = ProbeSupport.drain(child.getInputStream());
            CompletableFuture<byte[]> err = ProbeSupport.drain(child.getErrorStream());
            child.getOutputStream().close();
            ProbeSupport.require(ProbeSupport.await(child) == 0 && ProbeSupport.text(out).equals("reaped\n")
                    && ProbeSupport.text(err).isEmpty(), "repeated child failed");
        }
        for (Process child : children) {
            child.getInputStream().close();
            child.getErrorStream().close();
            child.getOutputStream().close();
        }
        int after = descriptors();
        ProbeSupport.require(after <= before, "subprocess descriptors leaked: " + before + " -> " + after);
        Files.writeString(work.resolve("reaping.txt"), "children=12\nfd-before=" + before + "\nfd-after=" + after + "\n");
    }

    private int descriptors() throws Exception {
        int count = 0;
        try (var files = Files.newDirectoryStream(Path.of("/proc/self/fd"))) {
            for (Path ignored : files) count++;
        }
        return count;
    }

    void cleanup() {
        for (Process child : children) {
            if (child.isAlive()) child.destroyForcibly();
            try { child.waitFor(5, TimeUnit.SECONDS); }
            catch (InterruptedException interrupted) { Thread.currentThread().interrupt(); }
            try { child.getInputStream().close(); child.getErrorStream().close(); child.getOutputStream().close(); }
            catch (Exception ignored) { }
        }
    }
}
