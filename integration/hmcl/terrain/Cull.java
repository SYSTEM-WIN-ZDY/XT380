// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static org.lwjgl.opengl.GL11C.*;
import static org.lwjgl.opengl.GL30C.*;
import static xjdepth.Depth.*;

import java.io.*;
import java.nio.*;
import java.util.*;
import org.joml.Matrix4f;

public final class Cull
{
    static final IdentityHashMap<Object, Mesh> map = new IdentityHashMap<>();
    static final ArrayList<Mesh> draws = new ArrayList<>();
    static final Matrix4f model0 = new Matrix4f(), project0 = new Matrix4f(), clip = new Matrix4f();
    static final ArrayList<float[]> animated = new ArrayList<>();
    static int lastTrain = -99, frame, atlasId, atlasW, atlasH, layer = -1, mode, expected, fb, serial = 1, stable,
               reuse, trained, failed, invalid, updated, next;
    static double cx, cy, cz, cutZ;
    static int inputRejects, matrixRejects, tiltFrames;
    static boolean loading, valid, disabled;

    // For short visibility lists draw all sections and avoid the CPU mask
    // and synchronous depth readback. Zero keeps the full culling path.
    static final int DIRECT_LIMIT = Math.max(0, Math.min(96, Integer.getInteger("xjdepth.directLimit", 96)));
    static int directFrames, directFrame = -1, visibleSections, largestList;
    static int[] prefix;
    static long trainTime;
    static boolean partial, maskedAlpha;
    static int blendMask;
    // Avoid synchronous depth readback during short pauses between mouse events.
    static final int SETTLE_FRAMES = 12;
    static final int NONE = 0, TRAIN = 1, REPLAY = 2, TRANSLUCENT = 3, CPU = 4;
    static int cpuFrames, fullFrame, trainSkips;
    static final long[] cpuHidden = new long[4];
    static boolean cpuFault, depthFault, cpuCandidate, preferCpu;
    static int cpuWins, gpuWins;
    static int opaqueDone, earlyReads, untracked, animatedQuads, erased, retained, invalidState, sorts, seenTickers;
    static long[] calls = new long[4], hidden = new long[4], verts = new long[4], skipped = new long[4];
    static PrintStream log = System.err;
    static
    {
        String path = System.getProperty("xjdepth.log");
        if (path != null) try
            {
                log = new PrintStream(new FileOutputStream(path, true), true);
            }
            catch (IOException e)
            {
                e.printStackTrace();
            }
        log.println("[xjdepth] 854x480 depth only, 4x4 tiles");
    }

    static void stop(Throwable t)
    {
        disabled = true;
        mode = NONE;
        valid = false;
        t.printStackTrace(log);
    }

    static void stats()
    {
        log.println("[xjdepth] frame=" + frame + " trained=" + trained + " reuse=" + reuse + " updates=" + updated
                + " changedList=" + invalid + " failed=" + failed + " ms=" + trainTime / 1000000 + " atlas="
                + atlasId + " tickers=" + animated.size() + " mesh=" + map.size() + " tests=" + Arrays.toString(calls)
                + " hidden=" + Arrays.toString(hidden) + " vertices=" + Arrays.toString(verts)
                + " hiddenVertices=" + Arrays.toString(skipped) + " sort=" + sorts + " missing=" + untracked
                + " partial=" + earlyReads + " stateFail=" + invalidState + " animated=" + animatedQuads
                + " rejectedTiles=" + erased + " depthTiles=" + retained + " rawTiles=" + Depth.rawTiles
                + " alphaTiles=" + Depth.alphaTiles + " cpuWins=" + cpuWins + " depthWins=" + gpuWins
                + " inputRejects=" + inputRejects + " matrixRejects=" + matrixRejects + " tiltFrames=" + tiltFrames
                + " directLimit=" + DIRECT_LIMIT + " directFrames=" + directFrames
                + " visibleSections=" + visibleSections + " largestList=" + largestList
                + " deferredBatches=" + Agent.budgets.get().yields
                + " cpuFrames=" + cpuFrames + " cpuHidden=" + Arrays.toString(cpuHidden)
                + " cpuPaint=" + Cpu.painted + " near=" + NearSections.size + " grass=" + NearSections.grass
                + " cpuCache=" + Cpu.reused + " trainSkips=" + trainSkips + " disabled=" + disabled);
    }

