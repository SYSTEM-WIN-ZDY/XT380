// SPDX-License-Identifier: Apache-2.0
package xjdepth;

import static jdk.internal.org.objectweb.asm.Opcodes.*;

import java.lang.instrument.*;
import java.security.*;
import java.util.HexFormat;
import jdk.internal.org.objectweb.asm.*;

public final class Agent implements ClassFileTransformer
{
    static final String C = "xjdepth/Cull", O = "Ljava/lang/Object;", M = "Lorg/joml/Matrix4f;";

    public static void premain(String arg, Instrumentation inst)
    {
        if (arg != null && !arg.isBlank()) System.setProperty("xjdepth.log", arg);
        inst.addTransformer(new Agent());
        System.err.println("[xjdepth] agent ready");
    }

    // Only the client render thread drains the 1.20.4 section upload queue.
    // A producer can post more work while the current batch is being drained.
    // Leave remaining tasks in their original FIFO order. Teardown always drains
    // everything so completed buffers are released even when no more frames follow.
    static final class UploadBudget
    {
        long start;
        boolean issued;
        boolean pending;
        int yields;
    }

    static final ThreadLocal<UploadBudget> budgets = ThreadLocal.withInitial(UploadBudget::new);

    public static void startUploads()
    {
        UploadBudget budget = budgets.get();
        budget.issued = false;
        budget.pending = false;
        budget.start = System.nanoTime();
    }

    public static Object nextUpload(java.util.Queue<?> queue, boolean closing)
    {
        if (!closing)
        {
            UploadBudget budget = budgets.get();
            if (budget.issued && System.nanoTime() - budget.start >= 6_000_000L)
            {
                if (!queue.isEmpty())
                {
                    budget.pending = true;
                    budget.yields++;
                }
                return null;
            }
            budget.issued = true;
        }
        return queue.poll();
    }

