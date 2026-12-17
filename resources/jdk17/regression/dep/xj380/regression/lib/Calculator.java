package xj380.regression.lib;

public final class Calculator {
    private Calculator() {}

    public static int combine(int left, int right) {
        return left * 31 + right;
    }

    public static String message() {
        return "依赖 JAR 已加载";
    }
}