    public static void atlas(Object id, Object blocks, int tex, int width, int height, int mips)
    {
        loading = Objects.equals(id, blocks);
        if (!loading) return;
        Snapshot.clear();
        draws.clear();
        valid = false;
        mode = NONE;
        seenTickers = 0;
        Cpu.cached = false;
        Opacity.reset();
        animated.clear();
        prefix = null;
        map.clear();
        atlasW = width;
        atlasH = height;
        atlasId = tex;
        log.println("[xjdepth] block atlas " + tex + " " + width + "x" + height + " mip=" + mips);
    }

    public static void sprite(Object ticker, Object contents, float u0, float u1, float v0, float v1)
    {
        if (loading && ticker != null)
        {
            seenTickers++;
            if (!Animated.stableAlpha(contents)) animated.add(new float[] {u0, u1, v0, v1});
        }
    }

    static void buildUV()
    {
        int w = atlasW, h = atlasH, s = w + 1;
        if (w <= 0 || h <= 0 || (long) w * h > 16777216L) throw new IllegalArgumentException("atlas bounds");
        prefix = new int[(w + 1) * (h + 1)];
        for (float[] a : animated)
        {
            int l = (int) (a[0] * w), r = (int) Math.ceil(a[1] * w), b = (int) (a[2] * h),
                t = (int) Math.ceil(a[3] * h);
            for (int y = b + 1; y <= t; y++) Arrays.fill(prefix, y * s + l + 1, y * s + r + 1, 1);
        }
        for (int y = 1; y <= h; y++)
            for (int x = 1, i = y * s + 1; x <= w; x++, i++)
                prefix[i] += prefix[i - 1] + prefix[i - s] - prefix[i - s - 1];
    }

    static boolean moving(float u0, float v0, float u1, float v1)
    {
        if (!(u0 >= 0 && v0 >= 0 && u1 <= 1 && v1 <= 1)) return true;
        int l = (int) (u0 * atlasW), r = Math.min(atlasW, (int) Math.ceil(u1 * atlasW)), b = (int) (v0 * atlasH),
            t = Math.min(atlasH, (int) Math.ceil(v1 * atlasH));
        if (l >= atlasW || b >= atlasH) return true;
        if (r <= l) r = l + 1;
        if (t <= b) t = b + 1;
        int s = atlasW + 1;
        return prefix[t * s + r] - prefix[t * s + l] - prefix[b * s + r] + prefix[b * s + l] != 0;
    }

    static final class Bounds
    {
        float x = Float.MAX_VALUE, y = x, z = x, X = -x, Y = -x, Z = -x;

        void add(float a, float b, float c, float d, float e, float f)
        {
            x = Math.min(x, a);
            y = Math.min(y, b);
            z = Math.min(z, c);
            X = Math.max(X, d);
            Y = Math.max(Y, e);
            Z = Math.max(Z, f);
        }
    }

    static final class Mesh
    {
        int count, token, layer;
        int[] faces, opaque;
        int cpuGeneration;
        boolean cpuHidden;
        float cpuX, cpuY, cpuZ;
        float x, y, z;
        boolean hidden;
        Bounds all = new Bounds();
        Bounds[] cells;
        int translucency, used;
        float[] dynamic;

