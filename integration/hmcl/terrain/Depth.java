// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static org.lwjgl.opengl.GL11C.*;
import static org.lwjgl.opengl.GL13C.*;
import static org.lwjgl.opengl.GL14C.*;
import static org.lwjgl.opengl.GL15C.*;
import static org.lwjgl.opengl.GL20C.*;
import static org.lwjgl.opengl.GL21C.*;
import static org.lwjgl.opengl.GL30C.*;
import static org.lwjgl.opengl.GL33C.*;

import java.nio.*;

final class Depth
{
    static final int W = 854, H = 480, D = 4, NX = (W + D - 1) / D, NY = (H + D - 1) / D;
    static final float[] z = new float[NX * NY];
    static final FloatBuffer out =
            ByteBuffer.allocateDirect(z.length * 4).order(ByteOrder.nativeOrder()).asFloatBuffer();
    static final int[] viewport = new int[4];
    static int program, vao, fbo, depth, rawTiles, alphaTiles;
    static boolean checkAlpha;
    static final ByteBuffer colorMask = ByteBuffer.allocateDirect(4);

    // An alpha-zero texel can write near depth while leaving the far color and
    // destination alpha intact. Such a blended result cannot prove coverage.
    static boolean reliableAlpha()
    {
        if (!glIsEnabled(GL_BLEND)) return true;
        glGetBooleanv(GL_COLOR_WRITEMASK, colorMask);
        return colorMask.get(3) != 0 && glGetInteger(GL_BLEND_SRC_ALPHA) == GL_ONE
                && glGetInteger(GL_BLEND_DST_ALPHA) == GL_ZERO && glGetInteger(GL_BLEND_EQUATION_ALPHA) == GL_FUNC_ADD
                && glGetInteger(GL_BLEND_SRC_RGB) == GL_SRC_ALPHA
                && glGetInteger(GL_BLEND_DST_RGB) == GL_ONE_MINUS_SRC_ALPHA;
    }

    static int compile(int type, String source)
    {
        int s = glCreateShader(type);
        glShaderSource(s, source);
        glCompileShader(s);
        if (glGetShaderi(s, GL_COMPILE_STATUS) != GL_TRUE) throw new IllegalStateException(glGetShaderInfoLog(s));
        return s;
    }

