// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import java.lang.reflect.Field;
import java.lang.reflect.Method;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.function.Function;

/** Render thread only. The caller invalidates existing face masks on atlas reload. */
final class Opacity
{
    private static final String[] NAMES = {"grass_block_top", "grass_block_side", "dirt", "stone", "deepslate",
            "spruce_log", "spruce_log_top", "oak_log", "oak_log_top", "podzol_top", "podzol_side", "coarse_dirt",
            "sand", "gravel"};
    private static final float[] BOUNDS = new float[4 * NAMES.length];
    private static int used = -1;

    static void reset()
    {
        used = -1;
    }

    static boolean opaque(ByteBuffer b, int k)
    {
        if (b == null || k < 0 || k > b.limit() - 128 || b.order() != ByteOrder.nativeOrder() || b.get(k + 15) != -1
                || b.get(k + 47) != -1 || b.get(k + 79) != -1 || b.get(k + 111) != -1)
            return false;
        if (used < 0) init();
        if (used == 0) return false;
        float u = b.getFloat(k + 16), v = b.getFloat(k + 20);
        for (int i = 0; i < used; i += 4)
        {
            float u0 = BOUNDS[i], u1 = BOUNDS[i + 1], v0 = BOUNDS[i + 2], v1 = BOUNDS[i + 3];
            // Positive comparisons also reject NaN. An atlas edge is ambiguous.
            if (!(u > u0 && u < u1 && v > v0 && v < v1)) continue;
            for (int j = k + 32; j <= k + 96; j += 32)
            {
                float x = b.getFloat(j + 16), y = b.getFloat(j + 20);
                if (!(x > u0 && x < u1 && y > v0 && y < v1)) return false;
            }
            return true;
        }
        return false;
    }

    @SuppressWarnings("unchecked") private static void init()
    {
        used = 0;
        try
        {
            ClassLoader loader = ClassLoader.getSystemClassLoader();
            Class<?> client = loader.loadClass("evi"), id = loader.loadClass("ahg");
            Class<?> atlas = loader.loadClass("gem"), sprite = loader.loadClass("gen");
            Class<?> contents = loader.loadClass("geh"), image = loader.loadClass("epc");
            Object mc = client.getMethod("O").invoke(null);
            Object blocks = atlas.getField("e").get(null);
            Function<Object, ?> lookup = (Function<Object, ?>) client.getMethod("a", id).invoke(mc, blocks);
            Field animation = contents.getDeclaredField("g"), levels = contents.getDeclaredField("f");
            animation.setAccessible(true);
            levels.setAccessible(true);
            Method width = image.getMethod("a"), height = image.getMethod("b");
            Method pixel = image.getMethod("a", int.class, int.class);
            for (String name : NAMES)
            {
                Object key = id.getConstructor(String.class).newInstance("minecraft:block/" + name);
                Object s = lookup.apply(key);
                if (s == null) continue;
                Object c = sprite.getMethod("e").invoke(s);
                if (!key.equals(contents.getMethod("c").invoke(c)) || animation.get(c) != null) continue;
                Object[] mips = (Object[]) levels.get(c);
                if (!solid(mips, width, height, pixel)) continue;
                float x0 = (float) sprite.getMethod("c").invoke(s);
                float x1 = (float) sprite.getMethod("d").invoke(s);
                float y0 = (float) sprite.getMethod("g").invoke(s);
                float y1 = (float) sprite.getMethod("h").invoke(s);
                if (!(0 <= x0 && x0 < x1 && x1 <= 1 && 0 <= y0 && y0 < y1 && y1 <= 1)) continue;
                BOUNDS[used++] = x0;
                BOUNDS[used++] = x1;
                BOUNDS[used++] = y0;
                BOUNDS[used++] = y1;
            }
        }
        catch (ReflectiveOperationException | RuntimeException | LinkageError ex)
        {
            used = 0; // No retry on the hot path. The next atlas reload can retry.
        }
    }

    private static boolean solid(Object[] mips, Method width, Method height, Method pixel)
            throws ReflectiveOperationException
    {
        if (mips == null || mips.length == 0 || mips.length > 5) return false;
        int size = 16; // Only vanilla-size sprites. Honor the configured mip count.
        for (Object image : mips)
        {
            if (image == null || (int) width.invoke(image) != size || (int) height.invoke(image) != size)
                return false;
            for (int y = 0; y < size; y++)
                for (int x = 0; x < size; x++)
                    if (((int) pixel.invoke(image, x, y) >>> 24) != 255) return false;
            size >>= 1;
        }
        return true;
    }
}
