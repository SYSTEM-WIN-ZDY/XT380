// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import java.lang.invoke.*;
import java.util.List;

final class Snapshot
{
    static MethodHandle compiled, pos, x, y, z, empty, buffer;
    static Object[] sections = new Object[0], meshes = new Object[0];
    static int[] coords = new int[0];
    static int size;

    static void clear()
    {
        java.util.Arrays.fill(sections, null);
        java.util.Arrays.fill(meshes, null);
        size = 0;
    }

    static void setup() throws Exception
    {
        Class<?> owner = Class.forName("fwg$b"), state = Class.forName("fwg$a"), p = Class.forName("hx"),
                 layer = Class.forName("ftp");
        var lookup = MethodHandles.publicLookup();
        buffer = lookup.findVirtual(owner, "a", MethodType.methodType(Class.forName("eqe"), layer));
        compiled = lookup.findVirtual(owner, "d", MethodType.methodType(state));
        pos = lookup.findVirtual(owner, "f", MethodType.methodType(p));
        x = lookup.findVirtual(p, "u", MethodType.methodType(int.class));
        y = lookup.findVirtual(p, "v", MethodType.methodType(int.class));
        z = lookup.findVirtual(p, "w", MethodType.methodType(int.class));
        empty = lookup.findVirtual(state, "a", MethodType.methodType(boolean.class, layer));
    }

    static boolean verify(List<?> list, boolean save, Object a, Object b, Object c) throws Throwable
    {
        int n = list.size();
        if (!save && size != n) return false;
        if (save)
        {
            if (sections.length < n)
            {
                sections = new Object[n];
                meshes = new Object[n];
                coords = new int[n * 4];
            }
            if (n < size)
            {
                java.util.Arrays.fill(sections, n, size, null);
                java.util.Arrays.fill(meshes, n, size, null);
            }
            size = n;
        }
        if (n == 0) return true;
        if (compiled == null) setup();
        for (int i = 0; i < n; i++)
        {
            Object s = list.get(i), m = compiled.invoke(s), p = pos.invoke(s);
            int px = (int) x.invoke(p), py = (int) y.invoke(p), pz = (int) z.invoke(p);
            int bits = ((boolean) empty.invoke(m, a) ? 1 : 0) | ((boolean) empty.invoke(m, b) ? 2 : 0)
                    | ((boolean) empty.invoke(m, c) ? 4 : 0);
            int j = i * 4;
            if (save)
            {
                sections[i] = s;
                meshes[i] = m;
                coords[j] = px;
                coords[j + 1] = py;
                coords[j + 2] = pz;
                coords[j + 3] = bits;
            }
            else if (sections[i] != s || meshes[i] != m || coords[j] != px || coords[j + 1] != py
                    || coords[j + 2] != pz || coords[j + 3] != bits)
                return false;
        }
        return true;
    }
}
