// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static xjdepth.Cpu.*;
import static xjdepth.Cull.*;

import java.util.Arrays;
import org.joml.Matrix4f;

// Start with the union of the silhouettes. Only protect pixels adjacent to its boundary.
// An edge shared by two oppositely wound front-facing quads is not a silhouette.
final class Boundary
{
    static final int MAX = 1 << 16;
    static final int[] balance = new int[MAX], tag = new int[MAX], ids = new int[MAX];
    static final float[] ox = new float[MAX], oy = new float[MAX], oz = new float[MAX], end = new float[MAX];
    static int size, inner, epoch;
    static boolean frozen, overflow;

    static void reset()
    {
        size = 0;
        frozen = overflow = false;
        if (++epoch == 0)
        {
            Arrays.fill(tag, 0);
            epoch = 1;
        }
    }

    static void edge(int axis, int u, int v, int p, int first, int last, int cross, int sign)
    {
        for (int t = first; t < last; t++)
        {
            if (size > MAX * 2 / 3)
            {
                overflow = true;
                return;
            }
            float a = (u == 0 ? t : v == 0 ? cross : p) + px;
            float b = (u == 1 ? t : v == 1 ? cross : p) + py;
            float c = (u == 2 ? t : v == 2 ? cross : p) + pz;
            float e = (u == 0 ? px : u == 1 ? py : pz) + (t + 1);
            int x = (int) Math.floor(a), y = (int) Math.floor(b), z = (int) Math.floor(c);
            int i = (x * 73856093 ^ y * 19349663 ^ z * 83492791 ^ u * 49771) & (MAX - 1);
            while (tag[i] == epoch)
            {
                if (ox[i] == a && oy[i] == b && oz[i] == c && end[i] == e && (balance[i] & 3) == u)
                {
                    balance[i] += sign * 4;
                    i = -1;
                    break;
                }
                i = (i + 1) & (MAX - 1);
            }
            if (i < 0) continue;
            ids[size++] = i;
            tag[i] = epoch;
            ox[i] = a;
            oy[i] = b;
            oz[i] = c;
            end[i] = e;
            balance[i] = u + 4 * sign;
        }
    }

    static void rect(int axis, int p, int u0, int v0, int u1, int v1, boolean reverse)
    {
        int u = (axis + 1) % 3, v = (axis + 2) % 3, s = reverse ? -1 : 1;
        edge(axis, u, v, p, u0, u1, v0, s);
        edge(axis, u, v, p, u0, u1, v1, -s);
        edge(axis, v, u, p, v0, v1, u1, s);
        edge(axis, v, u, p, v0, v1, u0, -s);
    }

    static void finalizeMask()
    {
        frozen = true;
        inner = 0;
        long[] bits = mask[0];
        if (overflow)
        {
            Arrays.fill(bits, 0);
            return;
        }
        Matrix4f m = clip;
        for (int j = 0; j < size; j++)
        {
            int i = ids[j], u = balance[i] & 3;
            if (balance[i] == u) continue;
            double x = ox[i], y = oy[i], z = oz[i], a = u == 0 ? end[i] : x, b = u == 1 ? end[i] : y,
                   c = u == 2 ? end[i] : z;
            double w = m.m03() * x + m.m13() * y + m.m23() * z + m.m33(),
                   q = m.m03() * a + m.m13() * b + m.m23() * c + m.m33();
            if (!(w > 0 && q > 0))
            {
                Arrays.fill(bits, 0);
                return;
            }
            double x0 = (1 + (m.m00() * x + m.m10() * y + m.m20() * z + m.m30()) / w) * (W * .5);
            double x1 = (1 + (m.m00() * a + m.m10() * b + m.m20() * c + m.m30()) / q) * (W * .5);
            double y0 = (1 + (m.m01() * x + m.m11() * y + m.m21() * z + m.m31()) / w) * (H * .5);
            double y1 = (1 + (m.m01() * a + m.m11() * b + m.m21() * c + m.m31()) / q) * (H * .5);
            if (y1 >= y0)
                clear(x0, y0, x1, y1, bits);
            else
                clear(x1, y1, x0, y0, bits);
        }
        for (int i = 0; i < bits.length; i++) bits[i] |= safe[i];
        for (long b : bits) inner += Long.bitCount(b);
    }

    // Clear any pixel center whose +/- pad square meets an unmatched edge.
    static void clear(double x0, double y0, double x1, double y1, long[] bits)
    {
        final double pad = .15;
        int first = (int) Math.max(0, Math.ceil(y0 - .5 - pad)),
            last = (int) Math.min(H - 1, Math.floor(y1 - .5 + pad));
        if (first > last) return;
        double slope = y0 == y1 ? 0 : (x1 - x0) / (y1 - y0);
        for (int y = first; y <= last; y++)
        {
            double p = y0 == y1 ? x0 : x0 + slope * (Math.max(y0, y + .5 - pad) - y0);
            double q = y0 == y1 ? x1 : x0 + slope * (Math.min(y1, y + .5 + pad) - y0);
            int l = (int) Math.max(0, Math.ceil(Math.min(p, q) - pad - .5));
            int r = (int) Math.min(W - 1, Math.floor(Math.max(p, q) + pad - .5));
            if (l > r) continue;
            int left = y * STRIDE + (l >> 6), right = y * STRIDE + (r >> 6);
            long lo = -1L << l, hi = -1L >>> (63 - r);
            if (left == right)
                bits[left] &= ~(lo & hi);
            else
            {
                bits[left] &= ~lo;
                bits[right] &= ~hi;
                for (int pos = left + 1; pos < right; pos++) bits[pos] = 0;
            }
        }
    }
}