    static void init()
    {
        int v = compile(GL_VERTEX_SHADER,
                "#version 150\nvoid main(){vec2 "
                + "t=vec2((gl_VertexID<<1)&2,gl_VertexID&2);gl_Position=vec4(t*2.0-1.0,0.0,1.0);}");
        int f = compile(GL_FRAGMENT_SHADER,
                "#version 150\nuniform sampler2D src;uniform sampler2D coverage;uniform int checkAlpha;void "
                + "main(){ivec2 t=ivec2(gl_FragCoord.xy)*4;float d=0.0;bool opaque=true;for(int j=0;j<4;j++)for(int "
                + "i=0;i<4;i++){ivec2 "
                + "p=min(t+ivec2(i,j),ivec2(853,479));d=max(d,texelFetch(src,p,0).r);if(checkAlpha!=0&&texelFetch("
                + "coverage,p,0).a!=1.0)opaque=false;}gl_FragDepth=d>=1.0?1.0:(opaque?d:0.0);}");
        program = glCreateProgram();
        glAttachShader(program, v);
        glAttachShader(program, f);
        glLinkProgram(program);
        glDeleteShader(v);
        glDeleteShader(f);
        if (glGetProgrami(program, GL_LINK_STATUS) != GL_TRUE)
            throw new IllegalStateException(glGetProgramInfoLog(program));
        glUseProgram(program);
        glUniform1i(glGetUniformLocation(program, "src"), 0);
        glUniform1i(glGetUniformLocation(program, "coverage"), 1);
        vao = glGenVertexArrays();
        fbo = glGenFramebuffers();
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        depth = glGenRenderbuffers();
        glBindRenderbuffer(GL_RENDERBUFFER, depth);
        glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, NX, NY);
        glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
        glDrawBuffer(GL_NONE);
        glReadBuffer(GL_NONE);
        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
            throw new IllegalStateException("depth FBO");
    }

    static boolean transparent(int expected)
    {
        glGetIntegerv(GL_VIEWPORT, viewport);
        int fn = glGetInteger(GL_DEPTH_FUNC);
        return expected != 0 && glGetInteger(GL_DRAW_FRAMEBUFFER_BINDING) == expected && viewport[0] == 0
                && viewport[1] == 0 && viewport[2] == W && viewport[3] == H && glIsEnabled(GL_DEPTH_TEST)
                && (fn == GL_LEQUAL || fn == GL_LESS) && !glIsEnabled(GL_POLYGON_OFFSET_FILL)
                && object(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME) == capturedTex;
    }

    static int capturedTex;

    static boolean valid(int expected)
    {
        glGetIntegerv(GL_VIEWPORT, viewport);
        return expected != 0 && glGetInteger(GL_DRAW_FRAMEBUFFER_BINDING) == expected && viewport[0] == 0
                && viewport[1] == 0 && viewport[2] == W && viewport[3] == H && glGetInteger(GL_SAMPLES) == 0
                && glGetBoolean(GL_DEPTH_WRITEMASK) && glIsEnabled(GL_DEPTH_TEST)
                && (glGetInteger(GL_DEPTH_FUNC) == GL_LEQUAL || glGetInteger(GL_DEPTH_FUNC) == GL_LESS)
                && !glIsEnabled(GL_SCISSOR_TEST) && !glIsEnabled(GL_STENCIL_TEST)
                && !glIsEnabled(GL_POLYGON_OFFSET_FILL) && glIsEnabled(GL_CULL_FACE)
                && glGetInteger(GL_CULL_FACE_MODE) == GL_BACK && glGetInteger(GL_FRONT_FACE) == GL_CCW;
    }

    static int object(int pname)
    {
        return glGetFramebufferAttachmentParameteri(GL_DRAW_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, pname);
    }

    static boolean capture(int framebuffer, int atlas)
    {
        if (!valid(framebuffer) || glGetInteger(GL_PIXEL_PACK_BUFFER_BINDING) != 0
                || glGetInteger(GL_PACK_ROW_LENGTH) != 0 || glGetInteger(GL_PACK_SKIP_ROWS) != 0
                || glGetInteger(GL_PACK_SKIP_PIXELS) != 0 || glGetBoolean(GL_PACK_SWAP_BYTES)
                || object(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE) != GL_TEXTURE
                || object(GL_FRAMEBUFFER_ATTACHMENT_DEPTH_SIZE) < 24
                || object(GL_FRAMEBUFFER_ATTACHMENT_TEXTURE_LEVEL) != 0)
            return false;
        int texture = object(GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME);
        if (texture == 0) return false;
        if (glGetFramebufferAttachmentParameteri(
                    GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_TYPE)
                        != GL_TEXTURE
                || glGetFramebufferAttachmentParameteri(
                           GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_ALPHA_SIZE)
                        < 8)
            return false;
        int color = glGetFramebufferAttachmentParameteri(
                GL_DRAW_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_FRAMEBUFFER_ATTACHMENT_OBJECT_NAME);
        if (color == 0) return false;
        double clear = glGetDouble(GL_DEPTH_CLEAR_VALUE);
        int oldFunc = glGetInteger(GL_DEPTH_FUNC);
        int active = glGetInteger(GL_ACTIVE_TEXTURE);
        glActiveTexture(GL_TEXTURE0);
        int original = glGetInteger(GL_TEXTURE_BINDING_2D), read = glGetInteger(GL_READ_FRAMEBUFFER_BINDING);
        int oldVao = glGetInteger(GL_VERTEX_ARRAY_BINDING), oldProg = glGetInteger(GL_CURRENT_PROGRAM),
            rb = glGetInteger(GL_RENDERBUFFER_BINDING);
        glActiveTexture(GL_TEXTURE1);
        int originalOne = glGetInteger(GL_TEXTURE_BINDING_2D);
        glActiveTexture(GL_TEXTURE0);
        try
        {
            if (original != atlas || glGetInteger(GL_SAMPLER_BINDING) != 0) return false;
            int min = glGetTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER);
            if (glGetTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER) != GL_NEAREST
                    || (min != GL_NEAREST_MIPMAP_LINEAR && min != GL_NEAREST_MIPMAP_NEAREST && min != GL_NEAREST))
                return false;
            if (program == 0) init();
            glBindFramebuffer(GL_FRAMEBUFFER, fbo);
            glActiveTexture(GL_TEXTURE1);
            if (glGetInteger(GL_SAMPLER_BINDING) != 0) return false;
            glBindTexture(GL_TEXTURE_2D, color);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, texture);
            if (glGetTexLevelParameteri(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH) != W
                    || glGetTexLevelParameteri(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT) != H
                    || glGetTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE) != GL_NONE)
                return false;
            glUseProgram(program);
            glUniform1i(glGetUniformLocation(program, "checkAlpha"), checkAlpha ? 1 : 0);
            glBindVertexArray(vao);
            glViewport(0, 0, NX, NY);
            glDepthFunc(GL_ALWAYS);
            glClearDepth(1.0);
            glClear(GL_DEPTH_BUFFER_BIT);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            out.clear();
            glReadPixels(0, 0, NX, NY, GL_DEPTH_COMPONENT, GL_FLOAT, out);
            if (glGetError() != GL_NO_ERROR) return false;
            out.get(z);
            capturedTex = texture;
            rawTiles = alphaTiles = 0;
            for (int i = 0; i < z.length; i++)
            {
                float d = z[i];
                if (!(d >= 0 && d <= 1)) return false;
                if (d < 1) rawTiles++;
                // Zero is reserved for a tile with fully populated depth but
                // insufficient opacity. Never let such a tile hide a target.
                if (d == 0)
                    z[i] = 1f;
                else if (d < 1)
                    alphaTiles++;
            }
            return true;
        }
        finally
        {
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, framebuffer);
            glBindFramebuffer(GL_READ_FRAMEBUFFER, read);
            glBindRenderbuffer(GL_RENDERBUFFER, rb);
            glBindVertexArray(oldVao);
            glViewport(0, 0, W, H);
            glDepthFunc(oldFunc);
            glClearDepth(clear);
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, originalOne);
            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, original);
            glActiveTexture(active);
            glUseProgram(oldProg);
        }
    }
}
