// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static jdk.internal.org.objectweb.asm.Opcodes.*;

import com.mojang.serialization.*;
import java.lang.reflect.*;
import jdk.internal.org.objectweb.asm.*;

// Execute the real 1.20.4 PlayerList.load with isolated server, disk and player callbacks.
public class PlayerLoadTest extends ClassLoader
{
    private static void check(boolean ok, String why)
    {
        if (!ok) throw new AssertionError(why);
    }

    private static void set(Object target, Class<?> owner, String name, Object value) throws Exception
    {
        Field field = owner.getDeclaredField(name);
        field.setAccessible(true);
        field.set(target, value);
    }

    // Obfuscated classes live in the signed client's unnamed package. Make constructor-free
    // subclasses in a child loader so this test needs no world, save files or network.
    private Class<?> fixture(String parent, String type, String method, String descriptor)
    {
        String name = "xjdepth/Mock" + parent.substring(parent.lastIndexOf('/') + 1);
        ClassWriter writer = new ClassWriter(ClassWriter.COMPUTE_MAXS);
        writer.visit(V17, ACC_PUBLIC, name, null, parent, null);
        if (method != null)
        {
            writer.visitField(ACC_PUBLIC, "value", type, null, null).visitEnd();
            MethodVisitor mv = writer.visitMethod(ACC_PUBLIC, method, descriptor, null, null);
            mv.visitCode();
            mv.visitVarInsn(ALOAD, 0);
            if (descriptor.endsWith("V"))
            {
                mv.visitVarInsn(ALOAD, 1);
                mv.visitFieldInsn(PUTFIELD, name, "value", type);
                mv.visitInsn(RETURN);
            }
            else
            {
                mv.visitFieldInsn(GETFIELD, name, "value", type);
                mv.visitInsn(type.equals("Z") ? IRETURN : ARETURN);
            }
            mv.visitMaxs(0, 0);
            mv.visitEnd();
        }
        writer.visitEnd();
        byte[] bytes = writer.toByteArray();
        return defineClass(null, bytes, 0, bytes.length);
    }

    @SuppressWarnings({"unchecked", "rawtypes"})
    public static void main(String[] args) throws Exception
    {
        Class.forName("aa").getMethod("a").invoke(null);
        Class.forName("ahi").getMethod("a").invoke(null);
        Class<?> tag = Class.forName("sn"), world = Class.forName("egq"), list = Class.forName("aqv");
        Object empty = tag.getConstructor().newInstance(), saved = tag.getConstructor().newInstance();
        tag.getMethod("a", String.class, String.class).invoke(saved, "Dimension", "minecraft:overworld");
        DynamicOps ops = (DynamicOps)Class.forName("tb").getField("a").get(null);
        Codec codec = (Codec)tag.getField("a").get(null);
        Dynamic root = new Dynamic(ops, empty);
        Object missing = codec.parse(root.get("Player").orElseEmptyMap()).result().orElseThrow();
        check((boolean)tag.getMethod("g").invoke(missing), "missing Player must decode as empty");

        Class<?> memory = Class.forName("sun.misc.Unsafe");
        Field field = memory.getDeclaredField("theUnsafe");
        field.setAccessible(true);
        Object unsafe = field.get(null);
        Method allocate = memory.getDeclaredMethod("allocateInstance", Class.class);
        PlayerLoadTest loader = new PlayerLoadTest();
        Class<?> srv = loader.fixture("net/minecraft/server/MinecraftServer", "Z", "a",
                                      "(Lcom/mojang/authlib/GameProfile;)Z");
        Class<?> storage = loader.fixture("egp", "Lsn;", "b", "(Lcfi;)Lsn;");
        Class<?> player = loader.fixture("ane", "Lsn;", "g", "(Lsn;)V");
        Object server = allocate.invoke(unsafe, srv), file = allocate.invoke(unsafe, storage);
        Object level = allocate.invoke(unsafe, world), user = allocate.invoke(unsafe, player);
        Object players = allocate.invoke(unsafe, loader.fixture("aqv", null, null, null));
        set(server, srv.getSuperclass(), "k", level);
        set(players, list, "k", server);
        set(players, list, "t", file);
        Method load = list.getMethod("a", Class.forName("ane"));
        Field applied = player.getField("value");
        int cases = 0;
        for (boolean owner : new boolean[]{true, false})
            for (Object embedded : new Object[]{empty, missing, null, saved})
                for (Object disk : new Object[]{null, tag.getConstructor().newInstance()})
                {
                    srv.getField("value").setBoolean(server, owner);
                    storage.getField("value").set(file, disk);
                    set(level, world, "q", embedded);
                    applied.set(user, null);
                    Object result = load.invoke(players, user);
                    boolean useEmbedded = owner && embedded == saved;
                    check(result == (useEmbedded ? embedded : disk), "wrong login result for case " + cases);
                    check(applied.get(user) == (useEmbedded ? embedded : null), "wrong player load for case " + cases);
                    cases++;
                }
        System.out.println("PASS real PlayerList.load, " + cases + " owner, playerdata and embedded tag cases");
    }
}
