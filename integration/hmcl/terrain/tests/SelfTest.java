// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static org.lwjgl.opengl.GL11C.*;
import static org.lwjgl.opengl.GL13C.*;
import static org.lwjgl.opengl.GL15C.*;
import static org.lwjgl.opengl.GL20C.*;
import static org.lwjgl.opengl.GL30C.*;

import java.io.*;
import java.nio.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import org.lwjgl.opengl.GL;

public class SelfTest
{
    static native int context();

    static String resource(String path) throws Exception
    {
        try (var is = SelfTest.class.getResourceAsStream("/assets/minecraft/shaders/" + path))
        {
            return new String(is.readAllBytes(), StandardCharsets.UTF_8);
        }
    }

    static void check(boolean val, String s)
    {
        if (!val) throw new AssertionError(s);
    }

    static int compile(String str, int kind) throws Exception
    {
        for (String inc : new String[] {"light.glsl", "fog.glsl"})
            str = str.replace("#moj_import <" + inc + ">", resource("include/" + inc).replace("#version 150", ""));
        int s = glCreateShader(kind);
        glShaderSource(s, str);
        glCompileShader(s);
        check(glGetShaderi(s, GL_COMPILE_STATUS) == GL_TRUE, "compile " + glGetShaderInfoLog(s));
        return s;
    }

    static final java.net.URLClassLoader extra;
    static
    {
        try
        {
            extra = new java.net.URLClassLoader(new java.net.URL[] {new File("extratest").toURI().toURL()});
        }
        catch (Exception e)
        {
            throw new AssertionError(e);
        }
    }

    static int realCompile(String name, boolean vertex) throws Exception
    {
        return (Integer) Class.forName("RealShader", true, extra)
                .getMethod("load", String.class, boolean.class)
                .invoke(null, name, vertex);
    }

    static int program(String name, boolean patch) throws Exception
    {
        String vertex = resource("core/" + name + ".vsh");
        int prog = glCreateProgram();
        glAttachShader(prog, patch ? realCompile(name, true) : compile(vertex, GL_VERTEX_SHADER));
        glAttachShader(prog,
                patch ? realCompile(name, false) : compile(resource("core/" + name + ".fsh"), GL_FRAGMENT_SHADER));
        int i = 0;
        for (String a : new String[] {"Position", "Color", "UV0", "UV2", "Normal"})
            glBindAttribLocation(prog, i++, a);
        glLinkProgram(prog);
        check(glGetProgrami(prog, GL_LINK_STATUS) == GL_TRUE, "link " + glGetProgramInfoLog(prog));
        glUseProgram(prog);
        float[] ident = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        for (String a : new String[] {"ModelViewMat", "ProjMat"})
            glUniformMatrix4fv(glGetUniformLocation(prog, a), false, ident);
        glUniform4f(glGetUniformLocation(prog, "ColorModulator"), 1, 1, 1, 1);
        glUniform1f(glGetUniformLocation(prog, "FogStart"), .8f);
        glUniform1f(glGetUniformLocation(prog, "FogEnd"), 2f);
        glUniform4f(glGetUniformLocation(prog, "FogColor"), .6f, .1f, .2f, 1);
        glUniform1i(glGetUniformLocation(prog, "Sampler0"), 0);
        glUniform1i(glGetUniformLocation(prog, "Sampler2"), 1);
        return prog;
    }
}
