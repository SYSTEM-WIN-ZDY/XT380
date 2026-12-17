package xj380.regression;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.lang.reflect.InvocationTargetException;
import java.lang.reflect.Method;

public final class ReflectTarget {
    private int value;

    private ReflectTarget(int value) {
        this.value = value;
    }

    public String describe(String prefix) {
        return prefix + value;
    }

    public void fail() {
        throw new IllegalStateException("reflected-failure");
    }

    static void run() throws Exception {
        Class<?> type = Class.forName("xj380.regression.ReflectTarget");
        Constructor<?> constructor = type.getDeclaredConstructor(int.class);
        Checks.require(constructor.trySetAccessible(), "private constructor accessibility");
        Object target = constructor.newInstance(17);
        Field field = type.getDeclaredField("value");
        Checks.require(field.trySetAccessible(), "private field accessibility");
        Checks.require(field.getInt(target) == 17, "reflective constructor/field read");
        field.setInt(target, 29);
        Method describe = type.getMethod("describe", String.class);
        Checks.require(describe.invoke(target, "value=").equals("value=29"), "reflective method invocation");
        try {
            type.getMethod("fail").invoke(target);
            throw new AssertionError("reflective exception was lost");
        } catch (InvocationTargetException expected) {
            Checks.require(expected.getCause() instanceof IllegalStateException
                           && expected.getCause().getMessage().equals("reflected-failure"),
                           "InvocationTargetException cause");
        }
    }
}
