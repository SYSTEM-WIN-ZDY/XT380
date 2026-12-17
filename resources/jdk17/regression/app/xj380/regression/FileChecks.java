package xj380.regression;

import java.nio.ByteBuffer;
import java.nio.channels.FileChannel;
import java.nio.charset.StandardCharsets;
import java.nio.file.DirectoryStream;
import java.nio.file.FileAlreadyExistsException;
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.nio.file.StandardOpenOption;
import java.util.Arrays;

final class FileChecks {
    static void run(Path root) throws Exception {
        Path directory = Files.createDirectory(root.resolve("数据"));
        Path text = directory.resolve("读写.txt");
        String content = "XJ380 Java 文件读写\n";
        Files.writeString(text, content, StandardCharsets.UTF_8, StandardOpenOption.CREATE_NEW);
        Files.writeString(text, "append\n", StandardCharsets.UTF_8, StandardOpenOption.APPEND);
        Checks.require(Files.readString(text).equals(content + "append\n"), "UTF-8 write/read/append");

        byte[] expected = new byte[8_193];
        for (int index = 0; index < expected.length; index++) {
            expected[index] = (byte) (index * 17 + 3);
        }
        Path binary = directory.resolve("channel.bin");
        try (FileChannel channel = FileChannel.open(binary, StandardOpenOption.CREATE_NEW,
                                                    StandardOpenOption.READ, StandardOpenOption.WRITE)) {
            ByteBuffer buffer = ByteBuffer.wrap(expected);
            while (buffer.hasRemaining()) {
                channel.write(buffer);
            }
            byte[] patch = new byte[257];
            Arrays.fill(patch, (byte) 0x5a);
            channel.position(4_095);
            buffer = ByteBuffer.wrap(patch);
            while (buffer.hasRemaining()) {
                channel.write(buffer);
            }
            System.arraycopy(patch, 0, expected, 4_095, patch.length);
            channel.truncate(8_000);
            channel.force(true);
            Checks.require(channel.size() == 8_000, "channel truncate/size");
        }
        Checks.require(Arrays.equals(Files.readAllBytes(binary), Arrays.copyOf(expected, 8_000)),
                       "cross-page channel seek/write/truncate/close/reopen");
        try {
            Files.createFile(binary);
            throw new AssertionError("CREATE_NEW accepted an existing file");
        } catch (FileAlreadyExistsException expectedFailure) {
            // Preserve the existing file on a failed exclusive creation.
        }

        Path copy = directory.resolve("copy.txt");
        Files.copy(text, copy);
        Path moved = directory.resolve("moved.txt");
        Files.move(copy, moved, StandardCopyOption.REPLACE_EXISTING);
        Checks.require(!Files.exists(copy) && Files.readString(moved).equals(content + "append\n"),
                       "copy/move/read");
        int entries = 0;
        try (DirectoryStream<Path> stream = Files.newDirectoryStream(directory)) {
            for (Path entry : stream) {
                Checks.require(Files.isRegularFile(entry), "directory entry attributes");
                entries++;
            }
        }
        Checks.require(entries == 3, "directory listing");
        Files.delete(moved);
        Checks.require(!Files.deleteIfExists(moved), "deleteIfExists on absent file");
        try {
            Files.readAllBytes(moved);
            throw new AssertionError("reading a deleted file succeeded");
        } catch (NoSuchFileException expectedFailure) {
            // Verify errno translation after deletion.
        }
    }
}
