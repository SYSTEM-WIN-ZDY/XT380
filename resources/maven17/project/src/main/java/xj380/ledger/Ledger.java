// SPDX-License-Identifier: Apache-2.0
package xj380.ledger;

import com.google.gson.Gson;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.ArrayList;
import java.util.Arrays;
import java.util.List;

/** A small persistent service model; failed writes never publish new entries. */
public final class Ledger {
    private final Gson gson = new Gson();
    private final Path file;
    private final List<Entry> entries;

    public Ledger(Path directory) throws IOException {
        Files.createDirectories(directory);
        file = directory.resolve("entries.json");
        entries = Files.exists(file)
                ? new ArrayList<>(Arrays.asList(gson.fromJson(Files.readString(file), Entry[].class)))
                : new ArrayList<>();
    }

    public synchronized Entry add(String name, long amount) throws IOException {
        if (name == null || name.isBlank() || name.length() > 256 || amount <= 0)
            throw new IllegalArgumentException("name and positive integer amount required");
        // Reject arithmetic overflow before changing either disk or memory.
        Math.addExact(total(), amount);
        Entry entry = new Entry(entries.size() + 1L, name, amount);
        List<Entry> updated = new ArrayList<>(entries);
        updated.add(entry);
        Path temporary = file.resolveSibling("entries.json.tmp");
        Files.writeString(temporary, gson.toJson(updated), StandardCharsets.UTF_8);
        Files.move(temporary, file, StandardCopyOption.REPLACE_EXISTING);
        entries.add(entry);
        return entry;
    }

    public synchronized List<Entry> entries() {
        return List.copyOf(entries);
    }

    public synchronized long total() {
        long total = 0;
        for (Entry entry : entries) total = Math.addExact(total, entry.amount);
        return total;
    }
}