        void addMoving(float x, float y, float z, float X, float Y, float Z)
        {
            if (dynamic == null) dynamic = new float[24];
            if (used == dynamic.length) dynamic = Arrays.copyOf(dynamic, used * 2);
            dynamic[used++] = x;
            dynamic[used++] = y;
            dynamic[used++] = z;
            dynamic[used++] = X;
            dynamic[used++] = Y;
            dynamic[used++] = Z;
        }
    }

    public static void forget(Object buffer)
    {
        Mesh old = map.remove(buffer);
        if (old != null && old.token == serial)
        {
            updated++;
            valid = false;
            mode = NONE;
        }
    }

    static Bounds cell(Bounds[] a, int i)
    {
        return a[i] == null ? (a[i] = new Bounds()) : a[i];
    }

    static int region(float t)
    {
        return Math.max(0, Math.min(7, (int) t >> 1));
    }

    public static void upload(Object buffer, ByteBuffer src, Object fmt, Object block, Object primitive, Object quads,
            int n, int indices, int stride, boolean sequential, boolean indexOnly)
    {
        if (indexOnly)
        {
            sorts++;
            Mesh old = map.get(buffer);
            if (old != null
                    && (fmt != block || primitive != quads || old.count != n || stride != 32 || indices != n / 4 * 6))
                forget(buffer);
            else if (old != null && old.token == serial)
            {
                valid = false;
                mode = NONE;
                updated++;
            }
            return;
        }
        forget(buffer);
        if (disabled || fmt != block || primitive != quads || src == null || n < 4 || n > 4194304 || (n & 3) != 0
                || indices != n / 4 * 6 || stride != 32 || src.remaining() != n * stride || atlasId == 0)
            return;
        try
        {
            if (prefix == null) buildUV();
            Mesh m = new Mesh();
            m.count = n;
            m.cells = new Bounds[512];
            int[] rows = new int[6 * 17 * 16], opaque = null, p = new int[12];
            ByteBuffer b = src.duplicate().order(ByteOrder.nativeOrder());
            for (int i = b.position(); i < b.limit(); i += 128)
            {
                boolean integer = sequential, opaqueVertex = true;
                float x = Float.MAX_VALUE, y = x, z = x, X = -x, Y = -x, Z = -x, u = 2, v = 2, U = -1, V = -1;
                for (int k = i; k < i + 128; k += 32)
                {
                    float a = b.getFloat(k), d = b.getFloat(k + 4), e = b.getFloat(k + 8), s = b.getFloat(k + 16),
                          t = b.getFloat(k + 20);
                    if (!(Math.abs(a) < 1e6f && Math.abs(d) < 1e6f && Math.abs(e) < 1e6f)) return;
                    int j = ((k - i) >> 5) * 3;
                    p[j] = (int) a;
                    p[j + 1] = (int) d;
                    p[j + 2] = (int) e;
                    if (a != p[j] || d != p[j + 1] || e != p[j + 2] || a < 0 || a > 16 || d < 0 || d > 16 || e < 0
                            || e > 16)
                        integer = false;
                    if (b.get(k + 15) != -1) opaqueVertex = false;
                    x = Math.min(x, a);
                    y = Math.min(y, d);
                    z = Math.min(z, e);
                    X = Math.max(X, a);
                    Y = Math.max(Y, d);
                    Z = Math.max(Z, e);
                    u = Math.min(u, s);
                    v = Math.min(v, t);
                    U = Math.max(U, s);
                    V = Math.max(V, t);
                }
                int pos = region(.5f * (x + X)) + 8 * region(.5f * (y + Y)) + 64 * region(.5f * (z + Z));
                m.all.add(x, y, z, X, Y, Z);
                cell(m.cells, pos).add(x, y, z, X, Y, Z);
                if (moving(u, v, U, V))
                {
                    m.addMoving(x, y, z, X, Y, Z);
                    continue;
                }
                if (!integer || !opaqueVertex) continue;
                int a = p[3] - p[0], b1 = p[4] - p[1], c = p[5] - p[2], d = p[9] - p[0], e = p[10] - p[1],
                    f = p[11] - p[2];
                if (a * a + b1 * b1 + c * c != 1 || d * d + e * e + f * f != 1 || a * d + b1 * e + c * f != 0
                        || p[6] != p[9] + a || p[7] != p[10] + b1 || p[8] != p[11] + c)
                    continue;
                int nx = b1 * f - c * e, ny = c * d - a * f, nz = a * e - b1 * d;
                int axis = nx != 0 ? 0 : ny != 0 ? 1 : 2, axisU = (axis + 1) % 3, axisV = (axis + 2) % 3;
                int plane = (axis * 2 + (nx + ny + nz < 0 ? 1 : 0)) * 17 + p[axis];
                int at = plane * 16 + Math.min(p[axisV], p[axisV + 6]), bit = 1 << Math.min(p[axisU], p[axisU + 6]);
                rows[at] |= bit;
                if (Opacity.opaque(b, i))
                {
                    if (opaque == null) opaque = new int[rows.length];
                    opaque[at] |= bit;
                }
            }
            int occupied = 0;
            for (Bounds part : m.cells)
                if (part != null) m.cells[occupied++] = part;
            m.cells = Arrays.copyOf(m.cells, occupied);
            m.faces = Cpu.merge(rows);
            m.opaque = opaque == null ? null : Cpu.merge(opaque);
            map.put(buffer, m);
        }
        catch (Throwable t)
        {
            stop(t);
        }
    }

