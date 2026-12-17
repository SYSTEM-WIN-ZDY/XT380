// SPDX-License-Identifier: Apache-2.0
package xj380.service;

public final class ProcessChild {
    public static void main(String[] args) {
        ProbeSupport.require(args.length == 1, "child token missing");
        ProbeSupport.require(args[0].equals(System.getenv("JAVA_PROBE_TOKEN")), "Java child environment");
        ProbeSupport.require(!java.lang.management.ManagementFactory.getRuntimeMXBean()
                .getInputArguments().contains("-Xint"), "child JIT disabled");
        System.out.println("JAVA_CHILD_PASS " + args[0] + " " + System.getProperty("java.vm.info"));
    }
}
