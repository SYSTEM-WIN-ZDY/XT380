package xj380.regression;

import java.io.InputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Path;
import xj380.regression.lib.Calculator;

public final class RegressionMain {
    private interface TestCase {
        void run() throws Exception;
    }

    private static void runCase(String name, TestCase test) throws Exception {
        System.out.println("CASE_START " + name);
        try {
            test.run();
        } catch (Throwable failure) {
            System.out.println("CASE_FAIL " + name);
            throw failure;
        }
        System.out.println("CASE_PASS " + name);
    }

    private static void packages() {
        Checks.require(Checks.class.getPackageName().equals("xj380.regression"), "application package");
        Checks.require(Calculator.class.getPackageName().equals("xj380.regression.lib"), "dependency package");
        Checks.require(Calculator.combine(7, 9) == 226, "cross-package call");
        Checks.require(Calculator.message().equals("依赖 JAR 已加载"), "UTF-8 source compilation");
    }

    private static void dependencyJar() throws Exception {
        String location = Calculator.class.getProtectionDomain().getCodeSource().getLocation().toString();
        Checks.require(location.endsWith("/dependency.jar"), "dependency class must come from its own JAR");
        Checks.require(RegressionMain.class.getProtectionDomain().getCodeSource().getLocation().toString()
                       .endsWith("/regression.jar"), "application must come from its own JAR");
        try (InputStream resource = Calculator.class.getResourceAsStream("/dependency.txt")) {
            Checks.require(resource != null, "dependency resource lookup");
            String content = new String(resource.readAllBytes(), StandardCharsets.UTF_8);
            Checks.require(content.equals("XJ380 dependency resource\n"), "compressed dependency resource");
        }
    }

    public static void main(String[] arguments) throws Exception {
        Checks.require(arguments.length == 1, "expected data directory");
        runCase("packages", RegressionMain::packages);
        runCase("dependency_jar", RegressionMain::dependencyJar);
        runCase("threads", ThreadChecks::run);
        runCase("exceptions", ExceptionChecks::run);
        runCase("files", () -> FileChecks.run(Path.of(arguments[0])));
        runCase("reflection", ReflectTarget::run);
        System.out.println("JAVA_REGRESSION_PASS cases=6");
    }
}
