// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static xjdepth.Cull.*;

import java.util.*;
import org.joml.Matrix4f;

final class Cpu
{
    static final int W = 854, H = 480, STRIDE = (W + 63) >> 6, TOP = 22;
    static final int[] depths = {TOP};
    static final long[][] mask = new long[1][STRIDE * H];
    static int generation, rects, painted, reused;
    static float px, py, pz;
    static boolean cached;
    static final Matrix4f saved = new Matrix4f();

    static boolean prepare(List<?> list, Object solid, Object mipped, double x, double y, double z) throws Throwable
    {
        boolean same = NearSections.gather(list, solid, mipped, x, y, z);
        if (cached && same && saved.equals(clip))
        {
            reused++;
            return true;
        }
        cached = false;
        generation++;
        saved.set(clip);
        Arrays.fill(mask[0], 0L);
        Arrays.fill(safe, 0L);
        Boundary.reset();
        NearSections.paint();
        cached = true;
        painted++;
        return true;
    }

    static boolean skip(Mesh mesh, float x, float y, float z)
    {
        if (!cached || mesh == null) return false;
        if (mesh.cpuGeneration == generation && mesh.cpuX == x && mesh.cpuY == y && mesh.cpuZ == z)
            return mesh.cpuHidden;
        mesh.cpuGeneration = generation;
        mesh.cpuX = x;
        mesh.cpuY = y;
        mesh.cpuZ = z;
        if (boxHidden(mesh.all, x, y, z)) return mesh.cpuHidden = true;
        for (Bounds b : mesh.cells)
            if (b != null && !boxHidden(b, x, y, z)) return mesh.cpuHidden = false;
        return mesh.cpuHidden = true;
    }

    static int[] merge(int[] rows)
    {
        // Merge only complete, coplanar unit faces with identical winding.
        int[] packed = new int[64];
        int used = 0;
        for (int i = 0; i < rows.length; i++)
        {
            while (rows[i] != 0)
            {
                int u = Integer.numberOfTrailingZeros(rows[i]);
                int length = Integer.numberOfTrailingZeros(~(rows[i] >>> u)), bits = ((1 << length) - 1) << u;
                int v = i & 15, t = v;
                while (t < 16 && (rows[i + t - v] & bits) == bits)
                {
                    rows[i + t - v] &= ~bits;
                    t++;
                }
                if (used == packed.length) packed = Arrays.copyOf(packed, used * 2);
                packed[used++] = (i >> 4) | (u << 7) | (v << 11) | ((u + length) << 15) | (t << 20);
            }
        }
        return Arrays.copyOf(packed, used);
    }

    static boolean boxHidden(Bounds m, float x, float y, float z)
    {
        Matrix4f c = clip;
        boolean behind = true;
        double x0 = Double.POSITIVE_INFINITY, x1 = -x0, y0 = x0, y1 = -x0, near = x0;
        for (int k = 0; k < 8; k++)
        {
            double a = x + ((k & 1) == 0 ? m.x : m.X), b = y + ((k & 2) == 0 ? m.y : m.Y),
                   d = z + ((k & 4) == 0 ? m.z : m.Z);
            double w = c.m03() * a + c.m13() * b + c.m23() * d + c.m33();
            near = Math.min(near, w);
            if (near <= .25) break;
            behind &= c.m02() * a + c.m12() * b + c.m22() * d + c.m32() > (cutZ + .000004) * w;
            double sx = (1 + (c.m00() * a + c.m10() * b + c.m20() * d + c.m30()) / w) * (W * .5);
            double sy = (1 + (c.m01() * a + c.m11() * b + c.m21() * d + c.m31()) / w) * (H * .5);
            x0 = Math.min(x0, sx);
            x1 = Math.max(x1, sx);
            y0 = Math.min(y0, sy);
            y1 = Math.max(y1, sy);
        }
        if (near > .25 && (x1 < -2 || x0 > W + 2 || y1 < -2 || y0 > H + 2)) return true;
        if (behind && near > depths[0] + 0.5 && x1 >= 0 && x0 < W && y1 >= 0 && y0 < H)
        {
            int tier = 0;
            if (!Boundary.frozen && Boundary.size > 0) Boundary.finalizeMask();
            int l = (int) Math.max(0, x0 - 1), r = (int) Math.min(W - 1, x1 + 1), b = (int) Math.max(0, y0 - 1),
                t = (int) Math.min(H - 1, y1 + 1);
            if (covered(mask[tier], l, r, b, t)) return true;
        }
        return false;
    }

