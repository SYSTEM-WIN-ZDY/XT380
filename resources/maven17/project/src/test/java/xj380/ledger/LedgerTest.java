// SPDX-License-Identifier: Apache-2.0
package xj380.ledger;

import static org.junit.jupiter.api.Assertions.*;
import java.lang.management.ManagementFactory;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.ArrayList;
import java.util.concurrent.Executors;
import java.util.concurrent.TimeUnit;
import org.junit.jupiter.api.Test;
import org.junit.jupiter.api.io.TempDir;

class LedgerTest {
    @TempDir Path directory;

    @Test void emptyLedger() throws Exception {
        Ledger ledger = new Ledger(directory);
        assertTrue(ledger.entries().isEmpty());
        assertEquals(0, ledger.total());
    }

    @Test void unicodeSurvivesReload() throws Exception {
        Ledger ledger = new Ledger(directory);
        Entry entry = ledger.add("中文、空格和 emoji 🌌", 1738);
        assertEquals(1, entry.id);
        Ledger loaded = new Ledger(directory);
        assertEquals(entry.name, loaded.entries().get(0).name);
        assertEquals(1738, loaded.total());
        assertTrue(Files.readString(directory.resolve("entries.json")).contains("中文"));
    }

    @Test void replacementPreservesAllEntries() throws Exception {
        Ledger ledger = new Ledger(directory);
        for (int index = 1; index <= 12; index++) assertEquals(index, ledger.add("item-" + index, index).id);
        Ledger loaded = new Ledger(directory);
        assertEquals(12, loaded.entries().size());
        assertEquals(78, loaded.total());
        assertFalse(Files.exists(directory.resolve("entries.json.tmp")));
    }

    @Test void invalidNameLeavesStorageUnchanged() throws Exception {
        Ledger ledger = new Ledger(directory);
        assertThrows(IllegalArgumentException.class, () -> ledger.add(null, 1));
        assertThrows(IllegalArgumentException.class, () -> ledger.add(" ", 1));
        assertTrue(ledger.entries().isEmpty());
        assertFalse(Files.exists(directory.resolve("entries.json")));
    }

    @Test void invalidAmountLeavesStorageUnchanged() throws Exception {
        Ledger ledger = new Ledger(directory);
        ledger.add("valid", 9);
        String before = Files.readString(directory.resolve("entries.json"));
        assertThrows(IllegalArgumentException.class, () -> ledger.add("zero", 0));
        assertThrows(IllegalArgumentException.class, () -> ledger.add("negative", -1));
        assertEquals(before, Files.readString(directory.resolve("entries.json")));
    }

    @Test void overflowIsRejectedBeforeWrite() throws Exception {
        Ledger ledger = new Ledger(directory);
        ledger.add("maximum", Long.MAX_VALUE);
        assertThrows(ArithmeticException.class, () -> ledger.add("overflow", 1));
        assertEquals(1, new Ledger(directory).entries().size());
        assertEquals(Long.MAX_VALUE, ledger.total());
    }

    @Test void snapshotsCannotMutateTheLedger() throws Exception {
        Ledger ledger = new Ledger(directory);
        ledger.add("first", 1);
        var snapshot = ledger.entries();
        assertThrows(UnsupportedOperationException.class, snapshot::clear);
        ledger.add("second", 2);
        assertEquals(1, snapshot.size());
        assertEquals(2, ledger.entries().size());
    }

    @Test void concurrentWritersHaveUniqueIds() throws Exception {
        Ledger ledger = new Ledger(directory);
        var workers = Executors.newFixedThreadPool(4);
        try {
            var results = new ArrayList<java.util.concurrent.Future<?>>();
            for (int worker = 0; worker < 4; worker++) {
                final int id = worker;
                results.add(workers.submit(() -> {
                    for (int index = 0; index < 10; index++) ledger.add("worker-" + id + "-" + index, 3);
                    return null;
                }));
            }
            for (var pending : results) pending.get(60, TimeUnit.SECONDS);
        } finally { workers.shutdownNow(); }
        assertTrue(workers.awaitTermination(10, TimeUnit.SECONDS));
        var entries = new Ledger(directory).entries();
        assertEquals(40, entries.size());
        assertEquals(40, entries.stream().map(entry -> entry.id).distinct().count());
        assertEquals(120, ledger.total());
    }

    @Test void testsRunInSeparateJitJvm() {
        assertTrue(System.getProperty("java.vm.info").contains("mixed"));
        assertFalse(ManagementFactory.getRuntimeMXBean().getInputArguments().contains("-Xint"));
        assertNotNull(System.getProperty("surefire.real.class.path"));
        var random = new java.security.SecureRandom();
        assertEquals("NativePRNG", random.getAlgorithm());
        byte[] first = new byte[32], second = new byte[32];
        random.nextBytes(first);
        random.nextBytes(second);
        assertFalse(java.util.Arrays.equals(first, second));
    }
}
