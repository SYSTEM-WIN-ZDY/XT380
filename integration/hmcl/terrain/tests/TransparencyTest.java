// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static org.lwjgl.opengl.GL11C.*;
import static org.lwjgl.opengl.GL13C.*;
import static org.lwjgl.opengl.GL20C.*;
import static org.lwjgl.opengl.GL30C.*;
import static xjdepth.SelfTest.*;

import java.io.*;
import java.util.*;
import org.joml.Matrix4f;
import org.lwjgl.opengl.GL;

public final class TransparencyTest
{
    static final Object solid = new Object(), cutout = new Object(), mipped = new Object(),
                        translucent = new Object();
    static int atlasId;
    static boolean transparentSolid;
    static final int W = 854, H = 480;
    static final Matrix4f proj = new Matrix4f().perspective((float) Math.toRadians(70), (float) W / H, .05f, 768);
    static final Object[] buffers = new Object[5];
    static final float[][] pos = {{-8, -8, -8}, {8, -8, -8}, {-24, -8, -8}, {-8, -8, -80}, {-8, -8, -100}};

    static Object create(int tag, boolean hole) throws Exception
    {
        return Class.forName("RealShader", true, extra)
                .getMethod("mesh", int.class, boolean.class)
                .invoke(null, tag, hole);
    }

    static int[] render(int[] p, boolean mod) throws Exception
    {
        Matrix4f model = new Matrix4f();
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        var draw = Class.forName("RealShader", true, extra).getMethod("draw", Object.class);
        int i = 0;
        for (Object label : new Object[] {solid, cutout, mipped, translucent})
        {
            int prog = p[transparentSolid && i == 1 ? 0 : i];
            glUseProgram(prog);
            glUniformMatrix4fv(glGetUniformLocation(prog, "ModelViewMat"), false, model.get(new float[16]));
            glUniformMatrix4fv(glGetUniformLocation(prog, "ProjMat"), false, proj.get(new float[16]));
            glUniform1f(glGetUniformLocation(prog, "FogStart"), 200);
            glUniform1f(glGetUniformLocation(prog, "FogEnd"), 500);
            if (mod)
                Cull.begin(label, solid, cutout, mipped, translucent, solid, solid, solid, model, proj, List.of(), 0,
                        0, 0, 0);
            if (i < 2 || i == 3)
            {
                float z = i == 0 ? -80f : i == 3 ? -40f : -8f;
                if (!mod || !Cull.skip(buffers[i], -8, -8, z))
                {
                    glUniform3f(glGetUniformLocation(prog, "ChunkOffset"), -8, -8, z);
                    draw.invoke(null, buffers[i]);
                }
            }
            if (mod) Cull.end();
            i++;
        }
        int[] out = new int[W * H];
        glReadPixels(0, 0, W, H, GL_RGBA, GL_UNSIGNED_BYTE, out);
        check(glGetError() == 0, "gl error");
        return out;
    }

    public static void main(String[] args) throws Exception
    {
        for (String name : new String[] {"ftf", "eqe", "gem"})
            Class.forName(name, false, SelfTest.class.getClassLoader()).getDeclaredMethods();
        System.load(new File("egl.so").getAbsolutePath());
        check(context() == 0, "EGL");
        GL.createCapabilities();
        Class.forName("com.mojang.blaze3d.systems.RenderSystem").getMethod("initRenderThread").invoke(null);
        glBindFramebuffer(GL_FRAMEBUFFER, glGenFramebuffers());
        int color = glGenTextures();
        glBindTexture(GL_TEXTURE_2D, color);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, W, H, 0, GL_RGBA, GL_UNSIGNED_BYTE, 0L);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
        int depthTex = glGenTextures();
        glBindTexture(GL_TEXTURE_2D, depthTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, W, H, 0, GL_DEPTH_COMPONENT, GL_FLOAT, 0L);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, depthTex, 0);
        check(glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE, "framebuffer");
        glViewport(0, 0, W, H);
        glEnable(GL_BLEND);
        org.lwjgl.opengl.GL14C.glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
        glEnable(GL_CULL_FACE);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_LEQUAL);
        glClearColor(.05f, .25f, .3f, 1);
        for (int i = 0; i < 2; i++)
        {
            glActiveTexture(GL_TEXTURE0 + i);
            int tex = glGenTextures();
            if (i == 0) atlasId = tex;
            glBindTexture(GL_TEXTURE_2D, tex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, new int[] {-1});
        }
        int[] prog = new int[] {program("rendertype_solid", true), program("rendertype_cutout_mipped", true),
                program("rendertype_cutout", true), program("rendertype_translucent", true)};
        Cull.atlas(solid, solid, atlasId, 64, 64, 0);
        Cull.sprite(solid, null, 0, .05f, 0, .05f);
        buffers[0] = create(3, false);
        buffers[1] = create(1, false);
        buffers[3] = create(7, false);
        var resort = Class.forName("RealShader", true, extra).getMethod("resort", Object.class);
        Cull.Mesh old = Cull.map.get(buffers[3]);
        check(old != null, "initial indexed upload");

        var update = Class.forName("RealShader", true, extra)
                             .getMethod("rebuild", Object.class, int.class, boolean.class, float.class);
        int stage = 0;
        for (float alpha : new float[] {1, .75f, .25f, 1, 1})
        {
            if (stage > 0) update.invoke(null, buffers[1], 1, stage == 3, alpha);
            long before = Cull.hidden[0], bt = Cull.hidden[3];
            for (int f = 0; f < 17; f++)
            {
                if (f == 14)
                {
                    resort.invoke(null, buffers[3]);
                    check(Cull.map.get(buffers[3]) == old, "index-only identity");
                }
                int[] a = render(prog, false), b = render(prog, true);
                check(Arrays.equals(a, b),
                        "mismatch stage=" + stage + " frame=" + f + " index=" + Arrays.mismatch(a, b));
            }
            boolean hide = stage == 0 || stage == 4;
            check((Cull.hidden[0] > before) == hide, "alpha fallback " + stage);
            check((Cull.hidden[3] > bt) == hide, "translucent visibility " + stage);
            stage++;
        }
        // The solid shader has no discard. A zero-alpha surface writes depth but
        // leaves destination alpha at one with ordinary source-over blending.
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        check(!Depth.reliableAlpha(), "destination alpha was treated as coverage");
        transparentSolid = true;
        update.invoke(null, buffers[1], 1, false, 0f);
        long previous = Cull.hidden[0];
        for (int i = 0; i < 17; i++)
        {
            int[] a = render(prog, false), b = render(prog, true);
            check(Arrays.equals(a, b), "zero-alpha solid hid background at " + Arrays.mismatch(a, b));
        }
        check(Cull.hidden[0] == previous, "lost background behind invisible foreground");
        Cull.stats();
        check(Cull.updated >= 4 && Cull.sorts >= 5, "missed refresh");
        System.out.println("PASS 102 frames including zero-alpha solid, sorted VBO and 5 index-only reuploads");
    }
}
