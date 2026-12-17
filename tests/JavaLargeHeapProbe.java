// SPDX-License-Identifier: Apache-2.0
import java.lang.management.ManagementFactory;
import java.nio.ByteBuffer;

public final class JavaLargeHeapProbe {
    public static void main(String[] args) {
        long max = Runtime.getRuntime().maxMemory();
        if (max < 1536L * 1024 * 1024) throw new AssertionError("heap limit: " + max);
        byte[][] retained = new byte[16][];
        long checksum = 0;
        for (int index = 0; index < retained.length; index++) {
            byte[] bytes = new byte[64 * 1024 * 1024];
            retained[index] = bytes;
            for (int offset = 0; offset < bytes.length; offset += 4096) {
                bytes[offset] = (byte) (index + 1);
                checksum += bytes[offset];
            }
        }
        ByteBuffer direct = ByteBuffer.allocateDirect(128 * 1024 * 1024);
        for (int offset = 0; offset < direct.capacity(); offset += 4096) direct.put(offset, (byte) 77);
        System.gc();
        for (int index = 0; index < retained.length; index++) {
            for (int offset = 0; offset < retained[index].length; offset += 4096) {
                if (retained[index][offset] != (byte) (index + 1)) throw new AssertionError("heap corruption");
            }
        }
        for (int offset = 0; offset < direct.capacity(); offset += 4096) {
            if (direct.get(offset) != 77) throw new AssertionError("direct buffer corruption");
        }
        String vm = System.getProperty("java.vm.info");
        if (!vm.contains("mixed mode")) throw new AssertionError("JIT disabled: " + vm);
        System.out.println("JAVA_LARGE_HEAP_PASS max=" + max + " retained=1073741824 direct="
                + direct.capacity() + " checksum=" + checksum + " vm=" + vm
                + " gc=" + ManagementFactory.getGarbageCollectorMXBeans().stream()
                        .map(bean -> bean.getName()).toList());
    }
}
