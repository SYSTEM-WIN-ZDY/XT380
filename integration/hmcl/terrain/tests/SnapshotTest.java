// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import java.lang.reflect.*;
import java.util.*;
import java.util.concurrent.atomic.AtomicReference;

public class SnapshotTest
{
    static void check(boolean ok, String why)
    {
        if (!ok) throw new AssertionError(why);
    }

    static void set(Object o, String name, Object v) throws Exception
    {
        var f = o.getClass().getDeclaredField(name);
        f.setAccessible(true);
        f.set(o, v);
    }

    public static void main(String[] args) throws Throwable
    {
        Class.forName("aa").getMethod("a").invoke(null);
        Class.forName("ahi").getMethod("a").invoke(null);
        Snapshot.setup();
        System.out.println("PASS real method handles");
        Class<?> unsafeClass = Class.forName("sun.misc.Unsafe");
        Field field = unsafeClass.getDeclaredField("theUnsafe");
        field.setAccessible(true);
        Object unsafe = field.get(null);
        Method allocate = unsafeClass.getDeclaredMethod("allocateInstance", Class.class);
        Class<?> section = Class.forName("fwg$b"), compiled = Class.forName("fwg$a"), pos = Class.forName("hx$a"),
                 layer = Class.forName("ftp");
        Object a = layer.getMethod("c").invoke(null), b = layer.getMethod("d").invoke(null),
               c = layer.getMethod("e").invoke(null);
        Object chunk = allocate.invoke(unsafe, section), chunk2 = allocate.invoke(unsafe, section);
        Object mesh = allocate.invoke(unsafe, compiled), mesh2 = allocate.invoke(unsafe, compiled);
        Set<Object> visible = new HashSet<>();
        visible.add(a);
        set(mesh, "b", visible);
        set(mesh2, "b", visible);
        var comp = new AtomicReference<>(mesh);
        set(chunk, "c", comp);
        set(chunk2, "c", comp);
        var xyz = pos.getConstructor(int.class, int.class, int.class);
        set(chunk, "l", xyz.newInstance(0, 0, 0));
        set(chunk2, "l", xyz.newInstance(16, 0, 0));
        List<Object> list = List.of(chunk, chunk2);
        check(Snapshot.verify(list, true, a, b, c) && Snapshot.verify(list, false, a, b, c), "capture");
        check(!Snapshot.verify(List.of(chunk2, chunk), false, a, b, c), "reorder");
        check(!Snapshot.verify(List.of(chunk), false, a, b, c), "shorter");
        visible.add(b);
        check(!Snapshot.verify(list, false, a, b, c), "layer changed");
        visible.remove(b);
        comp.set(mesh2);
        check(!Snapshot.verify(list, false, a, b, c), "compiled changed");
        comp.set(mesh);
        set(chunk, "l", xyz.newInstance(0, 16, 0));
        check(!Snapshot.verify(list, false, a, b, c), "origin changed");
        Snapshot.verify(List.of(chunk), true, a, b, c);
        check(Snapshot.sections[1] == null && Snapshot.meshes[1] == null, "retained previous tail");
        Snapshot.clear();
        check(Snapshot.size == 0 && Snapshot.sections[0] == null && Snapshot.meshes[0] == null, "retained snapshot");
        System.out.println("PASS list order, size, layers, compiled state, origin");
    }
}
