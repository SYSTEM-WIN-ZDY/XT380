// SPDX-License-Identifier: Apache-2.0
// Use Minecraft 1.20.4's actual LWJGL artifacts, including its bundled GLFW.
import java.nio.ByteBuffer;
import java.nio.FloatBuffer;
import java.nio.IntBuffer;
import java.util.Locale;

import org.lwjgl.Version;
import org.lwjgl.glfw.GLFWErrorCallback;
import org.lwjgl.opengl.GL;
import org.lwjgl.system.MemoryStack;
import org.lwjgl.system.MemoryUtil;
import org.lwjgl.system.JNI;
import org.lwjgl.system.linux.X11;

import static org.lwjgl.glfw.GLFW.*;
import static org.lwjgl.glfw.GLFWNativeGLX.*;
import static org.lwjgl.glfw.GLFWNativeX11.*;
import static org.lwjgl.opengl.GL32C.*;
import static org.lwjgl.opengl.GLX.*;

public final class LwjglX11Probe
{
    private static int errors;

    private static void require(boolean condition, String stage)
    {
        if (!condition) throw new IllegalStateException(stage);
    }

    private static int shader(int kind, String text)
    {
        int shader = glCreateShader(kind);
        glShaderSource(shader, text);
        glCompileShader(shader);
        require(glGetShaderi(shader, GL_COMPILE_STATUS) != 0, "shader: " + glGetShaderInfoLog(shader));
        return shader;
    }

    private static boolean software(String renderer)
    {
        String lower = renderer.toLowerCase(Locale.ROOT);
        for (String name : new String[]{"llvmpipe", "softpipe", "swrast", "software", "swiftshader"})
            if (lower.contains(name)) return true;
        return false;
    }

    private static boolean extension(long display, String name)
    {
        long query = X11.getLibrary().getFunctionAddress("XQueryExtension");
        require(query != 0, "XQueryExtension-entry");
        try (MemoryStack stack = MemoryStack.stackPush())
        {
            return JNI.callPPPPPI(display, MemoryUtil.memAddress(stack.UTF8(name)),
                                  MemoryUtil.memAddress(stack.mallocInt(1)),
                                  MemoryUtil.memAddress(stack.mallocInt(1)),
                                  MemoryUtil.memAddress(stack.mallocInt(1)), query) != 0;
        }
    }

