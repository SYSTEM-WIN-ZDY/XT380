package xj380.regression;

import java.io.IOException;
import java.util.Arrays;

final class ExceptionChecks {
    private static final class ClosingFailure implements AutoCloseable {
        private final String name;

        ClosingFailure(String name) {
            this.name = name;
        }

        public void close() throws IOException {
            throw new IOException(name);
        }
    }

    private static int divide(int numerator, int denominator) {
        return numerator / denominator;
    }

    private static int dereference(Object value) {
        return value.hashCode();
    }

    private static int element(int[] values, int index) {
        return values[index];
    }

    static void run() throws Exception {
        int caught = 0;
        try {
            divide(17, 0);
        } catch (ArithmeticException expected) {
            caught++;
        }
        try {
            dereference(null);
        } catch (NullPointerException expected) {
            caught++;
        }
        try {
            element(new int[2], 3);
        } catch (ArrayIndexOutOfBoundsException expected) {
            caught++;
        }
        Checks.require(caught == 3, "implicit arithmetic, null and bounds exceptions");

        boolean finalized = false;
        try (ClosingFailure first = new ClosingFailure("first");
             ClosingFailure second = new ClosingFailure("second")) {
            throw new IllegalArgumentException("body", new IllegalStateException("cause"));
        } catch (IllegalArgumentException expected) {
            Checks.require(expected.getCause() instanceof IllegalStateException, "exception cause");
            Throwable[] suppressed = expected.getSuppressed();
            Checks.require(suppressed.length == 2 && suppressed[0].getMessage().equals("second")
                           && suppressed[1].getMessage().equals("first"), "suppressed close exceptions");
            Checks.require(Arrays.stream(expected.getStackTrace()).anyMatch(frame ->
                           frame.getClassName().equals(ExceptionChecks.class.getName())
                           && frame.getMethodName().equals("run")), "exception stack trace");
        } finally {
            finalized = true;
        }
        Checks.require(finalized, "finally block");
    }
}
