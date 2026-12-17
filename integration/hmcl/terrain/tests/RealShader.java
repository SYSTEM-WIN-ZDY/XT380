// SPDX-License-Identifier: Apache-2.0
import java.io.InputStream;
import java.nio.charset.StandardCharsets;

public class RealShader extends epi
{
    public String a(boolean local, String path)
    {
        try (var stream = getClass().getResourceAsStream("/assets/minecraft/shaders/include/" + path))
        {
            return new String(stream.readAllBytes(), StandardCharsets.UTF_8);
        }
        catch (Exception e)
        {
            throw new IllegalArgumentException(e);
        }
    }

    static epw.c snap;

    public static void resort(Object old)
    {
        eqe buffer = (eqe) old;
        epw indices = new epw(32768);
        indices.a(eqg.b.h, epz.j);
        indices.a(snap);
        indices.a(eqj.a(-35, 17, 4));
        buffer.a();
        buffer.a(indices.d());
        eqe.b();
    }

    public static Object mesh(int tag, boolean hole)
    {
        return rebuild(null, tag, hole, 1f);
    }

    public static Object rebuild(Object old, int tag, boolean hole, float alpha)
    {
        epw builder = new epw(32768);
        builder.a(eqg.b.h, epz.j);
        for (int x = 0; x < 16; x++)
            for (int y = 0; y < 16; y++)
            {
                if (hole && x >= 6 && x <= 9 && y >= 6 && y <= 9) continue;
                for (int k = 0; k < 4; k++)
                {
                    float u = (k == 1 || k == 2) ? 1 : 0, v = k >= 2 ? 1 : 0;
                    builder.a(x + u, y + v, 0f, tag == 3 ? 1f : x / 16f, tag == 3 ? 0f : y / 16f, tag * .2f, alpha,
                            .25f + u * .5f, .25f + v * .5f, 0, 0, 0f, 0f, 1f);
                }
            }
        if (tag == 7)
        {
            builder.a(eqj.a(0, 0, 0));
            snap = builder.a();
        }
        eqe b = old == null ? new eqe(eqe.a.a) : (eqe) old;
        b.a();
        b.a(builder.d());
        eqe.b();
        return b;
    }

    public static void draw(Object player)
    {
        eqe b = (eqe) player;
        b.a();
        b.c();
    }

    public static int load(String name, boolean vertex) throws Exception
    {
        String suffix = vertex ? ".vsh" : ".fsh";
        try (InputStream in = RealShader.class.getResourceAsStream("/assets/minecraft/shaders/core/" + name + suffix))
        {
            epp shader = epp.a(vertex ? epp.a.a : epp.a.b, name, in, "vanilla", new RealShader());
            var get = epp.class.getDeclaredMethod("c");
            get.setAccessible(true);
            return (Integer) get.invoke(shader);
        }
    }
}