    private static void run(boolean softwareControl, boolean virglControl) throws Exception
    {
        long frameMillis = Long.getLong("xj380.probe.frameMillis", 200L);
        require(frameMillis >= 100 && frameMillis <= 2000, "frame-period");
        GLFWErrorCallback callback = GLFWErrorCallback.create((code, description) -> {
            ++errors;
            System.err.println("LWJGL_X11_ERROR code=" + code + " message=" + MemoryUtil.memUTF8(description));
        });
        callback.set();
        glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_X11);
        System.out.println("LWJGL_X11_VERSION=" + Version.getVersion());
        System.out.println("LWJGL_X11_GLFW=" + glfwGetVersionString());
        require(glfwInit(), "glfwInit-X11");
        require(glfwGetPlatform() == GLFW_PLATFORM_X11, "GLFW-X11-platform");
        glfwDefaultWindowHints();
        glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 3);
        glfwWindowHint(GLFW_CONTEXT_VERSION_MINOR, 2);
        glfwWindowHint(GLFW_OPENGL_PROFILE, GLFW_OPENGL_CORE_PROFILE);
        glfwWindowHint(GLFW_OPENGL_FORWARD_COMPAT, GLFW_TRUE);
        glfwWindowHint(GLFW_DEPTH_BITS, 24);
        glfwWindowHint(GLFW_VISIBLE, GLFW_FALSE);
        long window = glfwCreateWindow(320, 240, "XJ380 Java17 LWJGL X11", 0, 0);
        require(window != 0, "glfwCreateWindow");
        System.out.println("LWJGL_X11_PID=" + ProcessHandle.current().pid());
        System.out.println("LWJGL_X11_WINDOW=" + glfwGetX11Window(window));
        glfwMakeContextCurrent(window);
        GL.createCapabilities();
        glfwSwapInterval(0);
        glfwShowWindow(window);
        String renderer = glGetString(GL_RENDERER);
        String vendor = glGetString(GL_VENDOR);
        String version = glGetString(GL_VERSION);
        int major = glGetInteger(GL_MAJOR_VERSION), minor = glGetInteger(GL_MINOR_VERSION);
        int profile = glGetInteger(GL_CONTEXT_PROFILE_MASK);
        boolean direct = glXIsDirect(glfwGetX11Display(), glfwGetGLXContext(window));
        long display = glfwGetX11Display();
        boolean glx = extension(display, "GLX"), dri3 = extension(display, "DRI3");
        boolean present = extension(display, "Present"), xinput = extension(display, "XInputExtension");
        boolean xfixes = extension(display, "XFIXES");
        System.out.printf("LWJGL_X11_CAPABILITIES glx=%d dri3=%d present=%d xinput=%d xfixes=%d%n",
                          glx ? 1 : 0, dri3 ? 1 : 0, present ? 1 : 0, xinput ? 1 : 0, xfixes ? 1 : 0);
        System.out.println("LWJGL_X11_RENDERER=" + renderer);
        System.out.println("LWJGL_X11_VENDOR=" + vendor);
        System.out.println("LWJGL_X11_GL_VERSION=" + version);
        System.out.printf("LWJGL_X11_CONTEXT platform=x11 major=%d minor=%d profile=%d direct=%d software_control=%d%n",
                          major, minor, profile, direct ? 1 : 0, softwareControl ? 1 : 0);
        require(major > 3 || major == 3 && minor >= 2, "OpenGL-3.2");
        require((profile & GL_CONTEXT_CORE_PROFILE_BIT) != 0, "Core-profile");
        if (!softwareControl) require(direct && !software(renderer) && dri3 && present, "hardware-rendering-required");
        if (virglControl)
        {
            require(direct && renderer.startsWith("virgl") && dri3 && present, "virgl-transport-required");
            System.out.println("LWJGL_X11_CONTROL=virgl-software-host");
        }

        int vertex = shader(GL_VERTEX_SHADER, "#version 150\nin vec2 position;\nuniform float depth;\n" +
                            "void main(){gl_Position=vec4(position,depth,1.0);}\n");
        int fragment = shader(GL_FRAGMENT_SHADER, "#version 150\nuniform sampler2D image;\n" +
                              "uniform vec3 tint;\nout vec4 outputColor;\n" +
                              "void main(){outputColor=texture(image,vec2(0.5))*vec4(tint,1.0);}\n");
        int program = glCreateProgram();
        glAttachShader(program, vertex);
        glAttachShader(program, fragment);
        glBindAttribLocation(program, 0, "position");
        glBindFragDataLocation(program, 0, "outputColor");
        glLinkProgram(program);
        require(glGetProgrami(program, GL_LINK_STATUS) != 0, "link: " + glGetProgramInfoLog(program));
        glDeleteShader(vertex);
        glDeleteShader(fragment);
        glUseProgram(program);
        int tint = glGetUniformLocation(program, "tint"), depth = glGetUniformLocation(program, "depth");
        require(tint >= 0 && depth >= 0, "shader-uniforms");
        glUniform1i(glGetUniformLocation(program, "image"), 0);
        int vao = glGenVertexArrays(), vbo = glGenBuffers(), texture = glGenTextures();
        glBindVertexArray(vao);
        glBindBuffer(GL_ARRAY_BUFFER, vbo);
        glEnableVertexAttribArray(0);
        glVertexAttribPointer(0, 2, GL_FLOAT, false, 0, 0L);
        glBindTexture(GL_TEXTURE_2D, texture);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        try (MemoryStack stack = MemoryStack.stackPush())
        {
            ByteBuffer white = stack.malloc(4).putInt(-1);
            white.flip();
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, white);
        }
        glEnable(GL_DEPTH_TEST);
        ByteBuffer pixels = MemoryUtil.memAlloc(320 * 240 * 3);
        long previous = 0;
        int verified = 0;
        for (int frame = 1; frame <= 24; ++frame)
        {
            glfwPollEvents();
            require(!glfwWindowShouldClose(window), "unexpected-close");
            try (MemoryStack stack = MemoryStack.stackPush())
            {
                IntBuffer width = stack.mallocInt(1), height = stack.mallocInt(1);
                glfwGetFramebufferSize(window, width, height);
                require(width.get(0) == 320 && height.get(0) == 240, "framebuffer-size");
                glViewport(0, 0, 320, 240);
                glClearColor(0.05f, 0.05f, 0.05f, 1.0f);
                glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
                for (int color = 0; color < 3; ++color)
                {
                    float x0 = (20 + color * 100) / 160.0f - 1.0f, x1 = x0 + 80 / 160.0f;
                    float y0 = (20 + (frame * 3) % 70) / 120.0f - 1.0f, y1 = y0 + 100 / 120.0f;
                    FloatBuffer vertices = stack.floats(x0, y0, x1, y0, x1, y1, x0, y0, x1, y1, x0, y1);
                    glBufferData(GL_ARRAY_BUFFER, vertices, GL_STREAM_DRAW);
                    glUniform1f(depth, 0.0f);
                    glUniform3f(tint, color == 0 ? 1 : 0, color == 1 ? 1 : 0, color == 2 ? 1 : 0);
                    glDrawArrays(GL_TRIANGLES, 0, 6);
                    // The farther magenta quad must lose the depth test. A
                    // successful clear alone cannot satisfy this pixel check.
                    glUniform1f(depth, 0.5f);
                    glUniform3f(tint, 1, 0, 1);
                    glDrawArrays(GL_TRIANGLES, 0, 6);
                }
            }
            if (frame == 1 || frame == 12 || frame == 24)
            {
                pixels.clear();
                glReadBuffer(GL_BACK);
                glPixelStorei(GL_PACK_ALIGNMENT, 1);
                glReadPixels(0, 0, 320, 240, GL_RGB, GL_UNSIGNED_BYTE, pixels);
                int[] colors = new int[3];
                long hash = 0xcbf29ce484222325L;
                for (int offset = 0; offset < pixels.capacity(); ++offset)
                    hash = (hash ^ (pixels.get(offset) & 255)) * 0x100000001b3L;
                for (int offset = 0; offset < pixels.capacity(); offset += 3)
                    for (int color = 0; color < 3; ++color)
                        if ((pixels.get(offset + color) & 255) > 200 &&
                            (pixels.get(offset + (color + 1) % 3) & 255) < 20 &&
                            (pixels.get(offset + (color + 2) % 3) & 255) < 20) ++colors[color];
                System.out.printf("LWJGL_X11_SAMPLE frame=%d hash=%016x red=%d green=%d blue=%d%n",
                                  frame, hash, colors[0], colors[1], colors[2]);
                require(hash != previous && colors[0] >= 7000 && colors[1] >= 7000 && colors[2] >= 7000,
                        "shader-texture-depth-pixels");
                previous = hash;
                ++verified;
            }
            require(glGetError() == GL_NO_ERROR && errors == 0, "OpenGL-or-GLFW-error");
            glFinish();
            glfwSwapBuffers(window);
            System.out.println("LWJGL_X11_SWAP frame=" + frame);
            Thread.sleep(frameMillis);
        }
        MemoryUtil.memFree(pixels);
        glDeleteTextures(texture);
        glDeleteBuffers(vbo);
        glDeleteVertexArrays(vao);
        glDeleteProgram(program);
        glfwDestroyWindow(window);
        glfwTerminate();
        glfwSetErrorCallback(null);
        callback.free();
        require(errors == 0, "GLFW-cleanup");
        System.out.printf("LWJGL_X11_PASS frames=24 verified=%d shader=1 texture=1 depth=1 direct=%d software_control=%d%n",
                          verified, direct ? 1 : 0, softwareControl ? 1 : 0);
    }

    public static void main(String[] args)
    {
        boolean virgl = args.length == 1 && args[0].equals("--virgl-software-host-control");
        boolean control = virgl || args.length == 1 && args[0].equals("--software-control");
        try
        {
            require(args.length == 0 || control, "arguments");
            run(control, virgl);
        }
        catch (Throwable failure)
        {
            System.err.println("LWJGL_X11_FAIL stage=" + failure);
            failure.printStackTrace();
            System.exit(1);
        }
    }
}