    // Vanilla appends hurt-camera rotation and walking bob to the perspective matrix.
    // In P * R, with R rigid, the spatial Z row is still proportional to the W row.
    // Use this invariant to recognize the camera, never to reconstruct individual depths.
    static boolean cameraProjection(Matrix4f model, Matrix4f proj)
    {
        if (!(model.isFinite() && proj.isFinite() && clip.isFinite() && model.m03() == 0 && model.m13() == 0
                        && model.m23() == 0 && model.m33() == 1 && proj.m23() < -.9))
            return false;
        double x = proj.m03(), y = proj.m13(), z = proj.m23();
        double a = proj.m22() / z, b = proj.m32() - a * proj.m33();
        if (!(Math.abs(x * x + y * y + z * z - 1) < .0001 && Math.abs(proj.m02() - a * x) < .0000015
                        && Math.abs(proj.m12() - a * y) < .0000015 && a > 1 && b < -.02 && b > -.5
                        && -b / (a - 1) > Cpu.TOP + 2))
            return false;
        // Every CPU occluder and candidate independently checks its true clip depth
        // against opposite sides of this threshold, including a rounding margin.
        cutZ = a + b / (Cpu.TOP + .25);
        return true;
    }

    // One policy for an entire opaque sequence. The depth snapshot comes only
    // from a fully submitted three-layer frame. CPU masks are never depth producers.
    public static void begin(Object obj, Object a, Object b, Object c, Object translucent, Object offset, Object mv,
            Object pm, Matrix4f model, Matrix4f proj, List<?> list, double x, double y, double z, int alphaComparison)
    {
        if (disabled) return;
        int pass = obj == a ? 0 : obj == b ? 1 : obj == c ? 2 : obj == translucent ? 3 : -1;
        layer = pass;
        if (pass < 0)
        {
            mode = NONE;
            return;
        }
        try
        {
            if (pass == 0)
            {
                if (frame != 0 && (frame <= 4 || frame == 16 || frame == 64 || frame % 256 == 0)) stats();
                frame++;
                mode = NONE;
                expected = 0;
                opaqueDone = 0;
                visibleSections = list.size();
                largestList = Math.max(largestList, visibleSections);
                if (DIRECT_LIMIT > 0 && visibleSections <= DIRECT_LIMIT)
                {
                    // Invalidate snapshots on entry. The next large frame must not
                    // consume depth from before the small-list interval.
                    if (directFrame != frame - 1)
                    {
                        Snapshot.clear();
                        draws.clear();
                    }
                    directFrame = frame;
                    directFrames++;
                    stable = 0;
                    valid = false;
                    Cpu.cached = false;
                }
            }
            if (directFrame == frame)
            {
                // This applies to the entire opaque sequence and translucent pass.
                layer = -1;
                return;
            }
            boolean uniforms = alphaComparison == 0 && offset != null && mv != null && pm != null;
            boolean same = x == cx && y == cy && z == cz && model.equals(model0) && proj.equals(project0);
            if (pass == 3)
            {
                int prior = mode;
                mode = NONE;
                if (!uniforms || !same || opaqueDone != frame || fullFrame == frame) return;
                if (prior == CPU && Depth.valid(fb))
                    mode = CPU;
                else if (valid && prior == REPLAY && Depth.transparent(fb))
                    mode = TRANSLUCENT;
                return;
            }
            if (pass == 0)
            {
                int f = glGetInteger(GL_DRAW_FRAMEBUFFER_BINDING);
                int mask = glIsEnabled(GL_BLEND) ? 1 : 0;
                same &= f == fb && mask == (blendMask & 1);
                if (!same) blendMask = mask;
                if (!same)
                {
                    stable = 0;
                    valid = false;
                }
                else
                    stable++;
                cx = x;
                cy = y;
                cz = z;
                fb = f;
                model0.set(model);
                project0.set(proj);
                clip.set(proj).mul(model);
                if (!uniforms || atlasId == 0)
                {
                    inputRejects++;
                    valid = false;
                    return;
                }
                if (!cameraProjection(model, proj))
                {
                    matrixRejects++;
                    valid = false;
                    return;
                }
                if (proj.m03() != 0 || proj.m13() != 0 || proj.m33() != 0) tiltFrames++;
                if (!Depth.valid(fb) || Depth.object(GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE) < 24)
                {
                    invalidState++;
                    valid = false;
                    return;
                }
                if (valid && !preferCpu && !Depth.reliableAlpha()) valid = false;
                if (valid
                        && (!Snapshot.verify(list, false, a, b, c)
                                || Depth.object(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) != Depth.capturedTex))
                {
                    valid = false;
                    invalid++;
                }
                if (valid)
                {
                    if (preferCpu && Cpu.cached)
                    {
                        mode = CPU;
                        cpuFrames++;
                    }
                    else
                        mode = REPLAY;
                    reuse++;
                }
                else if (stable >= SETTLE_FRAMES && frame >= next && frame - lastTrain >= 6 && seenTickers > 0
                        && !depthFault && !Agent.budgets.get().pending)
                {
                    // Commit to full draws before even the first section of this frame.
                    fullFrame = frame;
                    mode = TRAIN;
                    partial = false;
                    serial++;
                    draws.clear();
                    Snapshot.verify(list, true, a, b, c);
                    blendMask = mask;
                    Depth.checkAlpha = mask != 0;
                    maskedAlpha = !Depth.reliableAlpha();
                    cpuCandidate = false;
                    if (!cpuFault) try
                        {
                            cpuCandidate = Cpu.prepare(list, a, b, x, y, z);
                        }
                        catch (Throwable failure)
                        {
                            cpuFault = true;
                            Cpu.cached = false;
                            failure.printStackTrace(log);
                        }
                }
                else if (!cpuFault)
                {
                    try
                    {
                        if (Cpu.prepare(list, a, b, x, y, z))
                        {
                            mode = CPU;
                            cpuFrames++;
                        }
                    }
                    catch (Throwable failure)
                    {
                        cpuFault = true;
                        Cpu.cached = false;
                        failure.printStackTrace(log);
                    }
                }
                expected = 1;
                return;
            }
            if (mode == NONE) return;
            int bit = 1 << pass;
            boolean blend = glIsEnabled(GL_BLEND);
            if (mode == TRAIN)
            {
                if (blend) blendMask |= bit;
                Depth.checkAlpha |= blend;
                maskedAlpha |= !Depth.reliableAlpha();
            }
            else if (mode == REPLAY && (blend != ((blendMask & bit) != 0) || !Depth.reliableAlpha()))
            {
                mode = NONE;
                valid = false;
                return;
            }
            if (pass != expected++ || !uniforms || !same || !Depth.valid(fb))
            {
                invalidState++;
                mode = NONE;
                valid = false;
                return;
            }
        }
        catch (Throwable t)
        {
            stop(t);
        }
    }

