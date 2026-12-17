// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static xjdepth.Cpu.*;
import static xjdepth.Cull.*;

import java.lang.invoke.*;
import java.util.*;

// Snapshot just the visible sections close enough to contribute a conservative depth bound.
// The renderer owns this list and the vertex buffers throughout the three opaque passes.
final class NearSections
{
    static final int LIMIT = 512;
    static final int[][] faces = new int[LIMIT][];
    static final float[] offsets = new float[3 * LIMIT];
    static int size, grass;

    static boolean gather(List<?> list, Object solidPass, Object mippedPass, double x, double y, double z)
            throws Throwable
    {
        if (!list.isEmpty() && Snapshot.compiled == null) Snapshot.setup();
        // SRC_ALPHA may preserve the previously drawn color through a solid leaf.
        // With blending, use only faces verified opaque at every mip level.
        boolean blended = org.lwjgl.opengl.GL11C.glIsEnabled(org.lwjgl.opengl.GL11C.GL_BLEND);
        int old = size;
        size = grass = 0;
        boolean same = true;
        for (int i = 0; i < list.size(); i++)
        {
            Object section = list.get(i);
            Object p = Snapshot.pos.invoke(section);
            float dx = (float) ((int) Snapshot.x.invoke(p) - x), dy = (float) ((int) Snapshot.y.invoke(p) - y),
                  dz = (float) ((int) Snapshot.z.invoke(p) - z);
            if (Math.abs(dx + 8) > 38 || Math.abs(dy + 8) > 30 || Math.abs(dz + 8) > 38) continue;
            Object data = Snapshot.compiled.invoke(section);
            for (int pass = 0; pass < 2; pass++)
            {
                Object kind = pass == 0 ? solidPass : mippedPass;
                if ((boolean) Snapshot.empty.invoke(data, kind)) continue;
                Mesh m = map.get((Object) Snapshot.buffer.invoke(section, kind));
                if (m == null) continue;
                int[] rects = pass == 0 && !blended ? m.faces : m.opaque;
                if (rects == null || rects.length == 0) continue;
                if (size >= LIMIT) throw new IllegalStateException("too many nearby sections");
                if (pass == 1) grass++;
                int j = size * 3;
                if (faces[size] != rects || offsets[j] != dx || offsets[j + 1] != dy || offsets[j + 2] != dz)
                    same = false;
                faces[size++] = rects;
                offsets[j] = dx;
                offsets[j + 1] = dy;
                offsets[j + 2] = dz;
            }
        }
        if (size < old) Arrays.fill(faces, size, old, null);
        return same && size == old;
    }

    static void paint()
    {
        for (int i = 0; i < size; i++)
        {
            int j = i * 3;
            px = offsets[j];
            py = offsets[j + 1];
            pz = offsets[j + 2];
            for (int f : faces[i]) raster(f);
        }
        Boundary.finalizeMask();
    }
}