    @Override public byte[] transform(ClassLoader loader, String name, Class<?> c, ProtectionDomain d, byte[] bytes)
    {
        boolean vb = "eqe".equals(name);
        boolean atlas = "gem".equals(name);
        boolean login = "aqv".equals(name);
        boolean dispatch = "fwg".equals(name);
        if (!dispatch && !login && !atlas && !vb && !"ftf".equals(name)) return null;
        try
        {
            if (!HexFormat.of().formatHex(MessageDigest.getInstance("SHA-256").digest(bytes)).equals(
                    dispatch ? "6b76b62b75f88b46e998472b5df8d7cc6e11b63506911960a03fd4d6600ad5b7"
                    : login  ? "7662c8400998928685365239610f8933c86433d88bfd634fc5fa73c4c72a2ba7"
                    : atlas  ? "ae8e39ec379cadfaccdff2a33ab38fea516a981a719ae69432856f7074af8c3b"
                    : vb     ? "9050ad2918fc5f39c4957f2aee86f465b70e807f37cab7376604f0b2c437d1dd"
                             : "a7c37811143007f40d6dd50b461de98c1ed1c79a15ff228800a4cf56308ea90c"))
                throw new IllegalArgumentException("unsupported " + name);
            ClassReader r = new ClassReader(bytes);
            ClassWriter w = new ClassWriter(r, ClassWriter.COMPUTE_MAXS);
            int[] hooks = new int[9];
            r.accept(new ClassVisitor(ASM8, w) {
                @Override
                public MethodVisitor visitMethod(int flags, String n, String desc, String s, String[] exceptions)
                {
                    MethodVisitor out = super.visitMethod(flags, n, desc, s, exceptions);
                    if (dispatch)
                    {
                        if (!n.equals("f") || !desc.equals("()V")) return out;
                        return new MethodVisitor(ASM8, out) {
                            @Override
                            public void visitCode()
                            {
                                super.visitCode();
                                mv.visitMethodInsn(INVOKESTATIC, "xjdepth/Agent", "startUploads", "()V", false);
                            }

                            @Override
                            public void visitMethodInsn(int op, String owner, String method, String sig, boolean itf)
                            {
                                if (op == INVOKEINTERFACE && owner.equals("java/util/Queue") && method.equals("poll")
                                        && sig.equals("()Ljava/lang/Object;"))
                                {
                                    mv.visitVarInsn(ALOAD, 0);
                                    mv.visitFieldInsn(GETFIELD, "fwg", "i", "Z");
                                    mv.visitMethodInsn(INVOKESTATIC, "xjdepth/Agent", "nextUpload",
                                            "(Ljava/util/Queue;Z)Ljava/lang/Object;", false);
                                    hooks[8]++;
                                    return;
                                }
                                super.visitMethodInsn(op, owner, method, sig, itf);
                            }
                        };
                    }
                    if (login)
                    {
                        if (!n.equals("a") || !desc.equals("(Lane;)Lsn;")) return out;
                        // 1.20.4 may decode a missing level.dat Player as an empty compound.
                        // The local owner's normal null branch loads playerdata or keeps the
                        // spawn selected by the server. Never change a nonempty player record.
                        return new MethodVisitor(ASM8, out) {
                            Label fallback;

                            @Override
                            public void visitJumpInsn(int opcode, Label target)
                            {
                                super.visitJumpInsn(opcode, target);
                                if (opcode == IFEQ) fallback = target;
                                if (opcode != IFNULL || target != fallback) return;
                                mv.visitVarInsn(ALOAD, 2);
                                mv.visitMethodInsn(INVOKEVIRTUAL, "sn", "g", "()Z", false);
                                mv.visitJumpInsn(IFNE, target);
                                hooks[7]++;
                            }
                        };
                    }
                    if (atlas && n.equals("a") && desc.equals("(Lgei$a;)V"))
                        return new MethodVisitor(ASM8, out) {
                            boolean ticker;
                            public void visitCode()
                            {
                                super.visitCode();
                                mv.visitVarInsn(ALOAD, 0);
                                mv.visitFieldInsn(GETFIELD, "gem", "l", "Lahg;");
                                mv.visitFieldInsn(GETSTATIC, "gem", "e", "Lahg;");
                                mv.visitVarInsn(ALOAD, 0);
                                mv.visitMethodInsn(INVOKEVIRTUAL, "gem", "a", "()I", false);
                                for (String m : new String[] {"b", "c", "d"})
                                {
                                    mv.visitVarInsn(ALOAD, 1);
                                    mv.visitMethodInsn(INVOKEVIRTUAL, "gei$a", m, "()I", false);
                                }
                                mv.visitMethodInsn(INVOKESTATIC, C, "atlas", "(" + O + O + "IIII)V", false);
                                hooks[5]++;
                            }
                            public void visitMethodInsn(int op, String owner, String n, String sig, boolean itf)
                            {
                                super.visitMethodInsn(op, owner, n, sig, itf);
                                if (owner.equals("gen") && n.equals("f") && sig.equals("()Lgen$a;")) ticker = true;
                            }
                            public void visitVarInsn(int op, int i)
                            {
                                super.visitVarInsn(op, i);
                                if (op == ASTORE && i == 6 && ticker)
                                {
                                    ticker = false;
                                    mv.visitVarInsn(ALOAD, 6);
                                    mv.visitVarInsn(ALOAD, 5);
                                    mv.visitMethodInsn(INVOKEVIRTUAL, "gen", "e", "()Lgeh;", false);
                                    for (String field : new String[] {"c", "d", "g", "h"})
                                    {
                                        mv.visitVarInsn(ALOAD, 5);
                                        mv.visitMethodInsn(INVOKEVIRTUAL, "gen", field, "()F", false);
                                    }
                                    mv.visitMethodInsn(INVOKESTATIC, C, "sprite", "(" + O + O + "FFFF)V", false);
                                    hooks[6]++;
                                }
                            }
                        };
                    if (vb && n.equals("close") && desc.equals("()V"))
                        return new MethodVisitor(ASM8, out) {
                            public void visitCode()
                            {
                                super.visitCode();
                                mv.visitVarInsn(ALOAD, 0);
                                mv.visitMethodInsn(INVOKESTATIC, C, "forget", "(" + O + ")V", false);
                                hooks[0]++;
                            }
                        };
                    if (vb && n.equals("a") && desc.equals("(Lepw$b;)V"))
                        return new MethodVisitor(ASM8, out) {
                            void state(String n, String t)
                            {
                                mv.visitVarInsn(ALOAD, 2);
                                mv.visitMethodInsn(INVOKEVIRTUAL, "epw$a", n, "()" + t, false);
                            }
                            public void visitVarInsn(int op, int i)
                            {
                                super.visitVarInsn(op, i);
                                if (op != ASTORE || i != 2) return;
                                mv.visitVarInsn(ALOAD, 0);
                                mv.visitVarInsn(ALOAD, 1);
                                mv.visitMethodInsn(INVOKEVIRTUAL, "epw$b", "a", "()Ljava/nio/ByteBuffer;", false);
                                state("g", "Leqg;");
                                mv.visitFieldInsn(GETSTATIC, "epz", "j", "Leqg;");
                                state("j", "Leqg$b;");
                                mv.visitFieldInsn(GETSTATIC, "eqg$b", "h", "Leqg$b;");
                                state("h", "I");
                                state("i", "I");
                                state("g", "Leqg;");
                                mv.visitMethodInsn(INVOKEVIRTUAL, "eqg", "b", "()I", false);
                                state("m", "Z");
                                state("l", "Z");
                                mv.visitMethodInsn(INVOKESTATIC, C, "upload",
                                        "(" + O + "Ljava/nio/ByteBuffer;" + O + O + O + O + "IIIZZ)V", false);
                                hooks[1]++;
                            }
                        };
                    if (!vb && !atlas && n.equals("a") && desc.equals("(Lftp;Leqb;DDDLorg/joml/Matrix4f;)V"))
                        return new MethodVisitor(ASM8, out) {
                            boolean applied, empty;
                            Label resume;
                            // The game's shrinker marks dead method parameters TOP before the shader
                            // apply. They have never been reassigned. Restore their declared types
                            // in the full frames until our last read, preserving all branch targets.
                            public void visitFrame(int kind, int n, Object[] locals, int stackSize, Object[] stack)
                            {
                                if (kind == F_FULL && n >= 7 && locals[3] == DOUBLE && locals[4] == DOUBLE
                                        && locals[5] == DOUBLE)
                                {
                                    locals = locals.clone();
                                    if (locals[2] == TOP) locals[2] = "eqb";
                                    if (locals[6] == TOP) locals[6] = "org/joml/Matrix4f";
                                }
                                super.visitFrame(kind, n, locals, stackSize, stack);
                            }
                            public void visitMethodInsn(int op, String owner, String n, String sig, boolean itf)
                            {
                                if (owner.equals("ftv") && n.equals("f") && sig.equals("()V"))
                                {
                                    mv.visitMethodInsn(INVOKESTATIC, C, "end", "()V", false);
                                    hooks[4]++;
                                }
                                super.visitMethodInsn(op, owner, n, sig, itf);
                                if (owner.equals("ftv") && n.equals("g") && sig.equals("()V")) applied = true;
                                if (owner.equals("fwg$a") && n.equals("a") && sig.equals("(Lftp;)Z")) empty = true;
                            }
                            public void visitJumpInsn(int op, Label dest)
                            {
                                if (empty && op == GOTO)
                                {
                                    resume = dest;
                                    empty = false;
                                }
                                super.visitJumpInsn(op, dest);
                            }
                            public void visitVarInsn(int op, int i)
                            {
                                super.visitVarInsn(op, i);
                                if (op != ASTORE) return;
                                if (i == 13 && applied)
                                {
                                    mv.visitVarInsn(ALOAD, 1);
                                    for (String method : new String[] {"c", "d", "e", "f"})
                                        mv.visitMethodInsn(INVOKESTATIC, "ftp", method, "()Lftp;", false);
                                    mv.visitVarInsn(ALOAD, 13);
                                    for (String field : new String[] {"b", "c"})
                                    {
                                        mv.visitVarInsn(ALOAD, 12);
                                        mv.visitFieldInsn(GETFIELD, "ftv", field, "Leps;");
                                    }
                                    mv.visitVarInsn(ALOAD, 2);
                                    mv.visitMethodInsn(INVOKEVIRTUAL, "eqb", "c", "()Leqb$a;", false);
                                    mv.visitMethodInsn(INVOKEVIRTUAL, "eqb$a", "a", "()" + M, false);
                                    mv.visitVarInsn(ALOAD, 9);
                                    mv.visitVarInsn(ALOAD, 0);
                                    mv.visitFieldInsn(
                                            GETFIELD, "ftf", "w", "Lit/unimi/dsi/fastutil/objects/ObjectArrayList;");
                                    mv.visitVarInsn(DLOAD, 3);
                                    mv.visitVarInsn(DLOAD, 5);
                                    mv.visitVarInsn(DLOAD, 7);
                                    mv.visitMethodInsn(INVOKESTATIC, "com/mojang/blaze3d/systems/RenderSystem",
                                            "getShaderColor", "()[F", false);
                                    mv.visitInsn(ICONST_3);
                                    mv.visitInsn(FALOAD);
                                    mv.visitInsn(FCONST_1);
                                    mv.visitInsn(FCMPL);
                                    mv.visitMethodInsn(INVOKESTATIC, C, "begin",
                                            "(" + O + O + O + O + O + O + O + O + M + M + "Ljava/util/List;DDDI)V",
                                            false);
                                    hooks[2]++;
                                }
                                if (i == 16 && resume != null)
                                {
                                    mv.visitVarInsn(ALOAD, 15);
                                    for (int k = 0; k < 3; k++)
                                    {
                                        mv.visitVarInsn(ALOAD, 16);
                                        mv.visitMethodInsn(
                                                INVOKEVIRTUAL, "hx", String.valueOf((char) ('u' + k)), "()I", false);
                                        mv.visitInsn(I2D);
                                        mv.visitVarInsn(DLOAD, 3 + 2 * k);
                                        mv.visitInsn(DSUB);
                                        mv.visitInsn(D2F);
                                    }
                                    mv.visitMethodInsn(INVOKESTATIC, C, "skip", "(" + O + "FFF)Z", false);
                                    mv.visitJumpInsn(IFNE, resume);
                                    hooks[3]++;
                                }
                            }
                        };
                    return out;
                }
            }, 0);
            for (int i = 0; i < hooks.length; i++)
            {
                boolean match = dispatch ? i == 8 : login ? i == 7 : atlas ? i == 5 || i == 6
                        : vb ? i < 2 : i >= 2 && i < 5;
                if (hooks[i] != (match ? 1 : 0)) throw new IllegalStateException("hook " + i + " count=" + hooks[i]);
            }
            byte[] result = w.toByteArray();
            System.err.println("[xjdepth] transformed " + name);
            return result;
        }
        catch (Throwable t)
        {
            t.printStackTrace();
            return null;
        }
    }
}
