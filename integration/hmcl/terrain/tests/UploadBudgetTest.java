// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import java.lang.reflect.*;
import java.util.*;
import java.util.concurrent.PriorityBlockingQueue;

// Exercise the actual 1.20.4 queue pump, including the full drain on close.
public final class UploadBudgetTest
{
    private static void check(boolean ok, String what)
    {
        if (!ok) throw new AssertionError(what);
    }

    private static void set(Object dispatcher, String name, Object value) throws ReflectiveOperationException
    {
        Field f = dispatcher.getClass().getDeclaredField(name);
        f.setAccessible(true);
        f.set(dispatcher, value);
    }

    public static void main(String[] args) throws Exception
    {
        Class<?> type = Class.forName("fwg");
        Class<?> memory = Class.forName("sun.misc.Unsafe");
        Field field = memory.getDeclaredField("theUnsafe");
        field.setAccessible(true);
        Object dispatcher = memory.getMethod("allocateInstance", Class.class).invoke(field.get(null), type);
        Queue<Runnable> queue = new ArrayDeque<>();
        set(dispatcher, "b", new PriorityBlockingQueue<>());
        set(dispatcher, "c", new ArrayDeque<>());
        set(dispatcher, "e", queue);
        Method drain = type.getMethod("f");
        List<Integer> order = new ArrayList<>();
        Agent.UploadBudget budget = Agent.budgets.get();
        drain.invoke(dispatcher);
        check(order.isEmpty() && !budget.pending, "empty queue");

        // Force the boundary without depending on host clock resolution or load.
        queue.add(() -> {
            order.add(1);
            queue.add(() -> order.add(3));
            budget.start -= 10_000_000L;
        });
        queue.add(() -> order.add(2));
        int before = budget.yields;
        drain.invoke(dispatcher);
        check(order.equals(List.of(1)) && budget.pending && budget.yields == before + 1 && queue.size() == 2,
                "only the first task should have run");
        for (int i = 0; i < 2; i++) drain.invoke(dispatcher);
        check(order.equals(List.of(1, 2, 3)) && queue.isEmpty() && !budget.pending, "resume in FIFO order");

        // Each new batch must process at least one task, even if it starts late.
        Agent.startUploads();
        budget.start -= 10_000_000L;
        queue.add(() -> order.add(4));
        ((Runnable) Agent.nextUpload(queue, false)).run();
        check(Agent.nextUpload(queue, false) == null && !budget.pending, "do not defer an empty tail");

        for (int i = 5; i <= 7; i++)
        {
            final int value = i;
            queue.add(() -> {
                order.add(value);
                budget.start -= 10_000_000L;
            });
        }
        type.getMethod("i").invoke(dispatcher);
        check(order.equals(List.of(1, 2, 3, 4, 5, 6, 7)) && queue.isEmpty() && !budget.pending,
                "closing must release every outstanding buffer");
        System.out.println("PASS section upload FIFO, enqueue while draining, progress, resume and full shutdown drain");
    }
}