    static boolean covered(long[] a, int l, int r, int b, int t)
    {
        int left = l >> 6, right = r >> 6;
        long lo = -1L << l, hi = -1L >>> (63 - r);
        if (left == right) lo = hi = lo & hi;
        if ((a[t * STRIDE + right] & hi) != hi || (a[b * STRIDE + left] & lo) != lo) return false;
        for (int pos = b * STRIDE, end = t * STRIDE; pos <= end; pos += STRIDE)
        {
            if ((a[pos + left] & lo) != lo || (a[pos + right] & hi) != hi) return false;
            for (int k = left + 1; k < right; k++)
                if (a[pos + k] != -1L) return false;
        }
        return true;
    }

    static final double[] xs = new double[4], ys = new double[4], dxdy = new double[4], base = new double[4];
    static final int[] direction = new int[4];
    static double EPS = 0;
    static final long[] safe = new long[STRIDE * H];

    static void divide(int plane, int u0, int v0, int u1, int v1)
    {
        if (u1 - u0 > 1 && u1 - u0 >= v1 - v0)
        {
            int u = (u1 + u0) / 2;
            raster(plane | (u0 << 7) | (v0 << 11) | (u << 15) | (v1 << 20));
            raster(plane | (u << 7) | (v0 << 11) | (u1 << 15) | (v1 << 20));
        }
        else if (v1 - v0 > 1)
        {
            int v = (v1 + v0) / 2;
            raster(plane | (u0 << 7) | (v0 << 11) | (u1 << 15) | (v << 20));
            raster(plane | (u0 << 7) | (v << 11) | (u1 << 15) | (v1 << 20));
        }
    }

    static void raster(int f)
    {
        // Reject faces behind or outside the depth interval before splitting. The two varying
        // axes bound the extrema of the affine camera-space depth over the entire rectangle.
        int plane = f & 127, axis = plane / 34;
        int u0 = (f >>> 7) & 15, v0 = (f >>> 11) & 15, u1 = (f >>> 15) & 31, v1 = (f >>> 20) & 31;
        float a = axis == 0 ? px : axis == 1 ? py : pz;
        if (project0.m30() == 0 && project0.m31() == 0 && project0.m33() == 0
                && model0.m30() == 0 && model0.m31() == 0 && model0.m32() == 0
                && ((plane / 17 & 1) == 0 ? a + plane % 17 >= 0 : a + plane % 17 <= 0))
            return;
        float da = axis == 0 ? clip.m03() : axis == 1 ? clip.m13() : clip.m23();
        float du = axis == 0 ? clip.m13() : axis == 1 ? clip.m23() : clip.m03();
        float dv = axis == 0 ? clip.m23() : axis == 1 ? clip.m03() : clip.m13();
        float w0 = clip.m03() * px + clip.m13() * py + clip.m23() * pz + clip.m33() + da * (plane % 17);
        float near = w0 + Math.min(du * u0, du * u1) + Math.min(dv * v0, dv * v1);
        float far = w0 + Math.max(du * u0, du * u1) + Math.max(dv * v0, dv * v1);
        if (near >= TOP || far <= .25) return;
        if (near < .251 || far > TOP - .001)
        {
            divide(plane, u0, v0, u1, v1);
            return;
        }
        EPS = 0;
        rasterFace(f);
        EPS = .08;
        rasterFace(f);
        EPS = 0;
    }

