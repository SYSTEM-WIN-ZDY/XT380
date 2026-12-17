// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static xjdepth.Cull.*;
import static xjdepth.Depth.*;

import java.lang.invoke.*;
import java.lang.reflect.Field;
import org.joml.Matrix4f;

final class Animated
{
    // Verify every atlas mip. An animated RGB texture with identical coverage in
    // each animation frame cannot expose a previously hidden surface.
    static boolean stableAlpha(Object sprite)
    {
        if (sprite == null) return false;
        try
        {
            Class<?> contents = sprite.getClass(), image = Class.forName("epc");
            Field levels = contents.getDeclaredField("f");
            levels.setAccessible(true);
            Object[] images = (Object[]) levels.get(sprite);
            int frameW = (Integer) contents.getMethod("a").invoke(sprite),
                frameH = (Integer) contents.getMethod("b").invoke(sprite);
            if (images == null || images.length == 0 || frameW <= 0 || frameH <= 0 || frameW > 1024 || frameH > 1024)
                return false;
            MethodHandle rgba = MethodHandles.publicLookup().findVirtual(
                    image, "a", MethodType.methodType(int.class, int.class, int.class));
            for (Object mip : images)
            {
                int width = (Integer) image.getMethod("a").invoke(mip),
                    height = (Integer) image.getMethod("b").invoke(mip);
                if (width % frameW != 0 || height % frameH != 0) return false;
                int[] base = new int[frameW * frameH];
                for (int j = 0; j < height; j++)
                    for (int i = 0; i < width; i++)
                    {
                        int a = (int) rgba.invoke(mip, i, j) >>> 24;
                        int at = (j % frameH) * frameW + i % frameW;
                        if (j < frameH && i < frameW)
                            base[at] = a;
                        else if (base[at] != a)
                            return false;
                    }
                frameW = Math.max(1, frameW >> 1);
                frameH = Math.max(1, frameH >> 1);
            }
            return true;
        }
        catch (Throwable t)
        {
            return false;
        }
    }

    static final double[] xs = new double[8], ys = new double[8], ws = new double[8];
    static final double[] side = new double[8];
    static double lowX, lowY, highX, highY;

    static void add(double x, double y, double w)
    {
        double sx = (1 + x / w) * (W * .5), sy = (1 + y / w) * (H * .5);
        lowX = Math.min(lowX, sx);
        lowY = Math.min(lowY, sy);
        highX = Math.max(highX, sx);
        highY = Math.max(highY, sy);
    }

    // Clip each animated quad's own box to the near plane. A box wholly behind
    // the camera, or behind the nearest opaque pixels of an entire tile, is harmless.
    static void erase(Mesh mesh, int j)
    {
        Matrix4f m = clip;
        double minDepth = Double.POSITIVE_INFINITY;
        lowX = lowY = minDepth;
        highX = highY = -minDepth;
        int in = 0;
        for (int i = 0; i < 8; i++)
        {
            double a = mesh.x + mesh.dynamic[j + ((i & 1) == 0 ? 0 : 3)],
                   b = mesh.y + mesh.dynamic[j + ((i & 2) == 0 ? 1 : 4)],
                   c = mesh.z + mesh.dynamic[j + ((i & 4) == 0 ? 2 : 5)];
            double w = ws[i] = m.m03() * a + m.m13() * b + m.m23() * c + m.m33();
            xs[i] = m.m00() * a + m.m10() * b + m.m20() * c + m.m30();
            ys[i] = m.m01() * a + m.m11() * b + m.m21() * c + m.m31();
            // Clip against Z + W >= 0, expanded slightly to include uncertain pixels.
            double z = m.m02() * a + m.m12() * b + m.m22() * c + m.m32();
            side[i] = z + w + .0001;
            if (side[i] >= 0)
            {
                if (!(w > .0001))
                {
                    java.util.Arrays.fill(Depth.z, 1f);
                    return;
                }
                minDepth = Math.min(minDepth, z / w);
                in++;
                add(xs[i], ys[i], w);
            }
        }
        if (in == 0) return;
        if (in != 8)
            for (int i = 0; i < 8; i++)
                for (int bit = 1; bit <= 4; bit *= 2)
                {
                    if ((i & bit) != 0) continue;
                    int k = i | bit;
                    if ((side[i] >= 0) == (side[k] >= 0)) continue;
                    double t = side[i] / (side[i] - side[k]);
                    double w = ws[i] + t * (ws[k] - ws[i]);
                    if (!(w > .0001))
                    {
                        java.util.Arrays.fill(Depth.z, 1f);
                        return;
                    }
                    add(xs[i] + t * (xs[k] - xs[i]), ys[i] + t * (ys[k] - ys[i]), w);
                }
        if (highX < -2 || lowX > W + 2 || highY < -2 || lowY > H + 2) return;
        int l = (int) Math.max(0, lowX - 1) / D, r = (int) Math.min(W - 1, highX + 1) / D,
            bot = (int) Math.max(0, lowY - 1) / D, top = (int) Math.min(H - 1, highY + 1) / D;
        double minZ = in == 8 ? .5 * (1 + minDepth) - .000002 : 0;
        for (int row = bot; row <= top; row++)
            for (int k = row * NX + l, end = row * NX + r; k <= end; k++)
            {
                if (Depth.z[k] < 1f && Depth.z[k] >= minZ)
                {
                    Depth.z[k] = 1f;
                    erased++;
                }
            }
    }
}
