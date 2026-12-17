// SPDX-License-Identifier: Apache-2.0
import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.DataInputStream;
import java.io.DataOutputStream;
import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.util.Arrays;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;

public class JavaPipeProbe {
    private static final int READY = 0x58000001;
    private static final int BYE = 0x58000002;
    private static final int ACK = 0x58000003;
    private static final int EOF = 0x58000004;
    private static final int MESSAGES = 160;

    private static int length(int index) {
        int[] sizes = {1, 7, 31, 4095, 4096, 8191, 8192, 8193, 32769, 65537};
        return sizes[index % sizes.length];
    }

    private static byte[] payload(int index) {
        byte[] bytes = new byte[length(index)];
        for (int i = 0; i < bytes.length; ++i) bytes[i] = (byte) (index * 17 + i * 29);
        return bytes;
    }

    private static void child() throws Exception {
        DataInputStream input = new DataInputStream(new BufferedInputStream(System.in));
        DataOutputStream output = new DataOutputStream(new BufferedOutputStream(System.out));
        output.writeInt(READY);
        output.flush();
        for (int index = 0; index < MESSAGES; ++index) {
            if (input.readInt() != index) throw new AssertionError("input sequence " + index);
            byte[] bytes = input.readNBytes(input.readInt());
            if (!Arrays.equals(bytes, payload(index))) throw new AssertionError("input payload " + index);
            output.writeInt(index);
            output.writeInt(bytes.length);
            output.write(bytes);
            output.flush();
            System.err.println("ERR " + index);
        }
        output.writeInt(BYE);
        output.flush();
        if (input.readInt() != ACK) throw new AssertionError("missing BYE_ACK");
        if (input.read() != -1) throw new AssertionError("stdin did not reach EOF");
        output.writeInt(EOF);
        output.flush();
    }

    private static void duplex(int round) throws Exception {
        Process process = new ProcessBuilder(System.getProperty("xj380.java.executable", "/usr/bin/java17"),
                "-Djava.security.egd=file:/dev/urandom",
                "-cp", System.getProperty("java.class.path"), "JavaPipeProbe", "child").start();
        long begin = System.nanoTime();
        CompletableFuture<byte[]> errors = CompletableFuture.supplyAsync(() -> {
            try { return process.getErrorStream().readAllBytes(); }
            catch (Exception failure) { throw new RuntimeException(failure); }
        });
        try (DataInputStream input = new DataInputStream(process.getInputStream());
                DataOutputStream output = new DataOutputStream(process.getOutputStream())) {
            if (input.readInt() != READY) throw new AssertionError("child did not start");
            for (int index = 0; index < MESSAGES; ++index) {
                byte[] bytes = payload(index);
                output.writeInt(index);
                output.writeInt(bytes.length);
                // Cross both libc and kernel pipe-buffer boundaries, including
                // a deliberately separate final byte before each handshake.
                output.write(bytes, 0, bytes.length - 1);
                output.write(bytes[bytes.length - 1]);
                output.flush();
                if (input.readInt() != index || input.readInt() != bytes.length ||
                        !Arrays.equals(input.readNBytes(bytes.length), bytes)) {
                    throw new AssertionError("stdout payload " + index);
                }
                process.getInputStream().available(); // Exercise pipe FIONREAD.
            }
            if (input.readInt() != BYE) throw new AssertionError("missing BYE");
            output.writeInt(ACK);
            output.flush();
            output.close();
            if (input.readInt() != EOF || input.read() != -1) throw new AssertionError("stdout EOF");
        } finally {
            if (!process.waitFor(45, TimeUnit.SECONDS)) {
                process.destroyForcibly().waitFor();
                throw new AssertionError("child exit timed out");
            }
        }
        if (process.exitValue() != 0) throw new AssertionError("child exit " + process.exitValue());
        StringBuilder expected = new StringBuilder();
        for (int index = 0; index < MESSAGES; ++index) expected.append("ERR ").append(index).append('\n');
        String actual = new String(errors.get(15, TimeUnit.SECONDS), StandardCharsets.UTF_8);
        if (!actual.equals(expected.toString())) throw new AssertionError("stderr mismatch: " + actual);
        System.out.println("PIPE_PASS round=" + round + " messages=" + MESSAGES + " ms=" +
                TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - begin));
    }

    private static void smallWrites(Path path) throws Exception {
        byte[] attribute = " key=\"small-value\"".getBytes(StandardCharsets.UTF_8);
        long begin = System.nanoTime();
        try (FileChannel file = FileChannel.open(path, StandardOpenOption.CREATE_NEW, StandardOpenOption.WRITE)) {
            for (int i = 0; i < 4096; ++i) {
                ByteBuffer buffer = ByteBuffer.wrap(attribute);
                while (buffer.hasRemaining()) file.write(buffer);
            }
        }
        if (Files.size(path) != attribute.length * 4096L) throw new AssertionError("small writes truncated");
        System.out.println("SMALL_WRITES_PASS count=4096 ms=" +
                TimeUnit.NANOSECONDS.toMillis(System.nanoTime() - begin));
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 1 && args[0].equals("child")) { child(); return; }
        if (!System.getProperty("java.vm.info").contains("mixed")) throw new AssertionError("JIT disabled");
        Path directory = Path.of(args[0]);
        Files.createDirectories(directory);
        for (int round = 1; round <= 3; ++round) duplex(round);
        smallWrites(directory.resolve("attributes.xml"));
        System.out.println("JAVA_PIPE_PASS");
    }
}