    static void rasterFace(int f)
    {
        int plane = f & 127, axis = plane / 34, p = plane % 17;
        boolean neg = ((plane / 17) & 1) != 0;
        int u0 = (f >>> 7) & 15, v0 = (f >>> 11) & 15, u1 = (f >>> 15) & 31, v1 = (f >>> 20) & 31;
        Matrix4f m = clip;
        double far = 0, minY = Double.POSITIVE_INFINITY, maxY = -minY, minX = minY, maxX = -minY;
        for (int k = 0; k < 4; k++)
        {
            int j = neg ? (4 - k) & 3 : k, u = (j == 1 || j == 2) ? u1 : u0, v = j >= 2 ? v1 : v0;
            double a = px
                    + (axis == 0                ? p
                                    : axis == 1 ? v
                                                : u),
                   b = py
                    + (axis == 1                ? p
                                    : axis == 2 ? v
                                                : u),
                   c = pz
                    + (axis == 2                ? p
                                    : axis == 0 ? v
                                                : u);
            double w = m.m03() * a + m.m13() * b + m.m23() * c + m.m33();
            if (!(w > .25 && w < TOP)) return;
            double z = m.m02() * a + m.m12() * b + m.m22() * c + m.m32();
            if (!(z > (-1 + .000004) * w && z < (cutZ - .000004) * w)) return;
            far = Math.max(far, w);
            double x = xs[k] = (1 + (m.m00() * a + m.m10() * b + m.m20() * c + m.m30()) / w) * (W * .5);
            double y = ys[k] = (1 + (m.m01() * a + m.m11() * b + m.m21() * c + m.m31()) / w) * (H * .5);
            minX = Math.min(minX, x);
            maxX = Math.max(maxX, x);
            minY = Math.min(minY, y);
            maxY = Math.max(maxY, y);
        }
        if (minX >= W || maxX < 0 || minY >= H || maxY < 0
                || (xs[1] - xs[0]) * (ys[2] - ys[0]) <= (ys[1] - ys[0]) * (xs[2] - xs[0]))
            return;
        int first = (int) Math.ceil(Math.max(0, minY - .5 + EPS)),
            last = (int) Math.floor(Math.min(H - 1, maxY - .5 - EPS));
        if (last < first) return;
        for (int k = 0; k < 4; k++)
        {
            int j = (k + 1) & 3;
            double dx = xs[j] - xs[k], dy = ys[j] - ys[k];
            direction[k] = dy > 0 ? 1 : dy < 0 ? -1 : 0;
            if (dy != 0)
            {
                dxdy[k] = dx / dy;
                base[k] = xs[k] - .5 + dxdy[k] * (.5 - ys[k]) - EPS * (Math.abs(dx) + Math.abs(dy)) / dy;
            }
        }
        int tier = 0;
        if (EPS == 0) Boundary.rect(axis, p, u0, v0, u1, v1, neg);
        rects++;
        for (int y = first; y <= last; y++)
        {
            double l = 0, r = W - 1;
            for (int j = 0; j < 4; j++)
            {
                if (direction[j] > 0) r = Math.min(r, dxdy[j] * y + base[j]);
                if (direction[j] < 0) l = Math.max(l, dxdy[j] * y + base[j]);
            }
            if (!(l <= r)) continue;
            int a = (int) Math.ceil(l), b = (int) r;
            if (a > b) continue;
            int li = y * STRIDE + (a >> 6), ri = y * STRIDE + (b >> 6);
            long lo = -1L << a, hi = -1L >>> (63 - b);
            for (int h = tier; h < mask.length; h++)
            {
                long[] line = EPS == 0 ? mask[h] : safe;
                if (li == ri)
                    line[li] |= lo & hi;
                else
                {
                    line[li] |= lo;
                    line[ri] |= hi;
                    for (int k = li + 1; k < ri; k++) line[k] = -1L;
                }
            }
        }
    }
}