    public static boolean skip(Object buffer, float x, float y, float z)
    {
        if (layer < 0 || disabled) return false;
        calls[layer]++;
        Mesh m = map.get(buffer);
        if (m != null) verts[layer] += m.count;
        if (mode == NONE) return false;
        if (mode == CPU)
        {
            if (fullFrame == frame)
            {
                trainSkips++;
                return false;
            }
            if (m == null)
            {
                untracked++;
                return false;
            }
            if (Cpu.skip(m, x, y, z))
            {
                hidden[layer]++;
                cpuHidden[layer]++;
                skipped[layer] += m.count;
                return true;
            }
            return false;
        }
        if (mode == TRANSLUCENT)
        {
            if (m == null)
            {
                untracked++;
                return false;
            }
            if (m.translucency != serial || m.x != x || m.y != y || m.z != z)
            {
                m.x = x;
                m.y = y;
                m.z = z;
                m.translucency = serial;
                m.hidden = blocked(m);
            }
            if (m.hidden)
            {
                hidden[3]++;
                skipped[3] += m.count;
                return true;
            }
            return false;
        }
        if (m == null)
        {
            untracked++;
            // Exclude unknown depth producers without throwing away known earlier layers.
            // This VBO and any later draw are never considered contributors to the map.
            if (mode == TRAIN && !partial)
            {
                try
                {
                    if (!Depth.capture(fb, atlasId))
                    {
                        failed++;
                        mode = NONE;
                        valid = false;
                        next = frame + 180;
                        return false;
                    }
                    partial = true;
                    earlyReads++;
                }
                catch (Throwable t)
                {
                    valid = false;
                    mode = NONE;
                    depthFault = true;
                    t.printStackTrace(log);
                }
            }
            return false;
        }
        if (mode == TRAIN)
        {
            if (m.token == serial)
            {
                mode = NONE;
                valid = false;
                return false;
            }
            m.token = serial;
            m.layer = layer;
            m.x = x;
            m.y = y;
            m.z = z;
            m.hidden = false;
            draws.add(m);
            return false;
        }
        if (m.token != serial || m.layer != layer || m.x != x || m.y != y || m.z != z)
        {
            mode = NONE;
            valid = false;
            return false;
        }
        if (m.hidden)
        {
            hidden[layer]++;
            skipped[layer] += m.count;
            return true;
        }
        return false;
    }

