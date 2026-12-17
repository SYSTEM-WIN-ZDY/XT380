// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import java.util.Arrays;

public class AnimationTest
{
    public Object[] f;

    public int a()
    {
        return 4;
    }

    public int b()
    {
        return 4;
    }

    static void check(boolean p, String tag)
    {
        if (!p) throw new AssertionError(tag);
    }

    static int unknown(float depth, float x, float y, float z, float X, float Y, float Z)
    {
        Arrays.fill(Depth.z, depth);
        Cull.erased = 0;
        Cull.Mesh m = new Cull.Mesh();
        m.addMoving(x, y, z, X, Y, Z);
        Animated.erase(m, 0);
        return Cull.erased;
    }

    public static void main(String[] args) throws Exception
    {
        Class<?> image = Class.forName("epc");
        Object pixel = image.getConstructor(int.class, int.class, boolean.class).newInstance(4, 8, true);
        var set = image.getMethod("a", int.class, int.class, int.class);
        AnimationTest sprite = new AnimationTest();
        sprite.f = new Object[] {pixel};
        for (int y = 0; y < 8; y++)
            for (int x = 0; x < 4; x++)
                set.invoke(pixel, x, y, ((x + y % 4) % 2 == 0 ? 0xff000000 : 0x00000000) | y * 256 + x);
        check(Animated.stableAlpha(sprite), "animated RGB only");
        set.invoke(pixel, 0, 4, 0);
        check(!Animated.stableAlpha(sprite), "changing alpha");
        image.getMethod("close").invoke(pixel);
        Cull.project0.perspective((float) Math.toRadians(70), 854f / 480, .05f, 768);
        Cull.clip.set(Cull.project0);
        check(unknown(.9999f, -2, -2, 3, 2, 2, 9) == 0, "behind camera");
        check(unknown(.9999f, 6, 1, -.1f, 7, 1, .1f) == 0, "near plane but offscreen");
        check(unknown(.9f, -1, -1, -20, 1, 1, -19) == 0, "hidden by nearer opaque tile");
        int impacted = unknown(.9999f, -1, -1, -20, 1, 1, -19);
        check(impacted > 0 && impacted < 200, "overly broad mask " + impacted);
        Cull.clip.rotateY(-.8f).rotateZ(.2f).rotateY(.8f).translate(.03f, -.04f, 0).rotateX(.01f);
        check(unknown(.9999f, -2, -2, 3, 2, 2, 9) == 0, "tilted behind camera");
        check(unknown(.9999f, 6, 1, -.1f, 7, 1, .1f) == 0, "tilted near plane but offscreen");
        check(unknown(.9f, -1, -1, -20, 1, 1, -19) == 0, "tilted hidden tile");
        int tilted = unknown(.9999f, -1, -1, -20, 1, 1, -19);
        check(tilted > 0 && tilted < 300, "tilted mask " + tilted);
        check(unknown(.9999f, -.1f, -.1f, -.1f, .1f, .1f, .1f) > 0, "tilted near plane intersection");
        System.out.println("PASS native sprite alpha invariant / changes, behind camera, near-plane clipping, and "
                           + "localized depth erasure "
                + impacted + "/" + Depth.z.length);
    }
}
