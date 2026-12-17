// SPDX-License-Identifier: Apache-2.0
import java.security.SecureRandom;
import java.util.Arrays;

/** Check the JDK's real OS-backed provider before a long cold HTTPS build. */
public final class SecureRandomProbe {
    public static void main(String[] args) {
        SecureRandom random = new SecureRandom();
        if (!random.getAlgorithm().equals("NativePRNG"))
            throw new AssertionError("OS random provider unavailable: " + random.getAlgorithm());
        byte[] first = new byte[32], second = new byte[32];
        random.nextBytes(first);
        random.nextBytes(second);
        if (Arrays.equals(first, second)) throw new AssertionError("repeated random output");
        System.out.println("NATIVE_PRNG_PASS");
    }
}