    public static void end()
    {
        if (layer != 2 || expected != 3) return;
        if (mode == CPU || (mode == REPLAY && valid))
        {
            opaqueDone = frame;
            return;
        }
        if (mode != TRAIN || fullFrame != frame || draws.isEmpty()) return;
        mode = NONE;
        try
        {
            long start = System.nanoTime();
            lastTrain = frame;
            if (!partial && !Depth.capture(fb, atlasId))
            {
                if (++failed < 5)
                    log.println("[xjdepth] capture fallback fbo=" + fb + " tex=" + atlasId
                            + " viewport=" + Arrays.toString(viewport));
                next = frame + 60;
                return;
            }
            if (maskedAlpha)
            {
                // Retain only the independently certified CPU mask in this case.
                Arrays.fill(Depth.z, 1.0f);
            }
            // Animated cutout sprites can develop holes. Never re-use their depth.
            animatedQuads = erased = retained = 0;
            for (Mesh m : draws)
                if (m.dynamic != null)
                    for (int j = 0; j < m.used; j += 6)
                    {
                        animatedQuads++;
                        Animated.erase(m, j);
                    }
            for (float d : Depth.z)
                if (d < 1f) retained++;
            int n = 0, soft = 0;
            long depthVertices = 0, softVertices = 0;
            for (Mesh m : draws)
            {
                m.hidden = blocked(m);
                if (m.hidden)
                {
                    n++;
                    depthVertices += m.count;
                }
                if (cpuCandidate && Cpu.skip(m, m.x, m.y, m.z))
                {
                    soft++;
                    softVertices += m.count;
                }
            }
            preferCpu = cpuCandidate && (maskedAlpha || (soft > n && softVertices > depthVertices));
            if (preferCpu)
                cpuWins++;
            else
                gpuWins++;
            valid = true;
            trained++;
            trainTime += System.nanoTime() - start;
            if (trained <= 12 || trained % 128 == 0)
                log.println("[xjdepth] train=" + trained + " frame=" + frame + " rawTiles=" + Depth.rawTiles
                        + " alphaTiles=" + Depth.alphaTiles + " protectedTiles=" + erased
                        + " usableTiles=" + retained + " blend=" + Depth.checkAlpha + " animated=" + animatedQuads
                        + " draws=" + draws.size() + " depthHidden=" + n + " cpuHidden=" + soft + " depthVertices="
                        + depthVertices + " cpuVertices=" + softVertices + " next=" + (preferCpu ? "cpu" : "depth")
                        + " elapsed_us=" + (System.nanoTime() - start) / 1000);
        }
        catch (Throwable t)
        {
            valid = false;
            mode = NONE;
            depthFault = true;
            t.printStackTrace(log);
        }
    }

    static boolean blocked(Mesh m)
    {
        if (test(m, m.all)) return true;
        for (Bounds b : m.cells)
            if (b != null && !test(m, b)) return false;
        return true;
    }

    static boolean test(Mesh mesh, Bounds b)
    {
        double x0 = Double.POSITIVE_INFINITY, y0 = x0, x1 = -x0, y1 = -x0, near = x0;
        Matrix4f m = clip;
        for (int i = 0; i < 8; i++)
        {
            double a = mesh.x + ((i & 1) == 0 ? b.x : b.X), c = mesh.y + ((i & 2) == 0 ? b.y : b.Y),
                   d = mesh.z + ((i & 4) == 0 ? b.z : b.Z);
            double w = m.m03() * a + m.m13() * c + m.m23() * d + m.m33();
            if (!(w > .15)) return false;
            near = Math.min(near, (m.m02() * a + m.m12() * c + m.m22() * d + m.m32()) / w);
            double sx = (1 + (m.m00() * a + m.m10() * c + m.m20() * d + m.m30()) / w) * (W * .5);
            double sy = (1 + (m.m01() * a + m.m11() * c + m.m21() * d + m.m31()) / w) * (H * .5);
            x0 = Math.min(x0, sx);
            x1 = Math.max(x1, sx);
            y0 = Math.min(y0, sy);
            y1 = Math.max(y1, sy);
        }
        if (x1 < -2 || x0 > W + 2 || y1 < -2 || y0 > H + 2) return true;
        int l = (int) Math.max(0, x0 - 1) / D, r = (int) Math.min(W - 1, x1 + 1) / D,
            bot = (int) Math.max(0, y0 - 1) / D, t = (int) Math.min(H - 1, y1 + 1) / D;
        double minZ = .5 * (1 + near) - .000002;
        if (!(minZ > 0 && minZ <= 1)) return false;
        for (int row = bot; row <= t; row++)
        {
            int start = row * NX + l, end = row * NX + r;
            for (int k = start; k <= end; k++)
                if (!(Depth.z[k] < minZ)) return false;
        }
        return true;
    }
}
